"use strict";

const SECONDS_SHOWN = 120;
const ROWS_SHOWN = 10;

const $ = (id) => document.getElementById(id);
const say = (id, text) => { $(id).textContent = text; };

// ---- Numbers as text

const whole = new Intl.NumberFormat("en");
const compact = new Intl.NumberFormat("en", { notation: "compact", maximumSignificantDigits: 3 });
const number = (n) => (n < 10000 ? whole.format(Math.round(n)) : compact.format(n));
const plural = (n, one, many = `${one}s`) => `${number(n)} ${n === 1 ? one : many}`;

function bytes(n) {
  const units = ["B", "KB", "MB", "GB", "TB"];
  let unit = 0;
  for (; n >= 1024 && unit < units.length - 1; ++unit) n /= 1024;
  return `${Number(n.toFixed(n >= 100 ? 0 : 1))} ${units[unit]}`;
}

function duration(seconds) {
  const parts = [[86400, "d"], [3600, "h"], [60, "min"], [1, "s"]];
  const first = Math.max(parts.findIndex(([size]) => seconds >= size), 0);
  const text = [];
  for (const [size, name] of parts.slice(first, first + 2)) {
    text.push(`${Math.floor(seconds / size)} ${name}`);
    seconds %= size;
  }
  return text.join(" ");
}

function micros(n) {
  if (n < 1000) return `${n < 10 ? n.toFixed(1) : Math.round(n)} µs`;
  return n < 1e6 ? `${(n / 1000).toFixed(1)} ms` : `${(n / 1e6).toFixed(1)} s`;
}

// ---- A line over the last two minutes

const SVG = "http://www.w3.org/2000/svg";

function svg(parent, name, attributes, text) {
  const element = parent.appendChild(document.createElementNS(SVG, name));
  for (const [key, value] of Object.entries(attributes)) element.setAttribute(key, value);
  if (text !== undefined) element.textContent = text;
  return element;
}

class Chart {
  // steps: what an axis may count in, such as 1, 2, 5 or 10 of a power of ten.
  constructor(box, { label, format, base = 10, steps = [1, 2, 5, 10], least = 10 }) {
    Object.assign(this, { box, label, format, base, steps, least });
    this.points = [];
    this.selected = null;  // index into points while the pointer is over the chart
    this.root = svg(box, "svg", { tabindex: 0, role: "img" });
    this.tip = box.appendChild(document.createElement("div"));
    this.tip.className = "tip";
    this.tip.hidden = true;
    this.root.addEventListener("pointermove", (event) => this.pick(event.clientX));
    this.root.addEventListener("pointerleave", () => this.select(null));
    this.root.addEventListener("blur", () => this.select(null));
    this.root.addEventListener("keydown", (event) => this.step(event));
    new ResizeObserver(() => this.draw()).observe(box);
  }

  add(time, value) {
    this.points.push({ time, value });
    const old = this.points.findIndex((p) => p.time >= time - SECONDS_SHOWN * 1000);
    this.points.splice(0, old);
    if (this.selected !== null) this.selected = Math.max(this.selected - old, 0);
    this.draw();
  }

  clear() {
    this.points = [];
    this.selected = null;
  }

  top() {
    const highest = Math.max(this.least, ...this.points.map((p) => p.value));
    const power = this.base ** Math.floor(Math.log(highest / 2) / Math.log(this.base));
    return 2 * power * this.steps.find((s) => 2 * power * s >= highest);
  }

  draw() {
    const width = this.box.clientWidth;
    const height = this.box.clientHeight;
    if (this.points.length === 0 || width === 0) return;
    const area = { left: 0, right: width - 58, top: 8, bottom: height - 22 };
    const now = this.points[this.points.length - 1].time;
    const top = this.top();
    this.x = (time) => area.right - ((now - time) / (SECONDS_SHOWN * 1000)) * (area.right - area.left);
    const y = (value) => area.bottom - (value / top) * (area.bottom - area.top);

    this.root.replaceChildren();
    this.root.setAttribute("viewBox", `0 0 ${width} ${height}`);
    this.root.setAttribute("aria-label", `${this.label}, now ${this.format(this.points[this.points.length - 1].value)}`);
    for (const value of [0, top / 2, top]) {
      svg(this.root, "line", { class: "grid", x1: area.left, x2: area.right, y1: y(value), y2: y(value) });
      svg(this.root, "text", { class: "axis", x: area.right + 8, y: y(value) + 4 }, this.format(value));
    }
    const ago = [[SECONDS_SHOWN, "2 min ago", "start"], [SECONDS_SHOWN / 2, "1 min ago", "middle"], [0, "now", "end"]];
    for (const [seconds, text, anchor] of ago) {
      svg(this.root, "text", { class: "axis", x: this.x(now - seconds * 1000), y: height - 4, "text-anchor": anchor }, text);
    }

    // While the page was in the background nothing was measured. That is a gap,
    // not a straight line.
    const runs = [];
    this.points.forEach((p, i) => {
      if (i === 0 || p.time - this.points[i - 1].time > 5000) runs.push([]);
      runs[runs.length - 1].push(p);
    });
    for (const run of runs) {
      const path = run.map((p, i) => `${i ? "L" : "M"}${this.x(p.time).toFixed(1)} ${y(p.value).toFixed(1)}`).join("");
      const [from, to] = [this.x(run[0].time), this.x(run[run.length - 1].time)];
      svg(this.root, "path", { class: "area", d: `${path}L${to} ${area.bottom}L${from} ${area.bottom}Z` });
      svg(this.root, "path", { class: "line", d: path });
    }

    const chosen = this.selected === null ? undefined : this.points[this.selected];
    const marked = chosen ?? this.points[this.points.length - 1];
    if (chosen) {
      svg(this.root, "line", { class: "cross", x1: this.x(chosen.time), x2: this.x(chosen.time), y1: area.top, y2: area.bottom });
      const value = document.createElement("strong");
      value.textContent = this.format(chosen.value);
      const seconds = Math.round((now - chosen.time) / 1000);
      this.tip.replaceChildren(value, seconds === 0 ? "  now" : `  ${seconds} s ago`);
      this.tip.hidden = false;
      const left = this.x(chosen.time) + 12;
      this.tip.style.left = `${left + this.tip.offsetWidth > area.right ? left - 24 - this.tip.offsetWidth : left}px`;
    }
    this.tip.hidden = !chosen;
    svg(this.root, "circle", { class: "dot", cx: this.x(marked.time), cy: y(marked.value), r: 5 });
  }

  select(index) {
    this.selected = index;
    this.draw();
  }

  pick(clientX) {
    if (this.points.length === 0) return;
    const at = clientX - this.root.getBoundingClientRect().left;
    const distance = (i) => Math.abs(this.x(this.points[i].time) - at);
    this.select(this.points.reduce((best, _, i) => (distance(i) < distance(best) ? i : best), 0));
  }

  step(event) {
    const move = { ArrowLeft: -1, ArrowRight: 1 }[event.key];
    if (!move) return;
    event.preventDefault();
    const last = this.points.length - 1;
    this.select(Math.min(Math.max((this.selected ?? last) + move, 0), last));
  }
}

const rateChart = new Chart($("rate-chart"), { label: "Commands per second", format: number });
const memoryChart = new Chart($("memory-chart"), {
  label: "Memory", format: bytes, base: 2, steps: [1, 1.5, 2], least: 1024,
});

// ---- The page

let before = null;  // the previous answer
let showAll = false;
const place = location.port ? `${location.hostname}:${location.port}` : location.host;
const cli = `redis-cli${location.port === "6379" ? "" : ` -p ${location.port || 80}`}`;

function showCommands(status, seconds) {
  const earlier = new Map((before?.commands ?? []).map((c) => [c.name, c.calls]));
  const all = status.commands.sort((a, b) => b.calls - a.calls || a.name.localeCompare(b.name));
  $("commands").hidden = all.length === 0;
  $("no-commands").hidden = all.length > 0;
  $("more").hidden = all.length <= ROWS_SHOWN;
  say("more", showAll ? "Show fewer" : `Show all ${all.length}`);
  const rows = (showAll ? all : all.slice(0, ROWS_SHOWN)).map((command) => {
    const row = document.createElement("tr");
    const rate = seconds ? (command.calls - (earlier.get(command.name) ?? 0)) / seconds : 0;
    row.insertCell().textContent = command.name.toUpperCase();
    const bar = row.insertCell();
    bar.className = "bar";
    bar.appendChild(document.createElement("div")).style.width = `${(100 * command.calls) / all[0].calls}%`;
    row.insertCell().textContent = number(command.calls);
    row.insertCell().textContent = rate > 0 ? number(Math.max(rate, 1)) : "–";
    row.insertCell().textContent = micros(command.micros / command.calls);
    return row;
  });
  $("commands").tBodies[0].replaceChildren(...rows);
}

function withCode(id, text, code) {
  const element = document.createElement("code");
  element.textContent = code;
  $(id).replaceChildren(text, element);
}

function showDisk(log) {
  if (!log) {
    say("disk", "Nothing is written to disk");
    withCode("disk-note", "The data is gone after a restart. To keep it, start with ", "--appendonly yes");
    return;
  }
  say("disk", log.healthy ? `${bytes(log.size)} log of all changes` : "Cannot write to the log. Changes are refused");
  say("disk-note", log.rewriting ? "Being rewritten to its shortest form"
    : log.rewrites ? `Rewritten to its shortest form ${plural(log.rewrites, "time")}` : "");
}

function showReplication(primary, replicas) {
  if (primary) {
    say("copies", `Copy of ${primary.address}`);
    say("copies-note", primary.connected ? "Up to date. Changes have to be made there."
      : primary.copying ? "Copying the dataset" : "Not connected, trying again every second. The data may be old.");
  } else {
    say("copies", replicas.length ? plural(replicas.length, "replica") : "No replicas");
    if (replicas.length) say("copies-note", "");
    else withCode("copies-note", "To add a copy of this server, start another one with ", `--replicaof ${place.replace(":", " ")}`);
  }
  $("replicas").replaceChildren(...replicas.map((replica) => {
    const item = document.createElement("li");
    item.appendChild(document.createElement("span")).textContent = replica.address;
    item.appendChild(document.createElement("span")).textContent =
      !replica.following ? "copying the dataset" : replica.behind ? `${bytes(replica.behind)} behind` : "up to date";
    return item;
  }));
}

function show(status) {
  if (before && status.startedAt !== before.startedAt) {  // restarted
    before = null;
    rateChart.clear();
    memoryChart.clear();
  }
  const seconds = before ? (status.now - before.now) / 1000 : 0;
  if (seconds > 0) {
    const rate = (status.calls - before.calls) / seconds;
    if (rate >= 0) rateChart.add(status.now, rate);
    say("rate", number(Math.max(rate, 0)));
    document.title = `${number(Math.max(rate, 0))}/s · mini-redis`;
  } else {
    say("rate", "–");
  }
  memoryChart.add(status.now, status.memory);

  const uptime = Math.max(Math.floor((status.now - status.startedAt) / 1000), 0);
  say("about", `${place} · version ${status.version} · running for ${duration(uptime)}`);
  say("keys", number(status.keys));
  say("keys-note", `${status.expiring ? number(status.expiring) : "none"} with a time limit`);
  say("clients", number(status.clients));
  say("clients-note", status.blocked ? `${number(status.blocked)} waiting for a list` : "none waiting");
  const reads = status.hits + status.misses;
  say("hits", reads ? `${((100 * status.hits) / reads).toFixed(reads < 1000 ? 0 : 1)}%` : "–");
  say("hits-note", reads ? `${plural(reads, "read")}` : "no reads yet");
  say("removed", number(status.expired + status.evicted));
  say("removed-note", `${number(status.expired)} expired${status.evicted ? `, ${number(status.evicted)} evicted` : ""}`);
  say("memory", bytes(status.memory));
  say("memory-note", status.maxMemory ? `limit ${bytes(status.maxMemory)}` : "no limit");
  showDisk(status.log);
  showReplication(status.primary, status.replicas ?? []);
  showCommands(status, seconds);
  before = status;
}

function setState(state, text) {
  $("state").dataset.state = state;
  if ($("state").textContent !== text) say("state", text);
  document.querySelector("main").classList.toggle("stale", state === "lost");
}

async function refresh() {
  try {
    const answer = await fetch("/status.json", { signal: AbortSignal.timeout(3000) });
    if (!answer.ok) throw new Error((await answer.text()).trim());
    const status = await answer.json();
    document.querySelector("main").hidden = false;
    show(status);
    setState("live", "Live");
  } catch (error) {
    const known = error.name === "TypeError" || error.name === "TimeoutError" || error.name === "AbortError";
    setState("lost", known ? "The server does not answer" : error.message);
  }
  setTimeout(refresh, 1000);
}

$("more").addEventListener("click", () => {
  showAll = !showAll;
  if (before) showCommands(before, 0);
});
say("example", `${cli} set greeting hello\n${cli} get greeting`);
refresh();
