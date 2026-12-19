import { act, api, ask, button, bytes, check, debounce, duration, facts, h, heading, liveTable, percent, panel, select, state, toast } from "./kit.js";
import { attachDialog } from "./page-services.js";

const times = (n = 0) => (n === 1 ? "once" : `${n.toLocaleString("en")} times`);

const time = (seconds) => `${Math.floor(seconds / 60)}:${(seconds % 60).toFixed(1).padStart(4, "0")}`;

// Both pages poll the full list, which is too big to push to everyone every second.
function poll(load) {
  load();
  const timer = setInterval(load, 2000);
  return () => clearInterval(timer);
}

export function processes() {
  let all = [], filter = "", kernel = false, chosen = null;
  const detail = h("div"), count = h("span", { class: "soft" });
  const table = liveTable({
    key: (p) => `${p.pid}-${p.start}`,
    pick: (p) => { chosen = processDetail(p, () => { chosen = null; detail.replaceChildren(); table.choose(null); }, load); detail.replaceChildren(chosen.element); },
    order: { column: 5, descending: true },
    columns: [
      { title: "Process", cell: (p) => p.name, sort: (p) => p.name.toLowerCase() },
      { title: "PID", number: true, cell: (p) => String(p.pid), sort: (p) => p.pid },
      { title: "Parent", number: true, cell: (p) => String(p.ppid), sort: (p) => p.ppid },
      { title: "User", cell: (p) => p.user, sort: (p) => p.user },
      { title: "State", cell: (p) => state(p.state), same: (p) => p.state, sort: (p) => p.state },
      { title: "CPU", number: true, cell: (p) => percent(p.cpu), sort: (p) => p.cpu },
      { title: "Memory", number: true, cell: (p) => bytes(p.memory), sort: (p) => p.memory },
      { title: "Threads", number: true, cell: (p) => String(p.threads), sort: (p) => p.threads },
      { title: "Nice", number: true, cell: (p) => String(p.nice), sort: (p) => p.nice },
      { title: "CPU time", number: true, cell: (p) => time(p.time), sort: (p) => p.time },
    ],
  });
  function show() {
    const words = filter.toLowerCase();
    const list = all.filter((p) => (kernel || !p.kernel) && (!words || `${p.name} ${p.pid} ${p.user} ${p.command}`.toLowerCase().includes(words)));
    table.update(list);
    count.textContent = `${list.length} shown`;
  }
  async function load() {
    try { all = (await api("ps")).processes; show(); chosen?.refresh(); } catch (error) { count.textContent = error.message; }
  }
  const stop = poll(load);
  return {
    element: h("div", { class: "spaced" },
      heading("Processes", "Everything that runs on this computer. Choose a process to look inside its control block and to act on it."),
      h("div", { class: "form" }, h("input", { type: "search", placeholder: "Name, PID, user or command", "aria-label": "Filter", size: 30, oninput: debounce((e) => { filter = e.target.value; show(); }, 100) }),
        check("Show kernel threads", false, (v) => { kernel = v; show(); }), count),
      detail, h("section", { class: "panel" }, h("div", { class: "fixed" }, table.element))),
    close: stop,
  };
}

function processDetail(p, close, reload) {
  const body = h("div"), who = { pid: p.pid, start: p.start }, buttons = h("div", { class: "row" });
  const run = (cmd, done, more = {}) => act(cmd, { ...who, ...more }, done).then(reload);
  let wasSuspended = null;

  async function refresh() {
    let d;
    try { d = await api("process", { pid: p.pid }); } catch (error) { body.replaceChildren(h("p", { class: "empty" }, "This process has ended.")); buttons.replaceChildren(button("Close", close)); return; }
    body.replaceChildren(facts([
      ["Command", d.command || `[${d.name}]`], ["Directory", d.directory],
      ["State", state(d.state)], ["Running for", duration(Date.now() - d.started)],
      ["Parent", String(d.ppid)], ["User", d.user],
      ["Threads", String(d.threads)], ["CPU time", time(d.time)],
      ["Memory in use", bytes(d.memory)], ["Most memory so far", d.peak && bytes(d.peak)],
      ["Address space", d.virtual && bytes(d.virtual)], ["Data and heap", d.data && bytes(d.data)],
      ["Page faults", `${d.minor_faults.toLocaleString("en")} without disk, ${d.major_faults.toLocaleString("en")} with`], ["Open files", d.open_files !== undefined ? String(d.open_files) : undefined],
      ["Gave up the CPU", times(d.voluntary_switches)], ["Was interrupted", times(d.forced_switches)],
    ], true));
    const suspended = d.state === "suspended";
    if (suspended === wasSuspended) return;
    wasSuspended = suspended;
    const priorities = [[-5, "higher (-5)"], [0, "normal (0)"], [5, "low (5)"], [10, "lower (10)"], [19, "lowest (19)"]];
    if (!priorities.some(([n]) => n === d.nice)) priorities.push([d.nice, `nice ${d.nice}`]);
    buttons.replaceChildren(
      h("label", { class: "row" }, h("span", { class: "soft" }, "Priority"), select(priorities, d.nice, (nice) => run("renice", `Priority of ${p.name} changed`, { nice: Number(nice) }))),
      suspended ? button("Continue", () => run("continue", `${p.name} continues`), "main") : button("Suspend", () => run("suspend", `${p.name} suspended`)),
      button("Look after it", () => attachDialog(p)),
      button("End", () => ask(`End ${p.name} (${p.pid})?`, "Asking lets it save its work first, but it may take its time or refuse. Killing always works, and unsaved work is lost.",
        [["Kill it", () => run("kill", `${p.name} killed`), "danger"], ["Ask it to end", () => run("terminate", `${p.name} was asked to end`), "main"]])),
      button("Close", close));
  }
  refresh();
  return { element: h("section", { class: "panel" }, h("div", { class: "head" }, h("h2", {}, `${p.name}, process ${p.pid}`), buttons), body), refresh };
}

export function tree() {
  let all = [], kernel = false;
  const closed = new Set();
  const table = liveTable({
    key: (r) => `${r.p.pid}-${r.p.start}`,
    rowStyle: (tr, r) => tr.style.setProperty("--depth", r.depth),
    columns: [
      { title: "Process", same: (r) => `${r.p.name}${r.children}${closed.has(r.p.pid)}`,
        cell: (r) => h("span", {}, r.children
          ? h("button", { type: "button", class: "twig", "aria-expanded": String(!closed.has(r.p.pid)), "aria-label": `Children of ${r.p.name}`, onclick: () => { closed.has(r.p.pid) ? closed.delete(r.p.pid) : closed.add(r.p.pid); show(); } }, closed.has(r.p.pid) ? "▸" : "▾")
          : h("span", { style: { display: "inline-block", width: "1.35rem" } }), r.p.name, closed.has(r.p.pid) ? h("span", { class: "soft" }, ` and ${r.children} below`) : null) },
      { title: "PID", number: true, cell: (r) => String(r.p.pid) },
      { title: "State", cell: (r) => state(r.p.state), same: (r) => r.p.state },
      { title: "User", cell: (r) => r.p.user },
      { title: "Threads", number: true, cell: (r) => String(r.p.threads) },
      { title: "CPU", number: true, cell: (r) => percent(r.p.cpu) },
      { title: "Memory", number: true, cell: (r) => bytes(r.p.memory) },
      { title: "Command", grow: true, cell: (r) => r.p.command },
    ],
  });
  function show() {
    const list = all.filter((p) => kernel || !p.kernel), known = new Set(list.map((p) => p.pid)), children = new Map();
    for (const p of list) {
      const parent = known.has(p.ppid) ? p.ppid : 0;
      if (!children.has(parent)) children.set(parent, []);
      children.get(parent).push(p);
    }
    const below = (pid) => (children.get(pid) ?? []).reduce((n, p) => n + 1 + below(p.pid), 0);
    const rows = [];
    const walk = (pid, depth) => {
      for (const p of (children.get(pid) ?? []).sort((a, b) => a.pid - b.pid)) {
        rows.push({ p, depth, children: below(p.pid) });
        if (!closed.has(p.pid)) walk(p.pid, depth + 1);
      }
    };
    walk(0, 0);
    table.update(rows);
  }
  const close = poll(async () => { try { all = (await api("ps")).processes; show(); } catch (error) { toast(error.message, true); } });
  table.element.classList.add("tree");
  return {
    element: h("div", { class: "spaced" },
      heading("Process tree", "Every process is created by another one, and every program descends from process 1. When a parent ends first, its children are adopted by process 1 or by a manager such as nexusd."),
      h("div", { class: "row" }, check("Show kernel threads", false, (v) => { kernel = v; show(); }), button("Collapse all", () => { all.forEach((p) => { if (p.ppid) closed.add(p.ppid); }); show(); }), button("Expand all", () => { closed.clear(); show(); })),
      panel(null, h("div", { class: "scroll" }, table.element))),
    close,
  };
}
