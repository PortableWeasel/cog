"""Exercise Cog's project management and pre-launch refusals without a provider."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix="cli-project-", dir=sys.argv[2]) as tmp:
    root = Path(tmp).resolve()
    env = {key: value for key, value in os.environ.items() if not key.startswith("COG_")}
    env.update(HOME=str(root), XDG_STATE_HOME=str(root / "state"), XDG_CONFIG_HOME=str(root / "config"))
    folder = root / "source"
    folder.mkdir()
    project = root / "sample.cog"

    def run(*args, success=True, extra=None):
        proc = subprocess.run([cli, *args], env={**env, **(extra or {})}, cwd=root,
                              capture_output=True, text=True, timeout=5)
        assert (proc.returncode == 0) == success, (args, proc.stderr)
        return proc.stdout if success else proc.stderr

    run("project", "--help")
    run("project", "init", "--project", project)
    run("project", "add", "--project", project, "--folder", "source",
        "--name", "My source", "--path", folder)
    manifest = project / "workspace.json"
    assert json.loads(manifest.read_text())["folders"] == [
        {"id": "source", "name": "My source", "path": str(folder)}]
    run("project", "add", "--project", project, "--folder", "source",
        "--name", "duplicate", "--path", folder, success=False)
    run("project", "init", "--project", project, "--global-project", success=False)

    # All these failures occur before any per-session store or socket exists.
    start = ("--headless", "--project", project, "--folder", "source", "--session", "sample")
    for conflicting in [("--store", root / "legacy"), ("--no-store",), ("--workspace", folder),
                        ("--working-directory", "."), ("--store-mode", "durable")]:
        run(*start, *conflicting, success=False)
    run(*start, "--socket", "relative.sock", success=False)
    run(*start, "--socket", "/" + "a" * 130, success=False)
    run(*start, success=False, extra={"COG_PROJECT_EXPECT_CWD": str(root)})
    missing = run("--headless", "--project", project, "--folder", "absent",
                  "--session", "sample", success=False)
    assert "missing" in missing, missing
    assert not (project / "sessions" / "sample").exists()
    assert not (root / "legacy").exists()

    run("project", "init", "--global-project")
    global_manifest = root / "state/cog/workspaces/global.cog/workspace.json"
    assert json.loads(global_manifest.read_text())["id"] != json.loads(manifest.read_text())["id"]
