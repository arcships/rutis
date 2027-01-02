"""Check local switch evidence. Never publish, change the default host or query GitHub."""
import argparse
import json
import hashlib
from itertools import product
from pathlib import Path
import re
import sys
import tarfile
import zipfile
from xml.etree.ElementTree import ParseError

import acceptance as audit
from verification import gate as protocols
import distribution_audit as dist

REVIEW = Path(__file__).with_name("release-review.json")
# Matches the five supported product platforms in package.yml. The Linux
# binary and the Python wheel also have different target libc requirements.
TARGETS = ("windows-x64","linux-x64","linux-arm64","macos-x64","macos-arm64")
CLIENTS = {"python", "node", "bun", "go", "kotlin", "swift"}
P0 = (*range(1529,1541), 1542,1543,1544,1545,1546,1548,1552,1553)
ABI = {"ffi-abi", "ffi-channel_process", "ffi-entries", "ffi-local-runtime", "ffi-lifecycle", "ffi-python"}
SHA = re.compile(r"^[0-9a-f]{64}$")
LINK = re.compile(r"https://github\.com/arcships/rutis/(?:issues|pull)/[1-9]\d*#(?:issuecomment-|discussion_r)[1-9]\d*")


def read(path):
    return json.loads(path.read_bytes(), object_pairs_hook=audit.unique)


def require(valid, message):
    if not valid:
        raise ValueError(message)


def decisions(registry, review):
    outstanding = []
    for row in registry["core"] + registry["sdk"]:
        if row.get("difference") and not LINK.fullmatch(row.get("approval") or ""):
            outstanding.append(row["id"] + " " + row["difference"])
    remaining = [str(n) for n in P0 if not LINK.fullmatch(review["p0"].get(str(n)) or "")]
    if remaining:
        outstanding.append("P0 reviews " + ", ".join(remaining))
    for key in ("platform_packages", "mobile_devices", "six_host_bindings", "locked_downstream", "release_decision"):
        if not LINK.fullmatch(review["reviews"].get(key) or ""):
            outstanding.append(key + " review")
    return outstanding


def architecture(value):
    return {"amd64":"x64", "x86_64":"x64", "aarch64":"arm64"}.get(value.lower(),value.lower())


def platform_report(directory, registry, source):
    report = read(directory/"report.json")
    require(report["state"] == "complete" and report["tier"] == "full" and report["all_tests"],
            "requires a completed --tier full --all run")
    require(report["result"] == "passed" and report["ctest_exit"] == 0 and not report["ctest_issues"],
            "failed or incomplete CTest run")
    require(report["baseline"] == registry["baseline"] and all(report[k] == v for k,v in source.items()),
            "revision, inputs or register changed")
    system = report["platform"]
    target = system+"-"+architecture(report["arch"])
    require(target in TARGETS, "unknown platform " + target)
    if system == "windows":
        require(report["tools"]["cxx"]["ID"] == "MSVC", "release target requires MSVC")
    for key in ("BUILD_HOST","FFI","PYTHON","NODE","RUST","NODES"):
        require(report["cmake"]["RUTIS_"+key] == "ON", "missing "+key)
    inventory = read(directory/"inventory.json")
    cases = audit.parse_results(directory/"tests.xml")
    require(report["total_ctest"] == len(cases) and not audit.inventory_issues(inventory, cases),
            "CTest inventory differs from report")
    require(ABI <= cases.keys(), "missing embedding tests")
    require(report.get("protocols") == protocols.receipts(cases, audit.result), "missing protocol receipts")
    grade = audit.grade(registry, registry["suites"], cases)
    require(all(report[k] == grade[k] for k in grade), "report does not match test receipts")
    require(all(r["status"] == "passed" for r in grade["promises"]), "incomplete promise coverage")
    require(set(grade["events"]) == {item["case"] for item in audit.matrix()["CASES"]}, "event coverage missing")
    projection = hashlib.sha256((directory/"projection.txt").read_bytes()).hexdigest()
    require(report["projection_sha256"] == projection, "platform projection changed during acceptance")
    return target, report["binaries"], projection


def check_install(target, binaries, consumer):
    system, arch = target.split("-")
    exe = "rutis-host.exe" if system == "windows" else "rutis-host"
    lib = {"windows":"rutis_ffi.dll", "linux":"librutis_ffi.so", "macos":"librutis_ffi.dylib"}[system]
    actual = consumer["system"]
    require(consumer["state"] == "complete" and architecture(actual["arch"]) == arch and
            actual["os"] == {"windows":"win32", "linux":"linux", "macos":"darwin"}[system],
            "consumer platform mismatch")
    for name in (exe,lib):
        require(SHA.fullmatch(binaries[name]) and consumer[name]["sha256"] == binaries[name]
                and consumer[name]["dependencies"], "consumer used a different or unexamined "+name)
    require(consumer["host"]["loaded"] and consumer["host"]["children"] and consumer["no_children"]
            and not consumer["rust_tools_on_path"] and not consumer["rust_plugin_restarted"]
            and consumer["embedding_cycles"] == 2 and consumer["removed"]
            and consumer["values"] == [42,43,43,44,44], "consumer evidence missing or inconsistent")
    require(SHA.fullmatch(consumer["rust_plugin"]), "missing prebuilt plugin")
    return binaries[exe]


def check_channels(target, host, directory, profile=None, licenses=None):
    """Recheck the actual workflow artifacts without extracting or executing them."""
    system,arch = target.split("-")
    platform = {"windows":"win32", "linux":"linux", "macos":"darwin"}[system]+"-"+arch
    exe = "rutis-host.exe" if system=="windows" else "rutis-host"
    if profile=="musl":
        platform += "-musl"
    packages = directory/"packages"
    proof = read(directory/"channels.json")
    manifest = read(packages/"runtime.json")
    compiler = proof.get("compiler", {})
    require(compiler.get("version")==read(audit.ROOT/"cpp/ftlc/release.json")["version"]
            and SHA.fullmatch(compiler.get("sha256","")) and proof.get("missing_compiler_rejected") is True
            and proof.get("checked_rejection")==dict(pip=True,npm=True,archive=True)
            and proof.get("native_calls")==dict(pip=1,npm=1,archive=1),"missing native FTLC evidence")
    worker = exe.replace("-host","-ftlc")
    require(proof["state"]=="complete" and proof["data_intact"] and proof["removed"]
            and proof["rust_tools_on_path"] is False and proof["calls"]==dict(pip=42,npm=42,archive=42)
            and proof["target"]==platform and proof["host"]==host
            and manifest=={k:proof[k] for k in ("host","files","target","compiler")},
            "incomplete or mismatched channel installation")
    version = read(audit.ROOT/"node/rutis-host/package.json")["version"]
    # Both local rehearsal numbers must have been installed, not merely renamed.
    planned = [dict(npm=f"{version}-rc.{i}",pip=f"{version}rc{i}+cpp",
                    archive=f"rutis-host-{version}-rc.{i}-{platform}"+(".zip" if system=="windows" else ".tar.gz"))
               for i in (1,2)]
    require(proof["rehearsal"]==planned and proof["rejected_before_pack"] is True,
            "offline RC sequence missing or an incompatible input was packed")
    sdk = "rutis-"+version+"-py3-none-any.whl"
    require(proof["python_sdk"]=={sdk:hashlib.sha256((directory/"wheels"/sdk).read_bytes()).hexdigest()},
            "wrong Python SDK wheel")
    stem = "rutis_host-"+version+".dev0+cpp"
    suffix = {"windows":"win_amd64","linux":"linux_"+("x86_64" if arch=="x64" else "aarch64"),
              "macos":r"macosx_[0-9]+_0_"+("x86_64" if arch=="x64" else "arm64")}[system]
    if profile in ("gnu","musl"):
        suffix = dist.linux_tag(profile,"x86_64" if arch=="x64" else "aarch64")
    wheels = [n for n in manifest["files"] if re.fullmatch(re.escape(stem)+"-py3-none-"+suffix+r"\.whl",n)]
    require(len(wheels)==1,"wrong wheel tag for "+target)
    expected = {
        wheels[0]:stem+".data/scripts/"+exe,
        f"rutis-host-{version}-cpp-{platform}"+(".zip" if system=="windows" else ".tar.gz"):"bin/"+exe,
        f"rutis-host-{platform}-{version}-cpp.0.tgz":"package/bin/"+exe,
        f"rutis-host-{version}-cpp.0.tgz":None,
    }
    require(set(manifest["files"])==set(expected) and
            {p.name for p in packages.iterdir()}==set(expected)|{"runtime.json"},"wrong package set")
    for name,member in expected.items():
        path = packages/name
        require(hashlib.sha256(path.read_bytes()).hexdigest()==manifest["files"][name],"changed package "+name)
        if member is None:
            continue
        companion=member.removesuffix(exe)+worker
        if name.endswith((".zip",".whl")):
            with zipfile.ZipFile(path) as z:
                require(z.namelist().count(member)==1,"missing or duplicate host in "+name)
                image = z.read(member)
                require(z.namelist().count(companion)==1,"missing or duplicate compiler in "+name)
                tool=z.read(companion)
                prefix = stem+".dist-info/" if name.endswith(".whl") else "share/rutis/"
                for notice in ("FTLC-LICENSE","FTLC-APACHE-2.0.txt"):
                    require(z.read(prefix+notice),"missing FTLC license")
                for notice,data in (licenses or {}).items():
                    require(z.read(stem+".dist-info/"+notice)==data,"wrong wheel license")
        else:
            with tarfile.open(path,"r:gz") as tar:
                require(tar.getnames().count(member)==1 and tar.getmember(member).isfile(),"missing or duplicate host in "+name)
                image = tar.extractfile(member).read()
                require(tar.getnames().count(companion)==1 and tar.getmember(companion).isfile()
                        and tar.getmember(companion).mode & 0o111,"missing or invalid compiler in "+name)
                tool=tar.extractfile(companion).read()
                prefix = "package/" if name.endswith(".tgz") else "share/rutis/"
                for notice in ("FTLC-LICENSE","FTLC-APACHE-2.0.txt"):
                    require(tar.extractfile(prefix+notice).read(),"missing FTLC license")
                for notice,data in (licenses or {}).items():
                    prefix = "package/" if name.endswith(".tgz") else "share/rutis/"
                    require(tar.extractfile(prefix+notice).read()==data,"wrong package license")
                if profile in ("gnu","musl") and name.endswith(".tgz"):
                    npm = json.load(tar.extractfile("package/package.json"))
                    require(npm["libc"]==["glibc" if profile=="gnu" else "musl"] and
                            npm["name"]=="@arcships/rutis-host-"+platform,"wrong npm ABI")
        require(hashlib.sha256(image).hexdigest()==host,"different host in "+name)
        require(hashlib.sha256(tool).hexdigest()==compiler["sha256"],"different compiler in "+name)


def check_distribution(directory, revision, profile, cpu, tested=None):
    report = read(directory/"distribution.json")
    require((report["revision"],report["profile"],report["cpu"])==(revision,profile,cpu),
            "wrong revision, target or CPU")
    ffi = "librutis_ffi." + ("dylib" if profile=="macos" else "so")
    images = report["images"]
    require(set(images)=={"rutis-host",ffi}, "missing Unix image")
    for name,image in images.items():
        dist.validate(profile,cpu,image)
        require(SHA.fullmatch(image["sha256"]) and (tested is None or tested[name]==image["sha256"]),
                "distribution used a different "+name)
    host = images["rutis-host"]["sha256"]
    lib = images[ffi]["sha256"]
    file = directory/"embedding.tar.gz"
    require(report["embedding"] == hashlib.sha256(file.read_bytes()).hexdigest(),"embedding archive changed")
    with tarfile.open(file,"r:gz") as z:
        notices = {"LICENSE","OpenSSL-LICENSE","FTLC-LICENSE","FTLC-APACHE-2.0.txt"}
        if profile!="macos":
            notices.update({"COPYING3","COPYING.RUNTIME"})
        names = {"bin/rutis-ftlc","lib/"+ffi,"include/rutis_ffi.h","share/rutis/manifest.json"}|{"share/rutis/"+n for n in notices}
        require(set(z.getnames())==names and len(z.getnames())==len(names)
                and all(m.isfile() and m.size for m in z),"incomplete embedding archive")
        require(hashlib.sha256(z.extractfile("lib/"+ffi).read()).hexdigest()==lib,"embedding library mismatch")
        require(z.getmember("bin/rutis-ftlc").mode & 0o111 and
                hashlib.sha256(z.extractfile("bin/rutis-ftlc").read()).hexdigest()==
                read(directory/"channels.json")["compiler"]["sha256"],"embedding compiler mismatch")
        for name,path in [("include/rutis_ffi.h","crates/rutis-ffi/include/rutis_ffi.h"),
                          ("share/rutis/manifest.json","crates/rutis-ops/manifest.json")]:
            require(z.extractfile(name).read().replace(b"\r\n",b"\n") ==
                    (audit.ROOT/path).read_bytes().replace(b"\r\n",b"\n"),"wrong embedding interface")
        licenses = {n:z.extractfile("share/rutis/"+n).read() for n in notices}
    require(b"Apache License" in licenses["OpenSSL-LICENSE"],"missing OpenSSL notice")
    if profile!="macos":
        receipt = read(directory/"client.json")
        client = receipt["clients"]["python"]
        require(receipt["state"]=="complete" and receipt["platform"]=="linux" and receipt["library"]==lib
                and client["cycles"]==2 and client["cleanups"]==4 and client["survivors"]==0,
                "wrong or incomplete Linux embedding run")
    arch = "x64" if cpu=="x86_64" else "arm64"
    check_channels(("macos-" if profile=="macos" else "linux-")+arch, host, directory, profile, licenses)
    return host


DIM_REVISION = "f6ea5e1414ecf4941f20fdfa0c94aaed5b912035"


def check_dim(proof, host):
    require(proof["dim"]==DIM_REVISION and proof["state"]=="complete" and proof["source_unchanged"] is True
            and proof["rust_tools_on_path"] is False and proof["sqlite"]=="ok" and proof["rejected_exit"]==1,
            "incomplete Dim recovery")
    locked = proof["locked"]
    require(locked["candidate"]==host and locked["legacy"]!=host and all(SHA.fullmatch(locked[path]) for path in (
        "Cargo.lock","runtime/package-lock.json","runtime/native-sharing/go.sum","runtime/python-requirements.txt",
        "npm/branch-services.d.ts","npm/plugin.d.ts","rutis.json","legacy","candidate","go")),"wrong Dim binaries or locks")
    original, upgraded, restored = proof["npm_locks"]
    require(original==restored==locked["runtime/package-lock.json"] and SHA.fullmatch(upgraded)
            and original!=upgraded, "Dim npm lock was not upgraded and restored")
    phases = proof["phases"]
    session = phases["legacy"]["session"]
    require(isinstance(session,str) and session and set(phases)=={"legacy","candidate","rollback","cold"},
            "missing Dim service phase")
    for name,row in phases.items():
        require(row==dict(phase=name,session=session,branch="main",drained=True,contract=1,
                          target={"providerId":"local","modelId":"pp-ocr"}),"different Dim session or service")


def check_soak(host, soak):
    require(soak["state"] == "complete" and host == soak["host_exe"] and soak["rounds"] >= 1000
            and soak["releases"] == 2 * soak["rounds"] + 1, "requires 1000 complete instance cycles")
    for key in ("leases","slots","sessions","wire_rows","wire_calls","wire_pending","listeners","references","waits",
                "channels","held_references","links","pending_failures","publication_sets","releases"):
        require(soak["final"][key] == 0, "live resource " + key)
    for key in ("active","calls","candidates","pending_disposals","queued","retiring","timers","transitions"):
        require(soak["final"]["core"][key] == 0, "live core resource " + key)
    for key in ("wait_capacity","listener_capacity"):
        require(0 <= soak["final"][key] <= soak["baseline"][key], "growing capacity " + key)
    history = soak["handles"]
    require(len(history)>=14 and all(type(n) is int and n>=0 for n in history),
            "missing process handle samples")
    require(max(history)-min(history) < 16, "growing handle count")


def check_rollback(host, plugin, drill):
    require(drill["state"] == "complete" and drill["host_exe"] == host and drill["rust_plugin"] == plugin
            and drill["legacy_exe"] != host and SHA.fullmatch(drill["legacy_exe"]), "wrong cutover binaries")
    steps = drill["steps"]
    for phase,n in (("legacy",1),("candidate",1),("rollback",1),("offline",2)):
        row = steps[phase]
        require(row["value"] == 42 and row["starts"] == row["cleanups"] == n,
                "unbalanced start/stop at "+phase)
    require(steps["rejected"]["exit"] == 1 and drill["hot_value"] == 43 and drill["original_unchanged"]
            and {"node_modules/semver","node_modules/rutis-version-probe"} <= set(drill["npm_integrity"])
            and SHA.fullmatch(drill["frozen_lock"])
            and all(SHA.fullmatch(drill["original"][p]) for p in
                    ("rutis.json","plugins/balance","plugins/uv.lock","package-lock.json")),
            "incomplete rollback or lock evidence")


def check_bindings(binaries, proof):
    libs = [v for k,v in binaries.items() if k.startswith(("librutis_ffi.", "rutis_ffi."))]
    require(proof["state"] == "complete" and proof["all_clients"] and proof["pinned_kotlin"]
            and libs == [proof["library"]] and set(proof["clients"]) == CLIENTS,
            "requires the six installed clients and the tested library")
    for name, receipt in proof["clients"].items():
        require(receipt["cycles"] == 2 and receipt["children"] >= 2 and
                receipt["cleanups"] == 4 and receipt["survivors"] == 0, "incomplete lifecycle for "+name)


def check_grid(binaries, directory):
    summary = read(directory/"summary.json")
    actors = CLIENTS | {"node-leaf"}
    world = {k:v for k,v in binaries.items() if k.startswith(("rutis-host", "rutis-event-world"))}
    require(summary["state"] == "passed" and summary["full_grid"] and not summary["failed"] and
            not summary["uncovered"] and len(world) == 2 and summary["binaries"] == world,
            "incomplete event grid or different host")
    events = audit.matrix()
    canonical = events["SPEC"].read_bytes().replace(b"\r\n", b"\n")
    digests = {hashlib.sha256(data).hexdigest() for data in (canonical, canonical.replace(b"\n", b"\r\n"))}
    counts = {}
    coverage = set()
    for x,y in product(sorted(actors), repeat=2):
        pair = x + "-" + y
        trial = read(directory/(pair + ".json"))
        expected = [item["case"] for item in events["CASES"] if events["applicable"](item,x,y,True)]
        require(trial["x"] == x and trial["y"] == y and trial["peer"] is True and trial["sha256"] in digests
                and trial["placement"] == "as written" and trial["passed"] == expected and expected,
                "wrong event placements or incomplete cases for " + pair)
        counts[pair] = len(expected)
        coverage.update(expected)
    require(summary["executions"] == sum(counts.values()) and counts == summary["counts"] and
            coverage == {item["case"] for item in events["CASES"]}, "incomplete SDK coverage")


def inspect(directories, delivery=None):
    registry = audit.load()
    reviews = decisions(registry, read(REVIEW))
    errors = []
    source = audit.source_id()
    results = {}
    projections = {}
    rollback = bindings = grid = False
    for directory in directories:
        try:
            target, binaries, projection = platform_report(directory, registry, source)
            require(target not in results, "duplicate "+target)
            consumer = read(directory/"consumer.json")
            host = check_install(target, binaries, consumer)
            if target.startswith("macos-"):
                check_distribution(directory,source["revision"],"macos","arm64" if target=="macos-arm64" else "x86_64",binaries)
            else:
                check_channels(target, host, directory)
            check_soak(host, read(directory/"soak.json"))
            if (directory/"cutover.json").exists():
                check_rollback(host, consumer["rust_plugin"], read(directory/"cutover.json"))
                rollback = True
            if (directory/"bindings.json").exists():
                check_bindings(binaries, read(directory/"bindings.json"))
                bindings = True
            if (directory/"grid").exists():
                check_grid(binaries, directory/"grid")
                grid = True
            results[target] = host
            projections[target] = projection
        except (OSError,ValueError,KeyError,TypeError,AttributeError,ParseError,
                tarfile.TarError,zipfile.BadZipFile,EOFError) as exc:
            errors.append(f"{directory.parent.name}/{directory.name} ({exc})")
    distributions = {}
    models = {}
    if delivery is not None:
        try:
            models = protocols.verify_models(delivery)
            for target, digest in projections.items():
                require(digest == models["refinement"]["projection"], target+" differs from Lean projection")
            models["platform_projections"] = projections
        except (OSError, KeyError, ValueError, TypeError, AttributeError) as exc:
            errors.append(f"TLC evidence ({exc})")
    if delivery is None:
        errors.append("TLC evidence")
        errors.append("portable GNU/musl builds and live Dim switch")
    else:
        for suffix,cpu in (("","x86_64"),("-arm","aarch64")):
            for profile in ("gnu","musl"):
                key = cpu+"-"+profile
                folder = delivery/("unix-ubuntu-24.04"+suffix+"-"+profile)
                try:
                    distributions[key] = check_distribution(folder,source["revision"],profile,cpu)
                except (OSError,ValueError,KeyError,TypeError,AttributeError,tarfile.TarError,zipfile.BadZipFile,EOFError) as exc:
                    errors.append(f"{key} ({exc})")
        try:
            check_dim(read(delivery/"dim-switch/dim.json"), distributions["x86_64-gnu"])
        except (OSError,ValueError,KeyError,TypeError,AttributeError) as exc:
            errors.append(f"Dim switch ({exc})")
    if not bindings:
        errors.append("six installed binding lifecycles")
    if not grid:
        errors.append("all 49 ordered SDK pairs against a second host")
    if not rollback:
        errors.append("locked rollback drill")
    errors.extend(target+" evidence" for target in TARGETS if target not in results)
    return dict(**source, platforms=results, protocols=models, distributions=distributions, evidence_errors=errors, pending_reviews=reviews,
                blockers=reviews+errors, ready_for_review=not (reviews or errors))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("evidence", type=Path, nargs="*", help="one full evidence directory per platform")
    parser.add_argument("--report",type=Path)
    parser.add_argument("--delivery",type=Path,help="download root for unix-* and dim-switch artifacts")
    args = parser.parse_args()
    result = inspect(args.evidence,args.delivery)
    if args.report:
        args.report.write_text(json.dumps(result,indent=2)+"\n",encoding="utf8")
    if result["blockers"]:
        print("BLOCKED C++ default switch")
        for item in result["blockers"]:
            print("  "+item)
        return 1
    print("PASS evidence ready for release review")
    return 0


if __name__ == "__main__":
    sys.exit(main())
