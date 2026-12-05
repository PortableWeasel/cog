"""Drive real Chat Completions turns, checkpoint reloads and same-session forks."""
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

cli = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(dir=sys.argv[2]) as tmp:
    root = Path(tmp)
    requests = []
    summaries = []
    reject = {}
    disconnect = set()
    summary_failure = []
    class Peer(http.server.BaseHTTPRequestHandler):
        def do_POST(self):
            req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            rows = req["messages"]
            if rows[-1]["content"] == "Write the updated conversation summary now.":
                assert "tools" not in req
                assert rows[0]["role"] in ("system", "developer")
                assert "Summarize prior conversation" in rows[0]["content"]
                summaries.append(rows)
                reply = "Summary of archived decisions about the red sample."
                if summary_failure:
                    self.send_error(503)
                    return
            else:
                requests.append(req)
                prompt = rows[-1]["content"]
                if prompt in disconnect:
                    self.close_connection = True
                    return
                if reject.get(prompt):
                    code = reject[prompt].pop()
                    body = json.dumps({"error":{"code":code,"message":"context_length_exceeded"}}).encode()
                    self.send_response(400)
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                    return
                reply = "Recorded " + prompt[:12]
            frame = {"choices":[{"index":0,"delta":{"content":reply},"finish_reason":"stop"}]}
            body = ("data: " + json.dumps(frame) + "\n\ndata: [DONE]\n\n").encode()
            self.send_response(200)
            self.send_header("Content-Type","text/event-stream")
            self.send_header("Content-Length",str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        def log_message(self, *args):
            pass
    peer = http.server.ThreadingHTTPServer(("127.0.0.1",0),Peer)
    threading.Thread(target=peer.serve_forever,daemon=True).start()
    cfg = root / "config" / "cog"
    cfg.mkdir(parents=True)
    schema = {"schema-version":1,
              "models":{"m":{"service-id":"budget-model","context-window-tokens":1400,"tool-calls":"none"}},
              "providers":{"lab":{"protocol":"openai.chat-completions","base-url":
                f"http://127.0.0.1:{peer.server_port}/v1","models":{"m":{}}}},
              "profiles":{"p":{"provider":"lab","model":"m","limits":{"max-output-tokens":160,"max-retries":0}}},
              "defaults":{"profile":"p","tool-policy":"deny"}}
    settings = cfg / "settings.json"
    settings.write_text(json.dumps(schema))
    env = {k:v for k,v in os.environ.items() if not k.startswith("COG_")}
    env.update(HOME=tmp,XDG_CONFIG_HOME=str(root/"config"))
    def launch(*args, ok=True, stdin=None):
        result = subprocess.run([cli,"--profile","p","--store",root/"store",*args],input=stdin,
                                env=env,capture_output=True,text=True,timeout=12)
        assert (result.returncode == 0) == ok, (args,result.stdout,result.stderr, len(summaries))
        return result.stdout
    def draft(i):
        return f"exchange-{i:02} " + "Keep the red sample. " * 10
    try:
        for i in range(10):
            launch("--session" if not i else "--resume","root","--prompt",draft(i))
            assert requests[-1]["messages"][-1]["content"] == draft(i)
        assert len(summaries) >= 2, len(summaries)
        assert len(requests) == 10
        assert any(row.get("name") == "conversation_summary" and row["role"] == "assistant"
                   for row in requests[-1]["messages"])
        assert any(any(row.get("name") == "conversation_summary" for row in rows) for rows in summaries)
        original = launch("--resume", "root", "--interactive", stdin="/history\n/quit\n")
        assert all(draft(i) in original for i in range(10)), original[:512]
        # Branch before the first covered range. A summary from the other branch
        # must not disclose material from its later exchanges.
        launch("--fork","root","--from-node","2","--prompt","Early fork")
        assert all(row.get("name") != "conversation_summary" for row in requests[-1]["messages"])
        assert draft(0) in [row.get("content") for row in requests[-1]["messages"]]
        launch("--fork","root","--from-node","20","--prompt","Late fork")
        assert any(row.get("name") == "conversation_summary" for row in requests[-1]["messages"])
        assert all(row.get("content") != "Early fork" for row in requests[-1]["messages"])
        # Relax the local window and exercise definitive remote rejections independently.
        schema["models"]["m"]["context-window-tokens"] = 20000
        settings.write_text(json.dumps(schema))
        for session, code, refusals, ok in [
            ("refused-once", "context_length_exceeded", 1, True),
            ("refused-twice", "context_length_exceeded", 2, False),
            ("unknown-code", "bad_request", 1, False),
            ("ambiguous", None, 1, False),
            ("failed-summary", "context_length_exceeded", 1, False),
        ]:
            launch("--session", session, "--prompt", "First old exchange")
            prompt = "next turn " + session
            if code:
                reject[prompt] = [code] * refusals
            else:
                disconnect.add(prompt)
            if session == "failed-summary":
                summary_failure.append(True)
            before = len(summaries)
            launch("--resume", session, "--prompt", prompt, ok=ok)
            sends = [req for req in requests if req["messages"][-1]["content"] == prompt]
            rebuild = code == "context_length_exceeded" and not summary_failure
            assert len(sends) == (2 if rebuild else 1), (session, sends)
            assert len(summaries) - before == (1 if code == "context_length_exceeded" else 0)
            if rebuild:
                assert any(row.get("name") == "conversation_summary" for row in sends[-1]["messages"])
            summary_failure.clear()
        for i in range(5):
            launch("--session" if not i else "--resume", "smaller", "--prompt", draft(i))
        before = len(summaries)
        schema["models"]["m"]["context-window-tokens"] = 1150
        schema["models"]["m"]["service-id"] = "smaller-model"
        settings.write_text(json.dumps(schema))
        launch("--resume", "smaller", "--prompt", draft(5))
        assert len(summaries) > before and requests[-1]["model"] == "smaller-model"
        before, before_folds = len(requests), len(summaries)
        tested = subprocess.run([sys.argv[3],f"http://127.0.0.1:{peer.server_port}/v1",tmp],
                                env=env,capture_output=True,text=True,timeout=12)
        assert tested.returncode == 0, (tested.stdout,tested.stderr)
        assert len(requests) == before + 1 and len(summaries) == before_folds + 3
    finally:
        peer.shutdown()
        peer.server_close()
