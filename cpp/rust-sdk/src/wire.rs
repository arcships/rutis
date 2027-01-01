//! Protocol 5, local process profile. Only the reader consumes frames.
//! Responses are routed by ID, including callbacks nested inside rows.load.
use super::argument::{Batch, Callback};
use super::*;
use std::collections::HashMap;
use std::io::{BufRead, BufReader, Read, Write};
use std::net::TcpStream;
use std::sync::{mpsc, Arc};
use std::thread;
use std::time::{Duration, Instant};

const LIMIT: usize = 16 * 1024 * 1024;
const MAX_ACTIVE: usize = 128;
type Sender = mpsc::SyncSender<Result<Argument>>;
pub(super) struct Peer {
    capabilities: Vec<String>,
    exports: Mutex<(u64, HashMap<u64, Arc<Callback>>)>,
    endpoint: String,
    writer: Mutex<(TcpStream, u64)>,
    waiting: Mutex<HashMap<String, Sender>>,
    active: Mutex<HashMap<String, Arc<AtomicBool>>>,
    closed: AtomicBool,
}
fn frame(reader: &mut impl BufRead) -> Result<Option<Value>> {
    let mut buf = vec![];
    if reader.take(LIMIT as u64 + 2).read_until(b'\n', &mut buf)? == 0 {
        return Ok(None);
    }
    if buf.pop() != Some(b'\n') || buf.len() > LIMIT {
        return Err("frame exceeds 16 MiB or missing newline".into());
    }
    Ok(Some(serde_json::from_slice(&buf)?))
}
fn send(stream: &mut TcpStream, msg: Value) -> Result<()> {
    let mut bytes = serde_json::to_vec(&msg)?;
    if bytes.len() > LIMIT {
        return Err("frame exceeds 16 MiB".into());
    }
    bytes.push(b'\n');
    stream.write_all(&bytes)?;
    Ok(())
}
fn text(v: &Value) -> Result<&str> {
    v.as_str().ok_or_else(|| "expected string".into())
}
fn failure(id: &str, reason: &str) -> Value {
    json!({"op":"throw","id":id,"error":{"name":"RustPluginError","message":reason}})
}
impl Peer {
    pub(super) fn accepts(&self, tag: &str) -> Result<()> {
        if self
            .capabilities
            .iter()
            .any(|c| c.strip_prefix("value-") == Some(tag))
        {
            Ok(())
        } else {
            Err(format!("host did not advertise value-{tag}").into())
        }
    }
    pub(super) fn release(&self, id: &Value) {
        if !self.closed.load(Ordering::Acquire) {
            let _ = self.reply(json!({"op":"release","reference":id,"count":1}));
        }
    }
    pub(super) fn export(&self, callback: Arc<Callback>) -> Result<u64> {
        let mut exports = self.exports.lock().unwrap();
        if exports.1.len() >= 4096 {
            return Err("too many live Rust callbacks".into());
        }
        if callback
            .owner
            .upgrade()
            .is_none_or(|owner| owner.closed.load(Ordering::Acquire))
        {
            return Err("callback expired".into());
        }
        let id = exports.0.checked_add(1).ok_or("exhausted callback IDs")?;
        exports.0 = id;
        exports.1.insert(id, callback);
        Ok(id)
    }
    pub(super) fn forget(&self, id: u64) {
        let entry = self.exports.lock().unwrap().1.remove(&id);
        drop(entry);
    }
    fn forget_row(&self, life: &Arc<Lifetime>) {
        let owner = Arc::downgrade(life);
        let mut exports = self.exports.lock().unwrap();
        let retired: Vec<_> = exports
            .1
            .extract_if(|_, c| c.owner.ptr_eq(&owner))
            .collect();
        drop(exports);
        drop(retired);
    }
    pub(super) fn local(&self, id: u64) -> Result<Arc<Callback>> {
        self.exports
            .lock()
            .unwrap()
            .1
            .get(&id)
            .cloned()
            .ok_or_else(|| "callback expired".into())
    }
    fn reply(&self, msg: Value) -> Result<()> {
        send(&mut self.writer.lock().unwrap().0, msg)
    }
    fn finish(&self, id: &str, result: Result<Argument>) {
        let Some(cancel) = self.active.lock().unwrap().remove(id) else {
            return;
        };
        if cancel.load(Ordering::Acquire) {
            return;
        }
        let mut batch = Batch::new(self);
        let returned = match &result {
            Ok(v) => batch
                .encode(v, 0)
                .map(|wire| json!({"op":"return","id":id,"value":wire})),
            Err(e) => Ok(if let Some(named) = e.downcast_ref::<RemoteError>() {
                json!({"op":"throw","id":id,"error":{"name":named.name,"message":named.message}})
            } else {
                failure(id, &e.to_string())
            }),
        };
        if let Err(e) = returned.and_then(|msg| self.reply(msg)) {
            let _ = self.reply(failure(id, &e.to_string()));
        } else {
            batch.sent()
        }
    }
    fn stop(&self) {
        self.closed.store(true, Ordering::Release);
        self.waiting.lock().unwrap().clear();
        for (_, cancel) in self.active.lock().unwrap().drain() {
            cancel.store(true, Ordering::Release);
        }
    }
}

pub(super) struct Request {
    pub(super) peer: Arc<Peer>,
    path: Value,
    pub(super) cancel: Arc<AtomicBool>,
}
impl Request {
    pub(super) fn cancelled(&self) -> bool {
        self.cancel.load(Ordering::Acquire) || self.peer.closed.load(Ordering::Acquire)
    }
    pub(super) fn independent(&self) -> Self {
        Self {
            peer: self.peer.clone(),
            path: json!([]),
            cancel: Arc::default(),
        }
    }
    pub(super) fn invoke(&self, target: &str, method: &str, args: Value) -> Result<Value> {
        self.transfer(
            json!({"op":"invoke","target":target,"method":method}),
            Some(&Argument::Data(args)),
        )?
        .to_json()
    }
    pub(super) fn transfer(&self, mut msg: Value, args: Option<&Argument>) -> Result<Argument> {
        let (tx, rx) = mpsc::sync_channel(1);
        let mut batch = Batch::new(&self.peer);
        if let Some(args) = args {
            msg["args"] = batch.encode(args, 0)?
        }
        let id = {
            // Assignment and send share a lock. Requests arriving from
            // concurrent callbacks must have monotonically increasing IDs.
            let mut writer = self.peer.writer.lock().unwrap();
            if self.cancelled() {
                return Err("request cancelled".into());
            }
            writer.1 = writer.1.checked_add(1).ok_or("exhausted request IDs")?;
            let id = format!("{}:{}", self.peer.endpoint, writer.1);
            let mut waiting = self.peer.waiting.lock().unwrap();
            if waiting.len() >= MAX_ACTIVE {
                return Err("too many outstanding Rust calls".into());
            }
            waiting.insert(id.clone(), tx);
            drop(waiting);
            msg["id"] = json!(id);
            msg["sync"] = json!(true);
            msg["path"] = self.path.clone();
            if let Err(e) = send(&mut writer.0, msg) {
                self.peer.waiting.lock().unwrap().remove(&id);
                return Err(e);
            }
            batch.sent();
            id
        };
        loop {
            match rx.recv_timeout(Duration::from_millis(20)) {
                Ok(v) => return v,
                Err(mpsc::RecvTimeoutError::Timeout) if !self.cancelled() => continue,
                Err(_) => {
                    let pending = self.peer.waiting.lock().unwrap().remove(&id);
                    if pending.is_some() && !self.peer.closed.load(Ordering::Acquire) {
                        let _ = self.peer.reply(json!({"op":"cancel","id":id}));
                    }
                    return Err("session ended or request cancelled".into());
                }
            }
        }
    }
}

struct Row<P: Plugin> {
    plugin: P,
    life: Arc<Lifetime>,
}
impl<P: Plugin> Drop for Row<P> {
    fn drop(&mut self) {
        self.life.closed.store(true, Ordering::Release);
        self.life.timers.stop();
        let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| self.plugin.unload()));
    }
}
struct Runtime<P: Plugin> {
    def: Definition,
    rows: Mutex<HashMap<String, Arc<Row<P>>>>,
    hosts: Mutex<BTreeMap<String, Value>>,
}
fn scoped(name: &str, label: &str) -> String {
    if label.is_empty() {
        name.into()
    } else {
        format!("{name}\0{label}")
    }
}
impl<P: Plugin> Runtime<P> {
    fn row(&self, key: &str) -> Result<Arc<Row<P>>> {
        self.rows
            .lock()
            .unwrap()
            .get(key)
            .cloned()
            .ok_or_else(|| format!("inactive instance: {key}").into())
    }
    fn retire(&self, peer: &Peer, key: &str) -> Result<()> {
        let row = self.rows.lock().unwrap().remove(key);
        if let Some(mut row) = row {
            row.life.closed.store(true, Ordering::Release);
            row.life.timers.stop();
            peer.forget_row(&row.life);
            let until = Instant::now() + Duration::from_secs(3);
            while Arc::get_mut(&mut row).is_none() || Arc::strong_count(&row.life) > 1 {
                if Instant::now() >= until {
                    return Err(format!(
                        "{}: Rust unload timed out waiting for active work",
                        row.life.id
                    )
                    .into());
                }
                thread::sleep(Duration::from_millis(2));
            }
        }
        Ok(())
    }
    fn clear(&self, peer: &Peer) -> Result<()> {
        let keys: Vec<_> = self.rows.lock().unwrap().keys().cloned().collect();
        let mut fault = Ok(());
        for key in keys {
            if let Err(error) = self.retire(peer, &key) {
                fault = Err(error)
            }
        }
        fault
    }
    fn load(&self, req: &Request, args: &Value) -> Result<Value> {
        let key = text(&args[0])?;
        if args[1] != self.def.name {
            return Err("unknown Rust plugin".into());
        }
        let mut labels = BTreeMap::new();
        for item in args[3].as_array().ok_or("expected scope labels")? {
            labels.insert(text(&item[0])?, text(&item[1])?);
        }
        let label = |name: &str| labels.get(name).copied().unwrap_or("");
        let mut imports = BTreeMap::new();
        {
            let hosts = self.hosts.lock().unwrap();
            let extra: Vec<String> = serde_json::from_value(args[4].clone())?;
            for name in self
                .def
                .inject
                .iter()
                .chain(&self.def.optional)
                .chain(&extra)
            {
                let lease = scoped(name, label(name));
                if hosts.contains_key(&lease) {
                    imports.insert(name.clone(), format!("host:{lease}"));
                }
            }
        }
        let life = Arc::new(Lifetime {
            key: key.into(),
            id: args[6]["id"].as_str().unwrap_or(key).into(),
            imports,
            closed: false.into(),
            effects: Mutex::new(vec![]),
            timers: Arc::default(),
        });
        let plugin = P::load(
            &Context {
                life: &life,
                request: req,
                next: None,
            },
            args[2].clone(),
        )?;
        if req.cancelled() {
            return Err("load cancelled".into());
        }
        let row = Arc::new(Row {
            plugin,
            life: life.clone(),
        });
        {
            let mut rows = self.rows.lock().unwrap();
            if rows.contains_key(key) {
                return Err("duplicate instance".into());
            }
            rows.insert(key.into(), row);
        }
        let publish = || -> Result<Value> {
            for (i, event) in self.def.listeners.iter().enumerate() {
                req.invoke(
                    "",
                    "events.on",
                    json!([{"id":format!("{key}:{i}"),"name":event,"kind":"sync",
                    "row":key,"plugin":self.def.name}]),
                )?;
            }
            for name in self.def.provides.keys() {
                req.invoke(
                    "",
                    "service",
                    json!([scoped(name, label(name)), format!("{key}:{name}"), 1]),
                )?;
            }
            Ok(Value::Null)
        };
        let result = publish();
        if result.is_err() {
            drop(life);
            self.retire(&req.peer, key)?;
        } else {
            life.timers.activate()
        }
        result
    }
    fn invoke(&self, req: &Request, msg: &Value, payload: Argument) -> Result<Argument> {
        if msg["op"] == "call" {
            let callback = req.peer.local(
                msg["reference"]
                    .as_u64()
                    .ok_or("missing callback reference")?,
            )?;
            let life = callback.owner.upgrade().ok_or("callback expired")?;
            if life.closed.load(Ordering::Acquire) {
                return Err("callback expired".into());
            }
            let ctx = Context {
                life: &life,
                request: req,
                next: None,
            };
            return (callback.call)(&ctx, &payload.list()?);
        }
        let target = text(&msg["target"])?;
        let method = text(&msg["method"])?;
        if !target.is_empty() {
            let (key, service) = target.split_once(':').ok_or("invalid service handle")?;
            let row = self.row(key)?;
            if row.life.closed.load(Ordering::Acquire) {
                return Err("instance cancelled".into());
            }
            let shape = self
                .def
                .provides
                .get(service)
                .and_then(|m| m.get(method))
                .ok_or_else(|| format!("unknown method: {service}.{method}"))?;
            let ctx = Context {
                life: &row.life,
                request: req,
                next: None,
            };
            let args = payload.list()?;
            return if *shape == "async" {
                ctx.wait(row.plugin.call_async(&ctx, service, method, &args))
            } else {
                row.plugin.call_arguments(&ctx, service, method, &args)
            };
        }
        if method == "events.call" {
            let mut event = payload
                .list()?
                .into_iter()
                .next()
                .ok_or("missing event")?
                .fields()?;
            let listener = event
                .remove("listener")
                .ok_or("missing listener")?
                .to_json()?;
            let (key, index) = text(&listener)?.split_once(':').ok_or("invalid listener")?;
            let row = self.row(key)?;
            let name = self
                .def
                .listeners
                .get(index.parse::<usize>()?)
                .ok_or("unknown listener")?;
            if event
                .remove("name")
                .ok_or("missing event name")?
                .to_json()?
                != *name
            {
                return Err("unknown event".into());
            }
            let args = event
                .remove("args")
                .ok_or("missing event arguments")?
                .list()?;
            let ctx = Context {
                life: &row.life,
                request: req,
                next: event.get("next"),
            };
            return row.plugin.event_arguments(&ctx, name, &args);
        }
        self.control(req, method, &payload.to_json()?)
            .map(Argument::Data)
    }
    fn control(&self, req: &Request, method: &str, args: &Value) -> Result<Value> {
        match method {
            "mount" => Ok(json!({"features":["rows.v2","hosts","scopes","leaf"],"services":{}})),
            "rows.schema" if args[0] == self.def.name => Ok(self.def.describe()),
            "rows.schema" => Err(format!("unknown plugin: {}", args[0]).into()),
            "hosts.provide" => {
                let id = scoped(text(&args[0])?, args[2].as_str().unwrap_or(""));
                self.hosts.lock().unwrap().insert(id, args[1].clone());
                Ok(Value::Null)
            }
            "hosts.withdraw" => {
                self.hosts.lock().unwrap().remove(text(&args[0])?);
                Ok(Value::Null)
            }
            "rows.load" => self.load(req, args),
            "rows.unload" => {
                self.retire(&req.peer, text(&args[0])?)?;
                Ok(Value::Null)
            }
            "release" => Ok(Value::Null),
            "dispose" => {
                self.clear(&req.peer)?;
                Ok(Value::Null)
            }
            _ => Err(format!("unsupported control: {method}").into()),
        }
    }
    fn read(
        self: &Arc<Self>,
        peer: &Arc<Peer>,
        reader: &mut impl BufRead,
        remote: &str,
    ) -> Result<()> {
        let mut sequence = 0;
        while let Some(msg) = frame(reader)? {
            let op = text(&msg["op"])?;
            if op == "release" {
                let id = msg["reference"].as_u64().ok_or("missing release ID")?;
                if msg["count"] != 1 {
                    return Err("invalid Rust callback release".into());
                }
                peer.forget(id);
                continue;
            }
            let id = text(&msg["id"])?.to_owned();
            match op {
                "ack" => {}
                "return" | "throw" => {
                    let result = if op == "return" {
                        Argument::decode(peer, &msg["value"])
                    } else {
                        Err(RemoteError::named(
                            msg["error"]["name"].as_str().unwrap_or("BindingError"),
                            msg["error"]["message"]
                                .as_str()
                                .unwrap_or("host rejected request"),
                        )
                        .into())
                    };
                    // Late results are dropped here. Their grants still have
                    // to be released, even if cancellation won the race.
                    let tx = peer.waiting.lock().unwrap().remove(&id);
                    if let Some(tx) = tx {
                        let _ = tx.send(result);
                    }
                }
                "cancel" => {
                    let active = peer.active.lock().unwrap().get(&id).cloned();
                    if let Some(cancel) = active {
                        if !cancel.swap(true, Ordering::AcqRel) {
                            peer.reply(json!({"op":"ack","id":id}))?;
                        }
                    }
                }
                "invoke" | "call" => {
                    let (origin, index) = id.split_once(':').ok_or("invalid request ID")?;
                    let index = index.parse::<u64>()?;
                    if origin != remote || index <= sequence {
                        return Err("out of order request".into());
                    }
                    sequence = index;
                    let payload = match Argument::decode(peer, &msg["args"]) {
                        Ok(v) => v,
                        Err(e) => {
                            peer.reply(failure(&id, &e.to_string()))?;
                            continue;
                        }
                    };
                    let mut path = msg["path"].clone();
                    let chain = path.as_array_mut().ok_or("missing path")?;
                    if chain.len() >= 128 || peer.active.lock().unwrap().len() >= MAX_ACTIVE {
                        peer.reply(failure(&id, "too many nested or concurrent calls"))?;
                        continue;
                    }
                    chain.push(json!(id));
                    let cancel = Arc::new(AtomicBool::new(false));
                    peer.active
                        .lock()
                        .unwrap()
                        .insert(id.clone(), cancel.clone());
                    let request = Request {
                        peer: peer.clone(),
                        cancel,
                        path,
                    };
                    let runtime = self.clone();
                    let job_id = id.clone();
                    let job = move || {
                        let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                            if request.cancelled() {
                                return Err("request cancelled".into());
                            }
                            runtime.invoke(&request, &msg, payload)
                        }))
                        .unwrap_or_else(|_| Err("Rust plugin panicked".into()));
                        request.peer.finish(&job_id, result);
                    };
                    if let Err(e) = thread::Builder::new().spawn(job) {
                        peer.finish(&id, Err(e.into()));
                    }
                }
                _ => peer.reply(failure(&id, "unsupported frame"))?,
            }
        }
        Ok(())
    }
}

pub(super) fn serve<P: Plugin>(def: Definition) -> Result<()> {
    let args: Vec<_> = std::env::args().collect();
    if args.len() < 6 || args[2] != "--id" || args[4] != "--peer" {
        return Err("expected local channel --id <id> --peer <peer>".into());
    }
    let endpoint = &args[3];
    let remote = &args[5];
    let port = args[1]
        .strip_prefix("tcp:127.0.0.1:")
        .ok_or("expected a local TCP channel")?
        .parse::<u16>()?;
    let mut stream = TcpStream::connect(("127.0.0.1", port))?;
    stream.set_nodelay(true)?;
    stream.set_write_timeout(Some(Duration::from_secs(5)))?;
    let token = std::env::var("RUTIS_CHANNEL_TOKEN")?;
    std::env::remove_var("RUTIS_CHANNEL_TOKEN");
    writeln!(stream, "{token}")?;
    let mut reader = BufReader::new(stream.try_clone()?);
    // On Windows changing the writer's timeout after try_clone can leave
    // the reader with its own deadline. Scope it to the actual hello read.
    reader
        .get_ref()
        .set_read_timeout(Some(Duration::from_secs(5)))?;
    let hello = frame(&mut reader)?.ok_or("missing hello")?;
    if hello["op"] != "hello" || hello["endpoint"] != *remote || hello["version"] != 5 {
        return Err("expected matching Rutis protocol 5 peer".into());
    }
    reader.get_ref().set_read_timeout(None)?;
    let capabilities: Vec<String> = serde_json::from_value(hello["capabilities"].clone())?;
    let tags = [
        "value-instant",
        "value-date",
        "value-time",
        "value-datetime",
        "value-uuid",
        "value-decimal",
        "value-bigint",
        "value-bytes",
        "value-map",
        "value-set",
    ];
    if def.needs.iter().any(|f| f == "tagged-values")
        && tags
            .iter()
            .any(|tag| !capabilities.iter().any(|c| c == tag))
    {
        return Err("Rust plugin requires a host with all tagged values".into());
    }
    let mut advertised = vec!["runtime", "reentrant-sync"];
    advertised.extend(tags);
    send(
        &mut stream,
        json!({"op":"hello","version":5,"endpoint":endpoint,
        "implementation":{"name":"rutis-rust-runtime","version":env!("CARGO_PKG_VERSION")},
        "capabilities":advertised}),
    )?;
    let peer = Arc::new(Peer {
        capabilities,
        exports: Mutex::default(),
        endpoint: endpoint.clone(),
        writer: Mutex::new((stream, 0)),
        waiting: Mutex::default(),
        active: Mutex::default(),
        closed: AtomicBool::new(false),
    });
    let runtime = Arc::new(Runtime::<P> {
        def,
        rows: Mutex::default(),
        hosts: Mutex::default(),
    });
    let result = runtime.read(&peer, &mut reader, remote);
    peer.stop();
    let clean = runtime.clear(&peer);
    result.and(clean)
}
