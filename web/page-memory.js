import { api, blocks, button, color, debounce, field, h, heading, lineChart, legend, number, panel, percent, plural, select, tabs } from "./kit.js";

export default function memory() {
  return {
    element: [heading("Memory management", "How memory is handed out, what gets lost on the way, and which page has to go when it runs out."),
      ...tabs(["Contiguous allocation", "Page replacement", "Address translation"], [allocation, paging, translation])],
  };
}

const kExamples = {
  "Layout from the proposal": { size: 1024, unit: 1, text: "OS 128\nP1 256\nX 128\nP2 192\nP3 192\nfree X\nP4 60\nP5 40\nP6 100" },
  "Only best fit finds room for all": { size: 1704, unit: 1, text: "a 100\nw1 1\nb 500\nw2 1\nc 200\nw3 1\nd 300\nw4 1\ne 600\nfree a\nfree b\nfree c\nfree d\nfree e\nP1 212\nP2 417\nP3 112\nP4 426" },
  "Enough free, but in pieces": { size: 1000, unit: 1, text: "A 200\nB 200\nC 200\nD 200\nE 200\nfree A\nfree C\nfree E\nF 300\ncompact\nF 300" },
  "Rounding up to 64": { size: 1024, unit: 64, text: "A 100\nB 200\nC 70\nD 130\nE 65" },
};
const kFits = { first: "First fit", best: "Best fit", worst: "Worst fit", next: "Next fit" };

function parse(text) {
  return text.split("\n").map((l) => l.trim()).filter(Boolean).map((line) => {
    const words = line.split(/\s+/);
    if (words[0] === "compact" && words.length === 1) return { op: "compact" };
    if (words[0] === "free" && words.length === 2) return { op: "free", name: words[1] };
    if (words.length === 2 && Number(words[1]) > 0) return { op: "alloc", name: words[0], size: Number(words[1]) };
    throw new Error(`"${line}" is not a step. Write a name and a size, "free" and a name, or "compact".`);
  });
}

function allocation() {
  const input = { size: 1024, unit: 1, text: "" };
  let runs = null, at = 0;
  const size = number(1024, (v) => { input.size = v; changed(); }, { min: 1, max: 1e9 }), unit = number(1, (v) => { input.unit = v; changed(); }, { min: 1 });
  const text = h("textarea", { rows: 12, spellcheck: "false", oninput: (e) => { input.text = e.target.value; changed(); } });
  const view = h("div"), problem = h("p", { style: { color: "var(--bad)" }, role: "alert" }), caption = h("p", { class: "verdict" });
  const slider = h("input", { type: "range", min: 1, "aria-label": "Step", oninput: (e) => { at = e.target.valueAsNumber - 1; draw(); } });

  const changed = debounce(async () => {
    try {
      const steps = parse(input.text);
      if (!steps.length) throw new Error("Write at least one step.");
      const all = await Promise.all(Object.keys(kFits).map((fit) => api("arena", { size: input.size, unit: input.unit, fit, steps })));
      runs = Object.fromEntries(Object.keys(kFits).map((fit, i) => [fit, all[i]]));
      problem.textContent = "";
      slider.max = steps.length;
      at = steps.length - 1;
      slider.value = at + 1;
      draw();
    } catch (error) { problem.textContent = error.message; }
  }, 250);
  function load(name) {
    Object.assign(input, kExamples[name]);
    size.value = input.size; unit.value = input.unit; text.value = input.text;
    changed();
  }
  function draw() {
    const owners = [...new Set(Object.values(runs).flatMap((r) => r.steps.flatMap((x) => x.blocks.map((b) => b.owner))))].filter(Boolean);
    caption.textContent = `Step ${at + 1}: ${runs.first.steps[at].text.replace(/: refused.*/, "")}`;
    view.replaceChildren(...Object.entries(kFits).map(([fit, name]) => {
      const step = runs[fit].steps[at];
      const failed = runs[fit].steps.slice(0, at + 1).filter((x) => !x.ok).length;
      return h("div", { class: "arena" }, h("div", { class: "row" }, h("h3", {}, name), step.ok ? null : h("span", { style: { color: "var(--bad)" } }, step.text.split(": ")[1] ?? step.text)),
        h("div", { class: "bar" }, blocks(step.blocks.map((b) => ({
          start: b.start, end: b.start + b.size, color: b.owner ? color(owners.indexOf(b.owner) % 9) : "var(--ground)", text: b.owner || `${b.size}`, empty: !b.owner,
          tip: b.owner ? `${b.owner}: ${b.requested}${b.size > b.requested ? `, rounded up to ${b.size}` : ""}\nfrom ${b.start} to ${b.start + b.size}` : `free: ${b.size}\nfrom ${b.start} to ${b.start + b.size}`,
        })), input.size, { height: 46, className: "", label: `${name}: ${step.blocks.map((b) => `${b.owner || "free"} ${b.size}`).join(", ")}` })),
        h("p", { class: "soft small" }, `${step.free} free, largest hole ${step.largest_hole}. External fragmentation ${percent(step.external)}, internal ${step.internal}. ${failed ? `${plural(failed, "request")} refused so far.` : "Every request so far was met."}`));
    }));
  }
  load("Layout from the proposal");
  return h("div", { class: "wide-right" },
    panel("Requests", h("div", { class: "spaced" }, field("Example", select(Object.keys(kExamples).map((k) => [k, k]), "", load)),
      h("div", { class: "form" }, field("Memory size", size), field("Rounded up to", unit)), field("One step per line", text),
      h("p", { class: "soft small" }, "P1 100 asks for 100, free P1 returns it, compact moves everything together."), problem)),
    panel(null, caption, h("div", { class: "row", style: { "flex-wrap": "nowrap", margin: "0.5rem 0" } }, button("Back", () => move(-1)), slider, button("Next", () => move(1))), view));
  function move(by) { if (!runs) return; at = Math.max(0, Math.min(at + by, slider.max - 1)); slider.value = at + 1; draw(); }
}

const kAlgorithms = { fifo: ["FIFO", "evicts the page that was loaded first"], lru: ["LRU", "evicts the page that was not used for the longest time"], optimal: ["Optimal", "evicts the page that is needed again last, which only a simulation can know"] };
const kReferences = {
  "Textbook example": ["7 0 1 2 0 3 0 4 2 3 0 3 2 1 2 0 1 7 0 1", 3],
  "Belady's anomaly": ["1 2 3 4 1 2 5 1 2 3 4 5", 3],
  "A loop that is one page too long": ["1 2 3 4 1 2 3 4 1 2 3 4 1 2 3 4", 3],
};
function paging() {
  const input = { references: "", frames: 3 };
  const references = h("input", { size: 46, "aria-label": "Pages", oninput: (e) => { input.references = e.target.value; changed(); } }), frames = number(3, (v) => { input.frames = v; changed(); }, { min: 1, max: 10 });
  const view = h("div", { class: "spaced" }), problem = h("p", { style: { color: "var(--bad)" }, role: "alert" });
  const changed = debounce(async () => {
    try {
      const list = input.references.split(/[\s,]+/).filter(Boolean).map((w) => { if (!/^\d+$/.test(w)) throw new Error(`"${w}" is not a page number.`); return Number(w); });
      const { results } = await api("paging", { references: list, frames: input.frames });
      problem.textContent = "";
      draw(results);
    } catch (error) { problem.textContent = error.message; }
  }, 200);
  function load(name) { [input.references, input.frames] = kReferences[name]; references.value = input.references; frames.value = input.frames; changed(); }
  function draw(results) {
    view.replaceChildren(panel("Frame by frame", h("p", {}, "Each column is one access. Blue: the page was loaded after a page fault. Green outline: it was already there."),
      h("div", { class: "spaced" }, results.map((r) => h("div", {}, h("h3", {}, `${kAlgorithms[r.algorithm][0]}: ${plural(r.faults, "page fault")} (${percent(r.fault_rate)})`), h("p", { class: "soft small" }, kAlgorithms[r.algorithm][1]),
        h("div", { class: "scroll" }, h("table", { class: "frames" }, h("tbody", {},
          h("tr", {}, h("th", { scope: "row" }, "Page"), r.steps.map((x) => h("th", { scope: "col" }, x.page))),
          Array.from({ length: input.frames }, (_, f) => h("tr", {}, h("th", { scope: "row" }, `Frame ${f + 1}`), r.steps.map((x) => h("td", { class: `cell${x.frame === f ? x.fault ? " loaded" : " hit" : ""}`, title: x.frame === f ? x.fault ? x.evicted >= 0 ? `fault, ${x.evicted} was evicted` : "fault, the frame was empty" : "already in memory" : undefined }, x.frames[f] < 0 ? "" : x.frames[f])))),
          h("tr", { class: "mark" }, h("th", { scope: "row" }, "Fault"), r.steps.map((x) => h("td", {}, x.fault ? "yes" : "")))))))))),
    panel("Does more memory help?", h("p", {}, results.some((r) => r.belady) ? "Not always: with FIFO, these accesses cause more faults when there are more frames. This is Belady's anomaly. LRU and Optimal are immune to it." : "Number of page faults if the same accesses had more or fewer frames."),
      lineChart(results.map((r, i) => ({ name: kAlgorithms[r.algorithm][0], color: color(i), points: r.faults_by_frames.map((n, f) => [f + 1, n]) })), { xLabel: "frames", yLabel: "faults", xs: [1, 2, 3, 4, 5, 6, 7, 8] }),
      legend(results.map((r, i) => [kAlgorithms[r.algorithm][0], color(i)]))));
  }
  load("Textbook example");
  return [panel(null, h("div", { class: "form" }, field("Example", select(Object.keys(kReferences).map((k) => [k, k]), "", load)), field("Pages in the order they are used", references), field("Frames", frames)), problem), view];
}

function translation() {
  const input = { address: 8300, page_size: 4096, table: "5 - 3 8" };
  const out = h("div");
  const changed = debounce(async () => {
    try {
      const table = input.table.split(/[\s,]+/).filter(Boolean).map((w) => (w === "-" ? -1 : Number(w)));
      const r = await api("translate", { ...input, table });
      const bits = Math.log2(input.page_size), binary = input.address.toString(2).padStart(bits + 3, "0");
      out.replaceChildren(h("p", {}, `${input.address} divided by ${input.page_size} is page ${r.page}, remainder ${r.offset}. In binary that is just a cut:`),
        h("p", { style: { "font-size": "1.25rem", "letter-spacing": "0.06em", margin: "0.5rem 0", "overflow-wrap": "anywhere" } }, h("b", { style: { color: "var(--sky)" } }, binary.slice(0, -bits)), " ", binary.slice(-bits)),
        r.result === "ok" ? h("div", {}, h("p", {}, `The page table says that page ${r.page} is in frame ${r.frame}, so the physical address is ${r.frame} × ${input.page_size} + ${r.offset}:`), h("p", { class: "verdict good" }, r.physical))
          : h("p", { class: "verdict bad" }, r.text[0].toUpperCase() + r.text.slice(1)));
    } catch (error) { out.replaceChildren(h("p", { style: { color: "var(--bad)" } }, error.message)); }
  }, 150);
  changed();
  return panel("From virtual to physical address", h("div", { class: "form", style: { "margin-bottom": "1.1rem" } },
    field("Virtual address", number(8300, (v) => { input.address = v; changed(); }, { max: 1e12 })),
    field("Page size", select([256, 1024, 4096, 16384].map((n) => [n, `${n} bytes`]), 4096, (v) => { input.page_size = Number(v); changed(); })),
    field("Page table: frame of page 0, 1, 2 ... (- means not in memory)", h("input", { value: input.table, size: 34, oninput: (e) => { input.table = e.target.value; changed(); } }))), out);
}
