# Local project workspaces

The installed `<cog/project.h>` in `cog::runtime` defines the v1 contract.
A project groups named code folders, local endpoint observations and durable
sessions. The metadata tree can reside inside a checkout or elsewhere on the
host. Git registration and branch names play no role in folder identity.

## Manifest and authority

A metadata directory contains `workspace.json`. An example manifest follows.

```json
{
  "version": 1,
  "id": "c4b24b7c81434b97995a9cdaf5df5a70",
  "folders": [
    {"id": "main", "name": "Atlas", "path": ".."},
    {"id": "feature", "name": "Atlas UI", "path": "/worktrees/atlas-ui"}
  ],
  "retired_folders": [],
  "default_folder": "main",
  "default_profile": "local-vllm"
}
```

The ID is generated once from 128 random bits and encoded as 32 lowercase hex
digits. It survives a move of the metadata tree. Folder IDs use 1–128 ASCII letters, digits, hyphens or underscores.
New project session IDs use the same alphabet and at most 127 bytes so the
headless host can store a terminating NUL. This alphabet excludes reserved
store filenames. Names
and profile references use nonempty UTF-8 text within the public capacities.
Defaults can be absent. An empty project has empty folder arrays. The resolver accepts up to 512 active folders, 16,384 retired IDs and a
4 MiB manifest. Exceeding a bound returns LIMIT before publication. The file
contains no credentials. A frontend edits the project through the public API.

Relative paths resolve against the metadata directory. `..` is useful for an
in-checkout `.cog`. A moved tree preserves absolute registrations and rebases
relative ones. Reopen the handle at the new location. A handle pins the opened
metadata directory identity; refuse subsequent operations if its recorded
pathname no longer refers to that directory. Resolution normalizes dot components, validates an existing
directory and rejects symlink indirection. Host admission receives the absolute
normalized result. Match allowed directories on component boundaries. The GUI
configures metadata and executable folder roots separately and validates each
selection in its supervisor. A host that owns a primary checkout can admit a
sibling worktree explicitly. A path appearing in a manifest grants no access
by itself. Recheck admission on launch and use the toolkit's directory checks
when opening the tool root. The server process changes to that directory.

Opening an explicit path with creation disabled reads an existing manifest.
Creation can initialize an absent project inside a host-approved location.
When the final directory is absent, resolve its existing parent without
following symlinks, present the normalized prospective child path to the
metadata policy, and create it relative to the verified parent. Global creation
may also create missing Cog state parents under the selected state root.
Only private owner-controlled state directories and regular metadata files are
accepted. Mutations serialize independently opened handles, validate the latest
manifest, write a complete sibling temporary file, sync, atomically rename
and sync its directory. Concurrent initializers see one persistent identity.
Readers see complete versions. Propagate read failures, malformed records,
unknown format versions and size limits. Never initialize over a broken
manifest. Duplicate IDs and registrations of the same resolved directory
fail. Removing a registration retains its ID in `retired_folders`, clears
the corresponding default and preserves its historical label and CWD. A
replacement directory registers under a fresh ID.

Opening a NULL project path selects `$XDG_STATE_HOME/cog/workspaces/global.cog`
when the XDG path is absolute, otherwise `$HOME/.local/state/cog/workspaces/global.cog`.
The CLI supplies its current directory as the global seed on a new launch
without a folder. The GUI supplies the host's configured default execution
directory. In a pristine global project, one manifest transaction admits and
registers that absolute path with ID `local`, label `Local` and default folder
`local`. Simultaneous first launches use the winning committed default and
each must pass its own admission check. Existing or retired registrations
suppress seeding. An unset default then requires explicit folder selection.
Read-only callers and explicit projects pass a NULL seed.

## CLI selection and durable ownership

| Entry | Selection and effects |
|---|---|
| `cog project init --project PATH` | Create or open the admitted metadata tree. `--global-project` explicitly selects the global tree. |
| `cog project add --project PATH --folder ID --name LABEL --path DIRECTORY` | Register an existing directory. Relative directory spelling resolves against the metadata tree. |
| `cog --headless --project PATH --folder ID --session S` | Select by ID or the manifest default. Open a new durable session and start idle unless explicitly given input. |
| `cog --headless --global-project --session S` or `--folder ID` without a project path | Use the global project. Omitted folder uses its default on NEW. A GUI with no selected project uses this path. |
| `cog --headless --project PATH --resume S` | Open S's original binding, admit its registered folder again, compare the canonical CWD, then use the existing fenced resume. An explicit folder must match. |
| `cog --attach SOCKET`, `cog --watch SOCKET`, `cog --sessions --store DIR`, legacy launches with explicit store/socket | Continue to address the exact legacy resource directly. Bare legacy launches retain their previous defaults. |

Project-aware launches accept explicit `--socket ABSOLUTE_PATH` as a UI
address override. Verify and publish the actual bound address. They reject
conflicting project selectors, explicit `--store`, `--no-store`, store mode,
`--workspace` (tool root), or `--working-directory` before writing session
state. Users addressing an explicit legacy store omit the project selectors.
The admitted folder sets both working directory and tool scope. Project state
sets the durable store independently of legacy environment/config and saved
profile workspace/store defaults. Existing CLI model and tool policy rules
continue to apply. Explicit `--profile` wins over the project's default
profile, followed by ordinary committed settings resolution, including agent
preferences. CLI and GUI use the same committed settings directory. Profiles,
providers, models and prompt definitions remain there. A blank GUI profile
uses this resolution and passes the resulting profile to the packaged CLI.

A NEW launch with no session ID generates a fresh portable ID. Use an
explicit session ID to retry the same preparation after interruption.

The per-session directory is `sessions/<id>/` beneath the metadata tree. It
contains an immutable binding and a `store/` for the existing file backend.
The binding records workspace ID, session ID, original folder ID, label and
absolute launch CWD and directory identity (device and inode on Linux).
Launchers compare the open execution directory against the returned
`cwd_device` and `cwd_inode` before entering it with `fchdir`.
A different reported directory identity at the same path fails RESUME.
Filesystems can reuse inode numbers. Retire a folder ID before deliberately
replacing its worktree and register the replacement with a new ID.
The store path derives from the current metadata location.
Metadata components must be owner-controlled and opened without following
links. Fresh preparation publishes the binding and its empty store together by
renaming a staged session directory. Only portable session IDs are visible
to catalog readers. A racing or
retried identical NEW preparation can reuse the binding. Only ordinary
guarded NEW can create the session and acquire its execution rights. An
interruption before the first checkpoint can leave a binding with no history.
RESUME requires the original binding and a matching registered folder with
the original CWD; a moved, absent or retired folder refuses before prompt,
tool, store-ownership or process effects. A different working directory
requires an explicitly new session. History remains readable independently.
Consumers do not pass NEW-only `--working-directory` into the legacy RESUME
parser. Apply the admitted CWD/tool scope through the project launch path.

## Endpoint discovery

The durable store guard arbitrates ownership for each session. After
acquiring that guard and opening the listener, the server publishes its UI
endpoint under `sockets/registrations/`. A workspace supports up to 1,024
registrations. Readers report LIMIT if the bound is exceeded. A registration binds project/session/folder,
CWD, effective profile, actual transport/address, publishing PID and unique
nonzero server incarnation. Linux evidence binds that observation to this boot,
the process start time and the bound socket's filesystem identity. Discovery
checks the evidence and the connected Unix peer's UID/PID before reporting
LIVE. Unavailable evidence, an absent endpoint or a replacement process
yields STALE. Listing and probing confer observation rights only. A GUI
supervisor stops only its own children through its existing ownership path.

Use short private per-session UI and worker paths when they fit. If a derived
pathname exceeds the kernel's UNIX address limit, select short, collision-safe
paths in an owner-only host runtime directory (an approved XDG runtime
directory or private per-user temp directory). Validate the directory owner
and permissions. An explicit overlong socket returns OVERFLOW before bind;
a fallback never silently changes an explicit address. Registration is
published only for the UI listener in v1. Graceful shutdown conditionally
removes its own matching incarnation and bound socket. Crash leftovers remain
observable as stale until a guarded restart publishes a replacement. Cleanup
from an older incarnation cannot delete the replacement's record or socket.

## Committed history

Refresh scans the bounded set of immutable session bindings. For each owned
store use the bounded `cog_store_history_list` and `cog_store_history_load`
inspect path. An owner-only reservation or draft has no committed checkpoint.
Each successful read yields the store's exact published generation and the
original folder label, CWD and ID. The catalog key is (workspace ID, session
ID). A missing worktree leaves the source store readable. If the store itself
becomes unavailable, retain the previous entry and generation, marked
unavailable. Report malformed binding or catalog data and bounded-scan limits
without publishing an incomplete replacement. A prior source with a lower
observed generation than its cached generation is unavailable pending repair.

Serialize refreshes across processes and publish a complete, synced snapshot
in `history/index.json` by atomic replacement. The v1 projection supports up
to 4,096 committed rows and 32 MiB of encoded index data. Inspection lists up to
4,096 IDs per store, including delegated children, and reads the bound root
using the core file backend’s default 16 MiB record bound. Exceeding a bound
returns LIMIT and preserves the preceding snapshot. First access, manual refresh and a
30-second GUI timer use the same API. Removing the derived catalog permits a
full rebuild from bindings and readable committed stores. Load the selected
session by ID for its latest committed tree and actual generation. A source
read failure leaves the cached row browsable and the transcript unavailable.
Filters can use retired folder IDs and labels still present in rows. An open
tree belongs to its caller. Additional commits or a refresh cannot mutate it.

The [project workspace scenario](scenarios/project-workspaces.md) traces live
acceptance and the declaration/consumer checks.
