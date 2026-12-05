"""Resume a full CLI session twice, then inspect the input of an archived fork."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

cli, fixture, build = map(Path, sys.argv[1:])
requests = []

class Peer(BaseHTTPRequestHandler):
    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        requests.append(request["messages"])
        frame = {"choices": [{"index": 0, "delta": {"content": "Recorded"}, "finish_reason": "stop"}]}
        body = ("data: " + json.dumps(frame) + "\n\ndata: [DONE]\n\n").encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass

with ThreadingHTTPServer(("127.0.0.1", 0), Peer) as peer, tempfile.TemporaryDirectory(dir=build) as tmp:
    root = Path(tmp)
    store = root / "store"
    store.mkdir()
    config = root / "config" / "cog"
    config.mkdir(parents=True)
    settings = {"schema-version": 1, "models": {"m": {"service-id": "fixture", "context-window-tokens": 1400}},
                "providers": {"test": {"protocol": "openai.chat-completions",
                                       "base-url": f"http://127.0.0.1:{peer.server_port}/v1", "models": {"m": {}}}},
                "profiles": {"p": {"provider": "test", "model": "m", "limits": {"max-output-tokens": 160}}},
                "defaults": {"profile": "p", "tool-policy": "deny"}}
    (config / "settings.json").write_text(json.dumps(settings))
    env = {k: v for k, v in os.environ.items() if not k.startswith("COG_")}
    env.update(HOME=tmp, XDG_CONFIG_HOME=str(config.parent))
    command = [cli, "--profile", "p", "--store", store]
    threading.Thread(target=peer.serve_forever, daemon=True).start()
    try:
        for i in range(2):
            subprocess.run([fixture, store, "seed"], check=True)
            prompt = f"Continue real page {i}."
            subprocess.run([*command, "--resume", "root", "--prompt", prompt], env=env, check=True, timeout=15)
            assert int(subprocess.check_output([fixture, store, "inspect"])) == i + 1
            assert requests[-1][-1]["content"] == prompt
        subprocess.run([*command, "--fork", "root", "--from-node", "4", "--prompt", "Archived fork"],
                       env=env, check=True, timeout=15)
        assert [row.get("content") for row in requests[-1]] == [
            "question-1", "answer-2", "question-3", "answer-4", "Archived fork"]
        assert len(requests) == 3

        # A small model can fill the summary table before reaching the node limit.
        dense = root / "dense"
        dense.mkdir()
        subprocess.run([fixture, dense, "dense"], check=True)
        subprocess.run([cli, "--profile", "p", "--store", dense, "--resume", "root", "--prompt", "Continue"],
                       env=env, check=True, timeout=15)
        assert int(subprocess.check_output([fixture, dense, "inspect"])) == 1
        assert len(requests) == 4 and requests[-1][-1]["content"] == "Continue"
    finally:
        peer.shutdown()
