# Headless media commands

A JSON controller requests media support using the initial HELLO discovery
generation. A current host returns a CGU3 replacement with the active primary
model’s effective media capability mask, including after native handoff. An older host sends ordinary replacements,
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

The `scenario-test_17_session_migration` fixture attaches an observer after
a native worker takes ownership, reconnects the controller mid-upload, and
verifies that later provider requests retain the image across ownership moves.

Negotiated controllers and observers see `mediaRead: true` when the host
advertises CGU3 capability bit 31. This transport flag is separate from the
model capability mask. Send `{"type":"media-read","node":"5","part":0,"offset":0,"limit":0}`
to inspect one ordered part. A `media-part` event includes input serial,
node ID, zero-based part index, part count, kind and total bytes. Media parts
also have asset ID and MIME type. Read additional indices through count minus
one. A positive limit returns up to 8192 bytes starting at the byte offset,
hex encoded in the same event. UTF-8 text uses byte offsets too. The matching
command-result follows the page. Rejected requests receive only a receipt.
The host accepts only node IDs visible in the attached primary session.
Reconnect or migration keeps the committed bytes addressable. Replacements
carry capability flags while the separately requested pages carry bytes.
