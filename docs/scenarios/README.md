# End-to-end scenarios

Run `ctest --test-dir build -L scenario --output-on-failure`. Each trace names its individual test.

- [Scenario 01: User prompt → LLM → streaming → UI](01-user-prompt.md)
- [Scenario 02: Network stall → detection → recovery → resume](02-network-recovery.md)
- [Scenario 03: Subagent spawn → execute → status → result → parent](03-subagent-lifecycle.md)
- [Scenario 04: Cold start → init → first event](04-cold-start.md)
- [Scenario 05: Graceful shutdown with in-flight work](05-graceful-shutdown.md)
- [Scenario 06: Parallel tool calls with timeout and output overflow](06-parallel-tools.md)
- [Scenario 07: Auxiliary core crash → detection → safe recovery](07-aux-crash.md)
- [Scenario 08: Hot config reload with in-flight generation isolation](08-config-reload.md)
- [Scenario 09: Subagent-to-subagent messaging across cores](09-subagent-messaging.md)
- [Scenario 10: Fan-out/fan-in across auxiliary cores](10-fan-out-fan-in.md)
- [Scenario 11: UI disconnect → bounded buffer → reconnect → replay](11-ui-reconnect.md)
- [Scenario 12: Provider rate limit → bounded backoff → queue](12-rate-limit.md)
- [Scenario 13: Session persistence, recovery and migration](13-session-persistence.md)
- [Scenario 14: Conversation fork and branch isolation](14-conversation-fork.md)
- [Scenario 15: Multi-turn tool use with durable at-most-once admission](15-multi-turn-tools.md)
- [Scenario 16: Provider error propagation to user and durable state](16-error-propagation.md)
- [Scenario 17: Quiescent same-host migration with durable fencing](17-session-migration.md)
- [Scenario 18: Structured observability and trace collection](18-observability.md)
- [Scenario 19: Connection diagnostics and event stream](19-connection-events.md)
- [Scenario 20: User interrupt and queued input](20-interrupt-and-queue.md)

Additional traces cover [instructions](P01-instruction-support.md), [background tool jobs](R10-background-tool-jobs.md), [controller job access](R11-background-job-frontends.md), [ordered parent turns](ordered-parent-turns.md), [terminal reconciliation](L01-terminal-reconcile-identity.md), and [project workspaces](project-workspaces.md).

## Multimedia

- [Message parts and compatible history](media-parts.md)
- [Session asset publication, recovery and reads](session-media-assets.md)
- [Model and offering capabilities](model-modalities.md)
- [Provider wire formats and generated assets](provider-media.md)
- [Headless uploads and turn submission](headless-session-media.md)
- The `cli-terminal-media` test attaches two images, restarts without the source
  file, verifies the transcript order, and exports image, audio and video bytes.
- [Asynchronous video generation and recovery](video-generation.md) exercises durable submission and asset export through the CLI.

[Review an agent proposal](operator-proposals.md) covers model staging, controller decisions, stale inputs and publication.
