"""Use the installed packager to publish, upgrade and consume real SDK plugins."""
import argparse
from pathlib import Path
from zipfile import ZipFile
import json
import os
import shutil
import subprocess as sp
import sys
import tempfile


def change(path,before,after):
    source=path.read_text(encoding="utf8")
    assert before in source,(path,before)
    path.write_text(source.replace(before,after,1),encoding="utf8")


class Project:
    def __init__(self,root,opts):
        self.tool=opts.tool.resolve()
        self.consumer_bin=root/"consumer-bin"
        self.env=dict(os.environ,RUTIS_REGISTRY=str(root/"registry"),RUTIS_CACHE=str(root/"cache"),
                      PYTHONUTF8="1",PYTHONDONTWRITEBYTECODE="1",GOWORK="off")
        for key in ("PYTHONPATH","RUTIS_PYTHON_PATH","RUTIS_HOST","RUTIS_NODE_RUNTIME","RUTIS_BUN_RUNTIME",
                    "NODE_PATH","RUTIS_GO_SDK","RUTIS_NODE_SDK","RUTIS_SWIFT_SDK","FTLC","FTLC_SOURCE"):
            self.env.pop(key,None)
        if opts.host!="-": self.env["RUTIS_HOST"]=str(Path(opts.host).resolve())
        else: self.env.pop("RUTIS_OPENSSL_DIR",None)

    def __call__(self,root,*args,fail=None):
        p=sp.run([sys.executable,"-B",self.tool,"-C",root,*args],env=self.env,
                 capture_output=True,text=True,encoding="utf8",errors="replace",timeout=2100 if args[0]=="build" else 300)
        assert p.returncode==(1 if fail else 0),(args,p.stdout[-1600:],p.stderr[-2400:])
        if fail: assert fail in p.stderr and "Traceback" not in p.stderr,p.stderr
        return p.stdout.strip()

    def consumer(self):
        # Keep interpreters, shared runtime libraries and any C++ module compiler.
        # The Go/Swift/Rust *compilers* have no role in package resolution or calls.
        compilers=("cargo","rustc","go","swift","swiftc")
        path=[d for d in self.env["PATH"].split(os.pathsep) if d and
              not any(shutil.which(cc,path=d) for cc in compilers)]
        if os.name=="posix":
            # Linux packages can put Go and binutils together in /usr/bin.
            # Darwin ships both swiftc and the C++ driver there. Restore only
            # required commands, never the directory with the excluded SDKs.
            self.consumer_bin.mkdir(exist_ok=True)
            for tool in ("c++","g++","clang++","clang","cc","as","ld","ar","xcrun","node","bun","python3","sh"):
                exe=shutil.which(tool,path=self.env["PATH"])
                if exe and not shutil.which(tool,path=os.pathsep.join(path)):
                    (self.consumer_bin/tool).symlink_to(os.path.abspath(exe))
            path.append(str(self.consumer_bin))
        self.env["PATH"]=os.pathsep.join(path)
        self.env.update(GOPROXY="off",CARGO_NET_OFFLINE="true",PIP_NO_INDEX="1")
        for key in ("SWIFT_TOOLCHAIN","SWIFT_DRIVER_SWIFT_FRONTEND_EXEC","RUSTUP_HOME","CARGO_HOME","GOROOT"):
            self.env.pop(key,None)
        for cc in compilers: assert not shutil.which(cc,path=self.env["PATH"]),cc


def workflow(root,opts):
    cli=Project(root,opts)
    kinds=list(dict.fromkeys(opts.languages))
    plus=set()
    def suite():
        cases=[{"call":k+"reader.read","expect":i+(10 if k in plus else 0)} for i,k in enumerate(kinds,1)]
        cases.append({"call":"counter.value","expect":len(kinds)})
        (app/"tests/readers.json").write_text(json.dumps(cases),encoding="utf8")
        out=cli(app,"test")
        assert out.count("PASS readers.json:")==len(cases),out
    if "node" in kinds: assert "ready node" in cli(root,"setup")
    cli(root,"new","shop")
    app=root/"shop"
    cli(app,"plugin","counter")
    for kind in kinds:
        name=kind+"reader"
        package=root/name
        cli(root,"new",name,"--kind",kind,"--uses","counter")
        if kind in ("go","swift"):
            cli(package,"build",name)
            entry=package/name/("main.go" if kind=="go" else f"Sources/{name}/main.swift")
            raw=entry.read_bytes()
            entry.write_bytes(raw+b"\n")
            cli(package,"publish",fail="sources changed")
            entry.write_bytes(raw)
        cli(package,"publish")
        print("PASS",kind,"author and publish",flush=True)
    cli(app,"add",*(k+"reader" for k in kinds))
    suite()
    print("PASS one host and one C++ provider for",*kinds,flush=True)
    for kind in kinds:
        name=kind+"reader"
        package=root/name
        path=package/name
        change(package/"rutis.package.json","1.0.0","1.1.0")
        if kind=="go":
            change(path/"main.go","return s.counter.Next(ctx)","n, err := s.counter.Next(ctx); return n + 10, err")
        elif kind=="swift":
            change(path/f"Sources/{name}/main.swift","try await counter.next()","try await counter.next() + 10")
        else:
            change(path/"plugin.mjs","return ctx.use", "return 10 + await ctx.use")
        if kind in ("go","swift"): cli(package,"build",name,"--locked")
        cli(package,"publish")
    cli.consumer()
    assert "1.1.0" not in cli(app,"install","--frozen")
    cli(app,"upgrade","unknown",fail="not a direct dependency")
    for kind in kinds:
        cli(app,"upgrade",kind+"reader")
        plus.add(kind)
        versions={n:r["version"] for n,r in json.loads((app/"rutis.lock").read_bytes())["packages"].items()}
        assert versions=={k+"reader":"1.1.0" if k in plus else "1.0.0" for k in kinds},versions
        suite()
        print("PASS targeted upgrade",kind,flush=True)
    (app/".rutis").rename(root/"previous")
    cli(app,"install","--frozen")
    suite()
    cli(app,"bundle")
    with ZipFile(next((app/"dist").glob("*.zip"))) as z:
        assert all(not path.endswith((".swift",".go",".rs","Cargo.toml")) for path in z.namelist())
        config=json.loads(z.read("app/rutis.json"))
        for kind in set(kinds)&{"node","bun"}:
            assert config["runtimes"][kind]["runtime"]=="../runtimes/"+kind
    print("PASS frozen recovery and cold bundle with no Rust, Swift or Go toolchains",flush=True)
    cli(app,"remove",*(k+"reader" for k in kinds))
    (app/"tests/readers.json").unlink()
    assert cli(app,"list")=="0 package(s)"
    assert "counter.value" in cli(app,"test")
    print("PASS uninstall kept local provider",flush=True)


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("host")
    parser.add_argument("languages",nargs="+",choices=("node","bun","go","swift"))
    parser.add_argument("--tool",type=Path,default=Path(__file__).resolve().parents[1]/"tools/rutis.py")
    opts=parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="rutis readers ") as tmp:
        workflow(Path(tmp).resolve(),opts)
