# Core contracts

The public headers specify ownership, capacity and error behavior. These are the corresponding unit tests.

| Interface | Executable source |
|---|---|
| [agent.h](../include/cog/agent.h) | [test_agent.c](../../../tests/unit/test_agent.c) |
| [core.h](../include/cog/core.h) | [test_core.c](../../../tests/unit/test_core.c) |
| [event.h](../include/cog/event.h) | [test_event.c](../../../tests/unit/test_event.c) |
| [handler.h](../include/cog/handler.h) | [test_handler.c](../../../tests/unit/test_handler.c) |
| [message.h](../include/cog/message.h) | [test_message.c](../../../tests/unit/test_message.c) |
| [result.h](../include/cog/result.h) | [test_result.c](../../../tests/unit/test_result.c) |
| [session.h](../include/cog/session.h) | [test_session.c](../../../tests/unit/test_session.c) |
| [session_store.h](../include/cog/session_store.h) | [test_session_store.c](../../../tests/unit/test_session_store.c) |
| [state.h](../include/cog/state.h) | [test_state.c](../../../tests/unit/test_state.c) |
| [tool.h](../include/cog/tool.h) | [test_tool.c](../../../tests/unit/test_tool.c) |

The [store format](session_store/CONTRACT.md) describes journal publication, fencing and compatibility with older sessions.
