# cog-obs Contract

## Severity filter semantics

The numeric order is significant and is the same for the context and for
each sink:

- **Context filter** (`config.min_severity`): a record is recorded iff
  `severity >= min_severity`. `COG_OBS_TRACE` (0) therefore records
  everything; `COG_OBS_WARN` (3) records WARN, ERROR, FATAL only.
  Records more verbose than the threshold are discarded **before**
  formatting.
- **Sink filter** (`sink.min_severity`): a record is delivered to a sink
  iff `severity >= sink.min_severity`. A sink with a stricter threshold
  may discard a record the context admitted.
- `cog_obs_enabled` reports the context filter only.


## Record formatting

`cog_obs_log` / `cog_obs_log_to` format exactly one line:

```
<timestamp_ns> <severity> [<service>] <message> [<key>=<value> ...]
```

- `timestamp_ns` is the context clock reading in decimal nanoseconds.
- `severity` is the lowercase name (`trace`, `debug`, `info`, `warn`,
  `error`, `fatal`).
- `service` is emitted only when `config.service` is non-NULL.
- Fields appear in caller order as `key=value` with a single space
  separator; the key is the descriptor's `name`.
- Value rendering: STRING is quoted and escaped; INT is signed decimal;
  UINT is unsigned decimal; BOOL is `true`/`false`; DOUBLE is `%.6f`
  (six fractional digits).
- String escaping: `"` → `\"`, `\` → `\\`, `\n` → `\n`, `\r` → `\r`,
  `\t` → `\t` (backslash-letter sequences in the output). No other
  characters are transformed.

Formatting happens once into the context-owned scratch buffer
(1024 bytes, a private constant); the same text is offered to every
eligible sink and, for `cog_obs_log_to`, copied to the caller's buffer.


## Diagnostic line formatting

`cog_obs_diag_format` renders one snapshot as a single line without a
trailing newline:

```
conn=<id> state=<name> [endpoint=<e>] [provider=<p>] in=<n> out=<n> retries=<n> age_ms=<n> idle_ms=<n> status=<code>
```

- `state` is the lowercase state name (`idle`, `connecting`, `active`,
  `stalled`, `closed`, `failed`).
- `endpoint` and `provider` are omitted when their pointer is NULL.
- `age_ms` = `(now - started_ns) / 1_000_000`; `idle_ms` =
  `(now - last_progress_ns) / 1_000_000`, both against the context
  clock.
- `status` is the numeric `cog_result_t` code (0 for `COG_OK`, negative
  for errors).


## Ownership and storage semantics

- **One heap block per context.** `cog_obs_new` performs exactly one
  `malloc` of `sizeof(struct cog_obs) + diag_capacity * sizeof(snapshot)
  + span_capacity * sizeof(span_entry)`; the diagnostic table and span
  stack live inside that block. `cog_obs_free` performs exactly one
  `free`. On every `new` failure `*out` is NULL and no resources are
  held.
- **Defaults.** `diag_capacity == 0` selects 16 slots; `span_capacity ==
  0` selects 32. `clock_ns == NULL` selects `cog_obs_clock_now_ns`.
- **Borrowed strings.** Field descriptors, sink names, service name,
  span names, and snapshot/event strings are borrowed, never copied.
  The caller guarantees their lifetime; snapshot strings must remain
  valid until the slot is republished or cleared.
- **No allocation on the hot path.** Logging formats into the
  context-owned scratch buffer; span and diagnostic calls touch only
  preallocated arrays; event emission only calls the sink.
- **Static sinks.** Sinks come from a static const table at
  construction; there is no runtime registration. Fail closed: a
  configured sink whose `deliver` callback is NULL is rejected by
  `cog_obs_new` with `COG_ERROR_INVALID_ARG` (a sink without a callback
  could not deliver anything, and silently dropping every record would
  hide a misconfiguration). The rejection matches the header's
  `cog_obs_sink_t::deliver` and `cog_obs_new` contracts.
- **Span ids** start at 1 and increment; `COG_OBS_SPAN_ID_NONE` (0) is
  never handed out. Id exhaustion (wrap to 0) makes `trace_begin`
  return `COG_ERROR_OVERFLOW`.
- **Diagnostic slots** are free when `conn_id == 0`; `publish` matches
  on `conn_id` (update in place) and otherwise takes the first free
  slot in slot order. `diag_at` enumerates occupied slots in slot
  order, skipping gaps.


## Threading

Per header: a `cog_obs_t` is **not thread-safe** — it owns a mutable
span stack, a scratch buffer, and a diagnostic table, none of which are
locked. The intended model is one context per thread or per core
process. Sinks must not call back into the same context. The two
`obs_types.h` functions are re-entrant and thread-safe.
