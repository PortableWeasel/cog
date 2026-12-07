"""Exercise explicit tool grants through the project host and provider transport."""
import http.server
import json
import os
import re
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time

cli = Path(sys.argv[1]).resolve()
proposal_names = {"inspect_effective_settings", "stage_proposal"}
workspace_names = {"read_file", "search", "edit_file", "run_command"}


class Model(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        names = {tool["function"]["name"] for tool in request.get("tools", [])}
        self.server.advertised.append(names)
        row = request["messages"][-1]
        delta = {"content": "checked"}
        finish = "stop"
        def call(name, identity, args):
            return {"tool_calls": [{"index": 0, "id": identity, "type": "function",
                                    "function": {"name": name, "arguments": json.dumps(args)}}]}
        if row["content"] == "Ask a child":
            delta = call("delegate", "delegate-review", {"tasks": [{"task": "Stage a review"}]})
            finish = "tool_calls"
        elif row["content"] == "Stage a review":
            self.server.child_tools = names
            if "stage_proposal" in names:
                delta = call("stage_proposal", "child-stage", {"kind": "role", "target": "example",
                                                              "value": "Review the session."})
                finish = "tool_calls"
        elif row.get("tool_call_id") == "child-stage":
            self.server.child_receipt = row["content"]
        elif row.get("tool_call_id") == "delegate-review":
            self.server.joined = True
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        packet = {"choices": [{"index": 0, "delta": delta, "finish_reason": finish}]}
        self.wfile.write(("data: " + json.dumps(packet) + "\n\ndata: [DONE]\n\n").encode())

    def log_message(self, *args):
        pass


with tempfile.TemporaryDirectory(prefix="cog-grants-") as tmp, \
        tempfile.TemporaryDirectory(dir="/dev/shm", prefix="cog-shell-") as scratch, \
        http.server.ThreadingHTTPServer(("127.0.0.1", 0), Model) as server:
    root = Path(tmp)
    settings, ws, project = root/"config/cog", root/"workspace", root/"review.cog"
    settings.mkdir(parents=True)
    ws.mkdir()
    original = {k: v for k, v in os.environ.items() if not k.startswith("COG_")}
    env = {**original, "XDG_CONFIG_HOME": str(settings.parent), "XDG_STATE_HOME": str(root/"state"),
           "COG_GUI_SETTINGS_DIR": str(settings), "COG_AGENT_PROPOSALS": "1", "COG_AGENT_SHELL_SCRATCH": scratch}
    def run(*args, accept=True, override=None):
        out = subprocess.run([cli, *args], env={**env, **(override or {})}, cwd=root,
                             capture_output=True, text=True, timeout=6)
        assert (out.returncode == 0) == accept, (args, out.stderr)
        return out
    run("project", "init", "--project", project)
    run("project", "add", "--project", project, "--folder", "source", "--name", "Source", "--path", ws)
    (settings/"review.md").write_text("Review the active settings.")
    schema = {"schema-version": 1,
              "models": {"local": {"service-id": "local", "tool-calls": "parallel", "context-window-tokens": 64000}},
              "providers": {"lab": {"protocol": "openai.chat-completions",
                  "base-url": f"http://127.0.0.1:{server.server_port}/v1", "models": {"local": {}}}},
              "profiles": {"work": {"provider": "lab", "model": "local", "agents": ["workspace-tools"]}},
              "agents": {"workspace-tools": {"description": "Review settings", "instructions": "review.md"}},
              "defaults": {"profile": "work", "tool-policy": "allow"}}
    server.advertised = []
    threading.Thread(target=server.serve_forever, daemon=True).start()
    for session, grants, mode in (("normal", set(), "1"), ("granted", proposal_names, "1"),
                                  ("inactive", proposal_names, "0")):
        schema["agents"]["workspace-tools"]["tools"] = sorted(grants | workspace_names)
        (settings/"settings.json").write_text(json.dumps(schema))
        server.advertised.clear()
        args = [cli, "--headless", "--project", project, "--folder", "source", "--session", session,
                "--profile", "work", "--prompt", "Show available tools"]
        with subprocess.Popen(args, stderr=subprocess.PIPE, cwd=root,
                              env={**env, "COG_AGENT_PROPOSALS": mode}) as host:
            try:
                deadline = time.monotonic() + 8
                while not server.advertised and host.poll() is None and time.monotonic() < deadline:
                    time.sleep(0.02)
                assert server.advertised, host.stderr.read() if host.poll() is not None else session
                tools = server.advertised[0]
                assert workspace_names <= tools, tools
                assert tools & proposal_names == (grants if mode == "1" else set()), tools
            finally:
                host.terminate()
                host.wait(timeout=5)
    for session, policy in (("inherited", "inherit"), ("denied", "deny")):
        server.child_tools, server.child_receipt, server.joined = None, "", False
        args = [cli, "--headless", "--project", project, "--folder", "source", "--session", session,
                "--profile", "work", "--children", "1", "--child-policy", policy, "--prompt", "Ask a child"]
        with subprocess.Popen(args, stderr=subprocess.PIPE, cwd=root, env=env) as host:
            try:
                deadline = time.monotonic() + 8
                while not server.joined and host.poll() is None and time.monotonic() < deadline:
                    time.sleep(0.02)
                assert server.joined and server.child_tools is not None, (session, server.child_tools, server.child_receipt)
                assert server.child_tools & proposal_names == (proposal_names if policy == "inherit" else set())
                pending = json.loads(run("proposal", "--settings-dir", settings, "--workspace", ws,
                                         "--session", session, "list").stdout)["proposals"]
                if policy == "inherit":
                    assert len(pending) == 1 and re.search(pending[0]["id"], server.child_receipt), server.child_receipt
                else:
                    assert not pending and not server.child_receipt
            finally:
                host.terminate()
                host.wait(timeout=5)
    assert "local headless project" in run("--mock", "--prompt", "hello", accept=False).stderr
    assert "disjoint" in run("--headless", "--project", project, "--folder", "source", "--session", "refused",
                             "--profile", "work", accept=False, override={"COG_AGENT_SHELL_SCRATCH": str(ws)}).stderr
    server.shutdown()
