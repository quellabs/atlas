"""Fills the disk of a running master: first of the one that leads, then of one that follows.

    python tools/test-disk.py BUILD_DIR [--disk DIR]     (needs no Docker; takes about half a minute)

Three masters that are the real program, and simulated workers, run on this machine. The folder of one
master, with its journal, is on a small disk of its own, which the test fills up. A master that cannot
write must stop, as it cannot keep what it promises (docs/state.md); the others go on, nothing that was
accepted is lost, and once there is room the master takes part again with the journal that it has.

On Linux the test makes that disk itself: a tmpfs of 1 MB, in a mount namespace that ends with the test.
That takes no root where users may make namespaces; elsewhere run it with sudo. Windows has no such
thing: give it a folder on a small disk with --disk, such as a virtual one of a few MB."""

import argparse
import http.client
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

from cluster import Cluster, Failed, Manager, ensure, eventually, leader_of, passed

NAMESPACE = "ATLAS_TEST_DISK"  # set in the environment once we are in a namespace of our own
LARGEST = 64 << 20             # never fill a disk with more room than this: it is somebody's


# ---- the disk ----

def enter_namespace():
    """Starts this program again where it may mount a disk that nobody else sees."""
    if sys.platform == "win32":
        sys.exit("Windows cannot make a small disk for a test: give a folder on one with --disk")
    os.environ[NAMESPACE] = "1"
    # Root needs no namespace of users; in one it could not even read the files of others.
    user = [] if os.geteuid() == 0 else ["--map-root-user"]
    os.execvp("unshare", ["unshare", *user, "--mount", sys.executable, os.path.abspath(__file__), *sys.argv[1:]])


def make_disk(folder):
    path = os.path.join(folder, "disk")
    os.mkdir(path)
    subprocess.run(["mount", "-t", "tmpfs", "-o", "size=1m", "tmpfs", path], check=True)
    return path


def check_small(path):
    free = shutil.disk_usage(path).free
    if free > LARGEST:
        sys.exit(f"{path} has {free >> 20} MB free: this test fills only a disk with at most {LARGEST >> 20} MB")


class Disk:
    def __init__(self, path):
        self.path, self.filler = path, os.path.join(path, "filler")

    def fill(self):
        """Takes all the room there is."""
        with open(self.filler, "wb", buffering=0) as f:
            for size in (65536, 4096, 1):
                try:
                    while f.write(b"x" * size):
                        pass
                except OSError:
                    pass  # no room for one of this size
        if shutil.disk_usage(self.path).free > 4096:
            raise Failed("the disk is not full")

    def free(self):
        if os.path.exists(self.filler):
            os.remove(self.filler)


# ---- the test ----

class Tester(Manager):
    """The test's manager, which knows which claims were accepted."""

    def __init__(self, cluster):
        self.accepted, self.nodes_wanted = set(), cluster.args.workers
        super().__init__(list(cluster.apis.values()), cluster.path("load"))

    def handle(self, kind, value, addr):
        super().handle(kind, value, addr)
        if kind == "subscribed":
            self.waiting.clear()  # the last master took those answers with it
        if kind == "claim" and value["accepted"]:
            self.accepted.add(value["id"])

    def one_more(self):
        """Claims a place for one task, named after its claim. False if the master is gone."""
        try:
            self.claim([(f"t{self.last_claim + 1}", f"w{self.last_claim % self.nodes_wanted}")])
            return True
        except (OSError, http.client.HTTPException, Failed):
            self.calls = None
            return False

    def go_on(self, what):
        """Shows that the cluster accepts a claim and runs its task."""
        number = self.last_claim + 1
        if not self.one_more():
            raise Failed(f"not so: {what}")
        self.wait(20, what, lambda: number in self.accepted and self.tasks.get(f"t{number}") == "running")
        passed(what)

    def check_accepted(self):
        self.wait(20, "all tasks that were accepted are running",
                  lambda: all(self.tasks.get(f"t{n}") == "running" for n in self.accepted))
        passed(f"all {len(self.accepted)} tasks that were accepted are running")


def last_lines(cluster, i):
    with open(cluster.path(f"m{i}.log"), encoding="utf-8", errors="replace") as f:
        return f.read()[-2000:]


def write_until_it_stops(cluster, manager, i):
    """Lets the masters write until the one without room has stopped."""
    until = time.monotonic() + 30
    while cluster.masters[i].poll() is None:
        if time.monotonic() > until:
            raise Failed(f"m{i} goes on without room on its disk")
        if manager.ready:
            manager.one_more()
        time.sleep(0.02)
    code = cluster.masters.pop(i).returncode
    ensure("the master without room stops, and says why", code != 0 and "cannot write the journal" in last_lines(cluster, i))


def returns(cluster, disk, i):
    """The master is started again: first while the disk is still full, as systemd would."""
    cluster.start_master(i)
    try:
        cluster.masters[i].wait(4)
    except subprocess.TimeoutExpired:
        cluster.masters[i].kill()  # it had nothing to write yet
    cluster.masters.pop(i).wait()
    disk.free()
    cluster.start_master(i)
    eventually(cluster, 20, "it takes part again once there is room", lambda: cluster.follows(i))


def is_needed(cluster, manager, i):
    """Stops another follower, so that nothing can be accepted without this one."""
    other = next(n for n in cluster.masters if n not in (i, leader_of(cluster, manager)))
    cluster.masters.pop(other).kill()
    manager.go_on("and the cluster can do with it and one other")
    cluster.start_master(other)
    eventually(cluster, 20, "the third is back", lambda: cluster.follows(other))


def leader_without_room(cluster, manager, disk):
    print("\nThe disk of the leader is full", flush=True)
    ensure("the master on the small disk leads", leader_of(cluster, manager) == 1)
    disk.fill()
    write_until_it_stops(cluster, manager, 1)
    manager.wait(20, "another leads", lambda: manager.ready and manager.leader != cluster.apis[1])
    passed("another leads")
    manager.wait(40, "all workers are back", lambda: manager.up() == cluster.args.workers)
    passed("all workers are back")
    manager.go_on("a task can be started")
    manager.check_accepted()
    returns(cluster, disk, 1)
    is_needed(cluster, manager, 1)


def follower_without_room(cluster, manager, disk):
    print("\nThe disk of a follower is full", flush=True)
    leader = manager.leader
    ensure("the master on the small disk follows", leader != cluster.apis[1])
    disk.fill()
    write_until_it_stops(cluster, manager, 1)
    manager.go_on("a task can be started")
    ensure("the same master leads", manager.leader == leader)
    manager.check_accepted()
    returns(cluster, disk, 1)
    is_needed(cluster, manager, 1)
    manager.check_accepted()


def run(cluster, disk):
    cluster.make_certificates()
    cluster.folders[1] = os.path.join(disk.path, "m1")
    shutil.copytree(cluster.path("m1"), cluster.folders[1])
    for i in cluster.addrs:
        cluster.start_master(i)
    manager = Tester(cluster)
    manager.wait(30, "a master leads", lambda: manager.ready)
    eventually(cluster, 30, "three masters with a vote", cluster.all_vote)
    cluster.start_workers()
    manager.wait(20, "the workers are connected", lambda: manager.up() == cluster.args.workers)
    manager.go_on("a task can be started")

    leader_without_room(cluster, manager, disk)
    follower_without_room(cluster, manager, disk)


def main():
    p = argparse.ArgumentParser(description="Fills the disk of a running master.")
    p.add_argument("build", help="the folder with atlas and simworkers")
    p.add_argument("--disk", help="a folder on a small disk, which will be filled; on Linux the test can make one")
    p.add_argument("--port", type=int, default=18100, help="the ports used are the 30 after this one")
    args = p.parse_args()
    args.workers, args.masters, args.lost_after = 4, 3, 60
    if args.disk:
        check_small(args.disk)
    elif NAMESPACE not in os.environ:
        enter_namespace()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))

    folder = tempfile.mkdtemp(prefix="atlas-disk-")
    disk = Disk(tempfile.mkdtemp(prefix="atlas-", dir=args.disk) if args.disk else make_disk(folder))
    cluster, ok = Cluster(args, folder), False
    try:
        run(cluster, disk)
        ok = True
        print("\nall is well")
    except Failed as e:
        print(f"\nFAILED: {e}\nThe logs are in {folder}")
    finally:
        cluster.kill()
        disk.free()
        if args.disk:
            shutil.rmtree(disk.path, ignore_errors=True)
        elif ok:
            subprocess.run(["umount", disk.path])
        if ok:
            shutil.rmtree(folder, ignore_errors=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
