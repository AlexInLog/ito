from argparse import Namespace
from contextlib import chdir
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import performance


def report(rows, unit="ns"):
    return {
        "context": {"library_version": "1.9.4"},
        "benchmarks": [
            {
                "name": name, "run_name": name, "run_type": "iteration",
                "time_unit": unit, "cpu_time": value, "real_time": value * 2,
            }
            for name, value in rows
        ],
    }


class ComparisonTest(unittest.TestCase):
    def test_compares_within_batches_and_converts_units(self):
        base = [
            report([("bm_coro/16", 10), ("bm_coro/16", 11), ("bm_coro/16", 99)]),
            report([("bm_coro/16", 0.020)], "us"),
        ]
        candidate = [
            report([("bm_coro/16", 12.1)]), report([("bm_coro/16", 26)]),
        ]
        result = performance.compare(base, candidate)["bm_coro/16"]
        self.assertAlmostEqual(result["cpu"]["base"], 15.5)
        self.assertAlmostEqual(result["cpu"]["candidate"], 19.05)
        self.assertAlmostEqual(result["cpu"]["delta"], 20)
        self.assertEqual(result["cpu"]["signal"], "slower")

    def test_library_change_retains_timings_without_a_paired_delta(self):
        baseline = [report([("common", 6)])] * 2
        candidate = [report([("common", 1)])] * 2

        result = performance.compare(baseline, candidate, comparable=False)["common"]

        self.assertEqual(result, {
            "status": "incomparable",
            "cpu": {"base": 6, "candidate": 1},
            "wall": {"base": 12, "candidate": 2},
        })

    def test_disagreeing_batches_and_benchmark_additions(self):
        base = [report([("common", 10), ("old", 2)])] * 2
        candidate = [
            report([("common", 15), ("new", 1)]),
            report([("common", 9), ("new", 1)]),
        ]
        result = performance.compare(base, candidate)
        self.assertEqual(result["common"]["cpu"]["signal"], "mixed")
        self.assertEqual(result["new"]["status"], "added")
        self.assertEqual(result["old"]["status"], "removed")
        self.assertNotIn("delta", result["new"]["cpu"])

    def test_errors_and_incomplete_batches_fail(self):
        valid = report([("common", 3)])
        broken = report([("common", 3)])
        broken["benchmarks"][0]["error_occurred"] = True
        broken["benchmarks"][0]["error_message"] = "clock failed"
        with self.assertRaisesRegex(ValueError, "clock failed"):
            performance.compare([valid, broken], [valid, valid])
        with self.assertRaisesRegex(ValueError, "between batches"):
            performance.compare([valid, report([("other", 3)])], [valid, valid])

    def test_aggregate_rows_are_not_repetitions(self):
        batch = report([("test_median", 12), ("test_median", 998)])
        batch["benchmarks"][1]["run_type"] = "aggregate"
        result = performance.compare([batch, batch], [batch, batch])
        self.assertEqual(result["test_median"]["wall"]["candidate"], 24)


class HistoryTest(unittest.TestCase):
    def test_archive_preserves_existing_samples_and_ignores_older_reruns(self):
        with tempfile.TemporaryDirectory() as root:
            directory = Path(root)
            artifacts = directory / "artifacts"
            archive = directory / "archive"
            artifacts.mkdir()
            sha = "a" * 40
            initial = {
                "schema": 1, "commit": sha, "baseline": "b" * 40,
                "run_id": 100, "run_attempt": 2, "commit_time": "2026-01-02T00:00:00+00:00",
                "measurements": {"case": {}},
            }
            result = artifacts / f"{sha}.json"
            result.write_text(json.dumps(initial))
            performance.archive_results(archive, artifacts, {sha})
            result.write_text(json.dumps(dict(initial, run_attempt=1)))
            performance.archive_results(archive, artifacts, {sha})
            self.assertEqual(json.loads((archive / result.name).read_text()), initial)
            result.write_text(json.dumps(dict(initial, run_id=101, run_attempt=1)))
            performance.archive_results(archive, artifacts, {sha})
            self.assertEqual(json.loads((archive / result.name).read_text())["run_id"], 101)

    def test_archive_rejects_an_unplanned_commit(self):
        with tempfile.TemporaryDirectory() as root:
            directory = Path(root)
            sha = "a" * 40
            (directory / f"{sha}.json").write_text(json.dumps({"schema": 1, "commit": sha}))
            with self.assertRaisesRegex(ValueError, "unexpected"):
                performance.archive_results(directory / "archive", directory, {"b" * 40})

    def test_dashboard_splits_series_and_keeps_commit_order(self):
        earlier = {"commit": "b" * 40, "measurements": {"with/arg": {"cpu": {"candidate": 2}}}}
        later = {"commit": "a" * 40, "measurements": {"other": {"cpu": {"candidate": 3}}}}
        with tempfile.TemporaryDirectory() as root:
            site = Path(root)
            performance.write_site_history(site, "https://github.com/example/project", [earlier, later])
            index = json.loads((site / "history.json").read_text())
            self.assertEqual(index["commits"], [{"commit": earlier["commit"]}, {"commit": later["commit"]}])
            for record in (earlier, later):
                name, measurement = next(iter(record["measurements"].items()))
                series = json.loads((site / index["benchmarks"][name]).read_text())
                self.assertEqual(series, {record["commit"]: measurement})

            earlier["measurements"]["with/arg"]["cpu"]["candidate"] = 4
            deployment = site / "next"
            deployment.mkdir()
            performance.write_site_history(deployment, index["repository"], [earlier, later])
            updated = json.loads((deployment / "history.json").read_text())
            self.assertNotEqual(updated["benchmarks"]["with/arg"], index["benchmarks"]["with/arg"])
            self.assertEqual(updated["benchmarks"]["other"], index["benchmarks"]["other"])

    def test_dashboard_overview_limits_trends_and_preserves_gaps(self):
        history = [{"commit": f"{index:040x}", "measurements": {}} for index in range(32)]
        older = {"status": "paired", "cpu": {"candidate": 20, "delta": 4}}
        latest = {"status": "incomparable", "cpu": {"candidate": 22}}
        history[0]["measurements"]["older-only"] = older
        history[29]["measurements"]["case"] = older
        history[31]["measurements"]["case"] = latest

        with tempfile.TemporaryDirectory() as root:
            site = Path(root)
            performance.write_site_history(site, "https://github.com/example/project", history)
            results = performance.read_json(site / "history.json")["overview"]

        self.assertEqual(results["case"]["latest"], latest)
        self.assertEqual(results["case"]["trend"], [None] * 27 + [4, None, None])
        self.assertEqual(results["older-only"]["latest"], older)
        self.assertEqual(results["older-only"]["trend"], [None] * 30)

    def test_revision_plans_and_replay_use_first_parent_history(self):
        with tempfile.TemporaryDirectory() as root, chdir(root):
            performance.git("init", "--quiet")
            tree = subprocess.check_output(["git", "mktree"], input="", text=True).strip()

            def revision(label, *parents):
                headers = [f"tree {tree}", *(f"parent {parent}" for parent in parents)]
                identity = "Fixture <fixture@example.org> 1700000000 +0000"
                headers += [f"author {identity}", f"committer {identity}"]
                commit = "\n".join([*headers, "", label, ""])
                return subprocess.check_output(
                    ["git", "hash-object", "-t", "commit", "-w", "--stdin"], input=commit, text=True,
                ).strip()

            base = revision("base")
            first = revision("first main change", base)
            side = revision("topic", base)
            merge = revision("merge", first, side)
            current = revision("new main change", merge)
            expected = {"commit": merge, "baseline": first}
            self.assertEqual(performance.plan_commits("pull_request", {}, merge), [expected])
            self.assertEqual(performance.plan_commits("push", {"before": base}, merge), [
                {"commit": first, "baseline": base}, expected,
            ])
            self.assertEqual(performance.plan_commits("workflow_dispatch", {}, current, merge[:10]), [expected])
            with self.assertRaisesRegex(ValueError, "first-parent history"):
                performance.plan_commits("workflow_dispatch", {}, current, side)

            # Replaying the merge should preserve the newer result when publishing from current main.
            artifacts = Path("artifacts")
            artifacts.mkdir()
            state = Path("state")
            archive = state / "performance-data"
            archive.mkdir(parents=True)
            site = Path("site")
            site.mkdir()
            for sha, baseline, directory in ((merge, first, artifacts), (current, merge, archive)):
                performance.write_json(directory / f"{sha}.json", {
                    "schema": 1, "commit": sha, "baseline": baseline, "run_id": 100, "run_attempt": 1,
                    "measurements": {"case": {"cpu": {"candidate": 1}}},
                })
            reports = state / "performance-prs"
            reports.mkdir()
            performance.write_json(reports / "53.json", {"run_id": 123})
            args = Namespace(
                state=state, artifacts=artifacts, site=site, main=current, matrix=json.dumps({"include": [expected]}),
            )
            with patch.dict("os.environ", {"GITHUB_SERVER_URL": "https://github.com", "GITHUB_REPOSITORY": "example/project"}):
                performance.publish(args)
            index = performance.read_json(site / "history.json")
            self.assertEqual([record["commit"] for record in index["commits"]], [merge, current])
            self.assertTrue((site / "pr/index.html").is_file())
            self.assertEqual(performance.read_json(site / "pr/53.json"), {"run_id": 123})


if __name__ == "__main__":
    unittest.main()
