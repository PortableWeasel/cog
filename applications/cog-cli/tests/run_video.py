"""Exercise video generation, uncertain submission, restart, and asset export."""
import base64
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import tempfile
from threading import Thread

cli, build = sys.argv[1:]
clip = base64.b64decode("AAAAHGZ0eXBpc29tAAACAGlzb21pc28ybXA0MQAAAAhmcmVlAAAAGW1kYXQAAAGzABAHAAABthYFGCPbfgAAAwttb292AAAAbG12aGQAAAAAAAAAAAAAAAAAAAPoAAAD6AABAAABAAAAAAAAAAAAAAAAAQAAAAAAAAAAAAAAAAAAAAEAAAAAAAAAAAAAAAAAAEAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAACAAACWnRyYWsAAABcdGtoZAAAAAMAAAAAAAAAAAAAAAEAAAAAAAAD6AAAAAAAAAAAAAAAAAAAAAAAAQAAAAAAAAAAAAAAAAAAAAEAAAAAAAAAAAAAAAAAAEAAAAAAEAAAABAAAAAAACRlZHRzAAAAHGVsc3QAAAAAAAAAAQAAA+gAAAAAAAEAAAAAAdJtZGlhAAAAIG1kaGQAAAAAAAAAAAAAAAAAAEAAAABAAFXEAAAAAAAtaGRscgAAAAAAAAAAdmlkZQAAAAAAAAAAAAAAAFZpZGVvSGFuZGxlcgAAAAF9bWluZgAAABR2bWhkAAAAAQAAAAAAAAAAAAAAJGRpbmYAAAAcZHJlZgAAAAAAAAABAAAADHVybCAAAAABAAABPXN0YmwAAADZc3RzZAAAAAAAAAABAAAAyW1wNHYAAAAAAAAAAQAAAAAAAAAAAAAAAAAAAAAAEAAQAEgAAABIAAAAAAAAAAEKTGF2YyBtcGVnNAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAY//8AAABPZXNkcwAAAAADgICAPgABAASAgIAwIBEAAAAAAw1AAAAAiAWAgIAeAAABsAEAAAG1iRMAAAEAAAABIADEjYgADQCEAhRjBoCAgAECAAAAEHBhc3AAAAABAAAAAQAAABRidHJ0AAAAAAADDUAAAACIAAAAGHN0dHMAAAAAAAAAAQAAAAEAAEAAAAAAHHN0c2MAAAAAAAAAAQAAAAEAAAABAAAAAQAAABRzdHN6AAAAAAAAABEAAAABAAAAFHN0Y28AAAAAAAAAAQAAACwAAAA9dWR0YQAAADVtZXRhAAAAAAAAACFoZGxyAAAAAAAAAABtZGlyYXBwbAAAAAAAAAAAAAAAAAhpbHN0")
with tempfile.TemporaryDirectory(dir=build) as work:
    root = Path(work).resolve()
    cert, key = root / "ca.pem", root / "key.pem"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key,
                    "-out", cert, "-days", "1", "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost"],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    class Service(BaseHTTPRequestHandler):
        def reply(self, status, value, mime="application/json"):
            body = value if isinstance(value, bytes) else json.dumps(value).encode()
            self.send_response(status)
            self.send_header("Content-Type", mime)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            assert self.headers["Authorization"] == "Bearer fixture"
            obj = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            assert self.path == "/api/v1/videos" and obj["model"] == "test/video"
            assert obj["prompt"] == 'Move "left"'
            self.server.posts += 1
            if self.server.scenario == "refused":
                self.reply(422, {"error": "generation unavailable"})
                return
            if self.server.scenario == "uncertain":
                self.connection.shutdown(socket.SHUT_RDWR)
                return
            self.reply(202, {"id": "job-1", "status": "pending", "polling_url": "/api/v1/videos/job-1"})

        def do_GET(self):
            assert self.headers["Authorization"] == "Bearer fixture"
            if self.path == "/api/v1/videos/job-1/content?index=0":
                self.server.downloads += 1
                if self.server.scenario == "truncated":
                    self.send_response(200)
                    self.send_header("Content-Length", str(len(clip)))
                    self.end_headers()
                    self.wfile.write(clip[:32])
                    self.connection.shutdown(socket.SHUT_RDWR)
                    return
                self.reply(200, clip, "video/mp4")
                return
            assert self.path == "/api/v1/videos/job-1"
            self.server.polls += 1
            link = f"{base}/videos/job-1/content?index=0"
            state = self.server.scenario
            if state == "foreign":
                link = "https://example.invalid/api/v1/videos/job-1/content?index=0"
            if state in ("foreign", "truncated"):
                state = "completed"
            self.reply(200, {"status": state, "id": "job-1", "unsigned_urls": [link] if state == "completed" else []})

        def log_message(self, *_):
            pass

    env = {**os.environ, "XDG_CONFIG_HOME": str(root), "COG_VIDEO_FIXTURE_KEY": "fixture"}
    with ThreadingHTTPServer(("127.0.0.1", 0), Service) as server:
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(cert, key)
        server.socket = tls.wrap_socket(server.socket, server_side=True)
        server.posts = server.downloads = server.polls = 0
        server.scenario = "pending"
        base = f"https://localhost:{server.server_port}/api/v1"
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            settings = root / "cog"
            settings.mkdir(mode=0o700)
            (settings / "settings.json").write_text(json.dumps({
                "schema-version": 1,
                "models": {"video": {"service-id": "test/video", "output-modalities": ["video"]}},
                "providers": {"fixture": {"base-url": base, "protocol": "openrouter.chat-completions",
                    "ca-bundle": str(cert), "credential-ref": "env:COG_VIDEO_FIXTURE_KEY",
                    "models": {"video": {}}}},
                "profiles": {"test": {"provider": "fixture", "model": "video"}}
            }))
            (settings / "settings.json").chmod(0o600)

            def run(*args, ok=True):
                result = subprocess.run([cli, "video", *args], env=env, capture_output=True, timeout=10)
                assert (result.returncode == 0) == ok, (args,result.stdout,result.stderr)
                return result

            assert b"video resume" in run("--help").stdout
            job = root / "job"
            assert run("start", "test", job, 'Move "left"').stdout == b"job-1\n"
            run("start", "test", job, 'Move "left"', ok=False)
            assert run("resume","test",job,"--once").stdout == b"pending\n"
            server.scenario = "foreign"
            run("resume","test",job,"--once",ok=False)
            assert server.downloads == 0
            server.scenario = "truncated"
            run("resume","test",job,"--once",ok=False)
            run("export", job, ok=False)
            server.scenario = "completed"
            asset = run("resume","test",job).stdout.strip()
            assert len(asset) == 32
            assert server.posts == 1 and server.downloads == 2
            polls = server.polls
            assert run("resume","test",job).stdout.strip() == asset
            assert server.posts == 1 and server.downloads == 2 and server.polls == polls
            assert hashlib.sha256(run("export",job).stdout).digest() == hashlib.sha256(clip).digest()
            uncertain = root / "uncertain"
            server.scenario = "uncertain"
            assert b"uncertain" in run("start","test",uncertain,'Move "left"',ok=False).stderr
            assert b"uncertain" in run("resume","test",uncertain,ok=False).stderr
            assert server.posts == 2 and server.polls == polls
            expired = root / "expired"
            server.scenario = "expired"
            run("start","test",expired,'Move "left"')
            assert b"expired" in run("resume","test",expired,ok=False).stderr
            assert b"expired" in run("resume","test",expired,ok=False).stderr
            assert server.polls == polls + 1
            refused = root / "refused"
            server.scenario = "refused"
            assert b"refused" in run("start","test",refused,'Move "left"',ok=False).stderr
            assert b"refused" in run("resume","test",refused,ok=False).stderr
            assert server.posts == 4 and server.polls == polls + 1
        finally:
            server.shutdown()
            thread.join()
