"""Check live preset selection, child inheritance and optimistic owner checks."""
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
from contextlib import contextmanager

sys.dont_write_bytecode = True
from run_headless_local import replacements, wait_for

cli = Path(sys.argv[1]).resolve()
requests = []


class Provider(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        requests.append(request)
        message = request["messages"][-1]
        delta, reason = {"content": "Done"}, "stop"
        if message.get("content") == "Delegate once":
            args = {"tasks": [{"task": "Inspect child", "config": {"provider": "lab",
                    "model": "first", "prompt": "", "agents": []}}]}
            delta = {"tool_calls": [{"index": 0, "id": "child_request", "type": "function",
                     "function": {"name": "delegate", "arguments": json.dumps(args)}}]}
            reason = "tool_calls"
        elif message.get("tool_call_id") == "child_request":
            args = {"tasks": [{"task": "Read workspace marker", "profile": "main"}]}
            delta = {"tool_calls": [{"index": 0, "id": "reader_request", "type": "function",
                     "function": {"name": "delegate", "arguments": json.dumps(args)}}]}
            reason = "tool_calls"
        elif message.get("content") == "Read workspace marker":
            delta = {"tool_calls": [{"index": 0, "id": "read_marker", "type": "function",
                     "function": {"name": "read_file", "arguments": '{"path":"marker.md"}'}}]}
            reason = "tool_calls"
        elif message.get("tool_call_id") == "read_marker":
            delta = {"content": "Reader finished"}
        elif message.get("content") == "Inspect child":
            delta = {"content": "Child finished"}
        event = {"choices": [{"index": 0, "delta": delta, "finish_reason": reason}]}
        body = ("data: " + json.dumps(event) + "\n\ndata: [DONE]\n\n").encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


with tempfile.TemporaryDirectory(prefix="selection-", dir=sys.argv[2]) as tmp, \
        http.server.ThreadingHTTPServer(("127.0.0.1", 0), Provider) as server:
    threading.Thread(target=server.serve_forever, daemon=True).start()
    root = Path(tmp)
    project, workspace, config = root/"project", root/"sources", root/"config/cog"
    config.mkdir(mode=0o700, parents=True)
    workspace.mkdir()
    (workspace/"marker.md").write_text("Unique child workspace marker.\n")
    provider = {"protocol": "openai.chat-completions", "base-url": f"http://localhost:{server.server_port}/v1",
                "models": {"first": {}, "second": {}}}
    schema = {"schema-version": 1, "providers": {"lab": provider, "other": provider},
              "models": {"first": {"service-id": "service-one", "tool-calls": "single"},
                         "second": {"service-id": "service-two", "tool-calls": "single", "max-output-tokens": 34}},
              "profiles": {"main": {"provider": "lab", "model": "first", "system-prompt": "house", "agents": ["reader"]},
                           "side": {"provider": "other", "model": "second", "limits": {"max-output-tokens": 35}}},
              "prompts": {"house": {"file": "prompt.md"}},
              "agents": {"reader": {"description": "Reads", "instructions": "reader.md", "tools": ["read_file"]},
                         "writer": {"description": "Edits", "instructions": "writer.md", "tools": ["read_file", "edit_file"]}},
              "defaults": {"profile": "main", "tool-policy": "allow"}}
    for name, value in [("settings.json", json.dumps(schema)), ("prompt.md", "Original system prompt."),
                        ("reader.md", "Reader instructions."), ("writer.md", "Writer instructions.")]:
        (config/name).write_text(value)
    settings_bytes = (config/"settings.json").read_bytes()
    env = {k: v for k, v in os.environ.items() if not k.startswith("COG_")}
    env.update(XDG_CONFIG_HOME=str(config.parent), XDG_STATE_HOME=str(root/"state"))
    # Keep the listener pathname short even when the CMake build path is long.
    socket = Path("/tmp")/("cog-selection-" + root.name + ".sock")

    def run(*args, ok=True):
        p = subprocess.run([cli, *args], env=env, text=True, capture_output=True, timeout=10)
        assert (p.returncode == 0) == ok, (p.args, p.stdout, p.stderr)
        return p.stdout

    @contextmanager
    def owner(*args):
        with subprocess.Popen([cli, "--headless", "--project", project, "--folder", "repo", "--child-tools", "read",
                               "--socket", socket, *args], env=env, stdout=subprocess.DEVNULL,
                              stderr=subprocess.PIPE) as process:
            try:
                reg = project/"sockets/registrations"
                wait_for(lambda: reg.exists() and list(reg.iterdir()), [process])
                yield str(json.loads(next(reg.iterdir()).read_text())["incarnation"])
            finally:
                process.terminate()
                _, err = process.communicate(timeout=8)
                assert process.returncode == 0, err

    def config_call(*args, ok=True):
        return run("session-config", "--project", project, "--session", "example", *args, ok=ok)

    def turn(text):
        view = root/"view.jsonl"
        with view.open("w") as output, subprocess.Popen([cli, "--attach", socket], env=env,
                stdin=subprocess.PIPE, stdout=output, text=True) as controller:
            try:
                wait_for(lambda: replacements(view), [controller])
                controller.stdin.write(text+"\n")
                controller.stdin.flush()
                wait_for(lambda: any(row["items"] and row["items"][-1][3] == "Done" and
                            any(item[3] == text for item in row["items"]) for row in replacements(view)),
                         [controller], 8)
                controller.stdin.write("/quit\n")
                controller.stdin.flush()
                assert controller.wait(5) == 0
            finally:
                controller.terminate()
                controller.wait(5)

    run("project", "init", "--project", project)
    run("project", "add", "--project", project, "--folder", "repo", "--name", "Code", "--path", workspace)
    with owner("--session", "example", "--profile", "main") as incarnation:
        current = json.loads(config_call("--incarnation", incarnation))
        assert current == dict(revision=1, preset="main", provider="lab", model="first", prompt="house", agents=["reader"])
        selected = dict(preset="side", provider="other", model="second", prompt="", agents=["writer"])
        write = ["--set", json.dumps(selected), "--if-revision", "1"]
        config_call(*write, "--incarnation", str(int(incarnation)+1), ok=False)
        config_call("--set", json.dumps(dict(selected, agents=["reader", "reader"])), "--if-revision", "1", ok=False)
        assert json.loads(config_call(*write, "--incarnation", incarnation)) == dict(selected, revision=2)
        config_call(*write, ok=False)
        turn("Delegate once")
        assert [row["model"] for row in requests] == [
            "service-two", "service-one", "service-two", "service-one", "service-one", "service-two",
        ], requests
        assert requests[0]["max_completion_tokens"] == 34, requests[0]
        assert "Writer instructions." in requests[0]["messages"][0]["content"]
        assert "Original system prompt." not in requests[0]["messages"][0]["content"]
        assert not ({"read_file", "edit_file"} & {tool["function"]["name"] for tool in requests[1].get("tools", [])})
        assert "Child finished" in requests[2]["messages"][-1]["content"]
        # A local, named child must retain its parent's admitted workspace
        # across a live provider change, even with no native workers.
        child_tool = next(r["messages"][-1] for r in requests if r["messages"][-1].get("tool_call_id") == "read_marker")
        assert "status=ok" in child_tool["content"] and "Unique child workspace marker." in child_tool["content"], child_tool
        assert "Reader finished" in requests[-1]["messages"][-1]["content"]
    assert json.loads(config_call()) == dict(selected, revision=2)
    config_call("--incarnation", incarnation, ok=False)
    with owner("--resume", "example"):
        turn("Retain this session")
        assert requests[-1]["model"] == "service-two"
    # A refused leaf or a stopped owner may have no writable turn yet. Restart
    # with the exact saved fragment even if its definition has since changed.
    with owner("--resume", "example", "--profile", "main"):
        assert json.loads(config_call())["preset"] == "main"
    (config/"reader.md").write_text("Changed after the explicit selection.")
    with owner("--resume", "example"):
        turn("Use explicit preset")
        assert requests[-1]["model"] == "service-one"
        assert "Reader instructions." in requests[-1]["messages"][0]["content"]
    assert (config/"settings.json").read_bytes() == settings_bytes
    server.shutdown()
