# Streaming transports proof

Run the curl and hand-written clients against the same mock server scenario. When changing SSE parsing, split a record across reads and check that connection tracking still observes stalls and completion.
