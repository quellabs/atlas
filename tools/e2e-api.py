"""A manager of the end-to-end test, which uses the manager API over TLS.

It checks a master's certificate as every manager does (docs/setup.md): against
the cluster's CA and the name atlas-master, whatever address it connects to.

  e2e-api.py tls ADDR MANAGER WORKER   tries what a manager may and may not do
  e2e-api.py probe ADDR MANAGER        says whether that master leads, or where it sends managers
  e2e-api.py hold ADDR MANAGER SECS    subscribes, and prints what comes
  e2e-api.py wrong ADDR MANAGER        makes mistakes, and prints how each is answered
  e2e-api.py run ADDRS MANAGER TASK [wait]
                                       claims a place for one task, as a manager that
                                       decides on nodes does, and prints what becomes of it

ADDR is one master's API address, as in a manager's settings. ADDRS are those
of all masters, separated by commas: the test may have stopped some.
"""
import http.client
import json
import os
import socket
import ssl
import sys
import time

NAME = "atlas-master"
PATH = "/api/v1/manager"


def context(folder, cert=True):
    """The TLS settings of a manager whose certificate is in a folder."""
    ctx = ssl.create_default_context(cafile=os.path.join(folder, "ca.pem"))
    if cert:
        ctx.load_cert_chain(os.path.join(folder, "cert.pem"), os.path.join(folder, "key.pem"))
    return ctx


def connect(addr, ctx, name=NAME, timeout=10):
    """A connection to a master, checked by the name in its certificate."""
    host, port = addr.rsplit(":", 1)
    conn = http.client.HTTPConnection(host, int(port), timeout=timeout)
    conn.sock = ctx.wrap_socket(socket.create_connection((host, int(port)), timeout=timeout), server_hostname=name)
    return conn


def post(addr, ctx, body, stream="", name=NAME, timeout=10):
    """Sends a request, of JSON or of text as it is; returns the response,
    still open. A stream waits longer: there is a heartbeat every 15 seconds."""
    conn = connect(addr, ctx, name, timeout)
    headers = {"Content-Type": "application/json"}
    if stream:
        headers["Atlas-Stream-Id"] = stream
    conn.request("POST", PATH, body if isinstance(body, str) else json.dumps(body), headers)
    return conn.getresponse()


def refused(what):
    """Whether something fails as it should: the connection is not made."""
    try:
        what()
    except (OSError, ssl.SSLError, http.client.HTTPException):
        return "refused"
    return "allowed"


def plain(addr):
    """Asks without TLS."""
    host, port = addr.rsplit(":", 1)
    conn = http.client.HTTPConnection(host, int(port), timeout=10)
    conn.request("POST", PATH, '{"subscribe":{"id":"x"}}')
    conn.getresponse().read()


def told_everything(r, managers=None):
    """Reads what a stream says the cluster is, nodes, tasks and managers,
    until it says that this was everything. Whether each manager is connected,
    away or removed goes into managers, if given."""
    for _ in range(100000):
        line = r.readline()
        if not line:
            return False
        event = json.loads(line)
        if event == {"ready": {}}:
            return True
        if "manager" in event and managers is not None:
            managers[event["manager"]["id"]] = event["manager"]["status"]
    return False


def last_code(r):
    """Reads a stream up to its last event, and tells its code."""
    try:
        for line in r:
            (kind, value), = json.loads(line).items()
            if kind == "error":
                return value.get("code")
    except (OSError, http.client.HTTPException):
        return "lost"
    return "none"


def tls(addr, manager, worker):
    """Tries what a manager may and may not do; prints one line for each."""
    ctx = context(manager)
    print("plain:", refused(lambda: plain(addr)))
    print("nocert:", refused(lambda: post(addr, context(manager, False), {"subscribe": {}}).read()))
    print("address-name:", refused(lambda: post(addr, ctx, {"subscribe": {}}, name=addr.rsplit(":", 1)[0]).read()))

    r = post(addr, ctx, {"subscribe": {}})
    first = json.loads(r.readline()) if r.status == 200 else {}
    sub = first.get("subscribed", {})
    print("subscribe:", r.status, sub.get("id"))
    print("masters:", "none" if "masters" not in sub else sub["masters"])
    history = sub.get("history", [])
    whole = len(history) == sub.get("generation", -1) + 1 and history[-1:] == [sub.get("instance")]
    print("history:", "whole" if whole else history, len(history))
    managers = {}
    print("ready:", told_everything(r, managers) if r.status == 200 else False)
    print("managers:", " ".join(f"{k}={v}" for k, v in sorted(managers.items())))

    print("other-id:", post(addr, ctx, {"subscribe": {"id": "someone-else"}}).status)
    print("call:", post(addr, ctx, {"document": "e2e"}, sub.get("stream", "")).status)
    print("worker:", post(addr, context(worker), {"subscribe": {}}).status)

    # The same instance again, and then a new one.
    again = post(addr, ctx, {"subscribe": {"epoch": sub.get("epoch")}})
    print("again:", again.status, last_code(r))
    print("newer:", post(addr, ctx, {"subscribe": {}}).status, last_code(again))


def probe(addr, manager):
    """Asks one master for a stream that it does not have: the leader says
    so, and another sends the manager on to the leader."""
    r = post(addr, context(manager), {})
    print("leads" if r.status == 404 else f"{r.status} {r.getheader('Location', '')}")


def get(addr, manager, path):
    """Asks a master for something, with a manager's certificate, and prints
    the status and the answer."""
    conn = connect(addr, context(manager))
    conn.request("GET", path)
    r = conn.getresponse()
    print(r.status, r.read().decode())


def hold(addr, manager, secs):
    """Subscribes at a master, following it to the leader, and prints every
    line until the stream ends or the time is up."""
    ctx = context(manager)
    for _ in range(4):
        r = post(addr, ctx, {"subscribe": {}}, timeout=30)
        if r.status != 307:
            break
        addr = r.getheader("Location").split("//", 1)[1].split("/", 1)[0]
    print("status:", r.status, flush=True)
    end = time.time() + float(secs)
    while time.time() < end:
        try:
            line = r.readline()
        except (OSError, http.client.HTTPException):
            break
        if not line:
            break
        print(line.decode().strip(), flush=True)
    print("ended", flush=True)


def wrong(addr, manager):
    """Makes mistakes in calls, and prints how each is answered: at once, or
    by an event on the stream, which is printed too."""
    ctx = context(manager)
    r = post(addr, ctx, {"subscribe": {}}, timeout=30)
    stream = json.loads(r.readline())["subscribed"]["stream"]
    told_everything(r)
    calls = (("notjson", "oops"),
             ("noimage", {"claim": {"id": 7, "tasks": [{"id": "x", "node": "e2e-1"}]}}),
             ("nonode", {"claim": {"id": 8, "tasks": [{"id": "x", "node": "nowhere", "image": "x"}]}}),
             ("execute", {"execute": {"seq": 9, "node": "e2e-1", "task": {"id": "y", "image": "x"}}}),
             ("nolog", {"log": {"task": "nothing"}}))
    for name, body in calls:
        a = post(addr, ctx, body, stream)
        print(f"{name}: {a.status} {a.read().decode().strip()}", flush=True)

    # The answers to what was taken come on the stream.
    waiting = {"claim", "log"}
    for _ in range(10000):
        line = r.readline()
        kind = next(iter(json.loads(line)), "") if line else ""
        if kind in waiting:
            print("event:", line.decode().strip(), flush=True)
            waiting.discard(kind)
        if not line or not waiting:
            break


def subscribe(addrs, ctx):
    """Subscribes as a new instance, at the first master that lets it in,
    following it to the leader. Returns the stream, or None."""
    for addr in addrs.split(","):
        try:
            for _ in range(4):
                r = post(addr, ctx, {"subscribe": {}}, timeout=30)
                if r.status != 307:
                    break
                addr = r.getheader("Location").split("//", 1)[1].split("/", 1)[0]
        except (OSError, http.client.HTTPException):
            continue
        if r.status == 200:
            return addr, r
    return None, None


def size(text):
    """Bytes, from a number of them or such as "64m"."""
    if isinstance(text, int):
        return text
    units = {"k": 1 << 10, "m": 1 << 20, "g": 1 << 30}
    return int(text[:-1]) * units[text[-1]] if text[-1] in units else int(text)


def fits(node, task):
    """Whether a node, as the stream tells it, can take a task."""
    volumes = [m.split(":")[0] for m in task.get("mounts", [])]
    ports = [p.split(":")[0] + ("/udp" if "/udp" in p else "") for p in task.get("ports", [])]
    free = node.get("free", {})
    return (node.get("status") == "up" and all(v in node.get("volumes", []) for v in volumes)
            and not any(p in node.get("ports", []) for p in ports)
            and free.get("cpu", 0) >= task["cpu"] and free.get("memory", 0) >= size(task["memory"]))


def tell(task):
    """Prints what has become of a task, as atlas execute and atlas stop do."""
    line = f"{task['owner']}/{task['id']} on {task['node']}: {task['state']}"
    if task["state"] == "exited":
        line += f" with code {task.get('exit_code')}"
    if task.get("message"):
        line += f" ({task['message']})"
    print(line, flush=True)


def run(addrs, manager, task, wait=""):
    """Claims a place for a task: on its node, or else on the one with the most
    free memory that can take it. Prints what becomes of it until it runs, or
    with wait until it has ended; the exit status is then its code."""
    task = {"cpu": 0.1, "memory": "64m", **json.loads(task)}
    addr, r = subscribe(addrs, context(manager))
    if not r:
        print("no master let this manager in")
        return 1
    stream = json.loads(r.readline())["subscribed"]["stream"]
    nodes = {}
    for line in iter(r.readline, b""):
        event = json.loads(line)
        if "node" in event:
            nodes[event["node"]["id"]] = event["node"]
        if "ready" in event:
            break

    # Chooses a node, as a manager does: none fits, and nothing is claimed.
    if "node" not in task:
        room = sorted((n for n in nodes.values() if fits(n, task)), key=lambda n: n["free"]["memory"])
        if not room:
            print("no connected node has room for this task, and the volumes and free ports it needs")
            return 1
        task["node"] = room[-1]["id"]
    post(addr, context(manager), {"claim": {"id": 1, "tasks": [task]}}, stream).read()
    return follow(r, task["id"], wait)


def follow(r, task, wait):
    """Reads the stream for the answer to the claim, and what becomes of the
    task."""
    for line in iter(r.readline, b""):
        event = json.loads(line)
        if "claim" in event and not event["claim"].get("accepted"):
            print("claim rejected:", event["claim"].get("message", ""), flush=True)
            return 1
        t = event.get("task")
        if not t or t["id"] != task:
            continue
        tell(t)
        if t.get("ended"):
            return t.get("exit_code", 1) if t["state"] == "exited" else 1
        if t["state"] == "running" and not wait:
            return 0
    print("the stream ended")
    return 1


if __name__ == "__main__":
    mode, args = sys.argv[1], sys.argv[2:]
    sys.exit({"tls": tls, "probe": probe, "get": get, "hold": hold, "wrong": wrong, "run": run}[mode](*args))
