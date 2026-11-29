"""Recover a seeded accepted job through the installed offline terminal."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

build, seed = (Path(arg).resolve() for arg in sys.argv[1:])
with tempfile.TemporaryDirectory(dir=build, prefix="install-job-recovery-") as work:
    root = Path(work)
    prefix = root / "install"
    subprocess.run(["cmake", "--install", build, "--prefix", prefix,
                    "--component", "cog-cli-runtime"], check=True, stdout=subprocess.DEVNULL)
    store = root / "store"
    token = subprocess.run([seed, "--seed", store], check=True, capture_output=True,
                           text=True, timeout=8).stdout.strip()
    cmd = [prefix / "bin" / "cog", "--store", store, "--recover", "recover"]
    env = {k: v for k, v in os.environ.items() if not k.startswith("COG_")}
    env.pop("OPENROUTER_API_KEY", None)
    unfenced = subprocess.run(cmd, input="/quit\n", env=env, text=True,
                              capture_output=True, timeout=8)
    assert unfenced.returncode != 0 and "denied" in unfenced.stderr
    pending = subprocess.run([*cmd, "--fenced"], input="/jobs\n/quit\n", env=env,
                             text=True, capture_output=True, timeout=8)
    assert pending.returncode != 0 and f"{token} indeterminate" in pending.stdout
    actions = f"/history\n/job-reconcile {token} acknowledged fixture fenced\n/jobs\n/history\n/quit\n"
    recovered = subprocess.run([*cmd, "--fenced"], input=actions, env=env,
                               text=True, capture_output=True, timeout=8)
    assert recovered.returncode == 0, recovered.stderr
    assert f"{token} acknowledged" in recovered.stdout
    receipts = [line for line in recovered.stdout.splitlines() if "tool complete" in line]
    assert len(receipts) == 2 and receipts[0] == receipts[1] and token in receipts[0], receipts
