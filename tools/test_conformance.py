#!/usr/bin/env python3
"""Regression tests for conformance gates, without downloading either corpus."""

from contextlib import redirect_stdout
from io import StringIO
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from conformance import check_outcomes, read_baseline
from tls_bogo import expected_outcomes as bogo_expected_outcomes
import x509_limbo
from x509_limbo import expected_outcomes


class BaselineTests(unittest.TestCase):
    def check(self, expected, actual):
        output = StringIO()
        with redirect_stdout(output):
            matched = check_outcomes(expected, actual)
        return matched, output.getvalue()

    def test_identical_results(self):
        self.assertEqual(self.check({"a": "PASS", "b": "SKIP"}, {"b": "SKIP", "a": "PASS"}),
                         (True, "Baseline matched all 2 cases\n"))

    def test_changed_results_even_with_identical_counts(self):
        matched, output = self.check({"a": "PASS", "b": "SKIP"}, {"a": "SKIP", "b": "PASS"})
        self.assertFalse(matched)
        self.assertIn("a: expected PASS, got SKIP", output)
        self.assertIn("b: expected SKIP, got PASS", output)

    def test_added_and_removed_cases(self):
        matched, output = self.check({"a": "PASS"}, {"b": "PASS"})
        self.assertFalse(matched)
        self.assertIn("a: expected PASS, got missing", output)
        self.assertIn("b: expected untracked, got PASS", output)

    def test_wrong_revision_and_duplicate_keys(self):
        with TemporaryDirectory() as directory:
            baseline = Path(directory) / "expected.json"
            baseline.write_text('{"version":1,"revision":"old"}')
            with self.assertRaisesRegex(ValueError, "revision mismatch"):
                read_baseline(baseline, "new")
            baseline.write_text('{"version":1,"revision":"new","tests":{"a":"PASS","a":"SKIP"}}')
            with self.assertRaisesRegex(ValueError, "duplicate baseline key: a"):
                read_baseline(baseline, "new")

    def test_bogo_requires_reasons_and_unique_case_names(self):
        self.assertEqual(bogo_expected_outcomes({"passed": ["a"], "skipped": {"-async": ["b"]}}),
                         {"a": "PASS", "b": "SKIP"})
        for skipped in ({"-async": ["a"]}, {"": ["b"]}, {"-async": []}, {"-async": ["b"], "-key-shares": ["b"]}):
            with self.subTest(skipped=skipped), self.assertRaises(ValueError):
                bogo_expected_outcomes({"passed": ["a"], "skipped": skipped})

    def test_x509_uses_upstream_verdicts_and_explicit_exceptions(self):
        corpus = [{"id": "a", "expected_result": "SUCCESS"},
                  {"id": "b", "expected_result": "FAILURE"},
                  {"id": "c", "expected_result": "SUCCESS"}]
        baseline = {"case_count": 3, "exceptions": {
            "b": {"result": "SUCCESS", "reason": "deliberate compatibility decision"},
            "c": {"result": "SKIPPED", "reason": "unsupported feature"},
        }}
        expected = expected_outcomes(corpus, baseline)
        self.assertEqual(expected, {"a": "SUCCESS", "b": "SUCCESS", "c": "SKIPPED"})
        self.assertTrue(self.check(expected, expected)[0])
        # A newly skipped case and a changed compatibility verdict both
        # require review, even when the latter agrees with the upstream case.
        matched, output = self.check(expected, {"a": "SKIPPED", "b": "FAILURE", "c": "SKIPPED"})
        self.assertFalse(matched)
        self.assertIn("a: expected SUCCESS, got SKIPPED", output)
        self.assertIn("b: expected SUCCESS, got FAILURE", output)

    def test_x509_rejects_invalid_exceptions(self):
        corpus = [{"id": "a", "expected_result": "SUCCESS"}]
        for name, entry in (
            ("missing", {"result": "FAILURE", "reason": "unknown case"}),
            ("a", {"result": "SUCCESS", "reason": "redundant"}),
            ("a", {"result": "FAILURE", "reason": ""}),
            ("a", {"result": "anything", "reason": "invalid verdict"}),
        ):
            with self.subTest(name=name, entry=entry), self.assertRaises(ValueError):
                expected_outcomes(corpus, {"case_count": 1, "exceptions": {name: entry}})
        with self.assertRaisesRegex(ValueError, "case count mismatch"):
            expected_outcomes(corpus, {"case_count": 2, "exceptions": {}})

    def test_x509_baseline_preserves_raw_mismatch_report(self):
        corpus = [{"id": "rfc5280::override", "expected_result": "FAILURE"}]
        with TemporaryDirectory() as directory:
            baseline = Path(directory) / "expected.json"
            report = Path(directory) / "results.json"
            baseline.write_text(json.dumps({
                "version": 1, "revision": x509_limbo.REVISION, "case_count": 1,
                "fallback_time": "2026-12-20T00:00:00+00:00",
                "exceptions": {"rfc5280::override": {"result": "SUCCESS", "reason": "deliberate policy"}},
            }))
            args = ["x509_limbo.py", "--baseline", str(baseline), "--report", str(report)]
            with (patch("sys.argv", args),
                  patch.object(x509_limbo, "load_vectors", return_value=corpus),
                  patch.object(x509_limbo, "skip_reason", return_value=None),
                  patch.object(x509_limbo, "native_case", side_effect=lambda case, when: case),
                  patch.object(x509_limbo, "run_native", return_value={"rfc5280::override": {
                      "id": "rfc5280::override", "actual_result": "SUCCESS", "context": "",
                  }}), redirect_stdout(StringIO()) as output):
                self.assertEqual(x509_limbo.main(), 0)
            result = json.loads(report.read_text())["results"][0]
            self.assertEqual(result["expected_result"], "FAILURE")
            self.assertEqual(result["actual_result"], "SUCCESS")
            self.assertIn("Unexpected success (1;", output.getvalue())
            self.assertIn("Baseline matched all 1 cases", output.getvalue())


if __name__ == "__main__":
    unittest.main()
