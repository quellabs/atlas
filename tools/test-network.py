"""Cuts the network between running masters and workers, with real containers.

    python tools/test-network.py BUILD_DIR     (needs Docker; takes about two minutes)

Everything runs on this machine: three masters and two workers, all the real program. Each master is
reached through a proxy here, which knows from the port that a connection comes from which program made
it. So the network between any two can be cut: what they send then waits, no connection is closed, and a
new one gets no answer, as when a cable is unplugged. Once it is mended, what waited still arrives.
Managers reach the masters without a proxy, so that the test sees also what a master does that is cut off.

It takes this long because of what it waits for: a silence is noticed after 15 seconds, and a node that
is away is not lost before all workers had the time to find another master.

What it cannot show: packets that are lost or late. Those are TCP's to deal with, or for tests/test_raft.c.
Touches only containers labelled atlas.cluster=atlas-network."""

import argparse
import ctypes
import http.client
import json
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

from cluster import Cluster, Connection, Failed, Manager, ensure, eventually, leader_of, passed, tls_of

NAME = "atlas-network"
IMAGE = "busybox:1.36.0-musl"
LOST_AFTER = 30  # seconds; a worker needs 15 to notice a silence, and some to find another master
WORKERS = ("w0", "w1")


# ---- who made a connection ----

def owner_on_linux(port, pids):
    """The process, out of pids, that has a connection from this port of 127.0.0.1."""
    local = f"0100007F:{port:04X}"
    with open("/proc/net/tcp") as f:
        inodes = {fields[9] for fields in map(str.split, f) if fields[1] == local}
    for pid in pids:
        try:
            for fd in os.listdir(f"/proc/{pid}/fd"):
                target = os.readlink(f"/proc/{pid}/fd/{fd}")
                if target.startswith("socket:[") and target[8:-1] in inodes:
                    return pid
        except OSError:
            pass  # the process has ended, or closed that file
    return None


def owner_on_windows(port, pids):
    """The same, from the table of connections that Windows has."""
    table = ctypes.WinDLL("iphlpapi").GetExtendedTcpTable
    size = ctypes.c_ulong(1 << 16)
    while True:
        rows = ctypes.create_string_buffer(size.value)
        error = table(rows, ctypes.byref(size), False, socket.AF_INET, 5, 0)  # 5: all, with their process
        if error != 122:  # the buffer is too small; size says what it takes
            break
    if error:
        raise OSError(error, "GetExtendedTcpTable")
    count, = struct.unpack_from("<I", rows)
    for i in range(count):
        _, addr, local, _, _, pid = struct.unpack_from("<I4s4s4s4sI", rows, 4 + 24 * i)
        if pid in pids and addr == b"\x7f\0\0\1" and struct.unpack(">H", local[:2])[0] == port:
            return pid
    return None


owner_of = owner_on_windows if sys.platform == "win32" else owner_on_linux


# ---- the network ----

class Network:
    """The proxies in front of the masters."""

    def __init__(self, processes):
        self.processes = processes  # gives name -> process, of all that connect
        self.changed = threading.Condition()
        self.cuts = set()           # pairs of names

    def cut(self, some, others):
        with self.changed:
            self.cuts |= {frozenset((a, b)) for a in some for b in others if a != b}

    def mend(self):
        with self.changed:
            self.cuts.clear()
            self.changed.notify_all()

    def wait_until_whole(self, link):
        with self.changed:
            self.changed.wait_for(lambda: link not in self.cuts)

    def serve(self, name, front, back):
        """Lets a master be reached at front, while it listens at back."""
        host, port = front.split(":")
        listener = socket.create_server((host, int(port)))
        threading.Thread(target=self.accept, args=(name, listener, back), daemon=True).start()

    def accept(self, name, listener, back):
        while True:
            client, _ = listener.accept()
            threading.Thread(target=self.connect, args=(name, client, back), daemon=True).start()

    def connect(self, name, client, back):
        names = {p.pid: n for n, p in self.processes().items()}
        pid = owner_of(client.getpeername()[1], names)
        link = frozenset((names.get(pid, "somebody else"), name))  # such as the atlas command: never cut
        self.wait_until_whole(link)
        host, port = back.split(":")
        try:
            server = socket.create_connection((host, int(port)))
        except OSError:
            client.close()
            return
        for a, b in ((client, server), (server, client)):
            a.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            threading.Thread(target=self.pump, args=(link, a, b), daemon=True).start()

    def pump(self, link, source, target):
        """Passes on what one side sends, and that it has closed the connection."""
        data = True
        while data:
            try:
                data = source.recv(65536)
            except OSError:
                data = b""
            self.wait_until_whole(link)
            try:
                if data:
                    target.sendall(data)
                else:
                    target.shutdown(socket.SHUT_RDWR)
            except OSError:
                break
        for s in (source, target):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass


# ---- the cluster ----

class RealCluster(Cluster):
    """Masters behind proxies, and workers with containers."""

    def __init__(self, args, folder):
        super().__init__(args, folder, NAME)
        self.workers = {}
        self.listen = {i: f"127.0.0.1:{args.port + 40 + i}" for i in self.addrs}
        self.network = Network(lambda: {**{f"m{i}": p for i, p in self.masters.items()}, **self.workers})
        for i, addr in self.addrs.items():
            self.network.serve(f"m{i}", addr, self.listen[i])

    def start_worker(self, name):
        config = {"name": name, "tls": ".", "masters": list(self.addrs.values()), "cpu": 1, "memory": "256m"}
        with open(self.path(name, "config.json"), "w") as f:
            json.dump(config, f)
        with open(self.path(f"{name}.log"), "ab") as log:
            self.workers[name] = subprocess.Popen([os.path.join(self.bin, "atlas"), "worker", self.path(name)], stdout=log, stderr=log)
        self.others.append(self.workers[name])

    def check(self):
        super().check()
        for name, p in self.workers.items():
            if p.poll() is not None:
                raise Failed(f"worker {name} has stopped: see its log")


def docker(*args):
    return subprocess.run(["docker", *args], check=True, capture_output=True, text=True).stdout


def containers():
    """Task -> the container that runs it."""
    lines = docker("ps", "--no-trunc", "--filter", f"label=atlas.cluster={NAME}", "--format", '{{.Label "atlas.task"}} {{.ID}}').splitlines()
    return dict(line.split() for line in lines)


def remove_containers():
    ids = docker("ps", "-aq", "--filter", f"label=atlas.cluster={NAME}").split()
    if ids:
        docker("rm", "-f", *ids)


class Tester(Manager):
    """The test's manager. It starts tasks, and remembers what it was answered."""

    def __init__(self, cluster):
        self.cluster, self.verdicts, self.numbers = cluster, {}, {}  # claim -> its answer; task -> its claim
        super().__init__(list(cluster.apis.values()), cluster.path("load"), may_lose=True)

    def handle(self, kind, value, addr):
        super().handle(kind, value, addr)
        if kind == "claim":
            self.verdicts[value["id"]] = value

    def ask(self, task, node):
        """Claims a place for a task, and does not wait for the answer."""
        with self.changed:
            self.last_claim += 1
            number = self.numbers[task] = self.last_claim
        self.calls = None  # the master may have closed the last connection, as nothing was asked for a while
        self.call({"claim": {"id": number, "tasks": [
            {"id": task, "node": node, "image": IMAGE, "cpu": 0.1, "memory": 16 << 20, "stop_timeout": 2,
             "args": ["sh", "-c", "trap exit TERM; while :; do sleep 0.2; done"]}]}})

    def until(self, seconds, what, done):
        self.wait(seconds, what, done)
        self.cluster.check()
        passed(what)

    def run(self, task, node, what):
        self.ask(task, node)
        self.until(20, what, lambda: self.tasks.get(task) == "running")

    def all_up(self):
        return self.ready and self.up() == len(WORKERS)


def leads(cluster, i):
    """Whether a master takes managers itself. A stream of another manager, so as not to replace the tester's."""
    conn = Connection(cluster.apis[i], tls_of(cluster.path("watcher")), 5)
    try:
        conn.request("POST", "/api/v1/manager", '{"subscribe": {}}', {"Content-Type": "application/json"})
        return conn.getresponse().status == 200
    except (OSError, http.client.HTTPException):
        return False
    finally:
        conn.close()


# ---- the tests ----

def leader_cut_off(cluster, manager):
    print("\nThe leader is cut off from everyone", flush=True)
    before, old = containers(), leader_of(cluster, manager)
    others = [f"m{i}" for i in cluster.masters if i != old]
    cluster.network.cut([f"m{old}"], [*others, *WORKERS])
    manager.ask("lonely", "w0")

    manager.until(20, "another master leads", lambda: manager.ready and manager.leader != cluster.apis[old])
    ensure("the one that is cut off does not lead any more", not leads(cluster, old))
    ensure("it accepted no claim that the others do not know", not manager.verdicts.get(manager.numbers["lonely"], {}).get("accepted"))
    manager.until(LOST_AFTER, "the workers find the new leader", manager.all_up)
    manager.run("after", "w0", "a task can be started")

    new = manager.leader
    cluster.network.mend()
    eventually(cluster, 15, "the old leader follows once it is back", lambda: cluster.follows(old))
    time.sleep(5)  # longer than an election would take
    ensure("and does not disturb the new one", manager.ready and manager.leader == new)
    ensure("its claim is gone", "lonely" not in manager.tasks and "lonely" not in containers())
    ensure("no node was lost", not manager.ever_lost)
    ensure("the containers ran on", before.items() <= containers().items())


def masters_apart(cluster, manager):
    print("\nNo master reaches another", flush=True)
    before, names = containers(), [f"m{i}" for i in cluster.masters]
    cluster.network.cut(names, names)
    manager.until(20, "the leader steps down", lambda: not manager.ready)
    until = time.monotonic() + 6
    while time.monotonic() < until:
        if any(leads(cluster, i) for i in cluster.masters):
            raise Failed("a master leads on its own")
        time.sleep(0.5)
    ensure("and no master leads on its own", not manager.ready)
    ensure("the containers ran on", before.items() <= containers().items())

    cluster.network.mend()
    manager.until(20, "one leads again once they are back", lambda: manager.ready)
    manager.until(LOST_AFTER, "with all workers", manager.all_up)
    ensure("no node was lost", not manager.ever_lost)
    manager.run("together", "w1", "a task can be started")


def worker_cut_off(cluster, manager):
    print("\nA worker is cut off from all masters", flush=True)
    before = containers()
    there = {task for task in before if task in ("a", "after")}  # those on w0
    cluster.network.cut(["w0"], [f"m{i}" for i in cluster.masters])
    manager.until(25, "its node is down", lambda: manager.nodes["w0"] == "down")
    ensure("its tasks still count as running", all(manager.tasks[task] == "running" for task in there))
    manager.until(LOST_AFTER + 10, "later it is lost, with its tasks",
                  lambda: manager.nodes["w0"] == "lost" and all(manager.tasks[task] == "lost" for task in there))
    ensure("the other node is not", manager.ever_lost == {"w0"} and manager.nodes["w1"] == "up")
    ensure("the containers ran on, also those of the lost tasks", before.items() <= containers().items())
    manager.run("instead", "w1", "a replacement can be started on the other node")

    cluster.network.mend()
    manager.until(20, "the node is up once it is back", manager.all_up)
    eventually(cluster, 15, "its containers of lost tasks are stopped", lambda: not there & containers().keys())
    ensure("the lost tasks stay lost", all(manager.tasks[task] == "lost" for task in there))
    rest = {task: container for task, container in before.items() if task not in there}
    ensure("all others ran on", {*rest, "instead"} == containers().keys() and rest.items() <= containers().items())
    manager.run("again", "w0", "a task can be started on it")


def run(cluster):
    cluster.make_certificates()
    for i in cluster.addrs:
        cluster.start_master(i)
    manager = Tester(cluster)
    manager.until(30, "a master leads", lambda: manager.ready)
    eventually(cluster, 30, "three masters have a vote", cluster.all_vote)
    for name in WORKERS:
        cluster.start_worker(name)
    manager.until(20, "the workers are connected", manager.all_up)
    manager.run("a", "w0", "a task runs on the first")
    manager.run("b", "w1", "and one on the second")

    for test in (leader_cut_off, masters_apart, worker_cut_off):
        test(cluster, manager)


def main():
    p = argparse.ArgumentParser(description="Cuts the network between running masters and workers.")
    p.add_argument("build", help="the folder with atlas and simworkers")
    p.add_argument("--port", type=int, default=18000, help="the ports used are the 50 after this one")
    args = p.parse_args()
    args.workers, args.masters, args.lost_after = len(WORKERS), 3, LOST_AFTER
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))

    remove_containers()
    if subprocess.run(["docker", "image", "inspect", IMAGE], capture_output=True).returncode != 0:
        docker("pull", "-q", IMAGE)
    folder = tempfile.mkdtemp(prefix="atlas-network-")
    cluster, ok = RealCluster(args, folder), False
    try:
        run(cluster)
        ok = True
        print("\nall is well")
    except Failed as e:
        print(f"\nFAILED: {e}\nThe logs are in {folder}")
    finally:
        cluster.kill()
        remove_containers()
        if ok:
            shutil.rmtree(folder, ignore_errors=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
