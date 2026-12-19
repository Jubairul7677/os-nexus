import { api, field, h, heading, panel, select } from "./kit.js";
import { eventItem } from "./page-overview.js";
import { logLine } from "./page-services.js";

export default function logs(app) {
  let source = "", level = "all";
  const body = h("div"), choice = h("div");
  let list = null, names = "";

  const wanted = (e) => level === "all" || e.level === "error" || (level === "warning" && e.level === "warning");
  async function show() {
    app.followLog(source);
    if (!source) {
      list = h("ul", { class: "events" }, app.events.filter(wanted).reverse().map(eventItem));
      return body.replaceChildren(list);
    }
    list = h("div", { class: "log", style: { height: "min(38rem, 70vh)" }, tabindex: 0, "aria-label": `Output of ${source}` });
    body.replaceChildren(list);
    try {
      const { lines } = await api("logs", { name: source, count: 500 });
      list.replaceChildren(...(lines.length ? lines.map(logLine) : [h("p", { class: "soft" }, "It has not written anything yet.")]));
      list.scrollTop = list.scrollHeight;
    } catch (error) { list.textContent = error.message; }
  }
  show();
  return {
    element: h("div", { class: "spaced" },
      heading("Logs", "What happened, newest first, and what each service has written. The same text is kept in files, see events.log and history.csv in the log directory."),
      h("div", { class: "form" }, choice, field("Show", select([["all", "everything"], ["warning", "warnings and errors"], ["error", "errors only"]], level, (v) => { level = v; show(); }))),
      panel(null, body)),
    live(message) {
      const now = message.services.map((x) => x.name).join(" ");
      if (now === names && choice.firstChild) return;
      names = now;
      choice.replaceChildren(field("Source", select([["", "Events"], ...message.services.map((x) => [x.name, `Output of ${x.name}`])], source, (v) => { source = v; show(); })));
    },
    event(e) { if (!source && wanted(e)) list.prepend(eventItem(e)); },
    output(line) {
      if (line.service !== source) return;
      const atEnd = list.scrollHeight - list.scrollTop - list.clientHeight < 30;
      list.append(logLine(line));
      if (atEnd) list.scrollTop = list.scrollHeight;
    },
  };
}
