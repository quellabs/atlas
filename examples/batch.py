"""A manager for Atlas that runs jobs, each of them once.

    atlas manager batch -- python batch.py jobs.json results.txt

jobs.json is a list of them. Each is a task as in docs/managers.md, without a node:

    [{ "id": "job-1", "image": "busybox", "args": ["echo", "hello"], "cpu": 0.5, "memory": 67108864 }]

How they ended goes to results.txt. It can be stopped and started at any time.
"""

import json
import os
import sys

jobs = {job["id"]: job for job in json.load(open(sys.argv[1]))}
results = open(sys.argv[2], "a+")
results.seek(0)
done = {line.split()[0] for line in results}

me = None
ready = False    # we know everything about the cluster
nodes = {}       # where there may be room
started = set()  # jobs that have a container, or had one
claim = None     # the job and node that we wait for an answer about


def send(**message):
    print(json.dumps(message), flush=True)


def record(task):
    """Writes down how a job ended. Only then may the cluster forget it."""
    if task["id"] in jobs and task["id"] not in done:
        print(task["id"], task["state"], task.get("exit_code", ""), file=results, flush=True)
        os.fsync(results.fileno())
        done.add(task["id"])
    send(seen=task["id"])


def start_next():
    """Claims a place for the next job, on the node with the most free memory."""
    global claim
    for job in jobs.values():
        if job["id"] in done or job["id"] in started:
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
    global claim
    job, node = claim
    claim = None
    if answer["accepted"]:
        started.add(job)
    elif answer["reason"] in ("invalid", "exists"):  # trying again will not help
        sys.exit(f"{job}: {answer['message']}")
    else:
        nodes.pop(node, None)  # until something changes there


for line in sys.stdin:
    (kind, value), = json.loads(line).items()
    if kind == "start":  # everything follows, also after a lost connection
        me, ready, nodes = value["id"], False, {}
    elif kind == "ready":
        ready = True
    elif kind == "node":
        nodes[value["id"]] = value
    elif kind == "task" and value["owner"] == me:
        started.add(value["id"])
        if value["ended"]:
            record(value)
    elif kind == "claim":
        answered(value)

    if ready and jobs.keys() <= done:
        break
    if ready and not claim:
        start_next()
