# Scenario 01: User prompt → LLM → streaming → UI

```mermaid
sequenceDiagram
    participant UI
    participant App
    participant Core
    participant Provider
    participant Session
    participant Store
    UI->>App: cog_cli_app_submit(text,len)
    App->>Core: cog_core_enqueue(USER_INPUT)
    Core->>Session: cog_session_append(user message)
    Core->>Provider: cog_provider_send(copied request)
    Provider->>Provider: Render messages and tools, reserve reply space, verify body limit
    loop Fair service while queue remains busy
      Core->>Provider: cog_provider_poll(now,deadline)
      Core->>Provider: cog_provider_next(delta,storage,capacity,required)
      alt Destination too small
        Provider-->>Core: OVERFLOW, same retained sequence
      else TEXT available
        Core-->>UI: display copied delta once
      end
    end
    Provider-->>Core: FINISH after DONE and EOF validation
    Core->>Session: cog_session_append(one structured assistant)
    Core->>Store: cog_store_save(store,session)
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Submit / dispatch | `cog_cli_app_submit`; `cog_cli_app_run` | [applications/cog-cli/include/cog_cli/cli.h](../../applications/cog-cli/include/cog_cli/cli.h) |
| Event and application payload | `cog_event_t`; `COG_EVENT_USER_INPUT`; `COG_EVENT_LLM_CHUNK`; `COG_EVENT_LLM_COMPLETE` | [libraries/cog-core/include/cog/event.h](../../libraries/cog-core/include/cog/event.h) |
| Bounded external progress | `cog_core_run`; `cog_core_config_t.service_fn`; `cog_core_config_t.service_interval`; `cog_core_config_t.idle_fn` | [libraries/cog-core/include/cog/core.h](../../libraries/cog-core/include/cog/core.h) |
| Static routing | `cog_dispatch_entry_t`; `cog_state_lookup` | [libraries/cog-core/include/cog/state.h](../../libraries/cog-core/include/cog/state.h) |
| Handler contract | `cog_handler_fn` | [libraries/cog-core/include/cog/handler.h](../../libraries/cog-core/include/cog/handler.h) |
| Copied request / typed stream | `cog_provider_send`; `cog_provider_poll`; `cog_provider_next` | [libraries/cog-provider/include/cog/provider_vtable.h](../../libraries/cog-provider/include/cog/provider_vtable.h) |
| Shared transport isolation | `cog_net_peek_request`; `cog_net_ack`; `cog_net_response_t.request_id`; `cog_net_response_t.sequence` | [libraries/cog-net/include/cog/net.h](../../libraries/cog-net/include/cog/net.h) |
| Typed metadata / limits | `cog_provider_request_t`; `cog_provider_delta_t`; `COG_PROVIDER_DELTA_TEXT`; `COG_PROVIDER_DELTA_FINISH` | [libraries/cog-provider/include/cog/provider_request.h](../../libraries/cog-provider/include/cog/provider_request.h) |
| History and completed turn | `cog_session_copy_history`; `cog_session_append` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |
| Durable structure | `cog_message_t`; `cog_message_status_t`; `cog_usage_t` | [libraries/cog-core/include/cog/message.h](../../libraries/cog-core/include/cog/message.h) |
| Explicit save | `cog_store_save` | [libraries/cog-core/include/cog/session_store.h](../../libraries/cog-core/include/cog/session_store.h) |

## Failure boundaries

- Send copies all nested request data before returning. Endpoint generation remains borrowed until disconnect; history views may be released after send.
- A short delta destination changes only required capacity, not destination metadata/bytes or queue position. Retry across poll preserves sequence; display is committed once after successful copy.
- Multiple providers may share one net context on the same owner thread. Each drains/acks only its own request ID through `cog_net_peek_request`; a stalled provider cannot pin a global selector and block another provider.
- A large frame expands through a bounded resumable cursor; a reserved terminal slot prevents full ordinary queues from losing FINISH. Resume never repeats already-emitted deltas.
- Core service continues under a permanently nonempty input queue. A bounded application assembly buffer retains copied deltas if its event queue is full.
- Streaming display is separate from durable history. Store one assistant with text, tools, continuation and usage; errors/cancel retain an explicit incomplete status. Unknown usage is not zero billing.

## Gap assessment

The retained delta and explicit save APIs cover one provider turn. A streaming update can be visible before the assistant message is durable.

CTest: `scenario-test_01_user_prompt`.

## R02: Prompt through HTTPS, streaming display and complete durable turn

- send deep-copies all nested request inputs before return; freeing caller request storage cannot corrupt asynchronous work. Streaming text is display data; only one assistant message is assembled per turn.
- Only successful FINISH after wire DONE/EOF allows COMPLETE. Repeated identical finish metadata is idempotent; USAGE replaces cumulative snapshots, never adds them. Unknown usage remains explicitly unknown.
- Backpressure propagates next->provider queue->id-local net ring; no accepted delta disappears during core queue overflow. The service hook stages caller-owned delta storage until the queued event is handled.

- History array OVERFLOW changes count only; retry before send, no hidden allocation/pruning. next OVERFLOW leaves metadata/storage/sequence unchanged across poll. Internal workspace LIMIT is terminal, not a resize retry.
- Network loss after displayed text produces INCOMPLETE, preserves accepted output and forbids transparent resend. Save failure propagates and stops continuation.

The Chat Completions send checks the entire rendered prompt against any known
combined window before admitting the HTTP request. Every subsequent send
budgets its new history and schemas independently. The local prediction and
provider-reported input count are available through
`cog_chat_completions_last_budget`. See `unit-openrouter` and
`cli-chat-completions-history` for the one-token boundary and no-wire refusal.

## R03: Fragmented SSE, UTF-8, tool identity and opaque data

- Synthetic fragments: index0 ID "call_" then "7"; name "edit_" then "file"; arguments may start before the second identity fragment. No partial/guessed BEGIN is published. After validated wire turn, exactly one BEGIN establishes call_7/edit_file, then arguments and END. Two interleaved indices retain independent assembly.
- EOF or finish before a required nonempty identity/complete strict argument object fails. Duplicate IDs/keys, invalid UTF-8, ambiguous continuation metadata or unknown required opaque format fail closed.
- Each frame is committed once even if it expands beyond queue entry count. Private bounded cursor resumes expansion as next frees slots; an independent FINISH slot guarantees terminal error/cancel after earlier retained items.

- Every byte split of UTF-8, CRLF, comment and multiline data is legal transport fragmentation. A frame above max_frame_bytes or a single delta above retention capacity fails LIMIT; queue fullness alone pauses without dropping.
- Opaque fixture in fixtures/real-client-contracts.json specifies text/summary reconstruction and discrete encrypted entries. It is synthetic protocol metadata, not requested/rendered model reasoning.

### Long conversations

`cli-context-compaction` submits ten prompts to a local Chat Completions peer,
reopening the same store for each turn. It checks successive independently
budgeted, tools-disabled summaries, the preserved original transcript and
forks before and after coverage. The exact-counter fixture uses a 100-token context
with 20 reserved for output, 55 for fixed instructions, tools, a child
question and the current input, 24 per older exchange and 8 for a summary.
Three folds yield 63 input tokens, one user completion and the original
child request ID. Each old exchange contains a closed tool call with its
immutable artifact. The exact handles survive three provider summaries.
The store fixture reopens at three checkpoints: before the summary save,
after it but before dispatch, and after the dispatch marker. Other cases cover a smaller selected model, summary failure,
a definitive provider refusal, an unclassified HTTP error and a lost response.

### Oversized workspace output

A coordinator delegates two concurrent tasks to a local and native child.
Each tool uses the same provider call ID and exits 7 with multi-MiB output.
The terminal state and exact call ID survive in each TOOL message. The next
provider request includes the beginning, final diagnostic and scoped reference.
An operator pages the correct child's raw artifact by its assistant node and
call ordinal after shutdown. The parent continues on the same socket. A result
over the retention cap discloses its shorter durable prefix. Quota failure
does not remove an earlier artifact. See `cli-retained-tool-output` and
`unit-session-store`.

A frontend opens a saved session snapshot and calls
`cog_instruction_session_inspect` with node zero to inspect the selected
instruction binding. It can also pass an existing saved message's node ID to
inspect that message's binding. Both paths expose the resolved fragments in
provider order through the public manifest view. The decoder checks the stored
frame and never reads live source files. Unpinned legacy sessions return
`NOT_FOUND` and remain inspectable as transcripts.
