# CLI acceptance fixtures

- Extend `run_config_commands.py` for candidate/commit behavior. Extend `run_chat_completions.py` for a committed profile, local HTTP(S) request capture, tool exchange or cross-model resume.
- Assert the observable boundary. For a denied file edit, inspect the workspace after the turn. For a resumed tool call, compare the saved call ID with its result on the next request.
- Scenario tests 11–20 exercise the application. Resolve their registered names in this directory’s `CMakeLists.txt` before selecting them with CTest.
