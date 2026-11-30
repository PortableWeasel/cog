# Scenario 06: Parallel tool calls with timeout and output overflow

```mermaid
sequenceDiagram
    participant App
    participant Toolkit
    participant ToolA
    participant ToolB
    App->>Toolkit: reserve all call/result resources
    App->>Toolkit: cog_toolkit_execute_all(explicit max_parallel)
    par Reentrant independent calls only
      Toolkit->>ToolA: invoke once into reserved capture
    and
      Toolkit->>ToolB: invoke once into reserved capture
    end
    ToolA-->>Toolkit: file effect occurred, retained result
    ToolB-->>Toolkit: timeout/error, retained outcome
    Toolkit-->>App: collection includes every admitted call
    App->>Toolkit: copy result with too-small destination
    Toolkit-->>App: OVERFLOW, no second invocation
    App->>Toolkit: copy retained result with adequate capacity
```

## Header coverage

| Trace step | Exact declaration / member | Declaring header |
|---|---|---|
| Legacy call construction | `cog_toolkit_call_new`; `cog_toolkit_call_set_timeout`; `cog_toolkit_call_cancel` | [libraries/cog-toolkit/include/cog/toolkit_call.h](../../libraries/cog-toolkit/include/cog/toolkit_call.h) |
| At-most-once compatibility execution | `cog_toolkit_execute`; `cog_toolkit_execute_all`; `cog_toolkit_exec_opts_t.max_parallel`; `cog_toolkit_exec_opts_t.stop_on_error` | [libraries/cog-toolkit/include/cog/toolkit_exec.h](../../libraries/cog-toolkit/include/cog/toolkit_exec.h) |
| No implicit replay on handler overflow | `cog_tool_fn`; `cog_tool_table_t` | [libraries/cog-core/include/cog/tool.h](../../libraries/cog-core/include/cog/tool.h) |
| Collection/outcome access | `cog_toolkit_result_collection_count`; `cog_toolkit_result_collection_get`; `cog_toolkit_result_collection_free`; `cog_toolkit_result_t.truncated`; `cog_toolkit_result_t.side_effects_possible` | [libraries/cog-toolkit/include/cog/toolkit_result.h](../../libraries/cog-toolkit/include/cog/toolkit_result.h) |
| Responsive real-loop alternative | `cog_toolkit_execution_new`; `cog_toolkit_execution_start`; `cog_toolkit_execution_poll`; `cog_toolkit_execution_result` | [libraries/cog-toolkit/include/cog/toolkit_exec.h](../../libraries/cog-toolkit/include/cog/toolkit_exec.h) |
| Errors | `COG_ERROR_TIMEOUT`; `COG_ERROR_OVERFLOW`; `COG_ERROR_ABORTED` | [libraries/cog-core/include/cog/result.h](../../libraries/cog-core/include/cog/result.h) |

## Failure boundaries

- Zero max_parallel means one; parallel execution is explicit and limited to independent reentrant handlers. Blocking compatibility execution is not used in the responsive real-client loop.
- Reserve batch result resources before any tool effect. A failure stops only unstarted calls when configured; already-launched outcomes remain available and unstarted entries are ABORTED.
- A call context invokes its handler at most once. A file-writing handler that then reports output overflow must never be reinvoked to discover a larger output size.
- Distinguish caller-copy OVERFLOW from constructor capture overflow: the former retries copying cached output; the latter is terminal with side_effects_possible and never triggers rerun.
- Legacy cooperative timeout cannot preempt arbitrary C. Real process timeout/cancel uses asynchronous handles, monotonic deadlines and owned process-group reap.

## Gap assessment

Independent execution handles cover overlapping calls. The regular CLI tool loop admits calls sequentially.

CTest: `scenario-test_06_parallel_tools`.

## R09: Command timeout/cancel, retained output and process-group reap

- run_command requires workspace enable_commands and explicit per-call ALLOW plus durable STARTED. Commands receive an explicit sanitized environment and copied cwd/args; no inherited credential environment.
- Poll never blocks; stdout/stderr capture and traversal work are bounded. Output finalizes only after owned process group is terminated and owned children reaped. Side effects can remain after timeout/cancel and must be reported.
- Active/cancelling execution_free returns INVALID_STATE intact. Result copying may repeat arbitrarily without rerun; workspace cannot free while any execution borrows it.

- Test child ignores TERM, forks descendants, floods pipes, exits before cancellation and outlives parent shell. Use deadline-driven KILL and nonblocking reap; no orphan/zombie success.
- File edit followed by huge output and tiny destination must edit once. Capture truncation is terminal/reportable, never an execute retry.
