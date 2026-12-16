"""Publish a PR's benchmark data and link it from one bot comment."""

import argparse
from io import BytesIO
import json
import math
import os
from pathlib import Path
import re
import subprocess
from zipfile import BadZipFile, ZipFile

from performance import ADVISORY_PERCENT, METRICS, RESULT_LABELS, SHA, build_site, overview, read_json, write_json

MARKER = re.compile(r"<!-- ito-performance:(\d+):(\d+) -->")
MAX_REPORT_BYTES = 256 * 1024
SIGNALS = {"slower", "faster", "mixed", "steady"}
STATUSES = {"paired", "added", "removed", "incomparable"}


def report_from_zip(data):
    with ZipFile(BytesIO(data)) as archive:
        entries = archive.infolist()
        if (len(entries) != 1 or entries[0].filename != "report.json"
                or entries[0].file_size > MAX_REPORT_BYTES):
            raise ValueError("unexpected PR report archive")
        with archive.open(entries[0]) as file:
            return json.loads(file.read(MAX_REPORT_BYTES + 1))


def report_for_site(report, run):
    if (report["schema"] != 1 or (report["run_id"], report["run_attempt"]) != (run["id"], run["run_attempt"])
            or any(not SHA.fullmatch(report[key]) for key in ("baseline", "commit"))):
        raise ValueError("invalid PR report identity")

    runner = {key: report["runner"][key] for key in ("cpu", "benchmark", "baseline_benchmark")}
    if any(not isinstance(value, str) or len(value) > 200 for value in runner.values()):
        raise ValueError("invalid runner metadata")
    measurements = report["measurements"]
    if not isinstance(measurements, dict) or not 1 <= len(measurements) <= 512:
        raise ValueError("invalid PR measurements")

    normalized = {}
    for name, row in measurements.items():
        status = row["status"]
        if not 1 <= len(name) <= 200 or status not in STATUSES:
            raise ValueError("invalid benchmark")
        entry = {"status": status}
        for metric in METRICS:
            timing = row[metric]
            values = {}
            if status != "added":
                values["base"] = timing["base"]
            if status != "removed":
                values["candidate"] = timing["candidate"]
            if any(type(value) not in (int, float) or not math.isfinite(value) or value <= 0
                   for value in values.values()):
                raise ValueError("invalid benchmark timing")
            if status == "paired":
                delta, batches, signal = (timing[key] for key in ("delta", "batches", "signal"))
                if (not isinstance(batches, list) or len(batches) != 2 or signal not in SIGNALS
                        or any(type(value) not in (int, float) or not math.isfinite(value)
                               for value in [delta, *batches])):
                    raise ValueError("invalid paired comparison")
                values.update(delta=delta, batches=batches, signal=signal)
            entry[metric] = values
        normalized[name] = entry

    return {
        "baseline": report["baseline"], "commit": report["commit"],
        "run_id": run["id"], "run_attempt": run["run_attempt"], "runner": runner,
        "measurements": normalized, "labels": RESULT_LABELS, "advisory": ADVISORY_PERCENT,
    }


def render_overview(report):
    results = overview(report["measurements"])
    counts = results["counts"]
    lines = [" · ".join(f"{counts[key]} {label.lower()}" for key, label in RESULT_LABELS.items())]
    if results["top"]:
        lines += ["", "| Largest flagged changes | Base CPU | PR CPU | CPU Δ |",
                  "| --- | ---: | ---: | ---: |"]
    for row in results["top"]:
        name = re.sub(r"[^a-zA-Z0-9_./:+ ()-]", "?", row["name"][:120])
        lines.append(f'| `{name}` | {row["base"]:.4g} ns | {row["candidate"]:.4g} ns | {row["delta"]:+.1f}% |')
    lines += ["", f"Advisory band ±{ADVISORY_PERCENT}%. Both CPU timing pairs must agree to flag a change."]
    return "\n".join(lines)


def find_pull(api, event):
    run = event["workflow_run"]
    if (run["event"] != "pull_request" or run["path"].split("@", 1)[0] != ".github/workflows/performance.yml"
            or run["conclusion"] not in {"success", "failure", "timed_out"} or not run["head_repository"]):
        return None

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
    if len(pull_numbers) == 1:
        return pull_numbers[0]
    print("No unique open PR matches this run's head")
    return None


def load_report(read_report, run):
    if run["conclusion"] == "success":
        try:
            report = read_report(run["id"], run["run_attempt"])
            if report is not None:
                return report_for_site(report, run)
        except (BadZipFile, KeyError, TypeError, ValueError, RecursionError, OverflowError, RuntimeError) as error:
            print(f"Skipping invalid benchmark report ({type(error).__name__})")
    return None


def publish(api, read_report, event, repository, server, pages_url=""):
    number = find_pull(api, event)
    if number is None:
        return

    run = event["workflow_run"]
    comments_path = f"issues/{number}/comments"
    previous = [
        (tuple(map(int, marker.groups())), entry["id"], entry["body"])
        for entry in api("GET", comments_path)
        if entry["user"]["login"] == "github-actions[bot]" and (marker := MARKER.match(entry["body"]))
    ]
    version = run["id"], run["run_attempt"]
    latest = max(previous) if previous else None
    if latest and (latest[0] > version or (latest[0] == version and not pages_url)):
        return

    link = f"{server}/{repository}/actions/runs/{version[0]}/attempts/{version[1]}"
    outcome = (
        "Same-runner benchmark comparison completed."
        if run["conclusion"] == "success"
        else "The benchmark comparison did not complete. Open the run for details."
    )
    report = load_report(read_report, run)
    if report:
        outcome = render_overview(report)
    links = f"[Actions report]({link})"
    if pages_url and report:
        links = f"[Open interactive report]({pages_url.rstrip('/')}/pr/?number={number}) · {links}"
    text = (
        f"<!-- ito-performance:{version[0]}:{version[1]} -->\n"
        f"### Performance · `{run['head_sha'][:12]}`\n\n"
        f"{outcome}\n\n{links}"
    )
    if latest:
        if latest[2] != text:
            api("PATCH", f"issues/comments/{latest[1]}", {"body": text})
    else:
        api("POST", comments_path, {"body": text})


def store_report(state, number, report):
    archive = state / "performance-prs"
    archive.mkdir(exist_ok=True)
    path = archive / f"{number}.json"
    if path.exists():
        previous = read_json(path)
        if (previous["run_id"], previous["run_attempt"]) > (report["run_id"], report["run_attempt"]):
            return False
    write_json(path, report)
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--state", type=Path)
    parser.add_argument("--site", type=Path)
    args = parser.parse_args()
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

    def read_report(run_id, attempt):
        name = f"perf-report-attempt-{attempt}"
        response = subprocess.check_output(
            ["gh", "api", f"repos/{repository}/actions/runs/{run_id}/artifacts", "-X", "GET", "-f", f"name={name}"],
            text=True,
        )
        matches = [
            artifact["id"] for artifact in json.loads(response)["artifacts"]
            if artifact["name"] == name and not artifact["expired"] and artifact["size_in_bytes"] <= MAX_REPORT_BYTES
        ]
        if len(matches) != 1:
            return None
        data = subprocess.check_output(["gh", "api", f"repos/{repository}/actions/artifacts/{matches[0]}/zip"])
        if len(data) > MAX_REPORT_BYTES:
            raise ValueError("PR report download exceeds size limit")
        return report_from_zip(data)

    event = json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text(encoding="utf-8"))
    if args.state is None:
        publish(api, read_report, event, repository, os.environ["GITHUB_SERVER_URL"], os.environ.get("PAGES_URL", ""))
        return

    number = find_pull(api, event)
    if number is not None:
        report = load_report(read_report, event["workflow_run"])
        if report and store_report(args.state, number, report):
            build_site(args.state, args.site, "HEAD")


if __name__ == "__main__":
    main()
