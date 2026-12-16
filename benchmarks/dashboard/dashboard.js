"use strict";

const byId = (id) => document.getElementById(id);
const search = byId("search");
const group = byId("group");
const view = byId("view");
const metric = byId("metric");
const cohort = byId("cohort");
const range = byId("range");
const canvas = byId("chart");
const chart = canvas.getContext("2d");
const tooltip = byId("tooltip");
const parameters = new URLSearchParams(location.search);
const number = new Intl.NumberFormat(undefined, { maximumSignificantDigits: 4 });
const date = new Intl.DateTimeFormat(undefined, { dateStyle: "medium", timeZone: "UTC" });
let history;
let names;
let selected = parameters.get("benchmark");
let series;
let loading;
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

function showBenchmarks(focusSelection = false) {
    const matches = names.filter((name) =>
        (!group.value || groupOf(name) === group.value) && name.toLowerCase().includes(search.value.trim().toLowerCase()));
    const list = byId("benchmarks");
    list.replaceChildren();
    byId("match-count").textContent = `${matches.length} of ${names.length} benchmarks`;
    if (!matches.includes(selected)) selected = matches[0];

    let previousGroup;
    let selectedButton;
    for (const name of matches) {
        const nameGroup = groupOf(name);
        if (previousGroup !== nameGroup) {
            const heading = document.createElement("p");
            heading.className = "group-name";
            heading.textContent = nameGroup;
            list.append(heading);
            previousGroup = nameGroup;
        }
        const button = document.createElement("button");
        button.type = "button";
        button.textContent = name;
        button.setAttribute("aria-pressed", String(name === selected));
        button.addEventListener("click", () => {
            selected = name;
            showBenchmarks(true);
        });
        if (name === selected) selectedButton = button;
        list.append(button);
    }
    if (focusSelection) selectedButton?.focus();
    render();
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

async function loadSeries(name) {
    try {
        const response = await fetch(history.benchmarks[name], { cache: "no-cache" });
        if (!response.ok) throw new Error(`Benchmark data returned HTTP ${response.status}`);
        const result = await response.json();
        if (selected === name) series = result;
    } catch (error) {
        if (selected === name) seriesError = true;
        console.error(error);
    } finally {
        if (selected === name) render();
    }
}

function render() {
    if (loading !== selected) {
        loading = selected;
        series = undefined;
        seriesError = false;
        if (selected) loadSeries(selected);
    }
    byId("selected-name").textContent = selected || "No matching benchmarks";
    byId("selected-group").textContent = selected ? groupOf(selected) : "";
    const share = byId("benchmark-link");
    share.hidden = !selected;
    if (selected) {
        const url = new URL(location.href);
        url.searchParams.set("benchmark", selected);
        share.href = url.href;
    }

    setCohorts();
    visible = selected ? history.commits.filter((run) => !cohort.value || cohortKey(run) === cohort.value) : [];
    if (range.value !== "0") visible = visible.slice(-Number(range.value));

    const latest = visible.findLast((run) => timing(run)?.[view.value] !== undefined);
    byId("latest").hidden = !latest;
    byId("plot").hidden = !latest;
    const empty = byId("chart-empty");
    empty.hidden = Boolean(latest) || !selected;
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
    note.hidden = !selected;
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
    const right = width - 18;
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
    for (const control of [view, metric, cohort, range]) control.addEventListener("change", render);
    showBenchmarks();
}

load().catch((error) => {
    byId("status").textContent = "Benchmark history is unavailable.";
    console.error(error);
});
