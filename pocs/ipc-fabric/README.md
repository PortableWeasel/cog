# PoC 1 — IPC fabric over Unix domain sockets

## What it proves

- A single server process can bind a Unix domain socket and accept
  multiple concurrent clients.
- Messages are framed so boundaries are unambiguous on a stream socket.
- The server can route a reply back to the client that sent the request.
- A client can disconnect and reconnect without restarting the server.


## Building

From the repository root:

```bash
cmake -B build -DCOG_BUILD_POC_IPC_FABRIC=ON
cmake --build build
```

The build produces two executables in `build/pocs/ipc-fabric/`:

- `ipc-server`
- `ipc-client`


## Running

1. Start the server:
   ```bash
   ./build/pocs/ipc-fabric/ipc-server
   ```
   The server binds to `/tmp/cog-ipc-poc.sock` by default. Use the
   `COG_IPC_SOCKET` environment variable to override the path.

2. In one or more other terminals, run clients:
   ```bash
   ./build/pocs/ipc-fabric/ipc-client
   ```
   Each client sends a few numbered messages, prints the replies, then
   disconnects and reconnects to prove recovery.

3. Press `Ctrl-C` in the server terminal to shut it down. The server
   removes the socket path on exit.


## Acceptance check

- [x] One server process binds a Unix domain socket.
- [x] Multiple clients connect, send framed messages, and receive routed replies.
- [x] Reconnection after client disconnect works.
- [x] Framing format and multiplexing approach are documented.
