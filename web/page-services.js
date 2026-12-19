import { act, api, ask, button, bytes, check, clock, duration, facts, field, h, heading, liveTable, meter, panel, percent, select, showDialog, state, toast } from "./kit.js";

export default function services(app) {
  let chosen = null;
  const detail = h("div"), note = h("p", { class: "panel", hidden: true }), empty = h("p", { class: "empty" });
  const list = liveTable({
    key: (x) => x.name,
    pick: (x) => open(x.name),
    columns: [
      { title: "Name", cell: (x) => x.name, sort: (x) => x.name },
      { title: "State", cell: (x) => state(x.state), same: (x) => x.state, sort: (x) => x.state },
      { title: "CPU", number: true, cell: (x) => (x.pid > 0 ? percent(x.cpu) : ""), sort: (x) => x.cpu },
      { title: "Memory", number: true, cell: (x) => (x.pid > 0 && x.pids ? bytes(x.memory) : ""), sort: (x) => x.memory },
      { title: "Restarts", number: true, cell: (x) => String(x.restarts), sort: (x) => x.restarts },
      { title: "Up for", number: true, cell: (x) => (x.pid > 0 ? duration(x.uptime) : ""), sort: (x) => x.uptime },
      { title: "Command", grow: true, cell: (x) => x.command },
    ],
  });

  function open(name) {
    chosen = serviceDetail(app, name, () => { chosen = null; detail.replaceChildren(); app.followLog(""); });
    detail.replaceChildren(chosen.element);
    list.choose(name);
    if (app.live) chosen.live(app.live);
  }

  return {
    element: h("div", { class: "spaced" },
      heading("Services", "Programs that OS Nexus looks after: it starts them in the right order, restarts them after a crash and enforces their limits.",
        button("Read files again", () => act("reload", {}, "Service files read again")), button("Start a program", runDialog, "main")),
      note, panel(null, h("div", { class: "scroll" }, list.element), empty), detail),
    live(message) {
      note.hidden = !message.system.limits_note;
      note.textContent = `Note: ${message.system.limits_note}.`;
      list.update(message.services);
      list.element.hidden = !message.services.length;
      empty.textContent = message.services.length ? "" : "No services yet. Start a program here, or put .conf files in the service directory and read them again.";
      chosen?.live(message);
    },
    output: (line) => chosen?.output(line),
  };
}

function serviceDetail(app, name, close) {
  const buttons = h("div", { class: "row" }), info = h("div"), tree = h("div"), log = h("div", { class: "log", tabindex: 0, "aria-label": `Output of ${name}` });
  let shown = "";
  app.followLog(name);
  api("logs", { name, count: 200 }).then((r) => { log.replaceChildren(...r.lines.map(logLine)); log.scrollTop = log.scrollHeight; }).catch(() => {});

  async function showTree() {
    const { processes } = await api("tree", { name });
    const children = (pid) => processes.filter((p) => p.ppid === pid);
    const isRoot = (p) => !processes.some((q) => q.pid === p.ppid);
    const branch = (p) => h("li", {}, `${p.name} `, h("span", { class: "soft" }, `${p.pid}, ${p.state}, ${bytes(p.memory)}`),
      children(p.pid).length ? h("ul", { style: { "padding-left": "1.4rem" } }, children(p.pid).map(branch)) : null);
    tree.replaceChildren(processes.length ? h("ul", { style: { "padding-left": "1.1rem" } }, processes.filter(isRoot).map(branch)) : h("p", { class: "empty" }, "Not running."));
  }

  return {
    element: h("section", { class: "panel spaced" }, h("div", { class: "head", style: { margin: 0 } }, h("h2", {}, name), buttons),
      h("div", { class: "wide-left" }, h("div", {}, h("h3", {}, "Output"), log), h("div", { class: "spaced" }, info, h("div", {}, h("h3", {}, "Processes in it"), tree)))),
    output(line) {
      const atEnd = log.scrollHeight - log.scrollTop - log.clientHeight < 30;
      log.append(logLine(line));
      while (log.children.length > 500) log.firstChild.remove();
      if (atEnd) log.scrollTop = log.scrollHeight;
    },
    live(message) {
      const x = message.services.find((v) => v.name === name);
      if (!x) return close();
      const alive = x.pid > 0;
      const memory = x.memory_limit ? 100 * x.memory / x.memory_limit : 0;
      info.replaceChildren(facts([
        ["State", state(x.state)],
        ["Main process", alive ? String(x.pid) : "none"],
        ["Last exit", x.last_exit],
        ["Memory limit", x.memory_limit ? h("span", {}, `${bytes(x.memory)} of ${bytes(x.memory_limit)}`, meter(memory, 80, 92)) : "none"],
        ["CPU limit", x.cpu_limit ? `${Math.round(x.cpu_limit * 100)}% of a CPU` : "none"],
        ["Process limit", x.pids_limit ? `${x.pids} of ${x.pids_limit}` : "none"],
        ["Isolation", x.isolation || "none"],
        ["Restarts", { never: "never", "on-failure": "after a crash", always: "whenever it ends" }[x.policy]],
        ["Needs", x.needs.join(", ")],
        ["Runs as", x.user],
      ]));
      showTree().catch(() => {});
      if (x.state === shown) return;  // keep the buttons still while nothing changes
      shown = x.state;
      const go = (cmd) => () => act(cmd, { name });
      buttons.replaceChildren(...[
        !alive && button(x.state === "backoff" ? "Start now" : "Start", go("start"), "main"),
        x.state === "running" && button("Pause", go("pause")),
        x.state === "paused" && button("Resume", go("resume"), "main"),
        alive && button("Restart", go("restart")),
        (alive || x.state === "backoff" || x.state === "waiting") && button("Stop", go("stop")),
        !alive && !x.from_file && button("Remove", () => act("remove", { name }, `${name} removed`).then((r) => r && close())),
        button("Close", close),
      ].filter(Boolean));
    },
  };
}

export function logLine(line) { return h("p", {}, h("time", {}, clock(line.time)), line.text); }

export function runDialog() {
  const r = { restart: "on-failure" };
  const input = (key, props = {}) => h("input", { ...props, oninput: (e) => { r[key] = e.target.value.trim(); } });
  const error = h("p", { class: "full", style: { color: "var(--bad)" }, role: "alert" });
  const dialog = h("dialog", {}, h("h2", {}, "Start a program"), h("form", {
    onsubmit: async (e) => {
      e.preventDefault();
      try {
        await api("run", r);
        toast(`${r.name} started`);
        dialog.close();
        location.hash = "/services";
      } catch (problem) { error.textContent = problem.message; }
    },
  },
  h("div", { class: "grid" },
    h("label", { class: "field full" }, h("span", {}, "Command"), input("command_line", { required: true, placeholder: "python3 -m http.server 8000", autocomplete: "off" })),
    field("Name", input("name", { required: true, placeholder: "website", pattern: "[A-Za-z0-9_][A-Za-z0-9_.\\-]{0,30}", title: "Letters, digits, - _ and ., at most 31" })),
    field("Restart it", select([["on-failure", "after a crash"], ["always", "whenever it ends"], ["never", "never"]], "on-failure", (v) => { r.restart = v; })),
    field("Run as user", input("user", { placeholder: "you", autocomplete: "off" })),
    field("Memory limit", input("memory", { placeholder: "64M" })),
    field("CPU limit", input("cpu", { placeholder: "50%" })),
    field("Process limit", input("pids", { placeholder: "20" })),
    h("div", { class: "full" }, check("Isolate it: own processes, files in /tmp, network and hostname", false, (v) => { r.isolate = v; })),
    error),
  h("div", { class: "row" }, button("Cancel", () => dialog.close()), h("button", { type: "submit", class: "main" }, "Start"))));
  showDialog(dialog);
}

export function attachDialog(process) {
  const name = h("input", { value: process.name.replace(/[^A-Za-z0-9_.-]/g, "").slice(0, 31) });
  ask(`Let OS Nexus look after ${process.name}`, h("span", {}, "It keeps running as it is. When it ends, it is started again with the same command. ", field("Service name", name)),
    [["Attach and restart when it ends", () => act("attach", { name: name.value, pid: process.pid, restart: true }, `Attached to ${process.name}`), "main"]]);
}
