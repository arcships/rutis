//! Unified multi-language FFI operations, embedded `Host` management, and
//! batched binary channel data plane for `rutis`.
//!
//! `rutis-ops` contains zero C pointers or language-specific FFI glue. Every
//! foreign binding (`rutis-ffi` C ABI, N-API, PyO3, cgo, Swift, JNI) shares
//! one [`dispatch::Dispatcher`], one [`handle::HandleRegistry`], one
//! [`manifest::manifest`] schema catalog, and one [`host_ops::ManagedHost`]
//! implementation over `rutis-host`, `rutis-loader`, and `rutis-bridge`.

mod catalog;
pub mod channel;
pub mod dispatch;
pub mod dto;
pub mod envelope;
pub mod fast;
pub mod frame;
pub mod handle;
pub(crate) mod host_edit;
pub mod host_ops;
pub mod inproc;
pub mod manifest;
pub mod op;
pub mod projections;
pub mod watch;
