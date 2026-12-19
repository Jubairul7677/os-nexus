import { h, s, bytes, clock, duration, heading, meter, panel, percent, plural, setText, showTip, hideTip, state, liveTable } from "./kit.js";
import { runDialog } from "./page-services.js";
import { adviceCard } from "./page-optimizer.js";

const kSpan = 120;  // seconds shown

export default function overview(app) {
  const figures = {};
  const figure = (name, title, extra) => {
    figures[name] = { value: h("div", { class: "value" }, "0"), detail: h("div", { class: "detail" }) };
    return h("div", { class: "figure" }, h("div", {}, title), figures[name].value, extra, figures[name].detail);
  };
  const diskMeter = h("div");
  const cpuLine = spark("cpu"), memoryLine = spark("memory");
  const chart = machineLanes(app);
  const advice = h("div", { class: "spaced" }), events = h("ul", { class: "events" });
  const services = liveTable({
    key: (x) => x.name,
    columns: [
      { title: "Service", cell: (x) => x.name },
      { title: "State", cell: (x) => state(x.state), same: (x) => x.state },
      { title: "CPU", number: true, cell: (x) => (x.pid > 0 ? percent(x.cpu) : "") },
      { title: "Memory", number: true, cell: (x) => (x.pid > 0 && x.pids ? bytes(x.memory) : "") },
    ],
  });
  const serviceBox = h("div");
  const title = heading("Overview", " ", h("button", { type: "button", class: "main", onclick: runDialog }, "Start a program"));
  const line = title.querySelector("p");

  function showEvents() {
    events.replaceChildren(...app.events.slice(-7).reverse().map(eventItem));
  }
  showEvents();

  return {
    element: h("div", { class: "spaced" }, title,
      h("div", { class: "figures" }, figure("cpu", "CPU usage", cpuLine.element), figure("memory", "Memory", memoryLine.element), figure("disk", "Disk usage", diskMeter), figure("processes", "Processes")),
      panel("Who used the CPU in the last two minutes", chart.element),
      h("div", { class: "columns" }, panel("Services", serviceBox), panel("Worth a look", advice), panel("Latest events", events))),
    live(message) {
      const y = message.system;
      setText(line, `${y.host}, Linux ${y.kernel}, running for ${duration(y.uptime * 1000)}`);
      setText(figures.cpu.value, percent(y.cpu));
      setText(figures.cpu.detail, `${plural(y.cpus, "CPU")}, ${y.load.toFixed(1)} tasks waiting or running`);
      setText(figures.memory.value, percent(100 * y.memory_used / y.memory_total));
      setText(figures.memory.detail, `${bytes(y.memory_used)} of ${bytes(y.memory_total)}`);
      const disk = 100 * y.disk_used / (y.disk_used + y.disk_free);
      setText(figures.disk.value, percent(disk));
      setText(figures.disk.detail, `${bytes(y.disk_free)} free`);
      diskMeter.replaceChildren(h("div", { style: { padding: "0.6rem 0" } }, meter(disk, 80, 90)));
      setText(figures.processes.value, y.processes);
      setText(figures.processes.detail, `${y.threads} threads, ${y.kernel_threads} of them in the kernel`);
      cpuLine.update(app.moments);
      memoryLine.update(app.moments);
      chart.update();
      services.update(message.services);
      const view = message.services.length ? services.element : h("p", { class: "empty" }, "Nothing is managed yet. Start a program, and OS Nexus restarts it when it crashes and keeps it within its limits.");
      if (serviceBox.firstChild !== view && !(message.services.length === 0 && serviceBox.firstChild)) serviceBox.replaceChildren(view);
      const list = message.advice.slice(0, 2);
      advice.replaceChildren(...(list.length ? list.map((a) => adviceCard(a, true)) : [h("p", { class: "empty" }, "No problems found.")]));
    },
    event: showEvents,
  };
}

export function eventItem(e) {
  return h("li", {}, h("time", {}, clock(e.time)), h("span", {}, h("b", {}, e.source), " ", h("span", { class: e.level }, e.text)));
}

// A small line under a figure. Its scale is fixed at 0 to 100%.
function spark(key) {
  const path = s("path", { fill: "none", stroke: "var(--blue)", "stroke-width": 2, "vector-effect": "non-scaling-stroke" });
  const area = s("path", { fill: "var(--blue)", opacity: 0.12 });
  return {
    element: s("svg", { viewBox: `0 0 ${kSpan - 1} 100`, preserveAspectRatio: "none", height: 34, width: "100%", "aria-hidden": true }, area, path),
    update(moments) {
      const from = kSpan - moments.length;
      const points = moments.map((m, i) => `${from + i},${100 - m[key]}`);
      path.setAttribute("d", points.length ? `M${points.join("L")}` : "");
      area.setAttribute("d", points.length ? `M${from},100L${points.join("L")}L${kSpan - 1},100Z` : "");
    },
  };
}

// The machine's own Gantt chart: one row per program, its height is the CPU it used.
function machineLanes(app) {
  const box = h("div", { class: "lanes" }), empty = h("p", { class: "empty" }, "Every process is asleep. Start one to see it appear here.");
  const element = h("div", {}, box, empty);
  const rows = new Map();
  let hover = null;

  element.addEventListener("pointermove", (e) => {
    const track = e.target.closest?.(".track");
    if (!track) { hover = null; hideTip(); return lines(); }
    const r = track.getBoundingClientRect();
    hover = { x: (e.clientX - r.left) / r.width, event: e };
    const m = app.moments[Math.round(hover.x * (kSpan - 1)) - (kSpan - app.moments.length)];
    lines();
    if (m) showTip(e, [`${clock(m.time)}, CPU ${percent(m.cpu)} in total`, ...m.top.slice(0, 6).map((p) => `${p.name} ${percent(p.cpu)}`)].join("\n"));
    else hideTip();
  });
  element.addEventListener("pointerleave", () => { hover = null; hideTip(); lines(); });
  function lines() {
    for (const { line } of rows.values()) { line.hidden = !hover; if (hover) line.style.left = `${100 * hover.x}%`; }
  }

  return {
    element,
    update() {
      const totals = new Map();
      for (const m of app.moments) for (const p of m.top) {
        const id = `${p.name} ${p.pid}`, t = totals.get(id) ?? { id, name: p.name, pid: p.pid, sum: 0 };
        t.sum += p.cpu;
        totals.set(id, t);
      }
      const best = [...totals.values()].sort((a, b) => b.sum - a.sum).slice(0, 8);
      const last = app.moments.at(-1);
      box.hidden = !best.length;
      empty.hidden = Boolean(best.length);
      const from = kSpan - app.moments.length;
      for (const [id, row] of rows) if (!best.some((b) => b.id === id)) { row.parts.forEach((p) => p.remove()); rows.delete(id); }
      for (const b of best) {
        let row = rows.get(b.id);
        if (!row) {
          const shape = s("path", { fill: "var(--blue)" }), line = h("div", { class: "hairline", hidden: true }), now = h("div", { class: "now num" });
          const track = h("div", { class: "track" }, s("svg", { viewBox: `0 0 ${kSpan - 1} 100`, preserveAspectRatio: "none", role: "img", "aria-label": `CPU use of ${b.name}` }, shape), line);
          row = { shape, line, now, parts: [h("div", { class: "name", title: `process ${b.pid}` }, b.name, " ", h("span", { class: "soft small" }, b.pid)), track, now] };
          rows.set(b.id, row);
        }
        // Full height is one CPU. A program with several busy threads is cut off there.
        let d = "", open = false;
        app.moments.forEach((m, i) => {
          const use = m.top.find((p) => p.pid === b.pid && p.name === b.name)?.cpu ?? 0;
          if (use > 0 && !open) { d += `M${from + i},100`; open = true; }
          if (open) d += use > 0 ? `V${100 - Math.max(6, Math.min(use, 100) * 0.94)}H${from + i + 1}` : "V100";
          if (use <= 0) open = false;
        });
        row.shape.setAttribute("d", d && open ? `${d}V100` : d);
        setText(row.now, percent(last.top.find((p) => p.pid === b.pid && p.name === b.name)?.cpu ?? 0));
      }
      const wanted = best.flatMap((b) => rows.get(b.id).parts);
      wanted.push(...(box.axis ??= [h("span"), h("div", { class: "axis" }, h("span", {}, "2 min ago"), h("span", {}, "1 min ago"), h("span", {}, "now")), h("span")]));
      wanted.forEach((part, i) => { if (box.children[i] !== part) box.insertBefore(part, box.children[i] ?? null); });
    },
  };
}
