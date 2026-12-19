import { api, blocks, button, check, color, debounce, field, h, heading, legend, ms, number, panel, percent, select, timeAxis, toast } from "./kit.js";

const kPolicies = {
  fcfs: ["First come, first served", "Runs each process to the end, in order of arrival. Simple, but one long process makes everyone behind it wait."],
  sjf: ["Shortest job first", "Picks the shortest process and lets it finish. Gives the lowest average waiting time without preemption, but needs to know the burst times."],
  srtf: ["Shortest remaining time", "Like shortest job first, but a newcomer that needs less time takes over at once. Long processes can starve."],
  rr: ["Round Robin", "Everyone gets the CPU for one quantum at a time. Good response, at the price of many switches."],
  priority: ["Priority", "The most important process runs. The smallest number counts as most important. Aging raises those who wait, so that nobody starves."],
  mlfq: ["Multilevel feedback queue", "Three queues with growing quanta. Whoever uses up its time moves down, so short and interactive processes stay on top by themselves."],
  fair: ["Fair share", "Runs whoever has received the least CPU time so far, weighted by priority. This is the idea behind Linux's own scheduler."],
  linux: ["Linux itself", "No interference: the kernel's scheduler decides. Only measured with real processes."],
};
const P = (name, arrival, burst, priority = 0, io_every = 0, io_time = 0) => ({ name, arrival, burst, priority, io_every, io_time });
const kExamples = {
  "Example from the proposal": { tasks: [P("P1", 0, 6, 2), P("P2", 0, 4, 1), P("P3", 0, 2, 3)], quantum: 2 },
  "Convoy: one long process first": { tasks: [P("P1", 0, 24), P("P2", 0, 3), P("P3", 0, 3)], quantum: 4 },
  "Different arrival times": { tasks: [P("P1", 0, 8, 3), P("P2", 1, 4, 1), P("P3", 2, 9, 4), P("P4", 3, 5, 2)], quantum: 3 },
  "An editor next to a compiler": { tasks: [P("editor", 0, 12, 1, 2, 6), P("compiler", 0, 40, 3), P("backup", 4, 30, 5), P("query", 10, 6, 0)], quantum: 4 },
  "Starvation": { tasks: [P("low", 0, 6, 9), ...Array.from({ length: 6 }, (_, i) => P(`high${i + 1}`, i * 4, 4, 1))], quantum: 2 },
};

export default function scheduling(app) {
  let tasks = [], chosen = "rr", running = false, stop = false;
  const options = { quantum: 2, preemptive: true, aging: 0, boost: 0 };
  let scale = 25;
  const sim = {}, real = {};
  const rows = h("tbody"), results = h("div"), detail = h("div"), problem = h("p", { style: { color: "var(--bad)" }, role: "alert" });
  const quantum = number(2, (v) => { options.quantum = v; changed(); }, { min: 1 });
  const realButton = button("Run with real processes", runReal, "main");
  const progress = h("span", { class: "soft" });

  function load(name) {
    const example = kExamples[name];
    tasks = example.tasks.map((t) => ({ ...t }));
    options.quantum = quantum.value = example.quantum;
    drawTasks();
    changed();
  }
  function drawTasks() {
    rows.replaceChildren(...tasks.map((t, i) => h("tr", {},
      h("td", {}, h("span", { class: "row" }, h("i", { style: { width: "0.8rem", height: "0.8rem", background: color(i), "border-radius": "2px" } }), h("input", { class: "name", value: t.name, maxlength: 24, "aria-label": "Name", oninput: (e) => { t.name = e.target.value; changed(); } }))),
      ["arrival", "burst", "priority", "io_every", "io_time"].map((key) => h("td", {}, number(t[key], (v) => { t[key] = v; changed(); }, { min: key === "burst" ? 1 : 0, "aria-label": `${key.replace("_", " ")} of ${t.name}` }))),
      h("td", {}, button("Remove", () => { tasks.splice(i, 1); drawTasks(); changed(); }, "plain")))));
  }
  const changed = debounce(async () => {
    for (const key of Object.keys(real)) delete real[key];  // they belonged to other input
    try {
      const names = Object.keys(kPolicies).filter((p) => p !== "linux");
      const all = await Promise.all(names.map((policy) => api("schedule", { policy, tasks, ...options })));
      names.forEach((name, i) => { sim[name] = all[i]; });
      problem.textContent = "";
    } catch (error) { problem.textContent = error.message; return; }
    draw();
  }, 150);

  async function runReal() {
    if (running) { stop = true; return; }
    running = true;
    stop = false;
    realButton.textContent = "Stop after this one";
    const work = { tasks: tasks.map((t) => ({ ...t })), ...options, scale };
    try {
      for (const policy of Object.keys(kPolicies)) {
        if (stop) break;
        progress.textContent = `Running ${kPolicies[policy][0]}`;
        real[policy] = await api("schedule_real", { policy, ...work });
        draw();
      }
      progress.textContent = "";
    } catch (error) { progress.textContent = ""; toast(error.message, true); }
    running = false;
    realButton.textContent = "Run with real processes";
  }

  const bars = (run, end, height) => blocks(run.timeline.map((b) => ({
    start: b.start, end: b.end, color: color(b.task), text: run.tasks[b.task].name, tip: `${run.tasks[b.task].name}\n${ms(b.start)} to ${ms(b.end)} ms`,
  })), end, { height, label: `${run.policy}: ${run.timeline.map((b) => run.tasks[b.task].name).join(", ")}`.slice(0, 400) });

  function draw() {
    const measured = Object.keys(real).length > 0;
    const shown = Object.keys(kPolicies).filter((p) => sim[p] || real[p]);
    const end = Math.max(...shown.flatMap((p) => [sim[p]?.makespan ?? 0, real[p]?.makespan ?? 0]));
    const metrics = ["avg_waiting", "avg_turnaround", "avg_response"];
    const best = metrics.map((m) => Math.min(...Object.values(sim).map((r) => r[m])));
    const value = (run, m, i, isReal) => h("div", { class: `${!isReal && run[m] <= best[i] + 1e-9 ? "best" : ""}${isReal ? " real" : ""}` }, ms(run[m]));
    results.replaceChildren(
      h("div", { class: "policy titles" }, h("div", {}, "Policy"), h("div"), h("div", { class: "num" }, "Waiting"), h("div", { class: "num" }, "Turnaround"), h("div", { class: "num extra" }, "Response"), h("div", { class: "num extra" }, "Switches")),
      ...shown.map((p) => h("div", { class: "policy" },
        h("div", {}, h("button", { type: "button", class: "plain", style: { "text-align": "left", "white-space": "normal", padding: 0, "font-weight": p === chosen ? 700 : 400, color: "var(--text)" }, "aria-pressed": String(p === chosen), onclick: () => { chosen = p; draw(); } }, kPolicies[p][0])),
        h("div", { class: "runs" }, sim[p] && bars(sim[p], end, 26), real[p] && bars(real[p], end, sim[p] ? 14 : 26)),
        metrics.map((m, i) => h("div", { class: `num${i === 2 ? " extra" : ""}` }, sim[p] && value(sim[p], m, i, false), real[p] && value(real[p], m, i, true))),
        h("div", { class: "num extra" }, sim[p] && h("div", {}, sim[p].switches), real[p] && h("div", { class: "real" }, real[p].switches)))),
      h("div", { class: "policy", style: { border: 0, padding: 0 } }, h("div"), timeAxis(end)),
      h("div", { class: "head", style: { margin: "1rem 0 0" } }, legend(tasks.slice(0, 8).map((t, i) => [t.name, color(i)])),
        h("p", { class: "soft small" }, measured ? "Thick bars and bright numbers: simulation. Thin bars and grey numbers: real processes, scaled back. Averages in ms." : "Averages in ms. The best value of each column is blue.")));

    const taken = Math.max(0, ...Object.values(real).map((r) => r.interference));
    if (taken > 10) results.append(h("p", { style: { color: "var(--warning)", "margin-top": "0.6rem" } }, `Other programs took up to ${percent(taken)} of this CPU during the real runs, so those are slower than they should be. Stop busy programs and run again for a fair comparison.`));

    const run = sim[chosen] ?? real[chosen];
    if (!run) return detail.replaceChildren();
    detail.replaceChildren(panel(kPolicies[chosen][0], h("p", {}, kPolicies[chosen][1]), h("div", { class: "scroll" }, h("table", {},
      h("thead", {}, h("tr", {}, ["Process", "Arrival", "Burst", "First run", "Finished", "Waiting", "Turnaround", "Response"].map((t, i) => h("th", { class: i ? "num" : undefined }, t)))),
      h("tbody", {}, run.tasks.map((t) => h("tr", {}, h("td", {}, t.name), [t.arrival, t.burst, t.start, t.finish, t.waiting, t.turnaround, t.response].map((v) => h("td", { class: "num" }, ms(v)))))))),
    h("p", { style: { margin: "0.9rem 0 0" } }, `CPU in use ${percent(run.cpu_use)} of the time, ${run.throughput.toFixed(0)} processes per second, fairness ${run.fairness.toFixed(2)} (1 means that everyone progressed equally).`)));
  }

  load("Example from the proposal");
  return {
    element: h("div", { class: "spaced" },
      heading("CPU scheduling", "Describe some processes and see what each policy makes of them, first in a simulation and then with real processes that are stopped and continued on one CPU."),
      panel("Processes",
        h("div", { class: "form", style: { "margin-bottom": "0.9rem" } }, field("Example", select(Object.keys(kExamples).map((k) => [k, k]), "Example from the proposal", load))),
        h("div", { class: "scroll" }, h("table", { style: { width: "auto" } }, h("thead", {}, h("tr", {}, ["Name", "Arrival (ms)", "CPU burst (ms)", "Priority", "I/O after (ms)", "I/O takes (ms)", ""].map((t) => h("th", {}, t)))), rows)),
        h("div", { class: "form", style: { "margin-top": "0.9rem" } },
          button("Add a process", () => { tasks.push(P(`P${tasks.length + 1}`, 0, 5)); drawTasks(); changed(); }),
          field("Time quantum (ms)", quantum), field("Aging, one level per (ms)", number(0, (v) => { options.aging = v; changed(); })), field("MLFQ reset every (ms)", number(0, (v) => { options.boost = v; changed(); })),
          check("Priority interrupts", true, (v) => { options.preemptive = v; changed(); })),
        problem),
      panel("Comparison", h("div", { class: "form", style: { "margin-bottom": "1rem" } }, realButton, field("Stretch times by", number(scale, (v) => { scale = v; }, { min: 1, max: 1000 })), progress), results),
      detail),
    close() { stop = true; },
  };
}
