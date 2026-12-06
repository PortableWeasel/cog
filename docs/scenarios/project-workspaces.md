# Project workspace launch, discovery and history

Use the [v1 public contract](../PROJECT-WORKSPACES.md) and a disposable main
checkout with a sibling linked feature worktree. Run every provider-dependent
step against the packaged CLI and the authenticated local Qwen service. Verify
that the committed `local-vllm` profile resolves to the approved endpoint and
that model discovery advertises `qwen3.8-27b`. Keep credentials outside the
fixture and logs.

| User action | Public boundary and expected observation |
|---|---|
| Initialize an in-tree `.cog` project, then an external metadata directory. Register `main` and `feature` in each. | `cog project init/add` and GUI supervisor use `cog_project_open` and `cog_project_folder_add`. Resolve `..` relative to the in-tree project, absolute paths for the sibling and external cases. A relocated metadata tree retains its ID. A folder outside host authority is refused before registration or launch. |
| Select the external project in Running; launch S1 in main and S2 in feature with `local-vllm`. | `cog_project_session_prepare` pins two folder bindings. Headless NEW acquires each distinct durable store, sets its actual process CWD and tool root to that folder, binds its own socket, then calls `cog_project_endpoint_publish`. Check kernel PIDs/CWDs and independent socket paths. No prompt is submitted at launch. |
| Launch under a long metadata pathname; refresh Running from a second tab. | `cog_project_socket_path` selects a short private address for each required listener. The SDK's bounded `cog_project_endpoint_list` checks kernel and peer evidence for the two UI registrations and shows their effective profiles. An explicit overlong address fails during preflight. A second tab may observe both servers. Stop authority remains with the owning supervisor. |
| Attach to each actual UI socket and submit a distinct marker. | The controller submits to the chosen headless session, the real provider answers, and the existing fenced store publishes a checkpoint. Verify each committed tree contains its own user marker and assistant reply. |
| Browse saved sessions across multiple levels of delegation. | The host calls `cog_project_history_tree_visit` from `cog/project.h` for each published root. It receives verified parent IDs, creation and publication times, and distinct transcript node counts including sealed pages. The file store reads birth time when available and leaves creation unknown otherwise. Selecting a nested row calls `cog_project_descendant_load` with the bound root and selected ID. Unrelated, orphaned and cyclic chains cannot open through that root. The installed [history consumer](../../tests/external-consumer/project/project_history.c) exercises hierarchy, counts, timestamps, the observation limit and isolation. |
| Open Saved Sessions, filter to feature, then restore both folders. | First access, timer and manual refresh call `cog_project_history_refresh`. `cog_project_history_list` returns one row per committed session. `cog_project_history_load` then `cog_session_snapshot_view` expose the selected branch and real content. While a writer is active, a new committed generation appears on refresh; a streaming draft stays excluded. |
| Restart the GUI and stop and resume S2 in its original folder. | The binding recovers the exact store independently of the GUI. Use guarded RESUME with the same profile. The prior committed history is visible. An attempted second owner or different folder fails before execution. |
| Stop S2 and delete the disposable feature worktree. | Normal retirement removes only S2's registration. An unclean shutdown leaves a stale record; a new incarnation can replace it. A reused numeric PID or changed socket inode fails live verification. The feature folder remains identifiable in history; launching into the missing folder returns NOT_FOUND. Unregistering it preserves its history and retires its ID. |
| Temporarily hide the store, restore it, remove the derived index and refresh. | The last cached generation becomes unavailable; opening its transcript reports the source error. Restoring the original store permits a rebuild with its committed generation. A failed or interrupted refresh leaves the previous complete index. A repeated or competing refresh preserves distinct, unique rows. |
| Deselect the project and start a new session in a private global workspace. | The supervisor selects the global API path and admits its configured initial folder. The global and explicit project IDs differ. An existing registered default wins at subsequent launches. |
| Address an existing legacy directory and socket explicitly. | `cog --sessions --store DIR` uses that store, `cog --attach SOCKET` uses that address, and an explicit legacy headless launch retains its existing store, CWD and socket rules. Neither path requires a project manifest. |

Header smoke compiles `<cog/project.h>` as a standalone C translation unit.
The [external consumer type probe](../../tests/external-consumer/project/project_contract.c)
compiles the public record and function types using the installed `cog::runtime`
include path. These are declaration checks. Runtime traces require the SDK
implementations and GUI adoption; live observations belong on pilot ticket
`08ffe0e` with the exact package and GUI revisions.

For structured browser input, `cli-headless-json` drives the installed-role
attach client with NDJSON. The client decodes literal multiline text, then
uses the normal session-scoped submit lane. Its acknowledged view and the
observer's committed replacement must contain exactly one user message with
those bytes. Unknown commands and extra fields fail before session dispatch.

The Running tree can inspect committed direct children through
`cog_project_children_visit` and `cog_project_child_load`. Both resolve the
parent's project binding and inspect its pinned store. A matching child
checkpoint must name that parent. Independent sessions in the same store do
not become children. The installed project-history consumer exercises these
reads while the root still owns its live session.

A project headless owner started from versioned settings exposes its effective
session selection with `cog session-config [--project ABS] --session ID`.
For a global project omit `--project`. The result contains a positive
`revision`, the preset, provider, local model and prompt definition keys,
and ordered agent keys. An empty prompt or agent array clears that choice.

Supply `--if-revision N --set JSON` to atomically replace the five selection
fields while the session is idle. A controller can also pass the decimal
`--incarnation N` from the live project endpoint. Both comparisons execute
in the owning process. A busy owner returns `again`. A stale revision or
incarnation returns `invalid-state`. The owner preflights the proposed
provider against the history and publishes a new instruction context before
acknowledgement. An interrupted publication reconciles its write-ahead
manifest against durable context bindings on resume. A stopped session's
committed selection can be read without a live owner.

For a delegated task, omit `profile` to inherit the session or name a saved
preset. The optional `config` object overrides any of `provider`, `model`,
`prompt` and `agents` for that child within its granted tool ceiling.
The `cli-session-config` scenario checks the next provider request
and child request after a live edit, stale updates, and resume.

After a live preset change, `cli-session-config` also delegates to a named local
child. The child reads a marker from the parent's registered workspace and
returns its result through the provider to the parent.
