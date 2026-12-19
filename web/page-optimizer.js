import { act, button, clock, facts, h, heading, panel } from "./kit.js";

const kWords = { error: "Problem", warning: "Warning", info: "For your information" };

export function adviceCard(a, brief = false) {
  return h("article", { class: `advice ${a.severity}` }, h("h3", {}, a.title), h("p", { class: "soft" }, a.evidence), brief ? null : h("p", {}, a.advice),
    a.button && !brief ? button(a.button, () => act(a.action.cmd, a.action, "Done. The advice disappears once it has worked."), "main") : null);
}

export default function optimizer() {
  const list = h("div", { class: "spaced" });
  let shown = null;
  return {
    element: h("div", { class: "spaced" },
      heading("Optimizer", "Watches how programs behave over time and suggests what to do. Nothing is changed unless you press a button."), list,
      panel("What it looks for", facts([
        ["Busy CPU", "above 70% of a CPU in every one of the last 15 seconds"],
        ["Memory leak", "memory that has grown along a straight line for at least 30 seconds, by more than 10 MB and 15%"],
        ["Crash loop", "a service that keeps failing, or has given up"],
        ["Close to a limit", "a service above 90% of its memory limit"],
        ["Zombies", "ended processes that their parent has not collected"],
        ["Whole system", "memory above 90%, twice as many tasks as CPUs, or less than 10% of the disk free"],
      ]))),
    live(message) {
      const now = JSON.stringify(message.advice.map((a) => [a.id, a.evidence, a.button]));
      if (now === shown) return;
      shown = now;
      list.replaceChildren(...(message.advice.length ? message.advice.map((a) => {
        const card = adviceCard(a);
        card.querySelector("h3").after(h("p", { class: "soft small" }, `${kWords[a.severity]}, since ${clock(a.since)}`));
        return card;
      }) : [h("p", { class: "panel empty" }, "No problems found. To see it at work, start a program that leaks memory: the command is nexus-demo leak 5.")]));
    },
  };
}
