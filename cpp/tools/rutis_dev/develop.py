"""Author-side binary builds. Host discovery and generation changes stay in C++."""
import subprocess
import sys
from . import delivery, languages
from .packages import Error, decode
from .project import Project, editing
from .upgrade import EditBusy


def current(root,name,kind,digest,debug):
    try:
        info=decode((root/name/"bin/manifest.json").read_bytes())
        if info.get("sourceSha256")!=digest: return False
        if kind=="go" and info.get("debug",False)!=debug: return False
        languages.validate(name,kind,info,(root/languages.program(name)).read_bytes())
        return True
    except (Error,OSError,ValueError):
        return False


def dev(project,*,stdio,debug):
    root=project.root
    arguments=["dev"]
    if stdio: arguments.append("--stdio")
    if debug: arguments.append("--debug")
    # A missing or stale Go/Swift binary is an authoring concern. Precompiled
    # dependencies and Rust packages never participate in this loop.
    local={n:k for n,k in project.meta["plugins"].items() if k in languages.BINARY}
    if not local: return delivery.run(root,*arguments)
    def build(name):
        with editing(root):
            active=Project(root)
            if active.meta["plugins"].get(name)!=local[name]:
                raise Error("plugin list changed. Restart dev")
            languages.build(active,name,False,debug=debug)
        return decode((root/name/"bin/manifest.json").read_bytes())["sourceSha256"]

    known={}
    for name,kind in local.items():
        digest=languages.source_digest(root/name)
        known[name]=digest if current(root,name,kind,digest,debug) else build(name)
    host,env=delivery.environment(root)
    process=subprocess.Popen([host,*arguments],cwd=root,env=env)
    pending={}
    try:
        while process.poll() is None:
            try: process.wait(timeout=.25)
            except subprocess.TimeoutExpired: pass
            if process.poll() is not None: break
            for name in local:
                try: digest=languages.source_digest(root/name)
                except OSError: continue
                if digest==known[name]:
                    pending.pop(name,None)
                    continue
                # Require a stable sample so an editor writing in place does not
                # trigger one build per write. A failed revision is tried once.
                if pending.get(name)!=digest:
                    pending[name]=digest
                    continue
                pending.pop(name,None)
                try: known[name]=build(name)
                except EditBusy: continue
                except (Error,OSError,ValueError,subprocess.TimeoutExpired) as error:
                    known[name]=digest
                    print(f"rutis: {name} build rejected. Keeping last binary. {error}",file=sys.stderr,flush=True)
        if process.returncode: raise SystemExit(process.returncode)
    finally:
        if process.poll() is None:
            try: process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                process.terminate()
                try: process.wait(timeout=12)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
