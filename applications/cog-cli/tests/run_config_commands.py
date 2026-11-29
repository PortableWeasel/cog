"""Exercise the installed offline settings editor across process boundaries."""
from http.server import BaseHTTPRequestHandler, HTTPServer
from threading import Thread
import os
from pathlib import Path
import subprocess
import sys
import tempfile

build = Path(sys.argv[1])
with tempfile.TemporaryDirectory(dir=build, prefix="settings-test-") as work:
    root = Path(work)
    prefix = root / "install"
    subprocess.run(["cmake", "--install", str(build), "--prefix", str(prefix)], check=True, stdout=subprocess.DEVNULL)
    env = dict(os.environ, XDG_CONFIG_HOME=str(root / "config"))
    env.pop("OPENROUTER_API_KEY", None)

    def run(*args, editor="default", success=True, error=None):
        proc = subprocess.run([prefix / "bin/cog", "config", "--editor", editor, *args],
                              env=env, capture_output=True, text=True, timeout=10)
        assert (proc.returncode == 0) == success, (args, proc.stdout, proc.stderr)
        if error:
            assert error in proc.stderr, proc.stderr
        return proc.stdout.splitlines()

    run("set", "providers.typo.bsae-url", "x", success=False)
    assert run("list", "providers") == []
    run("set", "providers.lab.base-url", "https://local.example/v1")
    assert run("list", "providers") == ["lab"]
    assert "credential-ref" in run("list", "providers.lab")
    assert run("show", editor="other") == []
    run("commit", success=False)
    assert run("get", "providers.lab.base-url") == ["https://local.example/v1"]
    run("set", "providers.lab.api", "chat")
    run("set", "apis.chat.revision", "1")
    run("set", "apis.chat.contract", "openrouter.chat-completions")
    assert run("list", "providers.lab.api") == ["chat"]
    run("set", "prompts.old.file", "old.md", editor="other")
    run("commit")
    assert run("changes") == []
    run("commit", editor="other", success=False)
    assert run("changes", editor="other") == ["+ prompts.old.file = old.md"]
    run("revert", editor="other")
    assert run("list", "providers", editor="other") == ["lab"]
    run("delete", "apis.chat")
    assert "- apis.chat.contract" in run("changes")
    run("commit", success=False)
    run("revert")
    assert run("get", "apis.chat.revision") == ["1"]

    run("set", "models.defaults.coder.parallel-tool-calls", "true")
    run("set", "providers.lab.models.local.id", "org/coder.v2")
    run("set", "providers.lab.models.local.defaults", "coder")
    run("set", "providers.lab.models.local.overrides.parallel-tool-calls", "false")
    run("set", "profiles.dev.provider", "lab")
    assert run("list", "profiles.dev.model") == ["local"]
    run("set", "profiles.dev.model", "missing")
    run("commit", success=False)
    run("set", "profiles.dev.model", "local")
    run("set", "agents.reviewer.instructions", "agents/review.md")
    run("set", "agents.reviewer.preferred-profiles", "dev")
    assert run("list", "agents.reviewer.preferred-profiles") == ["dev"]
    run("commit")
    run("set", "providers.lab.base-url", "https://localhost:99999")
    run("commit", success=False)
    run("revert")
    assert run("get", "agents.reviewer.preferred-profiles", editor="other") == ["dev"]

    run("set", "providers.local.base-url", "http://100.64.1.2:8103/v1")
    run("set", "providers.local.api", "compatible")
    run("set", "apis.compatible.revision", "1")
    run("set", "apis.compatible.contract", "openai.chat-completions")
    run("commit")
    assert run("get", "providers.local.base-url", editor="other") == ["http://100.64.1.2:8103/v1"]
    for field, value in [
        ("providers.local.limits.max-context-bytes", "18446744073709551616"),
        ("providers.lab.models.local.limits.max-tool-rounds", "4294967296"),
        ("profiles.dev.limits.max-turn-ms", "0"),
        ("profiles.dev.limits.max-output-tokens", "-1"),
        ("profiles.dev.limits.max-retries", "1.5"),
        ("providers.local.base-url", "http://localhost:65536/v1"),
        ("providers.local.base-url", "http://user@localhost/v1"),
        ("apis.compatible.contract", "openrouter.chat-completions"),
        ("apis.compatible.contract", "unknown.chat-completions"),
        ("apis.compatible.revision", "2"),
    ]:
        run("set", field, value)
        run("commit", success=False)
        run("revert")

    class Catalog(BaseHTTPRequestHandler):
        def do_GET(self):
            assert self.path == "/v1/models"
            assert self.headers["Authorization"] == "Bearer fixture-token"
            self.send_response(self.server.status)
            self.end_headers()
            try:
                self.wfile.write(self.server.payload)
            except (BrokenPipeError, ConnectionResetError):
                pass

    with HTTPServer(("127.0.0.1", 0), Catalog) as server:
        base = f"http://127.0.0.1:{server.server_port}/v1"
        server.status = 200
        server.payload = b'{"data":[{"id":"Org/M.x:beta"},{"id":"other"}]}'
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        run("set", "providers.local.base-url", base)
        run("set", "providers.local.credential-ref", "env:COG_CATALOG_KEY")
        run("set", "providers.local.models.saved.id", "Org/M.x:beta")
        run("commit")
        run("set", "providers.local.base-url", "https://draft.invalid")
        discover = ("models", "discover", "local")
        env.pop("COG_CATALOG_KEY", None)
        assert run(*discover, success=False, error="authentication failed") == []
        env["COG_CATALOG_KEY"] = "fixture-token"
        assert run(*discover) == ["Org/M.x:beta", "other"]
        server.status = 401
        assert run(*discover, success=False, error="authentication failed") == []
        server.status = 200
        for payload, reason in [(b'{"data":[{"id":"valid"},{}]}', "invalid catalog response"),
                                (b"x" * (2**21 + 1), "exceeds capacity")]:
            server.payload = payload
            assert run(*discover, success=False, error=reason) == []
        server.shutdown()
        thread.join()
    assert run(*discover, success=False) == []
    assert run("list", "providers.local.models") == ["saved"]
    assert run("changes") == ["+ providers.local.base-url = https://draft.invalid"]
    settings = root / "config/cog/settings.conf"
    settings.write_text(settings.read_text().replace("openai.chat-completions", "unknown.adapter"))
    assert run(*discover, success=False, error="unsupported provider") == []
