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
const opened = new Set(); // the machines whose containers are listed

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
    text = state.connected ? state.fixed : "The supervisor has lost the masters, so what you see may be out of date. Your containers keep running.";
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

  $("services").replaceChildren(...state.services.map(drawService));
  if (!state.services.length) {
    $("services").append(make("p", { class: "card empty" }, "Nothing runs yet. Add a service, or use atlas deploy."));
  }
  // The machines are drawn anew, so the button that had the focus is replaced: give it to the new one.
  const focused = document.activeElement && document.activeElement.dataset ? document.activeElement.dataset.machine : undefined;
  $("machines").replaceChildren(...state.machines.map(drawMachine));
  if (!state.machines.length) {
    $("machines").append(make("p", { class: "card empty" }, "There are no machines yet. Start a worker on one: atlas worker."));
  }
  const again = [...$("machines").querySelectorAll("button[data-machine]")].find((b) => b.dataset.machine === focused);
  if (again) {
    again.focus();
  }
  for (const name of opened) {
    if (!state.machines.some((m) => m.name === name)) {
      opened.delete(name);
    }
  }
  $("others").replaceChildren(...state.others.map(drawOther));
  $("others-part").hidden = !state.others.length;
}

const canChange = () => state.connected && !state.fixed && !saving;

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
    make("span", {}, `${c.id}: ${c.state}${c.health ? ", " + c.health : ""} on ${c.machine}` + (c.code === undefined ? "" : ` (exit code ${c.code})`) + (c.message && !c.ended ? ": " + c.message : "")),
    make("button", { class: "plain", onclick: () => openLogs(s.name, c) }, "Output"))));
}

function drawMachine(m, i) {
  const away = m.status !== "up";
  const use = (label, used, all, text) => make("div", { class: "use" }, `${text(used)} of ${text(all)} ${label}`,
    make("meter", { value: used, max: all || 1, "aria-label": label }));
  const count = `${m.containers} container${m.containers === 1 ? "" : "s"}`;
  const list = "containers-" + i;

  // A list that cannot be shown is closed, so that it does not open by itself later.
  if (away || !m.containers) {
    opened.delete(m.name);
  }
  const listed = opened.has(m.name);
  return make("div", { class: "card machine" + (away ? " away" : "") },
    make("div", {},
      make("div", { class: "name" }, m.name),
      make("div", { class: "about" }, away ? (m.status === "down" ? "not connected" : "lost; its containers are replaced elsewhere")
        : m.containers ? make("button", { class: "plain", "data-machine": m.name, "aria-expanded": String(listed), "aria-controls": list, onclick: () => toggle(m.name) }, count) : count),
      m.volumes.length ? make("div", { class: "about" }, "Volumes: " + m.volumes.join(", ")) : null,
      m.ports.length ? make("div", { class: "about" }, "Ports in use: " + m.ports.join(", ")) : null),
    use("CPUs", m.cpu_used, m.cpu, cores),
    use("memory", m.memory_used, m.memory, size),
    listed ? drawContainers(m.name, list) : null);
}

// Shows or hides the containers of a machine.
function toggle(name) {
  if (!opened.delete(name)) {
    opened.add(name);
  }
  draw();
}

// Lists the containers that run on a machine: the copies of services, then the others, each by its task ID.
function drawContainers(name, id) {
  const line = (label, t) => `${label}: ${t.image}, ${t.state}${t.health ? ", " + t.health : ""}` + (t.message ? ": " + t.message : "");
  const copies = state.services.flatMap((s) => s.copies.filter((c) => !c.ended && c.machine === name).map((c) => make("li", {},
    make("span", {}, line(c.id, c)),
    make("button", { class: "plain", onclick: () => openLogs(s.name, c) }, "Output"))));
  const others = state.others.filter((t) => t.machine === name).map((t) => make("li", {},
    make("span", {}, line(t.owner + "/" + t.id, t))));
  return make("ul", { class: "copies", id }, ...copies, ...others);
}

function drawOther(t) {
  return make("div", { class: "card" },
    make("div", { class: "name" }, t.owner + "/" + t.id),
    make("div", { class: "about" }, `${t.image}, ${t.state} on ${t.machine}`));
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
  ask(`Remove ${s.name}?`, "Its containers stop. What is in its volumes stays.", "Remove", () => save(s.name, null, base, false));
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
  $("logs-title").textContent = `Output of ${name} on ${copy.machine}`;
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
