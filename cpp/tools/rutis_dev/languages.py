"""Author-side adapters. Only build runs Go or Swift. Install uses locked bytes."""
from pathlib import Path
import hashlib
import json
import os
import shutil
import subprocess as sp
import tempfile
from . import rust

HOME=Path(__file__).resolve().parents[2]
SCRIPT=("node","bun")
BINARY=("go","swift")
KINDS=SCRIPT+BINARY


def sdk(language):
    from .packages import Error
    env="RUTIS_"+language.upper()+"_SDK"
    local=Path(os.environ[env]).resolve() if env in os.environ else None
    marker={"swift":"Package.swift","node":"node/rutis/src/index.mjs","go":"go/rutis/go.mod"}[language]
    for root in [local,HOME/"share/rutis/sdk",HOME.parent]:
        if root and (root/marker).is_file():
            return root
    raise Error(f"missing {language} author SDK, set {env} to the SDK source root")


def script(name,uses):
    source=sdk("node")/"node/rutis/src"
    files={f"{name}/sdk/{file}":(source/file).read_bytes() for file in ("index.mjs","advanced.mjs","values.mjs")}
    method=f'ctx.use("{uses}").next()' if uses else '1'
    files[f"{name}/plugin.mjs"]=f'''import {{definePlugin}} from "./sdk/index.mjs"

export default definePlugin({{
  inject: {json.dumps([uses] if uses else [])},
  provides: {{{name}: {{read: "async"}}}},
  apply(ctx) {{
    ctx.provide("{name}", {{async read() {{ return {method} }}}})
  }}
}})
'''.encode()
    return files


def go(name,uses):
    counter='type Counter struct { Next func(context.Context) (int, error) }\n' if uses else ''
    field="counter Counter" if uses else ''
    call='return s.counter.Next(ctx)' if uses else 'return 1, nil'
    inject=f'Inject: []string{{"{uses}"}},' if uses else ''
    load=f'if err := ctx.Use("{uses}", &s.counter); err != nil {{ return err }}' if uses else ''
    main=f'''package main

import (
    "context"
    "github.com/arcships/rutis/go/rutis"
)

{counter}type Service struct {{ {field} }}

func (s *Service) Read(ctx context.Context) (int, error) {{ {call} }}

func main() {{
    rutis.Serve(rutis.Define(rutis.Plugin[struct{{}}]{{
        Name: "{name}", {inject}
        Provides: rutis.Provides{{"{name}": rutis.MethodsOf[*Service]()}},
        Apply: func(ctx *rutis.Ctx, _ struct{{}}) error {{
            s := &Service{{}}
            {load}
            ctx.Provide("{name}", s)
            return nil
        }},
    }}))
}}
'''
    return {name+"/main.go":main.encode(),name+"/go.mod":f'''module rutis.local/{name}

go 1.24

require github.com/arcships/rutis/go/rutis v0.26.0
'''.encode()}


def swift(name,uses):
    counter='@RutisClient\nprotocol Counter { func next() async throws -> Int }\n\n' if uses else ''
    body='    let counter: any Counter\n' if uses else ''
    method="try await counter.next()" if uses else "1"
    argument=f'counter: try ctx.use("{uses}", CounterProxy.self)' if uses else ''
    main=f'''import Rutis

{counter}@RutisService
struct Service {{
{body}    func read() async throws -> Int {{ {method} }}
}}

// The synchronous runtime owns the main thread. Build its apply closure
// outside the top-level MainActor so a worker can execute it.
func launch() -> Never {{
    Rutis.serve(Rutis.define(Plugin(
        name: "{name}", inject: {json.dumps([uses] if uses else [])},
        provides: ["{name}": .of(Service.self)],
        apply: {{ ctx in ctx.provide("{name}", Service({argument})) }}
    )))
}}
launch()
'''
    package=f'''// swift-tools-version:6.0
import PackageDescription
import Foundation

let sdk = ProcessInfo.processInfo.environment["RUTIS_SWIFT_SDK"]
let package = Package(
    name: "{name}",
    platforms: [.macOS(.v14)],
    dependencies: [
        sdk.map {{ .package(name: "rutis", path: $0) }}
            ?? .package(url: "https://github.com/arcships/rutis.git", exact: "0.26.0")
    ],
    targets: [
        .executableTarget(name: "{name}", dependencies: [.product(name: "Rutis", package: "rutis")])
    ]
)
'''
    return {name+"/Sources/"+name+"/main.swift":main.encode(),name+"/Package.swift":package.encode()}


def template(name,kind,uses,listen):
    from .packages import Error
    if listen: raise Error("--listen is available in C++ and Rust templates")
    if kind in SCRIPT: return script(name,uses)
    return {**(go(name,uses) if kind=="go" else swift(name,uses)),
            name+"/.gitignore":b".build/\nbin/\n.swiftpm/\n"}


def program(name):
    return name+"/bin/"+name+(".exe" if os.name=="nt" else "")


def is_program(path):
    key=Path(path)
    return rust.binary_file(path) or (key.parent.name=="bin" and key.name in (key.parent.parent.name,key.parent.parent.name+".exe"))


def row_name(name,kind,local):
    if kind in SCRIPT:
        path="./" if local else "./.rutis/packages/"
        return kind+":"+path+name+"/plugin.mjs"
    return kind+":"+name


def executable(name,local):
    return ("" if local else ".rutis/packages/")+program(name)


def source_digest(directory,include_locks=True):
    digest=hashlib.sha256()
    for p in sorted(directory.rglob("*")):
        rel=p.relative_to(directory)
        if set(rel.parts)&{".git","bin",".build",".swiftpm"}: continue
        if not include_locks and p.name in ("go.sum","Package.resolved"): continue
        if p.name not in ("go.mod","go.sum","Package.resolved") and p.suffix not in (".go",".swift",".h",".c",".s"): continue
        if p.is_file():
            digest.update(rel.as_posix().encode()+b"\0"+hashlib.sha256(p.read_bytes()).digest())
    return digest.hexdigest()


def validate(name,kind,info,binary):
    from .packages import Error
    if (info.get("manifest",1)!=1 or info.get("runtime")!=f"rutis-{kind}-runtime:1" or
        info.get("platform")!=rust.target() or
        not isinstance(info.get("plugins"),dict) or set(info["plugins"])!={name}):
        raise Error(f"{name}: expected one {kind} plugin named {name} for {rust.target()}")
    if not binary or info.get("binarySha256")!=hashlib.sha256(binary).hexdigest():
        raise Error(f"{name}: {kind} binary digest mismatch")


def artifacts(root,name,kind):
    from .packages import Error, plain, decode
    if kind in SCRIPT:
        keys=[name+"/plugin.mjs",*(name+"/sdk/"+key for key in ("index.mjs","advanced.mjs","values.mjs"))]
        return {key:plain(root/key).read_bytes() for key in keys}
    key=program(name)
    index=name+"/bin/manifest.json"
    if not plain(root/key).is_file() or not plain(root/index).is_file():
        raise Error(f"missing {kind} artifact for {name}, run build {name}")
    data=(root/key).read_bytes()
    raw=(root/index).read_bytes()
    info=decode(raw)
    validate(name,kind,info,data)
    if source_digest(root/name)!=info.get("sourceSha256"):
        raise Error(f"{kind} sources changed, run build {name}")
    return {index:raw,key:data}


def compile_go(directory,out,locked,debug=False,entry="."):
    from .packages import Error
    env=dict(os.environ,GOWORK="off")
    cmd=["go","build","-o",str(out)]
    if debug: cmd+=["-gcflags=all=-N -l"]
    if locked: cmd+=["-mod=readonly"]
    # Keep local SDK substitution out of the author's portable go.mod.
    with tempfile.TemporaryDirectory(prefix="rutis go mod ") as temp:
        mod=Path(temp)/"plugin.mod"
        sums=directory/"go.sum"
        shutil.copy2(directory/"go.mod",mod)
        if sums.is_file(): shutil.copy2(sums,mod.with_suffix(".sum"))
        sdk_path=sdk("go")/"go/rutis"
        modfile="-modfile="+str(mod)
        sp.run(["go","mod","edit",modfile,"-replace=github.com/arcships/rutis/go/rutis="+str(sdk_path)],
               cwd=directory,env=env,timeout=30,check=True)
        if sp.run([*cmd,modfile,entry],cwd=directory,env=env,timeout=240).returncode:
            raise Error("Go build failed, check go.mod and go.sum")
        updated=mod.with_suffix(".sum")
        if updated.exists() and (not sums.exists() or updated.read_bytes()!=sums.read_bytes()):
            if locked: raise Error("Go build would change go.sum")
            if updated.stat().st_size: shutil.copy2(updated,sums)


def compile_swift(directory,out,locked,name):
    from .packages import Error
    env=dict(os.environ,RUTIS_SWIFT_SDK=str(sdk("swift")),GIT_TERMINAL_PROMPT="0")
    cmd=["swift","build","--product",name,"-j","3"]
    if locked: cmd.append("--disable-automatic-resolution")
    for key,option in [("RUTIS_SWIFT_CACHE","--cache-path"),("RUTIS_SWIFT_SCRATCH","--scratch-path")]:
        if key in env: cmd.extend([option,env[key]])
    if os.name=="nt" and env.get("SDKROOT"):
        cmd.extend(["-Xswiftc","-sdk","-Xswiftc",env["SDKROOT"]])
    if sp.run(cmd,cwd=directory,env=env,timeout=1800).returncode:
        raise Error("Swift build failed, check Package.swift and Package.resolved")
    folder=sp.check_output([*cmd,"--show-bin-path"],cwd=directory,env=env,text=True,timeout=120).strip()
    shutil.copy2(Path(folder)/out.name,out)


def build(project,selected,locked,*,debug=False):
    from .packages import Error, plain, decode, encode
    from .project import commit
    local=project.meta["plugins"]
    names=[n for n,k in local.items() if k in (*BINARY,*rust.KINDS) and (not selected or selected==n)]
    if not names:
        raise Error("no local compiled plugin"+(": "+selected if selected else " to build"))
    for name in names:
        kind=local[name]
        if kind in rust.KINDS:
            rust.build(project,name,locked)
            continue
        directory=plain(project.root/name)
        before=source_digest(directory,include_locks=False)
        try:
            with tempfile.TemporaryDirectory(prefix="rutis build ") as tmp:
                exe=Path(tmp)/Path(program(name)).name
                if kind=="go":
                    compile_go(directory,exe,locked,debug=debug)
                else:
                    compile_swift(directory,exe,locked,name)
                info=decode(sp.check_output([exe,"--rutis-manifest"],cwd=directory,timeout=30))
                data=exe.read_bytes()
                info["platform"]=rust.target()
                info["binarySha256"]=hashlib.sha256(data).hexdigest()
                info["sourceSha256"]=source_digest(directory)
                if kind=="go": info["debug"]=debug
                validate(name,kind,info,data)
                if source_digest(directory,include_locks=False)!=before: raise Error(f"{name}: sources changed during build")
                project.unchanged()
                commit(project.root,{program(name):data,name+"/bin/manifest.json":encode(info)})
        except sp.CalledProcessError as e:
            raise Error(f"{name}: {kind} author command failed, exit {e.returncode}") from e
        print(f"built {name} ({rust.target()})")
