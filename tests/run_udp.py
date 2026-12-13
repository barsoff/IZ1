import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time


SERVER, CLIENT, WATCH, LOCAL = sys.argv[1:]
IP = os.environ.get("IZ5_TEST_IP", "127.0.0.1")


def wait(path, text):
    end = time.monotonic() + 8
    while time.monotonic() < end:
        if text in path.read_text():
            return
        time.sleep(0.02)
    raise AssertionError(f"{path.name}: ожидалось {text!r}\n{path.read_text()}")


MAGIC = 0x495A3501
JOIN, DATA, ACK, PING, PONG, LEAVE, REPLY, GOT, CLOSED = range(1, 10)


def packet(id, kind, seq=0, buf=b""):
    return struct.pack("!IIII", MAGIC, id, kind, seq) + buf


def frame(sock, id, seq):
    buf = bytearray()
    while len(buf) < 8 or len(buf) < 8 + struct.unpack_from("!I", buf, 4)[0]:
        data = sock.recv(1200)
        magic, pid, kind, part = struct.unpack_from("!IIII", data)
        assert magic == MAGIC and pid == id
        if kind != DATA:
            continue
        if part == seq:
            buf.extend(data[16:])
            seq += 1
        if part == seq - 1:
            sock.send(packet(id, ACK, part))
    return buf, seq


class Relay:
    def __init__(self, port, role):
        self.srv = IP, int(port)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind((IP, 0))
        self.sock.settimeout(0.1)
        self.port = str(self.sock.getsockname()[1])
        self.cli = None
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self.run)
        self.drop = {JOIN, ACK, REPLY, GOT} if role == "A" else {DATA, "end", "end_ack"}
        self.seen = set()
        self.end = None
        self.ack_lost = 0
        self.closed = False
        self.prev = None
        self.thread.start()

    def run(self):
        while not self.stop.is_set():
            try:
                msg, src = self.sock.recvfrom(1400)
            except TimeoutError:
                continue
            _, _, kind, seq = struct.unpack_from("!IIII", msg)
            if src == self.srv:
                dst = self.cli
                if kind == CLOSED and seq == self.end:
                    self.closed = True
                if kind == DATA and struct.unpack_from("!I", msg, 16)[0] == 6:
                    self.end = seq
                    kind = "end"
            else:
                self.cli = src
                dst = self.srv
                if kind == ACK and seq == self.end:
                    kind = "end_ack"
                    if kind in self.drop and self.ack_lost < 6:
                        self.ack_lost += 1
                        self.seen.add(kind)
                        continue
            if kind in self.drop and kind not in self.seen:
                self.seen.add(kind)
                continue
            self.sock.sendto(msg, dst)
            if kind == DATA:
                self.sock.sendto(self.prev or msg, dst)
                self.prev = msg
            if kind == REPLY:
                self.sock.sendto(msg, dst)

    def close(self):
        self.stop.set()
        self.thread.join(timeout=3)
        self.sock.close()


def check(root, stop):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind((IP, 0))
        port = str(sock.getsockname()[1])
    procs = []
    relays = []

    def start(name, *args):
        path = root / name
        with path.open("w") as out:
            proc = subprocess.Popen(args, stdout=out, stderr=subprocess.STDOUT)
        procs.append(proc)
        return proc, path

    cfg = root / "wide.txt"
    cfg.write_text("field 40 20\nmap\n" + ("." * 40 + "\n") * 20
                   + "".join(f"tank {side} {y + 1} {x} {y} 3 4\n"
                             for side, x in (("A", 0), ("B", 39)) for y in range(16)))
    opts = [] if stop else ["--config", cfg]
    log = root / "battle.log"
    reason = "Прервано пользователем" if stop else "Достигнут лимит тактов"
    try:
        srv, sout = start("server", SERVER, IP, port, "--limit", "5", "--delay", "150", "--log", log, *opts)
        wait(sout, "Сервер готов")
        obs, oout = start("watch1", WATCH, IP, port)
        wait(oout, "Поле после такта 0")
        relays.append(Relay(port, "A"))
        a, aout = start("team-a", CLIENT, IP, relays[-1].port, "A")
        wait(sout, "Сторона A подключилась")
        dup, dout = start("dupe-a", CLIENT, IP, port, "A")
        assert dup.wait(timeout=5) == 1
        assert "Сторона уже подключена" in dout.read_text()

        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.connect((IP, int(port)))
            sock.settimeout(5)
            id = 321
            sock.send(packet(id, JOIN, buf=b"B"))
            msg, seq = frame(sock, id, 1)
            kind, size = struct.unpack_from("!II", msg)
            assert kind == 2 and len(msg) == 8 + size
            assert struct.unpack_from("!Q", msg, 8)[0] == 1
            wait(sout, "получен план стороны A")
            if stop:
                srv.send_signal(signal.SIGINT)
                msg, seq = frame(sock, id, seq)
                kind, size = struct.unpack_from("!II", msg)
                assert kind == 6 and len(msg) == 8 + size
                assert reason in msg[8:].decode()
            else:
                obs.send_signal(signal.SIGINT)
                assert obs.wait(timeout=5) == 130
                relays.append(Relay(port, "O"))
                obs, oout = start("watch2", WATCH, IP, relays[-1].port)
                wait(oout, "Поле после такта 0")
                second, out2 = start("watch3", WATCH, IP, port)
                wait(out2, "Поле после такта 0")
                assert "Поле после такта 1" not in oout.read_text()

        if not stop:
            wait(sout, "Сторона B отключилась")
            b, bout = start("team-b", CLIENT, IP, port, "B")
            assert b.wait(timeout=8) == 0, bout.read_text()
            assert second.wait(timeout=5) == 0, out2.read_text()
            assert "Поле после такта 5" in out2.read_text()
        assert srv.wait(timeout=5) == (130 if stop else 0), sout.read_text()
        assert a.wait(timeout=5) == 0, aout.read_text()
        assert obs.wait(timeout=5) == 0, oout.read_text()
        assert reason in aout.read_text()
        assert reason in oout.read_text()
        assert reason in log.read_text()
        if stop:
            assert "Тактов: 0" in log.read_text()
        else:
            assert "Поле после такта 5" in oout.read_text()
            local = root / "local.log"
            subprocess.run([LOCAL, "--limit", "5", "--delay", "0", "--log", local, *opts],
                           stdout=subprocess.DEVNULL, check=True, timeout=5)
            assert local.read_bytes() == log.read_bytes()
            assert oout.read_text().count("Поле после такта 5") == 1
        for relay in relays:
            assert relay.seen == relay.drop, (relay.seen, relay.drop)
            if "end_ack" in relay.drop:
                assert relay.ack_lost == 6 and relay.closed
    finally:
        for proc in procs:
            if proc.poll() is None:
                proc.kill()
            proc.wait(timeout=5)
        for relay in relays:
            relay.close()


with tempfile.TemporaryDirectory() as work:
    for stop in (False, True):
        root = Path(work) / str(stop)
        root.mkdir()
        check(root, stop)
