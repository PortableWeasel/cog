# Stage 14.B: JSON, SSE and OpenRouter wire evidence

Select **yyjson 0.12.0 behind the private provider boundary**, using an explicit
caller-provided allocator for every document and writer call, strict flags, and
independent byte/depth limits. The PoC uses fixed pools with no allocator fallback.
Compare against pinned **jsmn** (`25647e692c7906b96ffd2b05ca54c097948e879c`).
The small tokenizer saves dependency size but leaves Unicode validation,
unescaping, JSON generation and semantic validation to additional code. Those
obligations would recreate precisely the fragile string handling this gate is
intended to avoid. This chooses a dependency direction; it does not adopt yyjson
as an exported public dependency or authorize linking this PoC into libraries.

The measurements, comparisons and original scope are revision-specific. Retrieve the full study with `git show 3e5ac06e:docs/research/provider-wire.md`.
