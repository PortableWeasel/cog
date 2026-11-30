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
set_target_properties(consumer PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")
install(TARGETS consumer RUNTIME DESTINATION bin)
''')
    (project / "main.c").write_text('''#include <cog/runtime.h>
int main(void) { return cog_runtime_new(0, 0) == COG_OK; }
''')
    consumer_build = root / "consumer-build"
    run("cmake", "-S", str(project), "-B", str(consumer_build),
        "-DCMAKE_PREFIX_PATH=" + str(prefix), "-DCMAKE_INSTALL_PREFIX=" + str(prefix))
    run("cmake", "--build", str(consumer_build))
    run("cmake", "--install", str(consumer_build))
    relocated = root / "relocated"
    shutil.move(str(prefix), str(relocated))
    consumer = relocated / "bin/consumer"
    if "libcog-runtime.so" not in run("readelf", "-d", str(consumer)):
        raise RuntimeError("consumer did not link the shared Cog runtime")
    if "not found" in run("ldd", str(consumer)):
        raise RuntimeError("relocated consumer has missing dependencies")
    run(str(consumer))
    run(str(relocated / "bin/cog-cli"), "--backend", "mock", "--no-store", "--prompt", "hello")
