"""Build the project-aware FTLC and Rutis development host (Windows x64)."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
CPP = HERE.parent
sys.path.insert(0,str(CPP/"resident"))
import build as embedded
import build_ftlc
import frontend

DEFAULT = build_ftlc.DEFAULT/"project"


def change(path, old, new):
    text = path.read_text(encoding="utf-8")
    if text.count(old)!=1:
        raise RuntimeError(f"unexpected FTLC source: {path.name} {old[:50]!r}")
    path.write_bytes(text.replace(old,new).encode())


def stage_compiler(cc, source, out):
    original = embedded.prepare(cc,source,out)
    stage = out/"compiler"
    shutil.copytree(original/"build",stage/"build",dirs_exist_ok=True)
    src = stage/"src"
    shutil.copytree(original/"src",src,dirs_exist_ok=True)
    # Share the session-lifetime fixes, but retain the normal multi-TU
    # driver, static initialization and native x64 backend.
    for name in ("arch/x64/codegen.cpp","arch/x64/win64.h","backend/backend.h",
                 "driver/main.cpp","front/parser.cpp"):
        shutil.copyfile(source/"src"/name,src/name)
    change(src/"front/sema_exceptions.cpp","    if (added) exc_types_.push_back(t);",
           """    if (added) {
        exc_types_.push_back(t);
        Ftl::project_exceptions.push_back(exc_type_name(t));
    }""")
    change(src/"ir/ir.h","    u32 decl_line = 0;", """    u32 decl_line = 0;
    String project_type;""")
    change(src/"ir/lower.cpp","        f->user_body = src->user_def;",
           """        f->user_body = src->user_def;
        if (!src->runtime && src->ty) f->project_type=Types::display(src->ty);
        if (!src->runtime) f->decl_line=(src->def_loc.line ? src->def_loc : src->loc).line;""")
    change(src/"front/parse_decls.cpp","        finish_function_warnings(fn_, b, diag_body_start, diag_errs);",
           """#ifdef RUTIS_ENGINE
        if (diag_body_start < pos_ && toks_[diag_body_start].kind==Tok::LBrace
            && toks_[pos_-1].kind==Tok::RBrace)
            Ftl::project_span(toks_[diag_body_start].loc(),toks_[pos_-1].loc(),fn_,tu_count_,diag_body_start,decl_seq_);
#endif
        finish_function_warnings(fn_, b, diag_body_start, diag_errs);""")
    change(src/"support/common.h","struct SrcLoc { u32 line = 0, col = 0; };",
           """struct SrcLoc { u32 line = 0, col = 0; };
inline Vec<String> project_exceptions;
#ifdef RUTIS_ENGINE
void project_span(SrcLoc,SrcLoc,void*,usize,usize,u32);
#endif""")
    change(src/"front/include_expand.cpp","String read_source(const char* path) {",
           """#ifdef RUTIS_ENGINE
const String& project_source(const char* path);
#endif
String read_source(const char* path) {
#ifdef RUTIS_ENGINE
    return project_source(path);
#endif""")
    change(src/"front/include_expand.cpp","StringView read_included_file(const char* path, String& owned) {",
           """StringView read_included_file(const char* path, String& owned) {
#ifdef RUTIS_ENGINE
    return project_source(path);
#endif""")
    change(src/"unity.cpp",'#include "arch/x64/codegen.cpp"',"""#ifdef RUTIS_ENGINE
#include "source.inc"
#endif
#include "arch/x64/codegen.cpp" """.rstrip())
    change(src/"support/diag.cpp",'    throw std::runtime_error("compile-error");',
           """#ifdef RUTIS_ENGINE
    throw std::runtime_error("compile-error");
#else
    std::exit(diag_state().errors ? 1 : 0);
#endif""")
    # Local passes only on the embedded compiler. Whole-program optimization
    # could inline or specialize the application across hot-call boundaries.
    change(src/"ir/pipeline.cpp","            if (inlined && f.o0_vector && has_vector_accesses(f)) {",
           """#ifdef RUTIS_ENGINE
            const char* src=nullptr;
            u32 row=0;
            if (f.decl_line) diag_line_file(f.decl_line,&src,&row);
            StringView path=src?src:"";
            if (!path.contains("cpp/src/") && !path.contains("cpp/include/")) {
                note_undefined_calls(f);
                if (sink) sink->take(f);
                return;
            }
#else
            const char* path=nullptr;
            u32 line=0;
            if (f.decl_line) diag_line_file(f.decl_line,&path,&line);
            StringView where=path?path:"";
            if (!where.contains("cpp/src/") && !where.contains("cpp/include/")) {
                Function* trig[2]={};
                end_noreturn_blocks(f);
                fold_unreachable(f);
                cleanup_function(m,f);
                optimize_function(m,f,2,trig,nullptr,nullptr,false);
                note_undefined_calls(f);
                if(sink) sink->take(f);
                return;
            }
#endif
            if (inlined && f.o0_vector && has_vector_accesses(f)) {""")
    code = src/"arch/x64/codegen.cpp"
    change(code, "void Executable::take(IR::Function& f) {",
           """#include "project_codegen.inc"
void Executable::take(IR::Function& f) {
#ifdef RUTIS_ENGINE
    if (Project::reuse(f,*m_,opts_)) return;
#endif""")
    change(code,"    IR::Module& m = *m_;\n    Image& img = s_->img;",
           """    IR::Module& m = *m_;
#ifdef RUTIS_ENGINE
    Project::capture(m);
    return;
#endif
    Image& img = s_->img;""")
    change(code,"        delete &code_of(f);\n        f->code = nullptr;", "")
    change(code,"    write_executable(path, img.link, m);",
           """    Project::dispatch(img,m);
    img.link.code = img.a.code.data(), img.link.code_size = img.a.code.size();
    write_executable(path, img.link, m);
    for (auto* f:m.funcs) {delete &code_of(f); f->code=nullptr;}""")
    change(src/"os/linux/elf.cpp","    if (img.debug) debug = dwarf_sections(img, image_base + text_off, m, glob_addr);",
           """    Project::manifest(m, image_base + text_off, glob_addr, tcb_addr, image_at);
    if (img.debug) debug = dwarf_sections(img, image_base + text_off, m, glob_addr);""")
    change(src/"driver/main.cpp","        exe.copies = true;", """#if !defined(RUTIS_ENGINE)
        exe.copies = true;
#endif""")
    change(src/"driver/main.cpp","        memo.init();", """#if !defined(RUTIS_ENGINE)
        memo.init();
#endif""")
    change(src/"driver/main.cpp","    auto [img, img_size] = library_image();",
           "    auto img = Ftl::lib_image; auto img_size = Ftl::lib_image_size;")
    change(src/"driver/main.cpp", "int main(int argc, char** argv) {",
           """#ifdef RUTIS_ENGINE
int unused_ftlc_cli(int argc, char** argv) {
#else
int main(int argc, char** argv) {
#endif""")
    frontend.patch(src,change)
    return stage


def main():
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--source",type=Path,default=embedded.SOURCE)
    cli.add_argument("--compiler",default=os.environ.get("FTLC"))
    cli.add_argument("--out-dir",type=Path,default=DEFAULT)
    cli.add_argument("--tool-only",action="store_true")
    cli.add_argument("--host-only",action="store_true")
    args=cli.parse_args()
    cc=build_ftlc.compiler(args.compiler)
    out=args.out_dir.resolve()
    out.mkdir(exist_ok=True,parents=True)
    stage=stage_compiler(cc,args.source.resolve(),out)
    tool=out/"ftlc-project.exe"
    flags=[*embedded.FLAGS,"-I"+HERE.as_posix(),"-static","--cache=off"]
    if not args.host_only:
        subprocess.run([cc,*flags,"src/unity.cpp","-o",tool.as_posix()],cwd=stage,check=True,timeout=240)
    if args.tool_only:
        return
    exe=out/"rutis-project.exe"
    # Keep the original sources with the executable for first launch after edits.
    sources = [p for d in ("src","include") for p in (CPP/d).rglob("*")
               if p.suffix in (".cpp",".hpp",".h",".inc")] + [HERE/"stub.cpp"]
    with (stage/"build/project_sources.inc").open("w", encoding="utf-8", newline="\n") as f:
        for file in sorted(sources):
            name = file.relative_to(CPP.parent).as_posix()
            body = file.read_text(encoding="utf-8-sig")
            if ')rutis"' in body:
                raise RuntimeError(f"raw-string delimiter found in {file}")
            f.write(f'add("{name}",R"rutis({body})rutis");\n')
    cmd=build_ftlc.command(tool,CPP,exe,opt="-O0",jobs=4)
    cmd[1:1]=[*flags[2:-1],"-DRUTIS_PROJECT","-DRUTIS_ENGINE"]
    cmd.insert(-2,(HERE/"engine.cpp").as_posix())
    subprocess.run(cmd,cwd=stage,check=True,timeout=240)
    print(exe)


if __name__=="__main__":
    main()
