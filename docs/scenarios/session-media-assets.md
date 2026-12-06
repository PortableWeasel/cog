# Session media publication and reads

A controller with session write authority calls `cog_store_media_begin` with
the committed session ID, declared MIME type and byte ceiling. The file store
reserves that ceiling against its local and domain quotas before accepting
chunks. Every write appends to a private stage. A declared container signature
is checked at finish. The store makes the asset durable and returns its ID and
actual size. The caller can now include that ID in a message and release the
writer. An independently authorized reader uses the session and ID to read
ranges, including after reopening the file store or forking within the same
session. The transient null backend uses the same calls in memory-backed files.

When a controller aborts, the stage disappears. After a process crash, the next
upload reclaims unlocked stages while holding the domain lock. Finished assets
remain available to older checkpoints and count toward quota even if a crash
precedes a referencing checkpoint. Existing file-store rules preserve fenced
sessions. A different session cannot resolve the ID. A damaged requested page
fails before that page is copied. Store media operations leave the transcript
unchanged. The public API lives in `cog/session_store.h`. The executable
storage and recovery cases are in `tests/unit/test_session_store.c`.
