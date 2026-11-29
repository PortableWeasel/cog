"""Replay a durable tool exchange across two wire adapters and model IDs."""
import http.server
import json
import os
from pathlib import Path
import ssl
import subprocess
import sys
import tempfile
import threading

cli = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    cert, key = root / "cert.pem", root / "key.pem"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", key, "-out", cert, "-days", "1", "-subj", "/CN=localhost",
                    "-addext", "subjectAltName=DNS:localhost"], check=True, capture_output=True)
    (root / "sample.txt").write_text("fixture history")
    requests = []

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_POST(self):
            req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            requests.append((req, self.headers["Authorization"], self.path))
            delta = {"role": "assistant", "content": "complete"}
            finish = "stop"
            if len(requests) in (1, 3):
                delta = {"tool_calls": [{"index": 0, "id": f"call_{len(requests)}", "type": "function",
                         "function": {"name": "read_file", "arguments": '{"path":"sample.txt"}'}}]}
                finish = "tool_calls"
            if len(requests) == 3:
                delta["reasoning"] = "private fixture continuation"
            body = ("data: " + json.dumps({"choices": [{"index": 0, "delta": delta,
                    "finish_reason": finish}]}) + "\n\ndata: [DONE]\n\n").encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args):
            pass

    env = {k: v for k, v in os.environ.items() if not k.startswith("COG_")}
    env.update(HOME=tmp, XDG_CONFIG_HOME=str(root / "config"), FIXTURE_ROUTER="first", FIXTURE_CHAT="second")

    def run(*args, ok=True):
        result = subprocess.run([cli, *args], text=True, env=env, capture_output=True, timeout=15)
        assert (result.returncode == 0) == ok, (args, result.stderr)
        return result.stdout

    servers = []
    try:
        for name, contract, credential in [("router", "openrouter.chat-completions", "FIXTURE_ROUTER"),
                                            ("local", "openai.chat-completions", "FIXTURE_CHAT")]:
            server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
            if name == "router":
                tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
                tls.load_cert_chain(cert, key)
                server.socket = tls.wrap_socket(server.socket, server_side=True)
                run("config", "set", "providers.router.ca-bundle", str(cert))
            servers.append(server)
            threading.Thread(target=server.serve_forever, daemon=True).start()
            scheme = "https" if name == "router" else "http"
            for path, value in {
                f"apis.{name}.contract": contract, f"apis.{name}.revision": "1",
                f"providers.{name}.api": name, f"providers.{name}.credential-ref": "env:" + credential,
                f"providers.{name}.base-url": f"{scheme}://localhost:{server.server_port}/v1",
                f"profiles.{name}.provider": name, f"profiles.{name}.model": "coder",
                f"providers.{name}.models.coder.id": name + "/model.v1",
            }.items():
                run("config", "set", path, value)
        run("config", "set", "providers.local.models.coder.overrides.parallel-tool-calls", "false")
        run("config", "commit")
        run("config", "set", "providers.local.base-url", "https://unused.invalid")
        common = ["--store", str(root / "store"), "--workspace", tmp, "--tool-policy", "allow"]
        # Selecting a custom compatible endpoint never borrows the OpenRouter key.
        env["OPENROUTER_API_KEY"] = "wrong-provider"
        run("--endpoint", "openai.chat-completions", "--base-url",
            f"http://localhost:{servers[-1].server_port}/v1", "--model", "custom",
            "--no-store", "--prompt", "No credential supplied", ok=False)
        assert requests == []
        run("--profile", "router", *common, "--session", "shared", "--prompt", "Read the fixture")
        run("--profile", "local", *common, "--resume", "shared", "--prompt", "Recall it")
        run("--profile", "local", *common, "--resume", "shared", "--prompt", "Continue")
        assert len(requests) == 5
        first, replay, local, tool_result, continued = (entry[0] for entry in requests)
        assert first["tools"] == local["tools"]
        functions = {tool["function"]["name"]: tool["function"] for tool in first["tools"]}
        assert functions["read_file"]["description"] == "Read bounded text from a workspace file."
        assert functions["read_file"]["parameters"]["type"] == "object"
        assert first["model"] == "router/model.v1" and first["reasoning"] == {"enabled": False}
        assert local["model"] == "local/model.v1" and local["parallel_tool_calls"] is False
        assert "reasoning" not in local and "max_completion_tokens" in local
        assert local["messages"][:3] == replay["messages"]
        assert local["messages"][1]["tool_calls"][0]["id"] == local["messages"][2]["tool_call_id"] == "call_1"
        assert "fixture history" in local["messages"][2]["content"]
        assert local["messages"][3]["content"] == "complete"
        assert tool_result["messages"][-2]["reasoning"] == "private fixture continuation"
        assert tool_result["messages"][-1]["tool_call_id"] == "call_3"
        assert continued["messages"][:len(tool_result["messages"])] == tool_result["messages"]
        assert [r[1] for r in requests] == ["Bearer first"] * 2 + ["Bearer second"] * 3
        assert all(r[2] == "/v1/chat/completions" for r in requests)
        run("--profile", "router", *common, "--resume", "shared", "--prompt", "Switch back", ok=False)
        assert len(requests) == 5
        run("--profile", "local", "--model", "another/model", *common, "--resume", "shared", "--prompt", "Still here")
        assert requests[-1][0]["model"] == "another/model"
        assert "parallel_tool_calls" not in requests[-1][0]
        assert all(m.get("content") != "Switch back" for m in requests[-1][0]["messages"])
    finally:
        for server in servers:
            server.shutdown()
            server.server_close()
