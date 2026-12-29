"""Dependency resolver, archive validation and preservation of user-owned files."""
from pathlib import Path
import tempfile
import sys

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/"tools"))
from rutis_dev.packages import (Error, MANIFEST, Package, archive_bytes, encode, matches,
                                resolve, version)
from rutis_dev.project import Project, create
from rutis_dev.delivery import SDK


def rejects(message,fn):
    try:
        fn()
    except Error as e:
        assert message in str(e),(message,str(e))
    else:
        raise AssertionError("expected "+message)


with tempfile.TemporaryDirectory(prefix="rutis pkgs ") as tmp:
    base=Path(tmp)
    store=base/"store"
    store.mkdir()

    def put(name,v,*,sdk=1,other=None,**deps):
        path=store/f"{name}-{v}.rutispkg"
        data={MANIFEST:encode(dict(name=name,kind="headers",format=1,version=v,
                                   sdk=sdk,plugins={},dependencies=deps)),
              "include/step.hpp":b"// ok"}
        data.update(other or {})
        path.write_bytes(archive_bytes(data))
        return path

    def solve(deps,lock=None,update=False):
        return resolve(base,store,deps,lock or {},update)

    assert matches(version("1.5.0"),"^1.0.0") and not matches(version("1.5.0"),"~1.0.0")
    assert matches(version("0.2.7"),"^0.2.3") and not matches(version("0.3.0"),"^0.2.3")
    assert not matches(version("0.0.8"),"^0.0.7") and matches(version("0.0.7"),"^0.0.7")
    rejects("invalid version",lambda:version("1.2.3-beta"))
    put("left","1.0.0",common="1.0.0")
    put("left","1.1.0",common="2.0.0")
    put("right","1.0.0",common="^1.0.0")
    put("common","1.0.0")
    put("common","2.0.0")
    graph=solve(dict(left="^1.0.0",right="*"))
    assert graph["left"].meta["version"]=="1.0.0"
    pins={n:pkg.record() for n,pkg in graph.items()}
    assert solve({"left":"*"},pins)["left"].meta["version"]=="1.0.0"
    assert solve({"left":"*"},pins,True)["left"].meta["version"]=="1.1.0"
    rejects("no compatible package: common",lambda:solve(dict(left="1.1.0",right="*")))
    put("first","1.0.0",second="*")
    put("second","1.0.0",first="*")
    rejects("dependency cycle",lambda:solve({"first":"*"}))
    put("left","1.0.0",other={"include/step.hpp":b"changed"})
    rejects("package contents changed",lambda:solve({"left":"1.0.0"},pins,True))
    put("newer","1.0.0",sdk=2)
    rejects("incompatible package",lambda:solve({"newer":"*"}))
    for key in ("../outside",r"..\outside","/abs","include/aux.hpp","include//x.hpp","include/STEP.hpp","run.sh"):
        path=put("bad","1.0.0",other={key:b"bad"})
        rejects("file",lambda:Package.read(path))
    assert not (base/"outside").exists()
    print("PASS stable versions, diamond backtracking, pinning, cycles, digest and archive validation")

    root=base/"myapp"
    create(root,"app",SDK)
    project=Project(root)
    project.add("common@1.0.0")
    project.install(store,SDK)
    marker=root/".rutis/managed"
    marker.write_text("user")
    rejects("unmanaged",lambda:project.install(store,SDK))
    assert marker.read_text()=="user"
    print("PASS unmanaged files preserved")
