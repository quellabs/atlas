"use strict";

// The web page of Atlas, which the masters serve to admins at /admin/. With TLS, people log in with an account; the master keeps
// their session in a cookie that scripts cannot read. Everything that comes from the cluster is put on the page as text, never as
// HTML.
//
// Services are not the masters' business: a supervisor reads them from its document, which an admin may change, and publishes how
// they are doing as its status (docs/web.md). The page changes a service by storing a changed document, and only if nobody else has
// changed it in the meantime; the supervisor does the rest when it reads it.

const POLL_MS = 2000;
const $ = (id) => document.getElementById(id);

// What a supervisor publishes, and the hash of no document, as the masters compute it (at_text_hash): a document is stored only
// over the one that it was made from.
const SERVICES_FORMAT = "atlas.services/1";
const NO_DOCUMENT = "cbf29ce484222325";

// The first line of a document that the page has written. atlas deploy looks for it, so that a file does not undo a change made
// here by accident (src/services/edit.c).
const MARK = "// Changed on the Atlas page at ";
const MARK_REST = " Keep this line: atlas deploy looks at it.";

let me = null;         // the account that has logged in; null without TLS, where nobody does
let state = null;      // as the masters last told
let shown = "";        // the same as text, to notice changes
let timer = 0;
let saving = false;    // a change is under way
let editing = null;    // { manager, name, base } of the service in the form; name is null for a new one
let message = "";      // what went wrong last, until it is replaced
let messageUntil = 0;
let suppliers = [];    // the managers that have services, as findSuppliers() makes them
const documents = new Map(); // manager ID -> { hash, text, json }, as the masters last gave it
const opened = new Set();    // the nodes whose tasks are listed
const inspected = new Set(); // the tasks whose details are open, as owner/id

/* ---- helpers ---- */

// Makes an element.
function make(tag, props, ...children) {
  const e = document.createElement(tag);
  for (const [key, value] of Object.entries(props || {})) {
    if (key === "class") {
      e.className = value;
    } else if (key === "onclick") {
      e.addEventListener("click", value);
    } else if (value === true) {
      e.setAttribute(key, "");
    } else if (value !== false && value !== undefined) {
      e.setAttribute(key, value);
    }
  }
  e.append(...children.filter((c) => c !== null));
  return e;
}

// Asks the masters something. Throws what is wrong, as text for the person, with the HTTP status.
async function call(url, body) {
  let response;
  const options = { headers: { "X-Atlas": "1" }, cache: "no-store" };
  if (body) {
    options.method = "POST";
    options.headers["Content-Type"] = "application/json";
    options.body = JSON.stringify(body);
  }
  try {
    response = await fetch(url, options);
  } catch {
    throw new Error("The master cannot be reached. Trying again.");
  }

  const text = await response.text();
  if (response.status === 401 && url !== "/admin/login") {
    showLogin();
  }
  if (!response.ok) {
    let why = text;
    try {
      why = JSON.parse(text).error;
    } catch { /* it is not JSON, so it is the text itself */ }
    throw Object.assign(new Error(why), { status: response.status });
  }
  return text;
}

// Shows what is wrong in the bar at the top.
function notice() {
  const text = Date.now() < messageUntil ? message : "";
  $("notice").hidden = !text;
  if ($("notice").textContent !== text) {
    $("notice").textContent = text;
  }
}

function complain(error, ms) {
  message = error.message;
  messageUntil = Date.now() + (ms || 8000);
  notice();
}

function setError(id, text) {
  $(id).textContent = text;
  $(id).hidden = !text;
  if (text) {
    $(id).scrollIntoView({ block: "nearest" });
  }
}

function size(bytes) {
  const mib = bytes / 1048576;
  return mib < 1024 ? Math.round(mib) + " MB" : (mib / 1024).toFixed(1) + " GB";
}

const cores = (milli) => (milli / 1000).toFixed(1).replace(/\.0$/, "");
const lines = (text) => text.split("\n").map((l) => l.trim()).filter((l) => l);
const plural = (n, one, more) => `${n} ${n === 1 ? one : more || one + "s"}`;

// Goes past a JSON string that starts at i. Returns where it ends.
function skipString(text, i) {
  let j = i + 1;
  while (j < text.length && text[j] !== '"') {
    j += text[j] === "\\" ? 2 : 1;
  }
  return j;
}

// Reads JSON as Atlas does in files that people write: with comments and trailing commas. Returns null if it is not valid.
function readLenient(text) {
  // First without the comments.
  let bare = "";
  for (let i = 0; i < text.length; i++) {
    if (text[i] === '"') {
      const end = skipString(text, i);
      bare += text.slice(i, end + 1);
      i = end;
    } else if (text.startsWith("//", i)) {
      const end = text.indexOf("\n", i);
      i = end < 0 ? text.length : end - 1;
    } else if (text.startsWith("/*", i)) {
      const end = text.indexOf("*/", i + 2);
      i = end < 0 ? text.length : end + 1;
    } else if (text[i] !== "﻿") {
      bare += text[i];
    }
  }

  // Then without a comma before the end of an object or list.
  let out = "";
  const closes = /\s*[}\]]/y;
  for (let i = 0; i < bare.length; i++) {
    if (bare[i] === '"') {
      const end = skipString(bare, i);
      out += bare.slice(i, end + 1);
      i = end;
      continue;
    }
    closes.lastIndex = i + 1;
    if (bare[i] !== "," || !closes.test(bare)) {
      out += bare[i];
    }
  }
  try {
    return JSON.parse(out);
  } catch {
    return null;
  }
}

/* ---- what there is ---- */

// Gets the state, and the documents that have changed since. A document that cannot be had now is tried again next time.
async function refresh() {
  clearTimeout(timer);
  try {
    const text = await call("/admin/state");
    state = JSON.parse(text);
    const changed = await fetchDocuments();
    if (text !== shown || changed) {
      shown = text;
      draw();
    }
    notice();
  } catch (e) {
    if (e.status !== 401) {
      complain(e, POLL_MS * 2);
    }
  }
  // Not while the form to log in shows: the page asks again once someone has.
  if (!document.hidden && !$("page").hidden) {
    timer = setTimeout(refresh, POLL_MS);
  }
}

// Gets each manager's document whose hash has changed, and forgets those that are gone. Returns whether any has changed.
async function fetchDocuments() {
  let changed = false;
  for (const id of documents.keys()) {
    if (!state.managers.some((m) => m.id === id && m.document)) {
      documents.delete(id);
      changed = true;
    }
  }
  for (const m of state.managers.filter((m) => m.document && documents.get(m.id)?.hash !== m.document)) {
    const d = JSON.parse(await call("/admin/document?manager=" + encodeURIComponent(m.id)));
    documents.set(m.id, { hash: d.hash, text: d.text, json: readLenient(d.text) });
    changed = true;
  }
  return changed;
}

function draw() {
  $("cluster").textContent = state.cluster === "atlas" ? "" : state.cluster;
  document.title = state.cluster + " – Atlas";
  suppliers = findSuppliers();

  const users = usage();
  $("whole").replaceChildren(...drawMachine());
  $("managers").replaceChildren(drawManagers(users));
  $("add").disabled = !suppliers.some(canChange);
  drawTaskManager();
  drawNodes();
}

// Every task that has not ended.
const running = () => state.tasks.filter((t) => !t.ended);

/* ---- the services ---- */

// What a manager has published of itself, if it is in a format that the page knows.
function statusOf(m) {
  try {
    const status = JSON.parse(m.published);
    return status && status.format === SERVICES_FORMAT ? status : null;
  } catch {
    return null;
  }
}

// The managers that have services: those that publish a services status, and those whose document describes services. The latter
// are known also while their manager is away, as the masters keep the document but not the status.
function findSuppliers() {
  const found = [];
  for (const m of state.managers.filter((m) => m.status !== "removed")) {
    const status = m.published ? statusOf(m) : null;
    const json = documents.get(m.id)?.json;
    const described = json && typeof json === "object" && json.services && typeof json.services === "object" && !Array.isArray(json.services);
    if (status || described) {
      found.push({ manager: m, status, json: described ? json : null, hash: m.document || NO_DOCUMENT });
    }
  }
  return found.map((s) => ({ ...s, services: servicesOf(s) }));
}

// The services of a manager: from its document, as that is what an admin changes, or else from its status, as when it reads its
// services from a file. Each with its copies, and how it is doing if the manager has said so of the document as it is now.
function servicesOf(s) {
  const current = s.status && s.manager.status === "connected" && (s.status.file || s.status.applied === (s.manager.document || ""));
  const told = new Map((s.status?.services || []).map((x) => [x.name, x]));
  const names = s.json ? Object.keys(s.json.services) : [...told.keys()];
  return names.map((name) => {
    const spec = s.json ? s.json.services[name] || {} : null;
    return {
      supplier: s,
      name,
      image: spec ? spec.image : told.get(name).image,
      count: spec ? spec.count ?? 1 : told.get(name).count,
      told: current ? told.get(name) || null : null,
      copies: state.tasks.filter((t) => t.owner === s.manager.id && t.group === name),
    };
  });
}

// Why what is stored is not, or not yet, in effect; or "".
function pending(s) {
  if (s.status?.file) {
    return `${s.manager.id} reads its services from a file, so they are changed there.`;
  }
  if (s.manager.status !== "connected") {
    return `${s.manager.id} is away: its tasks keep running, and it takes up changes when it is back.`;
  }
  if (!s.status) {
    return `Waiting for ${s.manager.id} to say how its services are doing.`;
  }
  if (s.status.applied === (s.manager.document || "")) {
    return "";
  }
  return s.status.refused ? `${s.manager.id} refused the latest change: ${s.status.refused}` : `Waiting for ${s.manager.id} to take up the latest change.`;
}

// Whether the services of a manager can be changed here: not while a change is under way, not when its manager reads them from a
// file, and not when its document is something else than services.
const canChange = (s) => !saving && !s.status?.file && (!!s.json || s.hash === NO_DOCUMENT);

/* ---- the overall machine ---- */

// One meter for all CPUs or all memory of the overall machine: how much there is, how much is used, and how much is free.
function meter(label, used, all, text) {
  const fill = make("span", {});
  fill.style.width = Math.min(100, 100 * used / (all || 1)) + "%"; // the page's Content-Security-Policy refuses style attributes
  return make("div", { class: "pool" },
    make("div", { class: "amount" }, make("strong", {}, text(all)), " " + label),
    make("div", { class: "bar", role: "meter", "aria-label": label, "aria-valuemin": "0", "aria-valuemax": String(all), "aria-valuenow": String(used) }, fill),
    make("div", { class: "about" }, `${text(used)} used, ${text(Math.max(all - used, 0))} free`));
}

// The workers' CPUs and memory added up, as one computer: only of nodes that are up, as only those can run tasks. Masters run no
// tasks, and are not nodes.
function drawMachine() {
  const up = state.nodes.filter((n) => n.status === "up");
  const sum = (key) => up.reduce((total, n) => total + n[key], 0);
  const tasks = running().length;
  const words = [...new Set(state.nodes.map((n) => n.status))].filter((w) => w !== "up").map((w) => `${state.nodes.filter((n) => n.status === w).length} ${w}`);
  const nodes = plural(state.nodes.length, "node") + (!state.nodes.length ? "" : words.length ? `: ${up.length} up, ${words.join(", ")}` : up.length === 1 ? ", up" : ", all up");

  return [
    make("div", { class: "pools" },
      meter("CPUs", sum("cpu_used"), sum("cpu"), cores),
      meter("memory", sum("memory_used"), sum("memory"), size)),
    make("div", { class: "about" }, `${plural(tasks, "running task")} · ${nodes}`),
  ];
}

/* ---- the managers ---- */

// Every manager that the cluster knows, and "cli" if people have started tasks, in the order of their IDs: whether it is connected,
// and what its running tasks use.
function usage() {
  const user = (id, status) => ({ id, status, tasks: 0, cpu: 0, memory: 0 });
  const all = new Map(state.managers.map((m) => [m.id, user(m.id, m.status)]));
  for (const t of running()) {
    const u = all.get(t.owner) || all.set(t.owner, user(t.owner, null)).get(t.owner);
    u.tasks++;
    u.cpu += t.cpu * 1000;
    u.memory += t.memory;
  }
  return new Map([...all.entries()].sort((a, b) => a[0].localeCompare(b[0])));
}

// Whether a manager is connected to the leader, away or removed; "cli" is people, not a manager.
function standing(u) {
  if (u.status === null) {
    return make("td", { class: "gone" }, "started by hand");
  }
  return make("td", { class: u.status === "away" ? "stuck" : u.status === "removed" ? "gone" : "well" }, u.status);
}

// Every manager that the cluster knows, also without tasks, and what part of the overall machine its running tasks use. What people
// started by hand is in a row of its own.
function drawManagers(users) {
  const head = make("tr", {}, ...["Manager", "Status", "Tasks", "CPUs", "Memory"].map((h) => make("th", { scope: "col" }, h)));
  const rows = [...users.values()].sort((a, b) => (a.status === null) - (b.status === null)).map((u) => make("tr", {},
    make("th", { scope: "row" }, u.id),
    standing(u),
    make("td", {}, String(u.tasks)),
    make("td", {}, cores(u.cpu)),
    make("td", {}, size(u.memory))));
  return make("div", { class: "card" }, make("table", { class: "users" }, make("thead", {}, head), make("tbody", {}, ...rows)));
}

/* ---- the tasks: services and the others ---- */

// What the list shows: every service, also without copies, and every task that is not a copy of one. The tools above the list
// choose which, and in what order.
function drawList() {
  const text = $("task-search").value.trim().toLowerCase();
  const which = $("task-state").value;
  const services = suppliers.flatMap((s) => s.services);
  const copies = new Set(services.flatMap((v) => v.copies));
  const items = [
    ...services.filter((v) => serviceWanted(v, which, text)).map((v) => ({ service: v, ...sums(v.copies.filter((t) => !t.ended)) })),
    ...state.tasks.filter((t) => !copies.has(t) && wanted(t, which) && found(t, text)).map((t) => ({ task: t })),
  ];

  const sort = SORTS[$("task-sort").value];
  items.sort((a, b) => sort(fact(a), fact(b)) || fact(a).owner.localeCompare(fact(b).owner) || fact(a).name.localeCompare(fact(b).name));
  if (!items.length) {
    return [make("p", { class: "card empty" }, services.length || state.tasks.length ? "Nothing is like that." : "Nothing runs, and there are no services.")];
  }
  return [make("div", { class: "card" }, make("ul", { class: "rows" }, ...items.flatMap((i) => i.service ? drawService(i.service) : drawRow(i.task, true))))];
}

// What tasks claim together.
function sums(tasks) {
  return { cpu: tasks.reduce((all, t) => all + t.cpu, 0), memory: tasks.reduce((all, t) => all + t.memory, 0) };
}

// What a row is sorted by.
function fact(i) {
  if (i.task) {
    return { name: i.task.group || i.task.id, owner: i.task.owner, node: i.task.node, state: i.task.state, cpu: i.task.cpu, memory: i.task.memory };
  }
  return { name: i.service.name, owner: i.service.supplier.manager.id, node: "", state: i.service.told?.kind || "", cpu: i.cpu, memory: i.memory };
}

// Whether a service is listed: when it or one of its copies is searched for, and, if the tools ask for copies in some state, when it
// has such a copy. A service with no copies is a service all the same.
function serviceWanted(v, which, text) {
  const named = !text || [v.name, v.image || "", v.supplier.manager.id].some((s) => s.toLowerCase().includes(text));
  if (!named && !v.copies.some((t) => found(t, text))) {
    return false;
  }
  return which === "live" || which === "all" || v.copies.some((t) => wanted(t, which));
}

// Whether a task is in the state that the tools ask for. A task that is claimed has not started yet.
function wanted(t, which) {
  if (which === "all") {
    return true;
  }
  if (which === "live" || which === "ended") {
    return t.ended === (which === "ended");
  }
  return which === "starting" ? t.state === "claimed" || t.state === "starting" : t.state === which;
}

// Whether a task's ID, manager, group, image or node contains what is searched for.
const found = (t, text) => !text || [t.id, t.owner, t.group, t.image, t.node].some((s) => s.toLowerCase().includes(text));

// The orders that the tools offer. Use goes from most to least.
const SORTS = {
  name: (a, b) => a.name.localeCompare(b.name),
  owner: (a, b) => a.owner.localeCompare(b.owner),
  node: (a, b) => a.node.localeCompare(b.node),
  state: (a, b) => a.state.localeCompare(b.state),
  cpu: (a, b) => b.cpu - a.cpu,
  memory: (a, b) => b.memory - a.memory,
};

// How a service is doing, in a few words: as its manager says, or as far as the page can tell when it says nothing of what is stored
// now. During an update the old copies run on, and only the new ones count.
function describe(v) {
  const t = v.told;
  if (!t) {
    return { kind: "busy", text: `${v.copies.filter((c) => c.state === "running").length} running, ${v.count} wanted` };
  }
  if (t.kind === "well") {
    return { kind: "well", text: t.count === 0 ? "switched off" : `${t.running} of ${t.count} running` };
  }
  if (t.text === "updating") {
    return { kind: "busy", text: `updating: ${t.running} of ${t.count} replaced` };
  }
  return { kind: t.kind, text: `${t.running} of ${t.count} running: ` + t.text.replace("; see atlas logs", "; see the logs of its copies") };
}

// A service: its name, manager and image, how it is doing, and what can be done with it; then its copies, each as any other task.
function drawService(v) {
  const doing = describe(v);
  const why = pending(v.supplier);
  const off = !canChange(v.supplier);
  const live = v.copies.filter((t) => !t.ended);
  const step = (by, sign, label) => make("button", {
    class: "step", disabled: off || v.count + by < 0, "aria-label": label + " " + v.name, onclick: () => setCount(v, v.count + by),
  }, sign);

  const row = make("li", { class: "service" },
    make("div", {},
      make("div", { class: "name" }, v.name),
      make("div", { class: "about" }, `Service of ${v.supplier.manager.id} · ${v.image || "no image"}`),
      make("div", { class: "about" }, `${plural(live.length, "copy", "copies")} · ${cores(sums(live).cpu * 1000)} CPUs, ${size(sums(live).memory)} claimed`),
      make("div", { class: "state " + doing.kind }, doing.text),
      why ? make("div", { class: "about" }, why) : null),
    make("div", { class: "count" },
      step(-1, "–", "One copy less of"),
      make("output", { "aria-label": "Copies wanted" }, String(v.count)),
      step(1, "+", "One copy more of")),
    make("div", { class: "actions" },
      make("button", { disabled: off, onclick: () => openForm(v.supplier, v.name) }, "Change"),
      make("button", { disabled: off, onclick: () => restart(v) }, "Restart"),
      make("button", { disabled: off, onclick: () => remove(v) }, "Remove")));
  const listed = v.copies.filter((t) => wanted(t, $("task-state").value));
  return [row, ...listed.flatMap((t) => drawRow(t, false))];
}

// How a task is doing, in a few words.
const condition = (t) => t.state + (t.health ? ", " + t.health : "") + (t.code === undefined ? "" : ` (exit code ${t.code})`);

// One task: its ID, which opens its details, where it runs and how it is doing, and what can be done with it. Every task can be
// done the same with, whoever it belongs to.
function drawRow(t, full) {
  const key = t.owner + "/" + t.id;
  const open = inspected.has(key);
  const row = make("li", { class: "trow" + (full ? "" : " copy") },
    make("button", { class: "plain id", "data-task": key, "aria-expanded": String(open), onclick: () => inspect(key) }, full ? key : t.id),
    make("span", { class: "where" }, `${t.node} · ${condition(t)}`),
    make("span", { class: "actions" },
      make("button", { class: "opens", "aria-label": `Logs of ${key}`, onclick: () => openLogs(t) }, "Logs"),
      t.ended ? null : make("button", { disabled: t.state === "stopping", "aria-label": `Stop ${key}`, onclick: () => stopTask(t) }, "Stop")));
  return open ? [row, make("li", { class: "details" }, drawDetails(t))] : [row];
}

// All that the masters know of a task.
function drawDetails(t) {
  const facts = [
    ["Task", t.id],
    ["Belongs to", t.owner],
    ["Group", t.group || "none"],
    ["Image", t.image],
    ["Node", t.node],
    ["State", condition(t)],
    ["Last message", t.message],
    ["Claimed", `${cores(t.cpu * 1000)} CPUs, ${size(t.memory)}`],
    ["Ports", t.ports.join(", ")],
  ];
  return make("dl", {}, ...facts.filter(([, value]) => value).flatMap(([name, value]) => [make("dt", {}, name), make("dd", {}, value)]));
}

// Opens or closes the details of a task.
function inspect(key) {
  if (!inspected.delete(key)) {
    inspected.add(key);
  }
  drawTaskManager(key);
}

// Draws the list anew. The button that had the focus keeps it, as the page is drawn every few seconds; the details of a task that
// has gone are forgotten.
function drawTaskManager(focus) {
  const active = document.activeElement && document.activeElement.dataset ? document.activeElement.dataset.task : undefined;
  $("tasks").replaceChildren(...drawList());
  const again = [...$("tasks").querySelectorAll("button[data-task]")].find((b) => b.dataset.task === (focus || active));
  if (again) {
    again.focus();
  }
  for (const key of inspected) {
    if (!state.tasks.some((t) => t.owner + "/" + t.id === key)) {
      inspected.delete(key);
    }
  }
}

// Stops a task, as atlas stop does. Its manager decides what happens next: it may start another one.
function stopTask(t) {
  ask(`Stop ${t.owner}/${t.id}?`, t.owner === "cli" ? "Its container is stopped." : `Its container is stopped. ${t.owner} decides whether to start another.`, "Stop", async () => {
    await call("/admin/stop", { owner: t.owner, id: t.id });
    await refresh();
  });
}

/* ---- the nodes that make up the cluster ---- */

function drawNodes() {
  // The nodes are drawn anew, so the button that had the focus is replaced: give it to the new one.
  const focused = document.activeElement && document.activeElement.dataset ? document.activeElement.dataset.node : undefined;
  $("nodes").replaceChildren(...state.nodes.map(drawNode));
  if (!state.nodes.length) {
    $("nodes").append(make("p", { class: "card empty" }, "There are no nodes yet. Start a worker on a machine: atlas worker."));
  }
  const again = [...$("nodes").querySelectorAll("button[data-node]")].find((b) => b.dataset.node === focused);
  if (again) {
    again.focus();
  }
  for (const name of opened) {
    if (!state.nodes.some((n) => n.name === name)) {
      opened.delete(name);
    }
  }
}

// Why a node is not up. A lost node's tasks are lost: their managers decide what to do about them.
const away = {
  down: "not connected; its tasks count as running until it is back, or lost after a minute",
  lost: "lost, and its tasks with it. Their managers decide whether to start them elsewhere",
  unverified: "unverified: its containers are taken over once an admin trusts it (atlas nodes trust)",
  removed: "removed",
};

function drawNode(n, i) {
  const gone = n.status !== "up";
  const use = (label, used, all, text) => make("div", { class: "use" }, `${text(used)} of ${text(all)} ${label}`,
    make("meter", { value: used, max: all || 1, "aria-label": label }));
  const count = plural(n.tasks, "task");
  const list = "tasks-" + i;

  // A list that cannot be shown is closed, so that it does not open by itself later.
  if (gone || !n.tasks) {
    opened.delete(n.name);
  }
  const listed = opened.has(n.name);
  return make("div", { class: "card node" + (gone ? " away" : "") },
    make("div", {},
      make("div", { class: "name" }, n.name),
      make("div", { class: "about" }, gone ? away[n.status] || n.status
        : n.tasks ? make("button", { class: "plain", "data-node": n.name, "aria-expanded": String(listed), "aria-controls": list, onclick: () => toggle(n.name) }, count) : count),
      n.volumes.length ? make("div", { class: "about" }, "Volumes: " + n.volumes.join(", ")) : null,
      Object.keys(n.attributes).length ? make("div", { class: "about" }, "Attributes: " + Object.entries(n.attributes).map(([k, v]) => `${k}=${v}`).join(", ")) : null,
      n.ports.length ? make("div", { class: "about" }, "Ports in use: " + n.ports.join(", ")) : null),
    use("CPUs", n.cpu_used, n.cpu, cores),
    use("memory", n.memory_used, n.memory, size),
    listed ? drawTasks(n.name, list) : null);
}

// Shows or hides the tasks of a node.
function toggle(name) {
  if (!opened.delete(name)) {
    opened.add(name);
  }
  draw();
}

// Lists the tasks that run on a node, each by its manager and task ID.
function drawTasks(name, id) {
  const line = (t) => `${t.owner}/${t.id}: ${t.image}, ${t.state}${t.health ? ", " + t.health : ""}` + (t.message ? ": " + t.message : "");
  return make("ul", { class: "copies", id }, ...running().filter((t) => t.node === name).map((t) => make("li", {},
    make("span", {}, line(t)),
    make("button", { class: "opens", "aria-label": `Logs of ${t.owner}/${t.id}`, onclick: () => openLogs(t) }, "Logs"))));
}

/* ---- changing services ---- */

// The first line of what the page writes, with the time in UTC.
const mark = () => MARK + new Date().toISOString().slice(0, 19).replace("T", " ") + (me ? " UTC by " + me + "." : " UTC.") + MARK_REST;

// Changes a manager's document: apply() gets a copy of its description to change. It is stored only over the one with the hash base,
// which the admin was looking at, so that nobody's change is lost. Its manager takes it up when it reads it; if it is away, that
// waits, and the page says so.
async function change(s, base, apply) {
  const description = s.json ? structuredClone(s.json) : { services: {} };
  apply(description);
  const text = mark() + "\n" + JSON.stringify(description, null, 2) + "\n";
  saving = true;
  draw();
  try {
    await call("/admin/document", { manager: s.manager.id, base, text });
    if (s.manager.status !== "connected") {
      complain(new Error(`Stored. ${s.manager.id} is away, so it takes effect when it is back.`));
    }
  } catch (e) {
    throw e.status === 409 ? new Error("Someone else has changed the services in the meantime. Look at them again, and try again.") : e;
  } finally {
    saving = false;
    shown = "";
    await refresh();
  }
}

async function setCount(v, count) {
  try {
    await change(v.supplier, v.supplier.hash, (d) => {
      d.services[v.name] = { ...d.services[v.name], count };
    });
  } catch (e) {
    complain(e);
  }
}

// Asks whether to go on.
function ask(title, text, yes, action) {
  $("ask-title").textContent = title;
  $("ask-text").textContent = text;
  $("ask-yes").textContent = yes;
  $("ask-yes").onclick = async () => {
    $("ask").close();
    try {
      await action();
    } catch (e) {
      complain(e);
    }
  };
  $("ask").showModal();
}

function remove(v) {
  const base = v.supplier.hash;
  ask(`Remove ${v.name}?`, "Its copies stop. What is in its volumes stays.", "Remove", () => change(v.supplier, base, (d) => {
    delete d.services[v.name];
  }));
}

// A restart is a change to the service, so that its manager replaces the copies as with any other change. It is in the description,
// so it is not lost while the manager is away.
function restart(v) {
  const base = v.supplier.hash;
  ask(`Restart ${v.name}?`, v.count > 1 ? "Its copies are replaced one at a time." : "It is away for a moment.", "Restart", () => change(v.supplier, base, (d) => {
    d.services[v.name] = { ...d.services[v.name], restarted: new Date().toISOString() };
  }));
}

/* ---- the form ---- */

const healthCommand = (h) => {
  const command = h && typeof h === "object" && !Array.isArray(h) ? h.command : h;
  return Array.isArray(command) ? command.join(" ") : command || "";
};

// What each field shows of a service.
const fields = {
  image: (s) => s.image || "",
  count: (s) => s.count ?? "",
  cpu: (s) => s.cpu ?? "",
  memory: (s) => s.memory ?? "",
  ports: (s) => (s.ports || []).join("\n"),
  mounts: (s) => (s.mounts || []).join("\n"),
  env: (s) => Object.entries(s.env || {}).map(([k, v]) => k + "=" + v).join("\n"),
  args: (s) => (s.args || []).join("\n"),
  health: (s) => healthCommand(s.health),
};

// Opens the form for a service of a manager, or for a new one when name is null. A new one goes to the first manager whose services
// can be changed, unless the admin chooses another.
function openForm(s, name) {
  const choices = suppliers.filter(canChange);
  const supplier = s || choices[0];
  editing = { manager: supplier.manager.id, name, base: supplier.hash };
  const service = name ? supplier.json.services[name] || {} : {};
  $("edit-title").textContent = name ? "Change " + name : "Add a service";
  $("name-part").hidden = !!name;
  $("f-name").required = !name;
  $("f-name").value = "";
  $("manager-part").hidden = !!name || choices.length < 2;
  $("f-manager").replaceChildren(...choices.map((c) => make("option", { value: c.manager.id }, c.manager.id)));
  $("f-manager").value = supplier.manager.id;
  for (const [key, text] of Object.entries(fields)) {
    $("f-" + key).value = text(service);
  }

  // A part with more than one line in it cannot be shown one on each line.
  $("f-args").disabled = (service.args || []).some((a) => a.includes("\n") || a !== a.trim() || !a);
  $("f-env").disabled = Object.values(service.env || {}).some((v) => v.includes("\n"));
  $("more").open = ["mounts", "env", "args", "health"].some((key) => $("f-" + key).value);
  setError("edit-error", "");
  $("edit").showModal();
}

// What a field says, in the way that the description wants it.
function read(key) {
  const text = $("f-" + key).value;
  const trimmed = text.trim();
  if (!trimmed) {
    return undefined;
  }
  switch (key) {
    case "count":
    case "cpu":
      return Number(trimmed);
    case "ports":
    case "mounts":
    case "args":
      return lines(text);
    case "env":
      return Object.fromEntries(text.split(/\r?\n/).filter((l) => l.trim()).map((l) => {
        const at = l.indexOf("=");
        if (at < 1) {
          throw new Error(`"${l.trim()}" is not NAME=VALUE.`);
        }
        return [l.slice(0, at).trim(), l.slice(at + 1)];
      }));
    default:
      return trimmed;
  }
}

// Reads the form. What has not been touched stays exactly as it is, and so do settings that the form does not show.
function readForm(old) {
  const service = { ...old };
  for (const [key, text] of Object.entries(fields)) {
    if ($("f-" + key).value === String(text(old))) {
      continue;
    }
    const value = read(key);
    if (value === undefined) {
      delete service[key];
    } else if (key === "health" && old.health && typeof old.health === "object" && !Array.isArray(old.health)) {
      service.health = { ...old.health, command: value };
    } else {
      service[key] = value;
    }
  }
  return service;
}

// Saves the form. A new service may not take the name of one that there is; whether the rest is valid, its manager decides when it
// reads it, and the page shows what it says.
async function saveForm() {
  const manager = editing.name ? editing.manager : $("f-manager").value;
  const s = suppliers.find((x) => x.manager.id === manager);
  const name = editing.name || $("f-name").value.trim();
  const old = editing.name && s.json ? s.json.services[name] || {} : {};
  if (!editing.name && s.json && s.json.services[name]) {
    throw new Error(`There is a service ${name} already.`);
  }
  const service = readForm(old);
  if (!service.image) {
    throw new Error("A service needs an image.");
  }
  await change(s, editing.name ? editing.base : s.hash, (d) => {
    d.services[name] = service;
  });
}

$("edit-form").addEventListener("submit", async (event) => {
  event.preventDefault();
  setError("edit-error", "");
  try {
    await saveForm();
    $("edit").close();
  } catch (e) {
    setError("edit-error", e.message);
  }
});

$("add").addEventListener("click", () => openForm(null, null));

/* ---- output ---- */

// The logs of any task: the last lines that its container has written, which the master asks its node for, as atlas logs does.
function openLogs(t) {
  const task = encodeURIComponent(t.owner) + "/" + encodeURIComponent(t.id);
  showLogs(`Logs of ${t.owner}/${t.id} on ${t.node}`, async () => JSON.parse(await call("/admin/logs?task=" + task)).output);
}

// Shows the last lines that a container has written, which read() gets; they can be read again.
function showLogs(title, read) {
  const load = async () => {
    const box = $("logs-text");
    $("logs-again").disabled = true;
    try {
      box.textContent = await read() || "It has written nothing yet.";
    } catch (e) {
      box.textContent = e.message;
    }
    $("logs-again").disabled = false;
    box.scrollTop = box.scrollHeight;
  };
  $("logs-title").textContent = title;
  $("logs-text").textContent = "…";
  $("logs-again").onclick = load;
  $("logs").showModal();
  load();
}

/* ---- the rest ---- */

// The tools above the list change only what it shows.
for (const id of ["task-search", "task-state", "task-sort"]) {
  $(id).addEventListener(id === "task-search" ? "input" : "change", () => drawTaskManager());
}

/* ---- logging in ---- */

// Shows the form to log in, in place of the page, which stops asking the masters.
function showLogin() {
  clearTimeout(timer);
  timer = 0;
  me = null;
  state = null;
  shown = "";
  documents.clear();
  document.querySelectorAll("dialog[open]").forEach((d) => d.close());
  $("page").hidden = true;
  $("who").hidden = true;
  $("login").hidden = false;
  $("l-password").value = "";
  $("l-name").focus();
}

// Shows the page, for the account that has logged in, or for nobody without TLS.
function showPage(account) {
  me = account;
  $("who-name").textContent = account || "";
  $("who").hidden = !account;
  $("login").hidden = true;
  $("page").hidden = false;
  refresh();
}

$("login-form").addEventListener("submit", async (event) => {
  event.preventDefault();
  setError("login-error", "");
  const button = event.submitter;
  button.disabled = true;
  try {
    const text = await call("/admin/login", { name: $("l-name").value.trim(), password: $("l-password").value });
    $("l-password").value = "";
    showPage(JSON.parse(text).account);
  } catch (e) {
    setError("login-error", e.message);
  }
  button.disabled = false;
});

$("logout").addEventListener("click", async () => {
  try {
    await call("/admin/logout", {});
  } catch { /* the session is gone either way */ }
  showLogin();
});

// Asks who has logged in: nobody yet shows the form, which call() does.
async function start() {
  try {
    showPage(JSON.parse(await call("/admin/me")).account);
  } catch (e) {
    if (e.status !== 401) {
      complain(e, POLL_MS * 2);
      setTimeout(start, POLL_MS);
    }
  }
}

document.querySelectorAll("[data-close]").forEach((b) => b.addEventListener("click", () => b.closest("dialog").close()));
document.addEventListener("visibilitychange", () => document.hidden || $("page").hidden || refresh());
start();
