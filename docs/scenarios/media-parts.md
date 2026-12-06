# Ordered media in conversation history

A caller appends a USER message containing a question and two image references
through cog_session_append. The session validates the tagged parts
and copies the descriptors, strings and text into its bounded arena. Changing
the caller's buffers after append must leave both references and their order
intact. A fork keeps the ancestor's references in the same session. A store
save and load round trip must preserve media-only messages, mixed text and
media, and earlier text-only nodes. A backend must opt into ordered parts
before saving such a session.

A text pointer alongside parts, an invalid media ID or mismatched MIME type
fails structural validation before insertion. Format decoding and asset
availability belong to the store and provider at the point bytes are needed.
An older file reader rejects an extended message record before interpreting
its fields. Text-only records retain their original byte layout.

Exercise the copy and wire contract with the unit-session-codec test.
