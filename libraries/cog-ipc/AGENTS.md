# IPC frames and replay

- Read the nonblocking contract in `include/cog/ipc.h` before changing send, receive or service. Keep a partially transferred frame until service completes it. Exercise backpressure and a peer disconnect during transfer.
- Treat peer IDs as local to the owning fabric. Follow replay state through `src/ipc_replay.c` when changing reconnect behavior.
- Run `unit-ipc-nonblocking` for progress changes, `unit-ipc-replay` for retained frames, and scenario 11 for the reconnecting UI.
