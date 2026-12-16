"use strict";

// The web page of Atlas. Everything that comes from the cluster is put on the
// page as text, never as HTML.

const POLL_MS = 2000;
const $ = (id) => document.getElementById(id);

let state = null;      // as the supervisor last told
let shown = "";        // the same as text, to notice changes
let timer = 0;
let saving = false;    // a change is under way
let editing = null;    // the service in the form, or null for a new one
let editBase = "";     // what the description was when the form was opened
let message = "";      // what went wrong last, until it is replaced
let messageUntil = 0;
const opened = new Set(); // the nodes whose tasks are listed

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

// Asks the supervisor something. Throws what is wrong, as text for the person.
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
    throw new Error("The supervisor cannot be reached. Trying again.");
  }

  const text = await response.text();
  if (response.status === 401) {
    const why = JSON.parse(text);
    $("set-password").textContent = "atlas password" + (why.id && why.id !== "services" ? " " + why.id : "");
    show(why.password ? "login" : why.connected === false ? "" : "no-password");
    throw new Error(why.connected === false ? "The supervisor has no connection to the masters yet." : "");
  }
  if (!response.ok) {
    let why = text;
    try {
      why = JSON.parse(text).error;
    } catch { /* it is not JSON, so it is the text itself */ }
    throw new Error(why);
  }
  return text;
}

// Shows one of the parts of the page.
function show(part) {
  for (const id of ["login", "no-password", "page"]) {
    $(id).hidden = id !== part;
  }
  $("menu").hidden = part !== "page";
  if (part === "login" && document.activeElement === document.body) {
    $("password").focus();
  }
  if (part !== "page") {
    shown = "";
    document.querySelectorAll("dialog[open]").forEach((d) => d.close());
  }
}

// Shows what is wrong in the bar at the top.
function notice() {
  let text = Date.now() < messageUntil ? message : "";
  if (!text && state && !$("page").hidden) {
    text = state.connected ? state.fixed : "The supervisor has lost the masters, so what you see may be out of date. Your tasks keep running.";
  }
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

/* ---- what there is ---- */

async function refresh() {
  clearTimeout(timer);
  try {
    const text = await call("/api/state");
    state = JSON.parse(text);
    show("page");
    if (text !== shown) {
      shown = text;
      draw();
    }
    notice();
  } catch (e) {
    if (e.message) {
      complain(e, POLL_MS * 2);
    }
  }
  if (!document.hidden) {
    timer = setTimeout(refresh, POLL_MS);
  }
}

function draw() {
  $("cluster").textContent = state.cluster === "atlas" ? "" : state.cluster;
  document.title = state.cluster + " – Atlas";
  $("add").disabled = !canChange();

  const users = usage();
  $("whole").replaceChildren(...drawMachine());
  $("managers").replaceChildren(drawManagers(users));
  $("tasks").replaceChildren(...drawRunning(users));
  drawNodes();
}

const canChange = () => state.connected && !state.fixed && !saving;

/* ---- the overall machine ---- */

// Every task that has not ended: the copies of services, and the others.
const running = () => [...state.services.flatMap((s) => s.copies.filter((c) => !c.ended)), ...state.others];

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
  const nodes = `${state.nodes.length} node${state.nodes.length === 1 ? "" : "s"}` + (!state.nodes.length ? "" : words.length ? `: ${up.length} up, ${words.join(", ")}` : up.length === 1 ? ", up" : ", all up");

  return [
    make("div", { class: "pools" },
      meter("CPUs", sum("cpu_used"), sum("cpu"), cores),
      meter("memory", sum("memory_used"), sum("memory"), size)),
    make("div", { class: "about" }, `${tasks} running task${tasks === 1 ? "" : "s"} · ${nodes}`),
  ];
}

/* ---- the managers ---- */

// Every manager that the cluster knows, and "cli" if people have started tasks, in the order of their IDs: whether it is connected,
// and what its running tasks use.
function usage() {
  const user = (id, status) => ({ id, status, tasks: 0, cpu: 0, memory: 0 });
  const all = new Map(state.managers.map((m) => [m.id, user(m.id, m.status)]));
  if (!all.has(state.id)) {
    all.set(state.id, user(state.id, "away")); // this supervisor, before the master has told it anything
  }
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
  const word = u.status + (u.id === state.id ? "; it serves this page" : "");
  return make("td", { class: u.status === "away" ? "stuck" : u.status === "removed" ? "gone" : "well" }, word);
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

/* ---- the tasks ---- */

// What runs, and where: every service, as one with its copies and their nodes, also when none runs, as it is changed here; then every
// other task that runs, with its manager and node.
function drawRunning(users) {
  const others = [...state.others].sort((a, b) => a.owner.localeCompare(b.owner) || a.id.localeCompare(b.id));
  const list = [...state.services.map(drawService), ...others.map((t) => drawOther(t, users.get(t.owner)))];
  if (!list.length) {
    return [make("p", { class: "card empty" }, "Nothing runs yet. Add a service, or use atlas deploy.")];
  }
  return list;
}

// What a service is doing, in a few words. During an update the old copies run on, and only the new ones count.
function describe(s) {
  if (s.kind === "well") {
    return s.count === 0 ? "switched off" : `${s.running} of ${s.count} running`;
  }
  if (s.text === "updating") {
    return `updating: ${s.running} of ${s.count} replaced`;
  }
  return `${s.running} of ${s.count} running: ` + s.text.replace("; see atlas logs", "; see its output below");
}

function drawService(s) {
  const off = !canChange();
  const step = (by, sign, label) => make("button", {
    class: "step", disabled: off || s.count + by < 0, "aria-label": label + " " + s.name, onclick: () => setCount(s, s.count + by),
  }, sign);
  const summary = describe(s);

  return make("div", { class: "card service" },
    make("div", {},
      make("div", { class: "name" }, s.name),
      make("div", { class: "about" }, s.image),
      make("div", { class: "about" }, "Manager: " + state.id),
      make("div", { class: "state " + s.kind }, summary)),
    make("div", { class: "count" },
      step(-1, "–", "One copy less of"),
      make("output", { "aria-label": "Copies" }, String(s.count)),
      step(1, "+", "One copy more of")),
    make("div", { class: "actions" },
      make("button", { disabled: off, onclick: () => openForm(s.name) }, "Change"),
      make("button", { disabled: !state.connected, onclick: () => restart(s) }, "Restart"),
      make("button", { disabled: off, onclick: () => remove(s) }, "Remove")),
    drawCopies(s));
}

// Lists the copies that run; or if none does, the last one that has ended.
function drawCopies(s) {
  let copies = s.copies.filter((c) => !c.ended);
  if (!copies.length && s.kind === "stuck") {
    copies = s.copies.filter((c) => c.ended).slice(-1);
  }
  if (!copies.length) {
    return null;
  }
  return make("ul", { class: "copies" }, ...copies.map((c) => make("li", {},
    make("span", {}, `${c.id}: ${c.state}${c.health ? ", " + c.health : ""} on ${c.node}` + (c.code === undefined ? "" : ` (exit code ${c.code})`) + (c.message && !c.ended ? ": " + c.message : "")),
    make("button", { class: "plain", onclick: () => openLogs(s.name, c) }, "Output"))));
}

// A task that is not a copy of a service, with the manager it belongs to; or "cli", if people started it.
function drawOther(t, u) {
  return make("div", { class: "card" },
    make("div", { class: "name" }, t.id),
    make("div", { class: "about" }, `${t.image}, ${t.state}${t.health ? ", " + t.health : ""} on ${t.node}` + (t.message ? ": " + t.message : "")),
    make("div", { class: "about" }, u.status === null ? "Started by hand (cli)" : "Manager: " + u.id));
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

// Why a node is not up. A lost node's tasks are lost: the supervisor starts its copies elsewhere, and other managers decide about theirs.
const away = {
  down: "not connected; its tasks count as running until it is back, or lost after a minute",
  lost: "lost, and its tasks with it. The supervisor starts its copies on other nodes; other managers decide about their own tasks",
  unverified: "unverified: its containers are taken over once an admin trusts it (atlas nodes trust)",
  removed: "removed",
};

function drawNode(n, i) {
  const gone = n.status !== "up";
  const use = (label, used, all, text) => make("div", { class: "use" }, `${text(used)} of ${text(all)} ${label}`,
    make("meter", { value: used, max: all || 1, "aria-label": label }));
  const count = `${n.tasks} task${n.tasks === 1 ? "" : "s"}`;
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

// Lists the tasks that run on a node: the copies of services, then the others, each by its task ID.
function drawTasks(name, id) {
  const line = (label, t) => `${label}: ${t.image}, ${t.state}${t.health ? ", " + t.health : ""}` + (t.message ? ": " + t.message : "");
  const copies = state.services.flatMap((s) => s.copies.filter((c) => !c.ended && c.node === name).map((c) => make("li", {},
    make("span", {}, line(c.id, c)),
    make("button", { class: "plain", onclick: () => openLogs(s.name, c) }, "Output"))));
  const others = state.others.filter((t) => t.node === name).map((t) => make("li", {},
    make("span", {}, line(t.owner + "/" + t.id, t))));
  return make("ul", { class: "copies", id }, ...copies, ...others);
}

/* ---- changing things ---- */

// Saves a service, or with null removes it.
async function save(name, service, base, isNew) {
  saving = true;
  draw();
  try {
    await call("/api/service", { name, service, base, new: isNew });
  } finally {
    saving = false;
    shown = "";
    await refresh();
  }
}

async function setCount(s, count) {
  try {
    await save(s.name, { ...state.description[s.name], count }, state.base, false);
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

function remove(s) {
  const base = state.base;
  ask(`Remove ${s.name}?`, "Its copies stop. What is in its volumes stays.", "Remove", () => save(s.name, null, base, false));
}

function restart(s) {
  ask(`Restart ${s.name}?`, s.count > 1 ? "Its copies are replaced one at a time." : "It is away for a moment.", "Restart", async () => {
    await call("/api/restart", { name: s.name });
    await refresh();
  });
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

function openForm(name) {
  editing = name;
  editBase = state.base;
  const service = name ? state.description[name] : {};
  $("edit-title").textContent = name ? "Change " + name : "Add a service";
  $("name-part").hidden = !!name;
  $("f-name").required = !name;
  $("f-name").value = "";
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

// Reads the form. What has not been touched stays exactly as it is, and so do
// settings that the form does not show.
function readForm() {
  const old = editing ? state.description[editing] || {} : {};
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

$("edit-form").addEventListener("submit", async (event) => {
  event.preventDefault();
  setError("edit-error", "");
  try {
    await save(editing || $("f-name").value.trim(), readForm(), editBase, !editing);
    $("edit").close();
  } catch (e) {
    setError("edit-error", e.message);
  }
});

$("add").addEventListener("click", () => openForm(null));

/* ---- output ---- */

function openLogs(name, copy) {
  const load = async () => {
    const box = $("logs-text");
    $("logs-again").disabled = true;
    try {
      box.textContent = await call("/api/logs?task=" + encodeURIComponent(copy.id)) || "It has written nothing yet.";
    } catch (e) {
      box.textContent = e.message;
    }
    $("logs-again").disabled = false;
    box.scrollTop = box.scrollHeight;
  };
  $("logs-title").textContent = `Output of ${name} on ${copy.node}`;
  $("logs-text").textContent = "…";
  $("logs-again").onclick = load;
  $("logs").showModal();
  load();
}

/* ---- the rest ---- */

$("login-form").addEventListener("submit", async (event) => {
  event.preventDefault();
  setError("login-error", "");
  try {
    await call("/api/login", { password: $("password").value });
    $("password").value = "";
    await refresh();
  } catch (e) {
    setError("login-error", e.message);
  }
});

$("logout").addEventListener("click", async () => {
  try {
    await call("/api/logout", {});
  } catch (e) {
    complain(e);
  }
  refresh();
});

document.querySelectorAll("[data-close]").forEach((b) => b.addEventListener("click", () => b.closest("dialog").close()));
document.addEventListener("visibilitychange", () => document.hidden || refresh());
refresh();
