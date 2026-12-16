from io import BytesIO
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import Mock, call
from zipfile import ZipFile

import comment


def sample_report(measurements):
    return {
        "schema": 1, "baseline": "b" * 40, "commit": "c" * 40, "run_id": 40, "run_attempt": 2,
        "runner": {"cpu": "test runner", "benchmark": "test library", "baseline_benchmark": "test library"},
        "measurements": measurements,
    }


class CommentTest(unittest.TestCase):
    def setUp(self):
        self.repository = "maintainer/project"
        self.run = {
            "id": 40, "run_attempt": 2, "path": ".github/workflows/performance.yml",
            "event": "pull_request", "conclusion": "success",
            "head_branch": "improvement", "head_sha": "a" * 40,
            "head_repository": {"id": 8, "owner": {"login": "contributor"}},
            "pull_requests": [],  # Fork runs can lack nested PR data.
        }
        self.event = {"repository": {"id": 4}, "workflow_run": self.run}
        self.pull = {
            "number": 53, "head": {"repo": {"id": 8}, "sha": "a" * 40},
            "base": {"repo": {"id": 4}, "ref": "main"},
        }
        self.api = Mock()
        self.read_report = Mock(return_value=None)

    def publish(self):
        comment.publish(self.api, self.read_report, self.event, self.repository, "https://github.com")

    def test_posts_report_link_for_matching_fork(self):
        self.api.side_effect = [[self.pull], [], None]
        self.publish()
        self.api.assert_has_calls([
            call("GET", "pulls", state="open", base="main", head="contributor:improvement"),
            call("GET", "issues/53/comments"),
        ])
        method, path, body = self.api.call_args.args
        self.assertEqual((method, path), ("POST", "issues/53/comments"))
        self.assertIn("https://github.com/maintainer/project/actions/runs/40/attempts/2", body["body"])

    def test_posts_counts_top_changes_and_pages_link(self):
        timing = {"signal": "slower", "base": 100, "candidate": 112, "delta": 12, "batches": [11, 13]}
        self.read_report.return_value = sample_report({
            "bm_coro/16|`@someone": {"status": "paired", "cpu": timing, "wall": timing},
        })
        self.api.side_effect = [[self.pull], [], None]
        comment.publish(self.api, self.read_report, self.event, self.repository, "https://github.com",
                        "https://maintainer.github.io/project/")
        self.read_report.assert_called_once_with(40, 2)
        body = self.api.call_args.args[2]["body"]
        self.assertIn("1 slower", body)
        self.assertIn("| `bm_coro/16???someone` | 100 ns | 112 ns | +12.0% |", body)
        self.assertNotIn("@someone", body)
        self.assertIn("https://maintainer.github.io/project/pr/?number=53", body)

    def test_failed_comparison_updates_comment_without_loading_overview(self):
        self.run["conclusion"] = "failure"
        self.api.side_effect = [[self.pull], [], None]
        self.publish()
        self.read_report.assert_not_called()
        self.assertIn("did not complete", self.api.call_args.args[2]["body"])

    def test_updates_only_bot_comment_and_preserves_a_newer_result(self):
        bot = {"id": 99, "user": {"login": "github-actions[bot]"}, "body": "<!-- ito-performance:40:1 -->"}
        user = {"id": 98, "user": {"login": "contributor"}, "body": "<!-- ito-performance:99:2 -->"}
        self.api.side_effect = [[self.pull], [user, bot], None]
        self.publish()
        method, path, _ = self.api.call_args.args
        self.assertEqual((method, path), ("PATCH", "issues/comments/99"))

        bot["body"] = "<!-- ito-performance:41:1 -->"
        self.api.reset_mock()
        self.api.side_effect = [[self.pull], [bot]]
        self.publish()
        self.assertEqual(self.api.call_count, 2)

    def test_ignores_stale_head_and_unrelated_workflow(self):
        self.pull["head"]["sha"] = "b" * 40
        self.api.return_value = [self.pull]
        self.publish()
        self.assertEqual(self.api.call_count, 1)

        self.api.reset_mock()
        self.run["path"] = ".github/workflows/other.yml"
        self.publish()
        self.api.assert_not_called()


class ReportArchiveTest(unittest.TestCase):
    def test_reads_only_the_expected_json_entry_under_size_limit(self):
        valid = BytesIO()
        with ZipFile(valid, "w") as archive:
            archive.writestr("report.json", json.dumps({"counts": {}, "top": []}))
        self.assertEqual(comment.report_from_zip(valid.getvalue()), {"counts": {}, "top": []})

        for name, content in (("../report.json", "{}"), ("report.json", " " * (comment.MAX_REPORT_BYTES + 1))):
            with self.subTest(name=name), BytesIO() as invalid:
                with ZipFile(invalid, "w") as archive:
                    archive.writestr(name, content)
                with self.assertRaisesRegex(ValueError, "unexpected PR report archive"):
                    comment.report_from_zip(invalid.getvalue())


    def test_site_keeps_pr_data_as_json_and_replay_cannot_replace_newer_attempt(self):
        name = "</script><script>unexpected()</script>"
        timing = {"signal": "slower", "base": 100, "candidate": 112, "delta": 12, "batches": [11, 13]}
        data = sample_report({name: {"status": "paired", "cpu": timing, "wall": timing}})
        data["unexpected"] = "unused field"
        record = comment.report_for_site(data, {"id": 40, "run_attempt": 2})
        self.assertIn(name, record["measurements"])
        self.assertNotIn("unexpected", record)
        with TemporaryDirectory() as root:
            state = Path(root)
            self.assertTrue(comment.store_report(state, 53, record))
            self.assertFalse(comment.store_report(state, 53, dict(record, run_attempt=1)))
            saved = json.loads((state / "performance-prs/53.json").read_text())
            self.assertEqual(saved, record)


if __name__ == "__main__":
    unittest.main()
