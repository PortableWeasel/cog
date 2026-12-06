"""Check the on-wire chat request through a saved CLI conversation."""
import base64
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import selectors
import ssl
import subprocess
import sys
import tempfile
from threading import Thread
from time import monotonic

cli, build = sys.argv[1:]
pixel = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGMQVDIGAACuAGcVHqFfAAAAAElFTkSuQmCC"
image = {"type": "image_url", "image_url": {"url": "data:image/png;base64," + pixel}}
requests = []


class Chat(BaseHTTPRequestHandler):
    def do_POST(self):
        assert self.path == "/api/v1/chat/completions"
        requests.append(json.loads(self.rfile.read(int(self.headers["Content-Length"]))))
        delta = {"images": [image]} if len(requests) == 1 else {"content": "Recalled"}
        frame = {"choices": [{"index": 0, "delta": delta, "finish_reason": "stop"}]}
        data = ("data: " + json.dumps(frame) + "\n\ndata: [DONE]\n\n").encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *args):
        pass


with tempfile.TemporaryDirectory(dir=build) as tmp, ThreadingHTTPServer(("127.0.0.1", 0), Chat) as server:
    root = Path(tmp).resolve()
    cert, key = root / "cert.pem", root / "key.pem"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", key, "-out", cert, "-days", "1", "-subj", "/CN=localhost",
                    "-addext", "subjectAltName=DNS:localhost"], check=True, capture_output=True)
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(cert, key)
    server.socket = tls.wrap_socket(server.socket, server_side=True)
    thread = Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        settings = root / "cog"
        settings.mkdir(mode=0o700)
        config = {"schema-version": 1,
                  "models": {"art": {"service-id": "fixture/art", "input-modalities": ["text", "image"],
                                      "output-modalities": ["text", "image"]}},
                  "providers": {"router": {"protocol": "openrouter.chat-completions",
                               "base-url": f"https://localhost:{server.server_port}/api/v1",
                               "ca-bundle": str(cert), "credential-ref": "env:FIXTURE_CHAT_KEY",
                               "models": {"art": {}}}},
                  "profiles": {"art": {"provider": "router", "model": "art"}}}
        path = settings / "settings.json"
        path.write_text(json.dumps(config))
        path.chmod(0o600)
        env = {k: v for k, v in os.environ.items() if not k.startswith("COG_")}
        env.update(HOME=str(root), XDG_CONFIG_HOME=str(root), FIXTURE_CHAT_KEY="fixture")
        def run(mode, commands, wait_for=None, ok=True):
            with subprocess.Popen([cli, "--profile", "art", "--interactive", "--store", root / "state",
                                   mode, "art"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, env=env) as proc:
                received = bytearray()
                try:
                    if wait_for:
                        proc.stdin.write(commands.encode())
                        proc.stdin.flush()
                        deadline = monotonic() + 10
                        with selectors.DefaultSelector() as sel:
                            sel.register(proc.stdout, selectors.EVENT_READ)
                            while wait_for not in received:
                                assert sel.select(max(0, deadline - monotonic())), received
                                chunk = os.read(proc.stdout.fileno(), 4096)
                                assert chunk, (received, proc.stderr.read())
                                received.extend(chunk)
                    tail, error = proc.communicate(b"/quit\n" if wait_for else commands.encode(), timeout=5)
                    received.extend(tail)
                    assert (proc.returncode == 0) == ok, (received, error)
                finally:
                    if proc.poll() is None:
                        proc.kill()
                return received.decode()

        source = root / "art.png"
        source.write_bytes(base64.b64decode(pixel))
        sent = run("--session", f"/attach image/png {source}\n/output image\nPaint\n", b"[image/png")
        asset = re.search(r"\[image/png (\d+) bytes ([0-9a-f]{32})\]", sent)
        assert asset and len(requests) == 1, (sent, requests)
        assert requests[0]["modalities"] == ["image"]
        submitted = requests[0]["messages"][-1]
        assert submitted["content"] == [image, {"type": "text", "text": "Paint"}]
        source.unlink()
        exported = root / "export.png"
        resumed = run("--resume", f"/save-media {asset[2]} {exported}\nRecall\n", b"Recalled")
        assert "Recalled" in resumed and exported.read_bytes() == base64.b64decode(pixel)
        assert len(requests) == 2 and "modalities" not in requests[1], requests
        replayed = requests[1]["messages"]
        assert submitted in replayed and any(m.get("content") == [image] for m in replayed)
        config["models"]["art"]["input-modalities"] = ["text"]
        path.write_text(json.dumps(config))
        run("--resume", "Unsupported replay\n", ok=False)
        assert len(requests) == 2, requests
    finally:
        server.shutdown()
        thread.join()
