#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Runs the qnot tests on QEMU nodes.

Starts the nodes with run_x86.sh or run_aarch64.sh, drives them over their
serial consoles and reports pass or FAIL per check. Exits with 0 if everything
passes.

Needs QEMU, and mkqnx6fsimg of the SDP in the PATH (source qnxsdp-env.sh).
"""
import argparse
import atexit
import os
import random
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
IDS = [1, 2, 3, 4, 5]
LOST = 3.0              # qnotd's default lost timeout, in seconds
failures = 0
options = None
workdir = None


def check(ok, what):
    global failures
    print(f"{'pass' if ok else 'FAIL'}: {what}", flush=True)
    if not ok:
        failures += 1
    return ok


def names(ids):
    return sorted(f"node{i}" for i in ids)


class Node:
    """One QEMU node and its console. log keeps (time, line) over restarts."""

    all = []

    def __init__(self, number):
        self.number = number
        self.log = []
        self.commands = 0
        self.disk = os.path.join(workdir, f"node{number}.qnx6")
        make_disk(self.disk)
        self.process = None
        Node.all.append(self)

    def start(self):
        """Boot. Returns when qnotd serves /net, with the time of that."""
        script = "run_x86.sh" if options.arch == "x86_64" else "run_aarch64.sh"
        self.text = ""
        self.lock = threading.Lock()
        self.process = subprocess.Popen(
            [os.path.join(HERE, script), str(self.number), options.ifs,
             self.disk, options.mcast],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, start_new_session=True)
        threading.Thread(target=self._read, args=(self.process,),
                         daemon=True).start()
        since = time.time()
        if not self.wait(r"serving /net", 120):
            raise RuntimeError(f"node{self.number} does not start:\n"
                               + self.text[-1500:])
        served = self.logged("serving /net", since)
        time.sleep(0.5)
        self.send("\r")
        out, rc = self.sh("umount /config; mount -t qnx6 /dev/hd0 /lab && "
                          "export PATH=$PATH:/lab && mkdir -p /lab/t")
        if rc != 0:
            raise RuntimeError(f"node{self.number}: no disk: {out}")
        return served

    def _read(self, process):
        rest = ""
        while True:
            data = os.read(process.stdout.fileno(), 65536)
            if not data:
                return
            now = time.time()
            data = data.decode("latin1").replace("\r", "")
            with self.lock:
                self.text += data
            *lines, rest = (rest + data).split("\n")
            self.log += [(now, line) for line in lines]

    def wait(self, pattern, seconds, start=0):
        end = time.time() + seconds
        while True:
            with self.lock:
                match = re.compile(pattern, re.M).search(self.text, start)
            if match or time.time() > end:
                return match
            time.sleep(0.02)

    def logged(self, text, start, end=float("inf")):
        """When a line with this text first appeared in that time, or None."""
        return next((t for t, line in list(self.log)
                     if start <= t < end and text in line), None)

    def send(self, text):
        self.process.stdin.write(text.encode())
        self.process.stdin.flush()

    def sh(self, command, seconds=60):
        """Run a shell command. Returns its output and exit status; the status
        is None if it does not end in time."""
        self.commands += 1
        start = len(self.text)
        # The shell echoes the command: there the mark is in two parts.
        self.send(f'{command}; echo "E"ND{self.commands}:$?\r')
        match = self.wait(rf"END{self.commands}:(\d+)", seconds, start)
        if not match:
            return self.text[start:], None
        out = self.text[start:match.start()].partition("\n")[2]
        return out.strip(), int(match.group(1))

    def nodes(self):
        return sorted(set(re.findall(r"\bnode\d\b", self.sh("ls /net")[0])))

    def qnotd(self):
        """Process id, number of threads, number of file descriptors."""
        out = self.sh("pidin -p qnotd; pidin -p qnotd fd")[0]
        threads = re.findall(r"^\s*(\d+)\s+\d+ \S*qnotd", out, re.M)
        return (int(threads[0]), len(threads),
                len(re.findall(r"^\s+\d+\s+\d+ [r-][w-]", out, re.M)))

    def kill(self):
        if self.process and self.process.poll() is None:
            os.killpg(self.process.pid, signal.SIGKILL)
            self.process.wait()

    def link(self, on):
        """Cut or restore the network link, with the QEMU monitor."""
        self.send("\x01c")
        time.sleep(0.1)
        self.send(f"set_link net0 {'on' if on else 'off'}\r")
        when = time.time()
        time.sleep(0.1)
        self.send("\x01c")
        return when


def make_disk(path):
    """A writable QNX6 disk with qnot-check. /tmp cannot hold directories or
    FIFOs."""
    build = path + ".build"
    with open(build, "w") as f:
        f.write(f"[num_sectors=65536]\n[perms=0755] /qnot-check={options.check}\n")
    subprocess.run(["mkqnx6fsimg", build, path], check=True,
                   stdout=subprocess.DEVNULL)


def boot(ids):
    nodes = {i: Node(i) for i in ids}
    for n in nodes.values():
        n.start()
    time.sleep(2)
    return nodes


def run_check(node, arguments, label, seconds=120, program="qnot-check"):
    """Run qnot-check on a node. Its checks count as ours."""
    out, rc = node.sh(f"{program} {arguments}", seconds)
    results = re.findall(r"^(pass|FAIL): (.*)$", out, re.M)
    for result, what in results:
        check(result == "pass", f"{label} {what}")
    if rc != 0 or not results:
        check(False, f"{label} {program} {arguments}: "
              + ("does not end" if rc is None else f"exit status {rc}") + f"\n{out}")


# ---------------------------------------------------------------------- tests

def test_discovery():
    """Every node lists all; leaving, crashing and coming back."""
    nodes = boot(IDS)
    for i, n in nodes.items():
        check(n.nodes() == names(IDS), f"node{i} lists five nodes")
    nodes[3].sh(f"kill {nodes[3].qnotd()[0]}")
    time.sleep(1)
    for i in (1, 2, 4, 5):
        check(nodes[i].nodes() == names([1, 2, 4, 5]),
              f"node{i}: node3 is gone 1 s after its qnotd stopped")
    nodes[4].kill()
    time.sleep(LOST + 1)
    check(nodes[1].nodes() == names([1, 2, 5]), "node1: killed node4 is gone")
    nodes[4].start()
    time.sleep(1.5)
    for i in (1, 2, 4, 5):
        check(nodes[i].nodes() == names([1, 2, 4, 5]),
              f"node{i}: node4 is back")


def test_files():
    """Files on another node."""
    nodes = boot([1, 2, 3])
    run_check(nodes[1], "files /net/node2/lab/t /net/node3/lab/t", "remote:")
    run_check(nodes[1], "files /net/node1/lab/t /net/node3/lab/t",
              "own name:")
    for path in ("/", "/dev", "/etc", "/lab"):
        mine = set(nodes[1].sh(f"ls /net/node3{path}")[0].split())
        other = set(nodes[3].sh(f"ls {path}")[0].split())
        check(mine == other and other, f"node1 lists {path} of node3")


def test_testrm():
    """qnot-testrm on another node."""
    nodes = boot([1, 2])
    nodes[2].send("qnot-testrm &\r")
    time.sleep(1)
    run_check(nodes[1], "-c /net/node2/dev/qnot-test", "testrm:",
              program="qnot-testrm")


def test_notify():
    """select(), poll() and ionotify()."""
    nodes = boot([1, 2, 3])
    far = "/net/node2/lab/t"
    run_check(nodes[2], "notify /lab/t", "local:")
    run_check(nodes[1], f"notify {far}", "remote:")
    run_check(nodes[1], f"mixed {far} /net/node3/lab/t /lab/t", "mixed:")

    nodes[2].sh("for i in 1 2 3 4; do qnot-check echo /lab/t $i & done; :")
    time.sleep(1)
    out, _ = nodes[1].sh(f"for i in 1 2 3 4; do qnot-check pingpong {far} $i "
                         "2000 & done; wait", 120)
    results = re.findall(r"pass: 2000 of 2000 (.*)", out)
    check(len(results) == 4, "four times 2000 round trips at once, "
          + (results[0] if results else out))

    before = [nodes[i].qnotd()[1:] for i in (1, 2)]
    run_check(nodes[1], f"leak {far} 10000", "leak:", 300)
    time.sleep(1)
    after = [nodes[i].qnotd()[1:] for i in (1, 2)]
    check(before == after, f"threads and descriptors of qnotd: "
          f"{before} before, {after} after")

    # The shell of node2 must not read its console meanwhile.
    nodes[2].send("toybox sleep 6\r")
    time.sleep(1)
    start = len(nodes[1].text)
    nodes[1].send("qnot-check wait /net/node2/dev/ser1 3\r")
    nodes[1].wait("waiting", 10, start)
    nodes[2].send("hello\r")
    check(nodes[1].wait(r"read: 'hello'", 3, start), "typing on node2 wakes node1")
    nodes[1].wait(r"poll returned", 10, start)


def test_lost():
    """poll() on a node that is killed."""
    nodes = boot([1, 2])
    nodes[2].sh("qnot-check mixed /lab/t")
    start = len(nodes[1].text)
    nodes[1].send("qnot-check wait /net/node2/lab/t/mixed 30\r")
    nodes[1].wait("waiting", 10, start)
    nodes[2].kill()
    when = time.time()
    found = nodes[1].wait(r"ready after .* read: errno 264", 15, start)
    check(found, f"poll returns {time.time() - when:.1f} s after node2 is "
          "killed, and the read fails with EHOSTDOWN")


def test_join():
    """How fast a new node is seen. Five rounds in random order."""
    seen, sees = [], []
    for _ in range(5):
        order = random.sample(IDS, len(IDS))
        nodes = {}
        for i in order:
            begin = time.time()
            new = nodes[i] = Node(i)
            served = new.start()
            time.sleep(2)
            for j, n in nodes.items():
                if n.nodes() != names(nodes):
                    check(False, f"node{j} lists {n.nodes()}")
                if j == i:
                    continue
                for who, whom, result in ((n, i, seen), (new, j, sees)):
                    t = who.logged(f"peer up: node{whom}", begin)
                    result.append(t - served if t else 99)
        for n in nodes.values():
            n.kill()
    check(max(seen) < 2, f"others list a new node within {max(0, *seen):.2f} s")
    check(max(sees) < 2, f"a new node lists all others within {max(sees):.2f} s")


def test_churn():
    """Nodes are killed and links cut while files are copied."""
    nodes = {i: Node(i) for i in IDS}

    def up(i):
        served = nodes[i].start()
        nodes[i].send(f"qnot-check snowball {i} &\r")
        return served

    for i in IDS:
        up(i)
    time.sleep(5)
    begin = time.time()
    down, outages = {}, []          # outages: [node, kind, from, to]
    while time.time() - begin < options.seconds or down:
        if time.time() - begin < options.seconds:
            time.sleep(random.uniform(1, 4))
            i = random.choice(IDS)
        else:
            i = next(iter(down))    # the end: everything back
        if i in down:
            outage = down.pop(i)
            outage[3] = up(i) if outage[1] == "kill" else nodes[i].link(True)
        elif len(down) < 3:
            kind = random.choice(("kill", "cut"))
            if kind == "kill":
                when = time.time()
                nodes[i].kill()
            else:
                when = nodes[i].link(False)
            down[i] = [i, kind, when, None]
            outages.append(down[i])
    end = time.time()
    time.sleep(30)
    churn_times(nodes, outages, end)

    total = dict.fromkeys(("laps", "copies", "failed", "corrupted", "othererror"), 0)
    longest = 0.0
    for i, n in nodes.items():
        last, late = None, []
        for when, line in n.log + [(0, "serving /net")]:
            match = re.search(r"SNOW laps \d+.*longest ([\d.]+)", line)
            if match:
                last = match
                late += [int(re.search(r"laps (\d+)", line).group(1))] * (when > end + 10)
            elif "serving /net" in line and last:   # its counters end here
                for key in total:
                    total[key] += int(re.search(rf"{key} (\d+)", last.group(0)).group(1))
                longest = max(longest, float(last.group(1)))
                last = None
        check(len(late) > 1 and late[-1] > late[0], f"node{i} copies after the end")
        check(n.nodes() == names(IDS), f"node{i} lists five nodes")
        _, threads, fds = n.qnotd()
        check(threads < 20 and fds < 60,
              f"node{i}: qnotd has {threads} threads, {fds} descriptors")
    check(total["copies"] > 0 and total["corrupted"] == 0,
          f"{len(outages)} outages, {total['copies']} copies, "
          f"{total['corrupted']} corrupted, {total['failed']} laps interrupted")
    check(total["othererror"] == 0, "interrupted copies fail with EHOSTDOWN, or "
          "ENOENT after a restart")
    print(f"      longest copy {longest:.1f} s")


def churn_times(nodes, outages, end):
    """How fast the others noticed each outage and each return. Observers
    that were down themselves at the time are left out."""
    def away(j, start, stop):
        return any(o[0] == j and o[2] < stop and o[3] > start for o in outages)

    leave, back, missing = [], [], 0
    for i, _, off, on in outages:
        for j in IDS:
            if j == i or away(j, off - 5, min(on, off + 5)):
                continue
            lost = nodes[j].logged(f"peer down: node{i}", off, on)
            if lost:
                leave.append(lost - off)
            elif on - off > LOST + 1.5:
                missing += 1
            stop = min([o[2] for o in outages if o[0] in (i, j) and o[2] > on]
                       + [end + 30])
            if not lost or away(j, off - 5, on):
                continue
            seen = nodes[j].logged(f"peer up: node{i}", lost, stop)
            if seen:
                back.append(max(0.0, seen - on))
            elif stop - on > LOST:
                missing += 1
    check(missing == 0, f"every outage and return noticed ({missing} missing)")
    if leave:
        check(max(leave) < LOST + 1, f"lost nodes noticed within {max(leave):.1f} s")
    if back:
        check(max(back) < 2, f"returning nodes noticed within {max(back):.1f} s")


TESTS = {name[5:]: f for name, f in list(globals().items())
         if name.startswith("test_")}


def main():
    global options, workdir
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="tests:\n" + "\n".join(f"  {n:10} {f.__doc__}" for n, f in TESTS.items()))
    parser.add_argument("--arch", choices=("x86_64", "aarch64le"), default="x86_64")
    parser.add_argument("--ifs", required=True, help="boot image of a node")
    parser.add_argument("--check", required=True, help="the qnot-check program")
    parser.add_argument("--mcast", default="230.0.0.1:1234",
                        help="network of the nodes (default %(default)s)")
    parser.add_argument("--seconds", type=int, default=600,
                        help="length of the churn test (default %(default)s)")
    parser.add_argument("--seed", type=int, default=int(time.time()),
                        help="repeat a random order")
    parser.add_argument("tests", nargs="*", metavar="test",
                        help="default: all, see below")
    options = parser.parse_args()
    unknown = set(options.tests) - set(TESTS)
    if unknown:
        parser.error("no such test: " + ", ".join(sorted(unknown)))
    options.ifs = os.path.abspath(options.ifs)
    options.check = os.path.abspath(options.check)
    for path in (options.ifs, options.check):
        if not os.path.exists(path):
            parser.error(f"{path} does not exist")

    atexit.register(lambda: [n.kill() for n in Node.all])
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
    random.seed(options.seed)
    print(f"seed {options.seed}", flush=True)
    with tempfile.TemporaryDirectory(prefix="qnot-lab-") as workdir:
        for name in options.tests or TESTS:
            print(f"--- {name}", flush=True)
            try:
                TESTS[name]()
            except RuntimeError as error:
                check(False, str(error))
            for n in Node.all:
                n.kill()
            Node.all.clear()
    print(f"{failures} failed" if failures else "all passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
