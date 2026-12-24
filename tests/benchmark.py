"""Run with: make benchmark. Prints the results and saves them in results/benchmark.json."""
import json
import os
import platform
import statistics
import subprocess
import threading
import time

from dfs_client import BIN, ROOT, Cluster

SIZE = 10_000
ROUNDS = 3


def load(dfs, clients, mode):
    """Run several rounds and add them up, so one lucky round cannot decide the result."""
    rounds = []
    for _ in range(ROUNDS):
        out = subprocess.run([str(BIN / "load"), str(dfs.base + 1), str(clients), str(SIZE), mode], capture_output=True, text=True).stdout
        rounds.append(json.loads(out))
        time.sleep(0.3)
    return {
        "clients": clients,
        "rounds": ROUNDS,
        "round_trips_ok": sum(r["ok"] for r in rounds),
        "round_trips_total": sum(r["asked"] for r in rounds),
        "wrong_bytes": sum(r["wrong_bytes"] for r in rounds),
        "typical_ms": statistics.median(r["typical_ms"] for r in rounds),
        "p95_ms": max(r["p95_ms"] for r in rounds),
        "max_ms": max(r["max_ms"] for r in rounds),
    }


def recovery(dfs, trials=6):
    """Crash each server several times and time how long until it answers again."""
    times = []
    for _ in range(trials):
        for n in range(1, 5):
            dfs.crash(n)
            times.append(dfs.wait_for(n) * 1000)
            time.sleep(0.05)
    return {"crashes": len(times), "typical_ms": round(statistics.median(times)), "slowest_ms": round(max(times))}


def uploads_during_crashes(dfs, seconds=8):
    """Keep uploading text files while the text server is crashed again and again."""
    done, stop = [], threading.Event()

    def upload(worker):
        i = 0
        while not stop.is_set():
            name, data = f"{worker}_{i}.txt", os.urandom(5000)
            try:
                reply = dfs.put("~S1/crash", (name, data))
            except OSError as error:
                reply = repr(error)
            done.append((name, data, reply))
            i += 1
            time.sleep(0.01)
    workers = [threading.Thread(target=upload, args=(w,)) for w in range(4)]
    [w.start() for w in workers]
    end, crashes = time.time() + seconds, 0
    while time.time() < end:
        time.sleep(0.8)
        dfs.crash(3)
        dfs.wait_for(3)
        crashes += 1
    stop.set()
    [w.join() for w in workers]
    accepted = [d for d in done if d[2] == "OK"]
    lost = sum(dfs.get(f"~S1/crash/{name}") != data for name, data, _ in accepted)
    return {"crashes": crashes, "uploads": len(done), "accepted": len(accepted), "reported_as_failed": len(done) - len(accepted), "accepted_but_lost": lost}


def main():
    dfs = Cluster()
    try:
        dfs.put("~S1/one", ("s.c", b"x" * 1000))
        single = []
        for _ in range(500):
            start = time.perf_counter()
            dfs.get("~S1/one/s.c")
            single.append((time.perf_counter() - start) * 1000)
        result = {
            "machine": f"{platform.system()} {platform.machine()}, {os.cpu_count()} cores, client and servers on one computer",
            "file_size_bytes": SIZE,
            "one_client_download_ms": round(statistics.median(single), 2),
            "steady_500_connected": load(dfs, 500, "steady"),
            "same_moment": [load(dfs, n, "burst") for n in (100, 500, 1000)],
            "recovery": recovery(dfs),
            "uploads_during_crashes": uploads_during_crashes(dfs),
        }
    finally:
        dfs.close()
    print(json.dumps(result, indent=2))
    (ROOT / "results").mkdir(exist_ok=True)
    (ROOT / "results" / "benchmark.json").write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
