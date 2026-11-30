# Cog

Cog is an embeddable C11 agent runtime with a terminal client. It streams model
responses, runs workspace tools subject to approval, and saves conversations
that can be resumed or forked. It is pre-alpha.

## Build and run

On Linux, install a C compiler, CMake, Python 3, Perl, make, Git and patch.
From the checkout root, initialize the four pinned dependencies and build:

```sh
git submodule update --init
mkdir -p build/tmp
export TMPDIR="$PWD/build/tmp"
unset LD_LIBRARY_PATH
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCOG_ENABLE_WERROR=ON
cmake --build build --parallel 2
./build/applications/cog-cli/cog-cli --backend mock --no-store --prompt hello
ctest --test-dir build --output-on-failure -j4
```

The last CLI command runs one turn without credentials or a session store.
For a real model, configure a [provider profile](applications/cog-cli/CONFIGURATION.md).
To install the executable and SDK, run `cmake --install build --prefix "$PWD/install/stage"`.

The first configure builds the [vendored dependencies](vendor/README.md).
Use a fresh build directory per checkout, compiler and sanitizer. If the
dependency build fails, inspect `build/vendor/configure-error.log` and
`build/vendor/build-error.log`. The native tests need short Unix socket paths.

| Task | Guide |
|---|---|
| Configure models, resume a session, use tools or attach a controller | [CLI guide](applications/cog-cli/CONFIGURATION.md) |
| Embed the runtime or build a frontend | [Embedding](docs/EMBEDDING.md) |
| Understand ownership and failure boundaries | [System design](docs/DESIGN.md) |
| Change Cog and verify a behavior | [Contributor rules](AGENTS.md) and [scenario traces](docs/scenarios/README.md) |
| Package or qualify a build | [Packaging](docs/PACKAGING.md) and [release checks](docs/RELEASE.md) |
