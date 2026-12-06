# Recovering a submitted video generation

An explicit OpenRouter profile declares video output. The operator starts one
generation with a prompt and a fresh job directory. The CLI saves the user turn
in the directory's Cog session and durably records submission intent before
`cog_video_submit` can send its POST. Successful acceptance records the exact
model, API root and provider job ID. Repeated start attempts on the same
directory cannot send a second POST. Interruption between POST and receipt
publication leaves the outcome indeterminate.

Resume locks that directory and checks the configured API root and model. It
polls the accepted ID, streams completed output through a bounded MP4 writer,
and appends a saved assistant media part. Disconnect, Ctrl-C or timeout leaves
a known job resumable. Failed, cancelled and expired jobs produce distinct
terminal outcomes. A foreign or malformed link, redirect, oversized asset, or
truncated transfer cannot publish a completed turn. A resumed checkpoint
returns the same asset ID. The loopback TLS fixture observes the number of POSTs
and verifies the stored media after a separate resume process.

Run `ctest --test-dir build -R "^cli-video-generation$" --output-on-failure`.
