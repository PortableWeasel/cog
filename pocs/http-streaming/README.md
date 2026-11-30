# PoC 3 — HTTP streaming + connection tracking

## What it proves

| Acceptance criterion | How it is proven |
|---|---|
| Connect to a (mock) server and read SSE-style chunks | `http-mock-server` streams `text/event-stream` bodies using HTTP/1.1 `Transfer-Encoding: chunked`; both clients decode chunks and the demo parses `data:` events |
| Maintain a connection ID, start time, and last-chunk timestamp | `conn.h` tracker: `conn_id`, `start_ms`, `last_chunk_ms`, plus byte/chunk counters and a lifecycle state; snapshots render all of it |
| Detect a stalled connection when no chunk arrives within N seconds | `/stall` scenario: the server goes silent for 2 s, both clients classify the connection `stalled` at the 700 ms threshold |
| Retry on transient failure | `/flaky` scenario: the server answers the client's first request with `503`, the transports retry (up to `--max-retries`) and finish the stream |
| Compare libcurl vs. a minimal hand-rolled client | Both transports share one contract in `http_common.h`; the demo runs each scenario with `--client hand`, `--client curl`, or `--client both` |


## Building and running

```bash
cmake -B build -DCOG_BUILD_POC_HTTP_STREAMING=ON
cmake --build build
ctest --test-dir build -R http-streaming --output-on-failure   # or:
bash pocs/http-streaming/demo-test.sh \
    build/pocs/http-streaming/http-mock-server \
    build/pocs/http-streaming/http-demo
```

Manual run (two terminals, or background the server):

```bash
./build/pocs/http-streaming/http-mock-server --port 18765
./build/pocs/http-streaming/http-demo --client both --scenario stream
./build/pocs/http-streaming/http-demo --client both --scenario stall
./build/pocs/http-streaming/http-demo --client both --scenario flaky
```

The demo exits `0` only when the scenario expectation is met for every
requested client: stream must finish `done` with ≥ 5 events, stall must
end `stalled`, flaky must finish `done` with ≥ 1 retry.

Server endpoints (all on `127.0.0.1`):

- `/stream` — 8 SSE events, one per 120 ms chunk.
- `/stall?events=3&stall=2000&delay=100` — 3 events, then 2000 ms of
  intentional silence, then a final event.
- `/flaky` — alternating `503` / stream, so every client's *first* request
  fails transiently; retries always succeed.
