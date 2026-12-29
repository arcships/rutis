"""Build as a Rust author. Install, update and deploy as a user without Rust."""
import argparse
import hashlib
import json
import os
from pathlib import Path
from queue import Queue
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from zipfile import ZipFile, ZIP_DEFLATED

CPP = Path(__file__).resolve().parents[1]
PROGRAM = "plugin.exe" if os.name == "nt" else "plugin"


def change(path, old, new):
    source = path.read_text(encoding="utf8")
    assert old in source, (path, old)
    path.write_text(source.replace(old, new), encoding="utf8")


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


class Commands:
    def __init__(self, tool, env):
        self.tool = tool
        self.env = env

    def args(self, root, *args):
        return [sys.executable, "-B", self.tool, "-C", root, *args]

    def __call__(self, root, *args, fail=None):
        proc = subprocess.run(self.args(root, *args), env=self.env, encoding="utf-8", errors="backslashreplace",
                              capture_output=True, timeout=150)
        assert (proc.returncode == 0) == (fail is None), (args, proc.stdout, proc.stderr)
        if fail:
            assert fail in proc.stderr and "Traceback" not in proc.stderr, (args, proc.stderr)
        if args[0] == "build" and not fail:
            print(proc.stdout.strip(), flush=True)
        return proc.stdout.strip()


def clients(work, options):
    env = dict(os.environ, PYTHONUTF8="1", PYTHONDONTWRITEBYTECODE="1",
               RUTIS_REGISTRY=str(work/"registry"))
    for key in ("PYTHONPATH", "RUTIS_PYTHON_PATH", "FTLC", "FTLC_SOURCE", "RUTIS_HOST"):
        env.pop(key, None)
    if options.host != "-":
        env["RUTIS_HOST"] = str(Path(options.host).resolve())
    else:
        env.pop("RUTIS_OPENSSL_DIR", None)
    user = {k:v for k,v in env.items() if not k.upper().startswith(("RUST", "CARGO"))}
    user["PATH"] = os.pathsep.join(p for p in env["PATH"].split(os.pathsep) if p and
        not any(shutil.which(tool, path=p) for tool in ("rustc", "cargo", "rustup")))
    for tool in ("rustc","cargo","rustup"):
        assert not shutil.which(tool,path=user["PATH"])
    user["CARGO_HOME"] = str(work/"empty-cargo-home")
    user["RUSTUP_HOME"] = str(work/"empty-rustup-home")
    # Log actual subprocess launches from the consumer commands.
    (work/"sitecustomize.py").write_text('''import os,sys
def audit(event,args):
    if event=="subprocess.Popen":
        with open(os.environ["AUDIT_LOG"],"a",encoding="utf8") as log:
            program=args[0] or (args[1].split('"')[1] if args[1].startswith('"') else args[1].split()[0])
            print(os.path.basename(program),file=log)
sys.addaudithook(audit)
''', encoding="utf8")
    user["PYTHONPATH"] = str(work)
    user["AUDIT_LOG"] = str(work/"launch.log")
    return Commands(options.tool,env), Commands(options.tool,user)


def prepare(work, author, user):
    app, rust = work/"shop", work/"textkit"
    author(work, "new", "counter", "--kind", "cpp")
    author(work/"counter", "publish")
    author(work, "new", "textkit", "--kind", "rust", "--uses", "counter")
    author(rust,"add","counter@^1.0.0")
    user(rust,"build",fail="Rust build requires Cargo")
    author(rust,"publish",fail="missing Rust artifact")
    crate = rust/"textkit"
    main = crate/"src/main.rs"
    with (crate/"Cargo.toml").open("a",encoding="utf8") as f:
        f.write('semver = "1"\n')
    change(main, '"calls", "pid"', '"calls", "pid", "compatible", "broken"')
    change(main, '"calls" =>', '''"compatible" => {
                let required = semver::VersionReq::parse("^1.0.0")?;
                let version = semver::Version::parse(args[0].as_str().ok_or("expected version")?)?;
                Ok(json!(required.matches(&version)))
            }
            "broken" => panic!("intentional test panic"),
            "calls" =>''')
    change(main, "Ok(json!(text.graphemes", 'ctx.emit("text.measured", json!([]))?;\n                Ok(json!(text.graphemes')
    change(main, '.require("counter")', '.require("counter").optional("missing").on("query.count")')
    change(main, "    fn call(", '''    fn event(&self, _ctx: &Context, _name: &str, _args: &[Value]) -> Result<Value> {
        Ok(json!(self.calls.load(Ordering::Relaxed)))
    }

    fn call(''')
    change(main, "        Ok(Self", '''        if _ctx.has("missing") {return Err("unexpected optional service".into())}
        _ctx.effect(|| eprintln!("textkit cleanup"));
        Ok(Self''')
    # Fault and scheduling probes exist only in the test release.
    clean=main.read_text(encoding="utf8").replace(', "broken"', '').replace(
        '            "broken" => panic!("intentional test panic"),\n', '')
    (work/"release.rs").write_text(clean,encoding="utf8")
    change(main, '"compatible", "broken"', '"compatible", "broken", "wait"')
    change(main, '            "broken" =>', """            "wait" => {
                std::fs::write("waiting", "")?;
                for _ in 0..2000 {
                    if ctx.cancelled() { return Err("cancelled".into()); }
                    if std::path::Path::new("resume").exists() { return Ok(json!(42)); }
                    std::thread::sleep(std::time::Duration::from_millis(5));
                }
                Err("test deadline".into())
            }
            "broken" =>""")
    author(rust,"build")
    assert author(rust,"invoke","textkit.read")=="1"
    author(rust,"publish")
    artifact = crate/"bin"/PROGRAM
    previous = sha(artifact)
    original = main.read_bytes()
    main.write_bytes(original+b"\ninvalid rust syntax\n")
    author(rust,"publish",fail="Rust sources changed")
    author(rust,"build","--locked",fail="Cargo failed")
    assert sha(artifact) == previous
    main.write_bytes(original)
    print("PASS Cargo author build, real crates, reverse Rust -> C++ and stale/failed build protection",flush=True)
    return install_demo(work, user, previous)


def install_demo(work, user, previous, kind="rust", image=PROGRAM):
    app,rust=work/"shop",work/"textkit"
    user(work,"new","shop")
    user(app,"plugin","metrics")
    (app/"metrics/plugin.cpp").write_text('''#include <rutis/module.hpp>
void plugin(rutis::Module& ctx) {
    if (ctx.defining()) ctx.require("textkit");
    if (ctx.handle("metrics","next")) {
        auto count = ctx.call("textkit","measure",ctx.args(ctx.arg(0)));
        ctx.reply(ctx.integer(ctx.number(count) * 1));
    }
    if (ctx.handle("metrics","value"))
        ctx.reply(ctx.serial("query.count",ctx.list()));
}
''',encoding="utf8")
    user(app,"plugin","welcome","--lang","py","--uses","metrics")
    change(app/"welcome.py", ".next()", '.next("A👨‍👩‍👧‍👦e\\u0301") + 0')
    user(app,"plugin","audit","--listen","text.measured")
    registry=work/"registry"
    package=next(registry.glob("textkit-1.0.0-*.rutispkg"))
    with ZipFile(package) as z:
        files={name:z.read(name) for name in z.namelist()}
        assert not any(n.endswith((".rs",".toml")) for n in files)
        assert b"unicode-segmentation" in files["textkit/bin/NOTICES.txt"]
        assert b"semver" in files["textkit/bin/NOTICES.txt"]
    def alter(key,content,err):
        saved=package.read_bytes()
        try:
            with ZipFile(package,"w",ZIP_DEFLATED) as z:
                for n,data in files.items():
                    z.writestr(n,content if key==n else data)
            user(app,"add","textkit@^1.0.0",fail=err)
        finally:
            package.write_bytes(saved)
    manifest="textkit/bin/manifest.json"
    alter(manifest,json.dumps(dict(json.loads(files[manifest]),platform="other/arch")),"expected Rust target")
    alter("textkit/bin/"+image,b"damaged","Rust binary digest mismatch")
    if kind=="rust-native":
        alter(manifest,json.dumps(dict(json.loads(files[manifest]),moduleApi=99)),"incompatible native Rust manifest")
    report=user(app,"add","textkit@^1.0.0")
    assert "counter@1.0.0 cpp (transitive)" in report and f"textkit@1.0.0 {kind} (direct)" in report
    assert sha(app/".rutis/packages/textkit/bin"/image)==previous
    user(app,"install","--frozen")
    user(app,"verify")
    assert len(json.loads(user(app,"check","--json")))==5
    print("PASS no-toolchain install, platform check, tamper rejection, transitive C++ dependency", flush=True)
    return app, rust


def session(p):
    lines=Queue()
    def pump():
        for line in p.stdout:
            lines.put(line.strip())
        lines.put(None)
    threading.Thread(target=pump,daemon=True).start()

    def read(prefix="rutis> "):
        while True:
            line=lines.get(timeout=35)
            assert line is not None, ("dev exited",p.poll())
            if line.startswith(prefix):
                return line
            print(line,flush=True)
            assert not line.startswith("rutis-host:"),line

    def request(op,fail=None,**kw):
        p.stdin.write(json.dumps(dict(op=op,**kw))+"\n")
        p.stdin.flush()
        reply=json.loads(read()[7:])
        if fail:
            assert not reply["ok"] and fail in reply["error"],reply
        else:
            assert reply["ok"],reply
            return reply["value"]

    def call(name,*args,fail=None):
        return request("call",fail,target=name,args=args)

    def generation():
        return request("inspect")["graph"]["textkit"]["generation"]

    return lines,read,request,call,generation


def installed(app):
    return {str(p.relative_to(app)):sha(p) for p in [
        app/"rutis.lock",app/"rutis.package.json",app/"rutis.json",
        *(app/".rutis").rglob("*")] if p.is_file()}


def reject_upgrade(app, user, reason):
    before=installed(app)
    note=app/"user-note.txt"
    note.write_bytes(b"keep")
    result=subprocess.run(user.args(app,"update"),env=user.env,encoding="utf8",
                          errors="replace",capture_output=True,timeout=120)
    error=result.stderr
    assert result.returncode==1 and "Traceback" not in error,error
    for part in ["textkit@1.0.0 -> textkit@1.1.0",reason,"Previous version retained","rutis verify"]:
        assert part in error,error
    if reason=="unexpected optional service":
        assert error.strip()==("rutis: upgrade rejected (textkit@1.0.0 -> textkit@1.1.0): "
                               "cold startup failed: rutis-host: textkit: RustPluginError: "
                               "unexpected optional service. Previous version retained. Run rutis verify"),error
    assert not (app/".rutis-upgrade").exists()
    assert installed(app)==before and note.read_bytes()==b"keep"
    # Reboot without access to an old release in the registry. The CLI
    # must already have recovered the complete tree, including counter.
    registry=Path(user.env["RUTIS_REGISTRY"])
    offline=registry.with_name("detached")
    registry.rename(offline)
    try:
        assert user(app,"verify")=="verified rutis.lock"
        assert user(app,"invoke","welcome.read")=="16"
        user(app,"bundle")
        with ZipFile(app/"dist/shop-1.0.0.zip") as z:
            assert json.loads(z.read("app/rutis.lock"))["packages"]["textkit"]["version"]=="1.0.0"
            assert not any(".rutis-upgrade" in n or ".rutis-stage-" in n for n in z.namelist())
    finally:
        offline.rename(registry)
    assert "textkit@1.0.0" in user(app,"install","--frozen")
    assert installed(app)==before and note.read_bytes()==b"keep"
    print("PASS rejected 1.1.0, unchanged tree, offline restart, bundle and frozen reinstall",flush=True)


def live(app, rust, author, user):
    p=subprocess.Popen(user.args(app,"dev","--stdio"),env=user.env,stdin=subprocess.PIPE,
                       stdout=subprocess.PIPE,stderr=subprocess.STDOUT,encoding="utf-8",errors="backslashreplace")
    lines,read,request,call,generation=session(p)
    try:
        assert json.loads(read()[7:])["ok"]
        pid=call("textkit.pid")
        gen=generation()
        time.sleep(6)  # The 5s greeting timeout must not apply to idle sessions.
        assert call("textkit.pid")==pid and generation()==gen
        print("PASS idle Rust connection survived the greeting deadline",flush=True)
        ticket=request("start",target="textkit.wait")
        for _ in range(300):
            if (app/"waiting").exists():
                break
            time.sleep(.01)
        assert (app/"waiting").exists()
        assert request("result",ticket=ticket)=={"done":False}
        assert call("textkit.pid")==pid and call("textkit.read")==1
        (app/"resume").touch()
        for _ in range(200):
            done=request("result",ticket=ticket)
            if done["done"]:
                break
            time.sleep(.01)
        assert done=={"done":True,"value":42}, done
        print("PASS concurrent Rust call during another pending Rust method",flush=True)
        assert call("textkit.compatible","1.7.0") is True
        assert call("textkit.compatible","2.0.0") is False
        call("textkit.measure",42,fail="expected text")
        call("textkit.broken",fail="panicked")
        assert call("welcome.read")==3 and call("audit.value")==1
        assert call("metrics.value")==1
        before=sha(app/".rutis/packages/textkit/bin"/PROGRAM)
        change(app/"metrics/plugin.cpp","* 1","* 2")
        read("rutis-host: reloaded")
        assert call("welcome.read")==6 and call("textkit.pid")==pid and generation()==gen
        change(app/"welcome.py","+ 0","+ 10")
        read("rutis-host: reloaded")
        assert call("welcome.read")==16 and call("textkit.pid")==pid and generation()==gen
        assert call("audit.value")==3 and call("metrics.value")==3
        assert before==sha(app/".rutis/packages/textkit/bin"/PROGRAM)
        print(f"PASS Python -> C++ -> Rust: 3 -> 6 -> 16, Rust PID {pid}, generation {gen}, calls 3",flush=True)

        main=rust/"textkit/src/main.rs"
        change(main,"if _ctx.has","if !_ctx.has")
        change(rust/"rutis.package.json",'"version": "1.0.0"','"version": "1.1.0"')
        author(rust,"build","--locked")
        author(rust,"publish")
        reject_upgrade(app,user,"unexpected optional service")
        assert call("textkit.pid")==pid and call("welcome.read")==16 and generation()==gen
        shutil.copyfile(rust.parent/"release.rs",main)
        change(main,"text.graphemes(true).count()","text.graphemes(true).count() + 1")
        change(rust/"rutis.package.json","1.1.0","1.2.0")
        author(rust,"build","--locked")
        author(rust,"publish")
        assert "textkit@1.2.0" in user(app,"update")
        read("rutis-host: reloaded")
        updated=call("textkit.pid")
        assert updated!=pid and generation()!=gen
        assert call("textkit.calls")==0 and call("welcome.read")==18
        assert call("audit.value")==5 and call("metrics.value")==1
        assert call("textkit.read")==2
        print(f"PASS rejected v1.1 retained PID {pid}, v1.2 PID {updated}, result 18, independent state kept",flush=True)
        path=app/"rutis.json"
        config=path.read_bytes()
        doc=json.loads(config)
        doc["rows"].append({"group":True,"id":"tenant","instanced":True,"config":[
            {"id":"tenant_text","name":"rust:textkit"}]})
        path.write_text(json.dumps(doc))
        read("rutis-host: reloaded")
        for tenant in ("alice","bob"):
            call("rutis/loader.create_instance","tenant",tenant)
        def local(tenant,method,*args):
            return request("call",instance=tenant,service="textkit",method=method,args=args)
        assert local("alice","measure","abc")==4
        assert local("alice","calls")==1 and local("bob","calls")==0 and call("textkit.calls")==1
        call("rutis/loader.close_instance","alice")
        assert local("bob","measure","abc")==4
        call("rutis/loader.close_instance","bob")
        path.write_bytes(config)
        read("rutis-host: reloaded")
        print("PASS independent Rust instances, scoped calls and cleanup",flush=True)
        request("shutdown")
        assert p.wait(timeout=20)==0
        assert any("textkit cleanup" in str(s) for s in list(lines.queue))
    finally:
        if p.poll() is None:
            p.stdin.close()
            p.wait(timeout=20)


def deploy(work,app,user,out,image=PROGRAM):
    cases=[{"call":"textkit.read","expect":1},{"call":"welcome.read","expect":18},
           {"call":"metrics.value","expect":1},{"call":"audit.value","expect":1},
           {"call":"textkit.compatible","args":["1.2.3"],"expect":True},
           {"call":"textkit.measure","args":[42],"error":"expected text"}]
    (app/"tests/interop.json").write_text(json.dumps(cases,indent=2)+"\n")
    user(app,"verify")
    user(app,"test")
    user(app,"bundle")
    archive=app/"dist/shop-1.0.0.zip"
    destination=work.parent/"clean deployment"
    with ZipFile(archive) as z:
        assert any(n.endswith("/textkit/bin/"+image) for n in z.namelist())
        assert not any(n.endswith((".rs","Cargo.toml","Cargo.lock","rustc.exe","cargo.exe")) for n in z.namelist())
        z.extractall(destination)
    if out:
        out.mkdir(parents=True,exist_ok=True)
        for f in (archive,archive.with_suffix(".zip.sha256")):
            shutil.copy2(f,out/f.name)
        source=out/("rust-demo-sources.zip" if image==PROGRAM else "native-demo-sources.zip")
        with ZipFile(source,"w",ZIP_DEFLATED) as z:
            for name in ("counter","textkit","shop","registry"):
                for f in sorted((work/name).rglob("*")):
                    rel=f.relative_to(work)
                    if not f.is_file() or set(rel.parts)&{".rutis",".rutis-edit",".rutis-upgrade",".rutis-stage-hosts","dist","target","bin","__pycache__"}:
                        continue
                    if f.name.startswith(("textkit-1.1.0-", "textkit-1.0.0-")) or f.name in ("waiting","resume"):
                        continue  # test-only releases and scheduling markers
                    z.write(f,rel)
        source.with_suffix(".zip.sha256").write_text(sha(source)+"  "+source.name+"\n")
    user(app,"remove","textkit")
    assert user(app,"list")=="0 package(s)"
    logs=(work/"launch.log").read_text(encoding="utf8").splitlines()
    assert logs and all(n.lower() in ("rutis-host","rutis-host.exe") for n in logs),logs
    assert not (work/"empty-cargo-home").exists() and not (work/"empty-rustup-home").exists()
    work.rename(work.parent/"offline")
    if os.name=="nt":
        cmd=["powershell","-NoProfile","-ExecutionPolicy","Bypass","-File",destination/"run.ps1"]
    else:
        (destination/"bin/rutis-host").chmod(0o755)
        for image in (destination/"app").rglob("bin/plugin"):
            image.chmod(0o755)
        cmd=["sh",destination/"run"]
    env={k:v for k,v in user.env.items() if not k.startswith("RUTIS_") and k!="PYTHONPATH"}
    result=subprocess.run([*cmd,"invoke","welcome.read","[]"],env=env,encoding="utf-8",errors="backslashreplace",
                          capture_output=True,timeout=45)
    assert result.returncode==0 and result.stdout.strip()=="18",(result.stdout,result.stderr)
    if os.name=="nt":
        # Include spaces and escaped quotes, which Windows PowerShell can
        # otherwise strip when invoking a native binary.
        script=r"""& .\run.ps1 invoke textkit.measure '["a \"b\" c"]'
exit $LASTEXITCODE"""
        probe=subprocess.run([*cmd[:4],"-Command",script],env=env,cwd=destination,encoding="utf-8",
                             errors="backslashreplace",capture_output=True,timeout=45)
        assert probe.returncode==0 and probe.stdout.strip()=="8",(probe.stdout,probe.stderr)
    print(f"PASS {len(logs)} user-side launches, zero Rust tools. Clean offline bundle returned 18.",flush=True)


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("host")
    parser.add_argument("--tool",type=Path,default=CPP/"tools/rutis.py")
    parser.add_argument("--out",type=Path)
    opts=parser.parse_args()
    opts.tool=opts.tool.resolve()
    with tempfile.TemporaryDirectory(prefix="rutis rust integration ") as base:
        work=Path(base)/"workspace"
        work.mkdir()
        author,user=clients(work,opts)
        app,rust=prepare(work,author,user)
        live(app,rust,author,user)
        deploy(work,app,user,opts.out)
