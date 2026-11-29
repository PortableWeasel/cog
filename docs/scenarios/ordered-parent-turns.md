# Ordered parent turns

Tix project `d3dea29`. This scenario specifies the SDK change. The executable
baseline uses queued user inputs, synchronous delegation and polled job status.

## First pass, follow the send

The host opens a session with a working directory. The initial provider request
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
