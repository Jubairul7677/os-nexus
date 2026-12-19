// The frame around the pages: navigation, the live connection, and which page is open.
import { api, h, hasToken, heading, openStream, debounce } from "./kit.js";
import overview from "./page-overview.js";
import services from "./page-services.js";
import { processes, tree } from "./page-processes.js";
import optimizer from "./page-optimizer.js";
import logs from "./page-logs.js";
import scheduling from "./page-scheduling.js";
import memory from "./page-memory.js";
import deadlocks from "./page-deadlocks.js";
import sync from "./page-sync.js";

const groups = [
  ["This computer", { overview: ["Overview", overview], services: ["Services", services], processes: ["Processes", processes],
                      tree: ["Process tree", tree], optimizer: ["Optimizer", optimizer], logs: ["Logs", logs] }],
  ["Algorithm labs", { scheduling: ["Scheduling", scheduling], memory: ["Memory", memory], deadlocks: ["Deadlocks", deadlocks], sync: ["Synchronization", sync] }],
];
const pages = Object.assign({}, ...groups.map(([, list]) => list));

const main = document.getElementById("main"), rail = document.getElementById("rail");
const adviceCount = h("span", { class: "count", hidden: true });
const link = h("p", { class: "link" }, "Connecting");
const links = {};

// What every page can use. `live` is the latest status message.
const app = { live: null, moments: [], events: [], followLog, go: (name) => { location.hash = `/${name}`; } };
let current = null, log = "";

const handlers = {
  connected(yes) {
    link.className = yes ? "link" : "link lost";
    link.textContent = yes ? `Live from ${location.host}` : "Connection lost, trying again";
    if (yes) refresh();
  },
  live(message) {
    app.live = message;
    if (message.moment) {
      app.moments.push(message.moment);
      if (app.moments.length > 120) app.moments.shift();
    }
    const count = message.advice.filter((a) => a.severity !== "info").length;
    adviceCount.hidden = !count;
    adviceCount.textContent = count;
    current?.live?.(message);
  },
  event(event) {
    app.events.push(event);
    if (app.events.length > 500) app.events.shift();
    current?.event?.(event);
    refresh();
  },
  output(line) { current?.output?.(line); },
};
// Between two samples, an event is the sign that something has changed.
const refresh = debounce(async () => {
  try {
    const message = await api("status");
    delete message.moment;
    handlers.live(message);
  } catch { /* the stream reports lost connections */ }
}, 80);

function followLog(service) {
  if (service === log) return;
  log = service;
  openStream(handlers, log);
}

function show() {
  const name = location.hash.match(/^#\/([a-z]+)$/)?.[1];
  const [title, page] = pages[name] ?? pages.overview;
  current?.close?.();
  followLog("");
  for (const [key, element] of Object.entries(links)) key === (pages[name] ? name : "overview") ? element.setAttribute("aria-current", "page") : element.removeAttribute("aria-current");
  document.title = `${title} | OS Nexus`;
  current = page(app);
  main.replaceChildren(...[current.element].flat());
  if (app.live) current.live?.(app.live);
  scrollTo(0, 0);
}

async function begin() {
  if (!hasToken()) {
    main.append(heading("Open the dashboard with its full address", "The address contains a key, so that no other program can control your processes. Run this in a terminal and open the address it prints:"), h("pre", { class: "panel" }, "nexus dashboard"));
    return;
  }
  rail.append(h("a", { class: "brand", href: "#/overview" }, "OS Nexus"), groups.map(([title, list]) => [
    h("h2", {}, title),
    h("ul", { style: { "list-style": "none" } }, Object.entries(list).map(([key, [name]]) => {
      links[key] = h("a", { class: "page", href: `#/${key}` }, name, key === "optimizer" ? adviceCount : null);
      return h("li", {}, links[key]);
    })),
  ]).flat().reduce((all, item) => (all.append(item), all), document.createDocumentFragment()), link);
  try {
    const [status, history, events] = await Promise.all([api("status"), api("history"), api("events", { count: 300 })]);
    app.live = status;
    app.moments = history.moments;
    app.events = events.events;
  } catch (error) {
    main.append(heading("The dashboard cannot reach nexusd", error.message));
    return;
  }
  addEventListener("hashchange", () => { show(); main.focus({ preventScroll: true }); });
  openStream(handlers);
  show();
}
begin();
