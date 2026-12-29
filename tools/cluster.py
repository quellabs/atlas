"""What the tests of a running cluster share: masters that are the real program, simulated workers, and a
manager that uses the API as any other does. For cluster-load.py, test-network.py and test-disk.py."""

import collections
import http.client
import json
import os
import socket
import ssl
import subprocess
import sys
import threading
import time

NAME = "atlas-master"
PATH = "/api/v1/manager"
PER_PROCESS = 250  # simulated workers
WINDOW = 32        # claims that wait for an answer


# ---- the manager API ----

class Connection(http.client.HTTPConnection):
    """A connection to a master, that is made again when needed."""

    def __init__(self, addr, tls, timeout):
        host, port = addr.rsplit(":", 1)
        super().__init__(host, int(port), timeout=timeout)
        self.tls = tls

    def connect(self):
        raw = socket.create_connection((self.host, self.port), timeout=self.timeout)
        raw.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.sock = self.tls.wrap_socket(raw, server_hostname=NAME)


def tls_of(folder):
    tls = ssl.create_default_context(cafile=os.path.join(folder, "ca.pem"))
    tls.load_cert_chain(os.path.join(folder, "cert.pem"), os.path.join(folder, "key.pem"))
    return tls


def subscribe(addrs, tls, epoch):
    """Subscribes at the leader; returns its address and the stream, or None if none leads yet."""
    body = json.dumps({"subscribe": {"epoch": epoch} if epoch else {}})
    for addr in addrs:
        try:
            for _ in range(3):
                conn = Connection(addr, tls, 60)
                conn.request("POST", PATH, body, {"Content-Type": "application/json"})
                r = conn.getresponse()
                if r.status != 307:
                    break
                addr = r.getheader("Location").split("//", 1)[1].split("/", 1)[0]
        except (OSError, http.client.HTTPException):
            continue
        if r.status == 200:
            return addr, r
    return None


class Manager:
    """The manager that owns all tasks. A thread reads its stream; the rest waits for what it saw."""

    def __init__(self, addrs, folder, may_lose=False):
        self.addrs, self.tls = addrs, tls_of(folder)
        self.may_lose = may_lose             # whether losing a node is part of the test
        self.changed = threading.Condition()
        self.epoch, self.leader, self.stream, self.ready = 0, None, None, False
        self.nodes, self.tasks = {}, {}      # as the stream tells: id -> status, id -> state
        self.ever_lost = set()               # nodes that were declared lost
        self.waiting, self.asked = {}, {}    # claims without an answer; when each task was claimed
        self.answers, self.running = [], []  # how long those took
        self.refused = collections.Counter()
        self.calls, self.last_claim = None, 0
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        while True:
            found = subscribe(self.addrs, self.tls, self.epoch)
            if not found:
                time.sleep(0.1)
                continue
            try:
                for line in found[1]:
                    (kind, value), = json.loads(line).items()
                    with self.changed:
                        self.handle(kind, value, found[0])
                        self.changed.notify_all()
            except (OSError, http.client.HTTPException, ValueError):
                pass
            with self.changed:
                self.ready = False

    def handle(self, kind, value, addr):
        now = time.monotonic()
        if kind == "subscribed":
            self.stream, self.epoch, self.leader = value["stream"], value["epoch"], addr
            self.nodes, self.tasks, self.calls = {}, {}, None
        elif kind == "ready":
            self.ready = True
        elif kind == "node":
            self.nodes[value["id"]] = value["status"]
            if value["status"] == "lost":
                self.ever_lost.add(value["id"])
        elif kind == "task" and value["owner"] == "load":
            self.tasks[value["id"]] = value["state"]
            if value["state"] == "running" and value["id"] in self.asked:
                self.running.append(now - self.asked.pop(value["id"]))
        elif kind == "claim" and value["id"] in self.waiting:
            self.answers.append(now - self.waiting.pop(value["id"]))
            if not value["accepted"]:
                self.refused[value["reason"]] += 1

    def wait(self, seconds, what, done):
        """Waits until something holds; ends the test if it takes too long."""
        with self.changed:
            ended = self.changed.wait_for(lambda: (self.ever_lost and not self.may_lose) or done(), seconds)
            if self.ever_lost and not self.may_lose:
                raise Failed(f"{len(self.ever_lost)} nodes were declared lost, while waiting for: {what}. {self.summary()}")
            if not ended:
                raise Failed(f"after {seconds} seconds, not yet: {what}. {self.summary()}")

    def summary(self):
        return (f"Nodes: {dict(collections.Counter(self.nodes.values()))}; tasks: "
                f"{dict(collections.Counter(self.tasks.values()))}; claims refused: {dict(self.refused)}")

    def call(self, body):
        """Sends a call to the leader."""
        if not self.calls:
            self.calls = Connection(self.leader, self.tls, 30)
        self.calls.request("POST", PATH, json.dumps(body), {"Content-Type": "application/json", "Atlas-Stream-Id": self.stream})
        r = self.calls.getresponse()
        text = r.read()
        if r.status != 202:
            raise Failed(f"a call was refused: {r.status} {text.decode()}")

    def claim(self, tasks):
        """Claims a place for tasks, pairs of an ID and a node, once few enough claims wait."""
        self.wait(60, "an answer to a claim", lambda: len(self.waiting) < WINDOW)
        now = time.monotonic()
        with self.changed:
            self.last_claim += 1
            number = self.last_claim
            self.waiting[number] = now
            self.asked.update((task, now) for task, _ in tasks)
        self.call({"claim": {"id": number, "tasks": [
            {"id": task, "node": node, "image": "none", "cpu": 0.01, "memory": 16 << 20, "group": "load",
             "args": ["serve", "--port", "8080"], "env": {"MODE": "production"}} for task, node in tasks]}})

    def count(self, state):
        return sum(s == state for s in self.tasks.values())

    def up(self):
        return sum(s == "up" for s in self.nodes.values())


# ---- processes ----

class Failed(Exception):
    pass


def raise_limit():
    """Every simulated worker takes some files, so this process and those that it starts may open more.
    Returns what gives a master the limits that we were started with: it takes one for each worker, and
    raises its own limit as far as it may."""
    if sys.platform == "win32":
        return None
    import resource
    given = resource.getrlimit(resource.RLIMIT_NOFILE)
    if given[0] < 65536:
        resource.setrlimit(resource.RLIMIT_NOFILE, (min(65536, given[1]), given[1]))
    return lambda: resource.setrlimit(resource.RLIMIT_NOFILE, given)


class Cluster:
    """The masters and the simulated workers."""

    def __init__(self, args, folder, name="load"):
        self.args, self.dir, self.name = args, folder, name
        self.bin = os.path.abspath(args.build)
        self.masters, self.sims, self.others = {}, [], []  # processes; others are the test's own
        self.limit_files = raise_limit()
        self.addrs = {i: f"127.0.0.1:{args.port + i}" for i in range(1, args.masters + 1)}
        self.listen = dict(self.addrs)  # differs from addrs if something is in between
        self.apis = {i: f"127.0.0.1:{args.port + 20 + i}" for i in range(1, args.masters + 1)}
        self.folders = {i: self.path(f"m{i}") for i in self.addrs}

    def path(self, *names):
        return os.path.join(self.dir, *names)

    def make_certificates(self):
        subprocess.run([os.path.join(self.bin, "simworkers"), "certs", self.dir, self.name, str(self.args.workers), str(self.args.masters)], check=True)

    def start_master(self, i):
        config = {"name": f"m{i}", "tls": ".", "listen": self.listen[i], "address": self.addrs[i], "api": self.apis[i],
                  "web": f"127.0.0.1:{self.args.port + 10 + i}", "journal": "journal", "lost_after": self.args.lost_after}
        config.update({"new_cluster": True} if i == 1 else {"master": self.addrs[1]})
        with open(os.path.join(self.folders[i], "config.json"), "w") as f:
            json.dump(config, f)
        with open(self.path(f"m{i}.log"), "ab") as log:
            self.masters[i] = subprocess.Popen([os.path.join(self.bin, "atlas"), "master", self.folders[i]], stdout=log, stderr=log,
                                               preexec_fn=self.limit_files)

    def start_workers(self):
        for first in range(0, self.args.workers, PER_PROCESS):
            count = min(PER_PROCESS, self.args.workers - first)
            with open(self.path("workers.log"), "ab") as log:
                self.sims.append(subprocess.Popen(
                    [os.path.join(self.bin, "simworkers"), "run", self.dir, str(first), str(count), *self.addrs.values()],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, text=True))

    def follows(self, i):
        """Whether a master knows a leader, which it sends managers to."""
        try:
            conn = Connection(self.apis[i], tls_of(self.path("load")), 5)
            conn.request("POST", PATH, "{}", {"Content-Type": "application/json"})
            return conn.getresponse().status == 307
        except (OSError, http.client.HTTPException):
            return False

    def atlas(self, *args):
        """Runs a command as the admin, with a home of their own; returns what it says."""
        home = self.path("home")
        env = {**os.environ, "HOME": home, "USERPROFILE": home}
        program = os.path.join(self.bin, "atlas")
        if not os.path.isdir(home):
            os.mkdir(home)
            for setup in (["cluster", self.name, "--master", self.addrs[1]], ["admin", "--use", self.path("admin")]):
                subprocess.run([program, *setup], env=env, check=True, capture_output=True)
        return subprocess.run([program, *args], env=env, capture_output=True, text=True, timeout=30).stdout

    def all_vote(self):
        """Whether every master has a vote, which a new one gets only once it has caught up. Until then the
        cluster cannot do without the first."""
        lines = [line.split() for line in self.atlas("masters").splitlines()]
        return sum(line[0] in {f"m{i}" for i in self.addrs} and line[-1] == "yes" for line in lines if line) == len(self.addrs)

    def check(self):
        """Ends the test if a program has stopped."""
        for i, p in self.masters.items():
            if p.poll() is not None:
                raise Failed(f"master m{i} has stopped: see its log")
        if any(p.poll() is not None for p in self.sims):
            raise Failed("a process with simulated workers has stopped")

    def end_workers(self):
        """Lets the simulated workers stop; returns what they counted."""
        total = collections.Counter()
        for p in self.sims:
            out, _ = p.communicate(timeout=30)
            for name, value in (pair.split("=") for pair in out.split()):
                total[name] = max(total[name], int(value)) if name == "cpu" else total[name] + int(value)
        self.sims = []
        return total

    def kill(self):
        for p in [*self.others, *self.sims, *self.masters.values()]:
            p.kill()
            p.wait()


def leader_of(cluster, manager):
    return next(i for i, addr in cluster.apis.items() if addr == manager.leader)


# ---- what a test checks ----

def passed(what):
    print(f"ok    {what}", flush=True)


def ensure(what, holds):
    if not holds:
        raise Failed(f"not so: {what}")
    passed(what)


def eventually(cluster, seconds, what, done):
    until = time.monotonic() + seconds
    while not done():
        cluster.check()
        if time.monotonic() > until:
            raise Failed(f"after {seconds} seconds, not yet: {what}")
        time.sleep(0.1)
    passed(what)
