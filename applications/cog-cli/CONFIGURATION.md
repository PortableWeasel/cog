# Effective configuration

Delivery J implements parsing and construction in private `src/options.c` and
`src/configuration.c`, independently of the H provider and K conversation loop.
The public options/constructor contract remains `include/cog_cli/cli.h`.

## Version 1 settings

A committed `settings.json` uses the [version 1 settings schema](../../docs/configuration/settings.schema.json).
Set `schema-version` to `1` when starting a versioned dotted draft. A provider
offers a shared model by declaring `providers.<provider>.models.<model>`.
Use `{}` as the value when the offering inherits all fields. Arrays such as
`profiles.<profile>.agents` accept JSON array text in the CLI.

At startup, `--profile ID` selects a named profile. Without an explicit
profile or endpoint, a real launch uses `defaults.profile` when configured.
An explicit `--model` names a local model offered by that profile's provider.
Otherwise a default-profile launch considers the included agents' model
preferences in order. An explicitly named profile uses its selected model.

The provider may override individual shared model fields. The request uses
the effective service ID and caps output at each known model ceiling.
Only a model that declares `single` or `parallel` advertises tools.
The system prompt is followed by each configured agent's Markdown body, in
profile order. Agent settings determine tool requests, and the host's policy
and durable-store requirement still apply. An unauthenticated endpoint omits
`credential-ref`. Relative CA, prompt and role files resolve from the
settings directory. Workspace and session store paths resolve from the launch
directory, with `~/` expanded from `HOME`.

For each version 1 setting, explicit CLI flags take precedence, followed by
the profile, the versioned defaults and existing host fallbacks. Saving a new
revision affects the next launch. A resumed session uses its checkpointed
instructions.

## Project launches

`cog project init --project PATH` creates or opens a metadata directory.
Register an existing folder with `cog project add --project PATH --folder ID --name LABEL --path DIRECTORY`.
Use `--global-project` in place of `--project PATH` for the global workspace.

`cog --headless --project PATH --folder ID --session S` starts in that folder.
`--resume S` opens its original durable store and rechecks its folder identity.
An explicit profile takes priority over the project's default. Both read global
committed settings. A supervisor that already admitted a folder can set
`COG_PROJECT_EXPECT_CWD` to its absolute canonical path in the child. The CLI
checks that ceiling as it resolves the folder. The [project workspace contract](../../docs/PROJECT-WORKSPACES.md)
describes folder defaults, global selection and explicit legacy paths.

## Agent proposals

In a project session launched with `COG_AGENT_PROPOSALS=1`, eligible local
agents can inspect the active configuration or propose a single change. Grant
`inspect_effective_settings` and `stage_proposal` by adding those names to
the selected agent definition's `tools` list. The model must support tool
calls, and these grants remain subject to runtime tool policy.

`inspect_effective_settings` returns the current model, provider, instruction
snapshot, active roles and skills, selected limits and tool permissions.
`stage_proposal` takes three strings. For `kind=setting`, `target` is an
allowlisted dotted key and `value` is its proposed settings text. Supported
keys cover profile selection and composition, limits, role descriptions and
model preferences, model modalities and tool-call capabilities. Credential
references, provider URLs, tool grants and instruction file paths are reserved
for the operator. For `kind=skill` or `role`, pass a logical name and the
complete Markdown. Cog validates the source with its instruction loader.
Staging returns an ID and leaves committed settings and instructions intact.

Review in the GUI conversation's **Proposals** dialog, or use the operator CLI
with the same settings directory, workspace directory and root session ID:

```sh
cog proposal --settings-dir "$settings" --workspace "$workspace" --session "$session" list
cog proposal --settings-dir "$settings" --workspace "$workspace" --session "$session" show "$id"
cog proposal --settings-dir "$settings" --workspace "$workspace" --session "$session" apply "$id" "$token"
```

Use the token printed by `show`. To discard a proposal use `reject` in place
of `apply`. Review shows the original and proposed values and marks a changed
base as stale. Approved settings affect subsequent configuration loads.
Workspace skills are published under `.agents/skills/<name>/SKILL.md`. A new
role file under `agents/<name>.md` needs a registered agent definition before
a profile can select it. Existing sessions retain their instruction checkpoints.

Proposal-enabled hosts require Linux shell confinement, an owner-only private
tmpfs directory in `COG_AGENT_SHELL_SCRATCH`, and separate workspace, settings,
and state locations. Keep scratch and control files outside the workspace,
including bind-mount aliases. For example, mount a dedicated tmpfs at
`/cog-scratch` with mode 0700, `nosuid` and `nodev`. A shell reads workspace
files and writes temporary build products in its `$TMPDIR`. Use `edit_file`
for ordinary workspace edits. Direct edits of project instructions and control
metadata are denied. Shell commands run without network or controller sockets.
Enable the same confinement for every untrusted session sharing these stores.

## Video generation

Select an OpenRouter profile whose exact model offering declares `video` in
`output-modalities`. Use the API root serving that model, including its regional
host when applicable. Start one generation in a new private job directory,
poll it to completion, then export the verified MP4. Each job directory contains
a regular Cog store with the session ID `video`. The session retains the prompt
and the generated media reference.

```sh
cog video start PROFILE ./first-clip 'A paper boat drifting down a stream'
cog video resume PROFILE ./first-clip
cog video export ./first-clip > first-clip.mp4
```

`start` prints the accepted provider job ID. `resume --once` is available as
`cog video resume PROFILE JOB_DIRECTORY --once` and prints `pending`,
`in_progress`, or the final asset ID. A resumed operation uses the same model
and configured HTTPS API root. It accepts the unsigned content URL for the
first result at that root and streams up to 32 MiB into the session store.
Stopping the polling process leaves the remote job running. Retry `resume`
after a timeout or interrupted download. If the provider did not return a job
ID after submission, the client records an uncertain outcome and declines to
resubmit. Export works offline from a completed directory.

## Legacy launch configuration

Execution limits resolve per field, from highest to lowest priority: explicit CLI flag, environment variable, legacy `--config` file, saved profile, selected model alias, provider, built-in default. CLI authority is exactly
`explicit_options`; parse-filled defaults have no authority. Programmatic callers set
the corresponding bit even for retries=0 or policy=ASK. Unknown bits, empty present
values, invalid enums, malformed numbers and overflowing numbers fail. Limits other
than retry count must be nonzero. Unsigned decimals accept digits only, with no sign,
whitespace, fractions or suffixes. uint32 fields are bounded by UINT32_MAX; byte limits
are bounded by SIZE_MAX and later constructor reservations.

REAL is the default. There is no default paid model: supply `--model ID`, `COG_MODEL`
or `models.default`. Missing model/credential/usable default store location returns
NOT_FOUND. Help explicitly identifies the model requirement. Endpoint name and URL
resolve independently. REAL defaults to `openrouter` at
`https://openrouter.ai/api/v1`. The `openai.chat-completions` endpoint selects
the compatible adapter. OpenRouter requires HTTPS; compatible connections
accept HTTP or HTTPS. Both require a nonempty ASCII hostname (or bracketed IPv6 literal),
an optional decimal port from 1 through 65535, and no user information, query,
fragment or backslash. Invalid/missing IPv6 brackets, empty hosts and malformed
ports fail before publication. Model identifiers must encode valid UTF-8 scalars:
overlong encodings, stray continuation bytes, truncated scalars, surrogates and
values above U+10FFFF fail. Filesystem paths retain native byte semantics. An explicit MOCK backend selects `mock` and `mock-model` defaults
only when those fields are absent. An explicitly mismatched endpoint is rejected.
No setup failure selects a different backend/model or disables durability.

| CLI | Environment | File key | Default |
|---|---|---|---|
| `--backend` / `--mock` | none | `client.backend` | `real` |
| `--model` | `COG_MODEL` | `models.default` | required for REAL |
| `--endpoint` | `COG_ENDPOINT` | `providers.selected` | `openrouter` / explicit MOCK `mock` |
| `--base-url` | `COG_BASE_URL` | `providers.openrouter.base-url` | `https://openrouter.ai/api/v1` |
| `--credential-ref` | `COG_CREDENTIAL_REF` | `providers.openrouter.credential-ref` | `env:OPENROUTER_API_KEY` |
| `--working-directory` | | Session creation | Workspace or launch directory |
| `--workspace` | `COG_WORKSPACE` | `workspace.root` | tools unavailable |
| `--tool-policy` | `COG_TOOL_POLICY` | `tools.policy` | `ask` |
| `--max-output-tokens` | `COG_MAX_OUTPUT_TOKENS` | `limits.max-output-tokens` | 4096 |
| `--max-tool-rounds` | `COG_MAX_TOOL_ROUNDS` | `limits.max-tool-rounds` | 8 |
| `--max-turn-ms` | `COG_MAX_TURN_MS` | `limits.max-turn-ms` | 120000 |
| `--max-tool-ms` | `COG_MAX_TOOL_MS` | `limits.max-tool-ms` | 30000 |
| `--max-tool-output-bytes` | `COG_MAX_TOOL_OUTPUT_BYTES` | `limits.max-tool-output-bytes` | 65536 |
| `--max-context-bytes` | `COG_MAX_CONTEXT_BYTES` | `limits.max-context-bytes` | 1048576 |
| `--max-retries` | `COG_MAX_RETRIES` | `limits.max-retries` | 1 additional attempt |
| `--max-retry-elapsed-ms` | `COG_MAX_RETRY_ELAPSED_MS` | `limits.max-retry-elapsed-ms` | 10000 |
| `--no-store` / `--store-mode` | `COG_STORE_MODE` | `store.mode` | REAL durable, MOCK disabled |
| `--store DIR` | `COG_STORE_DIR` | `store.directory` | mode-specific location |

`--store` sets both directory and DURABLE presence bits. Combining it with `--no-store`
is invalid in either order. Store mode and directory otherwise resolve independently.
`durable` and `disabled` are the only explicit store values; policy is `ask`, `deny`
or `allow`; backend is `real` or `mock`. No backend environment override exists.

REAL DURABLE resolves `$XDG_STATE_HOME/cog` when XDG_STATE_HOME is nonempty absolute,
otherwise `$HOME/.local/state/cog` when HOME is absolute. Root `/` is a valid absolute
base. No cwd default is used. K creates/opens the store, requires ownership and retains
its guard through tool destruction; IO or unresolved state never switches to no-store.
DISABLED is text-only even with ALLOW: the generation lacks the tool capability, and K
must omit tool definitions and deny unsolicited calls without STARTED/effects.

The file selected by `--config` uses a deliberately small bounded grammar:

```text
# Full-line comments and blank lines are accepted.
models.default = provider/model-id-selected-by-you
providers.openrouter.credential-ref = env:OPENROUTER_API_KEY
tools.policy = ask
limits.max-retries = 0
```

This example's model is a placeholder, not an available model recommendation. Replace
it with an explicit OpenRouter catalog ID selected for your use. Values are literal
text after the first `=`; surrounding space/tab/CR is trimmed. There are no quotes,
escapes, interpolation, sections, include files, inline comments or shell execution.
Unknown keys, duplicate keys, embedded NUL and malformed records fail. Raw API-key keys
are unsupported; only references are configured. A file is at most 64 KiB and each
line is at most 4095 bytes excluding newline. A missing explicitly selected file returns
IO. File syntactic/type errors are rejected even if a higher-priority source would
otherwise replace that value; higher-priority values never rescue a malformed file.

The default credential resolver supports `env:NAME` with a portable environment variable
identifier. A supplied host callback resolves references instead and never receives a
secret through argv. The constructor reserves 16 KiB including NUL for the resolved
credential, validates exact reported length, and rejects empty values/control characters.
Oversize secrets return LIMIT. No `pi`, `pass`, shell or credential-file process is
required or invoked. Secret memory and temporary file storage are cleared through a
volatile write on both successful teardown and every failed construction. Diagnostics
emit fixed labels only, with `[REDACTED]`; they exclude references, URLs, arbitrary argv,
model/prompt/path values and resolved secret bytes.

The private owner creates `cog_cli_configuration_new`, obtains copied effective options,
constructs its mock script if needed, and calls `cog_cli_configuration_bind` exactly once
with the appropriate static vtable and explicit provider limits. Bind performs no
provider/network dispatch. REAL borrows the supplied net context and binds the
adapter selected by the endpoint, using `cog_openrouter_config_t` or
`cog_chat_completions_config_t`. MOCK passes its script in `implementation_config`.
Endpoint/model/string/secret pointers are generation-owned. Generation IDs are supplied
by the application, nonzero and never reused while live. The owner publishes only after
all construction succeeds, retains the prior generation on failure, and frees a retired
generation only after its final provider disconnect. Cog adds no global registry/refcount.

K remains responsible for actual provider/store/loop construction and no-store execution
denials. Until that migration replaces the old application body, its REAL entry path
returns UNSUPPORTED and cannot reach the legacy mock dispatcher. J's isolated tests
claim source resolution and generation ownership, not a completed real conversation.

## Session actions (delivery L1)

The approved [L contract](../../docs/DESIGN.md#sessions-persistence-and-recovery) adds direct CLI/host
selectors outside J's precedence table. `session_action` defaults to NEW.
`--sessions`, `--resume ID`, `--fork ID` and `--recover ID` are mutually exclusive,
including repeated action flags. `--session ID` remains NEW-only. `--from-node N`
is FORK-only; decimal zero selects the active leaf and the full uint64 range is
accepted without signs, whitespace, overflow or truncation. `--fenced` is valid
only for RESUME/FORK/RECOVER and records an operator assertion, not verification.
`--usage` copies `show_usage` for the application to report available usage.
None of these inputs sets an explicit_options bit or comes from environment/file.
Unknown selector-like file keys are rejected; selector-like environment variables
are ignored. The source ID is copied into the immutable constructor arena.

RESUME/FORK/RECOVER require a source_session_id, and NEW/LIST forbid it. Source IDs
are 1..127 UTF-8 bytes with no ASCII controls, DEL, slash or backslash; `.`, `..`
and the store's `.cog-domain.lock` reserved identity are rejected. Malformed IDs
return INVALID_ARG and an overlong source ID returns LIMIT. LIST/RECOVER reject
all prompt/queue inputs, including an explicitly empty prompt; startup FORK
rejects queued input. Parse failures return ABORTED with exit2 and fixed redacted
error text. Missing RECOVER fencing is left false by parsing; configuration_new
returns DENIED, without an implicit assertion. RESUME/FORK accept the assertion
but do not require it until the application discovers unowned v1/v2 adoption.

All non-NEW actions resolve DEFAULT to DURABLE, including MOCK. A resolved
DISABLED mode returns INVALID_ARG. A non-NEW action still needs either an explicit
store directory or a usable absolute XDG/HOME default; it never chooses cwd or
a null store. J's existing store precedence and finite reservation limits apply.

LIST/RECOVER construct offline metadata configurations. Missing model/key,
credential access refusal, absent net context and an unavailable credential
reference resolver cannot prevent metadata construction: no credential callback
is invoked, no secret environment value is read, no net borrow is retained, and
configuration_bind returns INVALID_STATE while endpoint remains NULL. Optional
present model/endpoint/HTTPS/env-reference syntax and ordinary config types/limits
are still validated; empty/malformed values and unusable store locations fail.
Descriptions mark credentials as none and tools as disabled, regardless of ALLOW
or workspace configuration. Arbitrary non-env host credential references remain
unresolved in metadata mode. NEW and normal RESUME/FORK REAL modes retain J's
explicit-model, credential resolution and endpoint binding requirements.

L1 changes only parsing/private configuration and existing option/config tests.
L2/L3 own store enumeration, exact checkpoint restore/adoption, recovery guard
admission, actual fork/reconciliation operations and terminal output. No selector
validation grants execution or proves prior processes are dead.

L1 writer validation: existing targets `test_config`, `test_config_bounded`,
`test_cli_options`, `test_configuration` and `test_configuration_memory` pass
under strict GCC, strict Clang and a separate Clang ASan/UBSan build with leak
detection (15 executable passes). Session tests cover action exclusivity, direct
source ownership, max-length/UTF-8/reserved IDs, uint64 node bounds, empty prompt
conflicts, optional RESUME/FORK fencing, required recovery assertion, no callback
or net borrow/bind in metadata modes, durable defaults/disabled rejection,
malformed present metadata settings, location failures and unchanged normal REAL
credential requirements. No new test target, live request, public header, app
source or CMake change is needed for these assertions.

## Version 1 settings commands

The [settings version 1 guide](../../docs/configuration/README.md) describes
the typed `settings.json` format, the dotted commands for editing it, and
how to convert a saved configuration. Version 1 profiles use shared model IDs
offered by the selected provider. Version 1 execution settings inherit each
field from the explicit launch input, selected profile, shared defaults, and
host defaults, subject to the effective model’s limits. Credentials are
optional for a version 1 endpoint.

## Legacy offline settings commands

Run `cog config` for help. The installed `cog` and `cog-cli` entry points
accept the same arguments. The following commands can run before credentials,
a model or a conversation exist.

```sh
cog config set providers.lab.base-url https://inference.example/v1
cog config list providers
cog config list providers.lab
cog config set apis.chat.contract openrouter.chat-completions
cog config set apis.chat.revision 1
cog config list providers.lab.api
cog config set providers.lab.api chat
cog config changes
cog config commit
cog config get providers.lab.base-url
```

`get` reads one candidate value. `show [PATH]` prints candidate leaves.
`list [PATH]` enumerates schema fields or staged instance names, and a
reference field such as `providers.lab.api` lists its target names.
`delete PATH` stages removal of a leaf or subtree. `revert` drops the
editor's draft. Unknown fields fail at set time. Commit reports the field
that failed a required-field, reference, or supported-value check.

The default directory is `$XDG_CONFIG_HOME/cog`, falling back to
`$HOME/.config/cog`. Use `cog config --dir PATH --editor NAME COMMAND`
to choose a directory and an independent draft. Invocations share editor
`default` unless named. The committed file is `settings.conf`; its revision
header and dotted assignments are written together. The settings editor and
the legacy runtime `--config` input have distinct file schemas. Saving a
revision is an offline operation. Standalone and headless sessions resolve an explicitly selected committed profile at startup.

For a provider with a model catalog, `profiles.<name>.model` selects a local
alias from `providers.<provider>.models`; each alias stores its exact service
ID in `id`. Profiles on connections without a catalog retain the exact model-ID
form. `list profiles.<name>.model` enumerates the selected provider's aliases.

### Set execution limits on a saved connection

All eight `limits.*` keys in the table above are optional under a provider, a
provider-local model alias, or a profile. For example, after defining the
`lab` provider, its `coder` alias and a `review` profile:

```sh
cog config set providers.lab.limits.max-context-bytes 1048576
cog config set providers.lab.limits.max-output-tokens 4096
cog config set providers.lab.models.coder.limits.max-output-tokens 2048
cog config set profiles.review.limits.max-retries 0
cog config commit
```

A turn with `--profile review` and model alias `coder` inherits the provider's
byte reservation and requests up to 2048 output tokens with retries disabled.
An explicit `--model` selects the corresponding alias layer. A raw service ID
without a matching alias skips that layer. Delete a leaf and commit to inherit
the next value. Commit accepts unsigned decimal integers. On the current
platform the largest storable context reservation is `(SIZE_MAX - 65536) / 32`
bytes, and the largest tool-output reservation is `SIZE_MAX - 512` bytes.
Actual startup also requires memory for the selected runtime and its buffers.
Model context windows and output tokens are measured in tokens.
Cog allocates context and tool-result storage in bytes, independently.

Instruction-free resume resolves the selected launch configuration for the
next turn. Pinned resume restores the snapshot's context-byte, output-token
and tool-round ceilings and checks them against the new launch limits. Time,
tool-output and retry budgets come from the effective launch configuration.
Local and worker children inherit the admitted parent configuration subject
to their existing child caps and remaining deadline.

## Run a Chat Completions profile

To create the `local-vllm` profile used below, set `VLLM_MODEL` to the exact
model ID served by your endpoint and `VLLM_API_KEY` to its bearer credential.
Adjust the example base URL to match your server. Place the system prompt in
`local-vllm.md` in the Cog settings directory before starting a session.

```sh
cog config set apis.vllm.contract openai.chat-completions
cog config set apis.vllm.revision 1
cog config set providers.vllm.api vllm
cog config set providers.vllm.base-url http://127.0.0.1:8000/v1
cog config set providers.vllm.credential-ref env:VLLM_API_KEY
cog config set profiles.local-vllm.provider vllm
cog config set profiles.local-vllm.model "${VLLM_MODEL:?Set VLLM_MODEL to the served model ID}"
cog config set prompts.local-rules.file local-vllm.md
cog config set profiles.local-vllm.system-prompt local-rules
cog config commit
```

Export `VLLM_API_KEY` in the environment that starts Cog. The same committed
profile works for a standalone turn or a headless coordinator.

```sh
cog --profile local-vllm --session design --prompt "Summarize this design"
cog --profile local-vllm --resume design --prompt "Continue from the last turn"
```

Set the environment variable named by the profile's credential reference in
the launching environment. The CLI resolves the committed model alias, API
contract, URL, CA bundle and credential reference as a unit. It uses the
offering's parallel-tool-call override or shared default for Chat Completions
requests with tools. `--model ID` on the same invocation selects another
model on that connection. A catalog alias uses its own settings; an exact
service ID passes through. Legacy raw model IDs work for connections without a catalog.
A profile's optional `system-prompt` names a committed prompt record. The
terminal reads that source from the settings directory on creation and pins
its instructions to the durable session. Resume uses the recorded text and
requires a compatible connection, model and template. To add an initial
context to an existing instruction-free session, use
`--resume ID --adopt-legacy --fenced` with a pinned profile.

A different compatible profile may resume an instruction-free session. The CLI
renders its existing messages and tool results for the new destination at the
next turn. An incompatible required continuation fails preflight.
For direct OpenAI usage, `--endpoint openai.chat-completions --model ID`
defaults to `https://api.openai.com/v1` and `env:OPENAI_API_KEY`. Custom
bearer-authenticated endpoints can supply `--base-url` and `--credential-ref`.

## Reply space and request limits

For both Chat Completions protocols, Cog budgets each outbound request after
rendering the instructions, history, latest input, tool declarations, calls,
results and provider-specific continuation data. If the resolved offering has
a combined `context-window-tokens`, Cog reduces the output cap to the space
left after input. Fewer than one available reply token produces a local limit
error before transmission. An unknown window leaves the resolved output cap
in effect. Use the serving model's actual combined window when configuring an
offering. This applies on subsequent tool rounds, child turns and resumed
sessions as well as the first prompt.

The CLI estimates conservatively from the full escaped UTF-8 request and
message framing. Tool descriptions and long non-ASCII inputs can consume a
substantial share of a small window. The estimate may refuse an input the
server could fit. A server's hidden template can also use more tokens than
estimated. Use `--usage` to print the input estimate, reserved output and
body size for each completed request. The separate reported usage line gives
the provider’s actual counts when available.

Byte limits still apply independently. With the default `max-context-bytes`
of 1 MiB, the CLI's serialized request buffer holds 4 MiB including the local
terminating byte. Operators can also set `COG_MAX_REQUEST_BYTES` to a positive decimal HTTP
body ceiling, for example `4194304` for a 4 MiB relay. This independent limit
counts the serialized entity and excludes headers and the terminating byte.
An unset value leaves the other byte limits in effect. A malformed value
prevents a real-provider launch. Workers inherit the resolved ceiling.
When an older complete exchange leaves too little room for the requested reply,
Cog asks the same model to summarize up to four old exchanges at a time. The
summary call has no tools, uses its own checked request budget and accepts at
most 256 output tokens and 2048 bytes. A summary is stored as assistant
conversation data with a source range. Cog keeps instructions, pending work
and the latest exchange verbatim. Each new fold incorporates the previous
summary and the next complete exchanges. It saves the checkpoint before
issuing the next user completion. Up to 512 additional bytes of exact recent
tool artifact handles and result node IDs are carried with the summary. The
older result nodes in its covered range retain their tool call IDs, statuses
and handles. A completed call is eligible once its exchange closes. Cog keeps
a child's question verbatim unless its own exchange contains a successful,
matching reply. A child progress message without a matching reply also stays
verbatim. Many such notifications can eventually fill the model window. The
original messages remain available in
session history. A fork can use only summaries on its own ancestry.

If a protected input is too large, shorten the input or choose a larger model.
If the summary provider fails, the socket conversation records an incomplete
turn that can be continued or forked. A complete structured HTTP 400 or 422
response with error code `context_length_exceeded` can trigger one rebuilt
completion after a fold, provided no output or tool effect was accepted.
A network disconnect never authorizes a context rebuild.

## Delegate from the standalone terminal

```sh
cog --profile openrouter-deepseek --workspace "$PWD" --interactive
```

A REAL standalone session started or resumed with `--profile`, a workspace,
a durable store, and background jobs disabled can offer the model the
`delegate` tool. The parent can request a local child with
`{"tasks":[{"task":"Reply with a frank, one-line greeting."}]}`.
The child uses the same provider and model, and returns its result to the parent.
Standalone sessions omit the per-task `profile` field. Headless sessions can
advertise that field because the coordinator resolves named child profiles.
It cannot delegate again or use workspace tools that require approval in the
parent. With the default `ask` policy, use `allow` or `deny` at the terminal's
approval prompt. A saved agent or pinned context can further restrict the tools.

When a child reply exceeds the inline limit, the standalone parent receives the
child's session ID and can call `read_child_result`. The tool returns up to
4 KiB at a time. To continue, pass the returned `next_offset` as a string until
the tool reports `next_offset=end`. You can resume the parent and ask it to
retrieve the reply in plain language. The tool can only read children named by
saved delegation results in the active parent branch.

## Launch a saved agent

```sh
cog --agent reviewer --workspace /path/to/project --tool-policy allow --session review --prompt "Review the changes"
cog --agent reviewer --workspace /path/to/project --tool-policy allow --resume review --prompt "Continue the review"
```

`agents.reviewer.instructions` points to a `cog-agent: 1` definition relative
to the settings directory. Its agent name and filename stem are `reviewer`.
Set `agents.reviewer.preferred-profiles` to ordered, space-separated profile
names. The first name supplies the profile unless the command selects one with
`--profile`. A role without preferences uses `profiles.selected`.

The definition's tool names restrict the workspace tools under the selected
host policy. The CLI refuses a role whose required tools the host did not
grant. The durable snapshot preserves the role, its instructions and effective
grants. Compatible resume restores those values and rechecks workspace scopes
before new effects.


## Headless sessions and child workers

`cog --headless` accepts the same committed `--profile` and `--agent`
selection as standalone chat. Headless launch defaults to the current directory,
a durable store at `WORKSPACE/.cog-store`, a UI socket at `WORKSPACE/.cog.sock`,
and a worker socket at `WORKSPACE/.cog-worker.sock` when workers are enabled.
The workspace and store follow the ordinary launch precedence, highest first:
command-line flags, environment, the file passed to `--config`, and defaults.
The store default follows the effective workspace even when `--workspace`
points elsewhere. Explicit socket paths take precedence independently. From
the workspace use `cog --attach` or `cog --watch`; from elsewhere pass the
UI path as their argument. A pinned
headless session supports creation and compatible resume. Select the same agent
when resuming. Its saved instruction text survives edits or removal of the
original prompt and agent files. The coordinator owns the pinned root locally.
On pinned resume an explicitly named committed profile can select a new model
on the saved provider connection and prompt template. The selected model must
satisfy the saved role's model constraint. The profile can lower the saved
ceilings. Cog keeps the saved instructions and tool grants, and binds the new
selection to the branch before its next dispatch. An incomplete assistant leaf
still requires explicit continuation. Raw model overrides require the original
pinned model. Start a new session to use a different provider connection.
The explicit legacy adoption command above runs in standalone mode.

A delegate task accepts an optional `profile` name. Omitting it copies the
parent's effective connection, model and credential, including launch overrides.
Naming it resolves the committed profile and credential at group admission.
At parent launch, `--model` overrides the saved model and explicit limit flags
override the saved limits. Select the endpoint, URL and credential reference
together through the profile, or supply connection flags without `--profile`.
Draft settings do not participate. A profile can select a different service,
trust bundle, model, parallel tool setting, budget or system prompt. The child
keeps the parent's workspace, restricted instructions and tool ceilings. Its
budgets are capped by the parent, the selected profile and remaining time.
An unknown profile refuses the whole group before any child starts. Native
workers receive the resolved configuration over authenticated IPC. A child can use
only tools admitted by its snapshot and the coordinator's child policy.
A named parent agent that should delegate must grant `delegate` in its tool
list. For a read-only child, include `read_file` in the parent's grants and
pass `--child-tools read`. The default child workspace tool set is empty.
Children run noninteractively, so an effective `ask` policy denies the tool
call. `--children` limits admitted child attempts and `--child-requests`
optionally sets an aggregate provider request budget. With the option omitted or
zero, each child uses its own round, retry and time limits. A positive value
reserves the group's worst-case provider requests before launch, using each
task's selected limits. Starting a group commits its reservation for the
lifetime of the coordinator.
## Headless coordinator, controller and watcher

In terminal A, start an offline UI-only coordinator:

```bash
./build/applications/cog-cli/cog-cli --headless --backend mock \
  --store "$PWD/build/headless-store" --session headless-demo \
  --socket "$PWD/build/ui.sock" --prompt initial
```

In terminals B and C respectively:

```bash
./build/applications/cog-cli/cog-cli --attach "$PWD/build/ui.sock"
./build/applications/cog-cli/cog-cli --watch "$PWD/build/ui.sock"
```

The controller sends explicit input; watchers are read-only. `/quit` detaches
the controller and leaves the coordinator alive. Stop the coordinator with
SIGINT/SIGTERM in terminal A, or type `/shutdown` in the controller. In an
attached client use `/allow NONCE` or `/deny NONCE` for the currently displayed
policy prompt; standalone interactive prompts instead accept `allow`/`deny`.
Reconnect retains client state while its lease
permits; GAP requests an atomic replacement, never tool replay. Keep Unix socket
paths short. NEW refuses an existing identity; explicitly use `--resume ID` to
restart one.
## Standalone background jobs

Use `--job-timeout-ms N` with a REAL durable session and an explicit
`--workspace`. Zero disables launches and overrides an inherited timeout.
`--max-jobs` reserves 1–64 retained records and defaults to 8.
`--job-output-bytes` bounds each record's output and defaults to 4096.
The equivalent environment variables are `COG_JOB_TIMEOUT_MS`,
`COG_MAX_JOBS`, and `COG_JOB_OUTPUT_BYTES`. The legacy `--config` keys are
`jobs.timeout-ms`, `jobs.max-retained`, and `jobs.output-bytes`.

The terminal prints the job token after its launch receipt is committed.
Use `/job-status TOKEN` to read its committed state and
`/job-cancel TOKEN` to request cancellation. A later status can confirm
termination. The same-session terminal can accept more prompts while the
job runs. Single-prompt exit, interactive EOF, and `/quit` drain the
owned job before releasing the session.

To control jobs in a headless session, give the server the same job settings
and attach with `--job-control`.

```sh
cog --headless --socket /path/to/cog.sock --store /path/to/store \
    --workspace /path/to/project --model MODEL --job-timeout-ms 30000
cog --attach --socket /path/to/cog.sock --job-control
```

The attached controller uses the same `/job-status` and `/job-cancel`
commands. For an ASK launch, run `/job-approval NONCE` to read the exact
arguments, then use `/allow NONCE` or `/deny NONCE`. The argument display
does not grant approval. A disconnected controller can reconnect during its
lease grace period. If the lease is retired, the client reports uncertainty
for pending changes and accepts fresh commands after rediscovery.
Attached EOF and `/quit` detach the client while the headless server continues
supervising the job. Use `/shutdown` to drain the server. Ordinary attach and
watch connections use the shared conversation view.

Run `cog --recover ID --fenced` after fencing prior writers and helpers.
`/jobs` lists the durable job records. Use
`/job-reconcile TOKEN OUTCOME EVIDENCE` to record a verified `succeeded`,
`failed`, or `cancelled` outcome. Use `acknowledged` to close an unknown
outcome while retaining that uncertainty. Recovery preserves an existing
launch receipt.

### Discover service model IDs

Run `cog config models discover lab` to query the committed connection named
`lab`. OpenAI-compatible and OpenRouter Chat Completions connections use
GET on the base URL plus `/models`, with the bearer token resolved from the
connection's `env:` credential reference. Each output line is an exact service
model ID. The command reads up to 2 MiB and exits with an error on authentication,
transport, capacity or response-format failures.

To use an ID, run `cog config set providers.lab.models.coder.id SERVICE_ID`,
select the alias with `cog config set profiles.dev.model coder` for a profile
using lab, then run `cog config commit`. Discovery leaves drafts and committed
aliases intact. Ordinary `config list` works offline.

### Inspect a profile's limits

`cog config limits` resolves the default committed profile and prints one JSON
object. Select another committed profile or offered model with `--profile` and
`--model`. For example:

```sh
cog config limits --profile lab --model coder --max-output-tokens 2048
cog config --dir ./settings limits --profile lab --offline
```

The top-level fields include the schema `version` (1), `profile`, `provider`,
local `model`, exact `service_id` and configured `tool_calls` capability (null
if unspecified). By default this command performs one
catalog GET using the selected connection and looks up that exact service ID.
It reads vLLM's `max_model_len` and compatible `context_length` as total context
tokens. A distinct generation ceiling requires `max_output_tokens` or
`top_provider.max_completion_tokens`. If multiple advertised fields describe
the same capacity, the report takes the smaller value. Ordinary conversation
launches and sends do not query this catalog.

`discovery.status` is `live`, `offline`, `not-found`, `denied`, `timeout`,
`unsupported`, `malformed`, `limit` or `unavailable`. A live observation carries
`freshness: "live"` and Unix seconds in `observed_at`. Other statuses carry
`freshness: "unknown"` and null metadata. The CLI has no catalog cache. A consumer
retaining an older observation can label it stale using its original timestamp.
Offline mode skips network and credential resolution. Missing or invalid
settings and malformed invocation limits return a nonzero exit status.

Each member of `limits` names its `unit` and reports:

- `requested` and `requested_source` identify the selected policy before capability
  constraints. Capability-only rows have no request.
- `runtime` gives the local launch budget. `effective` intersects it with known
  serving and route constraints. `source` identifies the limiting input.
- `inputs` maps the numeric contributions from built-in, CLI config, environment,
  saved defaults, model, provider, offering, profile, invocation, served model,
  runtime, host and relay. Unknown entries are null. Zero retries is a known value.

`context-window-tokens` and `model-output-ceiling-tokens` are independent.
`max-output-tokens` measures the requested output budget, which also has to fit
inside the total window. An advertised window alone leaves the separate serving
output ceiling unknown. A profile inspection has no prompt, history or tool
schema to measure, so its output budget is an upper bound before prompt budgeting.

All eight execution flags in the configuration table and numeric settings from
an explicit `--config PATH` use launch precedence. The serialized request
and tool argument byte ceilings exclude the trailing NUL. The provider frame
row measures bytes in one assembled frame, including SSE separators. The
saved root transport request row includes method, URL and headers. Connection
timeout covers DNS, TCP and TLS. Response stall timeout measures inactivity
after the response has started. A tool or retry interval can consume at most
the remaining turn time. A relay's HTTP timeout applies separately to each call.

A positive decimal `COG_MAX_REQUEST_BYTES` identifies the process-wide HTTP
body ceiling. Operators can supply known external limits for this specific
route using `--relay-max-request-bytes BYTES` and `--relay-timeout-ms MS`.
Those flags describe the external relay to the reporting command. Absent
external limits remain unknown.

### Browser and subprocess attach

Invoke `cog --attach SOCKET --attach-json` with pipes. Each nonempty stdin
line is one UTF-8 JSON object, limited to 65,535 encoded bytes before the
newline. Supported commands are:

```jsonl
{"type":"submit","text":"/shutdown is literal text here.\nSecond line."}
{"type":"cancel"}
{"type":"continue","node":"3","text":"Continue from this interrupted leaf."}
```

Text must be nonempty and cannot contain NUL. Node IDs are positive decimal
strings. Unknown commands, extra fields and invalid text receive an error.
If the provider reaches its output token limit, the socket session stays open.
Use the committed incomplete assistant node ID with `continue` to start the
next turn from its safe parent.

Use `--watch SOCKET --attach-json` for an observer. It rejects commands.
A typed attach requires the controller lease. When another controller holds
it, the process exits with a denial before issuing a replacement. An explicit
watch can still read the live view.
Keep stdin open to remain attached. Closing it detaches and leaves the session
running. Use the existing session endpoint and controller ownership rules.

The client flushes each output record as one JSON line. A `replacement`
record supersedes the previous live view. It carries the session, generation,
sequence and `items` in display order. Each item is
`[node-id, role, status, text]`; node IDs, generations and sequences are
decimal strings. A `command-result` carries the decimal-string `input`
serial (starting at 1 for the first nonempty line) and a numeric Cog result.
Zero acknowledges admission. A subsequent replacement shows execution.
If a process disappears before its receipt arrives, treat that result as
unknown. Reattach for a fresh view before accepting new explicit input.

A started foreground tool appears as an incomplete tool item with node ID
`"0"` before its result commits. The row begins empty. The row shows the latest workspace tool output
up to 2,048 bytes or the configured capture limit, whichever is smaller. Each `agents` row identifies
the child by agent ID, execution epoch and session ID (indices 0, 1 and 4).
While the child runs, its status text (index 7) can show `Assistant: ` or
`Tool: ` followed by the latest visible output. The whole status fits within
1,023 UTF-8 bytes. A child waiting for a parent reply shows its waiting
status. Consume each replacement as the current snapshot. A terminal row
carries its result separately at index 8.

A live `replacement` includes a `diagnostics` object keyed by decimal node
ID. Entries contain a bounded, typed outcome, Cog result code, known provider
category and HTTP status, retry-after milliseconds and retry evidence. The
pre-send `budget` distinguishes the wire estimate from a matching model
tokenizer. `usage` contains separately reported provider counts. Null denotes
unavailable data. `compaction` identifies the exact summary used on a request;
node and summary IDs are decimal strings. Raw HTTP data and error messages
never enter this record. A restored dispatch marker may identify an uncertain
input node that needs explicit continuation. The receiver never resends it.
Older nodes can have no diagnostic. A false `diagnostics_complete` means this
view could not carry all available evidence. The public store accessor
`cog_snapshot_turn_diagnostic` remains available on the saved branch.

The enhanced client requests these fields using an initial discovery cursor
that older coordinators treat as stale. A coordinator sends enhanced replay
frames only to clients that advertised this capability. Original display
tuples and immutable replay cursors retain their previous shape.


## Inspect retained tool output

Large foreground command, read and search results retain the call identity,
status, possible effects and exit code. Their model-facing head and tail share
at most 4,096 bytes, further bounded by the configured tool output limit, the
logical context size, the known token window and the number of sibling calls.
The final compiled request still undergoes normal token and body admission.
The result records the output's byte count, retained byte count and whether
the artifact is complete. After a custom tool truncates its own output, the
count is a lower bound. Where storage is unavailable, the preview says why.

For example, read 128 bytes at offset 4096 of the artifact named in a tool
result from the session `review`:

```sh
cog tool-output .cog-store review tool-7-0 4096 128
```

Omit both numbers to read all retained bytes. Output is binary-safe; redirect
it to a file for inspection if appropriate. A child result belongs to the
child's session ID in its root's selected store. Artifact names can repeat in
different sessions. The file backend retains at most 4 MiB per result (the
prefix), 16 MiB/256 files per session and 64 MiB/1,024 files per store. Even
past the individual cap, workspace previews show the actual final bytes.
Full stores keep existing results and identify newly unavailable output in the
transcript. Removing an artifact makes subsequent reads return not-found.

Attach replacements also carry `compaction` for the most recent observed fold.
It is null before a fold is observed. Its `state` is `running`, `completed` or
`failed`. The object includes the numeric Cog result, attempt, summary ID,
first and last covered node IDs and cumulative message count. IDs and attempt
are decimal strings. Unavailable IDs are null. The assistant's durable
`diagnostics[node].compaction_event` records a fold for that turn, while
`diagnostics[node].compaction` identifies the summary used in its model request.

## Workspace skills

A saved session with a pinned prompt discovers portable skill packages at
`.agents/skills/<name>/SKILL.md` in its workspace root. The first model request
includes skill names and descriptions. Models can call `activate_skill` with
the catalog's exact name to load the body, then `read_skill_resource` with
the active skill and a package-relative path. The committed instruction
snapshot records the activated skill and loaded resources.

The [starter roles](../../docs/configuration/starter/README.md) provide four
skills and example profiles for local and hosted sessions.

### Model input and output types

Version 1 models and provider offerings accept independent `input-modalities` and
`output-modalities` arrays containing `text`, `image`, `audio` or `video`.
For example, an offering that accepts images and answers with text can set
`input-modalities` to `["text","image"]` and `output-modalities` to `["text"]`.
Each offering field replaces the corresponding shared model field. Omission
inherits the shared field. An empty array explicitly declares no types in that
direction. Running `cog config limits --profile NAME` shows the configured
lists and the exact service model's discovered lists under `discovery`. A null
list means that source supplied no declaration. Discovery leaves settings
unchanged; individual provider operations check the required format and codec.

### Files in an interactive conversation

Start `cog --mock --interactive --store ./sessions --session demo` to try a
complete turn locally. Inside the session, enter the following commands with
a path to an existing PNG.

```text
/attach image/png ./picture.png
/output audio
Describe the picture.
/history
```

Each `/attach MIME PATH` copies one file into the session. Paths can contain
spaces. Attachments keep their order, followed by the text you enter. Use
`/send` for a turn consisting entirely of attachments. `/output` selects one
of `text`, `image`, `audio`, or `video` for the next submission.
`/clear-media` clears the pending selection and attachments. Each media item
in history shows its MIME type, byte count, and ID. Use
`/save-media ID ./new-file.wav` to export its original bytes to a new file.
Resume with `cog --mock --interactive --store ./sessions --resume demo` to
export a saved attachment after the original has been moved or deleted.
With `--no-store`, media is available for the lifetime of the session.

| Operation | Accepted files | Generated media |
| --- | --- | --- |
| Offline mock chat | PNG, JPEG, WebP, WAV, MP3, MP4, WebM | PNG, WAV, WebM |
| OpenRouter chat | PNG, JPEG, WebP, WAV, MP3, MP4, WebM | Inline images or streamed audio saved as WAV |
| Standard Chat Completions | User-supplied PNG, JPEG, WebP, WAV, MP3 | Text replies |
| OpenRouter video generation | Text prompt | MP4 via a resumable job |

For a remote model, configure its available inputs and outputs on the
selected offering. Check `cog config limits --profile NAME` when choosing
a model. The adapter also checks its own formats, the request budget and the
history to be replayed. For example, an image-input model with text output
can describe a photo. A model selected for audio output must explicitly
support audio generation. Chat file uploads have a 32 MiB storage ceiling
per asset. The provider's request-body and context budgets can impose a
smaller limit, especially for base64-encoded video.
