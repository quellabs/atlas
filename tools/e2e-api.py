"""A manager of the end-to-end test, which uses the manager API over TLS.

It checks a master's certificate as every manager does (docs/setup.md): against
the cluster's CA and the name atlas-master, whatever address it connects to.

  e2e-api.py tls ADDR MANAGER WORKER   tries what a manager may and may not do
  e2e-api.py probe ADDR MANAGER        says whether that master leads, or where it sends managers
  e2e-api.py hold ADDR MANAGER SECS    subscribes, and prints what comes
  e2e-api.py wrong ADDR MANAGER        makes mistakes, and prints how each is answered

ADDR is one master's API address, as in a manager's settings.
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


def told_everything(r):
    """Reads what a stream says the cluster is, nodes and tasks, until it says
    that this was everything."""
    for _ in range(100000):
        line = r.readline()
        if not line:
            return False
        if json.loads(line) == {"ready": {}}:
            return True
    return False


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
    print("ready:", told_everything(r) if r.status == 200 else False)

    print("other-id:", post(addr, ctx, {"subscribe": {"id": "someone-else"}}).status)
    print("call:", post(addr, ctx, {"document": "e2e"}, sub.get("stream", "")).status)
    print("worker:", post(addr, context(worker), {"subscribe": {}}).status)


def probe(addr, manager):
    """Asks one master for a stream that it does not have: the leader says
    so, and another sends the manager on to the leader."""
    r = post(addr, context(manager), {})
    print("leads" if r.status == 404 else f"{r.status} {r.getheader('Location', '')}")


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


if __name__ == "__main__":
    mode, args = sys.argv[1], sys.argv[2:]
    {"tls": tls, "probe": probe, "hold": hold, "wrong": wrong}[mode](*args)
