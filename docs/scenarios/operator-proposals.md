# Review an agent proposal

The host binds each proposal to its settings directory, workspace directory
and session ID. An agent submits a single setting, skill or role and receives
a proposal ID. Staging writes a private candidate. The current settings,
source files and active session bindings continue to use their previous values.

An operator can inspect and decide a proposal with the following commands.
Use the workspace and session from the running conversation.

```sh
cog proposal --settings-dir "$settings" --workspace "$workspace" --session "$session" list
cog proposal --settings-dir "$settings" --workspace "$workspace" --session "$session" show "$id"
cog proposal --settings-dir "$settings" --workspace "$workspace" --session "$session" apply "$id" "$token"
```

Show returns the exact before and after strings and a review token. For source
files it includes the relative destination in `source`. Apply checks the token,
bound directory identities, current target and the same validation used during
staging. A stale proposal can be rejected with `reject "$id" "$token"`; the
agent can then stage a new proposal against the current version.

An interrupted approval appears in the list with `state` set to
`indeterminate`. Show it again to compare the original, proposed and current
values at the original destination. A missing value is JSON null. If Cog
cannot safely read the destination, `current_available` is false. Inspect the
target before deciding whether another proposal is needed. To dismiss the
record, run `reject "$id" "$token"` with the token from this recovery review.
Dismissal leaves the target as observed. If the observed state changes, open
the record again. An indeterminate record occupies a proposal slot until
dismissed and cannot be applied again.

Settings candidates use a dedicated schema editor. The permitted fields cover
named profiles, model capabilities and limits, and profile role composition.
Instruction candidates support Markdown up to 64 KiB. Skills publish under the
workspace's `.agents/skills/<name>/SKILL.md`. Registered settings roles follow
their `agents.<name>.instructions` value when it is `<name>.md` or
`agents/<name>.md`. Other registered locations are refused. A new standalone
role uses `agents/<name>.md`; the operator can register it in settings for a
profile. Opening a new session uses the published sources. Saved sessions use
their existing pinned instruction binding.

The `runtime-proposals` test drives the public staging API, the operator CLI,
concurrent decisions, a competing Workbench Files save, registered role
changes, invalid frontmatter and symlink/hardlink refusal.

The `runtime-proposal-tools` test checks the agent-facing tool table and
admission. The GUI's `agent-proposals` integration test drives a local model
through the live session, inspects the candidate and approves it through the
controller connection. The workspace tool tests cover ordinary edits and
confined shell commands.
