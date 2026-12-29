"""Build a separate, opt-in FTLC 0.4.27. Never modify the installed toolchain."""
from pathlib import Path
import hashlib
import os
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
CPP = HERE.parent
sys.path.insert(0, str(CPP))
import build_ftlc
from ftlc_inputs import private_build

OUT = build_ftlc.DEFAULT / "preempt"
SOURCE = Path(os.environ.get("FTLC_SOURCE", build_ftlc.DEFAULT / "toolchain/upstream"))
FLAGS = ["-std=c++23", "-O3", "-DFTL_ARCH_X64", "-DFTL_OS_WINDOWS", "-Isrc", "-Ibuild"]


def change(path, old, new):
    text = path.read_text(encoding="utf8")
    if text.count(old) != 1:
        raise RuntimeError(f"unexpected FTLC source {path.name}: {old[:60]!r}")
    path.write_bytes(text.replace(old, new).encode())


def patch(src):
    # Construct an ordinary potentially throwing call at the lexical loop
    # boundary. Parser::call attaches the existing C++ EH cleanup chain.
    change(src/"front/parser_impl.h", "    Stmt* statement_inner();",
           "    Stmt* rutis_poll(SrcLoc);\n    Stmt* statement_inner();")
    code = src/"front/parse_stmts.cpp"
    change(code, "Stmt* Parser::statement_inner() {",
           (HERE/"poll.inc").read_text(encoding="utf8")+"\nStmt* Parser::statement_inner() {")
    def wrap(expr):
        return ("Stmt* slice = rutis_poll(loc);\n            s->body = "+expr+";\n"
                "            if (slice) s->body = block_of({slice, s->body}, loc);")
    change(code, "            s->body = scoped_statement();\n            bounds_quiet_ -= dead;\n"
           "            break_depth_.pop_back();",
           "            "+wrap("scoped_statement()")+"\n            bounds_quiet_ -= dead;\n"
           "            break_depth_.pop_back();")
    change(code, "            s->body = scoped_statement();\n            break_depth_.pop_back();\n"
           "            cont_depth_.pop_back();\n            expect(Tok::KwWhile);",
           "            "+wrap("scoped_statement()")+"\n            break_depth_.pop_back();\n"
           "            cont_depth_.pop_back();\n            expect(Tok::KwWhile);")
    change(code, "            s->body = cond_body();\n            bounds_quiet_ -= dead;\n            if (bounds)",
           "            "+wrap("cond_body()")+"\n            bounds_quiet_ -= dead;\n            if (bounds)")
    change(code, "    Stmt* body = cond_body();\n    break_depth_.pop_back();",
           "    Stmt* slice = rutis_poll(loc);\n    Stmt* body = cond_body();\n"
           "    if (slice) body = block_of({slice, body}, loc);\n    break_depth_.pop_back();")
    change(code, "    body->list().push_back(cond_body());\n    break_depth_.pop_back();",
           "    if (auto* slice = rutis_poll(loc)) body->list().push_back(slice);\n"
           "    body->list().push_back(cond_body());\n    break_depth_.pop_back();")
    change(code, "            else pending_gotos_[fn_][g.label].push_back(std::move(g));\n            return b;",
           "            else pending_gotos_[fn_][g.label].push_back(std::move(g));\n"
           "            if (auto* slice = rutis_poll(loc)) return block_of({slice,b},loc);\n            return b;")
    # Expose addresses, never hardcoded offsets. Save FTLC's exception TLS on
    # a switch, including the currently handled exception used by rethrow.
    change(src/"front/sema_exprs.cpp", "Expr* Parser::call(Func* f, Vec<Expr*> args, SrcLoc loc) {",
           """Expr* Parser::call(Func* f, Vec<Expr*> args, SrcLoc loc) {
    if (exc_active_ && f->extern_c && interner().name(f->name)=="rutis_ftlc_eh_slot" &&
        args.size()==1 && args[0]->kind==ExprKind::Int) {
        Var* v[]={exc_active_,exc_obj_,exc_type_,exc_hobj_,exc_htype_,exc_parked_};
        auto i=args[0]->ival;
        if (i>=0 && i<6) return cast(addr_of(var_ref(v[i],loc)),ptr(void_type));
    }""")


def compiler(source=SOURCE, out=OUT, force=False, async_mode=False, automatic=False, previous=False):
    cc = build_ftlc.compiler(os.environ.get("FTLC"))
    with private_build(cc, source, out):
        return _compile(cc, source, out, force, async_mode, automatic, previous)


def _compile(cc, source, out, force, async_mode, automatic, previous):
    if automatic and not previous:
        import extended_compiler
        out=out/'extended'
    if automatic:
        import auto_compiler
        async_mode=True
        out=out/'auto'
    if async_mode:
        import async_compiler
        out = out/'async'
    stage = out/"compiler"
    exe = out/"ftlc-preempt.exe"
    stamp = stage/"signature"
    digest = hashlib.sha256(Path(cc).read_bytes())
    if automatic and not previous:
        for part in ('extended_compiler.py','extended_runtime.inc','foreign_compiler.py'):
            digest.update((HERE/part).read_bytes())
    if automatic:
        for part in ('auto_compiler.py','io_hooks.inc'):
            digest.update((HERE/part).read_bytes())
    if async_mode:
        for part in ('async_compiler.py', 'interrupt.inc'):
            digest.update((HERE/part).read_bytes())
    for file in [Path(__file__), HERE/"poll.inc", *sorted((source/"src").rglob("*"))]:
        if file.is_file():
            digest.update(file.name.encode())
            digest.update(file.read_bytes())
    if not force and exe.exists() and stamp.exists() and stamp.read_text()==digest.hexdigest():
        return exe
    stage.mkdir(exist_ok=True, parents=True)
    shutil.copytree(source/"src", stage/"src", dirs_exist_ok=True)
    shutil.copy2(source/"LICENSE", stage/"LICENSE")
    (stage/"build").mkdir(exist_ok=True)
    patch(stage/"src")
    if async_mode:
        async_compiler.patch(stage/"src", change)
    if automatic:
        auto_compiler.patch(stage/"src",change)
        if not previous:
            extended_compiler.patch(stage/"src",change)
            import foreign_compiler
            foreign_compiler.patch(stage/"src",change)

    def run(*args):
        subprocess.run(args, cwd=stage, check=True, timeout=240)

    run(cc, "-std=c++23", "-O3", "src/tools/mkembed.cpp", "-o", "build/mkembed.exe")
    run(stage/"build/mkembed.exe", "src", "build", "x64-windows")
    run(cc, *FLAGS, "src/tools/mkimage.cpp", "-o", "build/mkimage.exe")
    run(stage/"build/mkimage.exe", "build/libimage.bin", "build/libimage_embed.cpp")
    run(cc, *FLAGS, "--cache=off", "-static", "src/unity.cpp", "-o", exe.as_posix())
    stamp.write_text(digest.hexdigest())
    return exe


if __name__ == "__main__":
    print(compiler())
