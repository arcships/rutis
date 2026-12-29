//! One compiled plugin per executable, one Rust value per loaded instance.
//! All runtime and service traffic is brokered by the Rutis host.
pub mod native;
pub use native::{NativeContext, NativePlugin};
mod wire;
pub use serde_json::{json, Value};
use std::collections::BTreeMap;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;

pub type Error = Box<dyn std::error::Error + Send + Sync>;
pub type Result<T> = std::result::Result<T, Error>;
pub const PLUGIN_API: u32 = 3;
pub const RUNTIME: &str = "rutis-rust-runtime:1";

/// This declaration supplies both --rutis-manifest and rows.schema.
pub struct Definition {
    name: String,
    provides: BTreeMap<String, BTreeMap<String, &'static str>>,
    inject: Vec<String>,
    optional: Vec<String>,
    listeners: Vec<String>,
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
               "sdk":env!("CARGO_PKG_VERSION"),"platform":format!("{os}/{arch}{abi}"),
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
}
impl Drop for Lifetime {
    fn drop(&mut self) {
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
    life: &'a Lifetime,
    request: &'a wire::Request,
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
        if !args.is_array() || !matches!(mode, "emit" | "serial" | "parallel" | "bail") {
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
    fn cleanup_is_lifo_even_after_failure() {
        let log = std::sync::Arc::new(Mutex::new(vec![]));
        let life = Lifetime {
            id: "a".into(),
            key: "r1".into(),
            imports: BTreeMap::new(),
            closed: false.into(),
            effects: Mutex::new(vec![]),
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
