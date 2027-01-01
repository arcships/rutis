//! End-to-end process profile used by cpp/tests/rust_profile.py.
use rutis_plugin::{
    json, serve, Argument, Context, Definition, Plugin, RemoteError, Result, Tag, Value,
};
use std::{
    fs::OpenOptions,
    future,
    io::Write,
    sync::atomic::{AtomicUsize, Ordering},
    thread,
    time::Duration,
};
struct Lab {
    count: AtomicUsize,
}
fn note(s: &str) -> Result<()> {
    writeln!(
        OpenOptions::new().create(true).append(true).open("ticks")?,
        "{s}"
    )?;
    Ok(())
}

impl Plugin for Lab {
    fn define() -> Definition {
        Definition::new("rustlab")
            .provide(
                "lab",
                &[
                    "echo", "plain", "callback", "send", "object", "issue", "numbers", "publish",
                    "broken", "timers", "arm",
                ],
            )
            .provide_async("lab", &["later", "hang"])
            .require("clock")
            .optional("absent")
            .on("route")
            .on("vote")
            .on("rust-event")
            .needs("tagged-values")
            .needs("callbacks")
            .needs("remote-objects")
            .needs("waterfall")
            .needs("managed-timers")
    }
    fn load(ctx: &Context<'_>, _: Value) -> Result<Self> {
        if !ctx.has("clock") || ctx.has("absent") {
            return Err("wrong imports".into());
        }
        if ctx.id() == "worker" {
            ctx.effect(|| {
                let _ = note("cleanup");
            });
            let handle = ctx.timeout(Duration::from_millis(300), |_| note("cancelled-fired"))?;
            assert!(handle.cancel());
            assert!(!handle.cancel());
            ctx.timeout(Duration::from_millis(1), |_| note("once"))?;
            ctx.timeout(Duration::from_millis(2), |_| Err("probe failure".into()))?;
            let mut times = 0;
            ctx.interval(Duration::from_millis(4), move |ctx, stop| {
                times += 1;
                note("start")?;
                ctx.wait(async {
                    thread::sleep(Duration::from_millis(16));
                    Ok(())
                })?;
                note("end")?;
                if times == 3 {
                    assert!(stop.cancel());
                    assert!(!stop.cancel());
                    note("retired")?;
                }
                Ok(())
            })?;
        }
        Ok(Self {
            count: AtomicUsize::new(0),
        })
    }
    fn call_arguments(
        &self,
        ctx: &Context<'_>,
        _: &str,
        method: &str,
        args: &[Argument],
    ) -> Result<Argument> {
        match method {
            "plain" => Ok(ctx.call("clock", "now", json!([]))?.into()),
            "echo" => Ok(args[0].clone()),
            "numbers" => Ok(Argument::List(vec![
                Argument::Tagged(Tag::BigInt, "98765432101234567890123456789".into()),
                Argument::Map(vec![
                    (json!(1).into(), json!("number").into()),
                    (json!("1").into(), json!("text").into()),
                ]),
                Argument::Set(vec![json!("blue").into(), json!("yellow").into()]),
            ])),
            "callback" => args[0].reference()?.call(ctx, &[json!(41).into()]),
            "object" => args[0]
                .reference()?
                .method(ctx, "plus", &[json!(41).into()]),
            "send" => ctx.call_arguments(
                "clock",
                "invoke",
                &[ctx.callback(|_, args| {
                    Ok(json!(args[0].to_json()?.as_i64().ok_or("missing number")? + 1).into())
                })],
            ),
            "issue" => Ok(ctx.callback(|_, args| Ok(args[0].clone()))),
            "publish" => ctx.dispatch_arguments(
                "python-event",
                args[0].to_json()?.as_str().ok_or("expected mode")?,
                &args[1..],
            ),
            "broken" => Err(RemoteError::named("LabError", "intentional").into()),
            "timers" => Ok(json!(ctx.active_timers()).into()),
            "arm" => {
                ctx.interval(Duration::from_millis(1), |ctx, _| {
                    note("in-flight")?;
                    let result: Result<()> = ctx.wait(future::pending());
                    if result.is_err() && ctx.cancelled() {
                        note("cancelled")?
                    }
                    result
                })?;
                Ok(json!(true).into())
            }
            _ => Err("unknown method".into()),
        }
    }
    async fn call_async(
        &self,
        _ctx: &Context<'_>,
        _: &str,
        method: &str,
        _args: &[Argument],
    ) -> Result<Argument> {
        if method == "hang" {
            note("in-call")?;
            return future::pending().await;
        }
        Ok(json!(self.count.fetch_add(1, Ordering::Relaxed) + 1).into())
    }
    fn event_arguments(&self, ctx: &Context<'_>, name: &str, _: &[Argument]) -> Result<Argument> {
        if ctx.id() == "healthy" {
            return if name == "route" {
                ctx.next()
            } else {
                Ok(Argument::Undefined)
            };
        }
        match name {
            "route" => Ok(json!(format!(
                "rust/{}",
                ctx.next()?.to_json()?.as_str().ok_or("expected tail")?
            ))
            .into()),
            "vote" => Ok(json!("vote").into()),
            _ => {
                note("event")?;
                Ok(Argument::Undefined)
            }
        }
    }
}
fn main() -> Result<()> {
    serve::<Lab>()
}
