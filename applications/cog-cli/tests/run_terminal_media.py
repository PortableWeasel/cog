"""Submit ordered media, restart without source files, and export exact bytes."""
import base64
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

cli = str(Path(sys.argv[1]).resolve())
png = base64.b64decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGNgYPgPAAEDAQAIicLsAAAAAElFTkSuQmCC")

with tempfile.TemporaryDirectory(prefix="cog-media-") as tmp:
    root = Path(tmp)
    store = root / "store"
    env = {k: v for k, v in os.environ.items() if not k.startswith("COG_")}
    env.update(HOME=tmp, XDG_STATE_HOME=str(root / "state"))

    def terminal(commands, resume=True):
        result = subprocess.run(
            [cli, "--mock", "--store", store, "--resume" if resume else "--session",
             "media", "--interactive"], input=commands + "/quit\n",
            env=env, text=True, capture_output=True, check=True, timeout=20)
        return result.stdout

    source = root / "blue pixel.png"
    source.write_bytes(png)
    sent = terminal(f"/attach image/png {source}\n/attach image/png {source}\n"
                    "/output audio\nDescribe this pair\n", resume=False)
    uploads = re.findall(r"Attached image/png \(\d+ bytes\) ([0-9a-f]{32})", sent)
    assert len(uploads) == 2, sent
    source.unlink()
    response = re.search(r"\[audio/wav (\d+) bytes ([0-9a-f]{32})\]", sent)
    assert response, sent
    wav_id = response[2]
    saved = root / "restored.png"
    wav = root / "response.wav"
    history = terminal(f"/history\n/save-media {uploads[0]} {saved}\n/save-media {wav_id} {wav}\n")
    assert history.index(uploads[0]) < history.index(uploads[1]) < history.index("Describe this pair") < history.index(wav_id), history
    assert saved.read_bytes() == png
    assert wav.read_bytes()[:4] == b"RIFF" and wav.stat().st_size == int(response[1])
    terminal(f"/save-media {uploads[0]} {wav}\n")
    assert wav.read_bytes()[:4] == b"RIFF"

    # Submit generated audio as the entire next turn, then export video and image.
    for modality, mime, prefix in [("video", "video/webm", bytes.fromhex("1a45dfa3")),
                                   ("image", "image/png", png[:8])]:
        output = terminal(f"/attach audio/wav {wav}\n/output {modality}\n/send\n")
        asset = re.search(r"\[" + mime + r" (\d+) bytes ([0-9a-f]{32})\]", output)
        assert asset, output
        dest = root / modality
        terminal(f"/save-media {asset[2]} {dest}\n")
        assert dest.read_bytes().startswith(prefix) and dest.stat().st_size == int(asset[1])
