"""Exercise the public resolver in separate processes and real sibling Git worktrees."""
import json
import os
from pathlib import Path
import resource
import signal
import subprocess
import sys
import tempfile


NOT_FOUND = -4
INVALID_STATE = -9
DENIED = -16


def limit_writes():
    signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
    resource.setrlimit(resource.RLIMIT_FSIZE, (0, 0))


def exercise(binary, root):
    primary = root / "main"
    feature = root / "feature"
    subprocess.run(["git", "init", "-q", "--initial-branch=main", primary], check=True)
    git = ["git", "-C", primary, "-c", "user.name=Resolver fixture",
           "-c", "user.email=fixture@example.invalid", "-c", "commit.gpgsign=false"]
    subprocess.run([*git, "commit", "-q", "--allow-empty", "-m", "seed"], check=True)
    subprocess.run([*git, "worktree", "add", "-q", "-b", "feature", feature], check=True)
    project = primary / ".cog"
    home = root / "home"
    home.mkdir(mode=0o700)
    env = {key: value for key, value in os.environ.items() if not key.startswith("PROJECT_TEST_")}
    env.update(HOME=str(home), XDG_STATE_HOME=str(root / "state"))

    def invoke(path, *args, create=False, error=False, code=None, extra=None, fault=None):
        command = [binary, "create" if create else "open", path, *args]
        result = subprocess.run(command, env={**env, **(extra or {})}, text=True,
                                capture_output=True, preexec_fn=fault, timeout=8)
        if error or code is not None:
            assert result.returncode == 1 and result.stderr.startswith("Cog result "), (command, result)
            if code is not None:
                assert result.stderr.strip() == f"Cog result {code}", (command, result)
        elif result.returncode:
            raise AssertionError((command, result.stderr))
        return result.stdout.removesuffix("\n")

    def held_handle(path, *args):
        proc = subprocess.Popen([binary, "open", path, *args], text=True, stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, env={**env, "PROJECT_TEST_WAIT": "1"})
        assert proc.stdout.readline() == "opened\n"
        return proc

    def info(path, **kwargs):
        return invoke(path, "info", **kwargs).split("\t")

    invoke(project, "info", error=True)
    assert not project.exists()
    invoke(project, "info", create=True, code=DENIED, extra={"PROJECT_TEST_DENY_METADATA": str(project)})
    assert not project.exists()
    version, identity, location, folder, profile = info(project, create=True)
    assert (version, location, folder, profile) == ("1", str(project), "", "")
    assert len(identity) == 32 and all(c in "0123456789abcdef" for c in identity)
    assert project.stat().st_mode & 0o077 == 0

    invoke(project, "add", "main", "Primary", "..")
    invoke(project, "add", "feature", "Feature", feature)
    assert invoke(project, "list").splitlines() == [
        f"feature\tFeature\t{feature}", "main\tPrimary\t.."]
    assert invoke(project, "resolve", "feature") == str(feature)
    invoke(project, "resolve", "feature", code=DENIED, extra={"PROJECT_TEST_DENY_FOLDER": str(feature)})
    invoke(project, "resolve", "absent", code=NOT_FOUND)
    invoke(project, "defaults", "main", "local-vllm")
    assert info(project)[3:] == ["main", "local-vllm"]
    assert invoke(project, "resolve", "-") == str(primary)
    invoke(project, "defaults", "unknown", "-", error=True)
    assert info(project)[3:] == ["main", "local-vllm"]

    missing = root / "missing"
    duplicate = root / "candidate"
    duplicate.mkdir()
    invoke(project, "add", "main", "Duplicate ID", duplicate, code=INVALID_STATE)
    invoke(project, "add", "another", "Duplicate path", feature, error=True)
    invoke(project, "add", "../bad", "Invalid ID", duplicate, error=True)
    invoke(project, "add", "missing", "Missing", missing, error=True)
    invoke(project, "add", "denied", "Denied", duplicate, code=DENIED,
           extra={"PROJECT_TEST_DENY_FOLDER": str(duplicate)})

    link = root / "alias"
    link.symlink_to(feature, target_is_directory=True)
    invoke(project, "add", "alias", "Symlink", link, error=True)
    invoke(link / ".blocked.cog", "info", create=True, error=True)
    assert not (feature / ".blocked.cog").exists()
    manifest = project / "workspace.json"
    original = manifest.read_bytes()
    invoke(project, "add", "failed", "Failed write", duplicate, error=True, fault=limit_writes)
    assert manifest.read_bytes() == original
    assert info(project)[1] == identity

    # Every writer has already opened the same manifest before any updates start.
    writers = []
    for i in range(4):
        directory = root / f"concurrent-{i}"
        directory.mkdir()
        writers.append(held_handle(project, "add", f"w{i}", "Concurrent", directory))
    for child in writers:
        child.stdin.write("go\n")
        child.stdin.close()
    for child in writers:
        assert child.wait(timeout=8) == 0
        child.stdout.close()
    assert [row.split("\t")[0] for row in invoke(project, "list").splitlines()] == [
        "feature", "main", "w0", "w1", "w2", "w3"]

    # Move metadata outside the Git checkout and re-open it. Reusing the old name
    # must not redirect a previously opened handle to the replacement project.
    stale = held_handle(project, "info")
    moved = root / "moved.cog"
    project.rename(moved)
    assert info(project, create=True)[1] != identity
    stale.communicate("go\n", timeout=8)
    assert stale.returncode == 1
    assert info(moved)[1:4] == [identity, str(moved), "main"]
    assert invoke(moved, "resolve", "-") == str(root)
    assert invoke(moved, "resolve", "feature") == str(feature)

    invoke(moved, "defaults", "feature", "local-vllm")
    subprocess.run([*git, "worktree", "remove", feature], check=True)
    invoke(moved, "resolve", "-", code=NOT_FOUND)
    invoke(moved, "remove", "feature")
    assert info(moved)[3:] == ["", "local-vllm"]
    invoke(moved, "add", "feature", "Retired", duplicate, error=True)

    global_project = Path(env["XDG_STATE_HOME"]) / "cog/workspaces/global.cog"
    seed = {"PROJECT_TEST_SEED": str(primary)}
    global_info = info("-", create=True, extra=seed)
    assert global_info[1] != identity
    assert global_info[2:4] == [str(global_project), "local"]
    assert invoke("-", "resolve", "-") == str(primary)
    assert info("-", create=True, extra={"PROJECT_TEST_SEED": str(duplicate)}) == global_info
    invoke("-", "remove", "local")
    assert info("-", create=True, extra=seed)[3] == ""
    assert invoke("-", "list") == ""
    fallback = info("-", create=True, extra={"XDG_STATE_HOME": "relative", **seed})
    assert fallback[2] == str(home / ".local/state/cog/workspaces/global.cog")

    # Both malformed and unsupported formats fail closed, even in create mode.
    manifest = moved / "workspace.json"
    valid = json.loads(manifest.read_text())
    for invalid in (b"not json", json.dumps({**valid, "version": 77}).encode()):
        manifest.write_bytes(invalid)
        invoke(moved, "info", create=True, error=True)
        assert manifest.read_bytes() == invalid
    manifest.unlink()
    manifest.symlink_to(project / "workspace.json")
    invoke(moved, "info", create=True, error=True)
    assert manifest.is_symlink()
    public = root / "permissive.cog"
    public.mkdir()
    public.chmod(0o777)
    invoke(public, "info", create=True, error=True)
    assert not (public / "workspace.json").exists()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="project-resolver-", dir=sys.argv[2]) as scratch:
        exercise(Path(sys.argv[1]).resolve(), Path(scratch).resolve())
