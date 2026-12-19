import { api, button, debounce, field, graph, h, heading, number, panel, select, tabs } from "./kit.js";

export default function deadlocks() {
  return {
    element: [heading("Deadlocks", "Processes that wait for each other in a circle wait for ever. The Banker's algorithm avoids that state, the resource graph detects it."),
      ...tabs(["Resource graph", "Banker's algorithm"], [detection, banker])],
  };
}

// ------------------------------------------------------------------- detection
const kGraphs = {
  "Deadlock from the proposal": { processes: ["P1", "P2"], resources: [["R1", 1], ["R2", 1]], held: ["P1 R2", "P2 R1"], wanted: ["P1 R1", "P2 R2"] },
  "A cycle, but no deadlock": { processes: ["P1", "P2", "P3"], resources: [["R1", 1], ["R2", 2]], held: ["P1 R2", "P2 R1", "P3 R2"], wanted: ["P1 R1", "P2 R2"] },
  "A chain without a cycle": { processes: ["P1", "P2", "P3"], resources: [["R1", 1], ["R2", 1], ["R3", 1]], held: ["P1 R1", "P2 R2", "P3 R3"], wanted: ["P1 R2", "P2 R3"] },
  "Four in a circle": { processes: ["P1", "P2", "P3", "P4"], resources: [["R1", 1], ["R2", 1], ["R3", 1], ["R4", 1]], held: ["P1 R1", "P2 R2", "P3 R3", "P4 R4"], wanted: ["P1 R2", "P2 R3", "P3 R4", "P4 R1"] },
};
const kNext = { "": "held", held: "wanted", wanted: "" }, kWord = { "": "nothing", held: "holds", wanted: "waits for" };

function detection() {
  let processes, resources, cells;
  const table = h("div", { class: "scroll" }), picture = h("div"), verdict = h("div");
  const get = (p, r) => cells.get(`${p} ${r}`) ?? "";

  function load(name) {
    const g = kGraphs[name];
    processes = [...g.processes];
    resources = g.resources.map(([n, count]) => ({ name: n, instances: count }));
    cells = new Map([...g.held.map((k) => [k, "held"]), ...g.wanted.map((k) => [k, "wanted"])]);
    draw();
  }
  function draw() {
    table.replaceChildren(h("table", { class: "matrix" },
      h("thead", {}, h("tr", {}, h("th"), resources.map((r) => h("th", { scope: "col" }, r.name)))),
      h("tbody", {}, processes.map((p) => h("tr", {}, h("th", { scope: "row" }, p), resources.map((r) => {
        const v = get(p, r.name);
        return h("td", {}, h("button", { type: "button", class: "toggle", "data-value": v, "aria-label": `${p} ${kWord[v]} ${r.name}`, onclick: () => { cells.set(`${p} ${r.name}`, kNext[v]); draw(); } }, v ? kWord[v] : "–"));
      }))), h("tr", {}, h("th", { scope: "row" }, "Instances"), resources.map((r) => h("td", {}, number(r.instances, (v) => { r.instances = v; check(); }, { min: 1, max: 20, "aria-label": `Instances of ${r.name}` })))))));
    check();
  }
  const check = debounce(async () => {
    const edges = (kind) => [...cells].filter(([, v]) => v === kind).map(([k]) => { const [process, resource] = k.split(" "); return { process, resource }; });
    const held = edges("held"), wanted = edges("wanted");
    try {
      const r = await api("detect", { processes, resources, held, wanted });
      const hot = new Set(r.cycle.slice(0, -1).map((n, i) => `${n} ${r.cycle[i + 1]}`));
      verdict.replaceChildren(h("p", { class: `verdict ${r.deadlock ? "bad" : "good"}` }, r.deadlock ? "Deadlock" : "No deadlock"),
        h("p", {}, r.deadlock ? `${r.stuck.join(", ")} can never continue. To get out, one of them has to be ended or has to give up a resource.` : `Everyone can finish, for example in this order: ${r.order.join(", ")}.`),
        r.cycle.length ? h("p", { class: "soft" }, `Cycle: ${r.cycle.join(" to ")}.${r.deadlock ? "" : " It is harmless here, because a resource in it has another instance that will be returned."}`) : h("p", { class: "soft" }, "The graph has no cycle, and without a cycle there can be no deadlock."));
      // Alternating kinds around the circle keeps the arrows short.
      const nodes = [];
      for (let i = 0; i < Math.max(processes.length, resources.length); i++) {
        if (processes[i]) nodes.push({ id: processes[i], kind: "process" });
        if (resources[i]) nodes.push({ id: resources[i].name, kind: "resource", note: resources[i].instances > 1 ? `${resources[i].instances} of it` : "" });
      }
      picture.replaceChildren(graph(nodes, [
        ...held.map((e) => ({ from: e.resource, to: e.process, hot: hot.has(`${e.resource} ${e.process}`), tip: `${e.process} holds ${e.resource}` })),
        ...wanted.map((e) => ({ from: e.process, to: e.resource, dashed: true, hot: hot.has(`${e.process} ${e.resource}`), tip: `${e.process} waits for ${e.resource}` }))]));
    } catch (error) { verdict.replaceChildren(h("p", { class: "verdict bad" }, error.message)); }
  }, 60);
  load("Deadlock from the proposal");
  return h("div", { class: "columns" },
    panel("Who has what, and who wants what", h("p", {}, "Press a cell to change it."), h("div", { class: "spaced" }, field("Example", select(Object.keys(kGraphs).map((k) => [k, k]), "", load)), table,
      h("div", { class: "row" }, button("Add a process", () => { if (processes.length < 8) { processes.push(`P${processes.length + 1}`); draw(); } }), button("Add a resource", () => { if (resources.length < 8) { resources.push({ name: `R${resources.length + 1}`, instances: 1 }); draw(); } })), verdict)),
    panel("Resource allocation graph", h("p", {}, "Circles are processes and squares are resources. A solid arrow leads from a resource to its holder, a dashed one from a process to what it waits for."), picture));
}

// -------------------------------------------------------------------- banker's
const kStates = {
  "Textbook example": { available: [3, 3, 2], allocation: [[0, 1, 0], [2, 0, 0], [3, 0, 2], [2, 1, 1], [0, 0, 2]], max: [[7, 5, 3], [3, 2, 2], [9, 0, 2], [2, 2, 2], [4, 3, 3]], request: { process: 1, amount: [1, 0, 2] } },
  "The next request is refused": { available: [2, 3, 0], allocation: [[0, 1, 0], [3, 0, 2], [3, 0, 2], [2, 1, 1], [0, 0, 2]], max: [[7, 5, 3], [3, 2, 2], [9, 0, 2], [2, 2, 2], [4, 3, 3]], request: { process: 0, amount: [0, 2, 0] } },
  "An unsafe state": { available: [2], allocation: [[5], [2], [3]], max: [[10], [4], [9]], request: { process: 1, amount: [1] } },
};
const kLetters = "ABCDEFGH";

function banker() {
  let state;
  const table = h("div", { class: "scroll" }), out = h("div", { class: "spaced" }), need = [];
  function load(name) { state = structuredClone(kStates[name]); draw(); }
  function draw() {
    need.length = 0;
    const width = state.available.length, names = kLetters.slice(0, width).split("");
    const cells = (row, first) => row.map((v, i) => h("td", { class: i === 0 && first ? "gap" : undefined }, number(v, (n) => { row[i] = n; check(); }, { max: 999 })));
    table.replaceChildren(h("table", { class: "matrix" },
      h("thead", {}, h("tr", {}, h("th"), ["Holds", "Maximum", "May still need"].map((t) => h("th", { colspan: width, class: "gap" }, t))),
        h("tr", {}, h("th"), [0, 1, 2].flatMap(() => names.map((n, i) => h("th", { class: i === 0 ? "gap" : undefined }, n))))),
      h("tbody", {}, state.allocation.map((row, p) => {
        need[p] = names.map((_, i) => h("td", { class: i === 0 ? "gap" : undefined }));
        return h("tr", {}, h("th", { scope: "row" }, `P${p}`), cells(row, true), cells(state.max[p], true), need[p]);
      }), h("tr", {}, h("th", { scope: "row" }, "Available"), cells(state.available, true)))),
    h("div", { class: "form", style: { "margin-top": "1rem" } }, field("Request from", select(state.allocation.map((_, p) => [p, `P${p}`]), state.request.process, (v) => { state.request.process = Number(v); check(); })),
      state.request.amount.map((v, i) => field(`of ${names[i]}`, number(v, (n) => { state.request.amount[i] = n; check(); }, { max: 999 })))));
    check();
  }
  const check = debounce(async () => {
    try {
      const r = await api("banker", state);
      r.need.forEach((row, p) => row.forEach((v, i) => { need[p][i].textContent = v; }));
      const granted = r.request.granted;
      out.replaceChildren(h("div", {}, h("p", { class: `verdict ${r.state.safe ? "good" : "bad"}` }, r.state.safe ? "The state is safe" : "The state is unsafe"), sequence(r.state)),
        h("div", {}, h("p", { class: `verdict ${granted ? "good" : "bad"}` }, `P${state.request.process} asks for (${state.request.amount.join(", ")}): ${granted ? "granted" : "not granted"}`),
          h("p", {}, `${r.request.reason[0].toUpperCase()}${r.request.reason.slice(1)}.`), r.request.after.order.length || r.request.after.stuck.length ? sequence(r.request.after) : null));
    } catch (error) { out.replaceChildren(h("p", { class: "verdict bad" }, error.message)); }
  }, 150);
  const sequence = (result) => h("div", {}, result.order.length ? h("ol", { style: { "padding-left": "1.4rem" } }, result.order.map((x) => h("li", {}, `P${x.process} can finish. Available afterwards: ${x.work.join(", ")}`))) : null,
    result.stuck.length ? h("p", {}, `${result.stuck.map((p) => `P${p}`).join(", ")} might then wait for ever.`) : null);
  load("Textbook example");
  return h("div", { class: "wide-left roomy" }, panel("The state", h("p", {}, "Every process declares the most it will ever need. A request is granted only if everyone could still finish afterwards."), h("div", { class: "spaced" }, field("Example", select(Object.keys(kStates).map((k) => [k, k]), "", load)), table)), panel("Result", out));
}
