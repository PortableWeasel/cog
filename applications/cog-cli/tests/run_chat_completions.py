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
import time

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
    durable_reply = "A durable child reply. " * 240
    durable_pages = []
    child_sessions = {}

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            assert self.path == "/v1/models"
            assert self.headers["Authorization"] == "Bearer first"
            body = b'{"data":[{"id":"router/model.v1","name":"Display Name"}]}'
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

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
            if last.get("content") == "Delegate a long reply":
                delta = {"tool_calls": [{"index": 0, "id": "delegate_long", "type": "function",
                         "function": {"name": "delegate", "arguments":
                                      '{"tasks":[{"task":"Give the durable fixture reply"}]}'}}]}
                finish = "tool_calls"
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
            if req["messages"][-1].get("content") == "Launch a background fixture":
                arguments = {"command": "printf job-output; while test ! -f job-release; do sleep 0.02; done"}
                delta = {"tool_calls": [{"index": 0, "id": "launch_job", "type": "function",
                          "function": {"name": "start_background", "arguments": json.dumps(arguments)}}]}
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
        system.unlink()
        role.unlink()
        assert run(*retrieval, "--resume", "durable-reply",
                   "--prompt", "Read the saved child reply") == "Recovered the saved child reply\n"
        assert "".join(durable_pages) == durable_reply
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
                assert len(requests) == before + 1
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
                assert len(requests) == before + 1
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
    finally:
        for server in servers:
            server.shutdown()
            server.server_close()
