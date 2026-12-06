"""Drive model-issued commands against local and native children of the same parent."""
import collections
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

sys.dont_write_bytecode = True
from run_headless_local import replacements, wait_for


def calls(name, arguments, label):
    return {"tool_calls": [
        {"index": i, "id": f"{label}-{i}", "type": "function",
         "function": {"name": name, "arguments": json.dumps(args)}}
        for i, args in enumerate(arguments)]}


def answer(request):
    rows = request["messages"]
    tools = {item["function"]["name"] for item in request.get("tools", [])}
    replies = {row["tool_call_id"]: row["content"] for row in rows if row["role"] == "tool"}
    users = [row["content"] for row in rows if row["role"] == "user" and not row.get("name")]
    if "delegate" not in tools:
        assert "control_child" not in tools and "child_status" not in tools
        task = users[-1]
        phase, letter = task.split()
        assert phase in ("initial", "steered", "resumed") and letter in ("a", "b"), task
        if rows[-1]["role"] == "tool":
            assert task == "resumed b", (task, rows[-1])
            return {"content": long_reply}
        counts[task] += 1
        # Each command records execution outside the conversation. Old commands
        # stay busy until cancelled, including the final one for child a.
        command = f"printf x >> {phase}-{letter}; printf progress-{phase}-{letter}; "
        if task == "resumed b":
            command += "while [ ! -f finish-b ]; do sleep 0.05; done"
        else:
            command += "sleep 120"
        return {"content": "Working on " + task, **calls("run_command", [{"command": command}], phase)}
    if "launch-0" not in replies:
        description = next(tool["function"]["description"] for tool in request["tools"]
                           if tool["function"]["name"] == "delegate")
        assert all(hint in description for hint in ("questions and results arrive automatically",
                   "Finish your turn to wait", "child_status with agent_id", "control_child to steer"))
        assert "receive_messages" not in tools
        return calls("delegate", [{"background": True, "tasks": [{"task": "initial " + k} for k in "ab"]}], "launch")
    def success(call_id):
        content = replies[call_id]
        assert content.startswith("status=ok;"), (call_id, content)
        return json.loads(content.split("\n", 1)[1])
    members = success("launch-0")["members"]
    ids = [member["agent_id"] for member in members]
    if "stale-0" in replies:
        assert any(status in replies["stale-0"] for status in ("status=not-found", "status=invalid-state")), replies["stale-0"]
        finished.set()
        return {"content": "Verified"}
    def control(action, label, text=None, targets=(0, 1)):
        return calls("control_child", [dict(agent_id=ids[i], action=action,
            **({"message": text + " " + "ab"[i]} if text else {})) for i in targets], label)
    def entered(phase):
        wait_for(lambda: all((root / f"{phase}-{k}").exists() for k in "ab"), [], 12)
    if "steer-1" not in replies:
        entered("initial")
        assert {"child_status", "control_child"} <= tools
        return control("steer", "steer", "steered")
    if "interrupt-1" not in replies:
        assert all(success(f"steer-{i}") == {"accepted": True, "action": "steer"} for i in range(2))
        entered("steered")
        return control("interrupt", "interrupt")
    if "paused-1" not in replies:
        assert all(success(f"interrupt-{i}")["accepted"] for i in range(2))
        return calls("child_status", [{"agent_id": agent} for agent in ids], "paused")
    if "resume-1" not in replies:
        for i in range(2):
            row = success(f"paused-{i}")["children"][0]
            assert row["state"] == "interrupted" and row["agent_id"] == ids[i], row
            assert "progress-" in row["last_tool"] and row["last_assistant"], row
        return control("queue", "resume", "resumed")
    if "end-0" not in replies:
        assert all(success(f"resume-{i}")["accepted"] for i in range(2))
        entered("resumed")
        return control("terminate", "end", targets=(0,))
    assert success("end-0")["accepted"]
    if "read-completed-0" in replies:
        assert "status=ok" in replies["read-completed-0"] and long_reply[:60] in replies["read-completed-0"]
        return control("steer", "stale", "late", targets=(0,))
    if any("read_child_result" in (row.get("content") or "") for row in rows if row.get("name", "").endswith("-result")):
        return calls("read_child_result", [{"session_id": members[1]["session"]}], "read-completed")
    (root / "finish-b").touch()
    return {"content": "Awaiting the surviving child"}


class Model(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        try:
            delta = answer(json.loads(self.rfile.read(int(self.headers["Content-Length"]))))
            reason = "tool_calls" if "tool_calls" in delta else "stop"
            frame = {"choices": [{"index": 0, "delta": delta, "finish_reason": reason}]}
            body = ("data: " + json.dumps(frame) + "\n\ndata: [DONE]\n\n").encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        except Exception as error:
            errors.append(error)
            finished.set()
            self.close_connection = True

    def log_message(self, *_):
        pass


cli, build = map(lambda value: Path(value).resolve(), sys.argv[1:3])
counts, errors, finished = collections.Counter(), [], threading.Event()
long_reply = "Durable native result. " * 170
with tempfile.TemporaryDirectory(prefix="ctl-", dir=build) as tmp, \
        http.server.ThreadingHTTPServer(("127.0.0.1", 0), Model) as server:
    root = Path(tmp)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    config = root / "config" / "cog"
    config.mkdir(parents=True)
    schema = {"schema-version": 1, "providers": {"lab": {"protocol": "openai.chat-completions",
        "base-url": f"http://127.0.0.1:{server.server_port}/v1", "models": {"local": {}}}},
        "models": {"local": {"service-id": "local", "tool-calls": "parallel", "context-window-tokens": 64000}},
        "profiles": {"work": {"provider": "lab", "model": "local", "agents": ["worker"]}},
        "agents": {"worker": {"description": "Work", "instructions": "worker.md", "tools": ["run_command"]}},
        "defaults": {"tool-policy": "allow", "profile": "work"}}
    (config / "settings.json").write_text(json.dumps(schema))
    (config / "worker.md").write_text("Run the requested command.")
    env = {k: v for k,v in os.environ.items() if not k.startswith("COG_")}
    env["XDG_CONFIG_HOME"] = str(config.parent)
    args = [cli, "--headless", "--socket", "ui", "--workers", "1", "--worker-socket", "workers",
            "--children", "2", "--child-requests", "1000", "--child-tools", "command", "--child-policy", "inherit",
            "--session", "pair", "--profile", "work", "--tool-policy", "allow", "--workspace", root,
            "--store", root / "store", "--max-tool-rounds", "24", "--max-tool-ms", "60000",
            "--max-turn-ms", "90000", "--max-tool-output-bytes", "16384"]
    host = subprocess.Popen(args, cwd=root, env=env)
    try:
        wait_for((root / "ui").exists, [host])
        views = root / "views"
        with views.open("w") as output, subprocess.Popen([cli, "--attach", "ui", "--attach-json"],
                stdin=subprocess.PIPE, cwd=root, env=env, stdout=output, text=True) as controller:
            try:
                wait_for(lambda: replacements(views), [host, controller])
                controller.stdin.write(json.dumps({"type": "submit", "text": "Launch managed children"}) + "\n")
                controller.stdin.flush()
                wait_for(finished.is_set, [host, controller], 45)
                if errors:
                    raise errors[0]
                wait_for(lambda: any(row[3] == "Verified" for row in replacements(views)[-1]["items"]), [host, controller])
                for phase in ("initial", "steered", "resumed"):
                    for letter in "ab":
                        assert counts[f"{phase} {letter}"] == 1
                        assert (root / f"{phase}-{letter}").read_text() == "x"
                assert not counts["late a"]
            finally:
                controller.terminate()
                controller.wait(timeout=5)
    finally:
        host.terminate()
        host.wait(timeout=10)
        server.shutdown()
