---
name: cog-development
description: Develop and verify changes in the Cog C11 harness. Use for module contracts, settings and CLI changes, provider and tool flows, and scenario-based verification in this checkout.
---

# Work on Cog

Run commands from the repository root. Read the root `AGENTS.md` and the files on the path to the code you are changing. Track the decision and verification on the relevant git-tix ticket.

## Choose the entry point

| Task | Follow the change | Smallest useful check |
|---|---|---|
| Add a setting | Schema and validation in cog-config → committed lookup in cog-cli → consuming runtime or adapter | Stage and commit a valid value, reject an invalid edit, then exercise the consumer through the CLI |
| Change provider behavior | Canonical message in cog-core → request or prompt in cog-provider → wire codec | Capture the request with the local fixture. For model switching, resume a stored session and inspect earlier messages and tool-call IDs |
| Change a tool | Descriptor and workspace handler in cog-toolkit → binding and admission in cog-runtime → provider declaration | Check advertised arguments, a successful call and a denied call before effects |
| Change instruction handling | Scope discovery and metadata → catalog → snapshot in cog-instructions → binding in cog-runtime | Check the selected fragments and effective tools, then restore the snapshot |
| Change a public interface | Owning header → scenario trace → consuming target | Build header smoke, run the affected scenario and check the installed consumer per `docs/FRONTEND-COORDINATION.md` |

## Run a local iteration

For a fresh checkout, follow `docs/README.md` for dependencies and build configuration. The admitted HTTPS suite uses a specific curl/c-ares profile. Keep the build, compiler scratch and logs inside the checkout. With a configured build directory, substitute its name for `build` below.

```sh
cmake --build build --parallel 2
ctest --test-dir build -N
ctest --test-dir build -R '^(cli-config-commands|cli-chat-completions-history)$' --output-on-failure
./build/applications/cog-cli/cog-cli --backend mock --no-store --prompt hello
```

Choose the test filter for the task. For public headers, build `critic-header-smoke` and run the `headers` label. For an end-to-end change, update its trace in `docs/scenarios/` and run the `scenario` label. Record the build profile, command and observed result on the ticket.
