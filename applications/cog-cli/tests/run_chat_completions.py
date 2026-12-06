"""Exercise installed chat profile selection and pinned agent tool grants."""
import http.server
import json
import os
from pathlib import Path
import re
import ssl
import subprocess
import sys
import tempfile
import threading
import time
sys.dont_write_bytecode = True
from run_headless_local import receipt as command_receipt, replacements, wait_for as wait_for_host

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
    request_sizes = []
    durable_reply = "A durable child reply. " * 240
    durable_pages = []
    child_sessions = {}
    release_reply = threading.Event()

    def tool_answer(name, arguments, call_id):
        return {"tool_calls": [{"index": 0, "id": call_id, "type": "function",
                "function": {"name": name, "arguments": json.dumps(arguments)}}]}, "tool_calls"

    child_senders = {}

    def provider_sender(port, host_pid):
        # Match the active client socket to the coordinator or its forked worker.
        remote = f"{port:04X}"
        with open("/proc/net/tcp") as connections:
            inode = next(row[9] for row in (line.split() for line in connections)
                         if row[1].endswith(":" + remote) and row[3] == "01")
        children = Path(f"/proc/{host_pid}/task/{host_pid}/children").read_text().split()
        for pid in [str(host_pid), *children]:
            for fd in Path(f"/proc/{pid}/fd").iterdir():
                try:
                    if os.readlink(fd) == f"socket:[{inode}]":
                        return int(pid)
                except FileNotFoundError:
                    pass
        raise AssertionError("Provider request did not originate in the coordinator or its worker")

    def delegate_fields(request, background=None):
        declaration = next(t["function"] for t in request["tools"] if t["function"]["name"] == "delegate")
        options = declaration["parameters"]["properties"]
        if background is not None:
            assert ("background" in options) == background, options
        return options["tasks"]["items"]["properties"]

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path == "/v1/models":
                assert self.headers["Authorization"] == "Bearer first"
            else:
                assert self.path == "/v2/models"
                assert self.headers["Authorization"] is None
            body = b'{"data":[{"id":"router/model.v1","name":"Display Name"}]}'
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            raw = self.rfile.read(int(self.headers["Content-Length"]))
            request_sizes.append(len(raw))
            req = json.loads(raw)
            requests.append((req, self.headers["Authorization"], self.path))
            delta = {"role": "assistant", "content": "complete"}
            finish = "stop"
            if len(requests) in (1, 3):
                delta = {"tool_calls": [{"index": 0, "id": f"call_{len(requests)}", "type": "function",
                         "function": {"name": "read_file", "arguments": '{"path":"sample.txt"}'}}]}
                finish = "tool_calls"
            if len(requests) == 3:
                delta["reasoning"] = "private fixture continuation"
            if req["messages"][-1].get("content") == "Delegate a greeting":
                assert "delegate" in {entry["function"]["name"] for entry in req["tools"]}
                delta = {"tool_calls": [{"index": 0, "id": "delegate_greeting", "type": "function",
                         "function": {"name": "delegate", "arguments": json.dumps({
                             "tasks": [{"task": "Give the fixture greeting"}]})}}]}
                finish = "tool_calls"
            if req["messages"][-1].get("content") == "Give the fixture greeting":
                assert "delegate" not in {entry["function"]["name"] for entry in req.get("tools", [])}
                delta["content"] = "Hello from the child"
            if req["messages"][-1].get("tool_call_id") == "delegate_greeting":
                assert "Hello from the child" in req["messages"][-1]["content"], req["messages"][-1]
                child_sessions["unrelated"] = json.loads(req["messages"][-1]["content"].split("\n", 1)[1])["members"][0]["session"]
                delta["content"] = "The child greeted us"
            last = req["messages"][-1]
            if last.get("content") == "Delegate a scope refusal":
                delta = {"tool_calls": [{"index": 0, "id": "delegate_scope", "type": "function",
                         "function": {"name": "delegate", "arguments": json.dumps({"tasks": [
                             {"task": "Search the fixture as a directory"},
                             {"task": "Give the fixture greeting"}]})}}]}
                finish = "tool_calls"
            if last.get("content") == "Search the fixture as a directory":
                delta = {"tool_calls": [{"index": 0, "id": "bad_search", "type": "function",
                         "function": {"name": "search", "arguments":
                                      '{"path":"sample.txt","pattern":"fixture"}'}}]}
                finish = "tool_calls"
            if last.get("tool_call_id") == "bad_search":
                assert "status=denied" in last["content"], last
                assert "side_effects_possible=false" in last["content"], last
                delta["content"] = "Recovered from refused search"
            if last.get("tool_call_id") == "delegate_scope":
                members = json.loads(last["content"].split("\n", 1)[1])["members"]
                assert [m["status"] for m in members] == [2, 2], members
                assert [m["result"] for m in members] == [
                    "Recovered from refused search", "Hello from the child"]
                delta["content"] = "Both children finished"
            if last.get("content") == "Try an explicit profile":
                assert "profile" not in delegate_fields(req, background=False)
                delta = {"tool_calls": [{"index": 0, "id": "explicit_profile", "type": "function",
                         "function": {"name": "delegate", "arguments": json.dumps({
                             "tasks": [{"task": "Give the fixture greeting", "profile": "router"}]})}}]}
                finish = "tool_calls"
            if last.get("tool_call_id") == "explicit_profile":
                assert "unsupported" in last["content"], last
                delta["content"] = "Profile refused"
            if last.get("content") == "Truncate this response":
                delta = {"content": "First part"}
                finish = "length"
            if last.get("content") in ("Delegate a long reply", "Headless long reply"):
                headless = last["content"] == "Headless long reply"
                names = {t["function"]["name"] for t in req["tools"]}
                assert "read_child_result" in names
                assert ("profile" in delegate_fields(req, background=headless)) == headless
                delta = {"tool_calls": [{"index": 0, "id": "delegate_long", "type": "function",
                         "function": {"name": "delegate", "arguments":
                                      '{"tasks":[{"task":"Give the durable fixture reply"}]}'}}]}
                finish = "tool_calls"
                if headless:
                    delta["tool_calls"][0]["id"] = "headless_long"
            if last.get("tool_call_id") == "headless_long":
                member = json.loads(last["content"].split("\n", 1)[1])["members"][0]
                assert member["status"] == 2 and "read_child_result" in member["result"], member
                delta, finish = tool_answer("read_child_result", {"session_id": member["session"]}, "headless-page")
            if last.get("tool_call_id") == "headless-page":
                assert "status=ok" in last["content"] and durable_reply[:100] in last["content"]
                delta["content"] = "Headless reply recovered"
            if last.get("content") == "Give the durable fixture reply":
                assert "read_child_result" not in {entry["function"]["name"] for entry in req.get("tools", [])}
                delta["content"] = durable_reply
            if last.get("tool_call_id") == "delegate_long":
                member = json.loads(last["content"].split("\n", 1)[1])["members"][0]
                assert member["status"] == 2 and "read_child_result" in member["result"], member
                child_sessions["durable"] = member["session"]
                delta["content"] = "The child reply is durable"
            query = None
            if last.get("content") == "Read the saved child reply":
                assert "read_child_result" in {entry["function"]["name"] for entry in req["tools"]}
                query = ("page_one", {"session_id": child_sessions["durable"]})
            if last.get("tool_call_id") == "page_one":
                status, header, page = last["content"].split("\n", 2)
                assert "status=ok; truncated=true" in status
                durable_pages.append(page)
                query = ("page_two", {"session_id": child_sessions["durable"], "offset": header.split("=")[1]})
            if last.get("tool_call_id") == "page_two":
                status, header, page = last["content"].split("\n", 2)
                assert "status=ok; truncated=false" in status and header == "next_offset=end"
                durable_pages.append(page)
                query = ("unrelated_child", {"session_id": child_sessions["unrelated"]})
            if last.get("tool_call_id") == "unrelated_child":
                assert "status=not-found" in last["content"], last
                delta["content"] = "Recovered the saved child reply"
            if query is not None:
                call_id, arguments = query
                delta = {"tool_calls": [{"index": 0, "id": call_id, "type": "function",
                         "function": {"name": "read_child_result", "arguments": json.dumps(arguments)}}]}
                finish = "tool_calls"
            if req["messages"][-1].get("content") == "Review the team fixture":
                delta = {"tool_calls": [
                    {"index": 0, "id": "allowed_read", "type": "function",
                     "function": {"name": "read_file", "arguments": '{"path":"sample.txt"}'}},
                    {"index": 1, "id": "unsolicited_edit", "type": "function",
                     "function": {"name": "edit_file", "arguments": json.dumps({
                         "path": "sample.txt", "old": "team fixture", "new": "unexpected edit"})}},
                ]}
                finish = "tool_calls"
            last = req["messages"][-1]
            if last.get("content") in ("Dispatch the pair", "Named dispatch", "Unknown dispatch", "Pinned named dispatch"):
                fields = delegate_fields(req, background=True if last["content"] == "Dispatch the pair" else None)
                assert {"router", "router-prompt", "pinned"} <= set(fields["profile"]["enum"])
                assert "missing" not in fields["profile"]["enum"]
                tasks = [{"task": task} for task in ("first child", "second child")]
                if last["content"] != "Dispatch the pair":
                    tasks[1]["profile"] = "router" if last["content"] == "Named dispatch" else "missing"
                if last["content"] == "Pinned named dispatch":
                    for task in tasks:
                        task["profile"] = "router-prompt"
                delta = {"tool_calls": [{"index": 0, "id": "dispatch_1", "type": "function",
                         "function": {"name": "delegate", "arguments": json.dumps({"tasks": tasks})}}]}
                finish = "tool_calls"
            elif last.get("content") == "Dispatch unpinned profiles":
                tasks = [{"task": "Unpinned " + child, "profile": "remote"} for child in ("first", "second")]
                delta = {"tool_calls": [{"index": 0, "id": "dispatch_1", "type": "function",
                         "function": {"name": "delegate", "arguments": json.dumps({"tasks": tasks})}}]}
                finish = "tool_calls"
            elif last.get("content") in ("Unpinned first", "Unpinned second"):
                child_senders[last["content"]] = provider_sender(self.client_address[1], self.server.coordinator_pid)
                delta = {"content": "Ran " + last["content"]}
            elif last.get("content") in ("first child", "second child"):
                child_senders[last["content"]] = provider_sender(self.client_address[1], self.server.coordinator_pid)
                if last["content"] == "second child":
                    delta = {"tool_calls": [{"index": 0, "id": "child_edit", "type": "function",
                             "function": {"name": "edit_file", "arguments": json.dumps({
                                 "path": "sample.txt", "old": "fixture history", "new": "child edit"})}}]}
                    finish = "tool_calls"
                else:
                    delta = {"content": "first child done"}
            elif last.get("tool_call_id") == "child_edit":
                delta = {"content": "second child done"}
            elif last.get("tool_call_id") == "dispatch_1":
                delta = {"content": "Dispatch finished"}
            if req["messages"][-1].get("content") == "Launch a background fixture":
                arguments = {"command": "printf job-output; while test ! -f job-release; do sleep 0.02; done"}
                delta = {"tool_calls": [{"index": 0, "id": "launch_job", "type": "function",
                          "function": {"name": "start_background", "arguments": json.dumps(arguments)}}]}
                finish = "tool_calls"
            text = last.get("content") or ""
            if text == "Dispatch short children in sequence":
                # A group default after tasks must still apply. The second child
                # selects its own profile, and an empty agent inherits each role.
                delta, finish = tool_answer("delegate", {"tasks": [
                    {"task": "Credit fixture A", "agent": ""},
                    {"task": "Credit fixture B", "profile": "short-child"}],
                    "profile": "router-prompt"}, "budget-group")
            elif text == "Try a limited dispatch":
                delta, finish = tool_answer("delegate", {"tasks": [{"task": "Credit fixture A"},
                    {"task": "Credit fixture B"}]}, "budget-group")
            elif text in ("Credit fixture A", "Credit fixture B", "Credit fixture C"):
                if text == "Credit fixture A":
                    assert req["model"] == "router/model.v1", req["model"]
                elif text == "Credit fixture B":
                    assert req["model"] == "local/model.v1", req["model"]
                delta = {"content": text + " finished"}
            elif last.get("tool_call_id") == "budget-group":
                if any(m.get("content") == "Try a limited dispatch" for m in req["messages"]):
                    assert "status=limit" in text and "side_effects_possible=false" in text, text
                    assert "590 worst-case requests for 2 task(s), with 64 remaining" in text, text
                    # A profile with one tool round fits the explicit budget.
                    delta, finish = tool_answer("delegate", {"profile": "short-child",
                        "tasks": [{"task": "Credit fixture C"}]}, "budget-next")
                else:
                    members = json.loads(text.split("\n", 1)[1])["members"]
                    assert [m["result"] for m in members] == ["Credit fixture A finished", "Credit fixture B finished"], members
                    delta, finish = tool_answer("delegate", {"tasks": [
                        {"task": "Credit fixture conflict", "background": True}], "background": False}, "conflict-mode")
            elif last.get("tool_call_id") == "conflict-mode":
                assert "side_effects_possible=false" in text and "one background mode" in text, text
                delta, finish = tool_answer("delegate", {"tasks": [
                    {"task": "Credit fixture C", "background": True}]}, "budget-async")
            elif last.get("tool_call_id") == "budget-next":
                member, = json.loads(text.split("\n", 1)[1])["members"]
                assert member["result"] == "Credit fixture C finished", member
                delta = {"content": "Final child finished"}
            elif any(m.get("tool_call_id") == "budget-async" for m in req["messages"]):
                receipt = next(m for m in req["messages"] if m.get("tool_call_id") == "budget-async")
                assert json.loads(receipt["content"].split("\n", 1)[1])["state"] == "accepted"
                if (last.get("name") or "").endswith("-result") and "Credit fixture C finished" in text:
                    delta = {"content": "Final child finished"}
            if text == "Reply while the job is live":
                delta, finish = tool_answer("edit_file", {"path": "sample.txt", "old": "fixture history",
                                                          "new": "unexpected change"}, "blocked-edit")
            elif last.get("tool_call_id") == "blocked-edit":
                assert "workspace background job is active" in text
                assert "side_effects_possible=false" in text
            elif text == "Search from the current workspace":
                search = next(t["function"] for t in req["tools"] if t["function"]["name"] == "search")
                assert "Omit path" in search["description"]
                assert search["parameters"]["properties"]["path"]["minLength"] == 1
                delta, finish = tool_answer("search", {"pattern": "workspace launch marker", "path": ""}, "empty-search-path")
            elif last.get("tool_call_id") == "empty-search-path":
                assert "invalid-argument" in text and "Omit path" in text
                assert "side_effects_possible=false" in text
                delta, finish = tool_answer("search", {"pattern": "workspace launch marker"}, "current-scope-search")
            elif last.get("tool_call_id") == "current-scope-search":
                assert "status=ok" in text and "launch-marker.txt" in text, text[:800]
                delta = {"content": "Search launched"}
            elif text == "Use the same instructions in two directories":
                delta, finish = tool_answer("run_command", {"cwd":"plain", "command":"printf x >> ran"}, "plain-command")
            elif last.get("tool_call_id") == "plain-command":
                assert "status=ok" in text, text
                delta, finish = tool_answer("read_file", {"path":"sample.txt"}, "back-to-root")
            elif last.get("tool_call_id") == "back-to-root":
                assert "status=ok" in text and "fixture history" in text, text
                delta = {"content": "Same rules"}
            elif text == "Read the nested team file":
                delta, finish = tool_answer("read_file", {"path": "team/sample.txt"}, "team-request")
            elif last.get("tool_call_id") == "team-request":
                assert "instruction context changed" in text and "team/AGENTS.md added" in text
                assert "The team instruction." in req["messages"][0]["content"]
                delta, finish = tool_answer("read_file", {"path": "team/sample.txt"}, "team-retry")
            elif last.get("tool_call_id") == "team-retry":
                assert "status=ok" in text and "team fixture" in text
                delta = {"content": "Read the team file"}
            if text in ("Coordinate callbacks", "Cancel waiting child", "Resolve foreground question"):
                foreground = text == "Resolve foreground question"
                tasks = [{"task": "Send a progress note"}, {"task": "Ask which color to use"}]
                if foreground:
                    tasks = [{"task": "Ask from a foreground task"}]
                names = {entry["function"]["name"] for entry in req["tools"]}
                assert {"reply_to_child", "receive_messages", "send_message"}.isdisjoint(names)
                delta, finish = tool_answer("delegate", {"background": not foreground, "tasks": tasks}, "callbacks")
            elif text == "Send a progress note":
                delta, finish = tool_answer("send_message", {"agent_id": "parent", "message": "Progress note"}, "notify")
            elif text in ("Ask which color to use", "Ask from a foreground task"):
                names = {entry["function"]["name"] for entry in req["tools"]}
                assert "send_message" in names and "reply_to_child" not in names
                sender = next(t["function"] for t in req["tools"] if t["function"]["name"] == "send_message")
                assert sender["parameters"]["properties"]["wait_for_reply"]["type"] == "boolean"
                delta, finish = tool_answer("send_message", {"agent_id": "parent", "message": "Which color?",
                                        "wait_for_reply": True}, "ask-color")
            elif last.get("tool_call_id") == "ask-color":
                if "foreground" in text:
                    assert "status=denied" in text
                    delta = {"content": "Foreground task returned its question"}
                else:
                    assert text.endswith("\ncerulean"), text
                    delta = {"content": "Child chose cerulean"}
            elif last.get("tool_call_id") == "callbacks" and "Foreground task returned its question" in text:
                delta = {"content": "Foreground join finished"}
            if any(m.get("content") in ("Coordinate callbacks", "Cancel waiting child") for m in req["messages"]):
                asking = next((m for m in req["messages"] if (m.get("name") or "").endswith("-message")
                               and "Which color?" in (m.get("content") or "")), None)
                replied = any(m.get("tool_call_id") == "color-reply" for m in req["messages"])
                cancelled = any(m.get("content") == "Cancel waiting child" for m in req["messages"])
                if asking and not replied and not cancelled:
                    assert release_reply.wait(8), "wait state never reached the observer"
                    key = re.search(r"with request_id ([^\s]+)\.\n", asking["content"]).group(1)
                    reply = next(t["function"] for t in req["tools"] if t["function"]["name"] == "reply_to_child")
                    assert reply["parameters"]["properties"]["request_id"]["enum"] == [key]
                    delta, finish = tool_answer("reply_to_child", {"request_id": key, "message": "cerulean"}, "color-reply")
                elif (last.get("name") or "").endswith("-result") and "Child chose cerulean" in text:
                    delta = {"content": "Parent confirmed the color"}
                elif asking and cancelled and (last.get("name") or "").endswith("-result") and "status=4 " in text:
                    delta = {"content": "Parent confirmed cancellation"}
            frame = {"choices": [{"index": 0, "delta": delta, "finish_reason": finish}]}
            if req["model"] == "fixture/tiny":
                frame["usage"] = {"prompt_tokens": 11, "completion_tokens": 2}
            body = ("data: " + json.dumps(frame) + "\n\ndata: [DONE]\n\n").encode()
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

    def wait_for(path, fragment, process):
        end = time.monotonic() + 8
        while time.monotonic() < end:
            text = path.read_text()
            if fragment in text:
                return text
            if process.poll() is not None:
                break
            time.sleep(0.02)
        raise AssertionError((fragment, path.read_text(), process.poll()))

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
        run("config", "set", "providers.router.limits.max-output-tokens", "650")
        run("config", "set", "providers.local.limits.max-output-tokens", "600")
        run("config", "set", "providers.local.models.coder.limits.max-output-tokens", "550")
        run("config", "set", "profiles.local.limits.max-output-tokens", "500")
        run("config", "set", "providers.local.models.coder.overrides.parallel-tool-calls", "false")
        run("config", "commit")
        assert run("config", "models", "discover", "router") == "router/model.v1\n"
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
        assert first["max_tokens"] == 650 and local["max_completion_tokens"] == 500
        assert first["tools"] == local["tools"]
        functions = {tool["function"]["name"]: tool["function"] for tool in first["tools"]}
        assert "nonempty relative path" in functions["read_file"]["description"]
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

        legacy = root / "legacy.conf"
        legacy.write_text("limits.max-output-tokens = 440\n")
        args = ["--profile", "local", "--config", legacy, "--no-store", "--prompt", "Hello"]
        run(*args)
        assert requests[-1][0]["max_completion_tokens"] == 440
        env["COG_MAX_OUTPUT_TOKENS"] = "430"
        run(*args)
        assert requests[-1][0]["max_completion_tokens"] == 430
        run(*args, "--max-output-tokens", "420")
        assert requests[-1][0]["max_completion_tokens"] == 420
        del env["COG_MAX_OUTPUT_TOKENS"]

        run("config", "revert")
        settings = root / "config" / "cog"
        (settings / "agents").mkdir()
        role = settings / "agents" / "reviewer.md"
        role.write_text("---\ncog-agent: 1\nname: reviewer\ndescription: Review\n"
                        "tools: read_file\n---\nReview findings carefully.\n")
        system = settings / "rules.md"
        system.write_text("The pinned host rule.\n")
        (settings / "child.md").write_text("The selected child rule.\n")
        for path, value in {
            "profiles.short-child.provider": "local", "profiles.short-child.model": "coder",
            "profiles.short-child.limits.max-tool-rounds": "1",
            "profiles.router-prompt.provider": "router", "profiles.router-prompt.model": "coder",
            "profiles.router-prompt.system-prompt": "child", "prompts.child.file": "child.md",
            "profiles.pinned.provider": "local", "profiles.pinned.model": "coder",
            "profiles.pinned.system-prompt": "house", "prompts.house.file": "rules.md",
            "profiles.router-pinned.provider": "router", "profiles.router-pinned.model": "coder",
            "profiles.router-pinned.system-prompt": "house",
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
        assert "unavailable" in replies["unsolicited_edit"] or "policy denied" in replies["unsolicited_edit"]
        assert sample.read_text() == "team fixture"

        launch_scope = root / "launch-scope"
        launch_scope.mkdir()
        (launch_scope / "launch-marker.txt").write_text("workspace launch marker")
        assert run("--profile", "pinned", *common, "--working-directory", "launch-scope", "--session", "tool-launch",
                   "--prompt", "Search from the current workspace") == "Search launched\n"

        (root / "plain").mkdir()
        before = len(requests)
        assert run("--profile", "pinned", *common, "--session", "equivalent-scope",
                   "--prompt", "Use the same instructions in two directories") == "Same rules\n"
        assert len(requests) == before + 3
        assert (root / "plain/ran").read_text() == "x"

        # The first workspace-owned source can be below a settings-only startup scope.
        assert run("--profile", "pinned", *common, "--session", "nested-scope",
                   "--prompt", "Read the nested team file") == "Read the team file\n"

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
        before = len(requests)
        assert run("--profile", "pinned", *common, "--session", "greeting",
                   "--prompt", "Delegate a greeting") == "The child greeted us\n"
        assert len(requests) == before + 3
        assert "The pinned host rule." in requests[before + 1][0]["messages"][0]["content"]

        before = len(requests)
        greeting_out = root / "greeting-stdout"
        greeting_err = root / "greeting-stderr"
        with greeting_out.open("w") as out, greeting_err.open("w") as err:
            process = subprocess.Popen([cli, "--profile", "router-pinned", *common,
                                        "--tool-policy", "ask", "--session", "ask-greeting",
                                        "--prompt", "Delegate a greeting", "--interactive"],
                                       env=env, stdin=subprocess.PIPE, stdout=out, stderr=err, text=True)
            try:
                approval = wait_for(greeting_err, "Type allow or deny:", process)
                assert "Allow tool delegate" in approval
                assert len(requests) == before + 1
                process.stdin.write("allow\n")
                process.stdin.flush()
                wait_for(greeting_out, "The child greeted us", process)
                process.stdin.write("/quit\n")
                process.stdin.flush()
                assert process.wait(timeout=8) == 0, greeting_err.read_text()
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait()
        assert len(requests) == before + 3
        assert all(request["model"] == "router/model.v1" and auth == "Bearer first"
                   for request, auth, _ in requests[before:])
        assert "The pinned host rule." in requests[before + 1][0]["messages"][0]["content"]
        assert run("--profile", "router-pinned", *common, "--session", "scope-refusal",
                   "--prompt", "Delegate a scope refusal") == "Both children finished\n"
        retrieval = ["--profile", "router-pinned", *common, "--max-tool-output-bytes", "16384"]
        assert run(*retrieval, "--session", "durable-reply",
                   "--prompt", "Delegate a long reply") == "The child reply is durable\n"
        before = len(requests)
        assert run(*retrieval, "--session", "refused-profile",
                   "--prompt", "Try an explicit profile") == "Profile refused\n"
        assert len(requests) == before + 2
        ui = root / "ui"
        native = ["--headless", "--socket", ui, "--workers", "1", "--worker-socket", root / "workers",
                  "--child-tools", "read", "--children", "2", "--child-requests", "64", *common]
        assert "--worker-socket" in run("--help")
        run(*native, "--profile", "unknown-profile", ok=False)
        bad_socket = subprocess.run([cli, "--headless", "--socket", ui, "--worker-socket", ui, "--workers", "1"],
                                    env=env, text=True, capture_output=True, timeout=5)
        assert bad_socket.returncode == 2 and "--worker-socket" in bad_socket.stderr
        before = len(requests)
        views = root / "controller.out"

        def headless_turn(arguments, prompt, expected, defaults=False):
            socket = root / ".cog.sock" if defaults else ui
            address = [] if defaults else [ui]
            with subprocess.Popen([cli, *arguments], cwd=root, env=env, stderr=subprocess.PIPE) as host:
                try:
                    for server in servers:
                        server.coordinator_pid = host.pid
                    wait_for_host(socket.exists, [host])
                    if defaults:
                        assert (root / ".cog-store").is_dir()
                        collision = subprocess.run([cli, "--headless", "--mock"], cwd=root,
                                                   env=env, capture_output=True, timeout=8)
                        assert collision.returncode != 0 and b"cannot bind coordinator socket" in collision.stderr and socket.exists()
                    with views.open("w") as output, subprocess.Popen([cli, "--attach", *address], cwd=root, env=env,
                            stdin=subprocess.PIPE, stdout=output, text=True) as controller:
                        try:
                            wait_for_host(lambda: replacements(views), [host, controller])
                            if prompt == "A fitting second attempt":
                                controller.stdin.write("x" * 7000 + "\n")
                                controller.stdin.flush()
                                assert wait_for_host(lambda: command_receipt(views, 1), [host, controller])["result"] == -17
                            controller.stdin.write(prompt + "\n")
                            controller.stdin.flush()
                            if prompt in ("Coordinate callbacks", "Cancel waiting child"):
                                def waiting_child():
                                    return next((a[0] for v in replacements(views) for a in v["agents"]
                                                 if a[7] == "Waiting for parent reply"), None)
                                child_id = wait_for_host(waiting_child, [host, controller], 12)
                                if prompt == "Cancel waiting child":
                                    # The other child's terminal update can supersede the
                                    # observed projection while the controller sends cancel.
                                    for serial in range(2, 18):
                                        controller.stdin.write(f"/cancel {child_id}\n")
                                        controller.stdin.flush()
                                        result = wait_for_host(lambda: command_receipt(views, serial), [host, controller])
                                        if result["result"] == 0:
                                            break
                                        assert result["result"] == -9, result
                                        assert any(a[0] == child_id and a[7] == "Waiting for parent reply"
                                                   for a in replacements(views)[-1]["agents"])
                                    else:
                                        raise AssertionError("all cancel commands raced with projection updates")
                                release_reply.set()
                            if prompt == "Truncate this response":
                                def incomplete():
                                    return next((item[0] for view in replacements(views)
                                                 for item in view["items"] if item[0] != "0" and
                                                 item[1:] == [2, 1, "First part"]), None)
                                node = wait_for_host(incomplete, [host, controller])
                                controller.stdin.write(f"/continue {node} Finish this response\n")
                                controller.stdin.flush()
                            wait_for_host(lambda: any(v["items"] and v["items"][-1][1:] == [2, 0, expected]
                                                 and any(item[3] == prompt for item in v["items"])
                                                 for v in replacements(views)), [host, controller], 20)
                            controller.stdin.write("/shutdown\n" if defaults else "/quit\n")
                            controller.stdin.flush()
                            if defaults:
                                assert host.wait(timeout=8) == 0
                            else:
                                assert controller.wait(timeout=6) == 0
                        finally:
                            controller.terminate()
                            controller.wait(timeout=6)
                finally:
                    host.terminate()
                    _, diagnostic = host.communicate(timeout=8)
                    assert host.returncode == 0, (prompt, diagnostic, views.read_text()[-3072:])
                    if prompt == "Unknown dispatch":
                        assert b"unknown child profile" in diagnostic
            return host.pid

        # Reproduce the round limit used by the failed live parent sessions.
        large = ["--headless", "--socket", ui, *common, "--profile", "pinned",
                 "--max-tool-rounds", "294", "--max-retries", "0"]
        for prompt, args, session, expected_children in [
            ("Dispatch short children in sequence", [], "no-child-budget", ["A", "B", "C"]),
            ("Try a limited dispatch", ["--child-requests", "64"], "child-budget", ["C"]),
        ]:
            start = len(requests)
            headless_turn([*large, *args, "--session", session], prompt, "Final child finished")
            children = [req["messages"][-1]["content"] for req, _, _ in requests[start:]
                        if req["messages"][-1].get("role") == "user" and
                        req["messages"][-1]["content"].startswith("Credit fixture")]
            assert sorted(children) == ["Credit fixture " + name for name in expected_children], children

        headless_turn(["--headless", "--socket", ui, *retrieval, "--session", "headless-long"],
                      "Headless long reply", "Headless reply recovered")
        for prompt, expected, arguments, session in (
                ("Coordinate callbacks", "Parent confirmed the color", ["--headless", "--socket", ui, *common], "callbacks-local"),
                ("Coordinate callbacks", "Parent confirmed the color", native, "callbacks-native"),
                ("Cancel waiting child", "Parent confirmed cancellation", native, "callbacks-cancel"),
                ("Resolve foreground question", "Foreground join finished", ["--headless", "--socket", ui, *common], "callbacks-join")):
            release_reply.clear()
            headless_turn([*arguments, "--profile", "pinned", "--session", session], prompt, expected)
        headless_turn(["--headless", "--socket", ui, *common, "--profile", "pinned", "--session", "truncated"],
                      "Truncate this response", "complete")
        before = len(requests)
        env["COG_MAX_REQUEST_BYTES"] = "4194304"
        coordinator = headless_turn([*native, "--session", "dispatch", "--profile", "pinned"],
                                    "Dispatch the pair", "Dispatch finished")
        assert set(child_senders) == {"first child", "second child"}
        assert child_senders["first child"] == coordinator and child_senders["second child"] != coordinator
        dispatched = [row[0] for row in requests[before:]]
        assert all(row[1:] == ("Bearer second", "/v1/chat/completions") for row in requests[before:])
        assert len(dispatched) == 5, [r["messages"][-1] for r in dispatched]
        for request in dispatched:
            assert request["max_completion_tokens"] == 550
            assert "The pinned host rule." in request["messages"][0]["content"]
            assert request["parallel_tool_calls"] is False
        for child in dispatched[1:-1]:
            names = {t["function"]["name"] for t in child["tools"]}
            assert "read_file" in names and not {"run_command", "delegate", "edit_file"} & names
        denied = next(r["messages"][-1] for r in dispatched if r["messages"][-1].get("tool_call_id") == "child_edit")
        assert "this tool is unavailable here" in denied["content"], denied
        assert (root / "sample.txt").read_text() == "fixture history"
        result = dispatched[-1]["messages"][-1]
        assert result["tool_call_id"] == "dispatch_1"
        assert all(task + " done" in result["content"] for task in ("first child", "second child"))
        launch = ["--headless", "--profile", "local", "--workers", "1", "--tool-policy", "allow",
                  "--child-tools", "read"]
        before = len(requests)
        pid = headless_turn(launch, "Named dispatch", "Dispatch finished", defaults=True)
        named = requests[before:]
        assert child_senders["first child"] == pid and child_senders["second child"] != pid
        assert len(named) == 5, named
        assert {r["model"] for r, _, _ in named} == {"router/model.v1", "local/model.v1"}
        for request, auth, _ in named:
            if request["model"] == "router/model.v1":
                assert auth == "Bearer first" and request["max_tokens"] == 500
                names = {t["function"]["name"] for t in request["tools"]}
                assert "read_file" in names and not {"edit_file", "delegate"} & names
            else:
                assert auth == "Bearer second"
        assert "second child done" in named[-1][0]["messages"][-1]["content"]
        assert (root / "sample.txt").read_text() == "fixture history"
        before = len(requests)
        headless_turn(launch, "Unknown dispatch", "Dispatch finished", defaults=True)
        refused = requests[before:]
        assert len(refused) == 2 and "not-found" in refused[-1][0]["messages"][-1]["content"], refused
        for parent, workers in (("local", True), ("pinned", True), ("pinned", False)):
            before = len(requests)
            host_args = native if workers else ["--headless", "--socket", ui, "--child-tools", "read", *common]
            headless_turn([*host_args, "--profile", parent], "Pinned named dispatch", "Dispatch finished")
            selected = requests[before:]
            assert len(selected) == 5, [(r["model"], r["messages"][-1]) for r, _, _ in selected]
            for request, auth, _ in selected[1:-1]:
                assert request["model"] == "router/model.v1" and auth == "Bearer first"
                assert "The selected child rule." in request["messages"][0]["content"]
                if parent == "pinned":
                    assert "The pinned host rule." in request["messages"][0]["content"]
            assert "second child done" in selected[-1][0]["messages"][-1]["content"]
        del env["COG_MAX_REQUEST_BYTES"]
        # Exercise the original instruction-free launch with an explicit HTTP contract.
        explicit = ["--endpoint", "openai.chat-completions", "--base-url",
                    f"http://localhost:{servers[-1].server_port}/v1", "--model", "local/model.v1",
                    "--credential-ref", "env:FIXTURE_CHAT"]
        headless_turn([*native, *explicit, "--session", "explicit"], "Explicit launch", "complete")
        assert requests[-1][1:] == ("Bearer second", "/v1/chat/completions")
        headless_turn([*native, "--profile", "local", "--resume", "explicit"],
                      "Use saved connection", "complete")
        assert requests[-1][0]["parallel_tool_calls"] is False
        run("config", "set", "profiles.pinned.limits.max-output-tokens", "700")
        run("config", "commit")
        before = len(requests)
        run("--profile", "pinned", *common, "--resume", "prompt-only", "--max-output-tokens", "549",
            "--prompt", "Incompatible budget", ok=False)
        assert len(requests) == before
        system.unlink()
        role.unlink()
        assert run(*retrieval, "--resume", "durable-reply",
                   "--prompt", "Read the saved child reply") == "Recovered the saved child reply\n"
        assert "".join(durable_pages) == durable_reply
        headless_turn([*native, "--resume", "dispatch", "--profile", "pinned"],
                      "Recall the dispatch", "complete")
        assert requests[-1][0]["max_completion_tokens"] == 550
        history = requests[-1][0]["messages"]
        assert "The pinned host rule." in history[0]["content"] and result in history
        local_host = ["--headless", "--socket", ui, *common]
        headless_turn([*local_host, "--resume", "review", "--agent", "reviewer"],
                      "Recall the review", "complete")
        assert requests[-1][0]["tools"] == initial["tools"]
        assert requests[-1][0]["messages"][0] == initial["messages"][0]
        run(*native, "--resume", "dispatch", "--agent", "reviewer", ok=False)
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

        jobs = ["--profile", "local", "--store", str(root / "store"), "--workspace", tmp,
                "--job-timeout-ms", "10000", "--max-jobs", "2", "--job-output-bytes", "128"]
        before = len(requests)
        for invalid in [
            ["--job-timeout-ms", "10", "--job-timeout-ms", "20"],
            ["--job-timeout-ms", "-1"],
            ["--job-timeout-ms", "4294967296"],
            ["--job-timeout-ms", "10", "--max-jobs", "0"],
            ["--job-timeout-ms", "10", "--job-output-bytes", "65537"],
            ["--job-timeout-ms", "10", "--job-output-bytes", "8192", "--max-tool-output-bytes", "4096"],
        ]:
            run("--profile", "local", *common, *invalid, "--prompt", "Rejected job settings", ok=False)
        assert len(requests) == before
        env["COG_JOB_TIMEOUT_MS"] = "10000"
        run("--profile", "local", "--no-store", "--job-timeout-ms", "0", "--prompt", "Disable inherited jobs")
        del env["COG_JOB_TIMEOUT_MS"]
        assert "tools" not in requests[-1][0]

        output = root / "job-stdout"
        diagnostic = root / "job-stderr"
        with output.open("w") as out, diagnostic.open("w") as err:
            process = subprocess.Popen([cli, *jobs, "--tool-policy", "ask", "--session", "job-live",
                                        "--prompt", "Launch a background fixture", "--interactive"],
                                       env=env, stdin=subprocess.PIPE, stdout=out, stderr=err, text=True)
            try:
                approval = wait_for(diagnostic, "Type allow or deny:", process)
                assert "Allow tool start_background" in approval and "job-release" in approval
                assert " accepted" not in approval

                def line(value):
                    process.stdin.write(value + "\n")
                    process.stdin.flush()

                line("allow")
                wait_for(diagnostic, " accepted", process)
                receipt = next(row for row in diagnostic.read_text().splitlines() if " accepted" in row)
                token = receipt.split()[-2]
                assert token.startswith("job-") and len(token) == 20, receipt
                wait_for(output, "complete\n", process)
                before = len(requests)
                line("/job-status " + token)
                assert "job-output" not in wait_for(output, '"state":"running"', process)
                line("/job-status " + token + " trailing")
                wait_for(diagnostic, "job command: invalid-argument", process)
                line("/job-status job-ffffffffffffffff")
                wait_for(diagnostic, "job command: not-found", process)
                assert len(requests) == before
                line("Reply while the job is live")
                wait_for(output, "complete\n", process)
                end = time.monotonic() + 5
                while output.read_text().count("complete\n") != 2 and time.monotonic() < end:
                    time.sleep(0.02)
                assert output.read_text().count("complete\n") == 2
                assert len(requests) == before + 2
                assert (root / "sample.txt").read_text() == "fixture history"
                line("/job-status " + token)
                end = time.monotonic() + 5
                while output.read_text().count('"state":"running"') != 2 and time.monotonic() < end:
                    time.sleep(0.02)
                assert output.read_text().count('"state":"running"') == 2
                line("/job-cancel " + token)
                line("/job-cancel " + token)
                end = time.monotonic() + 5
                while "cancelled" not in output.read_text() and time.monotonic() < end:
                    line("/job-status " + token)
                    time.sleep(0.05)
                assert '"state":"cancelled"' in output.read_text()
                assert output.read_text().count("Job cancellation requested") == 2
                assert len(requests) == before + 2
                line("/quit")
                assert process.wait(timeout=8) == 0, diagnostic.read_text()
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=15)
                process.stdin.close()

        one_shot = subprocess.run([cli, *jobs, "--tool-policy", "allow", "--session", "job-one-shot",
                                   "--prompt", "Launch a background fixture"], env=env, text=True,
                                  capture_output=True, timeout=8, check=True)
        assert one_shot.stdout == "complete\n"
        receipt = next(row for row in one_shot.stderr.splitlines() if " accepted" in row)
        token = receipt.split()[-2]
        stopped = subprocess.run([cli, *jobs, "--tool-policy", "allow", "--resume", "job-one-shot"],
                                 env=env, input="/job-status " + token + "\n/quit\n",
                                 text=True, capture_output=True, timeout=8, check=True)
        assert '"state":"cancelled"' in stopped.stdout
        # Exercise the versioned store through ordinary launches, not by
        # calling the resolver from the fixture.
        env["XDG_CONFIG_HOME"] = str(root / "config-v1")
        env["COG_MAX_OUTPUT_TOKENS"] = "7"
        versioned = Path(env["XDG_CONFIG_HOME"]) / "cog"
        versioned.mkdir(parents=True)
        (versioned / "prompt.md").write_text("Versioned prompt fragment.")
        (versioned / "first.md").write_text(
            "---\nname: stale-name\ntools: [edit_file]\n---\nFirst role fragment.")
        (versioned / "second.md").write_text("Second role fragment.")
        (versioned / "trust.pem").write_bytes(cert.read_bytes())
        schema = {
            "schema-version": 1,
            "models": {
                "base": {"service-id": "local/base.v1", "context-window-tokens": 32768,
                         "max-output-tokens": 90, "tool-calls": "parallel"},
                "alternate": {"service-id": "local/alt.v1", "context-window-tokens": 2048,
                              "tool-calls": "none"},
            },
            "providers": {
                "lab": {"protocol": "openai.chat-completions",
                        "base-url": f"http://localhost:{servers[1].server_port}/v2",
                        "models": {"base": {"service-id": "local/base.v2", "max-output-tokens": 40,
                                            "tool-calls": "single"},
                                   "alternate": {}}},
                "gateway": {"protocol": "openrouter.chat-completions",
                            "base-url": f"https://localhost:{servers[0].server_port}/v2",
                            "ca-bundle": "trust.pem", "models": {"base": {}}},
            },
            "profiles": {
                "main": {"provider": "lab", "model": "base", "system-prompt": "house",
                         "agents": ["second", "first"], "limits": {"max-output-tokens": 60}},
                "remote": {"provider": "gateway", "model": "base"},
                "plain": {"provider": "lab", "model": "base"},
            },
            "prompts": {"house": {"file": "prompt.md"}},
            "agents": {
                "first": {"description": "First role", "instructions": "first.md",
                          "preferred-models": ["base"], "tools": ["read_file"]},
                "second": {"description": "Second role", "instructions": "second.md",
                           "preferred-models": ["alternate"]},
            },
            "defaults": {"profile": "main", "tool-policy": "allow", "workspace": tmp,
                         "store": {"mode": "durable", "directory": "~/versioned-store"},
                         "limits": {"max-output-tokens": 35, "max-retries": 0},
                         "jobs": {"timeout-ms": 0, "max-retained": 3, "output-bytes": 4096}},
        }
        (versioned / "settings.json").write_text(json.dumps(schema))
        assert run("config", "models", "discover", "lab") == "router/model.v1\n"
        assert run("config", "models", "discover", "gateway") == "router/model.v1\n"
        # Both child placements must carry the explicitly selected provider/model
        # even when neither profile has files to pin in an instruction capsule.
        before = len(requests)
        coordinator = headless_turn(["--headless", "--socket", ui, "--worker-socket", str(root / "plain-worker"),
                                     "--workers", "1", "--session", "plain-parent", "--profile", "plain"],
                                    "Dispatch unpinned profiles", "Dispatch finished")
        dispatched = requests[before:]
        assert len(dispatched) == 4, dispatched
        assert child_senders["Unpinned first"] == coordinator and child_senders["Unpinned second"] != coordinator
        for child, auth, path in dispatched[1:-1]:
            assert (child["model"], auth, path) == ("local/base.v1", None, "/v2/chat/completions")
            assert "max_tokens" in child
            assert not {"read_file", "edit_file", "delegate"} & {t["function"]["name"] for t in child.get("tools", [])}
        assert dispatched[0][0]["model"] == dispatched[-1][0]["model"] == "local/base.v2"
        assert run("--no-store", "--prompt", "Versioned default") == "complete\n"
        request, authorization, path = requests[-1]
        assert (request["model"], request["max_completion_tokens"], authorization, path) == (
            "local/alt.v1", 60, None, "/v2/chat/completions")
        assert "tools" not in request
        prompt_text = request["messages"][0]["content"]
        assert prompt_text.index("Versioned prompt fragment.") < prompt_text.index("Second role fragment.")
        assert prompt_text.index("Second role fragment.") < prompt_text.index("First role fragment.")
        assert "stale-name" not in prompt_text and "edit_file" not in prompt_text
        assert "side_effects_possible" not in prompt_text

        assert run("--profile", "main", "--session", "versioned", "--max-output-tokens", "99",
                   "--prompt", "Versioned explicit") == "complete\n"
        request, authorization, path = requests[-1]
        assert (request["model"], request["max_completion_tokens"], authorization) == ("local/base.v2", 40, None)
        assert request["parallel_tool_calls"] is False
        declared = {row["function"]["name"] for row in request["tools"]}
        assert {"read_file"} <= declared
        assert not ({"search", "edit_file", "run_command"} & declared)
        assert "versioned" in run("--sessions")
        assert (root / "versioned-store").is_dir()

        assert run("--profile", "remote", "--no-store", "--prompt", "Versioned remote") == "complete\n"
        request, authorization, path = requests[-1]
        assert (request["model"], request["max_tokens"], authorization, path) == (
            "local/base.v1", 35, None, "/v2/chat/completions")
        assert run("--model", "base", "--no-store", "--prompt", "Versioned model override") == "complete\n"
        assert requests[-1][0]["model"] == "local/base.v2"
        # Identical prepared history across independent no-store launches lets
        # the HTTP peer verify both sides of the actual combined token boundary.
        schema["models"]["tiny"] = {"service-id": "fixture/tiny", "tool-calls": "none"}
        schema["providers"]["lab"]["models"]["tiny"] = {}
        schema["profiles"]["budget"] = {
            "provider": "lab", "model": "tiny", "limits": {"max-output-tokens": 97}}
        settings = versioned / "settings.json"
        settings.write_text(json.dumps(schema))
        args = ["--profile", "budget", "--no-store", "--prompt", "Snow 雪 and a quote: \""]
        assert run(*args) == "complete\n"
        request = requests[-1][0]
        assert request["max_completion_tokens"] == 97
        input_budget = request_sizes[-1] - 2 + 16 + 8 * len(request["messages"])
        usage = subprocess.run([cli, "--usage", *args], text=True, env=env, capture_output=True, check=True, timeout=15)
        assert f"request budget (wire estimate): input={input_budget} requested-output=97 allowed-output=97" in usage.stderr
        assert "reported usage: input=11 output=2" in usage.stderr
        wire_size = request_sizes[-1]
        env["COG_MAX_REQUEST_BYTES"] = str(wire_size)
        assert run(*args) == "complete\n"
        before = len(requests)
        for ceiling in (str(wire_size - 1), "0", "invalid", ""):
            env["COG_MAX_REQUEST_BYTES"] = ceiling
            run(*args, ok=False)
        assert len(requests) == before
        del env["COG_MAX_REQUEST_BYTES"]
        schema["models"]["tiny"]["context-window-tokens"] = input_budget + 7
        settings.write_text(json.dumps(schema))
        assert run(*args) == "complete\n"
        assert requests[-1][0]["max_completion_tokens"] == 7
        schema["models"]["tiny"]["context-window-tokens"] = input_budget
        settings.write_text(json.dumps(schema))
        before = len(requests)
        run(*args, ok=False)
        run(*args[:-1], args[-1] + "x" * 1000, ok=False)
        assert len(requests) == before
        schema["models"]["tiny"]["context-window-tokens"] = 4096
        settings.write_text(json.dumps(schema))
        env["COG_MAX_REQUEST_BYTES"] = "4096"
        headless_turn(["--headless", "--socket", ui, "--profile", "budget", "--session", "budget-retry"],
                      "A fitting second attempt", "complete")
        assert len(requests) == before + 1
        assert all("xxx" not in (m.get("content") or "") for m in requests[-1][0]["messages"])
        del env["COG_MAX_REQUEST_BYTES"]
        before = len(requests)
        run("--model", "unknown", "--no-store", "--prompt", "Unavailable model", ok=False)
        (versioned / "first.md").write_text("---\nUnterminated header")
        run("--no-store", "--prompt", "Unreadable instructions", ok=False)
        assert len(requests) == before
    finally:
        for server in servers:
            server.shutdown()
            server.server_close()
