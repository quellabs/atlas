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
import http.client
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

from cluster import Cluster, Failed, Manager, leader_of, subscribe, tls_of

ENDED = ("exited", "failed", "lost")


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


def start_watcher(cluster):
    cluster.others.append(subprocess.Popen([sys.executable, os.path.abspath(__file__), "--watch", cluster.path("watcher"), *cluster.apis.values()]))


# ---- processes ----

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
        start_watcher(cluster)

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
