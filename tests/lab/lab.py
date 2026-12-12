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
        # The rest of the line can still be on its way.
        end = time.time() + 5
        while (served := self.logged("serving /net", since)) is None:
            if time.time() > end:
                raise RuntimeError(f"node{self.number}: no time of serving /net"
                                   f" since {since}: {self.log[-5:]}")
            time.sleep(0.01)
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
            *lines, rest = (rest + data).split("\n")
            with self.lock:
                self.text += data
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


def test_equal():
    """The same calls on local paths and on paths of another node."""
    nodes = boot([1, 2])
    for n in nodes.values():
        n.sh("qnot-testrm & :")
    time.sleep(1)
    for kind, path in (("file", "/lab/t"), ("fifo", "/lab/t"), ("shm", "/dev/shmem"),
                       ("device", "/dev/qnot-test"), ("tty", "/dev/ser1"),
                       ("proc", "/proc"), ("null", "/dev")):
        run_check(nodes[1], f"equal {kind} {path} /net/node2{path}", f"{kind}:")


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


def test_instance():
    """Late announcements of a qnotd that has been replaced."""
    nodes = boot([1, 2])

    def udp(verb, instance):
        nodes[2].sh(f'qnot-check udp "QNOT1 {verb} ghost {instance}"')

    def events(since):
        return [line.split()[2] for when, line in nodes[1].log
                if when >= since and re.search(r"peer (up|down): ghost", line)]

    begin = time.time()
    udp("HELLO", 1)
    udp("HELLO", 2)                 # restarted
    time.sleep(0.5)
    check(events(begin) == ["up:", "down:", "up:"], "a new instance replaces the "
          f"old one: {' '.join(events(begin))}")
    late = time.time()
    udp("BYE", 1)
    udp("HELLO", 1)
    udp("HELLO", 2)
    time.sleep(0.5)
    check(events(late) == [], "late BYE and HELLO of the old instance are ignored"
          + " ".join([""] + events(late)))
    udp("BYE", 2)
    udp("HELLO", 2)
    time.sleep(0.5)
    check(events(late) == ["down:"], "BYE of the current instance ends it: "
          + " ".join(events(late)))


def test_on():
    """qnot-on runs programs on another node."""
    nodes = boot([1, 2, 3])
    one, two = nodes[1], nodes[2]
    two.sh("mkdir -p /lab/d; echo two > /lab/d/f; qnot-check echo /lab/t 1 & :")
    one.sh("head -c 10000000 /dev/random > /lab/big")

    def expect(command, output, status=0):
        out, rc = one.sh(command, 30)
        check((out, rc) == (output, status), f"{command}: {out!r}, status {rc}")

    def running(name):
        return len(re.findall(rf"\d+ .*\b{name}\b",
                              two.sh(f"pidin -p {name} -F '%a %n' 2>/dev/null")[0]))

    def gone(name, seconds=5):
        end = time.time() + seconds
        while running(name) and time.time() < end:
            time.sleep(0.2)
        return running(name) == 0

    expect("qnot-on node2 hostname", "node2")
    expect("qnot-on node1 hostname", "node1")
    check("qnotd -o" in one.sh("qnot-on node2 pidin ar")[0], "qnot-on node2 pidin ar")
    for program in ("qnot-on", "qnotd", "/lib/dll/qnot-tcp.so"):
        name = program.split("/")[-1]
        check(one.sh(f"use {program} | cat")[0].startswith(name + " - "), f"use {program}")
    expect("qnot-on node2 sh -c 'exit 7'", "", 7)
    expect("qnot-on node2 sh -c 'kill -9 $$'", "", 137)
    expect("qnot-on node2 nothere", "qnot-on: nothere: No such file or directory", 127)
    expect("qnot-on node2 /etc/hosts", "qnot-on: /etc/hosts: Permission denied", 126)
    expect("qnot-on node9 ls", "qnot-on: node9: no such node", 255)
    expect("qnot-on -d /lab/d node2 cat f", "two")
    expect("qnot-on -d /lab/none node2 ls",
           "qnot-on: /lab/none: No such file or directory", 255)
    expect("V='a b' qnot-on node2 sh -c 'echo \"$V\" \"$1\"' x 'c  d'", "a b c  d")
    expect("qnot-on node2 sh -c 'echo out; echo err >&2' 2>/dev/null", "out")
    expect("echo text | qnot-on node2 cat | tr a-z A-Z", "TEXT")
    expect("qnot-on node2 cat < /lab/big | cksum; echo",
           one.sh("cksum < /lab/big")[0])
    expect("qnot-on node2 sh -c 'cat > /dev/null; echo end' < /dev/null", "end")
    two.sh("chmod 755 /lab/d; echo > /lab/d/root; chmod 644 /lab/d/root")
    expect("on -u 100:200 qnot-on -d / node2 sh -c 'echo > /lab/d/root' 2>/dev/null",
           "", 1)
    out = one.sh("on -u 100:200 qnot-on -d / node2 sh -c 'pidin -p $$ users'")[0]
    check(re.search(r"sh +100 +200 +100 +200", out), "a program has the user and "
          "group of qnot-on")
    expect("qnot-on node2 sh -c 'while :; do echo y; done' | head -n 2", "y\ny")
    check(gone("ksh") or running("ksh") == 1, "a program without a reader ends")
    out = one.sh("qnot-on node2 sh -c 'pidin -p $$ fds'")[0]
    open_files = re.findall(r"^\s+(\d+)\s+\d+ [r-][w-]", out, re.M)
    check(open_files == ["0", "1", "2"],
          f"a program has only the files {' '.join(open_files)}")

    # The terminal: typed text, Ctrl-C, a shell.
    def typed(command, *keys):
        start = len(one.text)
        one.send(command + "\r")
        for key in keys:
            time.sleep(1.5)
            one.send(key)
        time.sleep(1.5)
        status = one.sh("echo status $?")[0]
        return one.text[start:], status

    text, status = typed("qnot-on node2 sleep 100", "\x03")
    check(status == "status 130" and gone("sleep"), f"Ctrl-C ends it: {status}")
    text, status = typed("qnot-on node2 sh", "hostname\r", "exit 3\r")
    check("\nnode2\n" in text and status == "status 3", f"a shell: {status}")
    text, status = typed("qnot-on node2 tr a-z A-Z", "typed\r", "\x04")
    check("\nTYPED\n" in text and status == "status 0", f"typed text: {status}")
    one.sh(f"kill {one.qnotd()[0]}")
    time.sleep(1)
    one.sh("qnotd -o if=vtnet0 & :")
    time.sleep(3)
    text, status = typed("qnot-on node2 tr a-z A-Z", "typed\r", "\x04")
    check("\nTYPED\n" in text and status == "status 0",
          f"typed text, with a qnotd of the same terminal: {status}")

    # Many programs do not use up the threads.
    before = two.qnotd()
    for _ in range(80):
        one.sh("qnot-on node2 sleep 300 & :")
    time.sleep(3)
    check(running("sleep") == 80, f"{running('sleep')} of 80 programs run")
    check(two.qnotd()[1] < 40, f"qnotd has {two.qnotd()[1]} threads")
    run_check(one, "pingpong /net/node2/lab/t 1 500", "meanwhile:")
    one.sh("slay -f -s KILL qnot-on")
    check(gone("sleep", 10), "programs end when qnot-on is killed")
    time.sleep(1)
    after = two.qnotd()
    check(after[0] == before[0] and after[2] <= before[2],
          f"descriptors of qnotd: {before[2]} before, {after[2]} after")

    one.sh("qnot-on node2 sleep 300 & :")
    start = len(one.text)
    one.send("qnot-on node3 sleep 300; echo lost $?\r")
    time.sleep(1)
    nodes[3].kill()
    match = one.wait(r"^lost (\d+)$", 10, start)
    check(match and match.group(1) == "255", "qnot-on fails when the node is lost: "
          + " ".join(re.findall(r"qnot-on: .*", one.text[start:])))
    check(running("sleep") == 1, "the program on node2 still runs")
    one.kill()
    check(gone("sleep", 10), "a program ends when the node of qnot-on is lost")


def test_names():
    """200 nodes come and go, more than the tables hold at a time."""
    nodes = boot([1, 2, 3])
    nodes[2].sh("qnot-check echo /lab/t 1 & :")
    nodes[3].sh("echo hello > /lab/t/hello")
    # An open file of a node that is lost, and whose slot is used again.
    nodes[1].sh("(while [ ! -e /lab/go ]; do sleep 1; done; cat; echo old file $?)"
                " < /net/node3/lab/t/hello & :")
    time.sleep(1)
    nodes[3].kill()
    time.sleep(LOST + 2)
    check(nodes[1].nodes() == names([1, 2]), "node1 lost node3")
    number = nodes[1].sh("ls -di /net/node2")[0].split()[0]
    begin = time.time()
    run_check(nodes[1], "names 200", "node1:", 300)
    for i in (1, 2):
        up = len({line for when, line in nodes[i].log
                  if when >= begin and "peer up: name" in line})
        check(up == 200 and not nodes[i].logged("table full", begin),
              f"node{i} noticed {up} of 200 nodes")
    check(nodes[1].sh("ls -di /net/node2")[0].split()[0] == number,
          "node2 kept its inode number")
    run_check(nodes[1], "pingpong /net/node2/lab/t 1 500", "node2:")
    nodes[3].start()
    nodes[3].sh("echo hello > /lab/t/hello")        # the disk may have lost it
    time.sleep(3)
    for i in (1, 2):
        check(nodes[i].nodes() == names([1, 2, 3]), f"node{i} lists node3 again")
    out, _ = nodes[1].sh("cat /net/node3/lab/t/hello")
    check(out == "hello", f"node1 reads a file of node3: {out}")
    start = len(nodes[1].text)
    nodes[1].sh("echo > /lab/go")
    match = nodes[1].wait(r"old file (\d+)$", 10, start)
    out = nodes[1].text[start:]
    check(match and match.group(1) != "0" and "Host is down" in out,
          "the file that was open before is invalid: "
          + " ".join(re.findall(r"cat: .*", out)))


def test_slow():
    """A peer that sends a frame very slowly does not delay the others."""
    nodes = boot([1, 2, 3])
    nodes[2].sh("qnot-check echo /lab/t 1 & :")
    time.sleep(1)

    def rounds():
        start = time.time()
        out, _ = nodes[1].sh("qnot-check pingpong /net/node2/lab/t 1 2000", 60)
        match = re.search(r"pass: (2000 of 2000 .*longest ([\d.]+) ms)", out)
        return (time.time() - start, float(match.group(2)) / 1000,
                match.group(1)) if match else (99, 99, out)

    usual = rounds()
    start = len(nodes[3].text)
    nodes[3].send("qnot-check trickle 10.0.0.2 20\r")
    nodes[3].wait("^trickling", 10, start)
    slow = rounds()
    check(slow[0] < 2 * usual[0] + 1 and slow[1] < 0.5,
          f"round trips meanwhile take {slow[0]:.1f} s, usually {usual[0]:.1f} s: "
          + slow[2])
    match = nodes[3].wait(r"^(pass|FAIL): (a frame .*)$", 30, start)
    check(match and match.group(1) == "pass",
          match.group(2) if match else "trickle does not end")


def test_interrupt():
    """Interrupts of a read that blocks on another node."""
    nodes = boot([1, 2])
    nodes[2].sh("qnot-testrm -s & :")
    time.sleep(1)
    run_check(nodes[2], "interrupt /dev/qnot-stall 1000", "local:")
    run_check(nodes[1], "interrupt /net/node2/dev/qnot-stall 10000", "remote:", 600)
    nodes[1].sh(f"kill {nodes[1].qnotd()[0]}")
    time.sleep(1)
    run_check(nodes[1], "race 10.0.0.2 /dev/qnot-stall 50000", "race:", 600)


def test_flood():
    """More requests than a node accepts, to a server that does not answer.
    Another node must not notice."""
    nodes = boot([1, 2, 3])
    nodes[2].sh("qnot-check echo /lab/t 1 & :")
    nodes[2].sh("qnot-testrm -s & :")
    time.sleep(1)
    for i in (1, 3):                                # connects the nodes
        nodes[i].sh("ls /net/node2/dev/qnot-stall")
        nodes[i].sh("ls /net/node2/lab/t")
    before = nodes[2].qnotd()
    start = len(nodes[1].text)
    nodes[1].send("qnot-check flood /net/node2/dev/qnot-stall 400 10\r")
    time.sleep(5)
    during = nodes[2].qnotd()
    check(during[1] <= 64 + 14, f"qnotd has {during[1]} threads meanwhile")
    out, _ = nodes[3].sh("qnot-check pingpong /net/node2/lab/t 1 500")
    match = re.search(r"pass: (500 of 500 .*longest ([\d.]+) ms)", out)
    check(match and float(match.group(2)) < 500,
          f"node3 meanwhile: {match.group(1) if match else out}")
    match = nodes[1].wait(r"^(pass|FAIL): (.* clients at once: (\d+) refused.*)$",
                          60, start)
    # 64 run and 256 wait.
    check(match and match.group(1) == "pass" and int(match.group(3)) == 80,
          match.group(2) if match else "flood does not end")
    time.sleep(2)
    after = nodes[2].qnotd()
    check(after[0] == before[0] and after[2] == before[2],
          f"descriptors of qnotd: {before[2]} before, {after[2]} after")
    check(nodes[1].sh("ls /net/node2/dev/qnot-stall")[1] == 0,
          "node2 still serves node1")


def test_stuck():
    """A resource manager receives no messages any more, and the node that has
    files open there is lost."""
    nodes = boot([1, 2, 3])
    nodes[2].sh("qnot-check echo /lab/t 1 & :")
    nodes[2].send("qnot-testrm & pid=$!\r")
    time.sleep(1)
    for i in (1, 3):                                # connects the nodes
        nodes[i].sh("ls /net/node2/lab/t")
    before = nodes[2].qnotd()
    for _ in range(10):                             # files in use, and idle ones
        nodes[1].sh("qnot-check watch /net/node2/dev/qnot-test 600 & :")
        nodes[1].sh("sleep 600 < /net/node2/dev/qnot-test & :")
    time.sleep(1)
    during = nodes[2].qnotd()
    check(during[2] >= before[2] + 20,
          f"descriptors of qnotd: {before[2]} before, {during[2]} with 20 files")
    nodes[2].sh("kill -STOP $pid")
    time.sleep(1)
    begin = time.time()
    nodes[1].kill()
    time.sleep(6)
    check(nodes[2].logged("peer down: node1", begin), "node2 lost node1")
    out, _ = nodes[3].sh("qnot-check pingpong /net/node2/lab/t 1 500")
    match = re.search(r"pass: (500 of 500 .*longest ([\d.]+) ms)", out)
    check(match and float(match.group(2)) < 500,
          f"node3 meanwhile: {match.group(1) if match else out}")
    nodes[1].start()
    time.sleep(3)
    out, rc = nodes[1].sh("ls /net/node2/lab", 15)
    check(rc == 0, "node1 returns and reads a directory of node2")
    nodes[2].sh("kill -CONT $pid")
    time.sleep(3)
    after = nodes[2].qnotd()
    check(after[0] == before[0] and after[2] <= before[2] + 1,
          f"descriptors of qnotd: {after[2]} after the manager continues")


def test_load():
    """Several programs on three nodes, on shared and on own files."""
    nodes = boot([1, 2, 3])
    for n in nodes.values():
        n.sh("qnot-testrm & :")
    time.sleep(1)
    start = {i: len(n.text) for i, n in nodes.items()}
    for i, n in nodes.items():
        for j in nodes:
            n.sh(f"qnot-check load /net/node{j}/dev/qnot-test 30 & :")
            n.sh(f"qnot-check hammer /net/node{j}/lab/t {i}a 30 & :")
            n.sh(f"qnot-check hammer /net/node{j}/lab/t {i}b 30 & :")
    for i, n in nodes.items():
        end = time.time() + 60
        while time.time() < end:
            found = re.findall(r"(pass|FAIL): (.*(?:shared device|hammer).*)$",
                               n.text[start[i]:], re.M)
            if len(found) == 9:
                break
            time.sleep(1)
        check(len(found) == 9, f"node{i}: {len(found)} of 9 programs ended")
        for result, what in found:
            failed = re.search(r"(\d+) failed", what)
            check(result == "pass" and (not failed or failed.group(1) == "0"),
                  f"node{i}: {what}")


def test_restart():
    """A resource manager is restarted while a program uses it."""
    nodes = boot([1, 2])

    def manager():
        nodes[2].send("qnot-testrm & pid=$!\r")
        time.sleep(1)

    manager()
    start = {i: len(n.text) for i, n in nodes.items()}
    nodes[2].sh("qnot-check watch /dev/qnot-test 8 & :")
    nodes[1].sh("qnot-check watch /net/node2/dev/qnot-test 8 & :")
    time.sleep(2)
    nodes[2].sh("kill $pid")
    time.sleep(2)
    manager()
    seen = {}
    for i, n in nodes.items():
        n.wait("watch: end", 20, start[i])
        seen[i] = re.findall(r"watch: (.*: .*)$", n.text[start[i]:], re.M)
    check(seen[1] == seen[2], f"a program on node1 sees {seen[1]}, "
          f"on node2 {seen[2]}")
    check(len(seen[1]) > 3 and seen[1][-1] == "opened again: No error",
          "the device can be opened again")


def test_stop():
    """qnotd is stopped 50 times while programs use it."""
    nodes = boot([1, 2])
    count = 50
    seconds = count * 2 + 20
    for i in (1, 2, 3, 4):
        nodes[1].sh(f"qnot-check hammer /net/node2/lab/t {i} {seconds} & :")
        # The same from the node whose qnotd stops.
        nodes[2].sh(f"qnot-check hammer /net/node1/lab/t {i} {seconds} & :")
    start = {i: len(nodes[i].text) for i in (1, 2)}
    nodes[2].sh(f"kill {nodes[2].qnotd()[0]}")
    time.sleep(1)
    out, _ = nodes[2].sh(
        f"i=0; while [ $i -lt {count} ]; do qnotd -q -o if=vtnet0 & p=$!; "
        "sleep 1.5; kill $p; wait $p; echo stopped $?; i=$((i+1)); done",
        count * 15)
    codes = re.findall(r"stopped (\d+)", out)
    check(codes == ["0"] * count, f"{codes.count('0')} of {count} stops are clean"
          + "".join(f", status {c}" for c in codes if c != "0"))
    nodes[2].sh("qnotd -o if=vtnet0 & :")
    for i in (1, 2):
        end = time.time() + seconds + 30
        while time.time() < end:
            found = re.findall(r"^(pass|FAIL): (hammer .*)$",
                               nodes[i].text[start[i]:], re.M)
            if len(found) == 4:
                break
            time.sleep(1)
        check(len(found) == 4, f"node{i}: {len(found)} of 4 programs ended")
        for result, what in found:
            check(result == "pass", f"node{i}: {what}")
    check(nodes[1].nodes() == names([1, 2]), "node1 lists both nodes")


def test_latency():
    """Round trips between two nodes, without and with other traffic."""
    nodes = boot([1, 2, 3])
    for n in nodes.values():
        n.sh("qnot-testrm & :")
        n.sh("qnot-check echo /lab/t 1 & :")
        # Else each long message overflows the network of the lab, and its
        # retransmission timeouts are all that is measured.
        out, rc = n.sh("sysctl " + " ".join(
            f"net.inet.tcp.{name}=32768" for name in
            ("sendspace", "recvspace", "sendbuf_max", "recvbuf_max")))
        check(rc == 0, f"node{n.number}: small TCP windows"
              + (f": {out}" if rc else ""))
    time.sleep(1)
    far = "/net/node2"
    count = 5000 if options.arch == "x86_64" else 1000      # emulated: slower
    # Reads and writes of 1 MiB, the longest message of qnot.
    bulk = [f"dd if={far}/dev/zero of=/dev/null bs=1048576",
            f"dd if=/dev/zero of={far}/dev/null bs=1048576"]
    small = [f"qnot-check load {far}/dev/qnot-test 600"] * 8

    def timeouts():
        return sum(int(re.search(r"(\d+) retransmit timeout", n.sh(
            "netstat -s -p tcp | grep 'retransmit timeout'")[0]).group(1))
                   for n in nodes.values())

    for label, where, limit, node, programs in (
            ("local", "", 1, None, []),
            ("remote", far, 1, None, []),
            ("remote, bulk data of the same node", far, 2, 1, bulk),
            ("remote, bulk data of another node", far, 2, 3, bulk),
            ("remote, 8 busy programs of the same node", far, 2, 1, small)):
        for program in programs:
            nodes[node].sh(f"{program} > /dev/null 2>&1 & pids=\"$pids $!\"")
        time.sleep(1)
        for command in (f"calls {where}/dev/qnot-test {count}",
                        f"pingpong {where}/lab/t 1 {count}"):
            before = timeouts()
            out, _ = nodes[1].sh(f"qnot-check {command}", 600)
            lost = timeouts() - before
            match = re.search(rf"({count} of {count} .*longest ([\d.]+) ms)", out)
            check(match and float(match.group(2)) < limit * 1000,
                  f"{label}: {match.group(1) if match else out}"
                  + (f" ({lost} TCP timeouts)" if lost else ""))
        if programs:
            nodes[node].sh("kill $pids; wait $pids; pids=")


def test_records():
    """Writes while the link is cut: those that were confirmed are in the file,
    none is executed twice or late."""
    nodes = boot([1, 2])
    start, seconds = len(nodes[1].text), 180
    for i in range(8):
        nodes[1].sh(f"qnot-check records /net/node2/lab/t {i} {seconds} & :")
    end = time.time() + seconds - 10
    cuts = 0
    while time.time() < end:
        time.sleep(random.uniform(1, 3))
        nodes[2].link(False)
        # Around the time after which a node is lost, and some longer ones.
        time.sleep(random.choice((random.uniform(0.5, 2), random.uniform(2.5, 4),
                                  random.uniform(5, 8))))
        nodes[2].link(True)
        cuts += 1
    end = time.time() + 60
    while time.time() < end:
        found = re.findall(r"^(pass|FAIL): (records .*)$",
                           nodes[1].text[start:], re.M)
        if len(found) == 16:
            break
        time.sleep(1)
    check(len(found) == 16, f"{cuts} cuts, {len(found)} of 16 results")
    for result, what in found:
        check(result == "pass", what)


def test_nomem():
    """Allocations of qnotd fail: on the node of the files, then on the node of
    the programs."""
    nodes = boot([1, 2])
    nodes[2].sh("qnot-testrm & :")
    for n in nodes.values():
        n.sh(f"kill {n.qnotd()[0]}")
        time.sleep(1)
        n.sh("LD_PRELOAD=qnot-nomem.so qnotd -o if=vtnet0 & :")
    time.sleep(4)
    strain = "strain /net/node2/lab/t /net/node2/dev/qnot-test"
    run_check(nodes[1], f"{strain} 5", "usual:")
    before = {i: n.qnotd() for i, n in nodes.items()}
    for i in (2, 1):
        for rate in (1000, 100, 10):
            start, begin = len(nodes[1].text), time.time()
            nodes[1].sh(f"qnot-check {strain} 30 & :")
            nodes[1].wait("^straining", 20, start)
            nodes[i].sh(f"echo {rate} > /tmp/nomem")
            match = nodes[1].wait(r"^(pass|FAIL): (strain: .*)$", 90, start)
            nodes[i].sh("echo 0 > /tmp/nomem")
            time.sleep(1)
            count = next((line for t, line in reversed(nodes[i].log)
                          if t > begin and "nomem:" in line), "nomem: nothing")
            check(match and match.group(1) == "pass",
                  f"node{i}, {count[count.index('nomem:') + 7:]}: " +
                  (match.group(2) if match else "a call does not return"))
            if match and match.group(1) != "pass":
                print("\n".join(re.findall(r"^(?:wrong|other error): .*",
                                           nodes[1].text[start:], re.M)))
    time.sleep(5)
    run_check(nodes[1], f"{strain} 5", "afterwards:")
    run_check(nodes[1], "notify /net/node2/lab/t", "afterwards:")
    for i, n in nodes.items():
        after = n.qnotd()
        check(after[0] == before[i][0] and after[2] <= before[i][2] + 1,
              f"node{i}: the same qnotd, descriptors: {before[i][2]} before, "
              f"{after[2]} after")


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
