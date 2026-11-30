# HTTPS lifecycle research: libcurl multi

The PoC demonstrated host-owned initialization, a separate curl multi handle
per context, verified TLS and cancellation from the owner event loop. DNS
must make progress without blocking that loop.

The supported transport requires a c-ares primary resolver. See the [dependency recipe](../../libraries/cog-net/cmake/relocatable/README.md).

The measurements, comparisons and original scope are revision-specific. Retrieve the full study with `git show 3e5ac06e:docs/research/https-lifecycle.md`.
