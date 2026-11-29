# Provider adapters

- Start with `include/cog/provider_vtable.h` and `provider_request.h` for the lifecycle and canonical request. Endpoint selection, model identity and wire protocol are separate choices.
- Trace a Chat Completions change through `src/openrouter_prompt.c` for instructions and tool declarations, and `src/openrouter_codec.c` for wire encoding and decoding. Check both adapter contracts where the implementation is shared.
- Run `unit-provider-prompt` for bounded rendering. Run `cli-chat-completions-history` for a durable tool exchange resumed against another adapter and model.
