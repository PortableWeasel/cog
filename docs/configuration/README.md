# Proposed Cog settings tree

**Decision for review.** Define a model once. Declare where it is available by placing its local ID under each provider that serves it. The same child holds any differences for that endpoint. A profile selects one available pair. Adding an endpoint, changing a model default, and selecting a different profile are independent edits.

The [schema](settings.schema.json) describes the logical, committed settings tree. The [example](settings.example.json) is a complete instance with two endpoints serving the same model. JSON Schema Draft 2020-12 supplies field descriptions, scalar types, enumerations, required children and reusable record definitions. An editor can use this vocabulary for help and completion. Dotted commands or a settings file can represent the same tree if they preserve its types, ordered lists and empty objects. [JSON Schema specification](https://json-schema.org/draft/2020-12)

## A complete OpenAI configuration

![The review profile selects an OpenAI offering, inherits model capabilities and sets the request budget.](configuration-layers.svg)

The sample includes the settings tree and both files it references. Paths under `prompts` and `agents` resolve from the directory containing `settings.json`. [OpenAI settings](openai/settings.json) · [System prompt](openai/prompts/review.md) · [Reviewer agent](openai/agents/reviewer.md)

The shared `mini` model uses the `gpt-5.4-mini` alias. The OpenAI offering overrides just the service ID to pin `gpt-5.4-mini-2026-03-17`. It inherits a 400,000-token context window, a 128,000-token output ceiling and parallel function calling. OpenAI also documents a 272,000-token input ceiling, which the proposed schema has no separate field for. [Model specifications](https://developers.openai.com/api/docs/models/gpt-5.4-mini.md) · [Function calling](https://developers.openai.com/api/docs/guides/function-calling#parallel-function-calling)

Both the default selection and the reviewer agent choose `profiles.review`. Its 4,096-token request budget overrides the sample’s 8,192-token default. The connection resolves `env:OPENAI_API_KEY` for bearer authentication and sends requests to `https://api.openai.com/v1/chat/completions`. The sample uses the system trust store. These files illustrate the proposed settings format. [Chat Completions API](https://developers.openai.com/api/reference/resources/chat/subresources/completions/methods/create)

## What each instance means

| Path | Meaning |
| --- | --- |
| `models.<m>` | A model instance defines the usual service ID and known behavioural attributes of model `m`. |
| `providers.<p>` | A provider instance describes how to connect to endpoint `p`. Its protocol selects the adapter. Distinct connections using the same protocol may have different addresses, credentials and catalogs. |
| `providers.<p>.models.<m>` | Provider `p` offers model `m`. Its child accepts the same fields as a model definition. Each field is optional here. |
| `profiles.<id>` | A profile selects a provider and a model on that provider. It can also select a named system prompt and set execution budgets. |
| `prompts.<id>` | A prompt identifies a reusable instruction file. |
| `agents.<id>` | An agent identifies its role definition file and can name an ordered list of preferred profiles. |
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

## Selection and execution budgets

An explicit profile wins, followed by the selected agent's first preference, then `defaults.profile`. An empty preference list supplies no preference. A launch that needs a model and has no selection reports the missing selection. It never picks the first item in a catalog. Profiles in the example resolve to `lab/coder` for agent `reviewer` and to `gateway/coder` for a launch using only defaults.

A profile can cap time, retries, bytes or requested output. Resolve each budget from the explicit launch value, profile, defaults and host default, in that order. Then bound requested output by the effective model's known output ceiling and available context tokens when known. A budget of zero retries is an explicit choice. A byte reservation and a model's token window have different units. Recording them separately avoids an implicit conversion.

## Validation boundary

1. **Read the candidate.** Reject duplicate object keys during parsing, before a parser can discard one value. Validate native scalar types, allowed children, enums and the required fields using the schema. A quoted token count, an extra `model-id` inside an offering, and a misspelled attribute all fail here. The only required root field is `schema-version`.
2. **Check relationships at commit.** Each offering key must exist in `models`. Each profile must name an existing provider and one of its offerings. Prompt, default-profile and agent preference references must resolve. Check each base model and each effective offered model. Where both token ceilings are known, the output ceiling must fit in the context window. Resolve the whole candidate so related records can be added, renamed or removed together.
3. **Check endpoint and path semantics offline.** Parse an absolute base URL with a host, valid port if given, and no user information, query or fragment. The OpenRouter protocol requires HTTPS. Prompt and agent paths must stay relative to the settings directory. Resolve relative CA bundle paths against that directory, and relative workspace or store paths against the launch directory. File access, credential lookup and endpoint reachability belong to the consuming operation. A schema validator can treat URI format as an annotation, so commit must perform the URL checks itself.
4. **Publish atomically.** A failed check identifies the offending dotted path and leaves the running generation usable. For example, withdrawing `providers.lab.models.coder` while keeping `local-review` fails at `profiles.local-review.model`. Retargeting that profile in the same candidate permits withdrawal. A successful commit supplies the next eligible launch or turn with a coherent revision. In-flight work retains its resolved configuration. [Configuration and reload](../DESIGN.md#configuration-and-reload)

## Scope of the proposal

Version 1 specifies persistent operator settings. Session IDs, one-shot actions, live discovery results, resolved credentials and observed usage belong to their owning operations. The two protocol values identify the Chat Completions contracts in scope. Each provider names one protocol directly. Introduce a named protocol record only when operators need to share independently configurable protocol parameters.

The JSON representation gives the later implementation review a concrete target, including the distinction between an absent model child and an empty one. On-disk encoding, CLI syntax, compatibility with saved settings and migration are decisions for that review.
