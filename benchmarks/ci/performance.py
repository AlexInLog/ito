"""Measure and archive same-runner Google Benchmark comparisons."""

import argparse
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
from statistics import median
import subprocess

UNIT_TO_NS = {"ns": 1, "us": 1_000, "ms": 1_000_000, "s": 1_000_000_000}
METRICS = {"cpu": "cpu_time", "wall": "real_time"}
ADVISORY_PERCENT = 5
SHA = re.compile(r"[0-9a-f]{40}")
RESULT_LABELS = {
    "slower": "Slower", "faster": "Faster", "mixed": "Mixed", "steady": "Within band",
    "incomparable": "Incomparable", "added": "Added", "removed": "Removed",
}


def git(*args):
    return subprocess.check_output(["git", *args], text=True).strip()


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def json_bytes(value):
    return (json.dumps(value, separators=(",", ":"), allow_nan=False) + "\n").encode("utf-8")


def write_json(path, value):
    path.write_bytes(json_bytes(value))


def plan_commits(event_name, event, tip, revision=""):
    if event_name == "pull_request":
        commits = [tip]  # The workflow is running at GitHub's synthetic merge commit.
    elif revision:
        if not re.fullmatch(r"[0-9a-f]{7,40}", revision):
            raise ValueError("enter a full or abbreviated commit SHA")
        commit = git("rev-parse", "--verify", f"{revision}^{{commit}}")
        if commit not in git("rev-list", "--first-parent", tip).splitlines():
            raise ValueError("commit is outside the first-parent history of main")
        commits = [commit]
    elif event_name == "push" and SHA.fullmatch(event["before"]) and int(event["before"], 16):
        commits = git("rev-list", "--first-parent", "--reverse", f'{event["before"]}..{tip}').splitlines()
    else:
        commits = [tip]

    if len(commits) > 256:
        raise ValueError("the push exceeds the 256-job matrix limit; use manual dispatch for individual SHAs")
    return [{"commit": commit, "baseline": git("rev-parse", f"{commit}^1")} for commit in commits]


def batch_medians(report):
    samples = {}
    for row in report["benchmarks"]:
        name = row.get("run_name", row["name"])
        if row.get("error_occurred") or row.get("skipped"):
            raise ValueError(f'{name}: {row.get("error_message", "skipped benchmark")}')
        if row.get("run_type", "iteration") != "iteration":
            continue
        if row["time_unit"] not in UNIT_TO_NS:
            raise ValueError(f'{name}: unsupported time unit {row["time_unit"]}')
        values = samples.setdefault(name, {metric: [] for metric in METRICS})
        for metric, field in METRICS.items():
            value = row[field] * UNIT_TO_NS[row["time_unit"]]
            if not math.isfinite(value) or value <= 0:
                raise ValueError(f"{name}: invalid {field} {value}")
            values[metric].append(value)
    if not samples:
        raise ValueError("Google Benchmark produced no iteration results")
    return {name: {metric: median(values) for metric, values in series.items()} for name, series in samples.items()}


def signal(deltas):
    if min(deltas) >= ADVISORY_PERCENT:
        return "slower"
    if max(deltas) <= -ADVISORY_PERCENT:
        return "faster"
    if any(abs(delta) >= ADVISORY_PERCENT for delta in deltas):
        return "mixed"
    return "steady"


def summarize_timing(batch_times, *, comparable):
    measurement = {side: median(times) for side, times in batch_times.items()}
    if comparable and len(batch_times) == 2:
        deltas = [(b / a - 1) * 100 for a, b in zip(batch_times["base"], batch_times["candidate"])]
        measurement.update(delta=median(deltas), batches=deltas, signal=signal(deltas))
    return measurement


def compare(baseline, candidate, *, comparable=True, include_batch_times=False):
    base = [batch_medians(batch) for batch in baseline]
    head = [batch_medians(batch) for batch in candidate]
    if len(base) != 2 or len(head) != 2:
        raise ValueError("comparison requires two batches per revision")
    if set(base[0]) != set(base[1]) or set(head[0]) != set(head[1]):
        raise ValueError("benchmark names changed between batches of the same revision")

    result = {}
    for name in sorted(base[0].keys() | head[0].keys()):
        before = [batch[name] for batch in base] if name in base[0] else []
        after = [batch[name] for batch in head] if name in head[0] else []
        if before and after:
            status = "paired" if comparable else "incomparable"
        else:
            status = "added" if after else "removed"
        entry = {"status": status}
        for metric in METRICS:
            batch_times = {side: [batch[metric] for batch in batches]
                           for side, batches in (("base", before), ("candidate", after)) if batches}
            measurement = summarize_timing(batch_times, comparable=comparable)
            if include_batch_times:
                measurement["batch_times"] = batch_times
            entry[metric] = measurement
        result[name] = entry
    return result


def display_name(name):
    for character in ("\\", "`", "|", "<", ">", "*", "_", "[", "]"):
        name = name.replace(character, "\\" + character)
    return name.replace("\n", " ").replace("\r", " ")


def benchmark_engine(directory, context):
    recipe = (directory / "conanfile.py").read_text(encoding="utf-8")
    engine = "Google Benchmark" if "with_benchmarks" in recipe else "CodSpeed compatibility build"
    return f'{engine} {context.get("library_version", "")}'.strip()


def overview(measurements):
    counts = dict.fromkeys(RESULT_LABELS, 0)
    ranked = {"slower": [], "faster": []}
    for name, row in measurements.items():
        cpu = row["cpu"]
        outcome = cpu["signal"] if row["status"] == "paired" else row["status"]
        counts[outcome] += 1
        if outcome in ranked:
            ranked[outcome].append({"name": name, "delta": cpu["delta"], "base": cpu["base"],
                                    "candidate": cpu["candidate"]})
    for group in ranked.values():
        group.sort(key=lambda row: -abs(row["delta"]))
    return {"counts": counts, "top": ranked["slower"][:3] + ranked["faster"][:3]}


def summary(result, url):
    rows = result["measurements"]
    counts = overview(rows)["counts"]
    lines = [
        "## Performance comparison",
        "",
        f'[{result["baseline"][:12]}]({url}/commit/{result["baseline"]}) → '
        f'[{result["commit"][:12]}]({url}/commit/{result["commit"]}) on {display_name(result["runner"]["cpu"])}',
        "",
        " · ".join(f"{count} {RESULT_LABELS[key].lower()}" for key, count in counts.items()),
        "",
        f'Advisory band ±{ADVISORY_PERCENT}%. “Slower” and “Faster” require agreement in both CPU timing pairs. '
        "Positive deltas mean longer per-iteration time. Raw repetitions are in the workflow artifacts.",
        "",
    ]
    runner = result["runner"]
    if runner["baseline_benchmark"] != runner["benchmark"]:
        lines += [
            f'Benchmark library changed from {display_name(runner["baseline_benchmark"])} '
            f'to {display_name(runner["benchmark"])}. A library change can affect what the compiler measures. '
            "The table reports each revision’s timing and omits the paired deltas.",
            "",
        ]
    lines += [
        "| Benchmark | Base CPU (ns) | Candidate CPU (ns) | CPU Δ | Wall Δ | CPU result |",
        "| --- | ---: | ---: | ---: | ---: | --- |",
    ]

    def delta(metric):
        return f'{metric["delta"]:+.1f}%' if "delta" in metric else "—"

    ordered = sorted(rows.items(), key=lambda item: -abs(item[1]["cpu"].get("delta", 0)))
    for name, row in ordered:
        cpu = row["cpu"]
        before = f'{cpu["base"]:.4g}' if "base" in cpu else "—"
        after = f'{cpu["candidate"]:.4g}' if "candidate" in cpu else "—"
        label = RESULT_LABELS[cpu["signal"] if row["status"] == "paired" else row["status"]]
        lines.append(f'| {display_name(name)} | {before} | {after} | {delta(cpu)} | {delta(row["wall"])} | {label} |')
    return "\n".join(lines) + "\n"


def measure(args):
    raw = args.output / "raw"
    raw.mkdir(parents=True, exist_ok=True)
    results = {"base": [], "candidate": []}
    # Reverse the order in the second pair to reduce fixed warm-up and order bias.
    for side in ("base", "candidate", "candidate", "base"):
        directory = args.base_dir if side == "base" else args.candidate_dir
        output = raw / f"{side}-{len(results[side]) + 1}.json"
        subprocess.run(
            [str(directory / "build/bin/ito_benchmarks"), "--benchmark_repetitions=3",
             "--benchmark_min_time=0.15", "--benchmark_min_warmup_time=0.05",
             "--benchmark_display_aggregates_only=true", f"--benchmark_out={output}",
             "--benchmark_out_format=json"],
            check=True,
        )
        results[side].append(read_json(output))

    # Pair by execution order (A1/B1, B2/A2).
    base_context = results["base"][0]["context"]
    context = results["candidate"][0]["context"]
    baseline_benchmark = benchmark_engine(args.base_dir, base_context)
    candidate_benchmark = benchmark_engine(args.candidate_dir, context)
    pull_request = os.environ.get("GITHUB_EVENT_NAME") == "pull_request"
    measurements = compare(results["base"], results["candidate"],
                           comparable=baseline_benchmark == candidate_benchmark, include_batch_times=pull_request)
    hardware = context.get("cpu_info", "").strip()
    if not hardware:
        hardware = next(
            (line.split(":", 1)[1].strip() for line in Path("/proc/cpuinfo").read_text().splitlines()
             if line.startswith("model name")),
            "Unknown CPU",
        )
    result = {
        "schema": 1,
        "commit": args.commit,
        "baseline": args.baseline,
        "commit_time": git("show", "-s", "--format=%cI", args.commit),
        "subject": git("show", "-s", "--format=%s", args.commit),
        "measured_at": datetime.now(timezone.utc).isoformat(),
        "run_id": int(os.environ["GITHUB_RUN_ID"]),
        "run_attempt": int(os.environ["GITHUB_RUN_ATTEMPT"]),
        "runner": {
            "cpu": hardware,
            "os": os.environ.get("ImageOS", "local"),
            "image": os.environ.get("ImageVersion", ""),
            "compiler": subprocess.check_output([os.environ["CXX"], "--version"], text=True).splitlines()[0],
            "benchmark": candidate_benchmark,
            "baseline_benchmark": baseline_benchmark,
        },
        "measurements": measurements,
    }
    filename = "report.json" if pull_request else f"{args.commit}.json"
    write_json(args.output / filename, result)
    with Path(os.environ["GITHUB_STEP_SUMMARY"]).open("a", encoding="utf-8") as file:
        file.write(summary(result, f'{os.environ["GITHUB_SERVER_URL"]}/{os.environ["GITHUB_REPOSITORY"]}'))


def archive_results(archive, artifacts, commits):
    archive.mkdir(parents=True, exist_ok=True)
    for path in sorted(artifacts.glob("*.json")):
        result = read_json(path)
        commit = result["commit"]
        if commit not in commits or not SHA.fullmatch(commit) or path.stem != commit:
            raise ValueError(f"unexpected benchmark artifact {path.name}")
        if result["schema"] != 1 or not SHA.fullmatch(result["baseline"]) or not result["measurements"]:
            raise ValueError(f"invalid benchmark artifact {path.name}")
        destination = archive / path.name
        if destination.exists():
            previous = read_json(destination)
            if (previous["run_id"], previous["run_attempt"]) >= (result["run_id"], result["run_attempt"]):
                continue
        write_json(destination, result)


def write_site_history(site, repository, history):
    series = {}
    commits = []
    for record in history:
        commits.append({key: value for key, value in record.items() if key != "measurements"})
        for name, measurement in record["measurements"].items():
            series.setdefault(name, {})[record["commit"]] = measurement

    (site / "series").mkdir(exist_ok=True)
    series_paths = {}
    benchmark_overview = {}
    recent = [record["commit"] for record in commits[-30:]]
    for name, measurements in sorted(series.items()):
        content = json_bytes(measurements)
        filename = hashlib.sha256(content).hexdigest()
        series_paths[name] = f"series/{filename}.json"
        (site / series_paths[name]).write_bytes(content)
        benchmark_overview[name] = {
            "latest": measurements[next(reversed(measurements))],
            "trend": [measurements.get(sha, {}).get("cpu", {}).get("delta") for sha in recent],
        }
    write_json(site / "history.json", {
        "schema": 1,
        "repository": repository,
        "commits": commits,
        "benchmarks": series_paths,
        "overview": benchmark_overview,
    })


def build_site(state, site, main):
    source = Path(__file__).resolve().parent
    shutil.copytree(source.parent / "dashboard", site, dirs_exist_ok=True)
    if (state / "dev/bench").is_dir():
        shutil.copytree(state / "dev/bench", site / "dev/bench")

    reports = site / "pr"
    reports.mkdir()
    shutil.copyfile(source / "report.html", reports / "index.html")
    for path in (state / "performance-prs").glob("*.json"):
        shutil.copyfile(path, reports / path.name)

    archive = state / "performance-data"
    by_commit = {path.stem: read_json(path) for path in archive.glob("*.json")}
    # Use main's first-parent ordering even when a historical run arrives late.
    history = [by_commit[sha] for sha in git("rev-list", "--first-parent", "--reverse", main).splitlines()
               if sha in by_commit]
    repository = f'{os.environ["GITHUB_SERVER_URL"]}/{os.environ["GITHUB_REPOSITORY"]}'
    write_site_history(site, repository, history)


def publish(args):
    planned_commits = {entry["commit"] for entry in json.loads(args.matrix)["include"]}
    archive_results(args.state / "performance-data", args.artifacts, planned_commits)
    build_site(args.state, args.site, args.main)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("plan")
    run = commands.add_parser("measure")
    for option in ("base-dir", "candidate-dir", "output"):
        run.add_argument(f"--{option}", type=lambda value: Path(value).resolve(), required=True)
    for option in ("baseline", "commit"):
        run.add_argument(f"--{option}", required=True)
    archive = commands.add_parser("publish")
    for option in ("state", "artifacts", "site"):
        archive.add_argument(f"--{option}", type=Path, required=True)
    archive.add_argument("--main", required=True)
    archive.add_argument("--matrix", required=True)

    args = parser.parse_args()
    if args.command == "plan":
        commits = plan_commits(os.environ["GITHUB_EVENT_NAME"], read_json(Path(os.environ["GITHUB_EVENT_PATH"])),
                               os.environ["GITHUB_SHA"], os.environ.get("BENCHMARK_REVISION", ""))
        print("matrix=" + json.dumps({"include": commits}, separators=(",", ":")))
        print(f"count={len(commits)}")
    elif args.command == "measure":
        measure(args)
    else:
        publish(args)


if __name__ == "__main__":
    main()
