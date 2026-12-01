set(COG_TEST_CARES_BUILD_DIR "" CACHE PATH "Relocatable c-ares build for the R18 installed consumer fixture")
if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_executable(test_project_history project/project_history.c)
    target_link_libraries(test_project_history PRIVATE cog::runtime)
    target_enable_warnings(test_project_history)
    add_test(NAME runtime-project-history COMMAND test_project_history)
    set_tests_properties(runtime-project-history PROPERTIES LABELS "runtime;contract;embedding" TIMEOUT 30)
    add_executable(test_project_resolver project/project_resolver.c)
    target_link_libraries(test_project_resolver PRIVATE cog::runtime)
    target_enable_warnings(test_project_resolver)
    add_test(NAME runtime-project-resolver
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/project/run_project_resolver.py
            $<TARGET_FILE:test_project_resolver> ${PROJECT_BINARY_DIR})
    set_tests_properties(runtime-project-resolver PROPERTIES LABELS "runtime;contract;embedding" TIMEOUT 30)
endif()

if(BUILD_TESTING)
    add_executable(test_public_ui_fixture runtime-only/ui_fixture.c)
    target_link_libraries(test_public_ui_fixture PRIVATE cog::runtime)
    target_enable_warnings(test_public_ui_fixture)
    add_test(NAME runtime-public-ui-fixture COMMAND test_public_ui_fixture)
    set_tests_properties(runtime-public-ui-fixture PROPERTIES LABELS "runtime;contract;embedding" TIMEOUT 15)
endif()

if(BUILD_TESTING AND COG_BUILD_CLI AND COG_NET_CURL_BUILD_DIR AND COG_NET_CURL_LIBRARY
   AND COG_TEST_CARES_BUILD_DIR AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME unit-installed-path-audit
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_path_audit.py)
    add_test(NAME unit-installed-process-owner
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_process_owner.py ${PROJECT_BINARY_DIR})
    set_tests_properties(unit-installed-process-owner PROPERTIES TIMEOUT 30)
    add_test(NAME integration-installed-embedder
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run.py
            --build ${PROJECT_BINARY_DIR}
            --compiler ${CMAKE_C_COMPILER}
            --curl-build ${COG_NET_CURL_BUILD_DIR}
            --curl-library ${COG_NET_CURL_LIBRARY}
            --cares-build ${COG_TEST_CARES_BUILD_DIR}
            --asan $<BOOL:${COG_ENABLE_ASAN}>)
    set_tests_properties(integration-installed-embedder PROPERTIES TIMEOUT 120 LABELS "installed;embedding" RUN_SERIAL TRUE)
endif()

if(BUILD_TESTING AND NOT COG_BUILD_CLI)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME integration-installed-runtime-only
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_runtime_only.py
            ${PROJECT_BINARY_DIR} ${CMAKE_C_COMPILER})
    set_tests_properties(integration-installed-runtime-only PROPERTIES
        TIMEOUT 60 LABELS "installed;embedding;runtime" RUN_SERIAL TRUE)
endif()

if(BUILD_TESTING AND BUILD_SHARED_LIBS AND COG_BUILD_CLI AND
   COG_USE_VENDORED_LIBS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME integration-installed-shared
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_shared.py
            ${PROJECT_BINARY_DIR})
    set_tests_properties(integration-installed-shared PROPERTIES
        TIMEOUT 60 LABELS "installed;embedding")
endif()
