//! Per-instance timers. A row with no armed timer owns no worker. Deadlines
//! run serially on that row's timer worker and are rearmed after settlement.
use super::{wire, Context, Lifetime, Result};
use std::{
    collections::BTreeMap,
    future::Future,
    panic::{catch_unwind, AssertUnwindSafe},
    sync::{
        atomic::{AtomicBool, Ordering},
        Arc, Condvar, Mutex, Weak,
    },
    task::{Context as Task, Poll, Wake, Waker},
    thread,
    time::{Duration, Instant},
};

type Callback = Box<dyn FnMut(&Context<'_>, &Timer) -> Result<()> + Send>;
struct Entry {
    due: Instant,
    repeat: Option<Duration>,
    cancel: Arc<AtomicBool>,
    callback: Callback,
}
#[derive(Default)]
struct State {
    next: u64,
    entries: BTreeMap<u64, Entry>,
    running: Option<(u64, Arc<AtomicBool>)>,
    ready: bool,
    started: bool,
    closed: bool,
}
#[derive(Default)]
pub(super) struct Timers {
    state: Mutex<State>,
    changed: Condvar,
}

/// A cheap, cloneable cancellation handle. Dropping the handle does not
/// cancel the task. After completion it retains neither row nor closure.
#[derive(Clone)]
pub struct Timer {
    id: u64,
    queue: Weak<Timers>,
}
impl Timer {
    pub fn cancel(&self) -> bool {
        let Some(queue) = self.queue.upgrade() else {
            return false;
        };
        let mut state = queue.state.lock().unwrap();
        if let Some(entry) = state.entries.remove(&self.id) {
            drop(state);
            queue.changed.notify_all();
            drop(entry);
            return true;
        }
        state
            .running
            .as_ref()
            .is_some_and(|(id, flag)| *id == self.id && !flag.swap(true, Ordering::AcqRel))
    }
}

impl Timers {
    pub(super) fn activate(&self) {
        self.state.lock().unwrap().ready = true;
        self.changed.notify_all();
    }
    pub(super) fn stop(&self) {
        let mut state = self.state.lock().unwrap();
        state.closed = true;
        let discarded = std::mem::take(&mut state.entries);
        if let Some((_, flag)) = &state.running {
            flag.store(true, Ordering::Release);
        }
        drop(state);
        self.changed.notify_all();
        drop(discarded);
    }

    fn schedule(
        self: &Arc<Self>,
        life: &Arc<Lifetime>,
        req: &wire::Request,
        delay: Duration,
        repeat: bool,
        callback: Callback,
    ) -> Result<Timer> {
        if repeat && delay.is_zero() {
            return Err("an interval must be positive".into());
        }
        let due = Instant::now()
            .checked_add(delay)
            .ok_or("timer out of range")?;
        let mut state = self.state.lock().unwrap();
        if state.closed || req.cancelled() || life.closed.load(Ordering::Acquire) {
            return Err("instance cancelled".into());
        }
        if state.entries.len() >= 4096 {
            return Err("too many active timers".into());
        }
        if !state.started {
            let queue = self.clone();
            let owner = Arc::downgrade(life);
            let request = req.independent();
            thread::Builder::new()
                .name("rutis-timers".into())
                .spawn(move || queue.run(owner, request))?;
            state.started = true;
        }
        state.next = state.next.checked_add(1).ok_or("exhausted timer IDs")?;
        let id = state.next;
        state.entries.insert(
            id,
            Entry {
                due,
                repeat: repeat.then_some(delay),
                cancel: Arc::default(),
                callback,
            },
        );
        self.changed.notify_all();
        Ok(Timer {
            id,
            queue: Arc::downgrade(self),
        })
    }

    fn run(self: Arc<Self>, owner: Weak<Lifetime>, mut request: wire::Request) {
        loop {
            let (id, mut entry) = {
                let mut state = self.state.lock().unwrap();
                loop {
                    if state.closed || state.entries.is_empty() {
                        state.started = false;
                        return;
                    }
                    if !state.ready {
                        state = self.changed.wait(state).unwrap();
                        continue;
                    }
                    let (&id, entry) = state.entries.iter().min_by_key(|(_, t)| t.due).unwrap();
                    let wait = entry.due.saturating_duration_since(Instant::now());
                    if !wait.is_zero() {
                        state = self.changed.wait_timeout(state, wait).unwrap().0;
                        continue;
                    }
                    let entry = state.entries.remove(&id).unwrap();
                    state.running = Some((id, entry.cancel.clone()));
                    break (id, entry);
                }
            };
            request.cancel = entry.cancel.clone();
            let Some(owner) = owner.upgrade() else { return };
            let ctx = Context {
                life: &owner,
                request: &request,
                next: None,
            };
            let handle = Timer {
                id,
                queue: Arc::downgrade(&self),
            };
            if !ctx.cancelled() {
                let result = catch_unwind(AssertUnwindSafe(|| (entry.callback)(&ctx, &handle)))
                    .unwrap_or_else(|_| Err("timer panicked".into()));
                if let Err(error) = result {
                    if !ctx.cancelled() {
                        eprintln!("{}: timer failed: {error}", owner.id);
                    }
                }
            }
            let mut state = self.state.lock().unwrap();
            state.running = None;
            if !state.closed && !ctx.cancelled() {
                if let Some(due) = entry.repeat.and_then(|d| Instant::now().checked_add(d)) {
                    entry.due = due;
                    state.entries.insert(id, entry);
                }
            }
            drop(state);
            self.changed.notify_all();
        }
    }
}

struct ThreadWake(thread::Thread);
impl Wake for ThreadWake {
    fn wake(self: Arc<Self>) {
        self.0.unpark()
    }
    fn wake_by_ref(self: &Arc<Self>) {
        self.0.unpark()
    }
}

impl Context<'_> {
    pub fn timeout(
        &self,
        delay: Duration,
        callback: impl FnOnce(&Context<'_>) -> Result<()> + Send + 'static,
    ) -> Result<Timer> {
        let mut once = Some(callback);
        self.life.timers.schedule(
            self.life,
            self.request,
            delay,
            false,
            Box::new(move |ctx, _| once.take().unwrap()(ctx)),
        )
    }
    pub fn interval(
        &self,
        delay: Duration,
        callback: impl FnMut(&Context<'_>, &Timer) -> Result<()> + Send + 'static,
    ) -> Result<Timer> {
        self.life
            .timers
            .schedule(self.life, self.request, delay, true, Box::new(callback))
    }
    pub fn active_timers(&self) -> usize {
        let state = self.life.timers.state.lock().unwrap();
        state.entries.len() + usize::from(state.running.is_some())
    }
    /// Drive a future on this request's worker. Cancellation drops the
    /// future at the next poll. Runtime-specific futures need their own executor.
    pub fn wait<T>(&self, future: impl Future<Output = Result<T>>) -> Result<T> {
        let waker = Waker::from(Arc::new(ThreadWake(thread::current())));
        let mut task = Task::from_waker(&waker);
        let mut future = std::pin::pin!(future);
        loop {
            if self.cancelled() {
                return Err("request cancelled".into());
            }
            if let Poll::Ready(output) = future.as_mut().poll(&mut task) {
                return output;
            }
            thread::park_timeout(Duration::from_millis(10));
        }
    }
}
