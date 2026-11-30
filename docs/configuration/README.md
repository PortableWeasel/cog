# Cog settings version 1

Define a model once. Declare where it is available by placing its local ID under each provider that serves it. The same child holds any differences for that endpoint. A profile selects one available pair, its system prompt and the agents to include. Adding an endpoint, changing a model default, and selecting a different profile are independent edits.

The [schema](settings.schema.json) describes the logical, committed settings tree. The [example](settings.example.json) is a complete instance with two endpoints serving the same model. JSON Schema Draft 2020-12 supplies field descriptions, scalar types, enumerations, required children and reusable record definitions. An editor can use this vocabulary for help and completion. Dotted commands or a settings file can represent the same tree if they preserve its types, ordered lists and empty objects. [JSON Schema specification](https://json-schema.org/draft/2020-12)

## A complete OpenAI configuration

![The review profile selects the review system prompt and two agents. Their Markdown bodies follow the prompt in profile order.](configuration-layers.svg)

The sample includes the settings tree, a system prompt and two agent files referenced by the review profile. Paths under `prompts` and `agents` resolve from the directory containing `settings.json`. [OpenAI settings](openai/settings.json) · [System prompt](openai/prompts/review.md) · [Reviewer agent](openai/agents/reviewer.md) · [Planner agent](openai/agents/planner.md)

The shared `mini` model uses the `gpt-5.4-mini` alias. The OpenAI offering overrides just the service ID to pin `gpt-5.4-mini-2026-03-17`. It inherits a 400,000-token context window, a 128,000-token output ceiling and parallel function calling. OpenAI also documents a 272,000-token input ceiling, which the settings schema has no separate field for. [Model specifications](https://developers.openai.com/api/docs/models/gpt-5.4-mini.md) · [Function calling](https://developers.openai.com/api/docs/guides/function-calling#parallel-function-calling)

The default profile, `review`, selects the OpenAI connection, the `review` system prompt and the ordered agent list `["reviewer", "planner"]`. Its request starts with the system prompt, then the reviewer body, then the planner body. The reviewer prefers `mini`. The planner prefers `standard` (OpenAI’s `gpt-5.4`), then `mini`. Both use the profile’s execution limits. [GPT-5.4 model specifications](https://developers.openai.com/api/docs/models/gpt-5.4.md)

The profile’s 4,096-token request budget overrides the sample’s 8,192-token default. The connection resolves `env:OPENAI_API_KEY` for bearer authentication and sends requests to `https://api.openai.com/v1/chat/completions`. The sample uses the system trust store. These files illustrate the version 1 settings format. [Chat Completions API](https://developers.openai.com/api/reference/resources/chat/subresources/completions/methods/create)

## What each instance means

| Path | Meaning |
| --- | --- |
| `models.<m>` | A model instance defines the usual service ID and known behavioural attributes of model `m`. |
| `providers.<p>` | A provider instance describes how to connect to endpoint `p`. Its protocol selects the adapter. Distinct connections using the same protocol may have different addresses, credentials and catalogs. |
| `providers.<p>.models.<m>` | Provider `p` offers model `m`. Its child accepts the same fields as a model definition. Each field is optional here. |
| `profiles.<id>` | A profile selects a provider and a model on that provider. It can also name a system prompt, list the agent IDs to inject in order and set execution budgets. |
| `prompts.<id>` | A prompt identifies a reusable instruction file. |
| `agents.<id>` | Each key names one selectable agent. Its record describes the role, locates its Markdown file and can list preferred local model IDs. |
| `defaults` | Shared launch choices and budgets. A default profile selects an entire provider/model pair. |
| `schema-version` | Names the settings vocabulary. Version 1 allows an empty catalog, so an operator can commit a provider before discovering its models. |

Collection keys supply local identity. For example, `coder` is a local model ID and `example/coder.v2` is a service ID. The latter is a scalar value, so its slash and dot never become path separators. A local ID is case-sensitive, starts with a lowercase ASCII letter and may continue with lowercase letters, digits, underscores and hyphens. Names are scoped to their collection. `defaults.profile` keeps selection outside the collections, so `profiles.selected` can be an ordinary profile.

## Availability and overrides

For a pair `(p, m)`, require both `models[m]` and `providers[p].models[m]`. Start with the shared model. Replace each field present in the provider child, including an explicit `tool-calls` value of `none`. Deleting an override restores inheritance. An empty child still declares an offering. Deleting the child withdraws the offering. A dotted-path editor must therefore support creating an empty offering and preserve it when the final override is removed.

To list providers for a model, return the provider IDs whose `models` map contains that ID. To list models for a provider, return the keys of its map. A shared model may have zero providers. Discovery can suggest service IDs, but an operator's committed offering is what makes a model selectable.

The example resolves as follows. Each endpoint inherits the context window. Only the lab endpoint changes the served name, output ceiling and tool behaviour.

| Effective value for `coder` | `gateway` | `lab` |
| --- | --- | --- |
| Service ID | `example/coder.v2` | `coder-q4` |
| Context window | 32,768 tokens | 32,768 tokens |
| Model output ceiling | 4,096 tokens | 2,048 tokens |
| Tool calls in one response | Parallel calls supported | At most one call |
| Output budget after applying the shared 3,072-token request budget | 3,072 tokens | 2,048 tokens |

A missing token ceiling means unknown. A missing tool capability leaves tool calls unadvertised. `none`, `single` and `parallel` capture the three known tool behaviours in one field. Tool permission remains a separate decision made from the host policy and agent grants.

## Agent files and model selection

An agent is a named role with one Markdown instruction file. Register one entry in `agents` for each role. The map key supplies the name, `description` describes the role, and `instructions` locates its file. The optional `tools` list requests workspace tools subject to the host’s policy.

The active profile owns instruction composition. Read its optional `system-prompt` first, then append the Markdown body of each ID in `profiles.<id>.agents`, in array order. Each source contributes a separate instruction fragment. Both explicit and default profile selection follow this rule. Omitting `agents` or setting it to `[]` includes no agent bodies. A profile can also include agents without a base prompt. Catalog entries outside the profile list contribute nothing. An unknown agent ID fails reference validation at commit. An unreadable selected file fails preparation of the whole request.

An agent file can travel with its own metadata. For example, the planner file begins with this YAML front matter and continues with ordinary Markdown.

```markdown
---
name: planner
description: Plan a change and identify the checks that would verify it.
preferred-models:
  - standard
  - mini
---
Use the supplied requirements to outline the smallest change that meets them.
```

The settings record is authoritative for Cog. Removing the entire header leaves the same role, tool policy and model choice. At load time, a leading line of `---` opens the metadata block and the next line of `---` closes it. An unterminated block is a source error. Cog passes only the body to the prompt composer. A stale header or another tool’s metadata keys cannot change routing or grants. When sharing a file, copy the settings key, description and ordered `preferred-models` list into its header. A consumer of the standalone file needs a catalog that recognizes those model IDs.

Use an array even for one preference, such as `["mini"]`. Each ID must exist in `models`. Omission expresses no preference. The launch choices below determine the model before the first request.

| Launch choice | Provider and model |
| --- | --- |
| Explicit profile | Use its provider and model. An explicit model override must be offered by that provider. |
| Default profile with an explicit model override | Use the named model on the default profile’s provider. An unavailable explicit choice is an error. |
| Default profile with included agents | Visit agents in profile order and each agent’s preferred models in order. Use the first model offered by the profile’s provider. If none match, use the profile’s model. |
| Default profile with no agents | Use its provider and model. |

A launch needs an explicit or default profile to identify the endpoint. A preference cannot select a different connection or trigger a retry after a request failure. For example, both `gateway` and `lab` offer `coder` in the two-provider sample. The default profile selects `gateway`; explicitly selecting `local-review` selects `lab`. Each uses its own offering for the same local model ID.

In the OpenAI sample, the default review profile considers the reviewer first and selects `mini`. Reversing its agent list puts the planner’s instructions first after the system prompt and makes `standard` the first eligible preference. An explicit profile still includes both bodies in the configured order while retaining its explicitly selected provider/model pair. Removing the shared `models.standard` definition while the planner still references it fails commit at `agents.planner.preferred-models`.

## Execution budgets

A profile can cap time, retries, bytes or requested output. Resolve each budget from the explicit launch value, profile, defaults and host default, in that order. Then bound requested output by the effective model's known output ceiling and available context tokens when known. A budget of zero retries is an explicit choice. A byte reservation and a model's token window have different units. Recording them separately avoids an implicit conversion.

## Validation boundary

1. **Read the candidate.** Reject duplicate object keys during parsing, before a parser can discard one value. Validate native scalar types, allowed children, enums and the required fields using the schema. A quoted token count, an extra `model-id` inside an offering, and a misspelled attribute all fail here. The only required root field is `schema-version`.
2. **Check relationships at commit.** Each offering key must exist in `models`. Each profile must name an existing provider and one of its offerings. System prompt, included agent and default-profile references must resolve. Each agent preference must name a shared model, including models currently offered by zero providers. Check each base model and each effective offered model. Where both token ceilings are known, the output ceiling must fit in the context window. Resolve the whole candidate so related records can be added, renamed or removed together.
3. **Check endpoint and path semantics offline.** Parse an absolute base URL with a host, valid port if given, and no user information, query or fragment. The OpenRouter protocol requires HTTPS. Prompt and agent paths must stay relative to the settings directory. Resolve relative CA bundle paths against that directory, and relative workspace or store paths against the launch directory. File access, credential lookup and endpoint reachability belong to the consuming operation. A schema validator can treat URI format as an annotation, so commit must perform the URL checks itself.
4. **Publish atomically.** A failed check identifies the offending dotted path and leaves the running generation usable. For example, withdrawing `providers.lab.models.coder` while keeping `local-review` fails at `profiles.local-review.model`. Retargeting that profile in the same candidate permits withdrawal. A successful commit supplies the next eligible launch or turn with a coherent revision. In-flight work retains its resolved configuration. [Configuration and reload](../DESIGN.md#configuration-and-reload)

## Edit and apply version 1 settings

Place the typed document at `settings.json` in the settings directory
(`$XDG_CONFIG_HOME/cog` or `$HOME/.config/cog` for the CLI). Install prompt
and agent files alongside it at their configured relative paths. A blank store
can start with just `{"schema-version": 1}`, or stage the version as the first
dotted edit with `cog config set schema-version 1`. Keep numeric values as JSON
numbers in the file. Dotted editors accept decimal text for integers, JSON
string arrays for lists, and `{}` for an offered model with no overrides.

```sh
cog config set schema-version 1
cog config set models.coder.service-id example/coder.v2
cog config set providers.lab.protocol openai.chat-completions
cog config set providers.lab.base-url http://127.0.0.1:8000/v1
cog config set providers.lab.models.coder '{}'
cog config set profiles.dev.provider lab
cog config set profiles.dev.model coder
cog config set defaults.profile dev
cog config changes
cog config commit
```

A successful commit replaces `settings.json` atomically. Editor drafts are
private to their editor name and stay available after failed validation. Revert
a stale draft to use the newest committed settings, then stage it again. Use the
editor workflow when other processes share the directory.

Model choices, credentials and provider parameters resolve before the first
request. An omitted credential reference permits an unauthenticated endpoint.
The tool-call capability controls whether the model receives tools and whether
one response may include multiple calls. The runtime grants workspace tools only
within host policy and the chosen agents’ settings. Text-only sessions can run
with disabled persistence. Executing tools still requires durable admission.

Cog limits a dotted value to 4,095 bytes, a settings ID to 64 bytes and a
resolved profile to 16 agents. Execution values also fit the consuming runtime
types and resource limits. Prompt and agent files must use paths beneath the
settings directory. A preview reads ordinary UTF-8 prompt files there and
rejects symbolic links, hidden paths, and internal settings files.

## Convert an existing store

Cog reads the previous `settings.conf` and its drafts when no `settings.json`
exists. Its CLI commands and legacy runtime precedence remain available. A
present `settings.json` takes precedence and must validate before Cog uses it.

To convert, review any pending drafts, then prepare `settings.json` from the
[version 1 example](settings.example.json) in a separate settings directory.
Map each legacy provider’s `api` reference to its corresponding
`apis.<name>.contract` as the provider’s `protocol`. Move model service IDs
to the shared `models` catalog and add an offering under each provider that
serves each ID. Keep service IDs exactly as the endpoint expects and use local
IDs in profiles. Map `profiles.selected` to `defaults.profile`, put shared
execution limits in `defaults.limits`, and copy connection-specific budgets
into the profiles that need them. Translate legacy agents’ preferred profiles
into ordered local model IDs, and add descriptions and profile agent lists.
Review inherited tool policy, store paths and the default profile before
running the converted store.

Run `cog config --dir /path/to/new/settings show` to verify that the new
store opens, then use it as the active directory. Keep the original files
and relative sources until you have verified the converted store. If both
committed files share a directory, moving `settings.json` aside restores the
legacy file. Legacy format supports choices, such as a connection-only
execution budget, that need an explicit mapping in version 1.

Version 1 covers persistent operator settings. Session IDs, one-shot actions,
live discovery results, resolved credentials and observed usage belong to the
operations that own them.
