"""Exercise simultaneous native/local child results through the model and the CLI."""
import http.server
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import threading

sys.dont_write_bytecode = True
from run_headless_local import replacements, wait_for

cli, build = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
results, children, requests = {}, {}, []
retention = 4 * 1024 * 1024
payloads = {letter: ("BEGIN-" + letter).encode() + letter.encode() * size + ("END-" + letter).encode()
            for letter, size in (("a", 2 * 1024 * 1024), ("b", retention + 113))}

meeting = threading.Barrier(2)


def tool(name, args, identity):
    return {"tool_calls": [{"index": 0, "id": identity, "type": "function",
                            "function": {"name": name, "arguments": json.dumps(args)}}]}


class Model(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        r = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        rows = r["messages"]
        last = rows[-1]
        content = last.get("content")
        requests.append(last)
        if content == "Run two inspectors":
            delta = tool("delegate", {"tasks": [{"task": "inspect " + k} for k in payloads]}, "pair")
        elif content in ("inspect a", "inspect b"):
            letter = content[-1]
            meeting.wait(timeout=12)
            command = "cat " + letter + ".bin; exit 7"
            delta = tool("run_command", {"command": command}, "same-id")
        elif last.get("tool_call_id") == "same-id":
            letter = next(m["content"][-1] for m in rows if m.get("content") in ("inspect a", "inspect b"))
            results[letter] = content
            delta = {"content": "Finished " + letter}
        elif last.get("tool_call_id") == "pair":
            record = json.loads(content.split("\n", 1)[1])
            for member in record["members"]:
                children[member["result"][-1]] = member["session"]
            delta = {"content": "Both inspected"}
        elif content == "Still there?":
            delta = {"content": "Still here"}
        else:
            raise AssertionError(last)
        finish = "tool_calls" if "tool_calls" in delta else "stop"
        body = ("data: " + json.dumps({"choices": [{"index": 0, "delta": delta, "finish_reason": finish}]}) +
                "\n\ndata: [DONE]\n\n").encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


with tempfile.TemporaryDirectory(prefix="out-", dir=build) as tmp, \
        http.server.ThreadingHTTPServer(("127.0.0.1", 0), Model) as server:
    root = Path(tmp)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    for letter, payload in payloads.items():
        (root / (letter + ".bin")).write_bytes(payload)
    config = root / "config" / "cog"
    config.mkdir(parents=True)
    schema = {"schema-version": 1, "models": {"local": {"service-id": "local", "tool-calls": "parallel",
              "context-window-tokens": 64000}}, "providers": {"lab": {"protocol": "openai.chat-completions",
              "base-url": f"http://127.0.0.1:{server.server_port}/v1", "models": {"local": {}}}},
              "profiles": {"work": {"provider": "lab", "model": "local", "agents": ["inspector"]}},
              "agents": {"inspector": {"description":"Inspect output", "instructions":"inspector.md", "tools":["run_command"]}},
              "defaults": {"profile": "work", "tool-policy": "allow"}}
    (config / "inspector.md").write_text("Inspect the chosen file using the granted command tool.")
    (config / "settings.json").write_text(json.dumps(schema))
    env = {k: v for k, v in os.environ.items() if not k.startswith("COG_")}
    env["XDG_CONFIG_HOME"] = str(config.parent)
    store = root / "store"
    # Relative socket names keep the native sockaddr within its bound even in a deep checkout.
    args = [cli, "--headless", "--socket", "ui", "--workers", "1", "--worker-socket", "workers",
            "--children", "2", "--child-tools", "command", "--child-policy", "inherit", "--session", "pair",
            "--profile", "work", "--tool-policy", "allow", "--workspace", root, "--store", store, "--max-tool-output-bytes", "16384"]
    host = subprocess.Popen(args, cwd=root, env=env)
    try:
        wait_for((root / "ui").exists, [host])
        views = root / "views"
        with views.open("w") as output, subprocess.Popen([cli, "--attach", "ui"], stdin=subprocess.PIPE,
                cwd=root, env=env, stdout=output, text=True) as controller:
            try:
                wait_for(lambda: replacements(views), [host, controller])
                for prompt, expected in (("Run two inspectors", "Both inspected"), ("Still there?", "Still here")):
                    controller.stdin.write(prompt + "\n")
                    controller.stdin.flush()
                    wait_for(lambda: any(item[1:] == [2, 0, expected] for row in replacements(views)
                                         for item in row["items"]), [host, controller], 32)
            finally:
                controller.terminate()
    finally:
        host.terminate()
        host.wait(timeout=10)
        server.shutdown()
    assert children.keys() == results.keys() == payloads.keys(), (children, results, requests)
    for letter, preview in results.items():
        raw = payloads[letter]
        assert len(preview) < 4500 and "truncated=true" in preview and "exit_status=7" in preview, preview[:220]
        assert "BEGIN-" + letter in preview and "END-" + letter in preview
        retained = raw[:retention]
        complete = "true" if len(retained) == len(raw) else "false"
        assert f"bytes={len(raw)}; retained={len(retained)}; full={complete}" in preview, preview[:220]
        ref = re.search(r"artifact=(tool-[0-9]+-[0-9]+);", preview)[1]
        def read(session, *args):
            return subprocess.run([cli, "tool-output", store, session, ref, *args], cwd=root, env=env, capture_output=True)
        assert read(children[letter]).stdout == retained
        assert read(children[letter], str(len(retained)-5), "5").stdout == retained[-5:]
        assert read("pair").returncode and read("../" + children[letter]).returncode
    print("Both children finished, retained distinct multi-MiB results and preserved continuation.")
