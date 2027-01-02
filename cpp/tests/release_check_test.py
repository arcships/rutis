"""The release check is read-only and requires real cross-platform evidence."""
from copy import deepcopy
import hashlib
from itertools import product
import json
from tempfile import TemporaryDirectory
from pathlib import Path
import sys
import unittest


sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import release_check as gate
import package_runtime as pkg

HOST = "a"*64
LIB = "b"*64
PLUGIN = "c"*64


class ReviewTests(unittest.TestCase):
    def test_missing_evidence_is_separate_from_review_decisions(self):
        result = gate.inspect([])
        self.assertFalse(result["ready_for_review"])
        self.assertEqual(result["blockers"],result["pending_reviews"]+result["evidence_errors"])
        for target in gate.TARGETS:
            self.assertIn(target+" evidence",result["evidence_errors"])
        self.assertEqual(result["pending_reviews"],gate.decisions(gate.audit.load(),gate.read(gate.REVIEW)))

    def test_decisions_cannot_be_skipped(self):
        book = gate.audit.load()
        review = gate.read(gate.REVIEW)
        self.assertEqual(set(map(int,review["p0"])), set(gate.P0))
        for key in review["p0"]:
            for value in (None,"approved","https://example.invalid/",
                          "https://github.com/arcships/rutis/issues/"+key,
                          "https://github.com/arcships/other/issues/1#issuecomment-2"):
                entry = deepcopy(review)
                entry["p0"][key] = value
                self.assertTrue(any(s.startswith("P0 reviews") and key in s for s in gate.decisions(book,entry)))
        changes = [item for item in book["core"] if item.get("difference")]
        self.assertTrue(changes)
        for item in changes:
            item["approval"] = ""
            self.assertTrue(any(item["id"] in s for s in gate.decisions(book,review)))

    def test_distribution_is_bound_to_the_target_and_abi(self):
        check = gate.dist.validate
        def links(*deps, versions=(), paths=()):
            return dict(needed=deps, versions=versions, search_paths=paths)
        check("macos","arm64",links("/usr/lib/libSystem.B.dylib", "/usr/lib/libc++.1.dylib"))
        for bad in ("/opt/homebrew/opt/openssl@3/lib/libssl.3.dylib", "/usr/local/opt/libcrypto.dylib",
                    "@rpath/libssl.dylib", "/usr/lib/../local/libssl.dylib"):
            self.assertRaises(ValueError,check,"macos","arm64",links(bad))
        check("musl","aarch64",links("libc.musl-aarch64.so.1"))
        self.assertRaises(ValueError,check,"musl","aarch64",links("libc.musl-x86_64.so.1"))
        check("gnu","x86_64",links("libc.so.6",versions=["GLIBC_2.17"]))
        check("gnu","aarch64",links("libc.so.6",versions=["GLIBC_2.28"]))
        for bad in (links("libc.so.6",versions=["GLIBC_2.38"]),links("libc.so.6",versions=["GLIBCXX_3.4.32"]),
                    links("libc.so.6",versions=["GLIBC_2.17"],paths=["/tmp"]),
                    links("libc.so.6","libssl.so.3",versions=["GLIBC_2.17"]),
                    links("libc.so.6","libstdc++.so.6",versions=["GLIBC_2.17"]),links("libc.so.6")):
            self.assertRaises(ValueError,check,"gnu","x86_64",bad)
        self.assertEqual(gate.dist.linux_tag("gnu","x86_64"),"manylinux_2_17_x86_64")
        self.assertEqual(gate.dist.linux_tag("musl","aarch64"),"musllinux_1_2_aarch64")

    def test_dim_requires_one_live_session_and_exact_distribution(self):
        files = ("legacy","go","Cargo.lock","runtime/package-lock.json","runtime/native-sharing/go.sum",
                 "runtime/python-requirements.txt","npm/branch-services.d.ts","npm/plugin.d.ts","rutis.json")
        phases = {name:dict(phase=name,session="session",branch="main",drained=True,contract=1,
                            target={"providerId":"local","modelId":"pp-ocr"})
                  for name in ("legacy","candidate","rollback","cold")}
        trial = dict(dim=gate.DIM_REVISION,state="complete",source_unchanged=True,rust_tools_on_path=False,
                     npm_locks=[LIB,HOST,LIB],sqlite="ok",rejected_exit=1,locked=dict(candidate=HOST,**dict.fromkeys(files,LIB)),phases=phases)
        gate.check_dim(trial, HOST)
        for changes in (dict(dim="other"),dict(locked={}),dict(npm_locks=[LIB,LIB,LIB]),
                        dict(npm_locks=[LIB,HOST,HOST]),dict(rust_tools_on_path=True),dict(sqlite="error"),
                        dict(source_unchanged=False),dict(rejected_exit=139),dict(phases={}),
                        dict(phases={**phases,"cold":{**phases["cold"],"session":"other"}})):
            with self.assertRaises((ValueError,KeyError)):
                gate.check_dim({**trial,**changes}, HOST)
        self.assertRaises(ValueError,gate.check_dim,trial,PLUGIN)

    def test_package_must_match_both_tested_binaries(self):
        pair = {"rutis-host.exe":HOST,"rutis_ffi.dll":LIB}
        trial = dict(system=dict(os="win32",arch="AMD64"), state="complete", removed=True,
                     host={"loaded":["module"], "children":{"python":1}}, values=[42,43,43,44,44],
                     no_children=True, rust_tools_on_path=False, rust_plugin_restarted=False,
                     embedding_cycles=2,rust_plugin=PLUGIN)
        trial.update({key:dict(sha256=value,dependencies=["foo"]) for key,value in pair.items()})
        check = lambda data: gate.check_install("windows-x64",pair,data)
        self.assertEqual(check(trial),HOST)
        for key in pair:
            broken = deepcopy(trial)
            broken[key]["sha256"] = "d"*64
            self.assertRaises(ValueError,check,broken)
        for key, value in (("values",[42,43,44]),("removed",False),("state","incomplete"),
                           ("rust_tools_on_path",True),("embedding_cycles",1),("host",dict(loaded=[]))):
            self.assertRaises(ValueError,check,{**trial,key:value})
        self.assertRaises(ValueError,gate.check_install,"linux-arm64",pair,trial)

    def test_channels_require_installed_and_archived_host(self):
        version = gate.read(gate.audit.ROOT/"node/rutis-host/package.json")["version"]
        def sha(data):
            return hashlib.sha256(data).hexdigest()
        with TemporaryDirectory() as tmp:
            folder = Path(tmp)
            output = folder/"packages"
            output.mkdir()
            (folder/"wheels").mkdir()
            sdk = f"rutis-{version}-py3-none-any.whl"
            (folder/"wheels"/sdk).write_bytes(b"sdk")
            host = sha(b"host")
            archive = output/f"rutis-host-{version}-cpp-linux-x64.tar.gz"
            def payload(prefix,licenses,host=b"host",compiler=b"ftlc"):
                return {prefix+"rutis-host":host,prefix+"rutis-ftlc":compiler,
                        licenses+"FTLC-LICENSE":b"MIT",licenses+"FTLC-APACHE-2.0.txt":b"Apache"}
            pkg.tarred(archive,payload("bin/","share/rutis/"))
            pkg.tarred(output/f"rutis-host-{version}-cpp.0.tgz",{"package/cli":b"cli"})
            pkg.tarred(output/f"rutis-host-linux-x64-{version}-cpp.0.tgz",payload("package/bin/","package/"))
            stem = f"rutis_host-{version}.dev0+cpp"
            pkg.zipped(output/(stem+"-py3-none-linux_x86_64.whl"),payload(stem+".data/scripts/",stem+".dist-info/"))
            manifest = dict(target="linux-x64",host=host,compiler=dict(version=pkg.FTLC,sha256=sha(b"ftlc")),
                            files={f.name:sha(f.read_bytes()) for f in output.iterdir()})
            def receipts(**changes):
                record = dict(**manifest,python_sdk={sdk:sha(b"sdk")},removed=True,state="complete",
                              native_calls=dict(pip=1,npm=1,archive=1),missing_compiler_rejected=True,
                              checked_rejection=dict(pip=True,npm=True,archive=True),
                              data_intact=True,rust_tools_on_path=False,calls=dict(pip=42,npm=42,archive=42),
                              rejected_before_pack=True,rehearsal=[
                                  dict(npm=f"{version}-rc.{i}", pip=f"{version}rc{i}+cpp",
                                       archive=f"rutis-host-{version}-rc.{i}-linux-x64.tar.gz") for i in (1,2)])
                (folder/"channels.json").write_text(json.dumps({**record,**changes}))
                (output/"runtime.json").write_text(json.dumps(manifest))
            check = lambda:gate.check_channels("linux-x64",host,folder)
            receipts()
            check()
            for changed in (dict(removed=False),dict(rust_tools_on_path=True),dict(calls={"pip":42}),
                            dict(data_intact=False),dict(python_sdk={}),dict(state="incomplete"),
                            dict(rehearsal=[]),dict(rejected_before_pack=False),dict(native_calls={}),
                            dict(checked_rejection={}),dict(missing_compiler_rejected=False)):
                receipts(**changed)
                self.assertRaises(ValueError,check)
            receipts()
            pkg.tarred(archive,payload("bin/","share/rutis/",host=b"other"))
            self.assertRaisesRegex(ValueError,"changed package",check)
            manifest["files"][archive.name]=sha(archive.read_bytes())
            receipts()
            self.assertRaisesRegex(ValueError,"different host",check)
            pkg.tarred(archive,payload("bin/","share/rutis/",compiler=b"other"))
            manifest["files"][archive.name]=sha(archive.read_bytes())
            receipts()
            self.assertRaisesRegex(ValueError,"different compiler",check)

    def test_bindings_must_use_the_released_image_and_clean_up(self):
        trial = dict(state="complete",all_clients=True,pinned_kotlin=True,library=LIB,
                     clients={k:dict(cycles=2,children=2,cleanups=4,survivors=0) for k in gate.CLIENTS})
        images = {"rutis-host":HOST,"librutis_ffi.so":LIB}
        gate.check_bindings(images,trial)
        for bad in (dict(library=HOST), dict(pinned_kotlin=False), dict(clients={}), dict(state="failed")):
            self.assertRaises(ValueError,gate.check_bindings,images,{**trial,**bad})
        trial["clients"]["bun"]["survivors"] = 1
        self.assertRaises(ValueError,gate.check_bindings,images,trial)

    def test_grid_requires_the_raw_ordered_results(self):
        images = {"rutis-host":HOST,"rutis-event-world":LIB}
        events = gate.audit.matrix()
        actors = gate.CLIENTS | {"node-leaf"}
        counts = {}
        with TemporaryDirectory() as tmp:
            folder = Path(tmp)
            for x,y in product(sorted(actors), repeat=2):
                expected = [it["case"] for it in events["CASES"] if events["applicable"](it,x,y,True)]
                record = dict(x=x,y=y,peer=True,passed=expected,placement="as written",
                              sha256=hashlib.sha256(events["SPEC"].read_bytes()).hexdigest())
                receipt = folder/f"{x}-{y}.json"
                receipt.write_text(json.dumps(record),encoding="utf8")
                counts[x+"-"+y] = len(expected)
            index = dict(state="passed",full_grid=True,failed=[],uncovered=[],binaries=images,
                         executions=sum(counts.values()),counts=counts)
            (folder/"summary.json").write_text(json.dumps(index),encoding="utf8")
            gate.check_grid(images,folder)
            self.assertRaises(ValueError,gate.check_grid,{**images,"rutis-host":PLUGIN},folder)
            for changed in (dict(passed=record["passed"][:-1]),dict(peer=False),dict(sha256=HOST)):
                receipt.write_text(json.dumps({**record,**changed}),encoding="utf8")
                self.assertRaises(ValueError,gate.check_grid,images,folder)

    def test_short_or_leaking_soak(self):
        fields = ("leases slots sessions wire_rows wire_calls wire_pending listeners references waits "
                  "channels held_references links pending_failures publication_sets releases")
        core = "active calls candidates pending_disposals queued retiring timers transitions"
        capacities = dict(wait_capacity=2, listener_capacity=4)
        test = dict(state="complete",rounds=1000,releases=2001,host_exe=HOST,handles=[5,6]*7,
                    baseline=capacities,final={**dict.fromkeys(fields.split(),0),**capacities,
                                              "core":dict.fromkeys(core.split(),0)})
        gate.check_soak(HOST,test)
        for key, value in (("rounds",999),("releases",2000),("host_exe",LIB),("handles",[5,120]*7),
                           ("handles",[5,6]),
                           ("handles",[]),("handles",[0]),("handles",[None,None]),
                           ("final",{**test["final"],"leases":1}),("final",{**test["final"],"wait_capacity":50}),
                           ("final",{**test["final"],"core":{**test["final"]["core"],"retiring":1}})):
            self.assertRaises(ValueError,gate.check_soak,HOST,{**test,key:value})

    def test_cold_rollback_and_unmodified_locks_required(self):
        steps = {k:dict(value=42,starts=1,cleanups=1) for k in ("legacy","candidate","rollback")}
        steps.update(rejected={"exit":1},offline=dict(value=42,starts=2,cleanups=2))
        drill = dict(state="complete",host_exe=HOST,legacy_exe=LIB,rust_plugin=PLUGIN,steps=steps,
                     hot_value=43,original_unchanged=True,frozen_lock="d"*64,
                     npm_integrity=["node_modules/semver","node_modules/rutis-version-probe"],
                     original={k:"e"*64 for k in ("rutis.json","plugins/balance","plugins/uv.lock","package-lock.json")})
        gate.check_rollback(HOST,PLUGIN,drill)
        for key,value in (("original_unchanged",False),("legacy_exe",HOST),("rust_plugin",None),
                          ("steps",{**steps,"rejected":{"exit":0}}),("steps",{**steps,"rejected":{"exit":139}}),
                          ("npm_integrity",["node_modules/semver"])):
            self.assertRaises(ValueError,gate.check_rollback,HOST,PLUGIN,{**drill,key:value})


if __name__ == "__main__":
    unittest.main()
