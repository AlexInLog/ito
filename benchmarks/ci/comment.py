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

from performance import ADVISORY_PERCENT, METRICS, RESULT_LABELS, SHA, build_site, overview, read_json, summarize_timing, write_json

MARKER = re.compile(r"<!-- ito-performance:(\d+):(\d+) -->")
MAX_REPORT_BYTES = 256 * 1024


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

    comparable = runner["benchmark"] == runner["baseline_benchmark"]
    normalized = {}
    for name, row in measurements.items():
        if not 1 <= len(name) <= 200:
            raise ValueError("invalid benchmark")
        sides = set(row["cpu"]["batch_times"])
        if not sides or not sides <= {"base", "candidate"} or set(row["wall"]["batch_times"]) != sides:
            raise ValueError("inconsistent benchmark timing sides")
        if len(sides) == 2:
            status = "paired" if comparable else "incomparable"
        else:
            status = "removed" if "base" in sides else "added"
        entry = {"status": status}
        for metric in METRICS:
            batch_times = row[metric]["batch_times"]
            if any(not isinstance(times, list) or len(times) != 2 or
                   any(type(value) not in (int, float) or not math.isfinite(value) or value <= 0 for value in times)
                   for times in batch_times.values()):
                raise ValueError("invalid benchmark timing")
            measurement = summarize_timing(batch_times, comparable=comparable)
            if not all(math.isfinite(measurement[side]) for side in sides) or (
                "delta" in measurement
                and not all(math.isfinite(value) for value in [measurement["delta"], *measurement["batches"]])
            ):
                raise ValueError("benchmark timing out of range")
            entry[metric] = measurement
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
        except (BadZipFile, subprocess.CalledProcessError, KeyError, TypeError, ValueError, RuntimeError, OverflowError) as error:
            print(f"Benchmark report unavailable ({type(error).__name__})")
    return None


def publish(api, event, repository, server, *, archived=None, deployed_url=""):
    number = find_pull(api, event)
    if number is None:
        return

    run = event["workflow_run"]
    comments_path = f"issues/{number}/comments"
    previous = [
        (tuple(map(int, marker.groups())), entry["id"], entry["body"])
        for entry in api("GET", comments_path)
        if (entry["user"] or {}).get("login") == "github-actions[bot]" and (marker := MARKER.match(entry["body"]))
    ]
    version = run["id"], run["run_attempt"]
    latest = max(previous) if previous else None
    archived = archived if archived and archived["number"] == number else None
    if latest and (latest[0] > version or (latest[0] == version and not archived)):
        return

    link = f"{server}/{repository}/actions/runs/{version[0]}/attempts/{version[1]}"
    outcome = (
        "Same-runner benchmark comparison completed."
        if run["conclusion"] == "success"
        else "The benchmark comparison did not complete. Open the run for details."
    )
    links = f"[Actions report]({link})"
    if archived:
        outcome = archived["overview"]
        owner, project = repository.split("/")
        pages_host = f"{owner.lower()}.github.io"
        default_url = f"https://{pages_host}" if project.lower() == pages_host else f"https://{pages_host}/{project}"
        pages_url = deployed_url.rstrip("/") or default_url
        links = f"[Open interactive report]({pages_url}/pr/?number={number}) · {links}"
        if not deployed_url:
            links += "\n\nIf Pages is still publishing, the report will be available after the next successful deployment."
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
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("post")
    archive = commands.add_parser("archive")
    for option in ("state", "site", "metadata"):
        archive.add_argument(f"--{option}", type=Path, required=True)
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
    if args.command == "post":
        publish(api, event, repository, os.environ["GITHUB_SERVER_URL"],
                archived=json.loads(os.environ["ARCHIVED_REPORT"] or "null"), deployed_url=os.environ["PAGES_URL"])
        return

    number = find_pull(api, event)
    if number is not None:
        report = load_report(read_report, event["workflow_run"])
        if report and store_report(args.state, number, report):
            build_site(args.state, args.site, "HEAD")
            write_json(args.metadata, {"number": number, "overview": render_overview(report)})


if __name__ == "__main__":
    main()
