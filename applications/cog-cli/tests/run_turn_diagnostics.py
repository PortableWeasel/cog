"""Typed outcomes survive restart and remain separate from provider inputs."""
from contextlib import ExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Thread
import json
import os
import subprocess
import sys
import tempfile
import time

from run_headless_local import replacements, wait_for

cli, build = map(Path, sys.argv[1:3])
posts = []

class Provider(BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        assert b"COG-DIAG" not in body
        request = json.loads(body)
        prompt = request["messages"][-1]["content"]
        posts.append(prompt)
        if prompt == "forbidden":
            self.send_response(403)
            reply = b'{"error":{"message":"secret-fixture-error"}}'
        elif prompt == "retry" and posts.count(prompt) == 1:
            self.send_response(429)
            self.send_header("Retry-After", "1")
            reply = b'{"error":{"message":"secret-fixture-error"}}'
        else:
            self.send_response(200)
            self.send_header("Content-Type","text/event-stream")
            event = {"choices":[{"index":0,"delta":{"content":"done"},"finish_reason":"stop"}],
                     "usage":{"prompt_tokens":123,"completion_tokens":4,"total_tokens":127}}
            reply = ("data: " + json.dumps(event) + "\n\ndata: [DONE]\n\n").encode()
        self.send_header("Content-Length", str(len(reply)))
        self.end_headers()
        self.wfile.write(reply)

with tempfile.TemporaryDirectory(prefix="turn-diag-") as tmp, ExitStack() as cleanup:
    root = Path(tmp)
    env = dict(os.environ, HOME=tmp, XDG_CONFIG_HOME=str(root/"config"))
    env.pop("COG_MAX_REQUEST_BYTES",None)
    api = ThreadingHTTPServer(("127.0.0.1",0), Provider)
    cleanup.callback(api.server_close)
    thread = Thread(target=api.serve_forever,daemon=True)
    thread.start()
    cleanup.callback(api.shutdown)
    for key,value in {
        "schema-version":"1", "defaults.profile":"test", "profiles.test.provider":"local",
        "profiles.test.model":"model", "providers.local.protocol":"openai.chat-completions",
        "providers.local.base-url":f"http://127.0.0.1:{api.server_port}/v1",
        "providers.local.models.model":"{}", "models.model.service-id":"example",
        "models.model.context-window-tokens":"32768", "defaults.store.mode":"durable",
        "defaults.store.directory":str(root/"store"), "defaults.workspace":tmp,
    }.items():
        subprocess.run([cli,"config","set",key,value],check=True,env=env)
    subprocess.run([cli,"config","commit"],check=True,env=env)
    sock = root / "control"

    def start(name,*args):
        out_path = root/(name+".out")
        out = cleanup.enter_context(out_path.open("wb"))
        err = cleanup.enter_context((root/(name+".err")).open("wb"))
        p = subprocess.Popen([cli,*args],env=env,stdout=out,stderr=err,stdin=subprocess.PIPE)
        def stop():
            if p.poll() is None:
                p.kill()
            p.wait()
            p.stdin.close()
        cleanup.callback(stop)
        return p,out_path

    def send(p, obj):
        p.stdin.write((json.dumps(obj)+"\n").encode())
        p.stdin.flush()

    def has(view, outcome):
        return any(row["outcome"] == outcome for row in view.get("diagnostics",{}).values())

    def view_with(path,p,outcome):
        wait_for(lambda:any(has(v,outcome) for v in replacements(path)),[p],12)
        return next(v for v in reversed(replacements(path)) if has(v,outcome))

    host,_ = start("host","--headless","--socket",sock,"--session","test","--profile","test")
    wait_for(sock.exists,[host])
    ctl,out = start("client","--attach","--socket",sock,"--attach-json")
    wait_for(lambda:bool(replacements(out)),[ctl])
    send(ctl,{"type":"submit","text":"forbidden"})
    view = view_with(out,ctl,"error")
    node, denied = next((key,row) for key,row in view["diagnostics"].items() if row["outcome"] == "error")
    assert denied["http_status"] == 403 and denied["category"] == "http" and denied["budget"]["input_tokens"] > 0
    assert any(item[0] == node and item[3] == "" for item in view["items"])
    assert "secret-fixture-error" not in out.read_text()
    assert host.poll() is None and posts == ["forbidden"]

    # Reattach after stopping the process, verifying the ordinary durable recovery path.
    host.terminate()
    host.wait(timeout=8)
    host2,_ = start("host2","--headless","--socket",sock,"--resume","test","--profile","test")
    wait_for(sock.exists,[host2])
    ctl2,out2 = start("client2","--attach","--socket",sock,"--attach-json")
    restored = view_with(out2,ctl2,"error")
    assert restored["diagnostics"][node] == denied and posts == ["forbidden"]
    send(ctl2,{"type":"continue","node":node,"text":"retry"})
    final = view_with(out2,ctl2,"completed")
    ok = next(v for v in final["diagnostics"].values() if v["outcome"] == "completed")
    assert ok["usage"] == {"input_tokens":123,"output_tokens":4}
    assert ok["retries"] == 1 and ok["last_retry"]["http_status"] == 429
    assert ok["last_retry"]["retry_after_ms"] == 1000
    assert ok["budget"]["method"] == "wire-estimate" and ok["budget"]["context_window"] == 32768
    assert posts == ["forbidden","retry","retry"]
