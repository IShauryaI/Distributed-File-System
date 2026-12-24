CC ?= gcc
CFLAGS ?= -O2 -g
override CFLAGS += -std=c99 -Wall -Wextra -pthread
BIN = bin
SERVERS = $(BIN)/S1 $(BIN)/S2 $(BIN)/S3 $(BIN)/S4
STREAMLIT_ENV = streamlit_env

.PHONY: all debug release sanitize test benchmark start-all stop-all status logs clean clean-logs setup-streamlit-env help

all: $(SERVERS) $(BIN)/s25client

$(BIN):
	@mkdir -p $(BIN)

$(BIN)/S1: src/main_server.c src/common.c src/common.h | $(BIN)
	$(CC) $(CFLAGS) -o $@ src/main_server.c src/common.c

$(BIN)/S2: src/storage_server.c src/common.c src/common.h | $(BIN)
	$(CC) $(CFLAGS) -DSERVER_NAME='"S2"' -DFILE_EXT='".pdf"' -DDEFAULT_PORT=5002 -o $@ src/storage_server.c src/common.c

$(BIN)/S3: src/storage_server.c src/common.c src/common.h | $(BIN)
	$(CC) $(CFLAGS) -DSERVER_NAME='"S3"' -DFILE_EXT='".txt"' -DDEFAULT_PORT=5003 -o $@ src/storage_server.c src/common.c

$(BIN)/S4: src/storage_server.c src/common.c src/common.h | $(BIN)
	$(CC) $(CFLAGS) -DSERVER_NAME='"S4"' -DFILE_EXT='".zip"' -DDEFAULT_PORT=5004 -o $@ src/storage_server.c src/common.c

$(BIN)/s25client: src/client.c | $(BIN)
	$(CC) $(CFLAGS) -o $@ src/client.c

debug:
	$(MAKE) clean
	$(MAKE) all CFLAGS="-O0 -g"

release:
	$(MAKE) clean
	$(MAKE) all CFLAGS="-O2 -DNDEBUG"

# SAN=thread finds data races. SAN=address finds memory errors.
SAN ?= thread
sanitize:
	$(MAKE) all BIN=bin-$(SAN) CFLAGS="-O1 -g -fsanitize=$(SAN)"

test: all
	python3 tests/test_dfs.py

$(BIN)/load: tests/load.c | $(BIN)
	$(CC) $(CFLAGS) -o $@ tests/load.c

benchmark: all $(BIN)/load
	python3 tests/benchmark.py

start-all: all
	./scripts/monitor.sh start

stop-all:
	./scripts/monitor.sh stop

status:
	@./scripts/monitor.sh status

logs:
	@tail -n 30 logs/*.log 2>/dev/null || echo "No log files yet."

clean:
	rm -rf bin bin-thread bin-address

clean-logs:
	rm -f logs/*.log

setup-streamlit-env:
	python3 -m venv $(STREAMLIT_ENV)
	$(STREAMLIT_ENV)/bin/pip install -r requirements.txt

help:
	@echo "make            build the four servers and the client"
	@echo "make start-all  start the servers and the monitor that restarts them"
	@echo "make stop-all   stop them"
	@echo "make status     show which servers answer"
	@echo "make test       run the tests"
	@echo "make benchmark  measure load, speed and recovery"
