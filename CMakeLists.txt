cmake_minimum_required(VERSION 3.16)

project(cog
    VERSION 0.2.0
    DESCRIPTION "Cog — an LLM harness and agent framework for structured coding workflows"
    LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Build type" FORCE)
endif()

# -----------------------------------------------------------------------
# Options
# -----------------------------------------------------------------------
option(BUILD_SHARED_LIBS "Build Cog libraries as shared libraries" OFF)
option(COG_USE_VENDORED_LIBS "Build pinned curl, c-ares and OpenSSL dependencies" ON)
option(COG_BUILD_CLI "Build the CLI application" ON)
option(COG_ENABLE_ASAN "Enable AddressSanitizer + UBSan" OFF)
option(COG_ENABLE_TSAN "Enable ThreadSanitizer (mutually exclusive with ASan)" OFF)
option(COG_ENABLE_WERROR "Treat compiler warnings as errors" OFF)
option(COG_BUILD_BENCHMARKS "Build benchmark executables (opt-in; not part of the default CTest run)" OFF)

if(COG_ENABLE_ASAN AND COG_ENABLE_TSAN)
    message(FATAL_ERROR
        "COG_ENABLE_ASAN and COG_ENABLE_TSAN require separate builds")
endif()

include(CTest)

# -----------------------------------------------------------------------
# Tooling helpers
# -----------------------------------------------------------------------
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(compiler_warnings)
if(BUILD_TESTING)
    include(test_assertions)
    add_subdirectory(cmake/tests/optin)
endif()

include(GNUInstallDirs)
if(COG_USE_VENDORED_LIBS)
    include(cog_vendor)
endif()
add_subdirectory(vendor/yyjson)

# -----------------------------------------------------------------------
# Libraries
# -----------------------------------------------------------------------
add_subdirectory(libraries/cog-core)
add_subdirectory(libraries/cog-instructions)
add_subdirectory(libraries/cog-provider)
add_subdirectory(libraries/cog-toolkit)
add_subdirectory(libraries/cog-ipc)
add_subdirectory(libraries/cog-obs)
add_subdirectory(libraries/cog-config)
add_subdirectory(libraries/cog-net)
add_subdirectory(libraries/cog-orchestrator)
add_subdirectory(libraries/cog-runtime)

# -----------------------------------------------------------------------
# Applications
# -----------------------------------------------------------------------
# The shared scenario tests link cog::cli, so define the application
# targets before descending into tests/scenarios.
if(COG_BUILD_CLI)
    add_subdirectory(applications/cog-cli)
endif()

# -----------------------------------------------------------------------
# Tests
# -----------------------------------------------------------------------
add_subdirectory(tests)

# -----------------------------------------------------------------------
# Proof-of-concepts
# -----------------------------------------------------------------------
add_subdirectory(pocs)

# Test-only assertions must remain active in every configuration. Finalize
# after all targets exist; production compile flags are unchanged.
if(BUILD_TESTING)
    add_subdirectory(cmake/tests)
    cog_configure_test_assertions()
endif()

# The public structs are caller-allocated. Encode the SDK ABI family in the
# shared filename so an older executable cannot load an incompatible struct layout.
if(BUILD_SHARED_LIBS)
    set(_cog_sdk_targets cog-core cog-ipc cog-obs cog-config cog-net cog-provider
        cog-toolkit cog-orchestrator cog-instructions cog-runtime)
    if(COG_BUILD_CLI)
        list(APPEND _cog_sdk_targets cog-cli-lib cog-cli-config)
    endif()
    foreach(_cog_target IN LISTS _cog_sdk_targets)
        set_target_properties(${_cog_target} PROPERTIES
            OUTPUT_NAME "${_cog_target}-${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}")
    endforeach()
    if(COG_BUILD_CLI)
        install(TARGETS ${_cog_sdk_targets}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT cog-cli-runtime EXCLUDE_FROM_ALL)
        if(COG_USE_VENDORED_LIBS)
            install(DIRECTORY "${_vendor_prefix}/lib/" DESTINATION ${CMAKE_INSTALL_LIBDIR}
                USE_SOURCE_PERMISSIONS COMPONENT cog-cli-runtime EXCLUDE_FROM_ALL
                FILES_MATCHING PATTERN "*.so" PATTERN "*.so.*")
        endif()
    endif()
endif()

# Shared Cog libraries reside together in the package and must find one
# another after the prefix is relocated. Honor an explicit caller RPATH policy.
if(BUILD_SHARED_LIBS AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   NOT DEFINED CMAKE_INSTALL_RPATH AND NOT CMAKE_SKIP_INSTALL_RPATH AND
   NOT CMAKE_SKIP_RPATH AND NOT CMAKE_INSTALL_RPATH_USE_LINK_PATH)
    foreach(_cog_lib core ipc obs config net provider toolkit orchestrator instructions runtime)
        set_target_properties(cog-${_cog_lib} PROPERTIES INSTALL_RPATH "$ORIGIN")
    endforeach()
    if(COG_BUILD_CLI)
        set_target_properties(cog-cli-lib cog-cli-config PROPERTIES INSTALL_RPATH "$ORIGIN")
    endif()
endif()

# -----------------------------------------------------------------------
# Packaging
# -----------------------------------------------------------------------
include(cmake/cog_packaging.cmake)
