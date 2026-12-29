//! Protocol 5, local process profile. Only the reader consumes frames.
//! Responses are routed by ID, including callbacks nested inside rows.load.
use super::*;
use std::collections::HashMap;
use std::io::{BufRead, BufReader, Read, Write};
use std::net::TcpStream;
use std::sync::{mpsc, Arc};
use std::thread;
use std::time::{Duration, Instant};

const LIMIT: usize = 16 * 1024 * 1024;
const MAX_ACTIVE: usize = 128;
type Sender = mpsc::Sender<Result<Value>>;
struct Peer {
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
fn data(v: &Value) -> Result<&Value> {
    if v["type"] == "data" {
        Ok(&v["value"])
    } else {
        Err("Rust SDK requires JSON data".into())
    }
}
fn failure(id: &str, reason: &str) -> Value {
    json!({"op":"throw","id":id,"error":{"name":"RustPluginError","message":reason}})
}
impl Peer {
    fn reply(&self, msg: Value) -> Result<()> {
        send(&mut self.writer.lock().unwrap().0, msg)
    }
    fn finish(&self, id: &str, result: Result<Value>) {
        if self.active.lock().unwrap().remove(id).is_none() {
            return;
        }
        let reply = match result {
            Ok(v) => json!({"op":"return","id":id,"value":{"type":"data","value":v}}),
            Err(e) => failure(id, &e.to_string()),
        };
        if let Err(e) = self.reply(reply) {
            let _ = self.reply(failure(id, &e.to_string()));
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
    peer: Arc<Peer>,
    path: Value,
    cancel: Arc<AtomicBool>,
}
impl Request {
    pub(super) fn cancelled(&self) -> bool {
        self.cancel.load(Ordering::Acquire) || self.peer.closed.load(Ordering::Acquire)
    }
    pub(super) fn invoke(&self, target: &str, method: &str, args: Value) -> Result<Value> {
        let (tx, rx) = mpsc::channel();
        let id = {
            // Allocate IDs in send order so concurrent callbacks stay monotonic.
            let mut writer = self.peer.writer.lock().unwrap();
            if self.cancelled() {
                return Err("request cancelled".into());
            }
            writer.1 += 1;
            let id = format!("{}:{}", self.peer.endpoint, writer.1);
            self.peer.waiting.lock().unwrap().insert(id.clone(), tx);
            let msg = json!({"op":"invoke","id":id,"target":target,"method":method,
                "args":{"type":"data","value":args},"sync":true,"path":self.path});
            if let Err(e) = send(&mut writer.0, msg) {
                self.peer.waiting.lock().unwrap().remove(&id);
                return Err(e);
            }
            id
        };
        loop {
            match rx.recv_timeout(Duration::from_millis(100)) {
                Ok(v) => return v,
                Err(mpsc::RecvTimeoutError::Timeout) if !self.cancelled() => continue,
                Err(_) => {
                    self.peer.waiting.lock().unwrap().remove(&id);
                    return Err("session ended or request cancelled".into());
                }
            }
        }
    }
}

struct Row<P: Plugin> {
    plugin: P,
    life: Lifetime,
}
impl<P: Plugin> Drop for Row<P> {
    fn drop(&mut self) {
        self.life.closed.store(true, Ordering::Release);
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
    fn retire(&self, key: &str) {
        let row = self.rows.lock().unwrap().remove(key);
        if let Some(mut row) = row {
            row.life.closed.store(true, Ordering::Release);
            let until = Instant::now() + Duration::from_secs(3);
            while Arc::get_mut(&mut row).is_none() && Instant::now() < until {
                thread::sleep(Duration::from_millis(2));
            }
        }
    }
    fn clear(&self) {
        let keys: Vec<_> = self.rows.lock().unwrap().keys().cloned().collect();
        for key in keys {
            self.retire(&key)
        }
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
            for name in self.def.inject.iter().chain(&self.def.optional) {
                let lease = scoped(name, label(name));
                if hosts.contains_key(&lease) {
                    imports.insert(name.clone(), format!("host:{lease}"));
                }
            }
        }
        let life = Lifetime {
            key: key.into(),
            id: args[6]["id"].as_str().unwrap_or(key).into(),
            imports,
            closed: false.into(),
            effects: Mutex::new(vec![]),
        };
        let plugin = P::load(
            &Context {
                life: &life,
                request: req,
            },
            args[2].clone(),
        )?;
        if req.cancelled() {
            return Err("load cancelled".into());
        }
        let row = Arc::new(Row { plugin, life });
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
            self.retire(key)
        }
        result
    }
    fn invoke(&self, req: &Request, msg: &Value) -> Result<Value> {
        let target = text(&msg["target"])?;
        let method = text(&msg["method"])?;
        let args = data(&msg["args"])?;
        if !target.is_empty() {
            let (key, service) = target.split_once(':').ok_or("invalid service handle")?;
            let row = self.row(key)?;
            if !self
                .def
                .provides
                .get(service)
                .is_some_and(|m| m.contains_key(method))
            {
                return Err(format!("unknown method: {service}.{method}").into());
            }
            return row.plugin.call(
                &Context {
                    life: &row.life,
                    request: req,
                },
                service,
                method,
                args.as_array().ok_or("expected argument array")?,
            );
        }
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
                self.retire(text(&args[0])?);
                Ok(Value::Null)
            }
            "events.call" => {
                let event = &args[0];
                let (key, index) = text(&event["listener"])?
                    .split_once(':')
                    .ok_or("invalid listener")?;
                let row = self.row(key)?;
                let name = self
                    .def
                    .listeners
                    .get(index.parse::<usize>()?)
                    .ok_or("unknown listener")?;
                if event["name"] != *name || event["mode"] == "waterfall" {
                    return Err("unsupported event".into());
                }
                row.plugin.event(
                    &Context {
                        life: &row.life,
                        request: req,
                    },
                    name,
                    event["args"].as_array().ok_or("expected event arguments")?,
                )
            }
            "release" => Ok(Value::Null),
            "dispose" => {
                self.clear();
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
            let id = text(&msg["id"])?.to_owned();
            match text(&msg["op"])? {
                "return" | "throw" => {
                    let Some(tx) = peer.waiting.lock().unwrap().remove(&id) else {
                        continue;
                    };
                    let result = if msg["op"] == "return" {
                        data(&msg["value"]).cloned()
                    } else {
                        Err(msg["error"]["message"]
                            .as_str()
                            .unwrap_or("host rejected request")
                            .to_owned()
                            .into())
                    };
                    let _ = tx.send(result);
                }
                "cancel" => {
                    if let Some(cancel) = peer.active.lock().unwrap().remove(&id) {
                        cancel.store(true, Ordering::Release);
                        peer.reply(json!({"op":"ack","id":id}))?;
                    }
                }
                "invoke" => {
                    let (origin, index) = id.split_once(':').ok_or("invalid request ID")?;
                    let index = index.parse::<u64>()?;
                    if origin != remote || index <= sequence {
                        return Err("out of order request".into());
                    }
                    sequence = index;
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
                            runtime.invoke(&request, &msg)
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
    send(
        &mut stream,
        json!({"op":"hello","version":5,"endpoint":endpoint,
        "implementation":{"name":"rutis-rust-runtime","version":env!("CARGO_PKG_VERSION")},
        "capabilities":["runtime","reentrant-sync"]}),
    )?;
    let peer = Arc::new(Peer {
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
    runtime.clear();
    result
}
