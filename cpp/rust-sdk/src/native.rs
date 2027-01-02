//! In-process API. A frame and all host handles expire when the entry returns.
//! State belongs to a host instance and crosses generations as data only.
use super::{json, Definition, Result, Value};
use std::ffi::{c_char, c_void, CStr, CString};
use std::ptr::null;

// Keep in sync with rutis/module.hpp, API 1. The symbol is versioned too.
#[repr(C)]
#[doc(hidden)]
pub struct Frame {
    owner: *mut c_void,
    dispatch: unsafe extern "C" fn(*mut c_void, i32, *const c_char, *const c_char, i64, i64) -> i64,
    phase: i32,
    target: *const c_char,
    operation: *const c_char,
}
#[repr(i32)]
#[derive(Clone, Copy)]
enum Op {
    Require = 0,
    Optional = 1,
    Provide = 2,
    Schema = 3,
    Subscribe = 4,
    Config = 5,
    State = 6,
    Save = 7,
    Previous = 8,
    Version = 9,
    Arg = 10,
    Call = 19,
    Emit = 20,
    Reply = 21,
    Error = 22,
    Cancelled = 23,
    Parse = 24,
    Dump = 25,
    Has = 28,
    Id = 32,
    Api = 33,
    Count = 34,
    Next = 43,
    Failed = 44,
}
impl Frame {
    fn raw(&self, op: Op, a: Option<&CStr>, b: Option<&CStr>, x: i64) -> i64 {
        // SAFETY: the host owns this frame and synchronously consumes both strings.
        unsafe {
            (self.dispatch)(
                self.owner,
                op as i32,
                a.map_or(null(), CStr::as_ptr),
                b.map_or(null(), CStr::as_ptr),
                x,
                0,
            )
        }
    }
    fn send(&self, op: Op, a: Option<&str>, b: Option<&str>, x: i64) -> Result<i64> {
        let a = a.map(CString::new).transpose()?;
        let b = b.map(CString::new).transpose()?;
        let value = self.raw(op, a.as_deref(), b.as_deref(), x);
        if self.raw(Op::Failed, None, None, 0) != 0 {
            return Err("host callback failed".into());
        }
        Ok(value)
    }
    fn get(&self, op: Op) -> Result<i64> {
        self.send(op, None, None, 0)
    }
    fn text(&self, p: *const c_char) -> Result<&str> {
        if p.is_null() {
            return Err("null module string".into());
        }
        // SAFETY: only used for host strings borrowed for this entry.
        Ok(unsafe { CStr::from_ptr(p) }.to_str()?)
    }
    fn read(&self, slot: i64) -> Result<Value> {
        let p = self.send(Op::Dump, None, None, slot)? as *const c_char;
        Ok(serde_json::from_str(self.text(p)?)?)
    }
    fn write(&self, value: &Value) -> Result<i64> {
        self.send(Op::Parse, Some(&serde_json::to_string(value)?), None, 0)
    }
    fn declare<P: NativePlugin>(&self) -> Result<()> {
        let def = P::define();
        def.validate(true)?;
        if self.text(self.target)? != def.name {
            return Err("native Rust module name mismatch".into());
        }
        self.send(Op::Version, None, None, P::STATE_VERSION.into())?;
        for service in def.inject {
            self.send(Op::Require, Some(&service), None, 0)?;
        }
        for service in def.optional {
            self.send(Op::Optional, Some(&service), None, 0)?;
        }
        for (service, methods) in def.provides {
            for method in methods.keys() {
                self.send(Op::Provide, Some(&service), Some(method), 0)?;
            }
        }
        for event in def.listeners {
            self.send(Op::Subscribe, Some(&event), None, 0)?;
        }
        if !def.config.is_null() {
            self.send(Op::Schema, Some(&def.config.to_string()), None, 0)?;
        }
        Ok(())
    }
    fn run<P: NativePlugin>(&self) -> Result<()> {
        if self.get(Op::Api)? != 1 {
            return Err("expected Module API 1".into());
        }
        let ctx = NativeContext(self);
        match self.phase {
            0 => self.declare::<P>()?,
            1 => {
                let from = ctx.previous_version()?;
                let state = P::migrate(from, ctx.state()?)?;
                ctx.save(state)?;
                P::start(&ctx)?;
            }
            2 | 3 => {
                let name = self.text(self.target)?;
                let args = (0..self.get(Op::Count)?)
                    .map(|i| self.read(self.send(Op::Arg, None, None, i)?))
                    .collect::<Result<Vec<_>>>()?;
                let value = if self.phase == 2 {
                    P::call(&ctx, name, self.text(self.operation)?, &args)?
                } else {
                    P::event(&ctx, name, &args)?
                };
                self.send(Op::Reply, None, None, self.write(&value)?)?;
            }
            4 => P::stop(&ctx)?,
            _ => return Err("unsupported native phase".into()),
        }
        Ok(())
    }
}

/// The borrowed context cannot be retained or passed to a background worker.
pub struct NativeContext<'a>(&'a Frame);
impl NativeContext<'_> {
    pub fn id(&self) -> Result<&str> {
        self.0.text(self.0.get(Op::Id)? as *const c_char)
    }
    pub fn cancelled(&self) -> bool {
        self.0.raw(Op::Cancelled, None, None, 0) != 0
    }
    pub fn previous_version(&self) -> Result<u32> {
        Ok(self.0.get(Op::Previous)? as u32)
    }
    pub fn config(&self) -> Result<Value> {
        self.0.read(self.0.get(Op::Config)?)
    }
    pub fn state(&self) -> Result<Value> {
        self.0.read(self.0.get(Op::State)?)
    }
    /// Staged until this entry succeeds. The host serializes calls per instance.
    pub fn save(&self, state: Value) -> Result<()> {
        self.0.send(Op::Save, None, None, self.0.write(&state)?)?;
        Ok(())
    }
    pub fn has(&self, service: &str) -> Result<bool> {
        Ok(self.0.send(Op::Has, Some(service), None, 0)? != 0)
    }
    fn invoke(&self, op: Op, a: &str, b: &str, args: Value) -> Result<Value> {
        if !args.is_array() {
            return Err("expected argument array".into());
        }
        self.0
            .read(self.0.send(op, Some(a), Some(b), self.0.write(&args)?)?)
    }
    pub fn call(&self, service: &str, method: &str, args: Value) -> Result<Value> {
        self.invoke(Op::Call, service, method, args)
    }
    pub fn dispatch(&self, event: &str, mode: &str, args: Value) -> Result<Value> {
        self.invoke(Op::Emit, event, mode, args)
    }
    pub fn emit(&self, event: &str, args: Value) -> Result<()> {
        self.dispatch(event, "emit", args)?;
        Ok(())
    }
    pub fn next(&self) -> Result<Value> {
        self.0.read(self.0.get(Op::Next)?)
    }
}

/// The host owns one versioned snapshot per instance. No Rust object crosses images.
pub trait NativePlugin {
    const STATE_VERSION: u32 = 1;
    fn define() -> Definition;
    fn migrate(previous: u32, state: Value) -> Result<Value> {
        if previous == 0 || previous == Self::STATE_VERSION {
            Ok(state)
        } else {
            Err("unsupported state version".into())
        }
    }
    fn start(_ctx: &NativeContext) -> Result<()> {
        Ok(())
    }
    fn call(_ctx: &NativeContext, _service: &str, _method: &str, _args: &[Value]) -> Result<Value> {
        Err("unknown native method".into())
    }
    fn event(_ctx: &NativeContext, _name: &str, _args: &[Value]) -> Result<Value> {
        Ok(Value::Null)
    }
    fn stop(_ctx: &NativeContext) -> Result<()> {
        Ok(())
    }
}

#[doc(hidden)]
pub fn manifest<P: NativePlugin>() -> CString {
    let d = P::define();
    let mut info = d.manifest();
    info.as_object_mut().unwrap().remove("protocol");
    info["capabilities"] = json!(crate::NATIVE_FEATURES);
    info["runtime"] = json!("rutis-rust-native:1");
    info["moduleApi"] = json!(1);
    info["stateVersion"] = json!(P::STATE_VERSION);
    CString::new(info.to_string()).unwrap()
}

#[doc(hidden)]
/// # Safety
/// Only the C++ host may pass a live, matching Module API 1 frame here.
pub unsafe fn enter<P: NativePlugin>(ptr: *const Frame) -> i32 {
    if ptr.is_null() {
        return 0;
    }
    let frame = unsafe { &*ptr };
    let result = std::panic::catch_unwind(|| frame.run::<P>().map_err(|e| e.to_string()));
    let reason = match result {
        Ok(Ok(())) => return 1,
        Ok(Err(msg)) => msg,
        Err(panic) => {
            // A panic_any payload can itself panic in Drop. Only leak such a
            // second payload, never let an unwind escape the C boundary.
            if let Err(nested) =
                std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| drop(panic)))
            {
                std::mem::forget(nested);
            }
            "native Rust plugin panicked".into()
        }
    };
    let msg = CString::new(reason.replace('\0', "\\0")).unwrap();
    frame.raw(Op::Error, Some(&msg), None, 0);
    1
}

/// Export the versioned C entry and a read-only author-side manifest.
#[macro_export]
macro_rules! export_native {
    ($ty:ty) => {
        #[no_mangle]
        pub unsafe extern "C" fn rutis_native_v1(frame: *const $crate::native::Frame) -> i32 {
            unsafe { $crate::native::enter::<$ty>(frame) }
        }
        #[no_mangle]
        pub extern "C" fn rutis_native_manifest_v1() -> *const std::ffi::c_char {
            static INFO: std::sync::OnceLock<std::ffi::CString> = std::sync::OnceLock::new();
            std::panic::catch_unwind(|| {
                INFO.get_or_init(|| $crate::native::manifest::<$ty>())
                    .as_ptr()
            })
            .unwrap_or(std::ptr::null())
        }
    };
}

#[cfg(test)]
mod tests {
    use super::*;
    struct Example;
    impl NativePlugin for Example {
        const STATE_VERSION: u32 = 2;
        fn define() -> Definition {
            Definition::new("example").provide("example", &["read"])
        }
    }

    #[test]
    #[cfg(target_pointer_width = "64")]
    fn module_v1_frame_and_dispatch() {
        use std::mem::{align_of, offset_of, size_of};
        assert_eq!((size_of::<Frame>(), align_of::<Frame>()), (40, 8));
        assert_eq!(
            [
                offset_of!(Frame, owner),
                offset_of!(Frame, dispatch),
                offset_of!(Frame, phase),
                offset_of!(Frame, target),
                offset_of!(Frame, operation),
            ],
            [0, 8, 16, 24, 32]
        );
        use Op::*;
        let ops = [
            Require, Optional, Provide, Schema, Subscribe, Config, State, Save, Previous, Version,
            Arg, Call, Emit, Reply, Error, Cancelled, Parse, Dump, Has, Id, Api, Count, Next,
            Failed,
        ];
        assert_eq!(
            ops.map(|op| op as i32),
            [
                0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 19, 20, 21, 22, 23, 24, 25, 28, 32, 33, 34, 43,
                44
            ]
        );
        // Exercise the actual entry and callback with an unsupported host API.
        unsafe extern "C" fn send(
            owner: *mut c_void,
            op: i32,
            a: *const c_char,
            _: *const c_char,
            _: i64,
            _: i64,
        ) -> i64 {
            if op == 22 {
                // SAFETY: the test owns the string and Error supplies a C string.
                unsafe {
                    *owner.cast::<String>() = CStr::from_ptr(a).to_string_lossy().into_owned()
                };
            }
            if op == 33 {
                99
            } else {
                0
            }
        }
        let mut error = String::new();
        let frame = Frame {
            owner: std::ptr::from_mut(&mut error).cast(),
            dispatch: send,
            phase: 0,
            target: null(),
            operation: null(),
        };
        // SAFETY: the frame and its error sink outlive enter.
        assert_eq!(unsafe { enter::<Example>(&frame) }, 1);
        assert_eq!(error, "expected Module API 1");
    }

    #[test]
    fn manifest_matches_native_profile() {
        let m: Value = serde_json::from_slice(manifest::<Example>().as_bytes()).unwrap();
        assert_eq!(m["moduleApi"], 1);
        assert_eq!(m["stateVersion"], 2);
        assert_eq!(m["plugins"]["example"], Example::define().describe());
        assert!(m.get("protocol").is_none());
    }

    #[test]
    fn default_migration_rejects_unrecognized_state() {
        let saved = json!({"n":42});
        assert_eq!(Example::migrate(2, saved.clone()).unwrap(), saved);
        assert!(Example::migrate(1, saved.clone()).is_err());
        assert!(Example::migrate(3, saved).is_err());
    }
}
