# Setup

## Linux

```bash
sudo apt update
sudo apt install -y build-essential python3 python3-venv git
```

## macOS

```bash
xcode-select --install
```

## Build, check and start

```bash
make
make test
make start-all
make status
```

Files are saved in `~/S1`, `~/S2`, `~/S3` and `~/S4`. Logs are in `logs/`.

## Web page

```bash
make setup-streamlit-env
streamlit_env/bin/streamlit run streamlit_app.py
```

Then open http://localhost:8501.

## If something goes wrong

| Problem | What to do |
|---|---|
| "cannot listen on 127.0.0.1:5001" | Another program uses the port. Start with `DFS_PORT_BASE=6000 ./scripts/monitor.sh start` and connect to port 6001. |
| A server keeps restarting | Read `logs/monitor.log` and the log for that server. |
| An upload says "storage server unavailable" | Run `make status` to see which server is down. |
