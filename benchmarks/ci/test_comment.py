import unittest
from unittest.mock import Mock, call

import comment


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

    def publish(self):
        comment.publish(self.api, self.event, self.repository, "https://github.com")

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


if __name__ == "__main__":
    unittest.main()
