"""Link the latest Performance run from one bot comment per pull request."""

import json
import os
from pathlib import Path
import re
import subprocess

MARKER = re.compile(r"<!-- ito-performance:(\d+):(\d+) -->")


def publish(api, event, repository, server):
    run = event["workflow_run"]
    if (run["event"] != "pull_request" or run["path"].split("@", 1)[0] != ".github/workflows/performance.yml"
            or run["conclusion"] not in {"success", "failure", "timed_out"} or not run["head_repository"]):
        return

    head = run["head_repository"]
    # GitHub can omit pull_requests for forks. Resolve against the live PR head.
    pulls = api("GET", "pulls", state="open", base="main", head=f'{head["owner"]["login"]}:{run["head_branch"]}')
    pull_numbers = [
        pull["number"] for pull in pulls
        if (pull["head"]["repo"] or {}).get("id") == head["id"]
        and pull["head"]["sha"] == run["head_sha"]
        and pull["base"]["repo"]["id"] == event["repository"]["id"]
        and pull["base"]["ref"] == "main"
    ]
    if len(pull_numbers) != 1:
        print("No unique open PR matches this run's head")
        return

    comments_path = f"issues/{pull_numbers[0]}/comments"
    previous = [
        (tuple(map(int, marker.groups())), entry["id"])
        for entry in api("GET", comments_path)
        if entry["user"]["login"] == "github-actions[bot]" and (marker := MARKER.match(entry["body"]))
    ]
    version = run["id"], run["run_attempt"]
    if previous and max(previous)[0] >= version:
        return

    link = f"{server}/{repository}/actions/runs/{version[0]}/attempts/{version[1]}"
    outcome = (
        "Same-runner benchmark comparison completed. Expand a benchmark group to see CPU and wall-time results."
        if run["conclusion"] == "success"
        else "The benchmark comparison did not complete. Open the run for details."
    )
    body = {
        "body": (
            f"<!-- ito-performance:{version[0]}:{version[1]} -->\n"
            f"### Performance · `{run['head_sha'][:12]}`\n\n"
            f"{outcome}\n\n[Open benchmark report]({link})"
        ),
    }
    if previous:
        api("PATCH", f"issues/comments/{max(previous)[1]}", body)
    else:
        api("POST", comments_path, body)


def main():
    repository = os.environ["GITHUB_REPOSITORY"]

    def api(method, path, body=None, **query):
        command = ["gh", "api", f"repos/{repository}/{path}", "-X", method]
        if method == "GET":
            command += ["--paginate", "--slurp"]
            for key, value in query.items():
                command += ["-f", f"{key}={value}"]
            pages = json.loads(subprocess.check_output(command, text=True))
            return [entry for page in pages for entry in page]

        subprocess.run([*command, "--input", "-", "--silent"], input=json.dumps(body), text=True, check=True)

    event = json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text(encoding="utf-8"))
    publish(api, event, repository, os.environ["GITHUB_SERVER_URL"])


if __name__ == "__main__":
    main()
