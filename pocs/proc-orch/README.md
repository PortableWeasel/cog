# PoC 2 — Process orchestration

## What it proves

- A main process `fork(2)`+`execv(2)`es **N** auxiliary-core child
  processes, each connected to the main process by a dedicated
  `socketpair(AF_UNIX, SOCK_STREAM)`.
- Children send **periodic heartbeats** to the main process.
- The main process **detects a child exit** (socket EOF + `waitpid`
  reaping) and a **heartbeat timeout** (no heartbeat for 3x the
  interval) while the child process is still alive.
- The main process sends a **`spawn subagent <id>` request** to a child
  and the child **acknowledges** with `ack <id>`, proving two-way
  request/acknowledge flow from a spawned core.


## Building

From the repository root:

```bash
cmake -B build -DCOG_BUILD_POC_PROC_ORCH=ON
cmake --build build
```

This produces `build/pocs/proc-orch/proc-orch`. Build with
`-DCOG_ENABLE_ASAN=ON` for a sanitizer build and `-DCOG_ENABLE_WERROR=ON`
for a warnings-as-errors check. The code is C11, `-Wall -Wextra
-Wpedantic -Wconversion` clean, and uses `_POSIX_C_SOURCE 200809L`.


## Running

```bash
./build/pocs/proc-orch/proc-orch            # N=3, one complete demo
COG_ORCH_CHILDREN=1 ./proc-orch             # N=1: spawn + ack only
COG_ORCH_INTERVAL_MS=100 ./proc-orch        # faster heartbeat cadence
```

The orchestrator prints one machine-readable event per line
(`heartbeat ...`, `spawn-sent ...`, `ack ...`, `exit ...`, `timeout ...`)
and exits non-zero if any required scenario step is missing.

The demo is registered as the `proc-orch-demo` CTest:

```bash
ctest --output-on-failure -R proc-orch
```

`demo-test.sh` asserts every acceptance event for the default N=3 run:
heartbeats from all three children, spawn/ack on child 1, exit
detection for child 2, heartbeat timeout for child 3, and a clean
finish.


## Acceptance check

- [x] Main process forks/execs N child processes (default 3, 1..16).
- [x] Children send periodic heartbeats to main.
- [x] Main detects child exit (SIGTERM'd child 2) and heartbeat timeout
      (lazy child 3, process still alive at detection).
- [x] Main sends a 'spawn subagent' request and the child acknowledges.
