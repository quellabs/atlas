"""A manager for Atlas that runs jobs, each of them once.

    atlas manager --create-config batch [--master ADDR]
    python batch.py batch jobs.json results.txt

The first makes the folder batch: the manager's certificate, and its config.json with its ID and the
master it reaches. The second runs the manager with that folder. It talks to the master's API
(docs/managers.md) over HTTPS, and is started and stopped however you like: Atlas does not. With
atlas dev, which has no certificates, a folder with only {"id": "batch"} in its config.json will do.

jobs.json is a list of them. Each is a task as in docs/managers.md, without a node:

    [{ "id": "job-1", "image": "busybox", "args": ["echo", "hello"], "cpu": 0.5, "memory": 67108864 }]

results.txt says where each job was started, and how it ended. It can be stopped and started at any
time. After the masters have lost everything (docs/recovery.md), a job whose container is gone is
written down as absent: how it ended is not known, so it is not run again. To run it again anyway,
delete its lines.
"""

import http.client
import json
import os
import socket
import ssl
import sys
import time

PATH = "/api/v1/manager"
MASTER_NAME = "atlas-master"  # in every master's certificate, whatever its address
DEFAULT_MASTER = "127.0.0.1:7401"
SILENCE = 45                  # seconds; the master sends something every 15

folder = sys.argv[1]
config = json.load(open(os.path.join(folder, "config.json")))
tls = None  # without "tls", plain HTTP, which a master takes only on its own machine (atlas dev)
if "tls" in config:
    certs = os.path.join(folder, config["tls"])
    tls = ssl.create_default_context(cafile=os.path.join(certs, "ca.pem"))
    tls.load_cert_chain(os.path.join(certs, "cert.pem"), os.path.join(certs, "key.pem"))

jobs = {job["id"]: job for job in json.load(open(sys.argv[2]))}
results = open(sys.argv[3], "a+")
results.seek(0)
done = set()     # jobs that have ended
started_on = {}  # job -> node, for every job that was started
for line in results:
    words = line.split()
    if words[1] == "started":
        started_on[words[0]] = words[2]
    else:
        done.add(words[0])

me = config["id"]
epoch = 0           # of this instance; kept when it subscribes again
leader = None       # the API address of the master that leads
stream = None       # the ID of our subscription, which calls name
ready = False       # we know everything about the cluster
recovering = False  # claims are refused until the recovery is done
nodes = {}          # where there may be room
listed = set()      # our tasks that the cluster knows of
claim = None        # the job and node that we wait for an answer about
claims = 0          # the last claim's ID: a number, new for each claim of this instance


def log(*words):
    print(*words, file=sys.stderr, flush=True)


# ---- talking to the master ----

def post(addr, body, headers=None, timeout=10):
    """Sends a request to a master; returns the response, still open. The master is checked by its
    certificate: signed by the cluster's CA, for the name atlas-master."""
    host, port = addr.rsplit(":", 1)
    host = host.strip("[]")
    conn = http.client.HTTPConnection(host, int(port), timeout=timeout)
    if tls:
        conn.sock = tls.wrap_socket(socket.create_connection((host, int(port)), timeout=timeout),
                                    server_hostname=MASTER_NAME)
    conn.request("POST", PATH, json.dumps(body), {"Content-Type": "application/json", **(headers or {})})
    return conn.getresponse()


def error_of(response):
    """The code and message of a refusal: {"error": {"code", "message"}}."""
    try:
        error = json.loads(response.read())["error"]
        return error.get("code", ""), error.get("message", "")
    except (ValueError, KeyError, TypeError):
        return "", f"the master answered {response.status}"


def subscribe():
    """Subscribes at the master in config.json, which sends us on to the leader. Returns the stream,
    or None to try again later."""
    global leader
    body = {"id": me, "standby": True, **({"epoch": epoch} if epoch else {})}
    addr = config.get("master", DEFAULT_MASTER)
    for _ in range(4):
        response = post(addr, {"subscribe": body}, timeout=SILENCE)
        if response.status != 307:
            break
        addr = response.getheader("Location").split("//", 1)[1].split("/", 1)[0]
    leader = addr
    if response.status == 200:
        return response

    code, message = error_of(response)
    if code == "busy":
        log("another instance of this manager is active; standing by")
    elif code in ("fenced", "denied"):
        sys.exit(f"the master refused this manager: {message}")
    else:
        log(f"the master refused this manager: {message}; trying again")
    return None


def call(body):
    """Sends a call. What becomes of it comes on the stream; returns the code and message if it is
    refused at once, or None."""
    try:
        response = post(leader, body, {"Atlas-Stream-Id": stream})
    except (OSError, http.client.HTTPException) as e:
        return "lost", str(e)  # the stream will end too
    if response.status == 202:
        response.read()
        return None
    return error_of(response)


# ---- the jobs ----

def write(*words):
    """Writes a line to results.txt, and makes sure that it stays there."""
    print(*words, file=results, flush=True)
    os.fsync(results.fileno())


def record(task):
    """Writes down how a job ended. Only then may the cluster forget it."""
    if task["id"] in jobs and task["id"] not in done:
        write(task["id"], task["state"], task.get("exit_code", ""))
        done.add(task["id"])
    call({"seen": task["id"]})


def check_missing():
    """Looks for jobs that were started, but that the cluster does not know of. Only after the
    masters have lost everything can there be any. While their node is not up they are unknown, and
    may still come back. Once it is up, they are absent: the container is gone."""
    for job, node in started_on.items():
        if job in done or job in listed or nodes.get(node, {}).get("status") != "up":
            continue
        write(job, "absent")
        done.add(job)
        log(f"{job}: its container on {node} is gone, and how it ended is not known; it is not run again")


def start_next():
    """Claims a place for the next job, on the node with the most free memory."""
    global claim, claims
    for job in jobs.values():
        if job["id"] in done or job["id"] in started_on:
            continue
        fit = [n for n in nodes.values() if n["status"] == "up"
               and n["free"]["cpu"] >= job["cpu"] and n["free"]["memory"] >= job["memory"]]
        if not fit:
            continue
        node = max(fit, key=lambda n: n["free"]["memory"])["id"]
        claims += 1
        claim = job["id"], node
        refused = call({"claim": {"id": claims, "tasks": [{**job, "node": node}]}})
        if refused and refused[0] == "invalid":  # trying again will not help
            sys.exit(f"{job['id']}: {refused[1]}")
        if refused:
            claim = None  # it is tried again when something changes
        return


def answered(answer):
    """Handles the answer to our claim."""
    global claim, recovering
    if not claim or answer["id"] != claims:
        return
    job, node = claim
    claim = None
    if answer["accepted"]:
        write(job, "started", node)
        started_on[job] = node
    elif answer["reason"] == "recovering":  # the cluster says when it is done
        recovering = True
    elif answer["reason"] in ("invalid", "exists"):  # trying again will not help
        sys.exit(f"{job}: {answer['message']}")
    else:
        nodes.pop(node, None)  # until something changes there


def handle(kind, value):
    """Handles an event of the stream. Returns False once every job has ended."""
    global stream, epoch, ready, recovering, nodes, listed, claim
    if kind == "subscribed":  # everything follows, also after a lost connection
        stream, epoch = value["stream"], value["epoch"]
        ready, recovering, nodes, listed, claim = False, False, {}, set(), None
        log(f"subscribed at {leader}")
    elif kind == "error":  # the last event of the stream
        if value["code"] in ("fenced", "denied"):
            sys.exit(f"the master ended the stream: {value['message']}")
        raise ConnectionError(value["message"])
    elif kind == "ready":
        ready = True
    elif kind == "recovery":
        recovering = value["state"] == "recovering"
    elif kind == "node":
        nodes[value["id"]] = value
    elif kind == "task" and value["owner"] == me:
        listed.add(value["id"])
        started_on.setdefault(value["id"], value["node"])
        if value["ended"]:
            record(value)
    elif kind == "claim":
        answered(value)

    if ready:
        check_missing()
    if ready and jobs.keys() <= done:
        return False
    if ready and not claim and not recovering:
        start_next()
    return True


def follow(response):
    """Reads the stream until every job has ended. Returns False if it ends before that."""
    for line in response:
        (kind, value), = json.loads(line).items()
        if not handle(kind, value):
            return True
    return False


while True:
    try:
        response = subscribe()
        if response and follow(response):
            break
        if response:
            log("the master ended the stream; subscribing again")
    except (OSError, http.client.HTTPException) as e:
        log(f"lost the master: {e}; subscribing again")
    time.sleep(2)
