// Shared building blocks: creating elements, talking to nexusd, formatting, tables, charts.

// ------------------------------------------------------------------- elements
// h("button", {class: "main", onclick: f}, "Start"). Text always goes in as text, never
// as HTML, so a process with a hostile name cannot inject anything into the page.
export function h(tag, props = {}, ...children) {
  return fill(document.createElement(tag), props, children);
}
export function s(tag, props = {}, ...children) {
  return fill(document.createElementNS("http://www.w3.org/2000/svg", tag), props, children);
}
function fill(element, props, children) {
  for (const [key, value] of Object.entries(props)) {
    if (value === undefined || value === null || value === false) continue;
    if (key.startsWith("on")) element.addEventListener(key.slice(2), value);
    else if (key === "style") for (const [k, v] of Object.entries(value)) element.style.setProperty(k, v);
    else if (key === "value" || key === "checked" || key === "disabled") element[key] = value;
    else element.setAttribute(key, value === true ? "" : value);
  }
  element.append(...children.flat(Infinity).filter((c) => c !== null && c !== undefined && c !== false));
  return element;
}
export function setText(element, text) {
  if (element.textContent !== String(text)) element.textContent = text;
}

// ------------------------------------------------------------------ the daemon
const fromLink = location.hash.match(/^#([0-9a-f]{32})$/);
if (fromLink) {
  try { sessionStorage.setItem("token", fromLink[1]); } catch { /* storage is blocked: the token lasts until a reload */ }
  history.replaceState(null, "", location.pathname);
}
let token = fromLink?.[1];
try { token ??= sessionStorage.getItem("token"); } catch { /* see above */ }
export const hasToken = () => Boolean(token);

export async function api(cmd, request = {}) {
  let response;
  try {
    response = await fetch("/api", { method: "POST", headers: { "X-Nexus-Token": token ?? "" }, body: JSON.stringify({ cmd, ...request }) });
  } catch {
    throw new Error("nexusd does not answer. Is it still running?");
  }
  if (response.status === 401) {
    try { sessionStorage.removeItem("token"); } catch { /* nothing to remove */ }
    throw new Error("This address has expired. Run 'nexus dashboard' to get the current one.");
  }
  const result = await response.json();
  if (!result.ok) throw new Error(result.error);
  return result;
}

// Runs an action behind a button and reports how it went.
export async function act(cmd, request, done) {
  try {
    const result = await api(cmd, request);
    if (done) toast(done);
    return result;
  } catch (error) {
    toast(error.message, true);
    return null;
  }
}

export function toast(text, bad = false) {
  const item = h("div", { class: bad ? "toast bad" : "toast" }, text);
  document.getElementById("toasts").append(item);
  setTimeout(() => item.remove(), bad ? 8000 : 3500);
}

// Live updates. `log` selects the service whose output is sent along.
let source;
export function openStream(handlers, log = "") {
  source?.close();
  source = new EventSource(`/api/stream?token=${token}&log=${encodeURIComponent(log)}`);
  for (const type of ["live", "event", "output"]) source.addEventListener(type, (e) => handlers[type]?.(JSON.parse(e.data)));
  source.onopen = () => handlers.connected(true);
  source.onerror = () => handlers.connected(false);  // the browser reconnects by itself
}

// ------------------------------------------------------------------ formatting
export function bytes(n) {
  let unit = 0;
  while (n >= 1024 && unit < 4) { n /= 1024; unit++; }
  return `${n >= 100 || unit === 0 ? Math.round(n) : n.toFixed(1)} ${["B", "KB", "MB", "GB", "TB"][unit]}`;
}
export const percent = (n) => `${n >= 10 || n === 0 ? Math.round(n) : n.toFixed(1)}%`;
export const ms = (n) => `${+n.toFixed(n < 100 ? 2 : 0)}`;
export function duration(milliseconds) {
  const t = Math.max(0, Math.floor(milliseconds / 1000));
  if (t < 60) return `${t} s`;
  if (t < 3600) return `${Math.floor(t / 60)} min ${t % 60} s`;
  if (t < 86400) return `${Math.floor(t / 3600)} h ${Math.floor(t / 60) % 60} min`;
  return `${Math.floor(t / 86400)} d ${Math.floor(t / 3600) % 24} h`;
}
export const clock = (time) => new Date(time).toLocaleTimeString([], { hour12: false });
export const color = (i) => `var(--c${Math.min(i, 8)})`;  // the ninth and later share one grey, and rely on their labels
export const plural = (n, word) => `${n} ${word}${n === 1 ? "" : "s"}`;

// -------------------------------------------------------------------- controls
export const button = (text, onclick, kind = "") => h("button", { type: "button", class: kind, onclick }, text);
export function field(label, input) { return h("label", { class: "field" }, h("span", {}, label), input); }
export function check(label, checked, onchange) {
  return h("label", { class: "check" }, h("input", { type: "checkbox", checked, onchange: (e) => onchange?.(e.target.checked) }), label);
}
export function number(value, onchange, { min = 0, max = 100000, step = 1, ...rest } = {}) {
  return h("input", { type: "number", value, min, max, step, style: max > 99999 && value > 9999 ? { width: "7.5rem" } : {}, ...rest, oninput: (e) => onchange?.(e.target.valueAsNumber || 0) });
}
export function select(options, value, onchange) {
  return h("select", { onchange: (e) => onchange(e.target.value) },
    options.map(([v, text]) => h("option", { value: v, selected: v === value }, text)));
}
export function tabs(names, show) {
  const bar = h("div", { class: "tabs", role: "tablist" });
  const body = h("div", { class: "spaced" });
  const open = (i) => {
    [...bar.children].forEach((b, n) => b.setAttribute("aria-selected", n === i));
    body.replaceChildren(...[show[i]()].flat());
  };
  names.forEach((name, i) => bar.append(h("button", { type: "button", role: "tab", onclick: () => open(i) }, name)));
  open(0);
  return [bar, body];
}
export function debounce(f, wait = 200) {
  let timer;
  return (...args) => { clearTimeout(timer); timer = setTimeout(() => f(...args), wait); };
}
export function meter(value, warnAt = 80, badAt = 95) {
  const level = value >= badAt ? " bad" : value >= warnAt ? " warning" : "";
  return h("div", { class: `meter${level}` }, h("i", { style: { width: `${Math.min(value, 100)}%` } }));
}
export function ask(title, text, choices) {
  const dialog = h("dialog", {}, h("h2", {}, title), h("p", {}, text),
    h("div", { class: "row" }, button("Cancel", () => dialog.close()),
      choices.map(([label, action, kind]) => button(label, () => { dialog.close(); action(); }, kind))));
  showDialog(dialog);
}
export function showDialog(dialog) {
  dialog.addEventListener("close", () => dialog.remove());
  document.body.append(dialog);
  dialog.showModal();
}

const kStateLook = {
  running: "good", finished: "", stopped: "", starting: "busy", stopping: "busy",
  waiting: "warning", backoff: "warning", paused: "warning", failed: "bad", suspended: "warning", zombie: "bad",
};
export const stateText = { backoff: "restarting soon" };
export const state = (name) => h("span", { class: `state ${kStateLook[name] ?? ""}` }, stateText[name] ?? name);

// --------------------------------------------------------------------- tooltip
const tip = document.getElementById("tip");
export function showTip(event, text) {
  if (tip.hidden || tip.textContent !== text) { tip.textContent = text; tip.hidden = false; }
  const { width, height } = tip.getBoundingClientRect();
  tip.style.left = `${Math.min(event.clientX + 14, innerWidth - width - 8)}px`;
  tip.style.top = `${event.clientY + 18 + height > innerHeight ? event.clientY - height - 12 : event.clientY + 18}px`;
}
export function hideTip() { tip.hidden = true; }
// Hover text for an element. It is also its label for screen readers.
export function withTip(element, text) {
  element.setAttribute("aria-label", text.replaceAll("\n", ", "));
  element.addEventListener("pointermove", (e) => showTip(e, text));
  element.addEventListener("pointerleave", hideTip);
  return element;
}

// ----------------------------------------------------------------------- table
// A table that is updated in place. Rows are matched by key and only cells that changed
// are touched, so a live update never swallows a click, the focus or a text selection.
//
// columns: [{title, cell: row => string | Node, sort?: row => value, number?, grow?, same?}]
// `same(row)` gives a string for cells made of nodes; they are rebuilt when it changes.
export function liveTable({ columns, key, pick, order, rowStyle }) {
  const body = h("tbody");
  const head = h("thead", { class: pick ? "pick" : undefined });
  const rows = new Map();
  let sortBy = order?.column ?? -1, descending = order?.descending ?? false, data = [], picked = null;

  const headings = columns.map((c, i) => {
    const th = h("th", { scope: "col", class: c.number ? "num" : undefined });
    th.append(c.sort ? button(c.title, () => {
      descending = sortBy === i ? !descending : Boolean(c.number);
      sortBy = i;
      update(data);
    }) : c.title);
    return th;
  });
  head.append(h("tr", {}, headings));

  function update(next) {
    data = next;
    headings.forEach((th, i) => i === sortBy ? th.setAttribute("aria-sort", descending ? "descending" : "ascending") : th.removeAttribute("aria-sort"));
    let list = data;
    if (sortBy >= 0) {
      const value = columns[sortBy].sort;
      list = [...data].sort((a, b) => {
        const x = value(a), y = value(b);
        const result = typeof x === "string" ? x.localeCompare(y) : x - y;
        return (descending ? -result : result) || (key(a) > key(b) ? 1 : -1);
      });
    }
    const seen = new Set();
    list.forEach((item, position) => {
      const id = key(item);
      seen.add(id);
      let row = rows.get(id);
      if (!row) {
        const cells = columns.map((c) => h("td", { class: [c.number && "num", c.grow && "grow"].filter(Boolean).join(" ") || undefined }));
        row = { cells, last: [], tr: h("tr", { class: pick ? "pick" : undefined }, cells) };
        if (pick) {
          row.tr.tabIndex = 0;
          const choose = () => { picked = id; mark(); pick(row.item); };
          row.tr.addEventListener("click", (e) => { if (!e.target.closest("button, input, select, a")) choose(); });
          row.tr.addEventListener("keydown", (e) => { if (e.target === row.tr && e.key === "Enter") choose(); });
        }
        rows.set(id, row);
      }
      row.item = item;
      rowStyle?.(row.tr, item);
      columns.forEach((c, i) => {
        const content = c.same ? c.same(item) : c.cell(item);
        if (row.last[i] === content) return;
        row.last[i] = content;
        row.cells[i].replaceChildren(c.same ? c.cell(item) : content);
        if (c.grow) row.cells[i].title = content;
      });
      if (body.children[position] !== row.tr) body.insertBefore(row.tr, body.children[position] ?? null);
    });
    for (const [id, row] of rows) if (!seen.has(id)) { row.tr.remove(); rows.delete(id); }
    mark();
  }
  function mark() { for (const [id, row] of rows) row.tr.classList.toggle("picked", id === picked); }
  return { element: h("table", {}, head, body), update, choose(id) { picked = id; mark(); } };
}

// ---------------------------------------------------------------------- charts
// Calls draw(width) now and whenever the element changes its width.
export function sized(className, draw, label) {
  const box = h("div", { class: className, role: label ? "img" : undefined, "aria-label": label });
  let width = 0;
  const observer = new ResizeObserver(([entry]) => {
    const next = Math.floor(entry.contentRect.width);
    if (next > 0 && next !== width) { width = next; box.replaceChildren(draw(width)); }
  });
  observer.observe(box);
  box.redraw = () => { if (width) box.replaceChildren(draw(width)); };
  return box;
}

// Coloured blocks along an axis: [{start, end, color, text?, tip?, inset?, empty?}]
export function blocks(list, end, { height = 26, className = "gantt", marker, label } = {}) {
  return sized(className, (width) => {
    const svg = s("svg", { viewBox: `0 0 ${width} ${height}` });
    const x = (t) => t / end * width;
    for (const b of list) {
      const from = x(b.start), full = x(b.end) - from;
      // A thin gap between neighbours, unless the block is too narrow to afford it.
      const w = Math.max(full > 5 ? full - 2 : full, 0.75);
      const rect = s("rect", { x: from, y: b.inset ?? 1, width: w, height: height - 2 * (b.inset ?? 1), rx: w > 6 ? 2 : 0, fill: b.color });
      svg.append(b.tip ? withTip(rect, b.tip) : rect);
      if (b.text && height >= 20 && w > b.text.length * 8 + 6) svg.append(s("text", { class: b.empty ? "on empty" : "on", x: from + w / 2, y: height / 2 + 4, "text-anchor": "middle", "pointer-events": "none" }, b.text));
    }
    if (marker !== undefined) svg.append(s("line", { x1: x(marker), x2: x(marker), y1: 0, y2: height, stroke: "var(--bad)", "stroke-width": 2 }));
    return svg;
  }, label);
}

export function niceStep(max, count = 5) {
  const rough = max / count, power = 10 ** Math.floor(Math.log10(rough || 1));
  return [1, 2, 5, 10].map((m) => m * power).find((v) => v >= rough);
}
export function timeAxis(end, unit = "ms") {
  return sized("", (width) => {
    const svg = s("svg", { viewBox: `0 0 ${width} 18`, width, height: 18, "aria-hidden": true });
    const step = niceStep(end, Math.max(2, Math.min(8, Math.floor(width / 70))));
    for (let t = 0; t <= end * 1.0001; t += step) {
      const at = t / end * width;
      svg.append(s("text", { x: at, y: 13, "text-anchor": t === 0 ? "start" : at > width - 24 ? "end" : "middle" }, `${+t.toFixed(3)}${t === 0 ? ` ${unit}` : ""}`));
    }
    return svg;
  });
}
export function legend(items) {
  return h("div", { class: "legend" }, items.map(([name, fill]) => h("span", {}, h("i", { style: { background: fill } }), name)));
}

// Rows of threads or processes over time, each with a name in front.
export function lanes(rows, end, { unit = "ms", marker } = {}) {
  return h("div", { class: "lanes" }, rows.map((r) => [
    h("div", { class: "name" }, r.name),
    h("div", { class: "track" }, blocks(r.blocks, end, { height: 30, className: "", marker })),
    h("div", { class: "now num" }, r.value ?? ""),
  ]), h("span"), timeAxis(end, unit), h("span"));
}

// Lines over a numeric axis: series [{name, color, points: [[x, y]]}]
export function lineChart(series, { height = 220, xLabel, yLabel, step = false, xs }) {
  return sized("", (width) => {
    const pad = { left: 36, right: 78, top: 12, bottom: 34 };
    const all = series.flatMap((l) => l.points), maxX = Math.max(...all.map((p) => p[0])), minX = Math.min(...all.map((p) => p[0]));
    const yStep = Math.max(1, niceStep(Math.max(...all.map((p) => p[1]), 1), 4)), maxY = Math.ceil(Math.max(...all.map((p) => p[1]), 1) / yStep) * yStep;
    const x = (v) => pad.left + (v - minX) / (maxX - minX || 1) * (width - pad.left - pad.right), y = (v) => height - pad.bottom - v / maxY * (height - pad.top - pad.bottom);
    const svg = s("svg", { viewBox: `0 0 ${width} ${height}`, height, width });
    for (let v = 0; v <= maxY; v += yStep) svg.append(s("line", { x1: pad.left, x2: width - pad.right, y1: y(v), y2: y(v), stroke: "var(--line)" }), s("text", { x: pad.left - 8, y: y(v) + 4, "text-anchor": "end" }, v));
    const xStep = niceStep(maxX - minX || 1, 6);
    const ticks = xs ?? Array.from({ length: Math.floor((maxX - minX) / xStep) + 1 }, (_, i) => minX + i * xStep);
    for (const v of ticks) svg.append(s("text", { x: x(v), y: height - pad.bottom + 17, "text-anchor": "middle" }, Math.round(v)));
    svg.append(s("text", { x: (pad.left + width - pad.right) / 2, y: height - 3, "text-anchor": "middle" }, xLabel));
    const ends = series.map((l) => y(l.points.at(-1)[1]));
    for (const [i, line] of series.entries()) {
      const path = line.points.map(([px, py], i) => `${i ? step ? `H${x(px)}V` : `L${x(px)},` : `M${x(px)},`}${y(py)}`).join("");
      svg.append(s("path", { d: path, fill: "none", stroke: line.color, "stroke-width": 2, "stroke-linejoin": "round" }));
      if (!step) for (const [px, py] of line.points) svg.append(withTip(s("circle", { cx: x(px), cy: y(py), r: 4.5, fill: line.color, stroke: "var(--panel)", "stroke-width": 2 }), `${line.name}\n${px} ${xLabel}: ${py} ${yLabel}`));
      const last = line.points.at(-1);
      // Name the line at its end, unless several end in the same place. The legend remains.
      if (line.name && !ends.some((e, n) => n !== i && Math.abs(e - ends[i]) < 15))
        svg.append(s("text", { class: "strong", x: x(last[0]) + 10, y: ends[i] + 4 }, line.name));
    }
    return svg;
  });
}

// A directed graph drawn on a circle. nodes: [{id, kind: "process" | "resource", note?}],
// edges: [{from, to, hot?}]
export function graph(nodes, edges) {
  const size = 420, middle = size / 2, radius = nodes.length > 2 ? 158 : 90;
  const at = new Map(nodes.map((n, i) => {
    const angle = -Math.PI / 2 + i * 2 * Math.PI / nodes.length;
    return [n.id, [middle + radius * Math.cos(angle), middle + radius * Math.sin(angle)]];
  }));
  const svg = s("svg", { viewBox: `0 0 ${size} ${size}`, role: "img", "aria-label": edges.map((e) => `${e.from} to ${e.to}`).join(", ") || "no edges" });
  const arrow = (id, fill) => s("marker", { id, viewBox: "0 0 8 8", refX: 7, refY: 4, markerWidth: 7, markerHeight: 7, orient: "auto" }, s("path", { d: "M0,0L8,4L0,8Z", fill }));
  svg.append(s("defs", {}, arrow("arrow", "var(--soft)"), arrow("arrow-hot", "var(--bad)")));
  for (const e of edges) {
    const [x1, y1] = at.get(e.from), [x2, y2] = at.get(e.to), length = Math.hypot(x2 - x1, y2 - y1) || 1;
    const ux = (x2 - x1) / length, uy = (y2 - y1) / length, gap = 27;
    svg.append(withTip(s("line", { x1: x1 + ux * gap, y1: y1 + uy * gap, x2: x2 - ux * gap, y2: y2 - uy * gap, stroke: e.hot ? "var(--bad)" : "var(--soft)", "stroke-width": e.hot ? 3 : 2, "stroke-dasharray": e.dashed ? "6 4" : undefined, "marker-end": `url(#${e.hot ? "arrow-hot" : "arrow"})` }), e.tip ?? `${e.from} to ${e.to}`));
  }
  for (const n of nodes) {
    const [x, y] = at.get(n.id);
    svg.append(n.kind === "process" ? s("circle", { cx: x, cy: y, r: 23, fill: "var(--raised)", stroke: "var(--sky)", "stroke-width": 2 })
      : s("rect", { x: x - 21, y: y - 21, width: 42, height: 42, rx: 3, fill: "var(--raised)", stroke: "var(--c3)", "stroke-width": 2 }));
    svg.append(s("text", { class: "strong", x, y: y + (n.note ? 0 : 4), "text-anchor": "middle" }, n.id));
    if (n.note) svg.append(s("text", { x, y: y + 13, "text-anchor": "middle", style: { "font-size": "10px" } }, n.note));
  }
  return h("div", { class: "graph" }, svg);
}

export function heading(title, text, ...actions) {
  return h("div", { class: "head" }, h("div", {}, h("h1", {}, title), text ? h("p", {}, text) : null), actions.length ? h("div", { class: "row" }, actions) : null);
}
export function panel(title, ...children) { return h("section", { class: "panel" }, title ? h("h2", {}, title) : null, children); }
export function facts(pairs, wide = false) {
  return h("dl", { class: wide ? "facts pairs" : "facts" }, pairs.filter(([, v]) => v !== undefined && v !== "").flatMap(([k, v]) => [h("dt", {}, k), h("dd", {}, v)]));
}
