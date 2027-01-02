//! Values on the process channel. A serde_json record stays data even if
//! it has fields named "type", "value", "$bytes" or "reference".
use super::{
    wire::{Peer, Request},
    *,
};
use std::{collections::VecDeque, fmt, sync::Weak};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Tag {
    Instant,
    Date,
    Time,
    DateTime,
    Uuid,
    Decimal,
    BigInt,
    Bytes,
}
impl Tag {
    fn name(self) -> &'static str {
        match self {
            Self::Instant => "instant",
            Self::Date => "date",
            Self::Time => "time",
            Self::DateTime => "datetime",
            Self::Uuid => "uuid",
            Self::Decimal => "decimal",
            Self::BigInt => "bigint",
            Self::Bytes => "bytes",
        }
    }
    fn parse(name: &str) -> Result<Self> {
        [
            Self::Instant,
            Self::Date,
            Self::Time,
            Self::DateTime,
            Self::Uuid,
            Self::Decimal,
            Self::BigInt,
            Self::Bytes,
        ]
        .into_iter()
        .find(|t| t.name() == name)
        .ok_or_else(|| format!("unsupported protocol value: {name}").into())
    }
}

/// The name and message survive a second language boundary.
#[derive(Debug)]
pub struct RemoteError {
    pub name: String,
    pub message: String,
}
impl RemoteError {
    pub fn named(name: impl Into<String>, message: impl Into<String>) -> Self {
        Self {
            name: name.into(),
            message: message.into(),
        }
    }
}
impl fmt::Display for RemoteError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.message)
    }
}
impl std::error::Error for RemoteError {}

#[derive(Clone)]
pub enum Argument {
    Data(Value),
    Undefined,
    Tagged(Tag, String),
    List(Vec<Argument>),
    Record(BTreeMap<String, Argument>),
    Map(Vec<(Argument, Argument)>),
    Set(Vec<Argument>),
    Reference(Reference),
}
impl From<Value> for Argument {
    fn from(value: Value) -> Self {
        Self::Data(value)
    }
}

type Handler = dyn Fn(&Context<'_>, &[Argument]) -> Result<Argument> + Send + Sync;
pub(super) struct Callback {
    pub(super) owner: Weak<Lifetime>,
    pub(super) call: Arc<Handler>,
}
struct Grant {
    peer: Weak<Peer>,
    raw: Value,
}
impl Drop for Grant {
    fn drop(&mut self) {
        if let Some(peer) = self.peer.upgrade() {
            peer.release(&self.raw["id"]);
        }
    }
}
#[derive(Clone)]
enum Handle {
    Remote(Arc<Grant>),
    Local(Arc<Callback>),
}
/// Clones share one remote grant. The last clone releases it once.
#[derive(Clone)]
pub struct Reference(Handle);
impl Reference {
    pub fn kind(&self) -> &str {
        match &self.0 {
            Handle::Remote(grant) => grant.raw["kind"].as_str().unwrap(),
            Handle::Local(_) => "function",
        }
    }
    fn remote(&self, req: &Request, kind: &str) -> Result<Value> {
        match &self.0 {
            Handle::Remote(grant)
                if self.kind() == kind && Weak::ptr_eq(&grant.peer, &Arc::downgrade(&req.peer)) =>
            {
                Ok(grant.raw["id"].clone())
            }
            _ => Err(format!("expected a live {kind} on this session").into()),
        }
    }
    pub fn call(&self, ctx: &Context<'_>, args: &[Argument]) -> Result<Argument> {
        if let Handle::Local(callback) = &self.0 {
            let life = callback.owner.upgrade().ok_or("callback expired")?;
            if life.closed.load(Ordering::Acquire) {
                return Err("callback expired".into());
            }
            return (callback.call)(
                &Context {
                    life: &life,
                    request: ctx.request,
                    next: None,
                },
                args,
            );
        }
        let id = self.remote(ctx.request, "function")?;
        ctx.transfer(
            json!({"op":"call","reference":id}),
            Some(Argument::List(args.to_vec())),
        )
    }
    pub fn method(&self, ctx: &Context<'_>, method: &str, args: &[Argument]) -> Result<Argument> {
        let id = self.remote(ctx.request, "object")?;
        ctx.transfer(
            json!({"op":"call","reference":id,"method":method}),
            Some(Argument::List(args.to_vec())),
        )
    }
    pub fn get(&self, ctx: &Context<'_>, property: &str) -> Result<Argument> {
        let id = self.remote(ctx.request, "object")?;
        ctx.transfer(json!({"op":"get","reference":id,"property":property}), None)
    }
    pub fn resolve(&self, ctx: &Context<'_>) -> Result<Argument> {
        let id = self.remote(ctx.request, "future")?;
        ctx.transfer(json!({"op":"await","reference":id}), None)
    }
}

impl Context<'_> {
    fn transfer(&self, msg: Value, args: Option<Argument>) -> Result<Argument> {
        if self.cancelled() {
            return Err("instance cancelled".into());
        }
        self.request.transfer(msg, args.as_ref())
    }
    pub fn callback(
        &self,
        handler: impl Fn(&Context<'_>, &[Argument]) -> Result<Argument> + Send + Sync + 'static,
    ) -> Argument {
        Argument::Reference(Reference(Handle::Local(Arc::new(Callback {
            owner: Arc::downgrade(self.life),
            call: Arc::new(handler),
        }))))
    }
    pub fn call_arguments(&self, name: &str, method: &str, args: &[Argument]) -> Result<Argument> {
        let target = self
            .life
            .imports
            .get(name)
            .ok_or_else(|| format!("unavailable service: {name}"))?;
        self.transfer(
            json!({"op":"invoke","target":target,"method":method}),
            Some(Argument::List(args.to_vec())),
        )
    }
    pub fn dispatch_arguments(
        &self,
        name: &str,
        mode: &str,
        args: &[Argument],
    ) -> Result<Argument> {
        if !matches!(mode, "emit" | "serial" | "parallel" | "bail" | "waterfall") {
            return Err("invalid event mode".into());
        }
        let event = Argument::Record(BTreeMap::from([
            ("row".into(), json!(self.life.key).into()),
            ("mode".into(), json!(mode).into()),
            ("name".into(), json!(name).into()),
            ("args".into(), Argument::List(args.to_vec())),
        ]));
        self.transfer(
            json!({"op":"invoke","target":"","method":"events.dispatch"}),
            Some(Argument::List(vec![event])),
        )
    }
    pub fn next(&self) -> Result<Argument> {
        self.next
            .ok_or_else(|| {
                RemoteError::named("WaterfallNext", "next is only available in a waterfall")
            })?
            .reference()?
            .call(self, &[])
    }
}

impl Argument {
    pub fn reference(&self) -> Result<&Reference> {
        if let Self::Reference(reference) = self {
            Ok(reference)
        } else {
            Err("expected reference".into())
        }
    }
    pub fn to_json(&self) -> Result<Value> {
        match self {
            Self::Data(value)=>Ok(value.clone()),
            Self::Undefined=>Ok(Value::Null),
            Self::List(items)=>Ok(Value::Array(Self::json_args(items)?)),
            Self::Record(items)=>items.iter().map(|(k,v)| Ok((k.clone(),v.to_json()?))).collect::<Result<serde_json::Map<_,_>>>().map(Value::Object),
            _=>Err("Rust method requires JSON data: use call_arguments or event_arguments for tagged values and references".into()),
        }
    }
    pub(super) fn json_args(args: &[Self]) -> Result<Vec<Value>> {
        args.iter().map(Self::to_json).collect()
    }
    pub(super) fn list(self) -> Result<Vec<Self>> {
        match self {
            Self::Data(Value::Array(items)) => Ok(items.into_iter().map(Self::Data).collect()),
            Self::List(items) => Ok(items),
            _ => Err("expected argument array".into()),
        }
    }
    pub(super) fn fields(self) -> Result<BTreeMap<String, Self>> {
        match self {
            Self::Data(Value::Object(items)) => {
                Ok(items.into_iter().map(|(k, v)| (k, Self::Data(v))).collect())
            }
            Self::Record(items) => Ok(items),
            _ => Err("expected argument record".into()),
        }
    }
    // Acquire a guard for every occurrence before decoding. A refused
    // argument must also release grants following it in the same frame.
    pub(super) fn decode(peer: &Arc<Peer>, wire: &Value) -> Result<Self> {
        let mut grants = VecDeque::new();
        collect(peer, wire, &mut grants);
        decode(peer, wire, &mut grants, 0)
    }
}

fn collect(peer: &Arc<Peer>, wire: &Value, grants: &mut VecDeque<Arc<Grant>>) {
    let raw = &wire["value"];
    match wire["type"].as_str() {
        Some("reference")
            if raw["home"] == false && raw["id"].as_u64().is_some_and(|id| id > 0) =>
        {
            grants.push_back(Arc::new(Grant {
                peer: Arc::downgrade(peer),
                raw: raw.clone(),
            }))
        }
        Some("list" | "set") => {
            if let Some(list) = raw.as_array() {
                for item in list {
                    collect(peer, item, grants)
                }
            }
        }
        Some("map") => {
            if let Some(list) = raw.as_array() {
                for pair in list {
                    if let Some(parts) = pair.as_array() {
                        for item in parts {
                            collect(peer, item, grants)
                        }
                    }
                }
            }
        }
        Some("record") => {
            if let Some(obj) = raw.as_object() {
                for item in obj.values() {
                    collect(peer, item, grants)
                }
            }
        }
        _ => {}
    }
}

fn decode(
    peer: &Arc<Peer>,
    wire: &Value,
    grants: &mut VecDeque<Arc<Grant>>,
    depth: usize,
) -> Result<Argument> {
    if depth > 64 {
        return Err("value nested too deep".into());
    }
    let kind = wire["type"].as_str().ok_or("missing type")?;
    if kind == "undefined" {
        return Ok(Argument::Undefined);
    }
    let value = wire.get("value").ok_or("missing protocol payload")?;
    let mut child = |item: &Value| decode(peer, item, grants, depth + 1);
    Ok(match kind {
        "data" => Argument::Data(value.clone()),
        "list" | "set" => {
            let items = value
                .as_array()
                .ok_or("invalid list or set")?
                .iter()
                .map(child)
                .collect::<Result<_>>()?;
            if kind == "set" {
                Argument::Set(items)
            } else {
                Argument::List(items)
            }
        }
        "map" => Argument::Map(
            value
                .as_array()
                .ok_or("invalid map")?
                .iter()
                .map(|pair| {
                    let pair = pair
                        .as_array()
                        .filter(|p| p.len() == 2)
                        .ok_or("invalid map entry")?;
                    Ok((child(&pair[0])?, child(&pair[1])?))
                })
                .collect::<Result<_>>()?,
        ),
        "record" => Argument::Record(
            value
                .as_object()
                .ok_or("invalid record")?
                .iter()
                .map(|(key, v)| Ok((key.clone(), child(v)?)))
                .collect::<Result<_>>()?,
        ),
        "reference" => {
            let id = value["id"]
                .as_u64()
                .filter(|id| *id > 0)
                .ok_or("invalid reference ID")?;
            let kind = value["kind"].as_str().ok_or("missing reference kind")?;
            let handle = match (kind, value["home"].as_bool()) {
                ("function", Some(true)) => Handle::Local(peer.local(id)?),
                ("function" | "object" | "future" | "plugin", Some(false)) => {
                    Handle::Remote(grants.pop_front().ok_or("missing grant")?)
                }
                _ => return Err("invalid reference".into()),
            };
            Argument::Reference(Reference(handle))
        }
        _ => Argument::Tagged(
            Tag::parse(kind)?,
            value.as_str().ok_or("invalid tagged value")?.into(),
        ),
    })
}

/// Each local export gets a distinct grant. Undo unsent grants if any
/// subsequent argument or the frame as a whole is refused.
pub(super) struct Batch<'a> {
    peer: &'a Peer,
    issued: Vec<u64>,
}
impl Drop for Batch<'_> {
    fn drop(&mut self) {
        for id in self.issued.drain(..) {
            self.peer.forget(id)
        }
    }
}
impl<'a> Batch<'a> {
    pub(super) fn new(peer: &'a Peer) -> Self {
        Self {
            peer,
            issued: vec![],
        }
    }
    pub(super) fn sent(mut self) {
        self.issued.clear()
    }
    pub(super) fn encode(&mut self, arg: &Argument, depth: usize) -> Result<Value> {
        if depth > 64 {
            return Err("value nested too deep".into());
        }
        let peer = self.peer;
        let mut encode = |item: &Argument| self.encode(item, depth + 1);
        let (kind, value) = match arg {
            Argument::Data(value) => ("data", value.clone()),
            Argument::Undefined => return Ok(json!({"type":"undefined"})),
            Argument::List(items) => (
                "list",
                Value::Array(items.iter().map(encode).collect::<Result<_>>()?),
            ),
            Argument::Record(items) => (
                "record",
                Value::Object(
                    items
                        .iter()
                        .map(|(key, v)| Ok((key.clone(), encode(v)?)))
                        .collect::<Result<_>>()?,
                ),
            ),
            Argument::Map(items) => (
                "map",
                Value::Array(
                    items
                        .iter()
                        .map(|(k, v)| Ok(Value::Array(vec![encode(k)?, encode(v)?])))
                        .collect::<Result<_>>()?,
                ),
            ),
            Argument::Set(items) => {
                peer.accepts("set")?;
                (
                    "set",
                    Value::Array(items.iter().map(encode).collect::<Result<_>>()?),
                )
            }
            Argument::Tagged(tag, s) => {
                self.peer.accepts(tag.name())?;
                (tag.name(), json!(s))
            }
            Argument::Reference(reference) => (
                "reference",
                match &reference.0 {
                    Handle::Remote(grant) => {
                        if !std::ptr::eq(grant.peer.as_ptr(), self.peer) {
                            return Err("a reference belongs to another session".into());
                        }
                        let mut raw = grant.raw.clone();
                        raw["home"] = json!(true);
                        raw
                    }
                    Handle::Local(callback) => {
                        let id = self.peer.export(callback.clone())?;
                        self.issued.push(id);
                        json!({"kind":"function","id":id,"home":false,"origin":[]})
                    }
                },
            ),
        };
        if kind == "map" {
            self.peer.accepts("map")?
        }
        Ok(json!({"type":kind,"value":value}))
    }
}
