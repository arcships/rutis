"""Build the native FTLC module compiler from a digest-pinned upstream release."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess as sp
import sys
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent
LOCK = json.loads((HERE/"release.json").read_bytes())
VERSION = LOCK["version"]
WINDOWS = sys.platform == "win32"
SUFFIX = ".exe" if WINDOWS else ""


def fetch(cache, name, offline):
    target = cache/name
    expected = LOCK["sha256"][name]
    if not target.exists():
        if offline:
            raise SystemExit(f"Missing offline input {target}")
        url = f"https://github.com/rysana-os/ftlc/releases/download/{VERSION}/{name}"
        with tempfile.TemporaryDirectory(dir=cache) as tmp:
            copy = Path(tmp)/name
            sp.run(["curl.exe" if WINDOWS else "curl","-fsSL","--retry","4","-o",copy,url],check=True)
            if sha256(copy.read_bytes()).hexdigest()!=expected:
                raise SystemExit(f"SHA-256 mismatch for {name}")
            copy.replace(target)
    if sha256(target.read_bytes()).hexdigest()!=expected:
        raise SystemExit(f"SHA-256 mismatch for {name}")
    return target


def change(path, before, after):
    text = path.read_text(encoding="utf8")
    if text.count(before)!=1:
        raise SystemExit(f"Upstream layout changed at {path.name}: {before[:70]}")
    path.write_text(text.replace(before,after),encoding="utf8",newline="\n")


def prepare(src, arch):
    # One short-lived compiler per unit. No target startup, runtime or exit hooks.
    change(src/"front/parser.cpp", """    prog_.roots.push_back(rt(HookId::rt_exit));
    if (!target_start_hook.empty() && runtime_func(target_start_hook))
        prog_.roots.push_back(rt(target_start_hook));""", "")
    change(src/"driver/main.cpp", "bool reactor = false;", "bool reactor = true;")
    shutil.copyfile(HERE.parent/"src/contracts.hpp",src/"rutis_contracts.hpp")
    change(src/"driver/main.cpp","namespace Ftl::Backend {",
           '#include "rutis_contracts.hpp"\n'+(HERE/"ownership.inc").read_text("utf8")+
           "\nnamespace Ftl::Backend {")
    change(src/"driver/main.cpp","Program prog = parse(lx, user_start, cxx);",
           "Program prog = parse(lx, user_start, cxx);\n    if (!diag_errors()) Ftl::RutisFlow::check(prog);")
    backend = src/"arch"/arch/"codegen.cpp"
    fingerprint=sha256(f"{arch}/{sys.platform}".encode())
    for dep in ("release.json","build.py","incremental.inc","ownership.inc",arch+".inc","../src/contracts.hpp"):
        fingerprint.update((HERE/dep).read_bytes())
    cache=(HERE/"incremental.inc").read_text("utf8").replace("@WORKER_ID@",fingerprint.hexdigest())
    change(backend,"namespace Ftl::Backend {",'#include "rutis_contracts.hpp"\n'+cache+"\nnamespace Ftl::Backend {")
    driver=src/"driver/main.cpp"
    change(driver,'else if (a == "--cache" ||', 'else if (a == "--rutis-incremental") Ftl::RutisCache::requested=true;\n        else if (a == "--cache" ||')
    change(driver,"Ftl::RutisFlow::check(prog);",
           "Ftl::RutisFlow::check(prog);\n    if (opt.opt_level==0) Ftl::RutisCache::begin(opt.output);")
    change(driver,"exe.write(opt.output.c_str());","exe.write(opt.output.c_str());\n        Ftl::RutisCache::finish(opt.output);")
    if arch=="x64":
        change(backend,"code_of(f, *m_, opts_, out, s_->pool);","""auto key=RutisCache::keyOf(f);
        if (!RutisCache::restore(key,out.a.code)) {
            code_of(f, *m_, opts_, out, s_->pool);
            if (!out.entry && !out.line_aligned && !out.frame_bytes && !out.spill_slots &&
                out.calls.empty() && out.abs.empty() && out.asm_calls.empty() && out.pool.empty())
                RutisCache::save(key,out.a.code);
        }""")
        change(backend,"return (v->op == Op::GlobalAddr || v->op == Op::StrAddr) && skip_[v->id] == Fold::Remat && !pie_",
               "return v->op == Op::GlobalAddr && skip_[v->id] == Fold::Remat && !pie_")
        anchor = "void Executable::write(const char* path) {\n    IR::Module& m = *m_;\n    Image& img = s_->img;"
    else:
        generate="generate(&f, *m_, *code, opts_.optimize, target_os_macos || opts_.debug || opts_.frame_pointer);"
        change(backend,generate,"""auto key=RutisCache::keyOf(f);
    if (!RutisCache::restore(key,code->a.code)) {
        """+generate+"""
        if (!code->tables && (code->pool==SIZE_MAX || code->pool==code->a.pos()) && code->calls.empty() && code->data.empty() && code->code_words.empty())
            RutisCache::save(key,code->a.code);
    }""")
        anchor = "void Executable::write(const char* path) {\n    IR::Module& m = *m_;"
        change(backend,"    if constexpr (target_os_macos) {\n        for (u32 k = 0; k < 3; ++k) a.ins(mov_reg(1, 19 + k, k));",
               "    return;\n    if constexpr (target_os_macos) {\n        for (u32 k = 0; k < 3; ++k) a.ins(mov_reg(1, 19 + k, k));")
    change(backend,anchor,anchor+"\n    {\n"+(HERE/(arch+".inc")).read_text("utf8")+"\n    }")


def build(out,cache,offline,arch):
    out.mkdir(parents=True,exist_ok=True)
    cache.mkdir(parents=True,exist_ok=True)
    system = {"win32":"windows","linux":"linux","darwin":"macos"}[sys.platform]
    cpu = {"arm64":"a64","aarch64":"a64","x86_64":"x64","amd64":"x64"}[platform.machine().lower()]
    if not arch:
        arch = cpu
    archive = fetch(cache,f"ftlc-{VERSION}-src.tar.gz",offline)
    license_file = fetch(cache,"apache-2.0.txt",offline)
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        with tarfile.open(archive) as z:
            z.extractall(tmp,filter="data")
        root = Path(tmp)/("ftlc-"+VERSION)
        prepare(root/"src",arch)
        cc = root/("bootstrap"+SUFFIX)
        # Upstream has no x64 macOS bootstrap. Build the same unity source
        # with Clang, adapting Darwin's stat fields for the POSIX host code.
        intel = system=="macos" and cpu=="x64"
        if intel:
            sanity=root/"src/support/sanity.h"
            change(sanity, "defined(__linux__) &&", "(defined(__linux__) || defined(__APPLE__)) &&")
            change(sanity,"__clang_major__ < 18","__clang_major__ < 18 && !defined(__apple_build_version__)")
            support=root/"src/support/support.cpp"
            change(support,"madvise(reinterpret_cast<void*>(aligned), len, MADV_HUGEPAGE);","")
            change(support,"sched_getaffinity(0, sizeof m, reinterpret_cast<cpu_set_t*>(m.data())) == 0",
                   "false /* Darwin uses the hardware_concurrency fallback */")
            cc=shutil.which("clang++")
            options=["-O1","-w","-fsigned-char","-fbracket-depth=2048",
                     "-Dst_mtim=st_mtimespec","-Dst_ctim=st_ctimespec"]
        else:
            shutil.copyfile(fetch(cache,f"ftlc-{cpu}-{system}",offline),cc)
            cc.chmod(0o755)
            options=["-O2","-j2","--cache=off"]
            if cpu=="a64" and system=="linux":
                options.append("-fsigned-char")
        gen = root/"build"
        gen.mkdir()
        def run(*args):
            sp.run(args,cwd=root,check=True,timeout=1200 if intel else 600)
        def compile(source,name,*flags):
            exe=gen/(name+SUFFIX)
            run(cc,"-std=c++23",*options,"-Isrc","-Ibuild",*flags,source,"-o",exe)
            return exe
        target = "windows" if arch=="x64" else "macos"
        flags=["-DFTL_ARCH_"+arch.upper(),"-DFTL_OS_"+target.upper()]
        run(compile("src/tools/mkembed.cpp","mkembed"),"src","build",arch+"-"+target)
        run(compile("src/tools/mkimage.cpp","mkimage",*flags),"build/libimage.bin","build/libimage_embed.cpp")
        worker=compile("src/unity.cpp","rutis-ftlc",*flags,*([] if intel else ["-static"]))
        run(worker,"--version")
        # Check the export ABI and format before installing the compiler,
        # also when --arch emits code for a different CPU.
        probe = gen/"probe.cpp"
        probe.write_text('extern "C" __attribute__((export_name("rutis_entry"))) '
                         'long long probe(int a,int b,int c,int d) { return a+b+c+d; }\n',encoding="ascii")
        image = gen/"probe.bin"
        run(worker,"-std=c++23","-O0","--cache=off",probe,"-o",image)
        marker = b"RUTIS-X2" if arch=="x64" else b"RUTIS-A2"
        data=image.read_bytes()
        if not data.startswith(marker) or len(data)<=len(marker):
            raise SystemExit("Invalid native FTLC module format")
        shutil.copyfile(root/"LICENSE",out/"FTLC-LICENSE")
        shutil.copyfile(license_file,out/"FTLC-APACHE-2.0.txt")
        worker.replace(out/worker.name)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out",type=Path)
    parser.add_argument("--cache",type=Path,default=Path("target/ftlc-cache"))
    parser.add_argument("--offline",action="store_true")
    parser.add_argument("--arch",choices=("x64","a64"))
    args=parser.parse_args()
    build(args.out.resolve(),args.cache.resolve(),args.offline,args.arch)
