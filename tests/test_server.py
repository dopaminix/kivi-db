"""Integration tests for kivi-db: start real server processes on localhost and talk to them over TCP.

    make test                                   # builds bin/server, then runs this file
    make test-asan / make test-tsan             # same tests against a sanitizer build
    KIVI_SERVER=path/to/server python3 tests/test_server.py [-k pattern]

Standard library only. Each cluster runs in a temporary directory (one subdirectory per node with its
server.conf, kivi.db and logs); set KIVI_KEEP_LOGS=1 to keep it.
"""
import os
import shutil
import signal
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SERVER = os.path.abspath(os.environ.get("KIVI_SERVER", os.path.join(ROOT, "bin", "server")))
SLOW = 4 if "tsan" in SERVER else 1  # ThreadSanitizer builds run several times slower
SANITIZER_MARKERS = ("ERROR: AddressSanitizer", "ERROR: LeakSanitizer", "runtime error:",
                     "WARNING: ThreadSanitizer")


def wait_for(cond, timeout=10, what="condition"):
    deadline = time.time() + timeout * SLOW
    while time.time() < deadline:
        if cond():
            return
        time.sleep(0.05)
    raise AssertionError(f"timed out waiting for {what}")


def free_ports(n):
    socks = [socket.socket() for _ in range(n)]
    for s in socks:
        s.bind(("127.0.0.1", 0))
    ports = [s.getsockname()[1] for s in socks]
    for s in socks:
        s.close()
    return ports


def version_now(node_id=9):
    return (int(time.time() * 1000) << 8) | node_id


class Client:
    def __init__(self, port, source_ip=None, timeout=10):
        src = (source_ip, 0) if source_ip else None
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout * SLOW,
                                             source_address=src)
        self.file = self.sock.makefile("rb")
        self.banner = self.file.readline()

    def send(self, data: bytes):
        self.sock.sendall(data)

    def line(self) -> bytes:
        return self.file.readline()

    def cmd(self, text: str) -> str:
        self.send(text.encode() + b"\r\n")
        return self.line().decode()

    def close(self):
        self.file.close()
        self.sock.close()


class Node:
    def __init__(self, workdir, index, ports, extra=""):
        self.dir = os.path.join(workdir, f"node{index}")
        os.makedirs(self.dir, exist_ok=True)
        self.port = ports[index]
        self.addr = f"127.0.0.1:{self.port}"
        self.conf = os.path.join(self.dir, "server.conf")
        self.db = os.path.join(self.dir, "kivi.db")
        nodes = ",".join(f"127.0.0.1:{p}" for p in ports)
        with open(self.conf, "w") as f:
            f.write(f"# test node {index}\nport={self.port}\nnodes={nodes}\nself={self.addr}\n{extra}")
        self.proc = None

    def start(self):
        marker = f"listening on port {self.port}"
        starts = self.log().count(marker) if os.path.exists(os.path.join(self.dir, "out.log")) else 0
        out = open(os.path.join(self.dir, "out.log"), "ab")
        err = open(os.path.join(self.dir, "err.log"), "ab")
        self.proc = subprocess.Popen([SERVER, "server.conf"], cwd=self.dir, stdout=out, stderr=err)
        out.close()
        err.close()
        wait_for(lambda: self.log().count(marker) > starts or not self.alive(),
                 what=f"{self.addr} to start")
        if not self.alive():
            raise AssertionError(f"{self.addr} exited at startup:\n{self.errlog()}")

    def log(self):
        with open(os.path.join(self.dir, "out.log"), errors="replace") as f:
            return f.read()

    def errlog(self):
        with open(os.path.join(self.dir, "err.log"), errors="replace") as f:
            return f.read()

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def kill(self):
        self.proc.kill()
        self.proc.wait()

    def stop(self, sig=signal.SIGINT):
        self.proc.send_signal(sig)
        return self.proc.wait(timeout=20 * SLOW)

    def client(self, **kw):
        return Client(self.port, **kw)

    def up_count(self, other):
        return self.log().count(f"Peer {other.addr} is up")

    def pending_rows(self):
        con = sqlite3.connect(f"file:{self.db}?mode=ro", uri=True, timeout=5)
        try:
            return con.execute("SELECT count(*) FROM pending").fetchone()[0]
        finally:
            con.close()


class ClusterTest(unittest.TestCase):
    """Base class: self.start_cluster(n) gives self.nodes, stopped and checked in tearDown."""

    def start_cluster(self, n, extra="", wait_up=True):
        self.tmp = tempfile.mkdtemp(prefix="kivi-test-")
        ports = free_ports(n)
        self.nodes = [Node(self.tmp, i, ports, extra) for i in range(n)]
        for node in self.nodes:
            node.start()
        if wait_up:
            self.wait_up(self.nodes)
        return self.nodes

    def wait_up(self, nodes, before=None, restarted=None):
        """Wait until every node in nodes has every other one up (more often than in before).
        With restarted, only pairs that include one of those nodes are waited for."""
        for a in nodes:
            for b in nodes:
                if a is not b and (restarted is None or a in restarted or b in restarted):
                    need = (before or {}).get((a.addr, b.addr), 0) + 1
                    wait_for(lambda: a.up_count(b) >= need, timeout=20, what=f"{a.addr} to see {b.addr} up")

    def up_counts(self):
        return {(a.addr, b.addr): a.up_count(b) for a in self.nodes for b in self.nodes if a is not b}

    def tearDown(self):
        problems = []
        for node in getattr(self, "nodes", []):
            if node.alive():
                rc = node.stop()
                if rc != 0:
                    problems.append(f"{node.addr} exited with {rc} on SIGINT")
            if any(m in node.errlog() for m in SANITIZER_MARKERS):
                problems.append(f"sanitizer report from {node.addr}:\n{node.errlog()[-4000:]}")
        if hasattr(self, "tmp"):
            if problems or os.environ.get("KIVI_KEEP_LOGS"):
                print(f"\nlogs kept in {self.tmp}", file=sys.stderr)
            else:
                shutil.rmtree(self.tmp, ignore_errors=True)
        if problems:
            self.fail("\n".join(problems))

    def assert_all(self, key, expected, nodes=None):
        for node in nodes or self.nodes:
            c = node.client()
            self.assertEqual(c.cmd(f"get {key}"), expected, f"get {key} on {node.addr}")
            c.close()

    def wait_all(self, key, expected, nodes=None, timeout=10):
        def ok():
            for node in nodes or self.nodes:
                c = node.client()
                got = c.cmd(f"get {key}")
                c.close()
                if got != expected:
                    return False
            return True
        wait_for(ok, timeout=timeout, what=f"every node to have {key} = {expected!r}")


class SingleNode(ClusterTest):
    def setUp(self):
        (self.node,) = self.start_cluster(1)
        self.c = self.node.client()

    def tearDown(self):
        self.c.close()
        super().tearDown()

    def test_replies_match_protocol(self):
        c = self.c
        self.assertEqual(c.banner, b"Welcome to kivi db\r\n")
        self.assertEqual(c.cmd("set k1 hello world"), "DONE\r\n")
        self.assertEqual(c.cmd("get k1"), "hello world\r\n")
        self.assertEqual(c.cmd("set k1 again"), "Error: Key k1 already exists.\r\n")
        self.assertEqual(c.cmd("update k1 v2"), "Updated successfully.\r\n")
        self.assertEqual(c.cmd("get k1"), "v2\r\n")
        self.assertEqual(c.cmd("update nokey x"), "Error: Key not found.\r\n")
        self.assertEqual(c.cmd("get nokey"), "Error: Key not found.\r\n")
        self.assertEqual(c.cmd("delete k1"), "DELETED k1\r\n")
        self.assertEqual(c.cmd("delete k1"), "Error: Key not found.\r\n")
        self.assertEqual(c.cmd("get k1"), "Error: Key not found.\r\n")
        self.assertEqual(c.cmd("set k1 back"), "DONE\r\n")  # a deleted key can be set again
        for bad in ("get", "set k1", "get a b", "delete", "delete a b", "frobnicate x", "exit now"):
            self.assertEqual(c.cmd(bad), "Error: Invalid command.\r\n", bad)
        self.assertEqual(c.cmd("exit"), "Goodbye!\r\n")
        self.assertEqual(c.line(), b"")  # server closed the connection

    def test_commands_are_case_insensitive_keys_are_not(self):
        c = self.c
        self.assertEqual(c.cmd("SET Key v1"), "DONE\r\n")
        self.assertEqual(c.cmd("Set key v2"), "DONE\r\n")
        self.assertEqual(c.cmd("GET Key"), "v1\r\n")
        self.assertEqual(c.cmd("get key"), "v2\r\n")

    def test_values_keep_inner_spaces_and_lose_trailing_ones(self):
        c = self.c
        self.assertEqual(c.cmd("set sp   a  b   c   "), "DONE\r\n")
        self.assertEqual(c.cmd("get sp "), "a  b   c\r\n")
        c.send(b"set lf only-newline\nget lf\n")  # bare \n works too (nc, scripts)
        self.assertEqual(c.line(), b"DONE\r\n")
        self.assertEqual(c.line(), b"only-newline\r\n")

    def test_blank_lines_are_ignored(self):
        self.c.send(b"\r\n   \r\n\r\nset b 1\r\n")
        self.assertEqual(self.c.line(), b"DONE\r\n")

    def test_pipelined_and_split_commands(self):
        c = self.c
        c.send(b"set p1 a\r\nset p2 b\r\nget p1\r\nget p2\r\n")  # one segment, four commands
        self.assertEqual([c.line() for _ in range(4)], [b"DONE\r\n", b"DONE\r\n", b"a\r\n", b"b\r\n"])
        for chunk in (b"ge", b"t p", b"1\r", b"\n"):  # one command, four segments
            c.send(chunk)
            time.sleep(0.05)
        self.assertEqual(c.line(), b"a\r\n")

    def test_size_limits(self):
        c = self.c
        self.assertEqual(c.cmd("set " + "k" * 256 + " v"), "DONE\r\n")
        self.assertEqual(c.cmd("set " + "k" * 257 + " v"), "Error: Key too long.\r\n")
        self.assertEqual(c.cmd("set big " + "v" * 4096), "DONE\r\n")
        self.assertEqual(c.cmd("get big"), "v" * 4096 + "\r\n")
        self.assertEqual(c.cmd("set big2 " + "v" * 4097), "Error: Value too long.\r\n")
        self.assertEqual(c.cmd("get " + "x" * 1018), "Error: Key too long.\r\n")  # 1024-byte request
        c.send(b"set huge " + b"v" * 100_000 + b"\r\nget big\r\n")
        self.assertEqual(c.line(), b"Error: Line too long.\r\n")
        self.assertEqual(c.line(), b"v" * 4096 + b"\r\n")  # connection still in step
        self.assertTrue(self.node.alive())

    def test_sync_commands_need_the_peer_handshake(self):
        c = self.c
        ver = version_now()
        self.assertEqual(c.cmd(f"SYNC_SET spoof {ver} evil"), "Error: Permission denied.\r\n")
        self.assertEqual(c.cmd(f"SYNC_DELETE spoof {ver}"), "Error: Permission denied.\r\n")
        self.assertEqual(c.cmd("get spoof"), "Error: Key not found.\r\n")

    def test_peer_handshake_refused_from_other_ip(self):
        try:
            c = self.node.client(source_ip="127.0.0.2")  # not in nodes=
        except OSError as e:
            self.skipTest(f"cannot bind 127.0.0.2: {e}")
        self.assertEqual(c.cmd("PEER"), "Error: Permission denied.\r\n")
        self.assertEqual(c.line(), b"")
        c.close()

    def test_data_survives_restart(self):
        self.assertEqual(self.c.cmd("set durable yes"), "DONE\r\n")
        self.assertEqual(self.c.cmd("delete durable"), "DELETED durable\r\n")
        self.assertEqual(self.c.cmd("set durable2 yes"), "DONE\r\n")
        self.c.close()
        self.assertEqual(self.node.stop(), 0)
        self.node.start()
        self.c = self.node.client()
        self.assertEqual(self.c.cmd("get durable2"), "yes\r\n")
        self.assertEqual(self.c.cmd("get durable"), "Error: Key not found.\r\n")

    def test_sigterm_with_idle_client(self):
        self.assertEqual(self.node.stop(signal.SIGTERM), 0)
        self.assertEqual(self.c.line(), b"")  # idle connection was closed, not left hanging


class Limits(ClusterTest):
    def test_max_connections(self):
        (node,) = self.start_cluster(1, extra="max_connections=2\n")
        try:
            a, b = node.client(source_ip="127.0.0.2"), node.client(source_ip="127.0.0.2")
        except OSError as e:
            self.skipTest(f"cannot bind 127.0.0.2: {e}")
        c = node.client(source_ip="127.0.0.2")
        self.assertEqual(c.banner, b"Error: Too many connections.\r\n")
        self.assertEqual(a.cmd("set still works"), "DONE\r\n")
        a.close()
        wait_for(lambda: "Client 127.0.0.2 disconnected" in node.log(), what="slot to free up")
        d = node.client(source_ip="127.0.0.2")
        self.assertEqual(d.banner, b"Welcome to kivi db\r\n")
        for x in (b, c, d):
            x.close()

    def test_old_database_is_upgraded(self):
        tmp = tempfile.mkdtemp(prefix="kivi-test-")
        self.tmp = tmp
        node = Node(tmp, 0, free_ports(1))
        con = sqlite3.connect(node.db)  # the schema before versions existed
        con.execute("CREATE TABLE key_value_store (key TEXT PRIMARY KEY, value TEXT)")
        con.execute("INSERT INTO key_value_store VALUES ('old', 'value')")
        con.commit()
        con.close()
        self.nodes = [node]
        node.start()
        c = node.client()
        self.assertEqual(c.cmd("get old"), "value\r\n")
        self.assertEqual(c.cmd("update old new"), "Updated successfully.\r\n")
        self.assertEqual(c.cmd("get old"), "new\r\n")
        c.close()

    def test_bad_config_is_rejected(self):
        self.tmp = tempfile.mkdtemp(prefix="kivi-test-")
        for conf, msg in (("port=99999\n", "bad value for port"),
                          ("nodes=1.2.3\n", "not an IPv4 address"),
                          ("nodes=127.0.0.1:1,127.0.0.1:2\n", "set self="),
                          ("nodes=10.0.0.1\nself=10.0.0.2\n", "not one of the nodes")):
            path = os.path.join(self.tmp, "bad.conf")
            with open(path, "w") as f:
                f.write(conf)
            r = subprocess.run([SERVER, path], capture_output=True, text=True, timeout=10 * SLOW)
            self.assertEqual(r.returncode, 1, conf)
            self.assertIn(msg, r.stderr, conf)


class ClusterKey(ClusterTest):
    def test_peers_need_the_key(self):
        nodes = self.start_cluster(2, extra="cluster_key=s3cret\n")  # peers connect: their key matches
        n0 = nodes[0]
        for attempt in ("PEER wrong", "PEER", "PEER s3cret extra"):
            c = n0.client()
            self.assertEqual(c.cmd(attempt), "Error: Permission denied.\r\n")
            self.assertEqual(c.line(), b"")  # and the connection is closed
            c.close()
        c = n0.client()
        self.assertEqual(c.cmd("PEER s3cret"), "OK\r\n")
        ver = version_now()
        self.assertEqual(c.cmd(f"SYNC_SET pk {ver} from peer"), "OK\r\n")
        self.assertEqual(c.cmd(f"SYNC_SET pk {ver - 256} older"), "OK\r\n")  # acknowledged, not applied
        self.assertEqual(c.cmd("get pk"), "from peer\r\n")
        self.assertEqual(c.cmd(f"SYNC_SET pk {ver} x"), "OK\r\n")  # same version: not applied
        self.assertEqual(c.cmd("get pk"), "from peer\r\n")
        self.assertEqual(c.cmd("SYNC_SET pk 99999999999999999999999 v"), "Error: Invalid command.\r\n")
        self.assertEqual(c.cmd(f"SYNC_DELETE pk {ver + 256}"), "OK\r\n")
        self.assertEqual(c.cmd("get pk"), "Error: Key not found.\r\n")
        c.close()


class Replication(ClusterTest):
    def setUp(self):
        self.start_cluster(3)

    def test_writes_reach_every_node_before_the_reply(self):
        n0, n1, n2 = self.nodes
        c0, c1, c2 = n0.client(), n1.client(), n2.client()
        self.assertEqual(c0.cmd("set r1 one two"), "DONE\r\n")
        self.assertEqual(c1.cmd("get r1"), "one two\r\n")
        self.assertEqual(c2.cmd("get r1"), "one two\r\n")
        self.assertEqual(c1.cmd("update r1 changed"), "Updated successfully.\r\n")
        self.assertEqual(c0.cmd("get r1"), "changed\r\n")
        self.assertEqual(c2.cmd("get r1"), "changed\r\n")
        self.assertEqual(c2.cmd("set r1 dup"), "Error: Key r1 already exists.\r\n")
        self.assertEqual(c2.cmd("delete r1"), "DELETED r1\r\n")
        self.assertEqual(c0.cmd("get r1"), "Error: Key not found.\r\n")
        self.assertEqual(c1.cmd("get r1"), "Error: Key not found.\r\n")
        self.assertEqual(c1.cmd("set r1 again"), "DONE\r\n")
        self.assertEqual(c0.cmd("get r1"), "again\r\n")
        wait_for(lambda: all(n.pending_rows() == 0 for n in self.nodes), what="pending tables to empty")
        for c in (c0, c1, c2):
            c.close()

    def test_concurrent_writes_converge(self):
        n0, n1, n2 = self.nodes
        clients = [n.client() for n in self.nodes]
        keys = [f"race{i}" for i in range(30)]

        def race(cmds):
            barrier = threading.Barrier(len(cmds))
            def run(c, line):
                barrier.wait()
                c.cmd(line)
            ts = [threading.Thread(target=run, args=(clients[i], line)) for i, line in cmds]
            for t in ts:
                t.start()
            for t in ts:
                t.join()

        for k in keys:  # two nodes set the same new key at the same moment
            race([(0, f"set {k} from-n0"), (1, f"set {k} from-n1")])
        for k in keys[:10]:  # three nodes update it at once
            race([(0, f"update {k} u0"), (1, f"update {k} u1"), (2, f"update {k} u2")])
        for k in keys[10:20]:  # delete races an update
            race([(0, f"delete {k}"), (2, f"update {k} late")])

        def converged():
            for k in keys:
                vals = {c.cmd(f"get {k}") for c in clients}
                if len(vals) != 1:
                    return False
            return True
        wait_for(converged, what="all nodes to agree on every raced key")
        for k in keys[20:]:
            self.assertIn(clients[0].cmd(f"get {k}"), ("from-n0\r\n", "from-n1\r\n"))
        for c in clients:
            c.close()

    def test_many_clients_get_exact_replies(self):
        """Each thread owns its keys, so every reply is predictable. Under the old shared
        sqlite3_changes() and unlocked peer sockets, replies could belong to another thread."""
        errors = []

        def worker(t):
            c = self.nodes[t % 3].client()
            try:
                for i in range(40):
                    k = f"t{t}_{i}"
                    for line, want in ((f"set {k} a{i}", "DONE\r\n"), (f"update {k} b{i}", "Updated successfully.\r\n"),
                                       (f"get {k}", f"b{i}\r\n"), (f"delete {k}", f"DELETED {k}\r\n"),
                                       (f"get {k}", "Error: Key not found.\r\n")):
                        got = c.cmd(line)
                        if got != want:
                            errors.append((line, want, got))
            finally:
                c.close()

        ts = [threading.Thread(target=worker, args=(t,)) for t in range(12)]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
        self.assertEqual(errors, [])
        self.assertTrue(all(n.alive() for n in self.nodes))

    def test_a_dead_peer_does_not_kill_the_others(self):
        n0, n1, n2 = self.nodes
        n2.kill()  # kill -9: no FIN handshake niceties, writes to it fail
        c0, c1 = n0.client(), n1.client()
        for i in range(5):
            self.assertEqual(c0.cmd(f"set f{i} x"), "DONE\r\n")
            self.assertEqual(c1.cmd(f"set g{i} y"), "DONE\r\n")
        self.assertTrue(n0.alive() and n1.alive())
        self.assert_all("f4", "x\r\n", [n0, n1])
        c0.close()
        c1.close()

    def test_restarted_node_catches_up(self):
        n0, n1, n2 = self.nodes
        c0 = n0.client()
        self.assertEqual(c0.cmd("set keep v1"), "DONE\r\n")
        self.assertEqual(c0.cmd("set gone v1"), "DONE\r\n")
        n2.kill()
        before = self.up_counts()
        self.assertEqual(c0.cmd("update keep v2"), "Updated successfully.\r\n")
        self.assertEqual(c0.cmd("delete gone"), "DELETED gone\r\n")
        self.assertEqual(c0.cmd("set new1 a"), "DONE\r\n")
        c1 = n1.client()
        self.assertEqual(c1.cmd("set new2 b"), "DONE\r\n")
        self.assertEqual(n0.pending_rows(), 3)  # keep, gone, new1: waiting for n2
        # n1 only queues its own write: a replica never re-broadcasts what it applied
        self.assertEqual(n1.pending_rows(), 1)
        n2.start()  # same kivi.db: it has the old values
        self.wait_up(self.nodes, before, restarted=[n2])  # n2 and the others redialled each other
        self.assert_all("keep", "v2\r\n")
        self.assert_all("gone", "Error: Key not found.\r\n")
        self.assert_all("new1", "a\r\n")
        self.assert_all("new2", "b\r\n")
        c2 = n2.client()  # and it replicates normally again, both ways
        self.assertEqual(c2.cmd("set from2 z"), "DONE\r\n")
        self.assert_all("from2", "z\r\n")
        self.assertEqual(c0.cmd("set to2 w"), "DONE\r\n")
        self.assertEqual(c2.cmd("get to2"), "w\r\n")
        for c in (c0, c1, c2):
            c.close()

    def test_pending_writes_survive_a_restart_of_the_writer(self):
        n0, n1, n2 = self.nodes
        self.assertEqual(n1.stop(), 0)
        self.assertEqual(n2.stop(), 0)
        c0 = n0.client()
        self.assertEqual(c0.cmd("set outbox kept"), "DONE\r\n")  # only n0 has it, pending for n1, n2
        c0.close()
        self.assertEqual(n0.stop(), 0)
        self.assertEqual(n0.pending_rows(), 2)
        before = self.up_counts()
        for n in self.nodes:
            n.start()
        self.wait_up(self.nodes, before)
        self.assert_all("outbox", "kept\r\n")
        wait_for(lambda: n0.pending_rows() == 0, what="n0's pending table to empty")


if __name__ == "__main__":
    if not os.path.exists(SERVER):
        sys.exit(f"{SERVER} not found; run make first")
    unittest.main(verbosity=2)
