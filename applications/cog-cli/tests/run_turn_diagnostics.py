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

from run_headless_local import receipt, replacements, wait_for

cli, build = map(Path, sys.argv[1:3])
posts = []
wire = []

class Provider(BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        assert b"COG-DIAG" not in body
        request = json.loads(body)
        prompt = request["messages"][-1]["content"]
        posts.append(prompt)
        wire.append(request)
        if prompt == "dropped after upload":
            self.close_connection = True
            return
        summary = prompt == "Write the updated conversation summary now."
        if summary:
            time.sleep(0.25)
        if prompt == "forbidden" or (summary and "compaction failure" in posts):
            self.send_response(403)
            reply = b'{"error":{"message":"secret-fixture-error"}}'
        elif prompt == "context" or (prompt.startswith("compaction ") and posts.count(prompt) == 1):
            self.send_response(400)
            reply = b'{"error":{"code":"context_length_exceeded","message":"secret-fixture-error"}}'
        elif prompt == "retry" and posts.count(prompt) == 1:
            self.send_response(429)
            self.send_header("Retry-After", "1")
            reply = b'{"error":{"message":"secret-fixture-error"}}'
        else:
            if prompt in ("cancel", "timeout"):
                time.sleep(2)
            self.send_response(200)
            self.send_header("Content-Type","text/event-stream")
            event = {"choices":[{"index":0,"delta":{"content":"done"},"finish_reason":"stop"}],
                     "usage":{"prompt_tokens":123,"completion_tokens":4,"total_tokens":127}}
            reply = ("data: " + json.dumps(event) + "\n\ndata: [DONE]\n\n").encode()
        self.send_header("Content-Length", str(len(reply)))
        self.end_headers()
        try:
            self.wfile.write(reply)
        except (BrokenPipeError, ConnectionResetError):
            pass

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
        try:
            wait_for(lambda:any(has(v,outcome) for v in replacements(path)),[p],12)
        except AssertionError as error:
            views = replacements(path)
            raise AssertionError((outcome, views[-1] if views else None, path.read_text()[-150:])) from error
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

    # A structured server rejection without a removable prefix has no safe
    # automatic retry. Continue explicitly, then cancel a transport-active exchange.
    second = root / "second"
    host3,_ = start("host3","--headless","--socket",second,"--session","second","--profile","test")
    wait_for(second.exists,[host3])
    ctl3,out3 = start("client3","--attach","--socket",second,"--attach-json")
    wait_for(lambda:bool(replacements(out3)),[ctl3])
    send(ctl3,{"type":"submit","text":"context"})
    context = view_with(out3,ctl3,"context-overflow")
    key, e = next((key,v) for key,v in context["diagnostics"].items() if v["outcome"] == "context-overflow")
    assert e["http_status"] == 400 and e["category"] == "context" and posts.count("context") == 1
    send(ctl3,{"type":"continue","node":key,"text":"cancel"})
    wait_for(lambda:"cancel" in posts and any(any(i[3] == "cancel" for i in v["items"]) for v in replacements(out3)),[ctl3])
    send(ctl3,{"type":"cancel"})
    view_with(out3,ctl3,"cancelled")
    third = root/"third"
    host4,_ = start("host4","--headless","--socket",third,"--session","third","--profile","test","--max-turn-ms","500")
    wait_for(third.exists,[host4])
    ctl4,out4 = start("client4","--attach","--socket",third,"--attach-json")
    wait_for(lambda:bool(replacements(out4)),[ctl4])
    send(ctl4,{"type":"submit","text":"timeout"})
    timeout = view_with(out4,ctl4,"timeout")
    elapsed = next(v for v in timeout["diagnostics"].values() if v["outcome"] == "timeout")
    assert elapsed["code"] == -12 and host4.poll() is None and posts.count("timeout") == 1

    # A definitive refusal after a closed exchange permits exactly one fold.
    # A watcher can see work in progress before any new assistant is committed.
    for state in ("completed", "failed"):
        name = "fold-" + state
        path = root/name
        h,_ = start(name+"-host","--headless","--socket",path,"--session",name,"--profile","test")
        wait_for(path.exists,[h])
        c,log = start(name+"-client","--attach","--socket",path,"--attach-json")
        wait_for(lambda:bool(replacements(log)),[c])
        send(c,{"type":"submit","text":"seed"})
        view_with(log,c,"completed")
        prompt = "compaction success" if state == "completed" else "compaction failure"
        send(c,{"type":"submit","text":prompt})
        def phase(v):
            return (v.get("compaction") or {}).get("state")
        wait_for(lambda:any(phase(v) == "running" for v in replacements(log)),[h,c])
        def final_event(v):
            return next((d for d in v["diagnostics"].values()
                         if (d.get("compaction_event") or {}).get("state") == state),None)
        view = wait_for(lambda:next((v for v in replacements(log) if final_event(v)),None),[h,c])
        event = view["compaction"]
        diagnostic = final_event(view)
        assert event == diagnostic["compaction_event"] and event["message_count"] == 2, view
        assert event["first_node_id"] == "1" and event["last_node_id"] == "2"
        if state == "completed":
            assert event["summary_id"] == diagnostic["compaction"]["summary_id"]
            assert diagnostic["last_retry"]["http_status"] == 400 and posts.count(prompt) == 2
        else:
            assert event["code"] < 0 and diagnostic["http_status"] == 403 and posts.count(prompt) == 1
        h.terminate()
        h.wait(timeout=8)
        h2,_ = start(name+"-resume","--headless","--socket",path,"--resume",name,"--profile","test")
        wait_for(path.exists,[h2])
        watch,log2 = start(name+"-watch","--attach","--socket",path,"--attach-json")
        recovered = wait_for(lambda:next((v for v in replacements(log2) if final_event(v)),None),[h2,watch])
        assert recovered["compaction"] == event and final_event(recovered) == diagnostic

    # No HTTP response after a fully received POST is indeterminate.
    send(ctl2,{"type":"submit","text":"dropped after upload"})
    lost = view_with(out2,ctl2,"uncertain")
    evidence = next(row for row in lost["diagnostics"].values() if row["outcome"] == "uncertain")
    assert evidence["replay_safe"] is False and posts.count("dropped after upload") == 1

    # Select a smaller committed model on the saved provider and continue an
    # interrupted pinned conversation using the original instruction bytes.
    settings = root/"config"/"cog"
    rules = settings/"rules.md"
    rules.write_text("Preserve these original rules.")
    for key,value in {
        "prompts.fixture.file":"rules.md", "profiles.test.system-prompt":"fixture",
        "profiles.small.provider":"local", "profiles.small.model":"smaller", "profiles.small.system-prompt":"fixture",
        "providers.local.models.smaller":"{}", "models.smaller.service-id":"small-model",
        "models.smaller.context-window-tokens":"2048", "profiles.small.limits.max-output-tokens":"64",
    }.items():
        subprocess.run([cli,"config","set",key,value],check=True,env=env)
    subprocess.run([cli,"config","commit"],check=True,env=env)
    path = root/"profile"
    h,_=start("profile-host","--headless","--socket",path,"--session","profile-test","--profile","test")
    wait_for(path.exists,[h])
    c,log=start("profile-control","--attach","--socket",path,"--attach-json")
    wait_for(lambda:bool(replacements(log)),[c])
    send(c,{"type":"submit","text":"forbidden"})
    v=view_with(log,c,"error")
    key=next(k for k in v["diagnostics"])
    h.terminate()
    h.wait(timeout=8)
    rules.write_text("An edit must not reach the model.")
    h2,_=start("profile-host2","--headless","--socket",path,"--resume","profile-test","--profile","small")
    wait_for(path.exists,[h2])
    c2,log2=start("profile-control2","--attach","--socket",path,"--attach-json")
    view_with(log2,c2,"error")
    send(c2,{"type":"continue","node":key,"text":"smaller continuation"})
    done=view_with(log2,c2,"completed")
    assert wire[-1]["model"] == "small-model" and wire[-1]["max_completion_tokens"] == 64
    assert "Preserve these original rules" in wire[-1]["messages"][0]["content"]
    assert posts.count("smaller continuation") == 1

    # Reopen after the new selection has been saved. A fork to the old route
    # has a higher pinned output ceiling. Its rejection cannot authorize a
    # later prompt on that branch under the smaller profile.
    h2.terminate()
    h2.wait(timeout=8)
    h3,_=start("profile-host3","--headless","--socket",path,"--resume","profile-test","--profile","small")
    wait_for(path.exists,[h3])
    c3,log3=start("profile-control3","--attach",path)
    view_with(log3,c3,"completed")
    c3.stdin.write(b"/fork 1\n"); c3.stdin.flush()
    forked=wait_for(lambda:receipt(log3,1),[h3,c3])
    assert forked["result"] == -17, forked
    c3.stdin.write(b"blocked branch submission\n"); c3.stdin.flush()
    blocked=wait_for(lambda:receipt(log3,2),[h3,c3])
    assert blocked["result"] == -14 and "blocked branch submission" not in posts, blocked
