#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Runs the qnot tests on QEMU nodes.

Starts the nodes with run_x86.sh or run_aarch64.sh, drives them over their
serial consoles and reports pass or FAIL per check. Exits with 0 if everything
passes.

Needs QEMU, and mkqnx6fsimg of the SDP in the PATH (source qnxsdp-env.sh).
"""
import argparse
import calendar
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
IDS = [1, 2, 3, 4]
# A line of slog2info, which shows the messages of qnotd on the console. It can
# come between the lines of a command, or after the prompt of the shell.
LOGLINE = re.compile(r"^(?:# )?[A-Z][a-z]{2} [ \d]\d \d\d:\d\d:\d\d\.\d{3}\s+"
                     r"(?:qnotd|qnot-agent)\.\d+\s.*\n?", re.M)
STAMP = re.compile(r"^(?:# )?([A-Z][a-z]{2}) ([ \d]\d) (\d\d):(\d\d):(\d\d\.\d{3})\s+"
                   r"(?:qnotd|qnot-agent)\.\d+\s")
MONTHS = "Jan Feb Mar Apr May Jun Jul Aug Sep Oct Nov Dec".split()
LOGWAIT = 1.5           # slog2info shows a message after up to this long
LOST = 3.0              # qnotd's default lost timeout, in seconds
failures = 0
boot_stops = 0
options = None
workdir = None


def check(ok, what):
    global failures
    print(f"{'pass' if ok else 'FAIL'}: {what}", flush=True)
    if not ok:
        failures += 1
    return ok


def module():
    """Options of qnotd for the transport of this run."""
    links = "vtnet0+vtnet1" if options.links == 2 else "vtnet0"
    return f"-t {options.transport} -o if={links}"


def names(ids):
    return sorted(f"node{i}" for i in ids)


class Node:
    """One QEMU node and its console. log keeps (time, line) over restarts."""

    all = []

    def __init__(self, number):
        self.number = number
        self.log = []
        self.offset = float("inf")      # host time minus node time, see _read()
        self.commands = 0
        self.disk = os.path.join(workdir, f"node{number}.qnx6")
        make_disk(self.disk, number)
        self.process = None
        Node.all.append(self)

    def start(self):
        """Boot. Returns when qnotd serves /net, with the time of that.

        A node that shuts down before its first program starts is started again."""
        global boot_stops
        for _ in range(3):
            served = self.start_once()
            if served:
                return served
            boot_stops += 1
            self.kill()
        raise RuntimeError(f"node{self.number}: shut down during boot three times")

    def start_once(self):
        script = "run_x86.sh" if options.arch == "x86_64" else "run_aarch64.sh"
        self.text = ""
        self.lock = threading.Lock()
        self.offset = float("inf")      # the clock of a new boot can differ
        cpus = options.cpus.split("/") if options.cpus else []
        pin = (["taskset", "-c", cpus[self.number - 1]]
               if self.number <= len(cpus) else [])
        address, port = options.mcast.split(":")
        second = [f"{address}:{int(port) + 1000}"] if options.links == 2 else []
        self.process = subprocess.Popen(
            pin + [os.path.join(HERE, script), str(self.number), options.ifs,
             self.disk, options.mcast] + second,
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, start_new_session=True)
        threading.Thread(target=self._read, args=(self.process,),
                         daemon=True).start()
        since = time.time()
        self.wait(r"serving /net|^Shutdown\[", 120)
        if "\nShutdown[" in self.text and "Welcome to QNX" not in self.text:
            return None
        if "serving /net" not in self.text:
            time.sleep(1)           # the rest of the text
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
                          "ln -sP /lab /config && "
                          "export PATH=$PATH:/lab && mkdir -p /lab/t && "
                          f"export QNOT_LAB={options.transport}")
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
                self.log += [(self._when(line, now), line) for line in lines]

    def _when(self, line, now):
        """The time of a line: for a message of slog2info the time of its stamp,
        on the clock of the host. The shortest delay of all messages so far
        gives the difference of the clocks."""
        stamp = STAMP.match(line)
        if not stamp:
            return now
        month, day, hour, minute, second = stamp.groups()
        node = calendar.timegm((time.gmtime(now).tm_year, MONTHS.index(month) + 1,
                                int(day), int(hour), int(minute), 0)) + float(second)
        self.offset = min(self.offset, now - node)
        return node + self.offset

    def wait(self, pattern, seconds, start=0):
        end = time.time() + seconds
        while True:
            with self.lock:
                match = re.compile(pattern, re.M).search(self.text, start)
            if match or time.time() > end:
                return match
            time.sleep(0.02)

    def logged(self, text, start, end=float("inf")):
        """When a line with this text first appeared in that time, or None. Waits
        for the messages that slog2info has not shown yet."""
        until = time.time() + LOGWAIT
        while True:
            found = next((t for t, line in list(self.log)
                          if start <= t < end and text in line), None)
            if found is not None or time.time() > until:
                return found
            time.sleep(0.05)

    def send(self, text):
        self.process.stdin.write(text.encode())
        self.process.stdin.flush()

    def sh(self, command, seconds=60):
        """Run a shell command. Returns its output and exit status; the status
        is None if it does not end in time."""
        self.commands += 1
        start = len(self.text)
        # The shell echoes the command: there the mark is in two parts. It can
        # echo it twice, and break a long one: the output starts after the last
        # line with that mark.
        self.send(f'{command}; echo "E"ND{self.commands}:$?\r')
        match = self.wait(rf"END{self.commands}:(\d+)", seconds, start)
        if not match:
            return self.text[start:], None
        out = LOGLINE.sub("", self.text[start:match.start()])
        echo = max(out.rfind(f'"E"ND{self.commands}:$?'), 0)
        out = out[echo:].partition("\n")[2]
        return out.strip(), int(match.group(1))

    def nodes(self):
        """The names in /net. Only whole lines count."""
        return sorted(set(re.findall(r"^([\w.-]+)\r?$", self.sh("ls -1 /net")[0],
                                     re.M)))

    def qnotd(self):
        """Process id. Number of threads and of file descriptors, with those of
        its agents. Descriptors 0 to 2 do not count, as agents come and go."""
        out = self.sh("pidin -p qnotd; pidin -p qnotd fd; "
                      "pidin -p qnot-agent; pidin -p qnot-agent fd")[0]
        pid = re.search(r"^\s*(\d+)\s+\d+ \S*qnotd", out, re.M)
        threads = re.findall(r"^\s*\d+\s+\d+ \S*(?:qnotd|qnot-agent)", out, re.M)
        files = re.findall(r"^\s+(\d+)\s+\d+ [r-][w-]", out, re.M)
        return (int(pid.group(1)), len(threads),
                sum(int(fd) > 2 for fd in files))

    def memory(self):
        """Private memory of qnotd, in KiB."""
        out = self.sh(f"cat /proc/{self.qnotd()[0]}/vmstat")[0]
        return int(re.search(r"map_private=0x([0-9a-f]+)", out).group(1), 16) * 4

    def kill(self):
        if self.process and self.process.poll() is None:
            os.killpg(self.process.pid, signal.SIGKILL)
            self.process.wait()

    def link(self, on, nets=None):
        """Cut or restore these network links, or all, with the QEMU monitor."""
        self.send("\x01c")
        time.sleep(0.1)
        for net in range(options.links) if nets is None else nets:
            self.send(f"set_link net{net} {'on' if on else 'off'}\r")
        when = time.time()
        time.sleep(0.1)
        self.send("\x01c")
        return when


def make_disk(path, number):
    """A writable QNX6 disk with qnot-check, a security policy, the key and the
    certificates of the node in tls/, and all keys of the lab in pki/. /tmp
    cannot hold directories or FIFOs."""
    build = path + ".build"
    pki = os.path.join(workdir, "pki")
    if not os.path.exists(pki):
        subprocess.run([os.path.join(HERE, "certs.sh"), pki], check=True)
    with open(build, "w") as f:
        f.write(f"[num_sectors=65536]\n[perms=0755] /qnot-check={options.check}\n"
                f"/policy.bin={workdir}/policy.bin\n"
                f"/qnotd.options={workdir}/qnotd.options\n"
                f"[perms=0600] /tls/node.key={pki}/node{number}.key\n"
                f"[perms=0644] /tls/node.crt={pki}/node{number}.crt\n"
                f"[perms=0644] /tls/ca.crt={pki}/ca.crt\n")
        for name in sorted(os.listdir(pki)):
            if name.endswith((".key", ".crt", ".crl")):
                perms = "0600" if name.endswith(".key") else "0644"
                f.write(f"[perms={perms}] /pki/{name}={pki}/{name}\n")
    with open(f"{workdir}/qnotd.options", "w") as f:
        f.write(module() + "\n")
    if not os.path.exists(f"{workdir}/policy.bin"):
        subprocess.run(["secpolcompile", "-o", f"{workdir}/policy.bin",
                        os.path.join(HERE, "lab.policy"),
                        os.path.join(HERE, "../../examples/qnot.policy")], check=True)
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
    results = re.findall(r"^(?:# )?(pass|FAIL): (.*)$", out, re.M)
    failed = failures
    for result, what in results:
        check(result == "pass", f"{label} {what}")
    if failures > failed:
        print(out)
    if not results or (rc != 0 and failures == failed):
        check(False, f"{label} {program} {arguments}: "
              + ("does not end" if rc is None else f"exit status {rc}") + f"\n{out}")


# ---------------------------------------------------------------------- tests

def test_discovery():
    """Every node lists all; leaving, crashing and coming back."""
    nodes = boot(IDS)
    for i, n in nodes.items():
        check(n.nodes() == names(IDS), f"node{i} lists all nodes")
    nodes[3].sh(f"kill {nodes[3].qnotd()[0]}")
    time.sleep(1)
    for i in (1, 2, 4):
        check(nodes[i].nodes() == names([1, 2, 4]),
              f"node{i}: node3 is gone 1 s after its qnotd stopped")
    nodes[4].kill()
    time.sleep(LOST + 1)
    check(nodes[1].nodes() == names([1, 2]), "node1: killed node4 is gone")
    nodes[4].start()
    time.sleep(1.5)
    for i in (1, 2, 4):
        check(nodes[i].nodes() == names([1, 2, 4]),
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


def test_priority():
    """A server on another node sees the priority of the caller."""
    nodes = boot([1, 2])
    nodes[2].sh("qnot-testrm & :")
    time.sleep(1)
    run_check(nodes[2], "priority /dev/qnot-test 8:8 100:100", "local:")
    run_check(nodes[1], "priority /net/node2/dev/qnot-test "
              "10:10 30:30 8:8 63:63 10:10 100:63", "remote:")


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
    check(all(a[0] <= b[0] + 8 and a[1] == b[1] for a, b in zip(after, before)),
          f"threads and descriptors of qnotd: "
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
    serve(nodes[1], ["node *"], "-v")       # sessions are in the log
    nodes[2].sh(f"kill {nodes[2].qnotd()[0]}; sleep 1; qnot-check sink 60 & :")

    def udp(verb, instance, protocol="QNOT5"):
        nodes[2].sh(f'qnot-check udp "{protocol} {verb} ghost {instance}"')

    def events(since):
        return ["up:" if "with" in line else "down:" for when, line in nodes[1].log
                if when >= since and re.search(r"session (with|ended:) ghost", line)]

    begin = time.time()
    udp("HELLO", 1, "QNOT1")
    time.sleep(0.5 + LOGWAIT)
    check(events(begin) == [], "an announcement of another protocol is ignored")
    udp("HELLO", 1)
    udp("HELLO", 2)                 # restarted
    time.sleep(0.5 + LOGWAIT)
    check(events(begin) == ["up:", "down:", "up:"], "a new instance replaces the "
          f"old one: {' '.join(events(begin))}")
    late = time.time()
    udp("BYE", 1)
    udp("HELLO", 1)
    udp("HELLO", 2)
    time.sleep(0.5 + LOGWAIT)
    check(events(late) == [], "late BYE and HELLO of the old instance are ignored"
          + " ".join([""] + events(late)))
    udp("BYE", 2)
    udp("HELLO", 2)
    time.sleep(0.5 + LOGWAIT)
    check(events(late) == ["down:"], "BYE of the current instance ends it: "
          + " ".join(events(late)))


def test_greeting():
    """A peer is listed only after its greeting, and only with the same one."""
    nodes = boot([1, 2])
    one, two = nodes[1], nodes[2]
    serve(one, ["node *"], net=["insecure"])
    two.sh(f"kill {two.qnotd()[0]}; sleep 1; qnot-check sink 40 & :")
    begin = time.time()
    for name, greeting in (("other", "QNOT5 tls"), ("older", "QNOT4 insecure"),
                           ("mute", ""), ("other", "QNOT5 tls")):
        two.sh(f'qnot-check greet 10.0.0.1 {name} "{greeting}" 4 & :')
        time.sleep(1)
    listed = one.nodes()
    check(listed == ["node1"], f"node1 lists {' '.join(listed)}")
    time.sleep(LOGWAIT)
    for name, greeting in (("other", "QNOT5 tls"), ("older", "QNOT4 insecure")):
        refused = [line for t, line in one.log if t >= begin and
                   re.search(rf"\b{name} refused", line)]
        check(len(refused) == 1 and
              f'{name} refused: another greeting ("{greeting}"' in refused[0],
              f"{name} refused, logged {len(refused)} times")
    check(not one.logged("mute", begin), "a peer without greeting is not logged")
    two.sh('qnot-check greet 10.0.0.1 good "QNOT5 insecure" 4 & :')
    time.sleep(1)
    listed = one.nodes()
    check(listed == ["good", "node1"], f"with the right greeting: {' '.join(listed)}")


def test_tls():
    """Certificates: what qnotd refuses at start, and which nodes it refuses;
    dates, revoked certificates, and the limits of handshakes."""
    nodes = boot([1, 2, 3])
    one, two, three = nodes[1], nodes[2], nodes[3]

    def files(key, cert, ca="ca.crt"):
        return [f"tls key /lab/pki/{key}.key", f"tls cert /lab/pki/{cert}.crt",
                f"tls ca /lab/pki/{ca}"]

    for name, lines, error in (
            ("node1", files("node3", "node3"), "node3.crt: not for the node node1"),
            ("node2", files("cnonly", "cnonly"), "cnonly.crt: not for the node node2"),
            ("node1", files("node2", "node1"), "node2.key: does not belong to the "
             "certificate"),
            ("node2", files("foreign", "foreign"), "foreign.crt: unable to get local "
             "issuer certificate, with the CA of /lab/pki/ca.crt"),
            ("node1", files("node1", "node1", "none.crt"), "none.crt: No such file"),
            ("node1", files("node1", "node1", "node1.crt"), "node1.crt: unable to get "
             "local issuer certificate, with the CA of /lab/pki/node1.crt"),
            ("node1", files("ca", "ca"), "ca.crt: not for the node node1"),
            ("node1", files("node1", "node1", "ca.key"), "ca.key: not a CA "
             "certificate"),
            ("node1", files("node1", "node1") + ["tls crl /lab/pki/none.crl"],
             "none.crl: No such file"),
            ("node1", files("node1", "node1") + ["tls crl /lab/pki/ca.crt"],
             "ca.crt: not a list of revoked certificates (CRL)"),
            ("revoked", files("revoked", "revoked") + ["tls crl /lab/pki/ca.crl"],
             "revoked.crt: certificate revoked, with the CA of /lab/pki/ca.crt"),
            ("old", files("old", "old"), "old.crt: certificate has expired, with the "
             "CA of /lab/pki/ca.crt (the clock of this node says 20"),
            ("early", files("early", "early"), "early.crt: certificate is not yet "
             "valid"),
            ("node1", ["tls key /lab/open.key"] + files("node1", "node1")[1:],
             "open.key: others have access to this key: chmod 600")):
        one.sh("cp /lab/pki/node1.key /lab/open.key; chmod 640 /lab/open.key")
        one.sh(": > /lab/bad; for l in '" + "' '".join(lines) + "'; do echo $l >> /lab/bad; done")
        out, rc = one.sh(f"qnotd -n {name} -c /lab/bad", 5)
        check(rc == 1 and error in out, f"at start: {out}")

    # Fake nodes on node3: an impostor of node2, certificates of another node, of
    # another CA, with the name in the common name only.
    three.sh(f"kill {three.qnotd()[0]}")
    time.sleep(1)
    begin = time.time()
    for name, cert, want, error in (
            ("node3", "node3", "accepted", None),
            ("node2", "node3", "refused", None),     # the transport refuses it
            ("node0", "node3", "refused", "node0 refused: hostname mismatch"),
            ("node4", "cnonly", "refused", "node4 refused: hostname mismatch"),
            ("node5", "foreign", "refused",
             "node5 refused: unable to get local issuer certificate")):
        run_check(three, f"fake 10.0.0.1 {name} {cert} {want}", "fake node:", 30)
        if error:
            check(one.logged(error, begin), f"node1 logs \"{error}\"")
    check(not one.logged("peer down: node2", begin), "the impostor does not end "
          "the session with node2")
    end = time.time() + 10
    while (listed := one.nodes()) != ["node1", "node2"] and time.time() < end:
        time.sleep(0.5)
    check(listed == ["node1", "node2"], f"node1 lists {' '.join(listed)}")
    out, rc = one.sh("ls /net/node2/lab > /dev/null", 10)
    check(rc == 0, f"node2 works after its impostor {out}")

    # Dates and revoked certificates.
    for net, cases in (
            (["tls crl /lab/pki/ca.crl"],
             (("revoked", "refused", "revoked refused: certificate revoked"),
              ("old", "refused", "old refused: certificate has expired"),
              ("early", "refused", "early refused: certificate is not yet valid"),
              ("node3", "accepted", None))),
            (["tls dates ignore"],
             (("old", "accepted", None), ("early", "accepted", None),
              ("revoked", "accepted", None)))):
        serve(one, ["node *", "allow r /", "map uid=0 to 0:0"], net=NET + net)
        begin = time.time()
        for name, want, error in cases:
            run_check(three, f"fake 10.0.0.1 {name} {name} {want}",
                      f"{net[0]}, fake node:", 30)
            if error:
                check(one.logged(error, begin), f"node1 logs \"{error}\"")

    # Silent nodes: 8 in the handshake at a time, each for at most 10 s.
    serve(one, ["node *", "allow r /", "map uid=0 to 0:0"])
    begin = time.time()
    run_check(three, "stall 10.0.0.1 12", "handshakes:", 60)
    for text in ("refused: 8 other handshakes are in progress",
                 "refused: no handshake within 10 s"):
        check(one.logged(text, begin), f"node1 logs \"{text}\"")
    out, rc = one.sh("ls /net/node2/lab > /dev/null", 10)
    check(rc == 0, f"node2 works after the silent nodes {out}")

    # A real node of another CA: neither accepts the other. node1, the client,
    # refuses first, and node2 learns it.
    begin = time.time()
    serve(two, ["node *"], net=["tls key /lab/pki/foreign.key",
                                "tls cert /lab/pki/foreign.crt",
                                "tls ca /lab/pki/other-ca.crt"])
    time.sleep(LOST)
    listed = one.nodes()
    check(listed == names([1]), f"node1 lists {listed} with node2 of another CA")
    listed = two.nodes()
    check(listed == names([2]), f"node2 lists {listed}")
    check(two.logged("node1 refused: this node was refused: tlsv1 alert unknown ca",
                     begin), "node2 logs that node1 refused it")
    serve(two, ["node *", "allow r /"])
    time.sleep(2)
    listed = one.nodes()
    check(listed == names([1, 2]), f"node1 lists {listed} with node2 of "
          "the same CA again")


def test_rekey():
    """New keys after 1 MiB and after 3 s, in both directions at the same time."""
    nodes = boot([1, 2])
    one, two = nodes[1], nodes[2]
    for n in nodes.values():
        serve(n, ["node *", "allow rw /", "map uid=0 to 0:0"], "-v",
              net=NET + ["tls rekey 1M 3s"])
    one.sh("dd if=/dev/urandom of=/tmp/big bs=65536 count=128 2>/dev/null")
    two.sh("dd if=/dev/urandom of=/tmp/big bs=65536 count=128 2>/dev/null")
    begin = time.time()
    one.sh("cp /tmp/big /net/node2/tmp/a & p=$!; cp /net/node2/tmp/big /tmp/b; wait $p",
           120)
    idle = time.time()                  # the checksums are local
    sums = [one.sh("cksum < /tmp/big")[0].split()[:2],
            two.sh("cksum < /tmp/a")[0].split()[:2],
            two.sh("cksum < /tmp/big")[0].split()[:2],
            one.sh("cksum < /tmp/b")[0].split()[:2]]
    check(sums[0] == sums[1] and sums[2] == sums[3] and sums[0] != sums[2],
          f"8 MiB in each direction arrive unchanged: {sums}")
    # The last key can be from just before: the next ones come 3 s later, with
    # the next sign of life.
    time.sleep(max(0, idle + 5.5 - time.time()))
    call = time.time()
    out, rc = one.sh("ls /net/node2/tmp > /dev/null")
    check(rc == 0, f"a call after 5.5 s without calls {out}")
    time.sleep(LOGWAIT)
    # Without calls, the signs of life carry the new keys.
    for n, other in ((one, "node2"), (two, "node1")):
        keys = [t for t, line in n.log if t >= begin and f"new key for {other}" in line]
        check(len(keys) >= 8, f"node{n.number}: {len(keys)} new keys for {other}")
        check(any(idle + 0.5 <= t < call for t in keys),
              f"node{n.number}: a new key without calls")
        check(not n.logged("peer down", begin), f"node{n.number}: no session ended")


def test_tamper():
    """A computer between two nodes reads their traffic, and changes, drops,
    repeats and swaps blocks. Nothing is executed twice."""
    nodes = boot([1, 2, 3])
    one, two, three = nodes[1], nodes[2], nodes[3]
    three.sh(f"kill {three.qnotd()[0]}")
    time.sleep(1)

    def middle(mode, seconds, net):
        start = len(three.text)
        three.sh("qnot-check middle 10.0.0.3 10.0.0.1 7801 10.0.0.2 7802 "
                 f"{mode} {seconds} lab/t/records & :")
        for n, port in ((one, 7801), (two, 7802)):
            serve(n, ["node *", "allow rw /", "map uid=0 to 0:0"],
                  f"-o if=vtnet0,port={port}", net=net)
        return start

    # What it sees. Without TLS it must find the text: the test of the test.
    for net, secret in ((["insecure"], False), (None, True)):
        start = middle("watch", 30, net)
        run_check(one, "records /net/node2/lab/t 9 5", "through the middle:")
        match = three.wait(r"^middle: (\d+) blocks, (\d+) with the text", 60, start)
        blocks, seen = map(int, match.groups()) if match else (0, 0)
        check(blocks > 100 and (seen == 0 if secret else seen > 0),
              f"{'TLS' if secret else 'insecure'}: {seen} of {blocks} blocks show "
              "the path")

    start = middle("change", 190, None)
    # A missing block shows only when the next one comes: some traffic for that,
    # also when the last program waits for its answer.
    for n, other in ((one, "node2"), (two, "node1")):
        n.sh(f"while :; do ls /net/{other}/lab/t > /dev/null 2>&1; sleep 1; done & :")
    for i in range(4):
        one.sh(f"qnot-check records /net/node2/lab/t {i} 110 & :")
        two.sh(f"qnot-check records /net/node1/lab/t {i} 110 & :")
    match = three.wait(r"^middle: \d+ blocks, \d+ with the text", 240, start)
    results = re.findall(r"(pass|FAIL): (middle: .*)$|^(middle: longest .*)$",
                         three.text[start:], re.M)
    check(match and len(results) == 5, f"{len(results)} of 5 lines of the middle")
    for result, what, longest in results:
        check(result != "FAIL", what or longest)
    # The programs end after 110 s and then read their file again, which takes
    # longer on emulated nodes. One that never ends has a call that hangs.
    ended = time.time()
    end = ended + 120
    for n in (one, two):
        while True:
            found = re.findall(r"(pass|FAIL): (records [0-3]: .*)$", n.text, re.M)
            if len(found) >= 12 or time.time() > end:
                break
            time.sleep(1)
        check(len(found) == 12, f"node{n.number}: {len(found)} of 12 results, "
              f"{time.time() - ended:.0f} s after the middle")
        for result, what in found:
            check(result == "pass", f"node{n.number}: {what}")


def test_fuzz():
    """Random and damaged blocks before, during and after the handshake, and
    messages that do not end: qnotd keeps running and keeps its size. Only with
    one link: qnotd reads its input in the same way with two."""
    if options.links == 2:
        print("not with two links")
        return
    nodes = boot([1, 2, 3])
    one, two, three = nodes[1], nodes[2], nodes[3]
    two.sh("mkdir /lab/pub /lab/secret; echo hello > /lab/pub/f; "
           "echo secret > /lab/secret/f")
    hostile = ["allow rw /lab/pub", "map any to 300:301"]
    serve(two, ["node racer"] + hostile + ["node name0"] + hostile +
          ["node node1", "allow rw /", "map uid=0 to 0:0"])
    three.sh(f"kill {three.qnotd()[0]}")
    time.sleep(1)
    seed = random.randrange(10**6)
    run_check(three, f"fuzz 10.0.0.2 20 {seed}", f"seed {seed}:", 90)
    time.sleep(5)
    before, size = two.qnotd(), two.memory()
    run_check(three, f"fuzz 10.0.0.2 90 {seed + 1}", f"seed {seed + 1}:", 180)
    time.sleep(5)
    after, grown = two.qnotd(), two.memory() - size
    # The socket to a node that is gone stays until its name comes again.
    check(after[0] == before[0] and after[2] <= before[2] + 2,
          f"the same qnotd, descriptors: {before[2]} before, {after[2]} after")
    check(grown < 1024, f"memory: {size} KiB before, {grown} KiB more after")
    check(two.sh("cat /lab/pub/f")[0] == "hello", "the file is unchanged")

    start = len(three.text)
    three.sh("qnot-check begin 10.0.0.2 500 10 & :")
    match = three.wait(r"^begun (\d+)", 30, start)
    time.sleep(2)
    grown = two.memory() - size
    check(match and grown < 40 * 1024, f"{match and match.group(1)} messages of "
          f"1 MiB begin and do not end: {grown} KiB more")
    out, rc = one.sh("cat /net/node2/lab/secret/f", 10)
    check((out, rc) == ("secret", 0), f"node1 still uses node2: {out}")
    time.sleep(12)
    check(two.qnotd()[0] == before[0], "the same qnotd")
    grown = two.memory() - size
    check(grown < 1024, f"memory after that session: {grown} KiB more")


def test_forged():
    """Announcements and connections in the name of a node, without its
    certificate: its sessions go on, and its real stop or power failure is
    still seen."""
    nodes = boot([1, 2, 3])
    one, two, three = nodes[1], nodes[2], nodes[3]
    two.sh("qnot-testrm & :")
    three.sh(f"kill {three.qnotd()[0]}")
    time.sleep(1)
    begin, start = time.time(), len(three.text)
    three.sh("qnot-check forge 10.0.0.1 node2 15 & :")
    check(three.wait(r"^forging node2", 15, start), "node3 learns the instance of node2")
    at = len(one.text)
    one.sh("qnot-check steady /net/node2/dev/qnot-test 12 & :")
    match = one.wait(r"steady: (\d+) calls, (\d+) failed", 60, at)
    check(match and int(match.group(1)) > 0 and match.group(2) == "0",
          f"calls of node1 to node2 meanwhile: {match and match.group(0)}")
    check(three.wait(r"^forged$", 30, start), "the forgery ends")
    check(not one.logged("peer down: node2", begin), "node1 keeps its session with node2")
    stop = time.time()
    two.sh(f"kill {two.qnotd()[0]}")
    time.sleep(2)
    down = one.logged("peer down: node2", stop)
    check(down and down - stop < 1.5, "a real stop of node2 is seen at once")
    two.sh(f"qnotd {module()} & :")
    time.sleep(3)
    out, rc = one.sh("ls /net/node2/lab", 10)
    check(rc == 0, "node2 comes back" + ("" if rc == 0 else f": {out}"))
    # node3 announces node2 with its address, and the power of node2 fails.
    start = len(three.text)
    three.sh("qnot-check haunt node2 10.0.0.2 12 & :")
    check(three.wait(r"^(?:# )?haunting node2", 15, start), "node3 announces node2")
    time.sleep(1)
    cut = time.time()
    two.kill()
    time.sleep(LOST + 2)
    down = one.logged("peer down: node2", cut)
    check(down and down - cut < LOST + 1.5, "node2 is lost after "
          f"{down - cut if down else 0:.1f} s, despite the announcements")
    match = three.wait(r"^(?:# )?haunted: (\d+) sent", 20, start)
    check(match and int(match.group(1)) > 0, "node3 has sent announcements")


def test_quiet():
    """No announcement arrives any more, but the connections work: the sessions
    go on, also without calls, and a node that is gone is still lost."""
    nodes = boot([1, 2])
    one, two = nodes[1], nodes[2]
    for n in (one, two):
        n.sh("echo 'block in quick proto 17 from any to 239.255.42.1' > /lab/pf.conf")
        out, rc = n.sh("pfctl -q -e -f /lab/pf.conf")
        if rc != 0:
            raise RuntimeError(f"pf on node{n.number}: {out}")
    begin = time.time()
    time.sleep(3 * LOST)
    for n in (one, two):
        check(not n.logged("peer down", begin), f"node{n.number}: no session ended "
              "without calls")
    out, rc = one.sh("ls /net/node2/lab", 10)
    check(rc == 0, "node1 still uses node2" + ("" if rc == 0 else f": {out}"))
    gone = time.time()
    two.kill()
    time.sleep(LOST + 2)
    down = one.logged("peer down: node2", gone)
    check(down and down - gone < LOST + 1.5, "node2 is lost after "
          f"{down - gone if down else 0:.1f} s, when its power fails")


def test_successor():
    """A node appears after another one was lost while something was sent to it."""
    nodes = boot([1, 2])
    nodes[2].sh(f"kill {nodes[2].qnotd()[0]}")
    nodes[1].sh(f"kill {nodes[1].qnotd()[0]}")
    time.sleep(1)
    nodes[1].sh(f"qnotd {module()} & :")
    time.sleep(1)
    nodes[2].sh('qnot-check udp "QNOT5 HELLO ghost 1"')
    time.sleep(0.5)
    out, rc = nodes[1].sh("ls /net/ghost/tmp", 10)      # nobody listens there
    check(rc not in (0, None), f"a node without qnotd: {out}")
    nodes[2].sh(f"qnotd {module()} & :")
    time.sleep(2)
    out, rc = nodes[1].sh("ls /net/node2/lab", 10)
    check(rc == 0, "the next node answers" + ("" if rc == 0 else f": {out}"))


def test_comeback():
    """qnotd starts again at once, after the other nodes have died."""
    nodes = boot([1, 2, 3])
    one = nodes[1]
    for how in ("stopped", "killed"):
        one.sh("ls /net/node2/lab /net/node3/lab")
        for i in (2, 3):
            nodes[i].kill()
        time.sleep(0.5)
        begin = time.time()
        one.sh(f"kill {'-KILL ' if how == 'killed' else ''}{one.qnotd()[0]}; "
               f"sleep 0.3; qnotd {module()} & :")
        time.sleep(2)
        check(one.logged("serving /net", begin), f"qnotd was {how} and serves /net again")
        for i in (2, 3):
            nodes[i].start()
        time.sleep(2)
        check(one.nodes() == names([1, 2, 3]), "and lists the new nodes")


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
    check("qnotd -t" in one.sh("qnot-on node2 pidin ar")[0], "qnot-on node2 pidin ar")
    for program in ("qnot-on", "qnotd", f"/lib/dll/qnot-{options.transport}.so"):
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
    one.sh(f"qnotd {module()} & :")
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
    nodes[3].sh(f"kill {nodes[3].qnotd()[0]}")      # node3 is the fake nodes
    time.sleep(2)
    check(nodes[1].nodes() == names([1, 2]), "node1 lost node3")
    number = nodes[1].sh("ls -di /net/node2")[0].split()[0]
    begin = time.time()
    run_check(nodes[3], "names 200 10.0.0.1 10.0.0.2", "node3:", 300)
    time.sleep(LOGWAIT)
    for i in (1, 2):
        up = len({line for when, line in nodes[i].log
                  if when >= begin and "peer up: name" in line})
        check(up == 200 and not nodes[i].logged("table full", begin),
              f"node{i} noticed {up} of 200 nodes")
    check(nodes[1].sh("ls -di /net/node2")[0].split()[0] == number,
          "node2 kept its inode number")
    run_check(nodes[1], "pingpong /net/node2/lab/t 1 500", "node2:")
    nodes[3].sh(f"qnotd {module()} & :")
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
    match = nodes[3].wait(r"^(?:# )?(pass|FAIL): (a frame .*)$", 30, start)
    check(match and match.group(1) == "pass",
          match.group(2) if match else "trickle does not end")


def test_interrupt():
    """Interrupts of a read that blocks on another node."""
    nodes = boot([1, 2])
    nodes[2].sh("qnot-testrm -s & :")
    time.sleep(1)
    run_check(nodes[2], "interrupt /dev/qnot-stall 1000", "local:")
    run_check(nodes[1], "interrupt /net/node2/dev/qnot-stall 10000", "remote:", 600)
    run_check(nodes[1], "long /net/node2/dev/null 2000", "remote:", 600)
    nodes[1].sh(f"kill {nodes[1].qnotd()[0]}")
    time.sleep(1)
    run_check(nodes[1], "race 10.0.0.2 /dev/qnot-stall 50000", "race:", 600)


def test_flood():
    """More requests than a node accepts, to a server that does not answer.
    Another node must not notice."""
    nodes = boot([1, 2, 3])
    nodes[2].sh("qnot-check echo /lab/t 1 & :")
    nodes[2].sh("qnot-testrm -s & :")
    nodes[2].sh("qnot-testrm & :")
    time.sleep(1)
    for i in (1, 3):                                # connects the nodes
        nodes[i].sh("ls /net/node2/dev/qnot-stall")
        nodes[i].sh("ls /net/node2/lab/t")
    before = nodes[2].qnotd()
    start = len(nodes[1].text)
    nodes[1].send("qnot-check flood /net/node2/dev/qnot-stall 400 10 &\r")
    time.sleep(5)
    during = nodes[2].qnotd()
    check(during[1] <= 64 + 36, f"qnotd has {during[1]} threads meanwhile")
    out, _ = nodes[3].sh("qnot-check pingpong /net/node2/lab/t 1 500")
    match = re.search(r"pass: (500 of 500 .*longest ([\d.]+) ms)", out)
    check(match and float(match.group(2)) < 500,
          f"node3 meanwhile: {match.group(1) if match else out}")
    nodes[1].send("on -p 30 qnot-check calls /net/node2/dev/qnot-test 20 &\r")
    match = nodes[1].wait(r"\b(?:pass|FAIL): (20 of 20 .*longest ([\d.]+) ms)", 10,
                          start)
    check(match and float(match.group(2)) < 500, "more urgent calls meanwhile: "
          + (match.group(1) if match else "no answer"))
    match = nodes[1].wait(r"\b(pass|FAIL): (.* clients at once: (\d+) refused.*)$",
                          60, start)
    # 56 run and 256 wait.
    check(match and match.group(1) == "pass" and int(match.group(3)) == 88,
          match.group(2) if match else "flood does not end")
    time.sleep(2)
    after = nodes[2].qnotd()
    check(after[0] == before[0] and after[2] == before[2],
          f"descriptors of qnotd: {before[2]} before, {after[2]} after")
    check(nodes[1].sh("ls /net/node2/dev/qnot-stall")[1] == 0,
          "node2 still serves node1")


def test_places():
    """A request that waits for a place starts when another one ends."""
    nodes = boot([1, 2])
    nodes[2].sh("qnot-testrm -s & :")
    time.sleep(1)
    run_check(nodes[1], "places /net/node2/dev/qnot-stall /net/node2/etc/hosts",
              "places:")


def test_descriptors():
    """What qnot-on offers to its program is for this program only."""
    nodes = boot([1, 2, 3])
    one, two, three = nodes[1], nodes[2], nodes[3]
    one.sh("echo text > /lab/f; chmod 600 /lab/f")
    serve(one, [], "-v")                # the keys are enough

    def offer():
        start = len(one.text)
        one.sh("qnot-check grant node2 /lab/f 300 & :")
        match = one.wait(r"^keys (\w+) (\w+)$", 10, start)
        check(match, "node1 offers a file to node2")
        return match.groups()

    def take(node, key):
        return node.sh(f"qnot-check take node1 {key}", 10)

    def refused(node, key, what):
        """By qnotd: the kernel also ties a descriptor to one agent."""
        start = len(one.text)
        result = take(node, key)
        check(result == ("No such file or directory", 1) and
              one.wait(f"node{node.number} has no right to this", 2, start), what)

    keys = offer()
    check(len(set(keys)) == 2, "each key is another one")
    for node, key, what in (
            (three, keys[0], "another node"), (two, "0" * 16, "no key"),
            (two, keys[0][:15] + ("1" if keys[0][15] == "0" else "0"), "a wrong key"),
            (two, keys[0][:15], "a short key"), (two, keys[0] + "0", "a long key"),
            (two, "-" + keys[0][1:], "a sign")):
        refused(node, key, f"{what} gets nothing")
    check(take(two, keys[0]) == ("text", 0), "the right node gets the file")
    refused(two, keys[0], "but not twice")
    one.sh("slay -f qnot-check")
    time.sleep(1)
    refused(two, keys[1], "a key ends with its program")
    keys = offer()
    two.link(False)
    check(one.wait(r"peer down: node2", 10),
          "node2 is lost")
    time.sleep(4)
    two.link(True)
    time.sleep(5)
    refused(two, keys[0], "a key ends with the connection")
    out, rc = one.sh("qnot-on node2 hostname")      # among messages of qnotd
    check(rc == 0 and "node2" in out.split("\n"), "qnot-on works")


def test_agent():
    """The process that executes the requests of a node crashes, or has nothing to
    do."""
    nodes = boot([1, 2, 3])
    one, two, three = nodes[1], nodes[2], nodes[3]
    two.sh("echo text > /lab/f; ln -s /net/node1/lab /lab/loop; qnot-testrm -s & :")
    time.sleep(1)

    def agents():
        """Process id of each agent on node2, by the node that it works for."""
        out = two.sh("pidin -p qnot-agent ar")[0]
        return {name: int(pid) for pid, name in
                re.findall(r"^\s*(\d+) \S*qnot-agent .* (\S+) run rw/\s*$", out, re.M)}

    for n in (one, three):
        n.sh("exec 5< /net/node2/lab/f")
    before = agents()
    check(sorted(before) == ["node1", "node3"], f"an agent per node: {before}")
    start = len(one.text)
    one.send("cat /net/node2/dev/qnot-stall; echo ended $?\r")
    time.sleep(1)
    two.sh(f"kill -KILL {before['node1']}")
    match = one.wait(r"^ended (\d+)$", 5, start)
    check(match and match.group(1) != "0", "a call ends when its agent crashes: "
          + " ".join(re.findall(r"^cat: .*", one.text[start:], re.M)))
    out, rc = one.sh("cat <&5")
    check(rc not in (0, None), f"a file that was open: {out}")
    check(one.sh("cat /net/node2/lab/f") == ("text", 0), "a new open works")
    check(three.sh("cat <&5") == ("text", 0), "node3 has not lost its file")
    after = agents()
    check(after.get("node3") == before["node3"] and
          after.get("node1", before["node1"]) != before["node1"],
          f"one new agent: {after}")
    out, rc = one.sh("ls /net/node2/lab/loop/")
    check(rc not in (0, None) and "No such file" in out,
          f"a link back to /net leads nowhere: {out}")

    one.sh("exec 5<&-")
    time.sleep(40)
    check(list(agents()) == ["node3"], "an agent without files ends")
    check(one.sh("cat /net/node2/lab/f") == ("text", 0), "and starts again")


# The lines of every configuration that say how nodes are protected.
NET = ["tls key /config/tls/node.key", "tls cert /config/tls/node.crt",
       "tls ca /config/tls/ca.crt"]
NETTEXT = "\\n".join(NET)                   # for printf


def serve(node, lines, more="", before="", net=None):
    """Start qnotd again with this configuration."""
    node.sh(": > /lab/conf")
    lines = (NET if net is None else net) + lines
    for line in lines:
        node.sh(f"echo '{line}' >> /lab/conf")
    node.sh(f"kill {node.qnotd()[0]}")
    time.sleep(1)
    node.sh(f"{before} qnotd -c /lab/conf {module()} {more} & :")
    time.sleep(3)


def test_config():
    """The configuration file: what it refuses, and errors in it."""
    nodes = boot([1, 2, 3])
    one, two, three = nodes[1], nodes[2], nodes[3]
    for text, error in (
            ("hello", "1: unknown word: hello"),
            ("# x\\n\\nrun", "3: this line must follow a node: run"),
            ("node a\\nnode a", "2: this node has an entry already: a"),
            ("user 0:0", "1: not possible for qnotd: 0:0"),
            ("user 900", "1: expected: user <uid>:<gid>"),
            ("node a\\nuser 1:1", "2: only one such line, before all nodes: user"),
            ("user 900:1\\nnode a\\nmap any to 900:2",
             "3: this user is only for qnotd: 900:2"),
            ("node a b", "1: expected: node <name>"),
            ("node a\\nallow x /", "2: expected: allow r|rw <path>"),
            ("node a\\nallow r lab", "2: not an absolute path: lab"),
            ("node a\\nallow r /lab/../etc", "2: a path must not contain: .."),
            ("node a\\nmap any", "2: expected: map"),
            ("node a\\nmap uid=x to 1:1", "2: expected: map"),
            ("node a\\nmap uid=1 to 1", "2: expected: map"),
            ("node a\\nmap uid=1 to 1:99999999999", "2: expected: map"),
            ("node a\\nmap any to 1:1 groups 1 2 3 4 5 6 7 8 9",
             "2: too many groups"),
            ("node a\\nmap type= same", "2: expected: map"),
            ("node a\\nmap any same type", "2: expected: map"),
            ("node a\\nmap any same type x_t",
             "2: not a type of the security policy: x_t"),
            ("node a\\nrun x", "2: expected: run"),
            ("insecure x", "1: expected: insecure"),
            ("insecure\\ninsecure", "2: only one such line, before all nodes: insecure"),
            ("node a\\ninsecure", "2: only one such line, before all nodes: insecure"),
            ("tls key", "1: expected: tls key|cert|ca|crl <file>, tls dates ignore "
             "or tls rekey <size> <time>"),
            ("tls dates check", "1: expected: tls key|cert|ca|crl"),
            ("tls rekey 1K 1h", "1: a size from 64K to 64G, such as 1G: 1K"),
            ("tls rekey 1G 2d", "1: a time from 1s to 24h, such as 1h: 2d"),
            ("tls rekey 1G 25h", "1: a time from 1s to 24h, such as 1h: 25h"),
            ("tls dates ignore\ntls dates ignore",
             "2: only one such line, before all nodes: dates"),
            ("tls crl /x\ninsecure", "2: not together with tls lines: insecure"),
            ("tls ca x", "1: not an absolute path: x"),
            ("tls ca /x\\ntls ca /y", "2: only one such line, before all nodes: ca"),
            ("node a\\ntls key /x", "2: only one such line, before all nodes: key"),
            ("insecure\\ntls key /x", "2: not together with the line insecure: tls"),
            ("tls key /x\\ninsecure", "2: not together with tls lines: insecure"),
            ("tls key /x\\ntls cert /y", " needs the lines tls key, tls cert and "
             "tls ca, or the line insecure")):
        out, rc = one.sh(f"printf '{text}\\n' > /lab/bad; qnotd -c /lab/bad", 5)
        check(rc == 1 and f"/lab/bad:{error}" in out, f"an error in the file: {out}")
    out, rc = one.sh("qnotd -c /lab/none", 5)
    check(rc == 1 and "No such file" in out, f"no file: {out}")

    two.sh("cd /lab; mkdir pub public ex ex/ro real secret; chmod 777 pub public ex real "
           "secret ex/ro; for d in pub public real secret; do echo $d > $d/f; "
           "chmod 666 $d/f; done; ln -s /lab/real link; ln -s /lab/secret pub/out; "
           "ln -s ../secret ex/out; ln -s /lab/secret/new ex/dangling; "
           "ln -s ../real/f pub/in; ln -s /lab/secret/f ex/file; cd /")
    serve(two, ["node node1", "  allow r /lab/pub/  # comment",
                "  allow rw /lab/ex", "  allow rw /lab/link", "  allow r /lab/ex/ro",
                "  allow r /proc",
                "  map uid=100 to 200:201", "  map uid=0 to 0:0"])
    far = "/net/node2/lab"

    def allowed(command, output=None, node=one):
        out, rc = node.sh(command, 10)
        check(rc == 0 and output in (None, out), f"allowed: {command}: {out}")

    def refused(command, node=one, error="Permission denied"):
        out, rc = node.sh(command, 10)
        check(rc not in (0, None) and error in out, f"refused: {command}: {out}")

    allowed(f"cat {far}/pub/f", "pub")
    allowed(f"ls {far}/pub")
    allowed(f"cat {far}/pub/in", "real")
    allowed(f"echo new > {far}/ex/f")
    allowed(f"mkdir {far}/ex/d && toybox rmdir {far}/ex/d")
    allowed(f"cat {far}/link/f", "real")
    allowed(f"echo more >> {far}/link/f")
    allowed(f"readlink {far}/pub/out", "/lab/secret")
    for command in (f"echo x > {far}/pub/f", f"echo x >> {far}/pub/new",
                    f"mkdir {far}/pub/d", f"rm -f {far}/pub/f",
                    f"chmod 600 {far}/pub/f", f"touch {far}/pub/f",
                    f"mv {far}/pub/f {far}/ex/g", f"ln {far}/pub/f {far}/ex/g",
                    f"cat {far}/public/f", f"cat {far}/secret/f", f"ls {far}",
                    "ls /net/node2/", "cat /net/node2/etc/hosts",
                    f"cat {far}/pub/out/f", f"ls {far}/ex/out/",
                    f"cat {far}/ex/file", f"echo x > {far}/ex/file",
                    f"echo x > {far}/ex/dangling", f"ln {far}/ex/file {far}/ex/g",
                    f"echo x > {far}/ex/ro/f", f"mv {far}/ex/f {far}/secret/f"):
        refused(command)
    out, _ = two.sh("cat /lab/pub/f /lab/secret/f; ls /lab/secret")
    check(out.split() == ["pub", "secret", "f"], f"nothing has changed: {out}")
    allowed(f"on -u 100:100 sh -c 'echo x > {far}/ex/u'")
    out, _ = two.sh("stat -c %u:%g /lab/ex/u")
    check(out == "200:201", f"the owner of a new file: {out}")
    refused(f"on -u 101:100 cat {far}/pub/f")
    refused("qnot-on node2 hostname")
    for command in (f"cat {far}/pub/f", f"ls {far}/ex", "qnot-on node2 hostname"):
        refused(command, three)
    check(two.sh("cat /net/node3/etc/hosts")[1] == 0, "node2 still uses node3")
    check(three.sh("qnot-on node2 hostname")[1] == 255, "node3 runs nothing there")

    # A node that does not keep to the protocol.
    serve(two, ["node racer", "allow r /lab/pub", "allow r /proc", "map any to 0:0"])
    three.sh(f"kill {three.qnotd()[0]}")
    time.sleep(1)
    for path in ("/proc", "/lab/pub/f"):
        run_check(three, f"raw 10.0.0.2 {path}", "a hostile node:")
    check(two.sh("stat -c %a /lab/pub/f")[0] == "666", "the file has its mode")
    three.sh(f"qnotd {module()} & :")

    # Without "/", a program starts all the same.
    serve(two, ["node *", "allow r /lab/pub", "map any to 300:301", "run"])
    allowed("qnot-on node2 hostname", "node2", three)
    allowed("qnot-on -d /lab/secret node2 cat f", "secret", three)
    refused(f"cat {far}/secret/f", three)
    serve(two, [])
    refused(f"cat {far}/pub/f")
    out, rc = two.sh("qnot-on node1 hostname")
    check((out, rc) == ("node1", 0), "a node that allows nothing runs a program on "
          f"another one: {out}")


def test_identity():
    """The user that the configuration gives to a program of another node."""
    nodes = boot([1, 2])
    one, two = nodes[1], nodes[2]
    far = "/net/node2/lab"
    two.sh("mkdir /lab/own; chmod 777 /lab/own; cd /lab; for i in 502 503; do "
           "echo $i > g$i; toybox chown 0:$i g$i; chmod 640 g$i; done; cd /")
    serve(two, ["node node1", "allow rw /", "run",
                "map uid=0 to 500:501 groups 502 504", "map gid=300 to 600:601",
                "map any same"])
    for user, local in (("0:0", "500:501"), ("77:300", "600:601"),
                        ("78:78", "78:78")):
        name = f"{far}/own/{local.replace(':', '_')}"
        out, rc = one.sh(f"on -u {user} sh -c 'echo > {name}' && "
                         f"stat -c %u:%g {name}")
        check(out == local, f"{user} is {local}: {out}")
        out, _ = one.sh(f"on -u {user} qnot-on -d / node2 sh -c 'pidin -p $$ users'")
        uid, gid = local.split(":")
        check(re.search(rf"sh +{uid} +{gid} +{uid} +{gid}", out),
              f"a program of {user} on node2: {out.splitlines()[-1:]}")
    check(one.sh(f"cat {far}/g502")[0] == "502", "a file of an additional group")
    out, rc = one.sh(f"cat {far}/g503")
    check(rc == 1 and "Permission denied" in out, f"a file of another group: {out}")
    out, rc = one.sh(f"on -u 78:78 cat {far}/g502")
    check(rc == 1 and "Permission denied" in out, "agents do not share groups")
    out, rc = one.sh("cat /net/node2/dev/hd0 | head -c 1")
    check("Permission denied" in out, f"root of node1 is not root on node2: {out}")

    for file, status in (("g502", 0), ("g503", 1)):
        out, rc = one.sh(f"on -u 78:78,502 cat {far}/{file}")
        check(rc == status, f"user 78 with group 502 reads {file}: {out}")
    out, rc = one.sh(f"on -u 78:78,300 sh -c 'echo > {far}/own/more' && "
                     f"stat -c %u:%g {far}/own/more")
    check(out == "78:78", f"map gid= is about the first group only: {out}")

    # More users than agents: one without files gives way.
    results = [one.sh(f"on -u {u}:1 ls {far}/own")[1] for u in range(1000, 1012)]
    check(results == [0] * 12, f"12 users one after the other: {results}")
    for u in range(1000, 1008):
        one.sh(f"on -u {u}:1 sh -c 'sleep 60 < {far}/own/500_501' & :")
    time.sleep(2)
    out, rc = one.sh(f"on -u 1008:1 ls {far}/own")
    check(rc not in (0, None) and "temporarily unavailable" in out,
          f"a ninth user with open files: {out}")
    one.sh("slay -f sleep")
    time.sleep(1)
    check(one.sh(f"on -u 1008:1 ls {far}/own")[1] == 0, "later it works")


def test_noroot():
    """qnotd and its agents do not run as root and cannot get more rights."""
    nodes = boot([1, 2])
    one, two = nodes[1], nodes[2]
    two.sh("qnot-testrm & :; echo secret > /lab/secret; chmod 600 /lab/secret")

    def users(program):
        out = two.sh(f"pidin -p {program} users")[0]
        return sorted(set(re.findall(rf"{program} +(\d+ +\d+ +\d+ +\d+)", out)))

    check([u.split() for u in users("qnotd")] == [["65533"] * 4],
          f"the user of qnotd: {users('qnotd')}")
    start = len(two.text)
    serve(two, ["user 900:901", "node node1", "allow r /", "run",
                "map uid=0 to 2002:2002 groups 3000", "map uid=5 to 2003:2003"],
          before="LD_PRELOAD=qnot-escape.so")
    check([u.split() for u in users("qnotd")] == [["900", "901"] * 2],
          f"the user of the configuration: {users('qnotd')}")
    for user in ("0:0", "5:5"):
        out, rc = one.sh(f"on -u {user} cat /net/node2/etc/hosts > /dev/null")
        check(rc == 0, f"user {user} of node1 reads a file {out}")
    out, rc = one.sh("qnot-on node2 cat /lab/secret")       # an agent for both
    check(rc == 1 and "Permission denied" in out, f"root of node1: {out}")
    for program, user in (("qnotd", 900), ("qnot-agent", 2002), ("qnot-agent", 2003)):
        check(two.wait(rf"pass: {program} of user {user}: end", 10, start),
              f"all attempts of {program} of user {user}")
    for result, what in re.findall(r"(pass|FAIL): (qnot\S+ of user .*)",
                                   two.text[start:]):
        check(result == "pass", what)

    # Root, where the configuration says so, has all rights.
    serve(two, ["node node1", "allow rw /", "run", "map uid=0 to 0:0",
                "map uid=5 to 2003:2003"], "-p 200 -P 100")
    two.sh("on -u 7:7 sleep 100 & :")
    out, rc = one.sh("qnot-on node2 slay -f sleep")
    check(two.sh("pidin ar | grep 'sleep 100' | grep -v grep")[1] == 1,
          f"root of node1 ends a program of another user: {out}")
    run_check(one, "priority /net/node2/dev/qnot-test 100:100 200:200 10:10",
              "an agent of root:")
    check([u.split() for u in users("qnotd")] == [["65533"] * 4],
          "qnotd with threads of priority 100")
    out, rc = one.sh("on -u 5:5 cat /net/node2/etc/hosts > /dev/null")
    check(rc == 0, f"and an agent without root {out}")

    # As many users as a file may need.
    two.sh(f"printf '{NETTEXT}\\n' > /lab/many; echo 'node *' >> /lab/many; "
           "echo 'allow r /' >> /lab/many; "
           "i=1000; while [ $i -lt 1300 ]; do "
           "echo map uid=$i to $((i+2000)):$i groups $((i+4000)); i=$((i+1)); "
           "done >> /lab/many", 30)
    two.sh(f"kill {two.qnotd()[0]}")
    time.sleep(1)
    two.sh(f"qnotd -c /lab/many {module()} & :")
    time.sleep(3)
    for u in (1000, 1299):
        out, rc = one.sh(f"on -u {u}:1 cat /net/node2/etc/hosts > /dev/null")
        check(rc == 0, f"300 users, number {u} {out}")
    out = two.sh("pidin -p qnot-agent users")[0]
    check(re.search(r"3299 +1299 .* 5299", out), "with its group")


def test_policy():
    """The security policy of examples/ with that of lab.policy."""
    nodes = boot([1, 2])
    one, two = nodes[1], nodes[2]
    two.sh("chmod 777 /lab/t; cd /lab; echo group > g; toybox chown 0:3000 g; "
           "chmod 640 g; echo secret > secret; chmod 600 secret; cd /")
    for n in (one, two):
        n.sh(f"kill {n.qnotd()[0]}")
        time.sleep(1)
        out, rc = n.sh("ln -sPf /lab/policy.bin /proc/boot/secpol.bin && secpolpush")
        # qnotd reads its key as its own user, so the key is that user's.
        n.sh("toybox chown 65533:65533 /lab/tls/node.key")
        check(rc == 0, f"node{n.number} has a policy {out}")
    two.sh("on -T secret_t qnot-testrm & :")
    daemon, hmi = "on -T qnotd_t -u 65533:65533", "on -T hmi_t -u 2001:2001"
    for text, error in (
            ("map any same", "with a security policy this line needs a type"),
            ("map any same type none_t", "not a type of the security policy")):
        out, rc = two.sh(f"printf 'node a\\n{text}\\n' > /lab/bad; "
                         f"{daemon} qnotd -c /lab/bad", 5)
        check(rc == 1 and error in out, f"an error in the file: {out}")
    start = len(two.text)
    for n, before in ((one, daemon + ",3000"), (two, "ESCAPE_USER=2001 "
                       f"LD_PRELOAD=qnot-escape.so {daemon}")):
        n.sh(f"printf '{NETTEXT}\\nnode *\\nallow rw /\\nrun\\nmap type=hmi_t to 2001:2001 "
             "groups 3000 type agent_hmi_t\\n' > /lab/conf; "
             f"{before} qnotd -c /lab/conf {module()} & :")
    time.sleep(4)

    def result(command, output=None, status=0):
        out, rc = one.sh(command, 15)
        check(rc == status and output in (None, out), f"{command}: {out}")

    far = "/net/node2"
    result(f"{hmi} cat {far}/lab/g", "group")
    result(f"cat {far}/lab/g", f"cat: {far}/lab/g: Permission denied", 1)
    result(f"{hmi} cat {far}/lab/secret",
           f"cat: {far}/lab/secret: Permission denied", 1)
    run_check(one, "files /net/node2/lab/t /lab/t", "a program with a type:",
              program=f"{hmi} qnot-check")
    run_check(one, "notify /net/node2/lab/t", "a program with a type:",
              program=f"{hmi} qnot-check")
    result(f"echo in | {hmi} qnot-on -d / node2 tr a-z A-Z", "IN")
    out, _ = one.sh(f"{hmi} qnot-on -d / node2 sh -c \"pidin -p \\$\\$ users\"")
    check(re.search(r"2001 +2001 +2001 +2001 +2001 +2001 +3000", out),
          f"a program on node2: {out.splitlines()[-1:]}")
    out, _ = one.sh("pidin -p qnot-agent users")
    check("65534" in out and "3000" not in out, "an agent does not have the "
          f"groups of qnotd: {out.splitlines()[-1:]}")

    # What the policy does not allow.
    result(f"{hmi} head -c 4 {far}/dev/random > /dev/null", "")
    out, rc = two.sh("qnot-check calls /dev/qnot-test 100")
    check(rc == 0, f"a server with a type of its own answers here: {out}")
    out, rc = one.sh(f"{hmi} qnot-check calls {far}/dev/qnot-test 1")
    check(rc not in (0, None), f"but not to node1: {out}")
    for who, allowed in (("2002:2002", False), ("2002:3000", True),
                         ("2002:2002,3000", True)):
        for path in ("/net", f"{far}/lab/g", "/net/node1/etc/hosts"):
            out, rc = one.sh(f"on -T hmi_t -u {who} ls {path} > /dev/null")
            check((rc == 0) == allowed and (allowed or "Permission denied" in out),
                  f"{who} may {'' if allowed else 'not '}use {path} {out}")
    out, rc = one.sh(f"on -T hmi_t -u 2002:2002 mkdir {far}/lab/t/d")
    check(rc == 1 and "Permission denied" in out, f"nor change anything: {out}")

    for program, user in (("qnotd", 65533), ("qnot-agent", 2001)):
        check(two.wait(rf"pass: {program} of user {user}: end", 10, start),
              f"all attempts of {program} of user {user}")
    for ok, what in re.findall(r"(pass|FAIL): (qnot\S+ of user .*)",
                               two.text[start:]):
        check(ok == "pass", what)

    # qnotd itself without a type.
    serve(two, ["node node1", "allow rw /", "run", "map type=hmi_t to 2001:2001 "
                "groups 3000 type agent_hmi_t"])
    result(f"{hmi} cat {far}/lab/g", "group")
    out, rc = one.sh(f"{hmi} qnot-check calls {far}/dev/qnot-test 1")
    check(rc not in (0, None), f"a type for an agent of a qnotd without one: {out}")
    check(two.sh("qnot-on -d / node1 hostname")[1] == 255, "root without a type "
          "has no map line on node1")
    out, rc = one.sh(f"{hmi} qnot-on -d / node2 hostname")
    check(out == "node2", f"qnot-on to this node: {out}")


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
        # Only an open() at the moment when the manager ends gives this one.
        seen[i] = [line for line in re.findall(r"watch: (.*: .*)$",
                                               n.text[start[i]:], re.M)
                   if line != "opened again: No such process"]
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
        f"i=0; while [ $i -lt {count} ]; do qnotd -q {module()} & p=$!; "
        "sleep 1.5; kill $p; wait $p; echo stopped $?; i=$((i+1)); done",
        count * 15)
    codes = re.findall(r"stopped (\d+)", out)
    check(codes == ["0"] * count, f"{codes.count('0')} of {count} stops are clean"
          + "".join(f", status {c}" for c in codes if c != "0"))
    nodes[2].sh(f"qnotd {module()} & :")
    for i in (1, 2):
        end = time.time() + seconds + 30
        while time.time() < end:
            found = re.findall(r"^(?:# )?(pass|FAIL): (hammer .*)$",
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
    time.sleep(1)
    far = "/net/node2"
    count = 5000 if options.arch == "x86_64" else 1000      # emulated: slower
    # Reads and writes of 1 MiB, the longest message of qnot.
    bulk = [f"dd if={far}/dev/zero of=/dev/null bs=1048576",
            f"dd if=/dev/zero of={far}/dev/null bs=1048576"]
    small = [f"qnot-check load {far}/dev/qnot-test 600"] * 8

    def timeouts():
        line = "retransmit timeout" if options.transport == "tcp" else "T3 data time out"
        return sum(int(re.search(rf"(\d+) {line}", n.sh(
            f"netstat -s -p {options.transport} | grep '{line}'")[0]).group(1))
                   for n in nodes.values())

    for how, path in ("read", "/dev/zero"), ("write", "/dev/null"):
        run_check(nodes[1], f"stream {far}{path} {how} 10", "one program:")

    # The limit in ms for 99% of the calls only finds clear mistakes: times on
    # QEMU vary. An emulated node has none.
    for label, where, limit, priority, node, programs in (
            ("local", "", 1, 10, None, []),
            ("remote", far, 1, 10, None, []),
            ("remote, bulk data of the same node", far, 5, 10, 1, bulk),
            ("remote at priority 30, bulk data of the same node",
             far, 5, 30, 1, bulk),
            ("remote, bulk data of another node", far, 5, 10, 3, bulk),
            ("remote, 8 busy programs of the same node", far, 5, 10, 1, small),
            ("remote at priority 30, 8 busy programs of the same node",
             far, 5, 30, 1, small)):
        if options.arch != "x86_64":
            limit = float("inf")
        for program in programs:
            nodes[node].sh(f"{program} > /dev/null 2>&1 & pids=\"$pids $!\"")
        time.sleep(1)
        for command in (f"calls {where}/dev/qnot-test {count}",
                        f"pingpong {where}/lab/t 1 {count}"):
            before = timeouts()
            out, _ = nodes[1].sh(f"on -p {priority} qnot-check {command}", 600)
            lost = timeouts() - before
            if command.startswith("pingpong"):      # several calls each
                limit *= 3
            match = re.search(rf"({count} of {count} .* 99% ([\d.]+), .*"
                              r"longest [\d.]+ ms)", out)
            # Packets that the network of the lab loses say nothing about qnot.
            check(match and (lost or float(match.group(2)) < limit),
                  f"{label}: {match.group(1) if match else out}"
                  + (f" ({lost} timeouts)" if lost else ""))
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
        found = re.findall(r"^(?:# )?(pass|FAIL): (records .*)$",
                           nodes[1].text[start:], re.M)
        if len(found) == 24:
            break
        time.sleep(1)
    check(len(found) == 24, f"{cuts} cuts, {len(found)} of 24 results")
    for result, what in found:
        check(result == "pass", what)


def test_links():
    """Two links between the nodes: one fails, both fail, and nodes that have only
    one. Needs --links 2."""
    if options.links != 2:
        print("not with one link")
        return
    nodes = boot([1, 2, 3])
    one, two, three = nodes[1], nodes[2], nodes[3]
    for n in nodes.values():
        n.sh("qnot-testrm & :")
    time.sleep(1)
    emulated = options.arch != "x86_64"
    # SCTP sends again after rto, 100 ms, and then after twice that.
    short, device = 2000 if emulated else 500, "/dev/qnot-test"

    def steady(node, far, seconds, actions=(), traffic=""):
        """Calls from a node, while something happens at these times. Returns the
        numbers of calls and of failed ones, and the longest wait in ms."""
        if traffic:
            node.sh(f"{traffic} > /dev/null 2>&1 & pids=\"$pids $!\"")
        start = len(node.text)
        node.sh(f"qnot-check steady /net/{far}{device} {seconds} & :")
        if not node.wait(r"\bsteady$", 20, start):
            raise RuntimeError("qnot-check steady does not start")
        begin = time.time()
        for when, action in actions:
            time.sleep(max(0, begin + when - time.time()))
            action()
        match = node.wait(r"steady: (\d+) calls, (\d+) failed \(\d+\), longest (\d+) ms",
                          seconds + 60, start)
        if traffic:
            node.sh("kill $pids; wait $pids; pids=")
        return tuple(map(int, match.groups())) if match else (0, -1, 10**6)

    def cut(node, nets, on=False):
        return lambda: node.link(on, nets)

    begin = time.time()
    bulk = f"dd if=/net/node2/dev/zero of=/dev/null bs=1048576"
    for n in (one, two):
        for net in (0, 1):
            for traffic in ("", bulk):
                calls, failed, longest = steady(one, "node2", 6, (
                    (1.5, cut(n, [net])), (3.5, cut(n, [net], True))), traffic)
                # Without a wait on the first link it was not cut.
                check(failed == 0 and (20 if net == 0 else -1) < longest < short,
                      f"link {net} cut at node{n.number}"
                      f"{', bulk data' if traffic else ''}: {calls} calls, {failed} "
                      f"failed, longest {longest} ms")
    turns = [(1 + 2.4 * i + at, cut(two, [i % 2], on))
             for i in range(10) for at, on in ((0, False), (1.2, True))]
    calls, failed, longest = steady(one, "node2", 27, turns)
    check(failed == 0 and 20 < longest < short, f"links cut in turn: {calls} calls, "
          f"{failed} failed, longest {longest} ms")
    calls, failed, longest = steady(one, "node2", 6, (
        (1, cut(two, [0, 1])), (2, cut(two, [0, 1], True))))
    check(failed == 0 and 900 < longest < 3000, f"both links cut for 1 s: {calls} calls, "
          f"{failed} failed, longest {longest} ms")
    for n in (one, two):
        check(not n.logged("peer down", begin), f"node{n.number}: no session ended")

    begin = time.time()
    calls, failed, longest = steady(one, "node2", 12, (
        (1, cut(two, [0, 1])), (6, cut(two, [0, 1], True))))
    lost = one.logged("peer down: node2", begin)
    check(failed > 0 and lost and longest < (LOST + 1.5) * 1000,
          f"both links cut for 5 s: node2 is lost, {calls} calls, {failed} failed, "
          f"longest {longest} ms")
    time.sleep(1)
    check(steady(one, "node2", 1)[1] == 0, "and comes back")

    # Writes while one link or the other is cut.
    start, seconds, cuts = len(one.text), 60, 0
    for i in range(4):
        one.sh(f"qnot-check records /net/node2/lab/t {i} {seconds} & :")
    end = time.time() + seconds - 5
    while time.time() < end:
        n, net = random.choice((one, two)), random.choice((0, 1))
        n.link(False, [net])
        time.sleep(random.uniform(0.1, 2))
        n.link(True, [net])
        time.sleep(random.uniform(0.8, 2))
        cuts += 1
    found = []
    end = time.time() + 40
    while len(found) < 12 and time.time() < end:
        found = re.findall(r"^(?:# )?(pass|FAIL): (records .*)$", one.text[start:], re.M)
        time.sleep(1)
    check(len(found) == 12, f"{cuts} cuts of one link, {len(found)} of 12 results")
    for result, what in found:
        check(result == "pass" and " writes failed" not in what or ": 0 writes" in what,
              what)

    # One link is down when qnotd starts.
    for net in (0, 1):
        two.sh(f"kill {two.qnotd()[0]}")
        two.link(False, [net])
        time.sleep(1)
        two.sh(f"qnotd {module()} & :")
        time.sleep(3)
        calls, failed, longest = steady(one, "node2", 2)
        back = steady(two, "node1", 2)
        check(failed == back[1] == 0, f"link {net} is down when qnotd starts: "
              f"{calls} and {back[0]} calls, {failed} and {back[1]} failed")
        two.link(True, [net])
        time.sleep(2)
        other = cut(two, [1 - net])
        calls, failed, longest = steady(one, "node2", 4, (
            (1, other), (3, cut(two, [1 - net], True))))
        check(failed == 0 and longest < short, f"link {net} is up again and takes "
              f"over: {failed} failed, longest {longest} ms")
        time.sleep(1)

    # A node with one link, among nodes with two.
    for net in (0, 1):
        three.sh(f"kill {three.qnotd()[0]}")
        time.sleep(1)
        three.sh(f"qnotd -t {options.transport} -o if=vtnet{net} & :")
        time.sleep(3)
        calls, failed, longest = steady(one, "node3", 2)
        back = steady(three, "node2", 2)
        check(failed == back[1] == 0, f"node3 has only link {net}: {calls} and "
              f"{back[0]} calls, {failed} and {back[1]} failed")


def test_nomem():
    """Allocations of qnotd fail: on the node of the files, then on the node of
    the programs."""
    nodes = boot([1, 2])
    nodes[2].sh("qnot-testrm & :")
    for n in nodes.values():
        n.sh(f"kill {n.qnotd()[0]}")
        time.sleep(1)
        n.sh(f"LD_PRELOAD=qnot-nomem.so qnotd {module()} & :")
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
            match = nodes[1].wait(r"^(?:# )?(pass|FAIL): (strain: .*)$", 90, start)
            nodes[i].sh("echo 0 > /tmp/nomem")
            time.sleep(max(1, LOGWAIT))
            count = next((line for t, line in reversed(nodes[i].log)
                          if t > begin and "nomem:" in line), "nomem: nothing")
            check(match and match.group(1) == "pass",
                  f"node{i}, {count[count.index('nomem:') + 7:]}: " +
                  (match.group(2) if match else "a call does not return"))
            if not match:
                for n in nodes.values():
                    print(n.sh("pidin; pidin -p qnotd fd; netstat -an")[0])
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
                if (listed := n.nodes()) != names(nodes):
                    check(False, f"node{j} lists {listed}")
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
        elif len(down) < 2:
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
        for when, line in sorted(n.log, key=lambda e: e[0]) + [(0, "serving /net")]:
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
        check(n.nodes() == names(IDS), f"node{i} lists all nodes")
        _, threads, fds = n.qnotd()
        check(threads < 60 and fds < 60,
              f"node{i}: qnotd has {threads} threads, {fds} descriptors")
    check(total["copies"] > 0 and total["corrupted"] == 0,
          f"{len(outages)} outages, {total['copies']} copies, "
          f"{total['corrupted']} corrupted, {total['failed']} laps interrupted")
    check(total["othererror"] == 0, "interrupted copies fail with EHOSTDOWN, or "
          "ENOENT after a restart")
    # A lost node is noticed after LOST seconds, so no call can wait much longer.
    check(longest < 10, f"longest copy {longest:.1f} s")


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


QUICK = ["discovery", "greeting", "tls", "rekey", "forged", "quiet", "successor",
         "comeback", "files", "testrm", "equal", "priority", "notify", "interrupt",
         "flood", "places", "config", "identity", "noroot", "policy", "descriptors"]
# The tests whose result depends on the transport. The others test qnotd, the
# agents and the configuration: with TCP they suffice.
TRANSPORT = ["discovery", "lost", "instance", "greeting", "tls", "rekey", "tamper",
             "fuzz", "forged", "quiet", "successor", "comeback", "slow", "flood",
             "stop", "records", "links", "join", "churn", "latency"]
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
    parser.add_argument("--transport", choices=("tcp", "sctp"), default="tcp")
    parser.add_argument("--links", type=int, choices=(1, 2), default=1,
                        help="networks between the nodes; 2 needs sctp")
    parser.add_argument("--seconds", type=int, default=600,
                        help="length of the churn test (default %(default)s)")
    parser.add_argument("--cpus", metavar="LIST/LIST/...",
                        help="CPUs of this computer for node 1, 2, ..., as for "
                        "taskset; makes the times of the latency test steadier")
    parser.add_argument("--seed", type=int, default=int(time.time()),
                        help="repeat a random order")
    parser.add_argument("--quick", action="store_true",
                        help="run " + ", ".join(QUICK) + " and the named tests")
    parser.add_argument("--transport-tests", action="store_true",
                        help="run " + ", ".join(TRANSPORT) + " and the named tests")
    parser.add_argument("tests", nargs="*", metavar="test",
                        help="default: all, see below")
    options = parser.parse_args()
    if options.quick:
        options.tests = QUICK + [t for t in options.tests if t not in QUICK]
    if options.transport_tests:
        options.tests = ([t for t in TESTS if t in TRANSPORT and t not in options.tests]
                         + options.tests)
    if options.links == 2 and options.transport != "sctp":
        parser.error("--links 2 needs --transport sctp")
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
            begin = time.time()
            try:
                TESTS[name]()
            except RuntimeError as error:
                check(False, str(error))
            for n in Node.all:
                n.kill()
            Node.all.clear()
            print(f"{name}: {time.time() - begin:.0f} s", flush=True)
    if boot_stops:
        print(f"{boot_stops} times a node shut down during boot and was started again")
    print(f"{failures} failed" if failures else "all passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
