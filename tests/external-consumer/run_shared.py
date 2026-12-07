"""Install, link, and relocate a shared Cog SDK without a loader override."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

build = Path(sys.argv[1]).resolve()
env = os.environ.copy()
for key in ("LD_LIBRARY_PATH", "LD_PRELOAD", "CMAKE_PREFIX_PATH"):
    env.pop(key, None)


def run(*args):
    return subprocess.run(args, env=env, check=True, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout


with tempfile.TemporaryDirectory(prefix="shared-consumer-", dir=build) as tmp:
    root = Path(tmp)
    prefix = root / "prefix"
    project = root / "project"
    project.mkdir()
    run("cmake", "--install", str(build), "--prefix", str(prefix))
    (project / "CMakeLists.txt").write_text('''cmake_minimum_required(VERSION 3.16)
project(shared_consumer C)
find_package(cog CONFIG REQUIRED)
add_executable(consumer main.c)
target_link_libraries(consumer PRIVATE cog::runtime)
add_executable(settings_consumer settings.c)
target_link_libraries(settings_consumer PRIVATE cog::config)
set_target_properties(consumer settings_consumer PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")
install(TARGETS consumer settings_consumer RUNTIME DESTINATION bin)
''')
    (project / "main.c").write_text('''#include <cog/runtime.h>
int main(void) { return cog_runtime_new(0, 0) == COG_OK; }
''')
    (project / "settings.c").write_text('''#include <cog/settings.h>
#include <string.h>
int main(int argc, char **argv) {
    cog_settings_t *editor = 0;
    if (argc != 2 || cog_settings_open(&editor, argv[1], "shared") != COG_OK)
        return 1;
    const cog_settings_assignment_t edits[] = {
        {"prompts.shared.file", "instructions.md"},
        {"prompts.alternate.file", "other.md"},
    };
    const char *value = 0;
    int failed = cog_settings_set_many(editor, edits, 2) != COG_OK ||
        cog_settings_commit(editor) != COG_OK ||
        cog_settings_get(editor, edits[1].path, &value) != COG_OK ||
        strcmp(value, edits[1].value) != 0;
    cog_settings_close(editor);
    return failed;
}
''')
    consumer_build = root / "consumer-build"
    run("cmake", "-S", str(project), "-B", str(consumer_build),
        "-DCMAKE_PREFIX_PATH=" + str(prefix), "-DCMAKE_INSTALL_PREFIX=" + str(prefix))
    run("cmake", "--build", str(consumer_build))
    run("cmake", "--install", str(consumer_build))
    relocated = root / "relocated"
    shutil.move(str(prefix), str(relocated))
    consumer = relocated / "bin/consumer"
    if "libcog-runtime-0.3.so" not in run("readelf", "-d", str(consumer)):
        raise RuntimeError("consumer did not link the shared Cog runtime")
    if "not found" in run("ldd", str(consumer)):
        raise RuntimeError("relocated consumer has missing dependencies")
    run(str(consumer))
    settings = root / "settings"
    settings.mkdir(mode=0o700)
    run(str(relocated / "bin/settings_consumer"), str(settings))
    run(str(relocated / "bin/cog-cli"), "--backend", "mock", "--no-store", "--prompt", "hello")
