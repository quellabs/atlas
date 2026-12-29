"""Measures how a cluster of a certain size does: real masters, and simulated workers.

    python tools/cluster-load.py BUILD_DIR [--workers 200] [--tasks 10] ...

Everything runs on this machine: masters that are the real program, with TLS and a journal on disk;
simworkers, which plays the workers with their own certificates but without containers; and managers,
which use the manager API as any other does. It needs no Docker, and takes a minute or two. It:

  1. lets all workers connect at once;
  2. starts the tasks, in claims of --batch each;
  3. does nothing for a while;
  4. replaces --churn tasks a second, one claim for each;
  5. kills the master that leads, and waits until every worker is back with another;
  6. starts that master again.

Then it prints how long each took, and what the masters used. It fails if a task was lost or started
twice, if a node was declared lost, or if something took longer than --patience.

What it cannot show: a real network, slow disks, and containers. The masters and the simulated workers
share the CPUs of this machine: look at the load that it prints. If that comes near the number of CPUs,
the numbers say more about the machine than about Atlas.
"""

import argparse
import collections
import http.client
import json
import os
import shutil
import signal
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time

NAME = "atlas-master"
PATH = "/api/v1/manager"
PER_PROCESS = 250  # simulated workers
WINDOW = 32        # claims that wait for an answer
ENDED = ("exited", "failed", "lost")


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

    def __init__(self, addrs, folder):
        self.addrs, self.tls = addrs, tls_of(folder)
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
            ended = self.changed.wait_for(lambda: self.ever_lost or done(), seconds)
            if self.ever_lost:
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


def watch(addrs, folder):
    """Another manager, that only reads: a process of its own, until it is killed."""
    tls = tls_of(folder)
    epoch = 0
    while True:
        found = subscribe(addrs, tls, epoch)
        if not found:
            time.sleep(0.2)
            continue
        try:
            for line in found[1]:
                if line.startswith(b'{"subscribed"'):
                    epoch = json.loads(line)["subscribed"]["epoch"]
        except (OSError, http.client.HTTPException):
            pass


# ---- processes ----

class Failed(Exception):
    pass


def usage(pid):
    """The CPU seconds and the resident bytes of a process."""
    if sys.platform != "win32":
        with open(f"/proc/{pid}/stat") as f:
            fields = f.read().rsplit(")", 1)[1].split()
        return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK"), int(fields[21]) * os.sysconf("SC_PAGE_SIZE")

    import ctypes
    from ctypes import wintypes

    class Memory(ctypes.Structure):
        _fields_ = [("size", wintypes.DWORD), ("faults", wintypes.DWORD)] + [(f"x{i}", ctypes.c_size_t) for i in range(8)]

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.OpenProcess.restype = wintypes.HANDLE
    handle = wintypes.HANDLE(kernel.OpenProcess(0x1000, False, pid))
    times, memory = [ctypes.c_uint64() for _ in range(4)], Memory(size=ctypes.sizeof(Memory))
    kernel.GetProcessTimes(handle, *map(ctypes.byref, times))
    kernel.K32GetProcessMemoryInfo(handle, ctypes.byref(memory), memory.size)
    kernel.CloseHandle(handle)
    return (times[2].value + times[3].value) / 1e7, memory.x1


def raise_limit():
    """Every simulated worker takes some files, so this process and those that it starts may open more.
    Returns what gives a master the limit that we were started with, as it takes one for each worker: a
    server may well have a limit too."""
    if sys.platform == "win32":
        return None
    import resource
    given = resource.getrlimit(resource.RLIMIT_NOFILE)
    if given[0] < 65536:
        resource.setrlimit(resource.RLIMIT_NOFILE, (min(65536, given[1]), given[1]))
        print(f"note: a master may open {given[0]} files (ulimit -n), and takes one for each worker")
    return lambda: resource.setrlimit(resource.RLIMIT_NOFILE, given)


class Cluster:
    """The masters and the simulated workers."""

    def __init__(self, args, folder):
        self.args, self.dir = args, folder
        self.bin = os.path.abspath(args.build)
        self.masters, self.sims, self.watchers = {}, [], []
        self.limit_files = raise_limit()
        self.addrs = {i: f"127.0.0.1:{args.port + i}" for i in range(1, args.masters + 1)}
        self.apis = {i: f"127.0.0.1:{args.port + 20 + i}" for i in range(1, args.masters + 1)}

    def path(self, *names):
        return os.path.join(self.dir, *names)

    def make_certificates(self):
        subprocess.run([os.path.join(self.bin, "simworkers"), "certs", self.dir, str(self.args.workers), str(self.args.masters)], check=True)

    def start_master(self, i):
        config = {"name": f"m{i}", "tls": ".", "listen": self.addrs[i], "api": self.apis[i],
                  "web": f"127.0.0.1:{self.args.port + 10 + i}", "journal": "journal", "lost_after": self.args.lost_after}
        config.update({"new_cluster": True} if i == 1 else {"master": self.addrs[1]})
        with open(self.path(f"m{i}", "config.json"), "w") as f:
            json.dump(config, f)
        with open(self.path(f"m{i}.log"), "ab") as log:
            self.masters[i] = subprocess.Popen([os.path.join(self.bin, "atlas"), "master", self.path(f"m{i}")], stdout=log, stderr=log,
                                               preexec_fn=self.limit_files)

    def start_workers(self):
        for first in range(0, self.args.workers, PER_PROCESS):
            count = min(PER_PROCESS, self.args.workers - first)
            with open(self.path("workers.log"), "ab") as log:
                self.sims.append(subprocess.Popen(
                    [os.path.join(self.bin, "simworkers"), "run", self.dir, str(first), str(count), *self.addrs.values()],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, text=True))

    def start_watcher(self):
        self.watchers.append(subprocess.Popen([sys.executable, os.path.abspath(__file__), "--watch", self.path("watcher"), *self.apis.values()]))

    def follows(self, i):
        """Whether a master knows a leader, which it sends managers to."""
        try:
            conn = Connection(self.apis[i], tls_of(self.path("load")), 5)
            conn.request("POST", PATH, "{}", {"Content-Type": "application/json"})
            return conn.getresponse().status == 307
        except (OSError, http.client.HTTPException):
            return False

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
        for p in [*self.watchers, *self.sims, *self.masters.values()]:
            p.kill()
            p.wait()


# ---- the test ----

def percentiles(seconds):
    if not seconds:
        return "none"
    s = sorted(seconds)
    at = [s[min(len(s) - 1, int(len(s) * p))] * 1000 for p in (0.5, 0.99)]
    return f"half within {at[0]:.0f} ms, 99% within {at[1]:.0f} ms, all within {s[-1] * 1000:.0f} ms"


def say(what, text):
    print(f"{what:<34}{text}", flush=True)


class Meter:
    """What the masters use while something happens."""

    def __init__(self, cluster, leader):
        self.cluster, self.leader = cluster, leader
        self.began, self.before = time.monotonic(), self.read()

    def read(self):
        return {i: usage(p.pid) for i, p in self.cluster.masters.items()}

    def __str__(self):
        now, took = self.read(), time.monotonic() - self.began
        cpu = {i: 100 * (now[i][0] - self.before[i][0]) / took for i in now}
        others = [v for i, v in cpu.items() if i != self.leader]
        text = f"the leader took {cpu[self.leader]:.0f}% of a CPU and has {now[self.leader][1] / 2**20:.0f} MB"
        return text + (f"; the others at most {max(others):.0f}%" if others else "")


def leader_of(cluster, manager):
    return next(i for i, addr in cluster.apis.items() if addr == manager.leader)


def connect_all(cluster, manager, args):
    meter = Meter(cluster, leader_of(cluster, manager))
    began = time.monotonic()
    cluster.start_workers()
    manager.wait(args.patience, "all workers connected", lambda: manager.up() == args.workers)
    say("all workers connected", f"{time.monotonic() - began:.1f} s; {meter}")


def fill(cluster, manager, args):
    """Starts the tasks, spread over the nodes."""
    if not args.tasks:
        return
    total = args.workers * args.tasks
    meter, began = Meter(cluster, leader_of(cluster, manager)), time.monotonic()
    places = [(f"t{n}", f"w{n % args.workers}") for n in range(total)]
    for i in range(0, total, args.batch):
        manager.claim(places[i:i + args.batch])
    manager.wait(args.patience, "all tasks running", lambda: manager.count("running") == total)
    took = time.monotonic() - began
    say("all tasks running", f"{took:.1f} s, {total / took:.0f} a second; {meter}")
    say("  answers to those claims", percentiles(manager.answers))


def idle(cluster, manager, args):
    meter = Meter(cluster, leader_of(cluster, manager))
    time.sleep(args.seconds)
    cluster.check()
    say("nothing happening", str(meter))


def churn(cluster, manager, args):
    """Stops a task and starts another in its place, so many times a second."""
    if not args.tasks or not args.churn:
        return
    total = args.workers * args.tasks
    manager.answers, manager.running = [], []
    meter, began, n = Meter(cluster, leader_of(cluster, manager)), time.monotonic(), 0
    while time.monotonic() - began < args.seconds and n < total:
        time.sleep(max(0.0, began + n / args.churn - time.monotonic()))
        manager.call({"stop": f"t{n}"})
        manager.claim([(f"r{n}", f"w{n % args.workers}")])
        n += 1
    rate = n / (time.monotonic() - began)

    manager.wait(args.patience, "the replaced tasks ended", lambda: all(manager.tasks.get(f"t{i}", "exited") in ENDED for i in range(n)))
    manager.wait(args.patience, "their replacements running", lambda: manager.count("running") == total)
    for i in range(n):
        manager.call({"seen": f"t{i}"})
    say("replacing tasks", f"{rate:.0f} a second of {args.churn} asked; {meter}")
    say("  answers to those claims", percentiles(manager.answers))
    say("  until they ran", percentiles(manager.running))
    if rate < 0.9 * args.churn:
        say("  note", "this machine did not keep up with --churn")


def fail_over(cluster, manager, args):
    """Kills the leader. The manager starts from nothing with the next one, so what it then sees is what
    that leader knows."""
    if args.masters < 3:
        say("the leader fails", "skipped: that takes three masters")
        return
    old = leader_of(cluster, manager)
    running = manager.count("running")
    began = time.monotonic()
    cluster.masters[old].kill()
    cluster.masters.pop(old).wait()
    manager.wait(args.patience, "no longer with the old leader", lambda: not manager.ready)
    manager.wait(args.patience, "another leader", lambda: manager.ready and manager.leader != cluster.apis[old])
    say("the leader fails", f"the manager is with another after {time.monotonic() - began:.1f} s")
    manager.wait(args.patience, "all workers back", lambda: manager.up() == args.workers)
    say("  all workers back", f"after {time.monotonic() - began:.1f} s; a node is lost after {args.lost_after}")
    manager.wait(args.patience, "all tasks still running", lambda: manager.count("running") == running)

    began = time.monotonic()
    cluster.start_master(old)
    while not cluster.follows(old):
        cluster.check()
        if time.monotonic() - began > args.patience:
            raise Failed("the old leader does not take part again")
        time.sleep(0.05)
    say("the old leader is back", f"{time.monotonic() - began:.1f} s after it was started")


def verdict(cluster, manager, args):
    """Checks that nothing was lost."""
    cluster.check()
    journals = max(os.path.getsize(cluster.path(f"m{i}", "journal")) for i in cluster.masters)
    counted = cluster.end_workers()
    say("largest journal", f"{journals / 2**20:.1f} MB")
    say("simulated workers", f"connected {counted['connects']} times; the busiest process took {counted['cpu']}% of a CPU")
    wrong = []
    if manager.count("lost") or manager.count("failed"):
        wrong.append(f"{manager.count('lost')} tasks were lost and {manager.count('failed')} failed")
    if manager.refused:
        wrong.append(f"claims were refused: {dict(manager.refused)}")
    if counted["doubles"]:
        wrong.append(f"{counted['doubles']} tasks were given to a worker that had them already")
    if wrong:
        raise Failed("; ".join(wrong))


def run(cluster, args):
    print(f"{args.workers} workers, {args.workers * args.tasks} tasks, {args.masters} masters and {args.watchers} more managers, on a machine with {os.cpu_count()} CPUs\n")
    cluster.make_certificates()
    for i in range(1, args.masters + 1):
        cluster.start_master(i)
    manager = Manager(list(cluster.apis.values()), cluster.path("load"))
    manager.wait(30, "a master leads", lambda: manager.ready)
    until = time.monotonic() + 30
    while not all(cluster.follows(i) for i in cluster.apis if i != leader_of(cluster, manager)):
        cluster.check()
        if time.monotonic() > until:
            raise Failed("the masters do not find each other")
        time.sleep(0.1)
    for _ in range(args.watchers):
        cluster.start_watcher()

    for step in (connect_all, fill, idle, churn, fail_over, verdict):
        step(cluster, manager, args)


def read_arguments():
    p = argparse.ArgumentParser(description="Measures how a cluster of a certain size does, with simulated workers.")
    p.add_argument("build", help="the folder with atlas and simworkers")
    p.add_argument("--workers", type=int, default=200)
    p.add_argument("--tasks", type=int, default=10, help="for each worker")
    p.add_argument("--masters", type=int, default=3, choices=range(1, 10))
    p.add_argument("--watchers", type=int, default=1, choices=(0, 1), help="managers that only read what happens")
    p.add_argument("--batch", type=int, default=10, help="tasks in a claim, while the cluster is filled")
    p.add_argument("--churn", type=int, default=20, help="tasks to replace each second")
    p.add_argument("--seconds", type=int, default=15, help="how long nothing happens, and how long tasks are replaced")
    p.add_argument("--lost-after", type=int, default=60, help="the masters' setting")
    p.add_argument("--patience", type=int, default=120, help="seconds that any step may take")
    p.add_argument("--port", type=int, default=17900, help="the ports used are the 30 after this one")
    return p.parse_args()


def main():
    if len(sys.argv) > 3 and sys.argv[1] == "--watch":
        return watch(sys.argv[3:], sys.argv[2])
    args = read_arguments()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
    for program in ("atlas", "simworkers"):
        if not shutil.which(program, path=os.path.abspath(args.build)):
            sys.exit(f"there is no {program} in {args.build}")
    folder = tempfile.mkdtemp(prefix="atlas-load-")
    cluster = Cluster(args, folder)
    ok = False
    try:
        run(cluster, args)
        ok = True
        print("\nnothing was lost")
    except Failed as e:
        print(f"\nFAILED: {e}\nThe logs are in {folder}")
    finally:
        cluster.kill()
        if ok:
            shutil.rmtree(folder, ignore_errors=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
