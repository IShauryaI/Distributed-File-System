# Distributed File System

A file system in C that stores each type of file on its own server. Clients only talk to one server and never see the others. It handles 500 connected clients at once with POSIX threads, and a monitor restarts any server that crashes.

```
client ──► S1  main server, keeps .c files      port 5001
            ├─► S2  keeps .pdf files            port 5002
            ├─► S3  keeps .txt files            port 5003
            └─► S4  keeps .zip files            port 5004
```

## Screenshot

![The web page, with all four servers running](docs/screenshots/web-page.png)

*The web page, with all four servers running*

## Results

Measured with `make benchmark` using 10 KB files. The Linux run is a shared 4-core test machine on GitHub. The Mac has 14 cores and its full output is in [results/benchmark.json](results/benchmark.json).

| Test | Linux | Mac |
|---|---|---|
| 500 clients connected at once, 7,500 uploads each downloaded again and checked byte by byte | 7,500 correct | 7,500 correct |
| Response time in that test: typical, 95% within, slowest | 0.2 ms, 15.9 ms, 137 ms | 1.5 ms, 3.9 ms, 18.4 ms |
| 500 clients all starting at the same moment | 1,500 of 1,500 correct | 1,500 of 1,500 correct |
| 1,000 clients all starting at the same moment | 3,000 of 3,000 correct | 2,569 of 3,000 correct |
| Time until a crashed server answers again, typical | 0.16 s | 0.17 s |
| Accepted files lost while the text server was crashed 10 times | 0 | 0 |

The client and all servers ran on the same computer, so these numbers do not include network delay. On a Mac, the operating system refuses some connections when 1,000 clients start together, because it limits how many can wait in line.

## Run it

You need a C compiler, `make`, `tar` and Bash on Linux or macOS. Tests also need Python 3.

```bash
make            # build
make start-all  # start the servers and the monitor
./bin/s25client 127.0.0.1 5001
make stop-all
```

## Commands

| Command | What it does |
|---|---|
| `uploadf a.c b.pdf c.txt ~S1/folder` | Upload one to three files |
| `downlf ~S1/folder/a.c ~S1/folder/b.pdf` | Download one or two files |
| `removef ~S1/folder/a.c` | Delete one or two files |
| `downltar .pdf` | Download all `.c`, `.pdf` or `.txt` files as one archive |
| `dispfnames ~S1/folder` | List the files in a folder |

There is also a small web page: run `make setup-streamlit-env`, then `streamlit_env/bin/streamlit run streamlit_app.py`.

## How it works

- **Threads.** Each client gets its own POSIX thread, up to 1,024. More clients wait in line.
- **Shared connections.** S1 keeps connections to the storage servers open and reuses them. A lock and a condition variable control who gets one.
- **Whole files only.** A file is written under a temporary name and renamed when it is complete. Other clients see the full file or nothing.
- **Honest replies.** An upload only returns `OK` once the storage server has saved the file. If a server is down, the client is told which file failed.
- **Recovery.** `scripts/monitor.sh` checks the servers five times a second and restarts any that stop. S1 waits up to two seconds for a server that is restarting.

## Safety

- Servers only accept connections from the same computer. Set `DFS_BIND` to change that.
- Paths that try to leave the storage folders are refused, by S1 and again by the storage servers.
- There are no user accounts and no encryption, so do not put it on an open network.

## Tests

```bash
make test                    # 14 tests that start real servers in a temporary folder
make sanitize SAN=address    # build with the memory checker
make sanitize SAN=thread     # build with the data race checker
make benchmark
```

## History

This began as a project for Advanced Systems Programming (COMP-8567) at the University of Windsor, where the assignment asked for one process per client with `fork()`. That version is in the git history. It was later rewritten to use threads, report failures, recover from crashes, and come with tests and measurements.

If you are taking this course, follow your school's academic integrity rules.

## License

MIT. See [LICENSE](LICENSE).
