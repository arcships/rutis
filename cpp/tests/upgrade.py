"""End-to-end activation, rollback and crash boundaries with real CLI hosts."""
from contextlib import contextmanager
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace

from rust_workflow import CPP, change, clients, installed, session

TOOL = CPP/"tools/rutis.py"
HOST = Path(sys.argv[1]).resolve()


@contextmanager
def live(app, user, mode):
    env = dict(user.env, RUTIS_PYTHON_PATH=str(CPP.parent/"python/rutis"))
    p = subprocess.Popen([HOST,mode,"--stdio","--wait-ready"],cwd=app,env=env,stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE,stderr=subprocess.STDOUT,encoding="utf8",errors="replace")
    _, read, request, call, _ = session(p)
    try:
        assert json.loads(read()[7:])["ok"]
        def state():
            return request("status")["rows"]["counter"]["generation"], call("counter.value")
        yield read, call, state
        request("shutdown")
        assert p.wait(timeout=15)==0
    finally:
        if p.poll() is None:
            p.stdin.close()
            p.wait(timeout=15)


def interrupt(app,user,phase):
    # Inject a hard process exit at real filesystem boundaries. The product
    # contains no kill switches or shortcuts around the participant vote.
    code = """
import os,runpy,sys
from pathlib import Path
tool,app,phase = sys.argv[1:]
# rutis.py resolves -C before staging. Windows runner temp paths can
# contain short (8.3) names. Compare against the same canonical root.
root=Path(app).resolve()
sys.path.insert(0,str(Path(tool).parent))
from rutis_dev import upgrade
move=upgrade.move
def inject(src,dst):
    if dst==root/"rutis.lock":
        if phase=="ready":
            os._exit(79)
        if phase in ("busy", "restore-busy"):
            raise PermissionError("sharing violation")
    if phase=="restore-busy" and src==root/".rutis-upgrade/old/.rutis":
        raise PermissionError("backup still busy")
    move(src,dst)
    if phase=="old" and dst==root/".rutis-upgrade/old/.rutis":
        os._exit(79)
    if phase=="commit" and dst==root/"rutis.lock":
        os._exit(79)
upgrade.move=inject
sys.argv=[tool,"-C",app,"update"]
if phase in ("lost", "timeout"):
    from contextlib import ExitStack
    # Represent a host that parked before the swap but never votes.
    # Use the actual OS lease and wait loop, shortening only its deadline.
    name="ef0123456789abcd"
    wait=upgrade.wait_for
    def disrupt(root, goal, timeout=upgrade.TIMEOUT):
        if goal=="paused":
            (root/".rutis-upgrade"/"votes"/name/"paused").touch()
        if goal=="ready":
            if phase=="lost":
                stack.close()
            try:
                return wait(root,goal,timeout=0)
            finally:
                stack.close()
        return wait(root,goal,timeout)
    upgrade.wait_for=disrupt
    with ExitStack() as stack:
        assert stack.enter_context(upgrade.lease(root/upgrade.HOSTS/name))
        runpy.run_path(tool,run_name="__main__")
else:
    runpy.run_path(tool,run_name="__main__")
"""
    # Exercise a noncanonical project path even on machines without aliases.
    alias=app/".."/app.name
    proc=subprocess.run([sys.executable,"-B","-c",code,TOOL,alias,phase],env=user.env,
                        capture_output=True,encoding="utf8",errors="replace",timeout=90)
    failures={"busy":"sharing violation","restore-busy":"Recovery pending: backup still busy",
              "lost":"host exited during upgrade","timeout":"host timeout waiting for ready"}
    if phase in failures:
        assert proc.returncode==1 and failures[phase] in proc.stderr,proc.stderr
    else:
        assert proc.returncode==79,(phase,proc.stdout,proc.stderr)


def run(root):
    author,user=clients(root,SimpleNamespace(host=str(HOST),tool=TOOL))
    app,counter,reader=root/"shop",root/"counter",root/"reader"
    for name,lang in [("shop","app"),("counter","cpp"),("reader","py"),("scale","headers")]:
        author(root,"new",name,"--kind",lang)
    author(counter,"publish")
    author(root/"scale","publish")
    author(reader,"publish")
    user(app,"add","counter@^1.0.0","reader@^1.0.0")
    note=app/"user-note.txt"
    note.write_bytes(b"unchanged")
    before=installed(app)
    user(app,"verify")
    def unchanged():
        assert user(app,"verify")=="verified rutis.lock"
        assert not (app/".rutis-upgrade").exists()
        assert installed(app)==before and note.read_bytes()==b"unchanged"
        assert user(app,"invoke","counter.value")=="0"
        assert user(app,"invoke","reader.read")=="1"

    # No dev session: schema checks alone miss apply failures.
    change(reader/"reader.py","    class Service:",'    raise ValueError("reader startup rejected")\n    class Service:')
    change(reader/"rutis.package.json","1.0.0","1.1.0")
    author(reader,"publish")
    user(app,"update",fail="reader startup rejected")
    unchanged()
    change(reader/"reader.py",'    raise ValueError("reader startup rejected")\n',"")
    change(reader/"reader.py","return 1","return 2")
    change(reader/"rutis.package.json","1.1.0","1.2.0")
    author(reader,"publish")
    change(counter/"counter/plugin.cpp","    if (ctx.starting()",'''    if (ctx.starting() && ctx.previous_version() && ctx.number(ctx.state()) == 2) {
        ctx.save(ctx.integer(999));
        ctx.fail("counter migration refused");
        return;
    }
    if (ctx.starting()''')
    change(counter/"counter/plugin.cpp","+ delta","+ delta * 10")
    change(counter/"rutis.package.json","1.0.0","1.1.0")
    author(counter,"add","scale@1.0.0")
    author(counter,"publish")
    print("PASS offline Python startup failure, restart into previous packages",flush=True)

    # A live editor excludes both a second writer and inspection of a
    # partially swapped tree. A dead process leaves no permanent PID lock.
    sys.path.insert(0,str(CPP/"tools"))
    from rutis_dev.upgrade import lease
    with lease(app/".rutis-edit") as acquired:
        assert acquired
        user(app,"update",fail="project edit in progress")
        user(app,"verify",fail="project edit in progress")
    (app/".rutis-stage-hosts").mkdir(exist_ok=True)
    (app/".rutis-stage-hosts"/"abcd1234abcd1234").touch()
    if os.name=="nt":
        with (app/"rutis.lock").open("rb"):
            user(app,"update",fail="Previous version retained")
        unchanged()
        print("PASS real Windows lockfile sharing violation",flush=True)
    for phase in ("lost","timeout"):
        interrupt(app,user,phase)
        assert installed(app)==before and not (app/".rutis-upgrade").exists()
    interrupt(app,user,"restore-busy")
    saved=app/".rutis-upgrade/old/.rutis"
    assert (saved/"managed").is_file() and not (app/".rutis").exists()
    unchanged()
    print("PASS missing vote, host exit and retry after a blocked restore",flush=True)
    interrupt(app,user,"old")
    result=subprocess.run([HOST,"invoke","reader.read","[]"],cwd=app,
                          env=dict(user.env,RUTIS_PYTHON_PATH=str(CPP.parent/"python/rutis")),
                          text=True,capture_output=True,timeout=45)
    assert result.returncode==0 and result.stdout.strip()=="1",(result.stdout,result.stderr)
    unchanged()
    interrupt(app,user,"ready")
    # Another hard exit halfway through undo. There must still be a full
    # backup and a fresh CLI operation must finish the interrupted rollback.
    journal=app/".rutis-upgrade"
    (app/".rutis").rename(journal/"new/.rutis")
    assert (journal/"old/.rutis/managed").is_file()
    unchanged()
    print("PASS recovery between renames and immediately before lock publication",flush=True)
    # Both configuration names refer to the same installed dependencies.
    (app/"rutis.dev.json").write_bytes((app/"rutis.json").read_bytes())
    with live(app,user,"dev") as first, live(app,user,"run") as second:
        r1,c1,s1=first
        r2,c2,s2=second
        assert c1("counter.next",1)==1 and c2("counter.next",2)==2
        a,b=s1(),s2()
        user(app,"update",fail="counter migration refused")
        r1("rutis-host: reload rejected")
        r2("rutis-host: reload rejected")
        assert (s1(),s2())==(a,b)
        assert c1("reader.read")==c2("reader.read")==1
        unchanged()
        assert not (app/".rutis/metadata/scale").exists()
        print("PASS one of two live hosts vetoed migration, old generations and transitive tree retained",flush=True)

        assert c2("counter.next")==3
        b=s2()
        for phase in ("busy","ready"):
            interrupt(app,user,phase)
            r1("rutis-host: reload rejected")
            r2("rutis-host: reload rejected")
            assert (s1(),s2())==(a,b)
            assert installed(app)==before
            unchanged()
        print("PASS publication failure and writer death after both hosts voted",flush=True)

        interrupt(app,user,"commit")
        r1("rutis-host: reloaded")
        r2("rutis-host: reloaded")
        assert s1()[0]!=a[0] and s2()[0]!=b[0]
        assert c1("counter.next")==11 and c2("counter.next")==13
        assert c1("reader.read")==c2("reader.read")==2
    user(app,"verify")
    assert "scale@1.0.0 headers (transitive)" in user(app,"list")
    assert user(app,"invoke","counter.next")=="10"
    assert user(app,"invoke","reader.read")=="2"
    user(app,"install","--frozen")
    assert note.read_bytes()==b"unchanged"
    assert not (app/".rutis-upgrade").exists()
    print("PASS committed crash recovery, two independent snapshots, frozen restart",flush=True)

    # Explicit re-pins and transitive changes use the same transaction.
    # The application manifest must also survive a failed replacement.
    current=installed(app)
    user(app,"add","reader@1.1.0",fail="reader startup rejected")
    assert installed(app)==current
    user(app,"add","reader@1.0.0")
    assert user(app,"invoke","reader.read")=="1"
    assert user(app,"invoke","counter.next")=="10"
    before=installed(app)
    change(counter/"rutis.package.json","1.1.0","1.2.0")
    change(counter/"counter/plugin.cpp","void plugin(","invalid cpp syntax (")
    author(counter,"publish")
    user(app,"update",fail="Previous version retained")
    assert installed(app)==before
    assert user(app,"invoke","counter.next")=="10"
    assert note.read_bytes()==b"unchanged"
    print("PASS explicit pin rollback, successful cold replacement and C++ compile rejection",flush=True)


with tempfile.TemporaryDirectory(prefix="rutis upgrade ") as work:
    run(Path(work))
