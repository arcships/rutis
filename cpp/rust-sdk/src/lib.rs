//! One compiled plugin per executable, one Rust value per loaded instance.
//! All runtime and service traffic is brokered by the Rutis host.
pub mod native;
pub use native::{NativeContext, NativePlugin};
mod argument;
mod timers;
mod wire;
pub use argument::{Argument, Reference, RemoteError, Tag};
pub use serde_json::{json, Value};
use std::collections::BTreeMap;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
pub use timers::Timer;

pub type Error = Box<dyn std::error::Error + Send + Sync>;
pub type Result<T> = std::result::Result<T, Error>;
pub const PLUGIN_API: u32 = 3;
pub const RUNTIME: &str = "rutis-rust-runtime:1";

/// Features can be checked by package managers without loading a library.
pub const PROCESS_FEATURES: &[&str] = &[
    "dependencies",
    "optional",
    "sync",
    "async",
    "events",
    "waterfall",
    "cancellation",
    "managed-timers",
    "tagged-values",
    "callbacks",
    "remote-objects",
    "named-errors",
];
pub const NATIVE_FEATURES: &[&str] = &[
    "dependencies",
    "optional",
    "sync",
    "events",
    "waterfall",
    "cancellation",
    "state-migration",
];

/// This declaration supplies both --rutis-manifest and rows.schema.
pub struct Definition {
    name: String,
    provides: BTreeMap<String, BTreeMap<String, &'static str>>,
    inject: Vec<String>,
    optional: Vec<String>,
    listeners: Vec<String>,
    needs: Vec<String>,
    config: Value,
}

impl Definition {
    pub fn new(name: &str) -> Self {
        Self {
            name: name.into(),
            provides: BTreeMap::new(),
            inject: vec![],
            optional: vec![],
            listeners: vec![],
            needs: vec![],
            config: Value::Null,
        }
    }
    pub fn provide(mut self, service: &str, methods: &[&str]) -> Self {
        let exports = self.provides.entry(service.into()).or_default();
        for method in methods {
            assert!(
                exports.insert((*method).into(), "sync").is_none(),
                "duplicate method: {service}.{method}"
            );
        }
        self
    }
    /// The caller receives an awaitable. The request remains cancellable.
    pub fn provide_async(mut self, service: &str, methods: &[&str]) -> Self {
        self = self.needs("async");
        let exports = self.provides.entry(service.into()).or_default();
        for method in methods {
            assert!(
                exports.insert((*method).into(), "async").is_none(),
                "duplicate method: {service}.{method}"
            );
        }
        self
    }
    pub fn needs(mut self, capability: &str) -> Self {
        if !self.needs.iter().any(|n| n == capability) {
            self.needs.push(capability.into())
        }
        self
    }
    fn validate(&self, native: bool) -> Result<()> {
        let available = if native {
            NATIVE_FEATURES
        } else {
            PROCESS_FEATURES
        };
        for feature in &self.needs {
            if !available.contains(&feature.as_str()) {
                let why = if native && PROCESS_FEATURES.contains(&feature.as_str()) {
                    "unsupported by native Rust ABI 1, publish as a Rust process plugin"
                } else {
                    "unsupported by this Rust SDK profile"
                };
                return Err(format!("{}: {feature}: {why}", self.name).into());
            }
        }
        Ok(())
    }
    pub fn require(mut self, service: &str) -> Self {
        self.inject.push(service.into());
        self
    }
    pub fn optional(mut self, service: &str) -> Self {
        self.optional.push(service.into());
        self
    }
    pub fn on(mut self, event: &str) -> Self {
        self.listeners.push(event.into());
        self
    }
    pub fn schema(mut self, config: Value) -> Self {
        self.config = config;
        self
    }
    fn describe(&self) -> Value {
        json!({"provides":self.provides,"inject":self.inject,"optional":self.optional,"config":self.config})
    }
    fn manifest(&self) -> Value {
        let os = std::env::consts::OS;
        let arch = std::env::consts::ARCH;
        let abi = if cfg!(all(target_os = "linux", target_env = "musl")) {
            "-musl"
        } else if cfg!(target_os = "linux") {
            "-gnu"
        } else {
            ""
        };
        json!({"manifest":1,"pluginApi":PLUGIN_API,"protocol":5,"runtime":RUNTIME,
               "sdk":env!("CARGO_PKG_VERSION"),"capabilities":PROCESS_FEATURES,"requires":self.needs,"platform":format!("{os}/{arch}{abi}"),
               "plugins":{(self.name.clone()):self.describe()}})
    }
}

/// Service calls can overlap. Use ordinary Rust synchronization for mutable
/// state. Never hold a non-reentrant lock across an outbound call.
pub trait Plugin: Sized + Send + Sync + 'static {
    fn define() -> Definition;
    fn load(ctx: &Context<'_>, config: Value) -> Result<Self>;
    fn call(
        &self,
        _ctx: &Context<'_>,
        service: &str,
        method: &str,
        _args: &[Value],
    ) -> Result<Value> {
        Err(format!("unknown method: {service}.{method}").into())
    }
    /// Override for tagged values, callback parameters or object proxies.
    fn call_arguments(
        &self,
        ctx: &Context<'_>,
        service: &str,
        method: &str,
        args: &[Argument],
    ) -> Result<Argument> {
        let data = Argument::json_args(args)?;
        self.call(ctx, service, method, &data).map(Argument::Data)
    }
    fn call_async(
        &self,
        ctx: &Context<'_>,
        service: &str,
        method: &str,
        args: &[Argument],
    ) -> impl std::future::Future<Output = Result<Argument>> {
        async move { self.call_arguments(ctx, service, method, args) }
    }
    fn event_arguments(
        &self,
        ctx: &Context<'_>,
        name: &str,
        args: &[Argument],
    ) -> Result<Argument> {
        let data = Argument::json_args(args)?;
        self.event(ctx, name, &data).map(Argument::Data)
    }
    fn event(&self, _ctx: &Context<'_>, _name: &str, _args: &[Value]) -> Result<Value> {
        Ok(Value::Null)
    }
    /// Runs once after the final in-flight method releases the instance.
    fn unload(&mut self) {}
}

type Cleanup = Box<dyn FnOnce() + Send>;
struct Lifetime {
    id: String,
    key: String,
    imports: BTreeMap<String, String>,
    closed: AtomicBool,
    effects: Mutex<Vec<Cleanup>>,
    timers: Arc<timers::Timers>,
}
impl Drop for Lifetime {
    fn drop(&mut self) {
        self.timers.stop();
        for cleanup in self
            .effects
            .get_mut()
            .unwrap_or_else(|e| e.into_inner())
            .drain(..)
            .rev()
        {
            let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(cleanup));
        }
    }
}

pub struct Context<'a> {
    life: &'a Arc<Lifetime>,
    request: &'a wire::Request,
    next: Option<&'a Argument>,
}
impl Context<'_> {
    pub fn id(&self) -> &str {
        &self.life.id
    }
    pub fn cancelled(&self) -> bool {
        self.life.closed.load(Ordering::Acquire) || self.request.cancelled()
    }
    pub fn effect(&self, cleanup: impl FnOnce() + Send + 'static) {
        self.life.effects.lock().unwrap().push(Box::new(cleanup));
    }
    pub fn has(&self, name: &str) -> bool {
        self.life.imports.contains_key(name)
    }
    pub fn call(&self, name: &str, method: &str, args: Value) -> Result<Value> {
        if self.cancelled() {
            return Err("instance cancelled".into());
        }
        if !args.is_array() {
            return Err("arguments must be an array".into());
        }
        let target = self
            .life
            .imports
            .get(name)
            .ok_or_else(|| format!("unavailable service: {name}"))?;
        self.request.invoke(target, method, args)
    }
    pub fn dispatch(&self, name: &str, mode: &str, args: Value) -> Result<Value> {
        if self.cancelled() {
            return Err("instance cancelled".into());
        }
        if !args.is_array()
            || !matches!(mode, "emit" | "serial" | "parallel" | "bail" | "waterfall")
        {
            return Err("invalid event arguments or mode".into());
        }
        self.request.invoke(
            "",
            "events.dispatch",
            json!([{"row":self.life.key,"mode":mode,"name":name,"args":args}]),
        )
    }
    pub fn emit(&self, name: &str, args: Value) -> Result<()> {
        self.dispatch(name, "emit", args).map(|_| ())
    }
}

pub fn serve<P: Plugin>() -> Result<()> {
    let def = P::define();
    if std::env::args_os().nth(1).as_deref() == Some(std::ffi::OsStr::new("--rutis-manifest")) {
        println!("{}", def.manifest());
        return Ok(());
    }
    def.validate(false)?;
    wire::serve::<P>(def)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn one_source_of_method_shapes() {
        let d = Definition::new("greeter")
            .provide("hello", &["read"])
            .require("text")
            .optional("other");
        let m = d.manifest();
        assert_eq!(m["plugins"]["greeter"], d.describe());
        assert_eq!(m["pluginApi"], 3);
        assert_eq!(m["protocol"], 5);
        assert_eq!(m["plugins"]["greeter"]["provides"]["hello"]["read"], "sync");
    }
    #[test]
    fn profile_mismatch_is_diagnosed() {
        let d = Definition::new("live").needs("async").needs("async");
        assert!(d.validate(false).is_ok());
        assert_eq!(d.manifest()["requires"], json!(["async"]));
        assert!(d
            .validate(true)
            .unwrap_err()
            .to_string()
            .contains("publish as a Rust process plugin"));
        assert!(Definition::new("live")
            .needs("state-migration")
            .validate(false)
            .is_err());
        assert!(Definition::new("live")
            .needs("unsupported")
            .validate(true)
            .is_err());
    }
    #[test]
    fn cleanup_is_lifo_even_after_failure() {
        let log = std::sync::Arc::new(Mutex::new(vec![]));
        let life = Lifetime {
            id: "a".into(),
            key: "r1".into(),
            imports: BTreeMap::new(),
            closed: false.into(),
            effects: Mutex::new(vec![]),
            timers: Arc::default(),
        };
        for n in 0..3 {
            let log = log.clone();
            life.effects.lock().unwrap().push(Box::new(move || {
                log.lock().unwrap().push(n);
                if n == 1 {
                    panic!("broken cleanup")
                }
            }));
        }
        drop(life);
        assert_eq!(*log.lock().unwrap(), [2, 1, 0]);
    }
}
