"""Negative tests for the evidence reader. These tests grant no promise credit."""
import json
from pathlib import Path
import sys
import tempfile
import unittest
from xml.etree import ElementTree as ET

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import acceptance as ledger


def run(output):
    case = ET.Element("testcase", status="run", time=".05")
    ET.SubElement(case, "system-out").text = output
    return case


class TestEvidence(unittest.TestCase):
    def test_skips_failures_and_early_exit(self):
        suite = {"pass": ["early", "late"]}
        for item in (None, run(""), run("PASS early"), run("PASS early\nPASS later"),
                     run("PASS early\nSKIP subtest\nPASS late"), run("PASS early\nPASS late\n1 skipped")):
            self.assertNotEqual(ledger.result(item, suite)["status"], "passed")
        for tag in ("failure", "skipped", "error"):
            case = run("PASS early\nPASS late")
            ET.SubElement(case, tag)
            self.assertNotEqual(ledger.result(case, suite)["status"], "passed")
        for ending in ("\n", "\r\n"):
            self.assertEqual(ledger.result(run(ending.join(["PASS early", "PASS late"])), suite)["status"],"passed")

    def test_duplicate_run_and_registry_keys(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d)/"bad.xml"
            path.write_text('<testsuite><testcase name="a"/><testcase name="a"/></testsuite>')
            with self.assertRaises(ValueError):
                ledger.parse_results(path)
        with self.assertRaises(ValueError):
            json.loads('{"a":1,"a":2}',object_pairs_hook=ledger.unique)

    def test_no_credit_for_unselected_suite_or_missing_observation(self):
        book = ledger.load()
        rows = book["core"]+book["sdk"]
        subset = ledger.grade(book, {"core"}, {"core": run("PASS lifecycle")})
        self.assertEqual(len(subset["promises"]), len(rows))
        self.assertFalse(any(x["status"] == "passed" for x in subset["promises"]))
        for entry in rows:
            failed = ledger.grade(book, entry["tests"], {})
            affected = next(x for x in failed["promises"] if x["id"] == entry["id"])
            self.assertEqual(affected["status"], "blocked")
            self.assertCountEqual(affected["failed"],entry["tests"])

    def test_incomplete_extra_tests_and_checkout_endings(self):
        inventory = {"tests":[{"name":"selected"},{"name":"other"}]}
        cases = {"selected":run("PASS")}
        self.assertIn("other", ledger.inventory_issues(inventory, cases))
        cases["other"] = run("ok")
        self.assertFalse(ledger.inventory_issues(inventory, cases))
        ET.SubElement(cases["other"], "skipped")
        self.assertIn("other", ledger.inventory_issues(inventory, cases))
        cases["stale"] = run("unrelated")
        self.assertIn("stale", ledger.inventory_issues(inventory, cases))
        inventory["tests"].append({"name":"other"})
        with self.assertRaises(ValueError):
            ledger.inventory_issues(inventory, cases)
        self.assertEqual(ledger.normalized_digest(b"x\r\n").digest(), ledger.normalized_digest(b"x\n").digest())
        self.assertNotEqual(ledger.normalized_digest(b"\0\r\n").digest(), ledger.normalized_digest(b"\0\n").digest())

    def test_event_numbers_and_names_must_agree(self):
        suite = {"matrix":"python-python"}
        spec = ledger.matrix()
        lines = [f"PASS {i} {case['case']}" for i,case in enumerate(spec["CASES"])
                 if spec["applicable"](case, "python", "python", True)]
        summary = f"python python {len(lines)} passed 0 failed []"
        for invalid in (lines[:-1], lines+[lines[0]], ["PASS 0 edited"]+lines[1:]):
            self.assertEqual(ledger.result(run("\n".join([*invalid,summary])), suite)["status"], "failed")
        self.assertEqual(ledger.result(run("\n".join([*lines,summary])), suite)["status"],"passed")


if __name__ == "__main__":
    unittest.main()
