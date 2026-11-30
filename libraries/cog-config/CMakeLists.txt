# -----------------------------------------------------------------------
# cog-config — hierarchical configuration tree with commit/rollback
# -----------------------------------------------------------------------

cog_vendor_yyjson(cog-config-yyjson config)
add_library(cog-config src/config.c src/settings.c src/settings_v1.c
    $<TARGET_OBJECTS:cog-config-yyjson>)
target_include_directories(cog-config PRIVATE
    "${PROJECT_SOURCE_DIR}/vendor/yyjson"
    "${PROJECT_SOURCE_DIR}/vendor/yyjson/upstream/src")
add_library(cog::config ALIAS cog-config)
set_target_properties(cog-config PROPERTIES EXPORT_NAME config)

target_include_directories(cog-config
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

target_compile_features(cog-config PUBLIC c_std_11)
target_link_libraries(cog-config PUBLIC cog::core)

target_enable_warnings(cog-config)

# Module-owned unit test.
#
# Stage 12.3: this module is self-testable without touching the shared
# tests/unit registration, which integration ticket dd2f55e owns.  When
# dd2f55e consolidates test registration for the four infrastructure
# modules it may move this block into tests/unit/CMakeLists.txt.
add_executable(test_config ${PROJECT_SOURCE_DIR}/tests/unit/test_config.c)
target_link_libraries(test_config PRIVATE cog::config)
target_enable_warnings(test_config)
add_test(NAME unit-config COMMAND test_config
         WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

include(GNUInstallDirs)

install(FILES "${PROJECT_SOURCE_DIR}/vendor/yyjson/upstream/LICENSE"
    DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/cog-config RENAME yyjson-LICENSE)
install(DIRECTORY include/cog
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

install(TARGETS cog-config
    EXPORT cog-config-targets)

install(EXPORT cog-config-targets
    FILE cog-config-targets.cmake
    NAMESPACE cog::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cog)
if(BUILD_TESTING)
    add_executable(test_config_bounded tests/test_config_bounded.c src/config.c)
    target_include_directories(test_config_bounded PRIVATE include
        ${PROJECT_SOURCE_DIR}/libraries/cog-core/include)
    target_enable_warnings(test_config_bounded)
    add_test(NAME unit-config-bounded COMMAND test_config_bounded)
endif()

if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Compile the settings writer into the test so linker fault injection also
    # intercepts its calls when the installed Cog libraries are shared.
    add_executable(test_settings_durability tests/test_settings_durability.c src/settings.c)
    target_link_libraries(test_settings_durability PRIVATE cog::config)
    target_link_options(test_settings_durability PRIVATE -Wl,--wrap=fsync -Wl,--wrap=cog_config_begin)
    target_enable_warnings(test_settings_durability)
    add_test(NAME unit-settings-durability COMMAND test_settings_durability)
endif()

if(BUILD_TESTING)
    add_executable(test_settings_v1 tests/test_settings_v1.c)
    target_link_libraries(test_settings_v1 PRIVATE cog::config)
    target_enable_warnings(test_settings_v1)
    add_test(NAME unit-settings-v1 COMMAND test_settings_v1)
endif()
