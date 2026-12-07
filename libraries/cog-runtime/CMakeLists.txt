include(GNUInstallDirs)
cog_vendor_yyjson(cog-runtime-yyjson runtime)
add_library(cog-runtime
    $<TARGET_OBJECTS:cog-runtime-yyjson>
    src/proposal.c src/proposal_files.c src/proposal_validation.c
    src/project.c
    src/project_endpoints.c
    src/project_files.c
    src/project_session.c
    src/project_socket.c
    src/project_catalog.c
    src/project_history.c
 src/instruction_transfer.c
 src/resource_exchange.c
 src/resource_owner.c
 src/resource_proof.c
    src/app_display.c
    src/app_observation.c
    src/app_reload.c
    src/app_sessions.c
    src/app_tools.c
    src/media.c
    src/app_turn.c
    src/compaction.c
    src/child_context.c
    src/child_result.c
    src/cli.c
    src/configuration.c
    src/limit_report.c
    src/control.c
    src/control_receipt.c
    src/delegation.c
    src/execution.c
    src/handoff.c
    src/host_runtime.c
    src/mock_provider.c
    src/option_values.c
    src/projection.c
    src/projection_codec.c
    src/runtime.c
    src/proposal_tools.c
    src/runtime_jobs.c
    src/runtime_instructions.c
    src/worker_host.c
)
add_library(cog::runtime ALIAS cog-runtime)
set_target_properties(cog-runtime PROPERTIES EXPORT_NAME runtime)
target_compile_features(cog-runtime PUBLIC c_std_11)
target_include_directories(cog-runtime PUBLIC
 $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
 $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
 PRIVATE ${PROJECT_SOURCE_DIR}/vendor/yyjson ${PROJECT_SOURCE_DIR}/vendor/yyjson/upstream/src
 ${PROJECT_SOURCE_DIR}/libraries/cog-ipc/src ${PROJECT_SOURCE_DIR}/libraries/cog-ipc/private)
target_link_libraries(cog-runtime PUBLIC cog::core cog::provider cog::instructions cog::toolkit cog::net cog::obs cog::config cog::orchestrator)
target_enable_warnings(cog-runtime)
install(FILES "${PROJECT_SOURCE_DIR}/vendor/yyjson/upstream/LICENSE"
    DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/cog-runtime RENAME yyjson-LICENSE)
install(TARGETS cog-runtime EXPORT cog-runtime-targets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/cog DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT cog-runtime-targets FILE cog-runtime-targets.cmake NAMESPACE cog:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cog-runtime)
if(BUILD_TESTING)
 add_executable(test_runtime tests/test_runtime.c)
 target_link_libraries(test_runtime PRIVATE cog::runtime)
 target_enable_warnings(test_runtime)
 add_test(NAME scenario-R10-background-tool-jobs COMMAND test_runtime background-job)
 set_tests_properties(scenario-R10-background-tool-jobs PROPERTIES LABELS scenario TIMEOUT 30)
 add_test(NAME runtime-proposal-tools COMMAND test_runtime proposal-tools)
 set_tests_properties(runtime-proposal-tools PROPERTIES LABELS "runtime;integration")
 add_test(NAME runtime-headless COMMAND test_runtime)
 set_tests_properties(runtime-headless PROPERTIES LABELS "runtime;integration")
endif()

if(BUILD_TESTING)
 foreach(fixture child_input project_endpoints project_session resource_proof instruction_transfer configuration_capsule child_capsule instruction_resolver resource_exchange resource_worker)
  add_executable(test_runtime_${fixture} tests/test_${fixture}.c)
  target_include_directories(test_runtime_${fixture} PRIVATE src)
  target_link_libraries(test_runtime_${fixture} PRIVATE cog::runtime)
  target_enable_warnings(test_runtime_${fixture})
  add_test(NAME runtime-${fixture} COMMAND test_runtime_${fixture})
  set_tests_properties(runtime-${fixture} PROPERTIES LABELS "runtime;contract")
 endforeach()
endif()

if(BUILD_TESTING AND COG_BUILD_CLI)
 find_package(Python3 COMPONENTS Interpreter REQUIRED)
 add_executable(test_stage_proposal tests/stage_proposal.c)
 target_link_libraries(test_stage_proposal PRIVATE cog::runtime)
 target_enable_warnings(test_stage_proposal)
 add_test(NAME runtime-proposals COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_proposals.py $<TARGET_FILE:test_stage_proposal> $<TARGET_FILE:cog-cli>)
 set_tests_properties(runtime-proposals PROPERTIES LABELS "runtime;cli;contract" TIMEOUT 60)
 add_executable(test_native_instructions tests/test_native_instructions.c)
 target_link_libraries(test_native_instructions PRIVATE cog::runtime)
 target_enable_warnings(test_native_instructions)
 add_test(NAME runtime-native-instructions COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_native_instructions.py
  $<TARGET_FILE:test_native_instructions> $<TARGET_FILE:cog-cli> ${PROJECT_BINARY_DIR})
 set_tests_properties(runtime-native-instructions PROPERTIES LABELS "runtime;native;integration" TIMEOUT 120)
endif()

if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
 add_executable(test_job_recovery tests/test_job_recovery.c)
 target_link_libraries(test_job_recovery PRIVATE cog::runtime)
 target_link_options(test_job_recovery PRIVATE -Wl,--wrap=cog_store_save)
 target_enable_warnings(test_job_recovery)
 add_test(NAME runtime-job-recovery COMMAND test_job_recovery)
 set_tests_properties(runtime-job-recovery PROPERTIES LABELS "runtime;contract")
 add_executable(test_runtime_ctor_failure tests/test_runtime_ctor_failure.c)
 target_link_libraries(test_runtime_ctor_failure PRIVATE cog::runtime)
 target_link_options(test_runtime_ctor_failure PRIVATE -Wl,--wrap=cog_cli_projection_new)
 target_enable_warnings(test_runtime_ctor_failure)
 add_test(NAME runtime-constructor-failure COMMAND test_runtime_ctor_failure)
 set_tests_properties(runtime-constructor-failure PROPERTIES LABELS "runtime;contract")
endif()
