"""Committed schema, diagnostic and composed options over the public Python binding."""
import json
import os
from pathlib import Path
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
os.environ["RUTIS_FFI_LIB"] = str(Path(sys.argv[1]).resolve())
os.environ["RUTIS_PYTHON_PATH"] = str(ROOT/"python/rutis")
sys.path.insert(0,os.environ["RUTIS_PYTHON_PATH"])
from rutis.host import Host, RutisFFIError

SOURCE = '''
from pathlib import Path
from rutis import define_plugin
import os
def record(line):
    with open("steps", "a") as out:
        print(line,file=out)
record("import")
def run(ctx, cfg):
    class Sample:
        def value(self):
            return [os.getpid(),cfg["level"]]
    ctx.provide("sample",Sample())
    record("apply")
    ctx.effect(lambda:record("close"))
plugin=define_plugin(run,provides={"sample":{"value":"sync"}},
    config={"type":"object","properties":{"level":{"type":"integer","default":7}}})
'''


def exercise(root):
    (root/"sample.py").write_text(SOURCE)
    config = root/"rutis.json"
    row = {"id":"s","name":"py:sample","config":{"level":41}}
    base = {"id":"base","group":True,"config":[dict(id="disabled", name="py:absent", disabled=True)]}
    initial = {"id":"owner", "runtimes":{"py":{"python":sys.executable}}, "rows":[row]}
    original = json.dumps(initial).encode()
    config.write_bytes(original)
    def history():
        return (root/"steps").read_text().splitlines()
    with Host.start(config_path=config) as host:
        def entry():
            item, = host.entries("s")["entries"]
            return item
        expected = host.call("sample","value")
        observed = history()
        assert observed == ["import","apply"],observed
        sample = entry()
        assert sample["meta"]["source"] == "runtime" and sample["meta"]["entry"],sample
        assert sample["schema"]["properties"]["level"]["default"] == 7,sample
        assert sample["options"] == row and sample["status"] == "active",sample
        for _ in range(100):
            assert entry() == sample
        assert host.entries("absent") == {"entries":[]}
        assert history() == observed
        try:
            host.edit("update",id="s",config={"level":"wrong"})
        except RutisFFIError as exc:
            assert "level" in str(exc),exc
        else:
            raise AssertionError("invalid edit accepted")
        rejected = entry()
        assert "level" in rejected["rejected"] and rejected["options"] == row,rejected
        assert rejected["status"] == "active" and rejected["schema"] == sample["schema"]
        assert host.call("sample","value") == expected and expected[1] == 41
        host.edit("update",id="s",config={"level":42})
        assert entry()["rejected"] is None and host.call("sample","value")[1] == 42
        # Only the upper insertion belongs to the editable layer.
        host.reconcile(layers=[{"name":"base","patches":[{"insert":[base]}]},
                              {"name":"local","patches":[{"insert":[row]}]}],editable_layer="local")
        actual = host.entries()["entries"]
        assert [item["id"] for item in actual] == ["base","disabled","s"],actual
        assert actual[1]["parent"] == "base" and actual[1]["status"] == "disabled",actual
        assert actual[2]["schema"] == sample["schema"] and actual[2]["meta"] == sample["meta"]
        assert {v["id"] for v in host.status()["rows"]} >= {"s","base","disabled"}
        try:
            host.edit("remove", id="disabled")
        except RutisFFIError as exc:
            assert "editable" in str(exc),exc
        else:
            raise AssertionError("read-only row removed")
        assert host.entries()["entries"] == actual
        assert config.read_bytes() == original
    print("PASS entries schema, 100 queries without imports, rejected edit, recovery and layers")


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("enable assertions")
    with tempfile.TemporaryDirectory(prefix="rutis effective rows ") as tmp:
        exercise(Path(tmp).resolve())
