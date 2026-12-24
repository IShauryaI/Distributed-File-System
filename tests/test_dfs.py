"""Run with: make test"""
import faulthandler
import io
import os
import signal
import subprocess
import tarfile
import threading
import time
import unittest

from dfs_client import BIN, Client, Cluster

TYPES = ("c", "pdf", "txt", "zip")


def together(count, work):
    """Run work(0..count-1) at the same moment and return the results."""
    results, gate = [None] * count, threading.Barrier(count)

    def one(i):
        gate.wait()
        try:
            results[i] = work(i)
        except Exception as error:
            results[i] = error
    threads = [threading.Thread(target=one, args=(i,)) for i in range(count)]
    [t.start() for t in threads]
    [t.join() for t in threads]
    return results


class DfsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dfs = Cluster()

    @classmethod
    def tearDownClass(cls):
        cls.dfs.close()

    def assertSameFile(self, got, wanted):
        """Compare files without printing megabytes of data when they differ."""
        self.assertTrue(got == wanted, f"got {len(got) if got is not None else 'no'} bytes, wanted {len(wanted)}")

    def test_every_type_goes_to_its_server_and_comes_back(self):
        for folder in ("~S1/basic/a", "~S1/basic/b/", "~S1", "~S1/"):
            for number, ext in enumerate(TYPES, 1):
                data = os.urandom(150_001)
                self.assertEqual(self.dfs.put(folder, (f"f.{ext}", data)), "OK", folder)
                inside = folder[3:].strip("/")
                self.assertTrue((self.dfs.home / f"S{number}" / inside / f"f.{ext}").is_file(), (folder, ext))
                self.assertSameFile(self.dfs.get(f"~S1/{inside}/f.{ext}"), data)

    def test_empty_and_large_files(self):
        for size in (0, 30_000_000):
            data = os.urandom(size)
            self.assertEqual(self.dfs.put("~S1/sizes", ("x.pdf", data), ("y.c", data)), "OK")
            self.assertSameFile(self.dfs.get("~S1/sizes/x.pdf"), data)
            self.assertSameFile(self.dfs.get("~S1/sizes/y.c"), data)

    def test_list_delete_and_two_file_download(self):
        self.dfs.put("~S1/list", ("b.c", b"1"), ("a.c", b"2"), ("d.pdf", b"3"))
        self.assertEqual(self.dfs.ask("DISP|~S1/list", "LISTEND"), ["LISTBEGIN", "NAME|.c|a.c", "NAME|.c|b.c", "NAME|.pdf|d.pdf", "LISTEND"])
        with self.dfs.connect() as c:
            self.assertEqual(c.ask("DOWNLF|2|~S1/list/a.c|~S1/list/none.pdf"), "FILERESP|a.c|1")
            self.assertEqual(c.file.read(1), b"2")
            self.assertEqual([c.line(), c.line()], ["FILENOTFOUND|~S1/list/none.pdf", "DONE"])
        for path in ("~S1/list/a.c", "~S1/list/d.pdf"):
            self.assertEqual(self.dfs.ask(f"REMOVEF|1|{path}"), f"REMOK|{path}")
            self.assertIsNone(self.dfs.get(path))
            self.assertEqual(self.dfs.ask(f"REMOVEF|1|{path}"), f"REMERR|{path}|not found")

    def test_archives(self):
        self.dfs.put("~S1/tar/x y", ("$(touch hacked).c", b"code"), ("n.pdf", b"doc"), ("n.txt", b"note"))
        for ext, name, inside, data in ((".c", "cfiles.tar", "$(touch hacked).c", b"code"), (".pdf", "pdfs.tar", "n.pdf", b"doc"), (".txt", "textiles.tar", "n.txt", b"note")):
            with self.dfs.connect() as c:
                _, got, size = c.ask(f"DOWNTAR|{ext}").split("|")
                with tarfile.open(fileobj=io.BytesIO(c.file.read(int(size)))) as tar:
                    self.assertEqual(got, name)
                    self.assertEqual(tar.extractfile(f"./tar/x y/{inside}").read(), data)

    def test_very_deep_folders(self):
        deep = "/".join(["d"] * 180)
        for ext in ("c", "pdf"):
            self.assertEqual(self.dfs.put(f"~S1/{deep}", (f"deep.{ext}", b"far down")), "OK")
            with self.dfs.connect() as c:
                size = int(c.ask(f"DOWNTAR|.{ext}").split("|")[2])
                with tarfile.open(fileobj=io.BytesIO(c.file.read(size))) as tar:
                    self.assertEqual(tar.extractfile(f"./{deep}/deep.{ext}").read(), b"far down")

    def test_cannot_leave_the_storage_folders(self):
        private = self.dfs.home / "private"
        private.mkdir()
        for ext in TYPES:
            (private / f"s.{ext}").write_text("SECRET")
            path = f"~S1/../private/s.{ext}"
            self.assertIsNone(self.dfs.get(path))
            self.assertTrue(self.dfs.ask(f"REMOVEF|1|{path}").startswith("REMERR"))
            self.assertTrue(self.dfs.put("~S1/x", (f"../../private/new.{ext}", b"x")).startswith("ERR"))
            self.assertTrue(self.dfs.put("~S1/../private", (f"new.{ext}", b"x")).startswith("ERR"))
        self.assertEqual(sorted(p.name for p in private.iterdir()), sorted(f"s.{e}" for e in TYPES))
        self.assertTrue(self.dfs.ask("DISP|~S1/../private").startswith("ERR"))
        with Client(self.dfs.base + 2, 5) as storage:  # The storage server checks paths too
            self.assertEqual(storage.ask("FETCH|../private/s.pdf"), "ERR|not found")
            self.assertEqual(storage.ask("DELETE|../private/s.pdf"), "ERR|not found")
            storage.sock.sendall(b"STORE|../private|new.pdf|1\nx")
            self.assertEqual(storage.line(), "ERR|bad path")
        self.assertEqual(len(list(private.iterdir())), 4)

    def test_bad_input_does_not_stop_the_server(self):
        for text in (b"\n", b"|||\n", b"UPLOADF|9|~S1/\n", b"UPLOADF|1|~S1/\nFILEMETA|a.c|-5\n", b"UPLOADF|1|~S1/\nFILEMETA|a.c|99999999999999999999\n", b"DOWNLF\n", b"x" * 100_000, os.urandom(5000)):
            with self.dfs.connect(5) as c:
                try:
                    c.sock.sendall(text)
                    c.sock.shutdown(1)
                    c.file.read()
                except OSError:
                    pass
        self.assertEqual(self.dfs.ask("PING"), "OK")
        self.assertTrue(self.dfs.put("~S1/x", ("virus.exe", b"x")).startswith("ERR"))

    def test_same_name_from_many_users_never_mixes(self):
        for ext in ("c", "txt"):
            for round_ in range(10):
                data = [bytes([65 + i]) * 400_000 for i in range(6)]
                self.assertEqual(together(6, lambda i: self.dfs.put(f"~S1/user{i}/{round_}", (f"report.{ext}", data[i]))), ["OK"] * 6)
                for i in range(6):
                    self.assertSameFile(self.dfs.get(f"~S1/user{i}/{round_}/report.{ext}"), data[i])

    def test_same_path_keeps_one_whole_file(self):
        data = [bytes([65 + i]) * 400_000 for i in range(8)]
        self.assertEqual(together(8, lambda i: self.dfs.put("~S1/shared", ("same.txt", data[i]))), ["OK"] * 8)
        self.assertTrue(self.dfs.get("~S1/shared/same.txt") in data, "the file is not any of the uploads")

    def test_half_finished_upload_leaves_the_old_file(self):
        for ext in ("c", "pdf"):
            self.dfs.put("~S1/half", (f"f.{ext}", b"old"))
            with self.dfs.connect() as c:
                c.sock.sendall(f"UPLOADF|1|~S1/half\nFILEMETA|f.{ext}|1000000\n".encode() + b"new" * 1000)
            time.sleep(0.2)
            self.assertEqual(self.dfs.get(f"~S1/half/f.{ext}"), b"old")
        self.assertEqual([p for n in "1234" for p in (self.dfs.home / f"S{n}" / ".tmp").iterdir()], [])

    def test_failed_upload_is_reported(self):
        self.dfs.pause_monitor()
        try:
            self.dfs.crash(2)
            time.sleep(0.1)
            reply = self.dfs.put("~S1/down", ("a.c", b"1"), ("a.pdf", b"2"), ("a.txt", b"3"))
            self.assertEqual(reply, "ERR|not stored: a.pdf: storage server unavailable")
            self.assertEqual(self.dfs.get("~S1/down/a.txt"), b"3")
            self.assertTrue(any(x.startswith("NOTE|.pdf") for x in self.dfs.ask("DISP|~S1/down", "LISTEND")))
        finally:
            self.dfs.resume_monitor()
        self.dfs.wait_for(2)
        self.assertEqual(self.dfs.put("~S1/down", ("a.pdf", b"2")), "OK")

    def test_monitor_restarts_every_server_and_keeps_files(self):
        self.dfs.put("~S1/keep", ("k.c", b"1"), ("k.pdf", b"2"), ("k.txt", b"3"))
        for n in range(1, 5):
            old = self.dfs.pid(n)
            self.dfs.crash(n)
            self.dfs.wait_for(n)
            self.assertNotEqual(self.dfs.pid(n), old)
        self.assertEqual([self.dfs.get(f"~S1/keep/k.{e}") for e in ("c", "pdf", "txt")], [b"1", b"2", b"3"])

    def test_monitor_restarts_a_frozen_server(self):
        os.kill(self.dfs.pid(4), signal.SIGSTOP)
        old, end = self.dfs.pid(4), time.time() + 25
        while self.dfs.pid(4) == old and time.time() < end:
            time.sleep(0.1)
        self.assertNotEqual(self.dfs.pid(4), old)
        self.dfs.wait_for(4)
        self.assertEqual(self.dfs.put("~S1/frozen", ("z.zip", b"zip")), "OK")

    def test_command_line_client(self):
        work = self.dfs.home / "work"
        work.mkdir()
        (work / "sample.pdf").write_bytes(b"pdf data")
        commands = "uploadf sample.pdf ~S1/folder1/folder2\ndispfnames ~S1/folder1/folder2\ndownltar .pdf\n"
        run = lambda text: subprocess.run([str(BIN / "s25client"), "127.0.0.1", str(self.dfs.base + 1)], input=text, cwd=work, text=True, capture_output=True, timeout=20).stdout
        out = run(commands)
        self.assertIn("files uploaded successfully", out)
        self.assertIn("sample.pdf", out)
        self.assertTrue((work / "pdfs.tar").stat().st_size > 0)
        (work / "sample.pdf").unlink()
        run("downlf ~S1/folder1/folder2/sample.pdf\n")
        self.assertEqual((work / "sample.pdf").read_bytes(), b"pdf data")


if __name__ == "__main__":
    faulthandler.dump_traceback_later(150, exit=True)  # Show where a stuck test is
    unittest.main(verbosity=2)
