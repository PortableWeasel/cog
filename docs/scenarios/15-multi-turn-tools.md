# Scenario 15: Multi-turn tool use with durable at-most-once admission

```mermaid
sequenceDiagram
    participant App
    participant Provider
    participant Session
    participant Store
    participant Toolkit
    Provider-->>App: TOOL_BEGIN / ARGUMENTS / END then successful FINISH
    App->>Session: append one assistant with stable IDs and opaque continuation
    App->>Toolkit: cog_toolkit_execution_new(complete validated arguments)
    alt Policy denies or no durable admission available
      App->>Session: transition PROPOSED to DENIED, append identified denial result
    else Explicit ALLOW
      App->>Session: transition PROPOSED to STARTED
      App->>Store: cog_store_save(STARTED intent)
      Store-->>App: durable success required
      App->>Toolkit: cog_toolkit_execution_start(ALLOW,now)
      App->>Toolkit: poll to terminal; copy result (retry capacity only)
      App->>Session: final ledger and TOOL message with tool_call_id
      App->>Store: save result and final ledger together
    end
    App->>Provider: send history with matching results and exact opaque data
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Typed call assembly | `cog_provider_delta_t`; `COG_PROVIDER_DELTA_TOOL_BEGIN`; `COG_PROVIDER_DELTA_TOOL_ARGUMENTS`; `COG_PROVIDER_DELTA_TOOL_END`; `COG_FINISH_REASON_TOOL_CALLS` | [libraries/cog-provider/include/cog/provider_request.h](../../libraries/cog-provider/include/cog/provider_request.h) |
| OpenRouter fragmented identity | `cog_openrouter_config_t`; `cog_openrouter_provider_vtable` | [libraries/cog-provider/include/cog/openrouter.h](../../libraries/cog-provider/include/cog/openrouter.h) |
| Durable default / explicit text-only mode | `cog_cli_store_mode_t`; `COG_CLI_STORE_DEFAULT`; `COG_CLI_STORE_DURABLE`; `COG_CLI_STORE_DISABLED`; `cog_cli_options_t.store_mode`; `cog_cli_options_t.store_dir`; `COG_CLI_OPT_STORE_MODE`; `COG_CLI_OPT_STORE_DIR` | [applications/cog-cli/include/cog_cli/cli.h](../../applications/cog-cli/include/cog_cli/cli.h) |
| Complete terminal delivery | `cog_provider_next`; `cog_provider_get_error` | [libraries/cog-provider/include/cog/provider_vtable.h](../../libraries/cog-provider/include/cog/provider_vtable.h) |
| Identified durable message | `cog_message_tool_call_t`; `cog_message_t.tool_call_id`; `cog_message_opaque_t` | [libraries/cog-core/include/cog/message.h](../../libraries/cog-core/include/cog/message.h) |
| Atomic insertion / execution key | `cog_session_append`; `cog_session_tool_transition`; `cog_session_tool_state` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |
| STARTED durable boundary | `cog_store_save` | [libraries/cog-core/include/cog/session_store.h](../../libraries/cog-core/include/cog/session_store.h) |
| Validate / policy / execute / retained output | `cog_toolkit_execution_new`; `cog_toolkit_execution_start`; `cog_toolkit_execution_poll`; `cog_toolkit_execution_result` | [libraries/cog-toolkit/include/cog/toolkit_exec.h](../../libraries/cog-toolkit/include/cog/toolkit_exec.h) |
| Explicit policy | `COG_TOOLKIT_POLICY_UNDECIDED`; `COG_TOOLKIT_POLICY_DENY`; `COG_TOOLKIT_POLICY_ALLOW` | [libraries/cog-toolkit/include/cog/toolkit_exec.h](../../libraries/cog-toolkit/include/cog/toolkit_exec.h) |
| Side effects / truncation | `cog_toolkit_result_t.tool_call_id`; `cog_toolkit_result_t.side_effects_possible`; `cog_toolkit_result_t.truncated` | [libraries/cog-toolkit/include/cog/toolkit_result.h](../../libraries/cog-toolkit/include/cog/toolkit_result.h) |
| Owned continuation history / next request | `cog_session_copy_history` | [libraries/cog-core/include/cog/session.h](../../libraries/cog-core/include/cog/session.h) |
| Copied request | `cog_provider_send` | [libraries/cog-provider/include/cog/provider_vtable.h](../../libraries/cog-provider/include/cog/provider_vtable.h) |

## Failure boundaries

- Fragmented tool IDs/names are privately buffered through wire-turn validation: `id="call_"` then `id="42"`, `name="ed"` then `name="it"`, interleaved with argument fragments, yields exactly one TOOL_BEGIN with `call_42`/`edit`, then ARGUMENTS and TOOL_END. The first argument fragment does not establish identity completion.
- Fragmented tool arguments never execute. Provider validates identity and strict JSON; toolkit independently validates complete arguments/schema and resolves a static descriptor without effects.
- REAL without `--store` creates a durable file store at absolute `$XDG_STATE_HOME/cog`, otherwise absolute `$HOME/.local/state/cog`; missing location/open failure is explicit. `--no-store` is deliberate text-only mode: tools omitted and unsolicited tool calls denied, even under ALLOW policy. A null backend never satisfies durable intent.
- ALLOW requires durable STARTED save before start. Failure does not fall back to unsaved execution. A crash anywhere after that save loads as indeterminate, never automatic rerun.
- Tool result copying after output OVERFLOW is repeatable; the tool start counter and filesystem effect remain one. Final ledger/result save must succeed before another model request.
- Denial and invalid call produce explicit identified outcomes without execution. Unknown opaque format or missing required continuation fails before effects.
- The next request replays one assistant with its call list, matching TOOL results, and separately owned opaque continuation; it does not synthesize unidentified legacy tool nodes.

## Gap assessment

Durable intent covers at-most-once admission. An uncertain STARTED effect requires explicit reconciliation.

CTest: `scenario-test_15_multi_turn_tools`.

## R04: Complete tool call, durable intent, policy, effect and result

- Execution key is (assistant node ID,call ID), never tool name. Schema validation/construction has no effects. Tool admission waits for successful terminal wire validation and policy.
- In require_owner mode execution_new borrows the matching live guard until free; legacy synchronous execution is UNSUPPORTED and cannot bypass it. Persist STARTED before ALLOW start. Crash before save: no invocation; after successful save but before invocation: load INDETERMINATE; during/after effect before result commit: same; after final durable result: replay result without invoking again.
- After a side effect, a too-small destination retries execution_result only. Retained capture/truncation never authorizes another start. Result+terminal ledger must be durably committed before another provider send.
- If session result insertion/save fails after an effect, retain the execution result, mark/keep unresolved state and stop continuation; do not free the only result and execute again.

- No-store mode omits tool schemas and cannot satisfy STARTED precondition. Null-backend save is UNSUPPORTED. Disk error or denied policy causes zero invocations.
- Internal capture limit may mean effects occurred; output.truncated/side_effects_possible makes that explicit. Destination OVERFLOW changes required lengths only and is safely repeatable.

## R05: Denied policy, invalid schema and unsolicited tools

- UNDECIDED is never ALLOW; noninteractive ASK denies. Invalid schema/unsupported keyword/unknown tool never invokes start.
- DENY is a no-effect terminal outcome. It does not need a STARTED save; save denial+identified result before next request when durable mode is enabled. No-store mode keeps denial only in volatile history.
- Malformed wire argument JSON fails the turn before this trace (R15); syntactically valid but schema-invalid arguments can receive an explicit tool error result.

- Test traversal/symlink/absolute paths and disabled command descriptor before effects. No unsolicited tool can bypass no-store mode, absent workspace root or command enablement.
- OVERFLOW copying a denied result repeats only copying; constructor NOMEM leaves *exec=NULL and zero effects.

### Workspace arguments and current child requests

A root search uses a literal pattern and omits its optional path. A supplied path
and a supplied command working directory use nonempty workspace-relative strings.
The provider gets that guidance in the tool descriptions. An invalid search
argument returns corrective guidance before execution. The history fixture sends
an empty path, then retries with the path omitted and checks the search result.
The same fixture checks that a parent sees the reply tool only after a child
requests a reply, with the outstanding request ID in the schema.

## A workspace call selects new instructions

A tool may cross into a directory that inherits the same effective instructions.
After its normal scope check, Cog executes the original call with its original
call ID. It keeps the instruction binding and consumes no model round for the
directory transition. The CLI history test verifies an effectful command runs
once and the next root read returns normally. The native fixture verifies two
independent reads finish under a single proposal across instruction-equivalent
directories for both local and native children.

A session can start with only a saved prompt. A read of `team/sample.txt` discovers
`team/AGENTS.md` through the configured workspace reader. The runtime records a
denial for the original call and for remaining calls from that proposal. The
first tool result identifies the added, removed, or updated source. Subsequent
results refer to the first result and preserve their call IDs. The next request includes the new instructions and those correlated results. The
assistant can issue a fresh read and use its result. Earlier completed calls
retain their effects. On a failed or truncated effectful call, the assistant
checks the result's `side_effects_possible` flag and inspects the workspace
before attempting the operation again.

The CLI fixture `cli-chat-completions-history` exercises the first nested
workspace source. `runtime-native-instructions` checks that each pending call
receives its own result under both local and native execution.

## R17: Context, token, turn, output and tool-round limits

A socket conversation closes each call beyond the round limit with a matching
tool result and no effects. It then publishes a distinct incomplete reply with
the limit and stays attached for an explicit continuation. The workbench's
long-session fixture triggers the limit, checks the durable leaf and verifies a
follow-up on the same running process with no repeat of earlier commands.

- Finite nonzero max_tokens and explicit context/turn/tool bounds are admission conditions. Explicit zero is invalid, not a default when present. Limit exhaustion cannot silently prune history or switch model.
- Token-limit/content-filter finish retains display text but does not authorize partially assembled tools; successful wire FINISH outcome and semantic finish reason are both examined.
- Max_tool_rounds counts completed model->tool rounds per user turn; retry budget never resets max_turn_ms. Tool output limits are capture bounds, not output-buffer resize instructions.

- Context one byte over limit produces LIMIT before network send. Too many nodes/payload fails atomic session append; old branch remains intact.
- Unknown token/cost usage does not become zero billing. Report exact provider data only.
