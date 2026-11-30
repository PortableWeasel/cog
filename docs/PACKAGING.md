# CPack distributions

The supported binary profile is Linux on the build architecture with the
vendored shared curl, c-ares and OpenSSL dependencies. The archive includes
Cog CLI, public headers, Cog libraries, CMake exports, shared dependencies
and their installed license notices. Runtime shared libraries use relative
search paths. System libc and a host CA certificate store remain required.
Binary portability is limited by the build host libc/architecture; build on
the oldest supported distribution. No live provider requests are packaging tests.

```sh
git submodule update --init --recursive
cmake -S . -B build-dist -DCMAKE_BUILD_TYPE=Release \
  -DCOG_USE_VENDORED_LIBS=ON -DCOG_ENABLE_WERROR=ON
cmake --build build-dist --parallel 4
ctest --test-dir build-dist --output-on-failure --parallel 4
cpack --config build-dist/CPackConfig.cmake -B build-dist/packages
cpack --config build-dist/CPackSourceConfig.cmake -B build-dist/packages
```

Cog libraries are static by default. To build a shared-library archive, add
`-DBUILD_SHARED_LIBS=ON` when configuring a separate build directory. Its
archive name ends in `-shared`. The shared build requires its `lib` directory
at runtime; the installed Cog libraries use an `$ORIGIN` relative search path.
Static-linker wrapping tests do not necessarily intercept calls inside shared
libraries, so the shared build needs its own runtime and consumer verification.

TGZ is the default; override with `cpack -G ZIP` or `-DCPACK_GENERATOR=...`
at configure time. SHA256 sidecars accompany archives. Binary archive names
include version, OS and architecture. Extract the binary archive into a prefix
and run `PREFIX/bin/cog-cli --mock --no-store --prompt smoke --chunks installed`.
A separately packaged Cog TUI may be extracted into the same prefix.

To consume the SDK from another CMake project, extract the archive and point
`CMAKE_PREFIX_PATH` at its top-level directory. For example:

```cmake
find_package(cog 0.1 CONFIG REQUIRED)
add_executable(my_app main.c)
target_link_libraries(my_app PRIVATE cog::runtime)
```

Configure with `cmake -S . -B build -DCMAKE_PREFIX_PATH=/path/to/cog-prefix`.
The package also exports the individual `cog::` module targets, including
`cog::cli` when the CLI was built. Keep the extracted `lib` directory with
applications that use the bundled shared dependencies and arrange their runtime
library search path (for example, an `$ORIGIN`-relative install RPATH).

The source archive contains populated pinned upstream sources and
`vendor/source-revisions.cmake`; Git metadata and local build/install/agent
state and other untracked checkout files are excluded. An extracted archive builds with the same commands above,
without the submodule initialization step. In Git checkouts, upstream sources
must still be clean submodules. Regenerate the revision map when updating pins.
Archive checksums establish transport integrity, not authenticity; sign release
artifacts through the release process if required.

When `COG_USE_VENDORED_LIBS=OFF`, packaging follows the caller's dependency and
RPATH policy and does not bundle external dependencies. Such an archive needs
its own dependency/relocation validation and is outside the verified bundle profile.
Optional DEB/RPM/STGZ generators have no maintained native dependency policy.

## Licensing limitation

This repository currently has no project-level LICENSE file. These packages
are technical distribution candidates; the project owner must establish Cog's
redistribution terms before a public release. Dependency license notices do
not license Cog. CPack installs a project LICENSE automatically if one is
provided in the future; no license terms or contact address are invented here.
