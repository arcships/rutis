"""Check that missing models, traces and C++ receipts fail the release review."""
from hashlib import sha256
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import acceptance
from verification import gate, observations, refinement
from verification.protocols import input_digest, outcome


class ProtocolTests(unittest.TestCase):
    def test_bindings(self):
        self.assertEqual(len(gate.bindings()), 240)
        self.assertEqual(len(gate.native_expected()), 13)
        with self.assertRaisesRegex(ValueError, "no CTest result"):
            gate.receipts({}, acceptance.result)
        with TemporaryDirectory() as tmp:
            table = Path(tmp)/"cases.tsv"
            lines = gate.BINDINGS.read_text(encoding="utf8").splitlines()
            for change in (lines[:-1], lines+[lines[1]],
                           [lines[0], lines[1].replace("\tok\t", "\tdeadlock\t"), *lines[2:]],
                           [lines[0], lines[1].replace("Session::advance", "removed::entry"), *lines[2:]]):
                table.write_text("\n".join(change), encoding="utf8")
                with self.assertRaises(ValueError):
                    gate.bindings(table)

    def test_portable_inputs(self):
        with TemporaryDirectory() as tmp:
            module = Path(tmp)/"Z.tla"
            cfg = Path(tmp)/"a.cfg"
            module.write_bytes(b"model\r\n")
            cfg.write_bytes(b"input\n")
            expected = sha256(b"Z.tla\0model\n\0a.cfg\0input\n\0").hexdigest()
            self.assertEqual(input_digest([cfg, module]), expected)
            module.write_bytes(b"model\n")
            self.assertEqual(input_digest([module, cfg]), expected)
            cfg.write_bytes(b"changed\n")
            self.assertNotEqual(input_digest([module, cfg]), expected)

    def test_reviewed_observations(self):
        code, ids = observations.decisions()
        self.assertEqual(len(set(ids)), 16)
        self.assertIn("Host.stage", code)
        self.assertIn(".cancel => [.detach,.remember]", observations.table_proof())
        source = (observations.SRC/"transition.hpp").read_text(encoding="utf8")
        for altered in (source+"\n#error unknown", source.replace("open && pending", "unknown()"),
                        source.replace("open && tombstone", "open, tombstone"),
                        source.replace("!queued", "!missing")):
            self.assertRaises(ValueError, observations.decisions, altered)
        self.assertRaises(ValueError, refinement.read_native, b"")
        self.assertRaises(ValueError, refinement.read_native, b"Extra I 00\n")

    def test_encoding(self):
        label = ("pending = TRUE\ntombstone = FALSE\nopen = TRUE\ncallback = \"idle\"\n"
                 "settled = 0\nreplied = FALSE\nreleased = FALSE")
        self.assertEqual(refinement.key("CallCompletion", label), "01000100000000")
        for bad in (label+"\nghost = 1", label+"\npending = TRUE",
                    label.replace("idle", "bad"), label.replace("settled = 0", "settled = 256")):
            self.assertRaises(ValueError, refinement.key, "CallCompletion", bad)

    def test_tool_failures(self):
        ok = "Model checking completed. No error has been found"
        bad = "Error: Invariant Once is violated."
        self.assertEqual(outcome(bad, 12), "violated:Once")
        for log, code in [(ok, 1), (bad, 0), (bad, 255), (bad+"\nAn exception occurred", 12),
                          ("Error: Deadlock reached", 13), (ok+"\nError: unexpected", 0)]:
            self.assertEqual(outcome(log, code), "failed")

    def test_counterexample(self):
        group = "call-lifecycle"
        row = dict(name="old", module="CallLifecycle", outcome="deadlock", ok=True, states=3,
                   actions=["Initial", "Close"], exit=11)
        report = dict(inputs=gate.digest(group), jar=gate.JAR_SHA, group=group, cases=[row])
        with TemporaryDirectory() as tmp, patch.object(gate, "matrix", return_value=None) as cases:
            path = Path(tmp)
            def check():
                cases.return_value = {"old": ("CallLifecycle", "deadlock")}
                (path/"result.json").write_text(json.dumps(report), encoding="utf8")
                return gate.verify_group(group, path)
            trace = path/"old.log"
            self.assertRaises(FileNotFoundError, check)
            trace.write_text("Error: Deadlock reached\n3 distinct states found\n", encoding="utf8")
            self.assertRaises(ValueError, check)
            trace.write_text("Error: Deadlock reached\nState 1: <Initial predicate>\nState 2: <Close line 5>\n"
                             "3 distinct states found\n", encoding="utf8")
            self.assertEqual(check()["counts"], {"deadlock": 1})
            for changed in ([], [row,row], [dict(row, exit=12)], [dict(row, states=2)], [dict(row, ok=False)]):
                report["cases"] = changed
                self.assertRaises(ValueError, check)
            report.update(cases=[row], inputs="old")
            self.assertRaises(ValueError, check)


if __name__ == "__main__":
    unittest.main()
