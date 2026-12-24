"""Small helpers that run the servers in a throwaway home folder and talk to S1."""
import os
import signal
import socket
import subprocess
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BIN = Path(os.environ.get("DFS_BIN", ROOT / "bin"))


def free_base():
    """Find four free ports in a row."""
    for base in range(21000 + os.getpid() % 700 * 10, 29000, 10):
        try:
            for n in range(1, 5):
                with socket.socket() as s:
                    s.bind(("127.0.0.1", base + n))
            return base
        except OSError:
            continue
    raise RuntimeError("no free ports")


class Cluster:
    def __init__(self):
        self.folder = tempfile.TemporaryDirectory(prefix="dfs-test-")
        self.home = Path(self.folder.name) / "home"
        self.logs = Path(self.folder.name) / "logs"
        self.home.mkdir()
        self.base = free_base()
        self.env = {**os.environ, "HOME": str(self.home), "DFS_BIN": str(BIN), "DFS_LOGS": str(self.logs), "DFS_PORT_BASE": str(self.base)}
        self.env.pop("DFS_BIND", None)
        self.monitor = subprocess.Popen([str(ROOT / "scripts" / "monitor.sh"), "run"], env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            for n in range(1, 5):
                self.wait_for(n)
        except BaseException:
            self.close()
            raise

    def wait_for(self, n, limit=10):
        start = time.perf_counter()
        while time.perf_counter() - start < limit:
            try:
                with socket.create_connection(("127.0.0.1", self.base + n), 1) as s:
                    s.sendall(b"PING\n")
                    if s.recv(16) == b"OK\n":
                        return time.perf_counter() - start
            except OSError:
                pass
            time.sleep(0.005)
        raise TimeoutError(f"S{n} did not answer")

    def pid(self, n):
        return int((self.logs / f"s{n}.pid").read_text())

    def crash(self, n):
        os.kill(self.pid(n), signal.SIGKILL)

    def pause_monitor(self):
        os.kill(self.monitor.pid, signal.SIGSTOP)

    def resume_monitor(self):
        os.kill(self.monitor.pid, signal.SIGCONT)

    def close(self):
        self.resume_monitor()
        self.monitor.terminate()
        self.monitor.wait(10)
        self.folder.cleanup()

    def connect(self, timeout=30):
        return Client(self.base + 1, timeout)

    def put(self, folder, *files, timeout=30):
        with self.connect(timeout) as c:
            return c.put(folder, *files)

    def get(self, path, timeout=30):
        with self.connect(timeout) as c:
            return c.get(path)

    def ask(self, line, end=None):
        with self.connect() as c:
            return c.ask(line, end)


class Client:
    def __init__(self, port, timeout):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout)
        self.sock.settimeout(timeout)
        self.file = self.sock.makefile("rb")

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.file.close()
        self.sock.close()

    def line(self):
        return self.file.readline().decode().rstrip("\n")

    def ask(self, line, end=None):
        self.sock.sendall((line + "\n").encode())
        lines = [self.line()]
        while end and lines[-1] not in (end, ""):
            lines.append(self.line())
        return lines if end else lines[0]

    def put(self, folder, *files):
        self.sock.sendall(f"UPLOADF|{len(files)}|{folder}\n".encode())
        for name, data in files:
            self.sock.sendall(f"FILEMETA|{name}|{len(data)}\n".encode() + data)
        return self.line()

    def get(self, path):
        """Return the file, or None and leave the reason in self.reason."""
        self.reason = self.ask(f"DOWNLF|1|{path}")
        data = None
        if self.reason.startswith("FILERESP|"):
            size = int(self.reason.split("|")[2])
            data = self.file.read(size)
            if len(data) != size:
                raise ConnectionError("short file")
        self.line()
        return data
