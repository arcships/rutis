"""In-process Rust through the shipped host, author tools and frozen package installer."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
from rust_workflow import CPP, change, clients, deploy, install_demo, reject_upgrade, session, sha

IMAGE = "plugin" + {"win32": ".dll", "darwin": ".dylib"}.get(sys.platform, ".so")


def prepare(work, author, user):
    author(work,"new","counter","--kind","cpp")
    author(work/"counter","publish")
    author(work,"new","textkit","--kind","rust-native","--uses","counter")
    root=work/"textkit"
    author(root,"add","counter@^1.0.0")
    user(root,"build",fail="Rust build requires Cargo")
    author(root,"publish",fail="missing Rust artifact")
    crate=root/"textkit"
    main=crate/"src/lib.rs"
    with (crate/"Cargo.toml").open("a",encoding="utf8") as f:
        f.write('\n[dependencies.semver]\nversion = "1"\n')
    change(main,'.require("counter")','.require("counter").optional("missing").on("query.count")')
    change(main,'"calls", "pid"','"calls", "pid", "compatible", "snapshot"')
    change(main,'    fn call(','''    fn event(ctx: &NativeContext, _name: &str, _args: &[Value]) -> Result<Value> {
        Ok(ctx.state()?["calls"].clone())
    }

    fn start(ctx: &NativeContext) -> Result<()> {
        if std::path::Path::new("slow-start").exists() {
            std::thread::sleep(std::time::Duration::from_millis(120));
        }
        if ctx.has("missing")? {return Err("unexpected optional service".into());}
        Ok(())
    }

    fn call(''')
    change(main,'            "pid" =>','''            "compatible" => {
                let required = semver::VersionReq::parse("^1.0.0")?;
                let version = semver::Version::parse(args[0].as_str().ok_or("expected version")?)?;
                Ok(json!(required.matches(&version)))
            }
            "snapshot" => ctx.state(),
            "pid" =>''')
    change(main,"Ok(json!(text.graphemes",'ctx.emit("text.measured", json!([]))?;\n                Ok(json!(text.graphemes')
    (work/"release.rs").write_bytes(main.read_bytes())
    change(main,'"compatible", "snapshot"','"compatible", "snapshot", "wait", "broken"')
    change(main,'            "pid" =>','''            "broken" => {
                Self::record(ctx)?;
                panic!("intentional test panic")
            }
            "wait" => {
                std::fs::write("waiting", "")?;
                for _ in 0..3000 {
                    if ctx.cancelled() { return Err("cancelled".into()); }
                    if std::path::Path::new("resume").exists() {
                        Self::record(ctx)?;
                        return Ok(json!(42));
                    }
                    std::thread::sleep(std::time::Duration::from_millis(5));
                }
                Err("test deadline".into())
            }
            "pid" =>''')
    change(main,'.require("counter")','.require("counter").needs("async")')
    author(root,"build",fail="async: unsupported by native Rust ABI 1, publish as a Rust process plugin")
    change(main,'.require("counter").needs("async")','.require("counter")')
    author(root,"build")
    assert author(root,"invoke","textkit.read")=="1"
    author(root,"publish")
    previous=sha(crate/"bin"/IMAGE)
    original=main.read_bytes()
    main.write_bytes(original+b"\ninvalid rust syntax\n")
    author(root,"publish",fail="Rust sources changed")
    author(root,"build","--locked",fail="Cargo failed")
    assert sha(crate/"bin"/IMAGE)==previous
    main.write_bytes(original)
    app,_=install_demo(work,user,previous,"rust-native",IMAGE)
    assert not (app/".rutis/packages/textkit/bin/plugin.exe").exists()
    return app,root


def release(root, author, broken):
    # Change the wire shape of the snapshot, keeping the public service stable.
    main=root/"textkit/src/lib.rs"
    main.write_bytes((root.parent/"release.rs").read_bytes())
    change(main,'["calls"]','["stats"]["total"]')
    change(main,'STATE_VERSION: u32 = 1','STATE_VERSION: u32 = 2')
    change(main,'0 => Ok(json!({"calls": 0})),','''0 => Ok(json!({"stats":{"total":0}, "origin":0})),
            1 => {
                let n = state["calls"].as_u64().ok_or("bad v1 count")?;
                Ok(json!({"stats":{"total":n}, "origin":1}))
            }''')
    change(main,"text.graphemes(true).count()","text.graphemes(true).count() + 1")
    if broken:
        change(main,'if ctx.has("missing")?', '''if ctx.previous_version()? == 1 {
            ctx.save(json!({"discard":true}))?;
            return Err("migration rejected".into());
        }
        if ctx.has("missing")?''')
    meta=root/"rutis.package.json"
    change(meta,'"version": "1.0.0"' if broken else '"version": "1.1.0"',
           '"version": "1.1.0"' if broken else '"version": "1.2.0"')
    author(root,"build","--locked")
    author(root,"publish")


def live(app,root,author,user):
    # Direct child handle for an unambiguous host PID comparison.
    home=user.tool.parents[1]
    env=user.env.copy()
    host=Path(env.get("RUTIS_HOST",home/"bin"/("rutis-host.exe" if os.name=="nt" else "rutis-host")))
    py=home/"python" if (home/"python").exists() else home.parent/"python/rutis"
    env["RUTIS_PYTHON_PATH"]=str(py)
    p=subprocess.Popen([host,"dev","--stdio"],cwd=app,env=env,stdin=subprocess.PIPE,stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT,encoding="utf8",errors="backslashreplace")
    _,read,request,call,generation=session(p)
    try:
        assert json.loads(read()[7:])["ok"]
        info=request("inspect")
        assert info["modules"]["textkit"]["backend"]=="rust-native"
        assert len(info["runtimes"])==1 and info["resources"]["sessions"]==1,info
        assert call("textkit.pid")==p.pid
        assert call("textkit.read")==1 and call("textkit.compatible","1.2.3")
        call("textkit.broken",fail="panicked")
        assert call("textkit.calls")==0
        gen=generation()
        ticket=request("start",target="textkit.wait")
        for _ in range(300):
            if (app/"waiting").exists():
                break
            time.sleep(.01)
        assert (app/"waiting").exists()
        request("reload",refresh=["textkit"],fail="state busy")
        assert generation()==gen and call("audit.value")==0
        image=app/".rutis/packages/textkit/bin"/IMAGE
        stamp=image.stat().st_mtime_ns+2_000_000_000
        os.utime(image,ns=(stamp,stamp))
        assert "state busy" in read("rutis-host: reload deferred")
        (app/"resume").touch()
        for _ in range(300):
            result=request("result",ticket=ticket)
            if result["done"]:
                break
            time.sleep(.01)
        assert result=={"done":True,"value":42},result
        read("rutis-host: reloaded")
        assert generation()!=gen and call("textkit.snapshot")=={"calls":1}
        print(f"PASS native Rust PID = host PID {p.pid}, panic rollback, busy generation and retry",flush=True)

        gen=generation()
        before=sha(image)
        assert call("welcome.read")==3
        change(app/"metrics/plugin.cpp","* 1","* 2")
        read("rutis-host: reloaded")
        assert call("welcome.read")==6 and generation()==gen
        change(app/"welcome.py","+ 0","+ 10")
        read("rutis-host: reloaded")
        assert call("welcome.read")==16 and generation()==gen and call("textkit.pid")==p.pid
        assert sha(image)==before and call("audit.value")==3 and call("metrics.value")==4
        print("PASS Python -> C++ -> native Rust 3 -> 6 -> 16, unchanged Rust generation and image",flush=True)

        release(root,author,True)
        reject_upgrade(app,user,"migration rejected")
        assert "migration rejected" in read("rutis-host: reload rejected")
        # A fresh CLI may see State::starting after the short initial drain.
        # It must wait for the restored provider, without rebuilding it.
        slow=app/"slow-start"
        slow.touch()
        try:
            assert user(app,"invoke","textkit.read")=="1"
            print("PASS cold invocation waited for delayed restored provider",flush=True)
        finally:
            slow.unlink()
        assert call("textkit.snapshot")=={"calls":4} and generation()==gen
        assert call("welcome.read")==16 and call("textkit.calls")==5
        print("PASS candidate discarded after staged write, previous bindings and snapshot retained",flush=True)
        release(root,author,False)
        assert "textkit@1.2.0" in user(app,"update")
        read("rutis-host: reloaded")
        assert generation()!=gen and call("textkit.pid")==p.pid and sha(image)!=before
        assert request("inspect")["graph"]["textkit"]["state_version"]==2
        assert call("textkit.snapshot")=={"stats":{"total":5},"origin":1}
        assert call("welcome.read")==18 and call("metrics.value")==6 and call("audit.value")==5
        assert call("textkit.read")==2
        assert json.loads((app/"rutis.lock").read_bytes())["packages"]["textkit"]["stateVersion"]==2
        print(f"PASS same PID {p.pid}, v1 calls=5 -> v2 stats.total=5 -> 6, result 18",flush=True)

        path=app/"rutis.json"
        config=path.read_bytes()
        doc=json.loads(config)
        doc["rows"].append({"group":True,"id":"tenant","instanced":True,"config":[
            {"id":"tenant_text","name":"rust-native:textkit"}]})
        path.write_text(json.dumps(doc))
        read("rutis-host: reloaded")
        for tenant in ("alice","bob"):
            call("rutis/loader.create_instance","tenant",tenant)
        def local(tenant,method,*args):
            return request("call",instance=tenant,service="textkit",method=method,args=args)
        assert local("alice","measure","abc")==4
        assert local("bob","calls")==0 and local("alice","calls")==1 and call("textkit.calls")==6
        for tenant in ("alice","bob"):
            call("rutis/loader.close_instance",tenant)
        path.write_bytes(config)
        read("rutis-host: reloaded")
        print("PASS isolated native Rust instances",flush=True)
        request("shutdown")
        assert p.wait(timeout=20)==0
    finally:
        if p.poll() is None:
            (app/"resume").touch()
            p.stdin.close()
            p.wait(timeout=20)


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("host")
    parser.add_argument("--tool",type=Path,default=CPP/"tools/rutis.py")
    parser.add_argument("--out",type=Path)
    opts=parser.parse_args()
    opts.tool=opts.tool.resolve()
    with tempfile.TemporaryDirectory(prefix="rutis native workflow ") as base:
        work=Path(base)/"workspace"
        work.mkdir()
        author,user=clients(work,opts)
        shop,plugin=prepare(work,author,user)
        live(shop,plugin,author,user)
        deploy(work,shop,user,opts.out,IMAGE)
