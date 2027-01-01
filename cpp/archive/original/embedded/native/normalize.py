"""Normalize Windows GYP output for the pinned v8-jsi source junction."""
from pathlib import Path
import re
import sys
base=Path(sys.argv[1]).absolute()
n=base/'jsi/deps/nodejs'
d=n/'out/Release'
if not (n/'jsi/deps/nodejs').is_dir():
    raise SystemExit("Unexpected GYP output. Use the jsi directory junction created by build.ps1.")
(d/'modulesdir.h').write_text('#undef MODULESDIR\n#define MODULESDIR "./lib/openssl-modules"\n')
for p in [d/'build.ninja',*(n/'jsi/deps/nodejs').rglob('*.ninja')]:
    s=p.read_text(encoding="utf8")
    if p.name=='build.ninja':
        s=re.sub(r'cl_x64 = .*?\n    .*?cl.exe"',lambda m:'cl_x64 = '+(base/'clang/bin/clang-cl.exe').absolute().as_posix(),s)
        s=s.replace('ld = link.exe','ld = '+(base/'clang/bin/lld-link.exe').absolute().as_posix())
        s=s.replace('/nologo /showIncludes','/nologo /showIncludes /clang:-Wno-unused-command-line-argument')
    if p.name=='libnode_stela_gen.ninja':
        s=s.replace('build gen\\libnode_stela\\libnode.dll.stela.stamp:','build gen\\libnode_stela\\libnode.dll.stela.stamp gen\\libnode_stela\\libnode.dll.stela.rc:')
    s=s.replace(' /Z7 ',' ').replace(' /Zi ',' ').replace(' /Ox ',' /O1 ').replace(' /O2 ',' /O1 ')
    s=s.replace('cflags_cc = /TP','cflags_cc = /TP /std:c++20')
    s=s.replace('..\\..\\..\\..\\..\\jsi\\deps\\nodejs','..\\..')
    s=s.replace('..\\..\\..\\..\\..\\jsi\\','..\\..\\..\\..\\')
    s=s.replace('obj\\..\\..\\..\\jsi\\deps\\nodejs\\','obj\\')
    s=s.replace('..\\..\\jsi\\deps\\nodejs\\','obj\\')
    # GYP treats some command-line arguments as paths. Torque tests two
    # literal POSIX names when it assigns generated classes to their files.
    if p.name=='run_torque.ninja':
        for name in ['src/objects/torque-defined-classes.tq','test/torque/test-torque.tq']:
            s=s.replace('"'+name.replace('/','\\')+'"','"'+name+'"')
    if p.name=='v8_inspector_headers.ninja':
        s=s.replace('"--config_value" "deps\\v8\\include\\js_protocol.pdl"',
                    '"--config_value" "protocol.path=../../deps/v8/include/js_protocol.pdl"')
    if p.name=='libffi.ninja':
        s=s.replace('"obj\\deps\\libffi\\libffi.gen\\win64_intel.asm"',
                    '"..\\..\\out\\Release\\obj\\deps\\libffi\\libffi.gen\\win64_intel.asm"')
    if p.name=='openssl.ninja':
        for name in ('defaults','cversion'):
            line='    cc ..\\..\\deps\\openssl\\openssl\\crypto\\'+name+'.c\n'
            s=s.replace(line,line+'  cflags_c = /FImodulesdir.h\n')
    if p.name=='ncrypto.ninja':
        s=s.replace('defines = ','defines = -DNCRYPTO_ENGINE_COMPAT=1 -DOPENSSL_SUPPRESS_DEPRECATED ')
    if p.name=='v8_snapshot.ninja':
        s=s.replace('"obj\\tools\\v8_gypfiles\\v8_snapshot.gen','"..\\..\\out\\Release\\obj\\tools\\v8_gypfiles\\v8_snapshot.gen')
    if p.name=='v8_snapshot.ninja':
        # clang compiles the generated embedded.cc, which already includes
        # embedded.S as inline assembly. MASM cannot parse AT&T syntax.
        s=re.sub(r'^    .*v8_snapshot\.embedded_asm\.obj \$\n','',s,flags=re.M)
    if p.name=='libnode_stela_gen.ninja':
        s=s.replace('"--extract"','"--model" "../../api/node_embedding.model.json"')
    if 'tools/msvs/pch/node_pch.h' in s:
        s=s.replace('tools/msvs/pch/node_pch.h','../../tools/msvs/pch/node_pch.h')
    if p.name=='node_base.ninja':
        s=re.sub(r'"deps\\[^"]+\.m?js"',lambda m:m.group().replace('\\','/'),s)
    if p.name=='libnode.ninja':
        for lib,folder in [('node_base',''),('v8_base_without_compiler','tools/v8_gypfiles/'),
                           ('zlib','deps/zlib/'),('libuv','deps/uv/'),('openssl','deps/openssl/')]:
            s=s.replace('/WHOLEARCHIVE:lib/'+lib+'.lib','/WHOLEARCHIVE:obj/'+folder+lib+'.lib')
    dst=p if p.name=='build.ninja' else d/'obj'/p.relative_to(n/'jsi/deps/nodejs')
    dst.parent.mkdir(parents=True,exist_ok=True)
    dst.write_text(s,encoding="utf8")
for p in (n/'jsi/deps/nodejs').rglob('*.manifest'):
    (d/'obj'/p.relative_to(n/'jsi/deps/nodejs')).write_bytes(p.read_bytes())