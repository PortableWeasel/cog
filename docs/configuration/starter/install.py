"""Install the starter roles using Cog's settings transaction and workspace skills."""
import argparse
import json
import os
from pathlib import Path
import subprocess

ROLES = {
    "explore": ("Map repository entry points and constraints.", ["read_file", "search"]),
    "implement": ("Make scoped changes and verify their behavior.", ["read_file", "search", "edit_file", "run_command"]),
    "review": ("Review changes with read-only workspace tools.", ["read_file", "search"]),
    "verify": ("Run project checks and report their outcomes.", ["read_file", "search", "run_command"]),
}
EDITOR = "starter-profiles"


def install(cli, settings, workspace):
    source = Path(__file__).resolve().parent
    command = [cli, "config", "--dir", settings, "--editor", EDITOR]

    def config(*args):
        return subprocess.check_output([*command, *args], text=True)

    if config("changes").strip():
        raise SystemExit(f"Resolve the {EDITOR} draft before installing.")
    committed = json.loads((settings / "settings.json").read_text())
    variants = {}
    for alias, base in [("local", "local-vllm"), ("openrouter", "openrouter-deepseek")]:
        profile = committed["profiles"][base]
        variants[alias] = {key: profile[key] for key in ("provider", "model", "system-prompt") if key in profile}
        variants[alias].update({"limits": {"max-output-tokens": 32768 if alias == "openrouter" else 4096}})
    expected = {"agents": {}, "profiles": {}}
    for role, (description, tools) in ROLES.items():
        expected["agents"][role] = {"description": description, "instructions": f"agents/{role}.md",
                                    "tools": tools}
        for alias, base in variants.items():
            expected["profiles"][f"{alias}-{role}"] = {**base, "agents": [role]}

    assignments = []
    hosted = variants["openrouter"]
    provider, model = hosted["provider"], hosted["model"]
    model_record = committed["models"][model]
    offer = committed["providers"][provider]["models"][model]
    if (provider == "openrouter" and
            offer.get("service-id", model_record["service-id"]) == "~deepseek/deepseek-v4-flash-latest" and
            "tool-calls" not in offer and "tool-calls" not in model_record):
        assignments.append((f"providers.{provider}.models.{model}.tool-calls", "parallel"))

    def prepare(path, desired, existing):
        for name, value in desired.items():
            key = f"{path}.{name}"
            if isinstance(value, dict):
                prepare(key, value, existing.get(name, {}))
            elif name not in existing:
                assignments.append((key, value if isinstance(value, str) else json.dumps(value)))
            elif value != existing[name]:
                raise SystemExit(f"Existing setting differs at {key}.")

    for section, records in expected.items():
        prepare(section, records, committed.get(section, {}))
    files = []
    for path in sorted((source / "agents").glob("*.md")):
        files.append((path, settings / "agents" / path.name))
    for path in sorted((source / "skills").glob("*/SKILL.md")):
        files.append((path, workspace / ".agents" / "skills" / path.parent.name / path.name))
    missing = []
    for original, target in files:
        data = original.read_bytes()
        if target.is_file() and not target.is_symlink():
            if target.read_bytes() != data:
                raise SystemExit(f"Existing instruction differs at {target}.")
        else:
            missing.append((target, data))
    for path, data in missing:
        path.parent.mkdir(parents=True, exist_ok=True)
        fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644)
        with os.fdopen(fd, "wb") as stream:
            stream.write(data)
    try:
        for path, value in assignments:
            config("set", path, value)
        if assignments:
            config("commit")
    except BaseException:
        if config("changes").strip():
            config("revert")
        raise
    print("Installed eight role profiles and four workspace skills.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("settings", type=Path, help="Cog settings directory")
    parser.add_argument("workspace", type=Path, help="Workspace root")
    parser.add_argument("--cog", default="cog", help="Path to the Cog CLI")
    args = parser.parse_args()
    install(args.cog, args.settings.resolve(), args.workspace.resolve())
