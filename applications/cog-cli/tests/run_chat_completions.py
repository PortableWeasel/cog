"""Exercise installed chat profile selection and pinned agent tool grants."""
import http.server
import json
import os
from pathlib import Path
import ssl
import subprocess
import sys
import tempfile
import threading

build = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(dir=build, prefix="chat-profiles-") as tmp:
    root = Path(tmp)
    prefix = root / "install"
    subprocess.run(["cmake", "--install", build, "--prefix", prefix],
                   check=True, stdout=subprocess.DEVNULL)
    cli = prefix / "bin" / "cog"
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
            if req["messages"][-1].get("content") == "Review the team fixture":
                delta = {"tool_calls": [
                    {"index": 0, "id": "allowed_read", "type": "function",
                     "function": {"name": "read_file", "arguments": '{"path":"sample.txt"}'}},
                    {"index": 1, "id": "unsolicited_edit", "type": "function",
                     "function": {"name": "edit_file", "arguments": json.dumps({
                         "path": "sample.txt", "old": "team fixture", "new": "unexpected edit"})}},
                ]}
                finish = "tool_calls"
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

        run("config", "revert")
        settings = root / "config" / "cog"
        (settings / "agents").mkdir()
        role = settings / "agents" / "reviewer.md"
        role.write_text("---\ncog-agent: 1\nname: reviewer\ndescription: Review\n"
                        "tools: read_file\n---\nReview findings carefully.\n")
        system = settings / "rules.md"
        system.write_text("The pinned host rule.\n")
        for path, value in {
            "profiles.pinned.provider": "local", "profiles.pinned.model": "coder",
            "profiles.pinned.system-prompt": "house", "prompts.house.file": "rules.md",
            "agents.reviewer.preferred-profiles": "pinned local",
            "agents.reviewer.instructions": "agents/reviewer.md",
        }.items():
            run("config", "set", path, value)
        run("config", "commit")
        team = root / "team"
        team.mkdir()
        (team / "AGENTS.md").write_text("The team instruction.\n")
        sample = team / "sample.txt"
        sample.write_text("team fixture")
        before = len(requests)
        assert run("--agent", "reviewer", *common, "--working-directory", "team",
                   "--session", "review", "--prompt", "Review the team fixture") == "complete\n"
        assert len(requests) == before + 2
        initial, continuation = (row[0] for row in requests[before:])
        assert [tool["function"]["name"] for tool in initial["tools"]] == ["read_file"]
        assert "The pinned host rule." in initial["messages"][0]["content"]
        assert "The team instruction." in initial["messages"][0]["content"]
        assert "Review findings carefully." in initial["messages"][0]["content"]
        replies = {m["tool_call_id"]: m["content"] for m in continuation["messages"] if m["role"] == "tool"}
        assert "team fixture" in replies["allowed_read"]
        assert "policy denied" in replies["unsolicited_edit"]
        assert sample.read_text() == "team fixture"

        assert run("--profile", "pinned", *common, "--session", "prompt-only",
                   "--prompt", "Use the host rule") == "complete\n"
        run("--profile", "local", *common, "--session", "legacy", "--prompt", "Start without instructions")
        before = len(requests)
        run("--profile", "pinned", *common, "--resume", "legacy", "--prompt", "Implicit adoption", ok=False)
        run("--profile", "pinned", *common, "--resume", "legacy", "--adopt-legacy",
            "--prompt", "Unfenced adoption", ok=False)
        assert len(requests) == before
        run("--profile", "pinned", *common, "--resume", "legacy", "--adopt-legacy", "--fenced",
            "--prompt", "Apply the saved rule")
        assert len(requests) == before + 1
        assert "The pinned host rule." in requests[-1][0]["messages"][0]["content"]
        system.unlink()
        role.unlink()
        run("--agent", "reviewer", *common, "--resume", "review", "--prompt", "Review again")
        resumed = requests[-1][0]
        assert resumed["messages"][0] == initial["messages"][0]
        assert resumed["tools"] == initial["tools"]
        run("--profile", "pinned", *common, "--resume", "prompt-only", "--prompt", "Use the rule again")
        assert "The pinned host rule." in requests[-1][0]["messages"][0]["content"]
        before = len(requests)
        run("--agent", "reviewer", "--model", "different", *common, "--resume", "review",
            "--prompt", "Incompatible resume", ok=False)
        run("--profile", "pinned", *common, "--resume", "review", "--prompt", "Wrong role", ok=False)
        run("--agent", "reviewer", *common, "--session", "missing-sources", "--prompt", "Missing rule", ok=False)
        assert len(requests) == before
    finally:
        for server in servers:
            server.shutdown()
            server.server_close()
