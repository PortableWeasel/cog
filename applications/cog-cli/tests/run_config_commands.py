"""Exercise the installed offline settings editor across process boundaries."""
from http.server import BaseHTTPRequestHandler, HTTPServer
from threading import Thread
import json
import os
import re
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
    env.pop("COG_MAX_REQUEST_BYTES", None)
    version = re.search(r"^CMAKE_PROJECT_VERSION:STATIC=(.+)$", (build / "CMakeCache.txt").read_text(), re.M)[1]
    assert subprocess.check_output([prefix / "bin/cog", "--version"], env=env, text=True).strip() == f"cog-cli {version}"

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
        # The report reads the same committed legacy settings as execution.
        run("set", "profiles.test.provider", "local", editor="limits")
        run("set", "profiles.test.model", "saved", editor="limits")
        run("set", "providers.local.limits.max-output-tokens", "4096", editor="limits")
        run("set", "providers.local.models.saved.limits.max-output-tokens", "4000", editor="limits")
        run("set", "profiles.test.limits.max-output-tokens", "3500", editor="limits")
        run("commit", editor="limits")
        report = json.loads(run("limits", "--profile", "test")[0])
        assert report["service_id"] == "Org/M.x:beta"
        assert report["discovery"]["status"] == "live"
        limits = report["limits"]["max-output-tokens"]
        assert limits["effective"] == 3500 and limits["source"] == "profile"
        assert limits["inputs"]["provider"] == 4096 and limits["inputs"]["offering"] == 4000
        env["COG_MAX_OUTPUT_TOKENS"] = "256"
        report = json.loads(run("limits", "--profile", "test", "--offline")[0])
        assert report["limits"]["max-output-tokens"]["source"] == "environment"
        env.pop("COG_MAX_OUTPUT_TOKENS")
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

    # Independent v1 configuration with two offerings for one local model.
    directory = str(root / "v1")
    def v1(*args, **kw):
        return run("--dir", directory, *args, **kw)

    with HTTPServer(("127.0.0.1", 0), Catalog) as server:
        base = f"http://127.0.0.1:{server.server_port}/v1"
        server.status = 200
        server.payload = json.dumps({"data": [
            {"id": "local", "max_model_len": 17, "max_output_tokens": 12},
            {"id": "org/one", "max_model_len": 131072, "architecture": {
                "input_modalities": ["text", "image", "audio", "video", "file"], "output_modalities": ["audio"]}},
            {"id": "org/two", "context_length": 65536, "top_provider": {"max_completion_tokens": 3072}},
            {"id": "org/small", "max_model_len": 512}
        ]}).encode()
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        fields = {
            "schema-version": "1",
            "models.local.service-id": "org/default",
            "models.local.input-modalities": '["text","video"]',
            "models.local.output-modalities": '["text","image","video"]',
            "providers.one.models.local.input-modalities": '["audio"]',
            "providers.two.models.local.output-modalities": '[]',
            "models.local.context-window-tokens": "196608",
            "models.local.max-output-tokens": "8192",
            "models.small.service-id": "org/small",
            "models.small.tool-calls": "single",
            "defaults.profile": "first",
            "defaults.limits.max-turn-ms": "180000",
            "defaults.limits.max-retries": "0",
            "defaults.limits.max-output-tokens": "10000",
            "profiles.first.provider": "one", "profiles.first.model": "local",
            "profiles.second.provider": "two", "profiles.second.model": "local",
            "profiles.first.limits.max-output-tokens": "7000",
            "providers.one.models.local.service-id": "org/one",
            "providers.one.models.local.max-output-tokens": "6000",
            "providers.one.models.small": "{}",
            "providers.two.models.local.service-id": "org/two",
            "providers.two.models.local.context-window-tokens": "96000",
        }
        for provider in ("one", "two"):
            fields.update({f"providers.{provider}.protocol": "openai.chat-completions",
                           f"providers.{provider}.base-url": base,
                           f"providers.{provider}.credential-ref": "env:COG_CATALOG_KEY"})
        for field, value in fields.items():
            v1("set", field, value)
        v1("commit")

        def limits(*args):
            return json.loads(v1("limits", *args)[0])
        env["COG_MAX_OUTPUT_TOKENS"] = "11000"
        config = root / "limits.conf"
        config.write_text("limits.max-output-tokens=9000\nlimits.max-tool-rounds=12\n")
        result = limits("--config", str(config), "--relay-max-request-bytes", "4194304",
                        "--relay-timeout-ms", "300000")
        assert result["input_modalities"] == ["audio"]
        assert result["output_modalities"] == ["text", "image", "video"]
        assert result["discovery"]["input_modalities"] == ["text", "image", "audio", "video"]
        assert result["discovery"]["output_modalities"] == ["audio"]
        assert result["version"] == 1 and result["profile"] == "first"
        assert result["model"] == "local" and result["service_id"] == "org/one"
        assert result["discovery"]["freshness"] == "live" and result["discovery"]["observed_at"] > 0
        assert result["discovery"]["max_output_tokens"] is None
        rows = result["limits"]
        output = rows["max-output-tokens"]
        assert output["requested"] == 7000 and output["requested_source"] == "profile"
        assert output["runtime"] == output["effective"] == 6000 and output["source"] == "offering"
        inputs = output["inputs"]
        assert [inputs[x] for x in ("builtin", "environment", "config", "defaults", "model",
                                    "offering", "profile", "served")] == [4096,11000,9000,10000,8192,6000,7000,None]
        assert rows["context-window-tokens"]["effective"] == 131072
        assert rows["max-retries"]["effective"] == 0 and rows["max-retries"]["unit"] == "retries"
        assert rows["max-tool-rounds"]["effective"] == 12 and rows["max-tool-rounds"]["source"] == "config"
        assert rows["relay-timeout-ms"]["effective"] == 300000
        assert rows["provider-request-bytes"]["effective"] == 4194303
        assert rows["provider-frame-bytes"]["runtime"] == 1048575
        assert rows["tool-argument-bytes"]["effective"] == 65535
        assert rows["transport-connect-timeout-ms"]["effective"] == 10000
        assert rows["transport-stall-timeout-ms"]["effective"] == 30000
        assert rows["max-context-bytes"]["unit"] == "bytes"
        assert "fixture-token" not in json.dumps(result)
        explicit = limits("--max-output-tokens", "75", "--max-turn-ms", "1000",
                          "--relay-max-request-bytes", "256000")["limits"]
        assert explicit["max-output-tokens"]["effective"] == 75
        assert explicit["max-output-tokens"]["source"] == "invocation"
        assert explicit["max-tool-ms"]["effective"] == 1000 and explicit["max-tool-ms"]["runtime"] == 30000
        assert explicit["max-retry-elapsed-ms"]["effective"] == 1000
        assert explicit["provider-request-bytes"]["source"] == "relay"
        assert explicit["provider-request-bytes"]["runtime"] == 4194303
        second = limits("--profile", "second")
        assert second["input_modalities"] == ["text", "video"]
        assert second["output_modalities"] == []
        assert second["discovery"]["output_modalities"] is None
        assert second["provider"] == "two" and second["service_id"] == "org/two"
        assert second["limits"]["context-window-tokens"]["runtime"] == 96000
        assert second["limits"]["context-window-tokens"]["effective"] == 65536
        assert second["limits"]["max-output-tokens"]["effective"] == 3072
        assert second["limits"]["max-output-tokens"]["source"] == "served"
        small = limits("--model", "small")
        assert small["tool_calls"] == "single"
        assert small["limits"]["model-output-ceiling-tokens"]["effective"] is None
        assert small["limits"]["max-output-tokens"]["source"] == "served-context-window"
        assert small["limits"]["max-output-tokens"]["effective"] == 512
        offline = limits("--model", "small", "--offline")
        assert offline["discovery"]["status"] == "offline" and offline["discovery"]["observed_at"] is None
        assert offline["limits"]["context-window-tokens"]["effective"] is None
        assert offline["limits"]["relay-max-request-bytes"]["effective"] is None
        for bad in ('["image","image"]', '["images"]'):
            v1("set", "models.local.input-modalities", bad)
            v1("commit", success=False)
            v1("revert")
        for catalog, status in [([], "not-found"),
                                ([{"id":"org/one","architecture":{"input_modalities":"image"}}], "malformed"),
                                ([{"id":"org/one","architecture":{"output_modalities":[42]}}], "malformed"), ([{"id":"org/one","max_model_len":-1}], "malformed"),
                                ([{"id":"org/one"},{"id":"org/one"}], "malformed")]:
            server.payload = json.dumps({"data":catalog}).encode()
            failed = limits()
            assert failed["discovery"]["status"] == status and failed["discovery"]["freshness"] == "unknown"
            assert failed["limits"]["context-window-tokens"]["effective"] == 196608
        env["COG_MAX_REQUEST_BYTES"] = "9999"
        local = limits("--offline", "--relay-max-request-bytes", "20000")["limits"]
        assert local["host-max-request-bytes"]["effective"] == 9999
        assert local["provider-request-bytes"]["source"] == "host"
        assert local["provider-request-bytes"]["runtime"] == 9999
        assert local["provider-request-bytes"]["inputs"]["runtime"] == 4194303
        for invalid in ("", "0", "-1", "2e5", "18446744073709551616"):
            env["COG_MAX_REQUEST_BYTES"] = invalid
            v1("limits", "--offline", success=False)
        env.pop("COG_MAX_REQUEST_BYTES")
        v1("limits", "--max-retries", "-1", success=False)
        v1("limits", "--relay-timeout-ms", "0", success=False)
        server.shutdown()
        thread.join()
    assert limits()["discovery"]["status"] == "unavailable"
    assert v1("changes") == []
