"use strict";

const byId = (id) => document.getElementById(id);
const search = byId("search");
const group = byId("group");
const sort = byId("sort");
const view = byId("view");
const metric = byId("metric");
const cohort = byId("cohort");
const range = byId("range");
const canvas = byId("chart");
const chart = canvas.getContext("2d");
const tooltip = byId("tooltip");
const details = byId("benchmark-details");
const detailRow = document.createElement("tr");
detailRow.className = "detail-row";
const detailCell = detailRow.insertCell();
detailCell.colSpan = 4;
const number = new Intl.NumberFormat(undefined, { maximumSignificantDigits: 4 });
const date = new Intl.DateTimeFormat(undefined, { dateStyle: "medium", timeZone: "UTC" });
let history;
let names;
let selected;
let series;
let seriesRequest = 0;
let seriesError;
let visible = [];
let coordinates = [];

function groupOf(name) {
    if (/^bm_(baseline|small_std|big_std)/.test(name)) return "Baselines";
    if (/future|promise/.test(name)) return "Futures";
    if (/task/.test(name)) return "Tasks";
    if (/call_soon/.test(name)) return "Scheduled callbacks";
    if (/coro/.test(name)) return "Coroutines";
    return "Other";
}

function cohortName(runner) {
    return [runner.cpu, runner.os, runner.compiler, runner.benchmark.trim()].join(" · ");
}

function cohortKey(run) {
    return cohortName(run.runner);
}

function option(text, value = text) {
    return new Option(text, value);
}

function sparkline(trend) {
    const values = trend.filter(Number.isFinite);
    if (!values.length) return "—";

    const graph = document.createElement("canvas");
    graph.className = "sparkline";
    graph.width = 224;
    graph.height = 40;
    graph.setAttribute("aria-hidden", "true");
    const context = graph.getContext("2d");
    const scale = Math.max(5, ...values.map(Math.abs));
    const x = index => trend.length === 1 ? 112 : 4 + (216 * index) / (trend.length - 1);
    const y = value => 20 - 16 * (value / scale);

    context.strokeStyle = "#778699";
    context.setLineDash([4, 4]);
    context.beginPath();
    context.moveTo(4, y(0));
    context.lineTo(220, y(0));
    context.stroke();
    context.setLineDash([]);

    context.strokeStyle = context.fillStyle = "#76ddca";
    context.lineWidth = 2;
    context.beginPath();
    let connected = false;
    for (const [index, value] of trend.entries()) {
        if (value === null) {
            connected = false;
            continue;
        }
        if (connected) context.lineTo(x(index), y(value));
        else context.moveTo(x(index), y(value));
        context.fillRect(x(index) - 1, y(value) - 1, 2, 2);
        connected = true;
    }
    context.stroke();
    return graph;
}

function showBenchmarks(focusName) {
    const query = search.value.trim().toLowerCase();
    const matches = names.filter((name) =>
        (!group.value || groupOf(name) === group.value) && name.toLowerCase().includes(query));
    const sortDelta = name => history.overview?.[name]?.latest.cpu?.delta ?? -Infinity;
    if (sort.value === "slowdown") {
        matches.sort((a, b) => sortDelta(b) - sortDelta(a));
    }
    if (selected && !matches.includes(selected)) {
        selected = undefined;
        ++seriesRequest;
    }

    const list = byId("benchmarks");
    const rows = document.createDocumentFragment();
    byId("match-count").textContent = `${matches.length} of ${names.length} benchmarks`;
    let focusButton;
    for (const name of matches) {
        const row = rows.appendChild(document.createElement("tr"));
        row.className = "benchmark-row";
        const nameCell = row.insertCell();
        const button = document.createElement("button");
        button.type = "button";
        button.textContent = name;
        button.setAttribute("aria-expanded", String(name === selected));
        if (name === selected) button.setAttribute("aria-controls", details.id);
        row.addEventListener("click", () => selectBenchmark(name === selected ? undefined : name, name));
        const groupLabel = document.createElement("span");
        groupLabel.className = "benchmark-group";
        groupLabel.textContent = groupOf(name);
        nameCell.append(button, groupLabel);
        if (name === focusName) focusButton = button;

        const overview = history.overview?.[name];
        const timing = overview?.latest.cpu;
        row.insertCell().textContent = time(timing?.candidate);
        const delta = row.insertCell();
        const status = overview?.latest.status;
        delta.textContent = ({ incomparable: "Library changed", added: "Added", removed: "Removed" })[status]
            ?? percent(timing?.delta);
        delta.className = timing?.signal || "";
        row.insertCell().append(sparkline(overview?.trend ?? []));
        if (name === selected) {
            row.classList.add("expanded");
            details.hidden = false;
            detailCell.append(details);
            rows.append(detailRow);
        }
    }
    if (!matches.length) {
        const message = rows.appendChild(document.createElement("tr")).insertCell();
        message.colSpan = 4;
        message.textContent = "No matching benchmarks.";
    }
    list.replaceChildren(rows);
    focusButton?.focus({ preventScroll: true });
    if (selected) renderDetails();
}

function selectBenchmark(name, focusName) {
    selected = name;
    series = undefined;
    seriesError = false;
    const request = ++seriesRequest;
    showBenchmarks(focusName);
    if (selected) loadSeries(name, request);
}

function setCohorts() {
    const previous = cohort.value;
    const available = [...new Set([...history.commits].reverse()
        .filter((run) => timing(run)?.[view.value] !== undefined)
        .map(cohortKey))];
    cohort.replaceChildren();
    if (view.value === "delta") cohort.add(option("All cohorts", ""));
    for (const name of available) cohort.add(option(name));
    if ([...cohort.options].some((entry) => entry.value === previous)) cohort.value = previous;
    cohort.disabled = cohort.options.length === 0;
}

const time = (value) => value === undefined ? "—" : `${number.format(value)} ns`;
const percent = (value) => value === undefined ? "—" : `${value > 0 ? "+" : ""}${value.toFixed(1)}%`;
const formatValue = (value) => view.value === "delta" ? percent(value) : time(value);
const timing = (run) => series?.[run.commit]?.[metric.value];

function makeLink(href, label) {
    const link = document.createElement("a");
    link.href = href;
    link.textContent = label;
    return link;
}

function renderTable() {
    const body = byId("results");
    const rows = document.createDocumentFragment();
    for (const run of [...visible].reverse()) {
        const measurement = timing(run);
        if (!measurement) continue;
        const row = rows.appendChild(document.createElement("tr"));
        const commit = row.insertCell();
        commit.append(makeLink(`${history.repository}/commit/${run.commit}`, run.commit.slice(0, 8)));
        const subject = document.createElement("span");
        subject.className = "subject";
        subject.textContent = run.subject;
        commit.append(subject);
        row.insertCell().textContent = date.format(new Date(run.commit_time));
        row.insertCell().textContent = time(measurement.candidate);
        const delta = row.insertCell();
        const methodChanged = series[run.commit].status === "incomparable";
        delta.textContent = methodChanged ? "Library changed" : percent(measurement.delta);
        if (methodChanged) {
            delta.title = `${run.runner.baseline_benchmark} → ${run.runner.benchmark}`;
        }
        if (measurement.signal === "slower" || measurement.signal === "faster") {
            delta.className = measurement.signal;
        }
        if (measurement.batches) {
            delta.title = `Two comparisons: ${measurement.batches.map(percent).join(", ")}`;
        }
        const link = makeLink(`${history.repository}/actions/runs/${run.run_id}/attempts/${run.run_attempt}`, "Actions ↗");
        const libraries = run.runner.baseline_benchmark === run.runner.benchmark
            ? "" : `Baseline library: ${run.runner.baseline_benchmark}`;
        link.title = [cohortKey(run), run.runner.image, libraries].filter(Boolean).join(" · ");
        row.insertCell().append(link);
    }
    body.replaceChildren(rows);
    body.closest(".table-wrap").hidden = !body.rows.length;
}

async function loadSeries(name, request) {
    try {
        const response = await fetch(history.benchmarks[name], { cache: "no-cache" });
        if (!response.ok) throw new Error(`Benchmark data returned HTTP ${response.status}`);
        const result = await response.json();
        if (request === seriesRequest) series = result;
    } catch (error) {
        if (request === seriesRequest) seriesError = true;
        console.error(error);
    } finally {
        if (request === seriesRequest) renderDetails();
    }
}

function renderDetails() {
    byId("selected-name").textContent = selected;
    byId("selected-group").textContent = groupOf(selected);
    const share = byId("benchmark-link");
    const url = new URL(location.href);
    url.searchParams.set("benchmark", selected);
    share.href = url.href;
    share.hidden = false;

    setCohorts();
    visible = history.commits.filter((run) => !cohort.value || cohortKey(run) === cohort.value);
    if (range.value !== "0") visible = visible.slice(-Number(range.value));

    const latest = visible.findLast((run) => timing(run)?.[view.value] !== undefined);
    byId("latest").hidden = !latest;
    byId("plot").hidden = !latest;
    const empty = byId("chart-empty");
    empty.hidden = Boolean(latest);
    if (seriesError) empty.textContent = "Measurements are unavailable. Reload the page to get the latest history.";
    else if (!series) empty.textContent = "Loading measurements…";
    else if (view.value === "delta" && visible.some((run) => series[run.commit]?.status === "incomparable")) {
        empty.textContent = "No paired changes in this range. Time per iteration includes the absolute timings.";
    }
    else empty.textContent = "No measurements for this benchmark in the selected commits.";
    if (latest) {
        const latestTiming = timing(latest);
        byId("latest-label").textContent = view.value === "delta" ? "Latest paired change" : "Latest timing";
        const value = byId("latest-value");
        value.textContent = formatValue(latestTiming[view.value]);
        value.className = view.value === "delta" ? latestTiming.signal : "";
        const link = byId("latest-commit");
        link.href = `${history.repository}/commit/${latest.commit}`;
        link.textContent = latest.commit.slice(0, 8);
    }

    const note = byId("chart-note");
    note.textContent = view.value === "delta"
        ? "Each point compares a commit with its parent on the same runner. Above zero is slower. "
          + "Library changes appear in the table."
        : "Each point is the commit’s median time per iteration in the selected runner cohort.";
    renderTable();
    draw();
}

function draw() {
    tooltip.hidden = true;
    coordinates = [];
    const width = canvas.clientWidth;
    const height = canvas.clientHeight;
    if (!width || !height) return;
    const pixelRatio = window.devicePixelRatio || 1;
    canvas.width = width * pixelRatio;
    canvas.height = height * pixelRatio;
    chart.scale(pixelRatio, pixelRatio);

    const points = visible.map((run) => timing(run)?.[view.value]);
    const values = points.filter((value) => value !== undefined);
    if (!values.length) return;
    if (view.value === "delta") values.push(0);
    const min = Math.min(...values);
    const max = Math.max(...values);
    const padding = (max - min) * .12 || (Math.abs(max) * .1 || 1);
    const lower = view.value === "delta" ? min - padding : Math.max(0, min - padding);
    const upper = max + padding;
    const left = 78;
    const right = width - 26;
    const top = 14;
    const bottom = height - 33;
    const x = (index) => points.length === 1 ? (left + right) / 2 : left + index / (points.length - 1) * (right - left);
    const y = (value) => bottom - (value - lower) / (upper - lower) * (bottom - top);

    chart.font = "11px ui-monospace, monospace";
    chart.fillStyle = "#a7b3c2";
    chart.textAlign = "right";
    chart.textBaseline = "middle";
    for (let tick = 0; tick <= 4; ++tick) {
        const value = lower + (upper - lower) * tick / 4;
        const heightAtValue = y(value);
        chart.fillText(formatValue(value), left - 8, heightAtValue);
        chart.strokeStyle = "#394451";
        chart.beginPath();
        chart.moveTo(left, heightAtValue);
        chart.lineTo(right, heightAtValue);
        chart.stroke();
    }
    if (view.value === "delta") {
        chart.strokeStyle = "#778699";
        chart.setLineDash([5, 5]);
        chart.beginPath();
        chart.moveTo(left, y(0));
        chart.lineTo(right, y(0));
        chart.stroke();
        chart.setLineDash([]);
    }

    const intervals = Math.max(1, Math.min(points.length - 1, Math.floor((right - left) / 84)));
    const indexes = new Set(Array.from({ length: intervals + 1 }, (_, step) =>
        Math.round(step * (points.length - 1) / intervals)));
    chart.textAlign = "center";
    for (const index of indexes) chart.fillText(visible[index].commit.slice(0, 7), x(index), bottom + 16);

    chart.strokeStyle = "#76ddca";
    chart.lineWidth = 2;
    chart.beginPath();
    let connected = false;
    points.forEach((value, index) => {
        if (value === undefined) {
            connected = false;
            return;
        }
        const point = { index, value, x: x(index), y: y(value) };
        if (connected) chart.lineTo(point.x, point.y);
        else chart.moveTo(point.x, point.y);
        connected = true;
        coordinates.push(point);
    });
    chart.stroke();
    for (const point of coordinates) {
        const signal = timing(visible[point.index]).signal;
        chart.fillStyle = view.value === "delta" && signal === "slower" ? "#ffa58f" : "#76ddca";
        chart.beginPath();
        chart.arc(point.x, point.y, coordinates.length < 60 ? 3.5 : 2, 0, Math.PI * 2);
        chart.fill();
    }
}

canvas.addEventListener("pointermove", (event) => {
    const point = coordinates.reduce((best, entry) =>
        Math.abs(entry.x - event.offsetX) < Math.abs((best?.x ?? Infinity) - event.offsetX) ? entry : best, null);
    tooltip.hidden = !point || Math.abs(point.x - event.offsetX) > 24;
    if (tooltip.hidden) return;
    const run = visible[point.index];
    tooltip.textContent = `${run.commit.slice(0, 8)} · ${date.format(new Date(run.commit_time))} · ${formatValue(point.value)}`;
    tooltip.style.left = `${Math.max(0, Math.min(point.x - 55, canvas.clientWidth - tooltip.offsetWidth))}px`;
});
canvas.addEventListener("pointerleave", () => { tooltip.hidden = true; });
new ResizeObserver(draw).observe(byId("plot"));

async function load() {
    const response = await fetch("history.json", { cache: "no-cache" });
    if (!response.ok) throw new Error(`History returned HTTP ${response.status}`);
    history = await response.json();
    if (history.schema !== 1) throw new Error("Unsupported benchmark history format");

    names = Object.keys(history.benchmarks).sort((a, b) => groupOf(a).localeCompare(groupOf(b)) || a.localeCompare(b));
    const status = byId("status");
    if (!names.length) {
        status.textContent = "No benchmark runs have been published yet.";
        return;
    }
    const repository = byId("repository");
    repository.href = history.repository;
    repository.hidden = false;
    for (const name of new Set(names.map(groupOf))) group.add(option(name));
    status.hidden = true;
    byId("explorer").hidden = false;
    search.addEventListener("input", () => showBenchmarks());
    group.addEventListener("change", () => showBenchmarks());
    sort.addEventListener("change", () => showBenchmarks());
    for (const control of [view, metric, cohort, range]) control.addEventListener("change", renderDetails);
    const requested = new URLSearchParams(location.search).get("benchmark");
    selectBenchmark(names.includes(requested) ? requested : undefined);
    if (selected) details.closest("tr").previousElementSibling.scrollIntoView({ block: "nearest" });
}

load().catch((error) => {
    byId("status").textContent = "Benchmark history is unavailable.";
    console.error(error);
});
