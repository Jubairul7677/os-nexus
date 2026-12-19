import { api, button, color, field, graph, h, heading, lanes, legend, lineChart, ms, number, panel, select, tabs } from "./kit.js";

export default function sync() {
  return {
    element: [heading("Synchronization", "Four classic problems, run with real threads inside nexusd. No run is exactly like the one before."),
      ...tabs(["Race condition", "Producer and consumer", "Readers and writers", "Dining philosophers"], [race, producers, readers, philosophers])],
  };
}

// One experiment: its settings, a run button and the place for its result.
function experiment(command, settings, values, explain, draw) {
  const out = h("div", { class: "spaced" });
  const start = button("Run", async () => {
    start.disabled = true;
    start.textContent = "Running";
    try { out.replaceChildren(...[draw(await api(command, values))].flat().filter(Boolean)); } catch (error) { out.replaceChildren(h("p", { class: "panel", style: { color: "var(--bad)" } }, error.message)); }
    start.disabled = false;
    start.textContent = "Run again";
  }, "main");
  start.click();
  return [panel(null, h("p", { style: { "max-width": "50rem", "margin-bottom": "0.9rem" } }, explain), h("div", { class: "form" }, settings.map(([label, key, options]) => field(label, Array.isArray(options) ? select(options, values[key], (v) => { values[key] = v; }) : number(values[key], (v) => { values[key] = v; }, options))), start)), out];
}

const kMethods = { none: ["No protection", "Read, add, write. Other threads get in between."], mutex: ["Mutex", "One thread at a time, the others sleep."], semaphore: ["Semaphore", "The same with a counter that starts at 1."], atomic: ["Atomic instruction", "The CPU does all three steps in one."] };
function race() {
  return experiment("race", [["Threads", "threads", { min: 1, max: 16 }], ["Increments per thread", "increments", { min: 1, max: 1000000, step: 1000 }]], { threads: 4, increments: 200000 },
    "All threads add 1 to the same counter. Adding takes three steps: read the value, add one, write it back. If two threads read the same value, one of the two additions is lost.",
    (r) => panel("Result", h("div", { class: "scroll" }, h("table", {}, h("thead", {}, h("tr", {}, ["Method", "", "Expected", "Counted", "Lost", "Time"].map((t, i) => h("th", { class: i > 1 ? "num" : undefined }, t)))),
      h("tbody", {}, r.results.map((x) => h("tr", {}, h("td", {}, kMethods[x.method][0]), h("td", { class: "soft" }, kMethods[x.method][1]), h("td", { class: "num" }, x.expected.toLocaleString("en")), h("td", { class: "num" }, x.actual.toLocaleString("en")),
        h("td", { class: "num", style: { color: x.lost ? "var(--bad)" : "var(--good)", "font-weight": 700 } }, x.lost ? `${x.lost.toLocaleString("en")} (${(100 * x.lost / x.expected).toFixed(0)}%)` : "none"), h("td", { class: "num" }, `${ms(x.ms)} ms`))))))));
}

const kLook = { work: ["working", color(0)], wait: ["waiting", color(3)], read: ["reading", color(0)], write: ["writing", color(1)], think: ["thinking", "var(--idle)"], eat: ["eating", color(2)] };
function threads(r, names, order, marker) {
  const rows = names.map((name, i) => ({
    name, value: `${ms(r.spans.filter((x) => x.thread === i && x.what === "wait").reduce((n, x) => n + x.end - x.start, 0))} ms`,
    blocks: r.spans.filter((x) => x.thread === i && x.end - x.start > 0.05).map((x) => ({ start: x.start, end: x.end, color: kLook[x.what][1], inset: x.what === "wait" ? 10 : 4, tip: `${name} ${kLook[x.what][0]}\n${ms(x.start)} to ${ms(x.end)} ms` })),
  }));
  return panel("Every thread over time", h("p", {}, "The number on the right is the total time spent waiting."), lanes(rows, r.total_ms, { marker }), h("div", { style: { "margin-top": "0.8rem" } }, legend(order.map((k) => kLook[k]))));
}
const list = (n, name) => Array.from({ length: n }, (_, i) => `${name} ${i + 1}`);

function producers() {
  return experiment("producer_consumer", [["Producers", "producers", { min: 1, max: 8 }], ["Consumers", "consumers", { min: 1, max: 8 }], ["Buffer size", "capacity", { min: 1, max: 32 }], ["Items", "items", { min: 1, max: 200 }], ["Producing takes (ms)", "produce_ms", { max: 50 }], ["Consuming takes (ms)", "consume_ms", { max: 50 }]],
    { producers: 2, consumers: 2, capacity: 4, items: 24, produce_ms: 8, consume_ms: 14 },
    "Producers put items into a buffer of limited size, and consumers take them out. One semaphore counts the free places, so producers wait while the buffer is full. Another counts the items, so consumers wait while it is empty. A mutex protects the buffer itself.",
    (r) => [threads(r, [...list(r.producers, "Producer"), ...list(r.consumers, "Consumer")], ["work", "wait"]),
      panel("Items in the buffer", h("p", {}, `${r.correct ? `All ${r.consumed} items arrived exactly once` : "Something went wrong"}, and the buffer never held more than ${r.peak} of ${r.capacity}. Producers waited ${ms(r.producer_wait_ms)} ms in total, consumers ${ms(r.consumer_wait_ms)} ms.`),
        lineChart([{ color: color(0), points: [...r.levels.map((l) => [l.time, l.level]), [r.total_ms, r.levels.at(-1).level]] }], { step: true, height: 170, xLabel: "ms", yLabel: "items" }))]);
}

function readers() {
  return experiment("readers_writers", [["Favour", "favour", [["readers", "readers"], ["writers", "writers"]]], ["Readers", "readers", { min: 1, max: 12 }], ["Writers", "writers", { min: 1, max: 6 }], ["Rounds", "rounds", { min: 1, max: 20 }]], { favour: "readers", readers: 5, writers: 2, rounds: 5 },
    "Many may read at the same time, but whoever writes must be alone. If readers are favoured, writers can starve, because there is always another reader. Try it, then favour writers and compare the waiting times.",
    (r) => [panel("Result", h("p", { style: { margin: 0 } }, h("b", {}, `Writers waited ${ms(r.writer_wait_ms)} ms on average, readers ${ms(r.reader_wait_ms)} ms. `), `Up to ${r.peak_readers} readers were reading together, and ${r.violations ? `the rule was broken ${r.violations === 1 ? "once" : `${r.violations} times`}` : "no writer was ever disturbed"}.`)),
      threads(r, [...list(r.readers, "Reader"), ...list(r.writers, "Writer")], ["read", "write", "wait"])]);
}

function philosophers() {
  return experiment("philosophers", [["Strategy", "strategy", [["naive", "left fork, then right fork"], ["ordered", "lower numbered fork first"], ["waiter", "a waiter seats all but one"]]], ["Philosophers", "philosophers", { min: 2, max: 9 }], ["Meals each", "rounds", { min: 1, max: 20 }]], { strategy: "naive", philosophers: 5, rounds: 4 },
    "Every philosopher needs the two forks next to the plate. If all take their left fork at the same moment, everyone waits for the right one, for ever. nexusd watches the resource graph while they eat, finds the cycle and ends the dinner.",
    (r) => {
      const names = list(r.philosophers, "Philosopher");
      const result = r.deadlock
        ? panel("Deadlock", h("p", {}, `After ${ms(r.deadlock_ms)} ms everyone held one fork and waited for the next. This really happened to ${r.philosophers} threads, and they would still be waiting.`),
          graph(r.cycle.slice(0, -1).map((id) => ({ id, kind: id[0] === "P" ? "process" : "resource" })), r.cycle.slice(0, -1).map((n, i) => ({ from: n, to: r.cycle[i + 1], hot: true, dashed: n[0] === "P", tip: n[0] === "P" ? `${n} waits for ${r.cycle[i + 1]}` : `${n} is held by ${r.cycle[i + 1]}` }))))
        : panel("No deadlock", h("p", { style: { margin: 0 } }, `All ${r.meals} meals were eaten. ${r.strategy === "ordered" ? "Because everyone takes the lower numbered fork first, they cannot wait in a circle." : "With one seat empty, at least one philosopher always gets both forks."}`));
      return [result, threads(r, names, ["think", "wait", "eat"], r.deadlock ? r.deadlock_ms : undefined)];
    });
}
