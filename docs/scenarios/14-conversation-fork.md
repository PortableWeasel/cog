# Scenario 14: Conversation fork and branch isolation

```mermaid
sequenceDiagram
    participant App
    participant Session
    participant Provider
    App->>Session: cog_session_fork(selected node,fork point)
    alt Incomplete message or unresolved ledger on path
      Session-->>App: INVALID_STATE, unchanged tree
    else Safe immutable ancestry
      App->>Session: cog_session_add_message(branch A,user A)
      App->>Session: cog_session_add_message(branch B,user B)
      App->>Session: cog_session_copy_history(branch A)
      App->>Provider: cog_provider_send(history A)
      App->>Session: cog_session_copy_history(branch B)
      App->>Provider: cog_provider_send(history B)
    end
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Fork / ancestry | `cog_session_fork`; `cog_node_parent`; `cog_node_first_child`; `cog_node_next_sibling` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |
| Explicit branch insertion | `cog_session_add_message`; `cog_session_node_t` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |
| Caller-array history | `cog_session_copy_history` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |
| Structured continuation / result identity | `cog_message_t.tool_calls`; `cog_message_t.tool_call_id`; `cog_message_t.opaque`; `cog_message_t.status` | [libraries/cog-core/include/cog/message.h](../../libraries/cog-core/include/cog/message.h) |
| Branch-local ledger | `cog_session_tool_state`; `cog_session_tool_transition` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |
| Independent provider input copy | `cog_provider_send` | [libraries/cog-provider/include/cog/provider_vtable.h](../../libraries/cog-provider/include/cog/provider_vtable.h) |

## Failure boundaries

- Fork shares immutable ancestors. New user/assistant/tool nodes belong to their selected branch; a call-ID string alone is not a global execution key.
- `(assistant node ID, call ID)` identifies execution. Forking never repeats completed ancestor effects, and incomplete/unresolved paths are refused.
- Copy-history capacity overflow reports required entries transactionally; it does not truncate old context. Nested message views remain session-owned until mutation, and provider send must copy them before returning.
- Opaque continuation bytes and usage-known flags survive both branches exactly. Selecting branch A must never include branch B's result or provider metadata.

## Gap assessment

The tree shares immutable ancestry. Each fork selects its own leaf and tracks later calls under that branch.

CTest: `scenario-test_14_conversation_fork`.

## R11: Fork isolation, call identity and opaque replay

- Fork requires a complete path with resolved tool ledger. INCOMPLETE or INDETERMINATE fails INVALID_STATE without tree mutation. Completed shared ancestor effects never execute again.
- New assistant node IDs scope new call IDs even if model reuses textual call ID on another turn. Branch-local result matching cannot attach to a different assistant or branch.
- Exact opaque namespace/format/bytes from ancestor history pass unchanged into request copy; unsupported provider namespace fails before network/effects. Synthetic fixture uses nonsecret opaque strings only.

- OVERFLOW history array count retry writes no entries; session mutation invalidates nested views, so send before mutating or copy owned deep message storage.
- Attempt changing a fork-shared ancestor ledger fails; adding a result for an ancestor from the wrong branch fails atomically.

## Forking across a stored page

The fenced file store seals previously summarized exchanges into immutable
history pages between turns. The runtime starts checking at three quarters
of its resident node capacity. Instruction anchors, shared fork points,
pending tools and child admissions protect the affected exchanges. Saved
Sessions reads older pages with a per-session cursor. The original node IDs,
messages and tool receipts can be inspected after a process restart.

An explicit fork at an archived node seals the current branch and restores
the target ancestry. A completed background job is visible only on paths
containing its original launch and receipt. Job, audit and node identities
are never reissued. If storage publication fails, check free disk space,
quota and write permission for the configured store, then reopen it. The
last published manifest determines the resumable checkpoint.

Each page records the highest allocated inbox sequence and human ordinal, plus the
original sequence of each retained event. The map uses eight bytes per retained
row and a fixed header. New admissions advance the high-water mark. Retrying an
archived producer key with identical bytes returns the original sequence. A
different payload for that key returns a protocol error. The store-aware admission
API reads sealed pages one at a time when the resident map cannot decide a key.
The active runtime performs this lookup before acknowledging producer retries.
