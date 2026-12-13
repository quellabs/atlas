"""A manager for Atlas that runs jobs, each of them once.

    atlas manager batch -- python batch.py jobs.json results.txt

jobs.json is a list of them. Each is a task as in docs/managers.md, without a node:

    [{ "id": "job-1", "image": "busybox", "args": ["echo", "hello"], "cpu": 0.5, "memory": 67108864 }]

results.txt says where each job was started, and how it ended. It can be stopped and started at any
time. After the masters have lost everything (docs/recovery.md), a job whose container is gone is
written down as absent: how it ended is not known, so it is not run again. To run it again anyway,
delete its lines.
"""

import json
import os
import sys

jobs = {job["id"]: job for job in json.load(open(sys.argv[1]))}
results = open(sys.argv[2], "a+")
results.seek(0)
done = set()     # jobs that have ended
started_on = {}  # job -> node, for every job that was started
for line in results:
    words = line.split()
    if words[1] == "started":
        started_on[words[0]] = words[2]
    else:
        done.add(words[0])

me = None
ready = False       # we know everything about the cluster
recovering = False  # claims are refused until the recovery is done
nodes = {}          # where there may be room
listed = set()      # our tasks that the cluster knows of
claim = None        # the job and node that we wait for an answer about


def send(**message):
    print(json.dumps(message), flush=True)


def write(*words):
    """Writes a line to results.txt, and makes sure that it stays there."""
    print(*words, file=results, flush=True)
    os.fsync(results.fileno())


def record(task):
    """Writes down how a job ended. Only then may the cluster forget it."""
    if task["id"] in jobs and task["id"] not in done:
        write(task["id"], task["state"], task.get("exit_code", ""))
        done.add(task["id"])
    send(seen=task["id"])


def check_missing():
    """Looks for jobs that were started, but that the cluster does not know of. Only after the
    masters have lost everything can there be any. While their node is not up they are unknown, and
    may still come back. Once it is up, they are absent: the container is gone."""
    for job, node in started_on.items():
        if job in done or job in listed or nodes.get(node, {}).get("status") != "up":
            continue
        write(job, "absent")
        done.add(job)
        print(f"{job}: its container on {node} is gone, and how it ended is not known; it is not run again",
              file=sys.stderr, flush=True)


def start_next():
    """Claims a place for the next job, on the node with the most free memory."""
    global claim
    for job in jobs.values():
        if job["id"] in done or job["id"] in started_on:
            continue
        fit = [n for n in nodes.values() if n["status"] == "up"
               and n["free"]["cpu"] >= job["cpu"] and n["free"]["memory"] >= job["memory"]]
        if fit:
            node = max(fit, key=lambda n: n["free"]["memory"])["id"]
            claim = job["id"], node
            send(claim={"id": job["id"], "tasks": [{**job, "node": node}]})
            return


def answered(answer):
    """Handles the answer to our claim."""
    global claim, recovering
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


for line in sys.stdin:
    (kind, value), = json.loads(line).items()
    if kind == "start":  # everything follows, also after a lost connection
        me, ready, recovering, nodes, listed = value["id"], False, False, {}, set()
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
        break
    if ready and not claim and not recovering:
        start_next()
