# Core, messages and durable sessions

- Start at `include/cog/message.h` for conversation content and call/result identity. Core owns canonical history across provider and model changes. Keep wire formatting in the provider.
- For a session change, trace append, fork and resume through `session.h` and `session_store.h`. A durable field also needs a decision about decoding existing records in `src/session_store_codec.c`.
- For changes to the agent loop, trace the state/event pair and its handler through completion or interruption. Exercise persistence and fork changes with scenarios 13 and 14.
