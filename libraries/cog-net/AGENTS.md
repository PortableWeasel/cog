# HTTP transport

- `include/cog/net.h` defines request ownership, polling, callbacks and completion. Trace cancel and error through the same service loop as success. Check the terminal callback count and when buffers become reusable.
- The local `unit-net-` regression fixtures cover completion, cancellation, replay, redirects and authentication. Select the one that exercises the changed transition.
- For TLS or resolver changes, build with the admitted dependency profile in [the transport recipe](cmake/relocatable/README.md).
