//! Canonical operation manifest and deterministic SHA-256 contract digest.

use std::collections::BTreeMap;
use std::sync::OnceLock;

use schemars::JsonSchema;
use serde::{Deserialize, Serialize};
use serde_json::Value;
use sha2::{Digest, Sha256};

use crate::dispatch::Dispatcher;
use crate::op::{OpDescriptor, OpMode, ABI_VERSION, OPS_VERSION};

/// Serializable operation entry inside [`OpsManifest`].
#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema)]
pub struct OpManifestEntry {
    pub name: String,
    pub mode: OpMode,
    pub summary: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub handle_kind: Option<String>,
    pub request_type: String,
    pub response_type: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub stream_event_type: Option<String>,
}

/// Complete schema-driven contract catalog exported by `rutis-ops`.
#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema)]
pub struct OpsManifest {
    pub abi_version: u32,
    pub ops_version: String,
    pub digest: String,
    pub ops: Vec<OpManifestEntry>,
    pub schemas: BTreeMap<String, Value>,
}

static CACHED_MANIFEST: OnceLock<(OpsManifest, String)> = OnceLock::new();

/// Return the canonical [`OpsManifest`] with deterministic key ordering and
/// SHA-256 `digest`.
pub fn manifest() -> OpsManifest {
    CACHED_MANIFEST.get_or_init(build_manifest).0.clone()
}

/// Return the canonical JSON string of [`manifest()`].
pub fn manifest_json() -> &'static str {
    &CACHED_MANIFEST.get_or_init(build_manifest).1
}

/// Return the 64-hex SHA-256 digest of the canonical operation manifest.
pub fn manifest_digest() -> String {
    CACHED_MANIFEST.get_or_init(build_manifest).0.digest.clone()
}

fn build_manifest() -> (OpsManifest, String) {
    let dispatcher = Dispatcher::new();
    let mut descriptors: Vec<OpDescriptor> = dispatcher.descriptors();
    descriptors.sort_by(|a, b| a.name.cmp(b.name));

    let mut schemas = BTreeMap::new();
    let mut ops = Vec::with_capacity(descriptors.len());

    for desc in descriptors {
        insert_schema(&mut schemas, desc.request.name, (desc.request.schema)());
        insert_schema(&mut schemas, desc.response.name, (desc.response.schema)());
        if let Some(ev) = desc.stream_event {
            insert_schema(&mut schemas, ev.name, (ev.schema)());
        }
        ops.push(OpManifestEntry {
            name: desc.name.to_owned(),
            mode: desc.mode,
            summary: desc.summary.to_owned(),
            handle_kind: desc.handle_kind.map(str::to_owned),
            request_type: desc.request.name.to_owned(),
            response_type: desc.response.name.to_owned(),
            stream_event_type: desc.stream_event.map(|t| t.name.to_owned()),
        });
    }

    let hash_target = canonicalize(serde_json::json!({
        "abi_version": ABI_VERSION,
        "ops_version": OPS_VERSION,
        "ops": &ops,
        "schemas": &schemas,
    }));
    let canonical_bytes = serde_json::to_vec(&hash_target).expect("serialize canonical manifest");
    let digest = hex_sha256(&canonical_bytes);

    let full = OpsManifest {
        abi_version: ABI_VERSION,
        ops_version: OPS_VERSION.to_owned(),
        digest,
        ops,
        schemas,
    };
    let canonical_full = canonicalize(serde_json::to_value(&full).expect("manifest to_value"));
    let json_text = serde_json::to_string(&canonical_full).expect("manifest to_string");
    (full, json_text)
}

fn insert_schema(map: &mut BTreeMap<String, Value>, name: &str, schema: schemars::Schema) {
    if !map.contains_key(name) {
        let val = serde_json::to_value(schema).expect("schema to JSON value");
        map.insert(name.to_owned(), canonicalize(val));
    }
}

fn canonicalize(value: Value) -> Value {
    match value {
        Value::Object(obj) => {
            let sorted: BTreeMap<String, Value> =
                obj.into_iter().map(|(k, v)| (k, canonicalize(v))).collect();
            let mut out = serde_json::Map::with_capacity(sorted.len());
            for (k, v) in sorted {
                out.insert(k, v);
            }
            Value::Object(out)
        }
        Value::Array(arr) => Value::Array(arr.into_iter().map(canonicalize).collect()),
        other => other,
    }
}

fn hex_sha256(bytes: &[u8]) -> String {
    let hash = Sha256::digest(bytes);
    let mut out = String::with_capacity(64);
    for b in hash {
        use std::fmt::Write;
        let _ = write!(&mut out, "{b:02x}");
    }
    out
}
