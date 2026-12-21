#!/usr/bin/env python3
"""The benchmark reporting wrapper on synthetic subprocess results."""

import io
import json
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest.mock import patch

BENCH = Path(__file__).resolve().parents[1] / "bench"
sys.path.insert(0, str(BENCH))
import sample  # noqa: E402


def result(stdout, code=0, stderr=""):
    return subprocess.CompletedProcess([], code, stdout, stderr)


class BenchSampleTest(unittest.TestCase):
    def test_resume_after_interrupted_function(self):
        parts = [result("S 0\nT 0 20 10 first\nS 1\n", 1), result("S 2\nT 2 12 6 last\nE\n")]
        output = io.StringIO()
        with patch.object(sample, "run_bench", side_effect=parts) as run, redirect_stdout(output):
            self.assertEqual(sample.run_sample("bench", "work", 20.0, 2.0), 0)
        self.assertEqual([call.args[-1] for call in run.call_args_list], ["0", "2"])
        self.assertIn("2 functions timed (1 skipped", output.getvalue())
        self.assertIn("mean 2.00x", output.getvalue())

    def test_invalid_timings_and_protocol(self):
        self.assertFalse(sample.positive_timings(1e200, 1e-200))
        self.assertFalse(sample.positive_timings(1e-200, 1e200))
        process = result("S 0\nT 0 10 0 too short\nS 1\nT 1 nan 10 invalid\nS 2\nT 2 20 5 usable\nE\n")
        with patch.object(sample, "run_bench", return_value=process), redirect_stdout(io.StringIO()) as output:
            self.assertEqual(sample.run_sample("bench", "work", 20.0), 0)
        self.assertIn("1 functions timed", output.getvalue())
        with patch.object(sample, "run_bench", return_value=result("S 0\nT 1 20 5 wrong index\nE\n")):
            with self.assertRaisesRegex(ValueError, "unexpected benchmark timing"):
                sample.run_sample("bench", "work", 20.0)
        with patch.object(sample, "run_bench", return_value=result("S 0\n", stderr="no completion marker")):
            with self.assertRaisesRegex(ValueError, "without a recoverable function"):
                sample.run_sample("bench", "work", 20.0)

    def test_time_reports_a_startup_failure(self):
        process = result("", 2, "cannot read benchmark input")
        with patch.object(sample, "run_bench", return_value=process), redirect_stderr(io.StringIO()) as err:
            self.assertEqual(sample.run_time("bench", "work", 20.0), 1)
        self.assertIn(process.stderr, err.getvalue())

    def test_time_continues_when_the_harness_announced_another_function(self):
        parts = [result("more\n", 1, "the first child stopped"), result("working recipe 20.0 10.0 2.00x\n")]
        with patch.object(sample, "run_bench", side_effect=parts) as run, \
                redirect_stderr(io.StringIO()), redirect_stdout(io.StringIO()) as output:
            self.assertEqual(sample.run_time("bench", "work", 20.0), 0)
        self.assertEqual([call.args[-2] for call in run.call_args_list], ["0", "1"])
        self.assertIn("total of 1", output.getvalue())

    def test_cli_rejects_bad_duration(self):
        with redirect_stderr(io.StringIO()) as err, self.assertRaises(SystemExit) as failure:
            sample.main(["bench", "work", "NaN"])
        self.assertEqual(failure.exception.code, 2)
        self.assertIn("greater than zero", err.getvalue())

    def test_structured_output_preserves_sample_indices_and_skips(self):
        parts = [result("S 0\nT 0 20 10 first\nS 1\n", 1),
                 result("S 2\nT 2 12 0 invalid\nS 3\nT 3 18 6 last\nE\n")]
        with patch.object(sample, "run_bench", side_effect=parts), redirect_stdout(io.StringIO()) as output:
            self.assertEqual(sample.run_sample("bench", "work", 20.0, json_output=True), 0)
        report = json.loads(output.getvalue())
        self.assertEqual([row["index"] for row in report["measurements"]], [0, 3])
        self.assertEqual([row["speedup"] for row in report["measurements"]], [2., 3.])
        self.assertEqual(report["skipped"], [{"index": 1, "exit_code": 1}])
        self.assertEqual(report["invalid"][0]["index"], 2)
        self.assertEqual(report["summary"]["optimized_ns"], 16)

    def test_time_json_ignores_partial_recipe_output(self):
        parts = [result("stopped recipe 20.0 10.0 2.00x\nmore\n", 1),
                 result("bad recipe XXX 10.0 2.00x\nmore\n"),
                 result("working recipe 20.0 10.0 2.00x\n")]
        with patch.object(sample, "run_bench", side_effect=parts), redirect_stderr(io.StringIO()), \
                redirect_stdout(io.StringIO()) as output:
            self.assertEqual(sample.run_time("bench", "work", 20.0, json_output=True), 0)
        report = json.loads(output.getvalue())
        self.assertEqual([row["name"] for row in report["measurements"]], ["working recipe"])
        self.assertEqual(report["skipped"], [{"index": 0, "exit_code": 1}])
        self.assertEqual(report["invalid"][0]["index"], 1)

    def test_sample_protocol_refuses_unfinished_or_repeated_markers(self):
        for text in ("S 0\nS 1\nT 1 10 5 two\nE\n", "S 0\nE\n", "E\nE\n", "E\nS 0\n"):
            with self.subTest(text=text), patch.object(sample, "run_bench", return_value=result(text)):
                with self.assertRaisesRegex(ValueError, "unexpected benchmark"):
                    sample.run_sample("bench", "work", 20.0)

    def test_compare_saved_benchmarks_checks_coverage_and_budgets(self):
        with tempfile.TemporaryDirectory() as tmp:
            left, right = Path(tmp) / "left.json", Path(tmp) / "right.json"
            for path, records in ((left, [(0, "alpha", 10), (1, "beta", 15), (2, "older", 5)]),
                                  (right, [(0, "alpha", 13), (1, "beta", 14), (3, "newer", 8)])):
                report = sample.benchmark_report(
                    "sample", 20, [sample.measurement(index, name, 20, ns) for index, name, ns in records], [], [])
                path.write_text(json.dumps({"passed": True, **report}), encoding="utf-8")
            command = ["compare", str(left), str(right), "--json"]
            with redirect_stdout(io.StringIO()) as output:
                self.assertEqual(sample.main(command), 1)
            comparison = json.loads(output.getvalue())
            self.assertEqual(comparison["missing_from_baseline"], [3])
            self.assertEqual(comparison["missing_from_candidate"], [2])
            self.assertEqual(comparison["total_regression_percent"], 8)
            with redirect_stdout(io.StringIO()) as output:
                self.assertEqual(sample.main(command + ["--allow-missing", "--max-total-regression", "8",
                                                        "--max-function-regression", "30"]), 0)
            with redirect_stdout(io.StringIO()) as output:
                self.assertEqual(sample.main(command + ["--allow-missing", "--max-total-regression", "7",
                                                        "--max-function-regression", "29"]), 1)
            self.assertEqual(len(json.loads(output.getvalue())["problems"]), 2)
            changed = json.loads(right.read_text(encoding="utf-8"))
            changed["target_ms"] = 21
            right.write_text(json.dumps(changed), encoding="utf-8")
            with redirect_stdout(io.StringIO()) as output:
                self.assertEqual(sample.main(command), 1)
            self.assertIn("duration must match", json.loads(output.getvalue())["error"])


if __name__ == "__main__":
    unittest.main()
