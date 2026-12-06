# Headless media commands

A JSON controller requests media support using the initial HELLO discovery
generation. A current local executor returns a CGU3 replacement with its
effective media capability mask. An older host sends ordinary replacements,
so the client can still submit text. Only negotiated controllers can issue
opcode 13, which carries one bounded JSON command and uses the existing
generation, sequence, logical lease and exactly-once command receipt checks.

The controller generates a 32-digit lowercase hex upload token. It sends
`media-begin` with upload, mime and bytes, then `media-chunk` with upload,
offset and hex (up to 8192 decoded bytes), and `media-finish` with upload.
Each operation waits for its receipt. `media-abort` releases a slot.
A lease holds up to eight uploads. Closing the executor or changing the lease
discards pending uploads. A duplicate offset is rejected. A failed turn
submission keeps finished uploads available for correction on the same lease.

`submit-parts` carries an ordered parts array of single-field objects
(`text` or `upload`) and an output of default, text, image, audio or video.
The executor resolves each token to its immutable session asset, validates the
selected model and queues the ordered turn. Success clears the upload slots.
Committed history provides the ordered descriptors for saved and live views.
An authorized project reader resolves a root or descendant and fetches the
asset using `cog_project_media_read` without passing a host path to the client.
