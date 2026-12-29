#!/usr/bin/env python3
"""Develop C++, Rust and Python plugins with the Rutis C++ host."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
from zipfile import BadZipFile
from rutis_dev import delivery, rust
from rutis_dev.packages import KINDS, Error, publish
from rutis_dev.project import Project, create, editing


def cli():
    parser=argparse.ArgumentParser(prog="rutis",description=__doc__)
    parser.add_argument("-C",type=Path,default=Path.cwd(),help="project directory")
    sub=parser.add_subparsers(dest="action",required=True)
    new=sub.add_parser("new",help="create an app or a publishable package")
    new.add_argument("path",type=Path)
    new.add_argument("--kind",choices=("app",*KINDS),default="app")
    plugin=sub.add_parser("plugin",help="add a local plugin and wire its row")
    plugin.add_argument("name")
    plugin.add_argument("--lang",choices=("cpp","py",*rust.KINDS),default="cpp")
    build=sub.add_parser("build",help="compile local Rust plugins using Cargo")
    build.add_argument("module",nargs="?",help="only build this Rust plugin")
    build.add_argument("--locked",action="store_true",help="require an existing up-to-date Cargo.lock")
    for cmd in (new,plugin):
        group=cmd.add_mutually_exclusive_group()
        group.add_argument("--uses",metavar="COUNTER",help="provide read() via COUNTER.next()")
        group.add_argument("--listen",metavar="EVENT",help="count events in a C++ or Rust subscriber")
    for name,help in [
        ("add","install a directory or name@range and its dependencies"),
        ("remove","remove direct dependencies and prune orphaned packages"),
        ("install","restore dependencies using rutis.lock"),
        ("update","resolve the latest compatible versions"),
        ("publish","write an immutable package to a directory registry"),
    ]:
        cmd=sub.add_parser(name,help=help)
        cmd.add_argument("--registry",type=Path,default=Path(os.environ.get("RUTIS_REGISTRY",Path.home()/".rutis/registry")))
        if name in ("add","remove"):
            cmd.add_argument("packages",nargs="+")
        if name=="install":
            cmd.add_argument("--frozen",action="store_true",help="reject changes to the manifest or lock")
    sub.add_parser("list",help="show installed packages")
    sub.add_parser("verify",help="verify installed files against rutis.lock")
    check=sub.add_parser("check",help="check the service graph and configuration")
    check.add_argument("--json",action="store_true")
    for name in ("run","dev"):
        sub.add_parser(name,help="start the host"+(" with hot reload" if name=="dev" else "")).add_argument("--stdio",action="store_true")
    inv=sub.add_parser("invoke",help="invoke a service method")
    inv.add_argument("method")
    inv.add_argument("args",nargs="?",default="[]")
    sub.add_parser("test",help="run each tests/*.json in a fresh live host")
    sub.add_parser("bundle",help="validate and package an application").add_argument("--out",type=Path,default=Path("dist"))
    return parser.parse_args()


def main():
    if sys.version_info < (3,12):
        raise Error("development tools require Python 3.12+")
    opts=cli()
    root=opts.C.resolve()
    name=opts.action
    if name=="new":
        return create(root/opts.path,opts.kind,delivery.SDK,opts.uses,opts.listen)
    if name in ("plugin","build","add","remove","install","update"):
        with editing(root):
            project=Project(root)
            if name=="build":
                return rust.build(project,opts.module,opts.locked)
            if name=="plugin":
                return project.plugin(opts.name,opts.lang,opts.uses,opts.listen)
            for item in getattr(opts,"packages",[]):
                if name=="add":
                    project.add(item)
                else:
                    project.remove(item)
            return project.install(root/opts.registry,delivery.SDK,update=name=="update",
                                   frozen=getattr(opts,"frozen",False))
    # Recover before reading any of the three project files, even for
    # read-only commands. Long-running hosts acquire their own lease.
    with editing(root):
        project=Project(root)
        if name not in ("run", "dev", "test"):
            return execute(project, opts)
        project.verified()
    if name=="test":
        return delivery.tests(root)
    delivery.run(root,name,*(["--stdio"] if opts.stdio else []))


def execute(project, opts):
    root, name = project.root, opts.action
    if name=="list":
        return project.list()
    if name=="publish":
        return publish(root,root/opts.registry)
    if name=="bundle":
        return delivery.bundle(project,root/opts.out)
    project.verified()
    if name=="verify":
        print("verified rutis.lock")
    elif name=="check":
        delivery.run(root,"check","--strict",*(["--json"] if opts.json else []))
    elif name=="invoke":
        if not isinstance(json.loads(opts.args),list):
            raise Error("expected an argument array")
        delivery.run(root,"invoke",opts.method,opts.args)


if __name__=="__main__":
    try:
        main()
    except (Error,OSError,ValueError,KeyError,TypeError,BadZipFile,subprocess.TimeoutExpired) as exc:
        print(f"rutis: {exc}",file=sys.stderr)
        sys.exit(1)
    except KeyboardInterrupt:
        sys.exit(130)
