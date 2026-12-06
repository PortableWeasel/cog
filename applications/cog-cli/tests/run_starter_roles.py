"""Exercise a shipped profile and on-demand skill via the normal CLI."""
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

cli, bundle, build = (Path(value).resolve() for value in sys.argv[1:4])
requests = []


class Peer(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        requests.append(request)
        if len(requests) == 1:
            delta = {"tool_calls": [{"index": 0, "id": "skill", "type": "function",
                                    "function": {"name": "activate_skill",
                                                 "arguments": '{"name":"diff-review"}'}}]}
            finish = "tool_calls"
        else:
            delta, finish = {"content": "Verified review."}, "stop"
        frame = {"choices": [{"index": 0, "delta": delta, "finish_reason": finish}]}
        body = ("data: " + json.dumps(frame) + "\n\ndata: [DONE]\n\n").encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


with tempfile.TemporaryDirectory(dir=build) as tmp, http.server.ThreadingHTTPServer(("127.0.0.1", 0), Peer) as peer:
    root = Path(tmp)
    workspace = root / "workspace"
    workspace.mkdir()
    config = root / "config" / "cog"
    config.mkdir(parents=True)
    (config / "base.md").write_text("Fixture system prompt.\n")
    provider = {"protocol": "openai.chat-completions", "base-url": f"http://127.0.0.1:{peer.server_port}/v1",
                "models": {"fixture": {}}}
    profile = {"provider": "local", "model": "fixture", "system-prompt": "base"}
    document = {"schema-version": 1, "models": {"fixture": {"service-id": "starter-model",
                "context-window-tokens": 65536, "tool-calls": "single"}},
                "providers": {"local": provider}, "prompts": {"base": {"file": "base.md"}},
                "profiles": {"local-vllm": profile, "openrouter-deepseek": profile},
                "defaults": {"profile": "local-vllm", "tool-policy": "allow"}}
    (config / "settings.json").write_text(json.dumps(document))
    for _ in range(2):
        subprocess.run([sys.executable, bundle / "install.py", config, workspace, "--cog", cli], check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith("COG_")}
    env.update(HOME=tmp, XDG_CONFIG_HOME=str(config.parent))
    server = threading.Thread(target=peer.serve_forever, daemon=True)
    server.start()
    try:
        result = subprocess.run([cli, "--profile", "local-review", "--workspace", workspace, "--store",
                                  root / "store", "--session", "review", "--prompt", "Review the change."],
                                 env=env, check=True, capture_output=True, text=True, timeout=20)
        assert "Verified review." in result.stdout
    finally:
        peer.shutdown()

    assert len(requests) == 2
    tools = {row["function"]["name"] for row in requests[0]["tools"]}
    assert {"read_file", "search", "activate_skill"} <= tools
    assert not tools & {"run_command", "edit_file"}
    declarations = {row["function"]["name"]: row["function"]["parameters"] for row in requests[0]["tools"]}
    assert declarations["activate_skill"]["properties"]["name"]["enum"] == [
        "diff-review", "repository-orientation", "systematic-debugging", "verify-before-handoff"]
    activated = next(row["function"]["parameters"] for row in requests[1]["tools"]
                     if row["function"]["name"] == "read_skill_resource")
    assert activated["properties"]["skill"]["enum"] == ["diff-review"]
    skill_step = "Read the diff, relevant callers, and tests along the changed paths"
    system = ["\n".join(row["content"] for row in request["messages"] if row["role"] in ("system", "developer"))
              for request in requests]
    assert "Fixture system prompt." in system[0] and "Report findings" in system[0].replace("Report\nfindings", "Report findings")
    assert system[0].index("You are running in Cog") < system[0].index("Fixture system prompt.")
    assert requests[0]["parallel_tool_calls"] is False
    for rule in ("one tool call and wait", "AGENTS.md", "issue a fresh call", "side_effects_possible=true"):
        assert rule in system[0]
    assert "diff-review" in system[0] and skill_step not in system[0]
    assert skill_step in system[1]
    assert requests[1]["messages"][-1]["role"] == "tool"
    assert "status=ok" in requests[1]["messages"][-1]["content"]
