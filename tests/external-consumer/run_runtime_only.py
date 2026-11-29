"""Install a CLI-disabled build and run an external public runtime consumer."""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

build = pathlib.Path(sys.argv[1]).resolve()
compiler = sys.argv[2]
source = pathlib.Path(__file__).resolve().parent / "runtime-only"
values = {}
for line in (build / "CMakeCache.txt").read_text().splitlines():
    if not line.startswith(("#", "//")) and "=" in line and ":" in line.split("=", 1)[0]:
        name, value = line.split("=", 1)
        values[name.split(":", 1)[0]] = value
if values.get("COG_BUILD_CLI") != "OFF":
    raise RuntimeError("runtime isolation proof requires COG_BUILD_CLI=OFF")

def run(command, cwd, env):
    result = subprocess.run([str(arg) for arg in command], text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            cwd=cwd, env=env)
    if result.returncode:
        raise RuntimeError(" ".join(str(arg) for arg in command) + "\n" + result.stdout)

with tempfile.TemporaryDirectory(prefix="runtime-installed-", dir=build) as temporary:
    root = pathlib.Path(temporary)
    prefix, consumer = root / "prefix", root / "consumer"
    fixture = root / "source"
    shutil.copytree(source, fixture)
    inherited_paths = {"LD_LIBRARY_PATH", "LD_PRELOAD", "CMAKE_PREFIX_PATH",
                       "CMAKE_TOOLCHAIN_FILE", "CMAKE_INCLUDE_PATH", "CMAKE_LIBRARY_PATH",
                       "CPATH", "C_INCLUDE_PATH", "LIBRARY_PATH"}
    env = {name: value for name, value in os.environ.items() if name not in inherited_paths}
    env["TMPDIR"] = str(root)
    run(["cmake", "--install", build, "--prefix", prefix], root, env)
    if (prefix / "include" / "cog_cli").exists():
        raise RuntimeError("CLI headers present in CLI-disabled install")
    relocated = root / "relocated"
    prefix.rename(relocated)
    configure = ["cmake", "-S", fixture, "-B", consumer,
                 "-DCMAKE_BUILD_TYPE=" + values.get("CMAKE_BUILD_TYPE", ""),
                 "-DCMAKE_PREFIX_PATH=" + str(relocated), "-DCMAKE_C_COMPILER=" + compiler]
    if values.get("COG_ENABLE_ASAN") == "ON":
        configure += ["-DCMAKE_C_FLAGS=-fsanitize=address,undefined -fno-omit-frame-pointer",
                      "-DCMAKE_EXE_LINKER_FLAGS=-fsanitize=address,undefined"]
    if values.get("COG_ENABLE_TSAN") == "ON":
        configure += ["-DCMAKE_C_FLAGS=-fsanitize=thread -fno-omit-frame-pointer",
                      "-DCMAKE_EXE_LINKER_FLAGS=-fsanitize=thread"]
    run(configure, root, env)
    run(["cmake", "--build", consumer, "--parallel", "2"], root, env)
    settings = root / "settings"
    settings.mkdir()
    (settings / "prompts").mkdir()
    (settings / "prompts" / "operator.md").write_text("Operator policy.\n")
    (settings / "prompts" / "replacement.md").write_text("Replacement policy.\n")
    (settings / "prompts" / "link.md").symlink_to("operator.md")
    (settings / "agents").mkdir()
    (settings / "agents" / "reviewer.md").write_text(
        "---\ncog-agent: 1\nname: reviewer\ndescription: Review\n"
        "tools: read_file\n---\nReview the input.\n"
    )
    (settings / "settings.conf").write_text(
        "# revision 5\n"
        "apis.local.contract = openai.chat-completions\n"
        "apis.local.revision = 1\n"
        "apis.future.contract = openai.responses\n"
        "apis.future.revision = 1\n"
        "providers.local.api = local\n"
        "providers.local.base-url = http://127.0.0.1:8080/v1\n"
        "providers.local.credential-ref = env:COG_FIXTURE_SECRET\n"
        "providers.local.limits.max-output-tokens = 222\n"
        "providers.local.limits.max-context-bytes = 8192\n"
        "providers.local.limits.max-retries = 3\n"
        "providers.local.limits.max-tool-rounds = 4\n"
        "providers.local.models.operator.limits.max-output-tokens = 111\n"
        "providers.local.models.operator.limits.max-tool-ms = 1000\n"
        "providers.local.models.operator.limits.max-tool-output-bytes = 4096\n"
        "profiles.dev.limits.max-retries = 0\n"
        "profiles.dev.limits.max-turn-ms = 5000\n"
        "profiles.dev.limits.max-retry-elapsed-ms = 250\n"
        "providers.local.models.operator.id = operator/v1\n"
        "providers.local.models.operator.defaults = bounded\n"
        "providers.local.models.replacement.id = operator/v2\n"
        "models.defaults.bounded.parallel-tool-calls = false\n"
        "providers.future.api = future\n"
        "providers.future.base-url = http://127.0.0.1:8080/v1\n"
        "providers.future.credential-ref = env:COG_FIXTURE_SECRET\n"
        "profiles.future.provider = future\n"
        "profiles.future.model = operator/v1\n"
        "profiles.dev.provider = local\n"
        "profiles.dev.model = operator\n"
        "profiles.dev.system-prompt = operator\n"
        "prompts.operator.file = prompts/operator.md\n"
        "prompts.replacement.file = prompts/replacement.md\n"
        "prompts.absent.file = prompts/absent.md\n"
        "profiles.selected = dev\n"
        "agents.reviewer.instructions = agents/reviewer.md\n"
        "agents.reviewer.preferred-profiles = dev future\n"
    )
    run([consumer / "installed_runtime", settings], root, env)
    run([consumer / "installed_ui_fixture"], root, env)
print("CLI-disabled relocated installed runtime consumer passed")
