//! Opaque monotonic handle registry with per-owner isolation.

use std::collections::HashMap;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, RwLock};

use schemars::JsonSchema;
use serde::{Deserialize, Serialize};
use tokio_util::sync::CancellationToken;

use crate::channel::ManagedChannel;
use crate::envelope::OpsError;
use crate::host_ops::ManagedHost;

/// Opaque 64-bit handle identifier.
///
/// Serializes as a decimal string on JSON wire (`"0"`, `"9007199254740993"`) so
/// IEEE-754 double-only JSON parsers (JavaScript) preserve all 64 bits; accepts
/// either decimal string or unsigned integer on deserialization.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct HandleId(pub u64);

impl HandleId {
    /// Reserved global target (`0`) for operations that do not act on an
    /// existing instance (`system.ping`, `host.start`, `channel.*`, `abort.create`).
    pub const GLOBAL: Self = Self(0);
}

impl Serialize for HandleId {
    fn serialize<S: serde::Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        serializer.serialize_str(&self.0.to_string())
    }
}

impl<'de> Deserialize<'de> for HandleId {
    fn deserialize<D: serde::Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        struct Visitor;
        impl serde::de::Visitor<'_> for Visitor {
            type Value = HandleId;

            fn expecting(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
                f.write_str("a u64 decimal string or unsigned integer handle id")
            }

            fn visit_u64<E: serde::de::Error>(self, v: u64) -> Result<Self::Value, E> {
                Ok(HandleId(v))
            }

            fn visit_str<E: serde::de::Error>(self, v: &str) -> Result<Self::Value, E> {
                v.parse::<u64>().map(HandleId).map_err(E::custom)
            }
        }
        deserializer.deserialize_any(Visitor)
    }
}

impl JsonSchema for HandleId {
    fn schema_name() -> std::borrow::Cow<'static, str> {
        std::borrow::Cow::Borrowed("HandleId")
    }

    fn json_schema(_gen: &mut schemars::SchemaGenerator) -> schemars::Schema {
        schemars::json_schema!({
            "type": "string",
            "pattern": "^[0-9]+$",
            "description": "Opaque 64-bit handle identifier encoded as a decimal string."
        })
    }
}

/// Isolation domain owning handles inside a [`HandleRegistry`].
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct Owner(pub u64);

impl Owner {
    /// Default process-wide owner used by C ABI callers.
    pub const DEFAULT: Self = Self(0);
}

/// Kind of kernel object stored behind a [`HandleId`].
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub enum HandleKind {
    Host,
    Channel,
    Abort,
}

impl HandleKind {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Host => "Host",
            Self::Channel => "Channel",
            Self::Abort => "Abort",
        }
    }
}

/// Live object stored in [`HandleRegistry`].
#[derive(Clone)]
pub enum Entry {
    Host(Arc<ManagedHost>),
    Channel(Arc<ManagedChannel>),
    Abort(CancellationToken),
}

impl Entry {
    pub const fn kind(&self) -> HandleKind {
        match self {
            Self::Host(_) => HandleKind::Host,
            Self::Channel(_) => HandleKind::Channel,
            Self::Abort(_) => HandleKind::Abort,
        }
    }
}

struct Record {
    owner: Owner,
    entry: Entry,
}

/// Thread-safe monotonic handle table enforcing [`Owner`] isolation and
/// lock-free resource teardown.
pub struct HandleRegistry {
    next_id: AtomicU64,
    next_owner: AtomicU64,
    entries: RwLock<HashMap<HandleId, Record>>,
}

impl Default for HandleRegistry {
    fn default() -> Self {
        Self::new()
    }
}

impl HandleRegistry {
    pub fn new() -> Self {
        Self {
            next_id: AtomicU64::new(1),
            next_owner: AtomicU64::new(1),
            entries: RwLock::new(HashMap::new()),
        }
    }

    pub fn next_owner(&self) -> Owner {
        Owner(self.next_owner.fetch_add(1, Ordering::Relaxed))
    }

    pub fn insert(&self, owner: Owner, entry: Entry) -> HandleId {
        let id = HandleId(self.next_id.fetch_add(1, Ordering::Relaxed));
        self.entries
            .write()
            .unwrap()
            .insert(id, Record { owner, entry });
        id
    }

    fn lookup(&self, owner: Owner, id: HandleId, expected: HandleKind) -> Result<Entry, OpsError> {
        let guard = self.entries.read().unwrap();
        let Some(rec) = guard.get(&id) else {
            return Err(not_found(id));
        };
        if rec.owner != owner {
            // Identical response to a missing handle so foreign owners learn nothing.
            return Err(not_found(id));
        }
        let actual = rec.entry.kind();
        if actual != expected {
            return Err(OpsError::invalid_handle(
                format!(
                    "handle {} has kind {}, expected {}",
                    id.0,
                    actual.as_str(),
                    expected.as_str()
                ),
                Some(serde_json::json!({
                    "expected": expected.as_str(),
                    "actual": actual.as_str(),
                })),
            ));
        }
        Ok(rec.entry.clone())
    }

    pub fn get_host(&self, owner: Owner, id: HandleId) -> Result<Arc<ManagedHost>, OpsError> {
        match self.lookup(owner, id, HandleKind::Host)? {
            Entry::Host(host) => Ok(host),
            _ => unreachable!(),
        }
    }

    pub fn get_channel(&self, owner: Owner, id: HandleId) -> Result<Arc<ManagedChannel>, OpsError> {
        match self.lookup(owner, id, HandleKind::Channel)? {
            Entry::Channel(ch) => Ok(ch),
            _ => unreachable!(),
        }
    }

    pub fn get_abort(&self, owner: Owner, id: HandleId) -> Result<CancellationToken, OpsError> {
        match self.lookup(owner, id, HandleKind::Abort)? {
            Entry::Abort(tok) => Ok(tok),
            _ => unreachable!(),
        }
    }

    /// Remove `id` and extract its underlying [`rutis_bridge::Channel`] (used
    /// when mounting an in-process Rust `Session` directly onto a channel handle).
    pub fn take_raw_channel(
        &self,
        owner: Owner,
        id: HandleId,
    ) -> Result<rutis_bridge::Channel, OpsError> {
        let ch = self.get_channel(owner, id)?;
        let raw = ch.take_channel()?;
        let _ = self.drop_handle(owner, id);
        Ok(raw)
    }

    /// Idempotently remove `id` if owned by `owner`. Returns the removed entry
    /// so its destructor runs outside the registry lock.
    pub fn drop_handle(&self, owner: Owner, id: HandleId) -> Option<Entry> {
        if id == HandleId::GLOBAL {
            return None;
        }
        let mut guard = self.entries.write().unwrap();
        if guard.get(&id).is_none_or(|rec| rec.owner != owner) {
            return None;
        }
        guard.remove(&id).map(|rec| rec.entry)
    }

    /// Remove and return every handle belonging to `owner` without holding the
    /// lock while entries drop.
    pub fn release_owner(&self, owner: Owner) -> Vec<(HandleId, Entry)> {
        let mut guard = self.entries.write().unwrap();
        let ids: Vec<HandleId> = guard
            .iter()
            .filter_map(|(&id, rec)| (rec.owner == owner).then_some(id))
            .collect();
        ids.into_iter()
            .filter_map(|id| guard.remove(&id).map(|rec| (id, rec.entry)))
            .collect()
    }

    pub fn len(&self) -> usize {
        self.entries.read().unwrap().len()
    }

    pub fn is_empty(&self) -> bool {
        self.entries.read().unwrap().is_empty()
    }
}

fn not_found(id: HandleId) -> OpsError {
    OpsError::invalid_handle(format!("unknown or released handle {}", id.0), None)
}
