# Ordered parent turns

Tix project `d3dea29`. The live workbench and saved-profile socket coordinator enable the bounded session inbox.
Socket submissions enter in the same order as child notifications. Resume
restores the recorded inbox before taking the next input, including when
opening a browser-created session in the standalone terminal.
The coordinator reserves terminal-result capacity before accepting a background
job or child. A delegated task can run in the background with
`"background": true` and send progress with `send_message` to `"parent"`.
The job and child keep their launch context while the parent selects its next model.

## Parent notifications and replies

A child sends a progress report with `send_message({"agent_id":"parent","message":"Found the config"})`.
The coordinator delivers this as an attributed child event in the parent’s conversation.
A foreground delegate joins its children before the parent can act on events.

For a two-way exchange the parent launches the task with `delegate({"background":true,"tasks":[{"task":"Review the config"}]})`.
The child asks with `send_message({"agent_id":"parent","message":"Which environment?","wait_for_reply":true})`.
The coordinator admits the question once and holds the child’s tool call open.
The active agent projection reports `Waiting for parent reply`. The child makes no provider requests while waiting.
The parent receives an opaque request ID alongside the question and calls
`reply_to_child({"request_id":"…","message":"Use staging"})`.
The child receives that text as its tool result and continues its own conversation.
The ID is scoped to one child attempt, one outstanding question and the originating parent branch.
A stale ID returns a tool error. Cancellation, the configured tool deadline and child termination end the wait.
A foreground child that requests a wait receives an immediate explanation and can return the question with its task result.

The CLI chat-completions acceptance fixture exercises the controller, coordinator and both
local and native child paths with a loopback provider. It observes the waiting projection,
delivers a reply, checks the child’s next model request and cancels a separate waiting child.
The durable parent transcript retains accepted notifications. A restarted coordinator does
not re-create the previous process’s live child or reply handle.

## Supervising a background child

The background launch receipt includes an ordered array of members with their
`agent_id` and durable `session` IDs. On the launching branch, the parent can
list live children with `child_status({})`. Passing an `agent_id` returns the
latest observed assistant and tool output tails. The coordinator retains them
independently across worker updates. Terminal notifications include the session
ID so the parent can retrieve a saved reply after the executor is recycled.

A parent sends `control_child` with that agent ID, an action and, for `queue`
or `steer`, a message. A queued follow-up runs after the current turn. Steering
cancels and drains the active turn before submitting the new guidance.
Interrupt pauses the child and queue or steer resumes it. Terminate drains
the child and lets its siblings continue. The normal launch deadline bounds
paused children. Tool results report acceptance by the addressed executor.
Each request uses a parent node and call ordinal for retry correlation. The
coordinator checks branch and attempt ownership before dispatch. Completed
effects and saved child messages survive these commands.

The `cli-child-control` scenario uses a model fixture and two children, one local
and one native. It steers and interrupts both during shell commands, resumes
both, terminates one, and observes the other finish. Workspace markers verify
that each accepted instruction executes once.

## First pass, follow the send

The host opens a session with a working directory, provider connection and model. The initial provider request
uses the selected context snapshot (host, workspace from root to scope, role,
skill metadata, activated skills, selected resources, tool guidance), then the
user's message. The provider owns a copy once send succeeds.

Suppose child 7 produces message 3 while reply A streams, then job 9 completes.
The owner admits each into the parent session, in that order. After A completes,
the next request includes A, the message from child 7, then the outcome from
job 9, each as a separate message. Reversing the two admissions reverses those
entries. An idle parent sends on the first admission without waiting for another.

## Second pass, follow the producers through the stream

Serialize admissions on the owner thread. Sequence at acceptance, independent of
wall clocks, launch order, producer clocks and UI view acknowledgments. User
submissions enter at their API boundary. Within one service step, poll the job
first, then child ingress in transport dequeue order. Each producer retains its
source identity and payload until the session accepts it durably. Backpressure
accepts zero bytes. An identical retry retrieves the original sequence, even
after delivery. A conflicting payload for the same key fails with PROTOCOL.

Keep the already-correlated launch receipt. Deliver later job outcomes and child
notifications as named user-role data with their own source attribution. Keep
each assistant tool-call group adjacent to all required, identified tool replies.
If a stream ends with calls, settle that group before selecting the batch for
the tool continuation. Snapshot all currently ready events at one cutoff. A later
arrival waits for the following request. Capacity failure retains the whole batch.

## Third pass, restore and branch

Checkpoint the ordered history entries and delivery membership together before
provider send. Persist an in-flight dispatch marker before network I/O. On an
ambiguous network send, expose the committed history for inspection and require
explicit recovery. Never infer that the provider received a request from a
local checkpoint. Retrying a proven unsent request uses the same history prefix.

A cancelled or failed stream suspends automatic delivery until a user explicitly
chooses a safe continuation. An event belongs to its originating branch even if
the owner later forks at a shared ancestor. A fork inherits only committed
history through its selected node and its context. Selecting a point between two
received messages creates a new path there; the original batch stays intact.
Suspended old-branch events require resuming that branch. A child cannot supply
a new destination branch, source identity or authorization in message content.


## Change the provider or model during a stream

Session A starts on connection X with model M. Session B uses its own selection.
While A streams, the user selects model N on X, or selects connection Y and a
compatible model. Accept the selection independently of UI receipts and display
the requested selection alongside the active one. A’s current request and its
response retain X/M. Any child already running retains its own selection.

At the next request boundary, validate the candidate against the exact committed
history, correlated tool results, instruction snapshot and effective tool set.
Publish a successful change before dispatching the next ready batch. The first
request on the new selection includes each ready event once in acceptance order.
An incompatible candidate reports an actionable error and preserves the previous
selection and the pending events. Record the nonsecret connection, model and
generation used for each dispatch so inspecting old responses, resuming A and
forking before the change recover the appropriate selection. B stays on its own
provider and model throughout. Tracked in db42f91.
