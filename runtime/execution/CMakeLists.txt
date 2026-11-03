cmake_minimum_required(VERSION 4.3)
project(NaimExecution VERSION 0.1.0 LANGUAGES C CXX)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(FetchContent)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(ZLIB REQUIRED)
find_package(nlohmann_json 3.11 CONFIG REQUIRED)
option(NAIM_EXECUTION_BUILD_TESTS "Build native execution runtime checks" OFF)
option(NAIM_EXECUTION_INSTALL_SDK "Install execution development headers and archives" ${PROJECT_IS_TOP_LEVEL})
option(NAIM_EXECUTION_SANDBOX_TESTS "Run Linux kernel isolation checks (requires configured bubblewrap)" OFF)
set(NAIM_EXECUTION_BWRAP "/usr/bin/bwrap" CACHE FILEPATH "System-protected bubblewrap launcher for isolation checks")
set(naim_local_hands_default OFF)
if((UNIX OR WIN32) AND NOT ANDROID)
  set(naim_local_hands_default ON)
endif()
option(NAIM_EXECUTION_BUILD_HANDS "Build authenticated local execution transport" ${naim_local_hands_default})
option(NAIM_EXECUTION_BUILD_SANDBOX_HELPER "Build the pinned Linux bubblewrap helper" OFF)
if(NAIM_EXECUTION_BUILD_SANDBOX_HELPER)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "The bubblewrap helper requires Linux")
  endif()
  include(cmake/Bubblewrap.cmake)
endif()

FetchContent_Declare(naim_execution_vterm
  URL https://www.leonerd.org.uk/code/libvterm/libvterm-0.3.3.tar.gz
  URL_HASH SHA256=09156f43dd2128bd347cbeebe50d9a571d32c64e0cf18d211197946aff7226e0
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(naim_execution_vterm)
set(vterm_sources encoding keyboard mouse parser pen screen state unicode vterm)
list(TRANSFORM vterm_sources PREPEND "${naim_execution_vterm_SOURCE_DIR}/src/")
list(TRANSFORM vterm_sources APPEND ".c")
add_library(naim_execution_vterm STATIC ${vterm_sources})
set_target_properties(naim_execution_vterm PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON EXPORT_NAME VTerm)
target_include_directories(naim_execution_vterm PUBLIC "$<BUILD_INTERFACE:${naim_execution_vterm_SOURCE_DIR}/include>")

add_library(naim_execution_runtime STATIC
  src/hands_binding.cpp
  src/binary_codec.cpp src/code_buffer.cpp src/buffer_diff.cpp src/baseline_store.cpp src/process_output_log.cpp src/linux_sandbox.cpp
  src/process_session.cpp src/process_sessions.cpp src/process_protocol.cpp src/process_client.cpp src/process_wait.cpp
  src/terminal_screen.cpp src/terminal_input.cpp src/task_copy.cpp
  src/workspace_files.cpp src/workspace_file_client.cpp src/workspace_file_protocol.cpp src/reviewed_file_changes.cpp
  src/detail/task_file_descriptor.cpp src/detail/terminal_snapshot.cpp src/detail/file_transfer_store.cpp)
if(UNIX)
  target_sources(naim_execution_runtime PRIVATE src/process_session_posix.cpp src/task_files.cpp)
  if(NOT APPLE AND NOT ANDROID)
    target_link_libraries(naim_execution_runtime PRIVATE util)
  endif()
endif()
if(WIN32)
  target_sources(naim_execution_runtime PRIVATE src/task_files_windows.cpp src/process_session_windows.cpp src/windows_sandbox.cpp src/detail/windows_support.cpp)
  target_compile_definitions(naim_execution_runtime PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
  target_link_libraries(naim_execution_runtime PRIVATE advapi32 userenv shell32 ole32)
endif()
if(MSVC)
  add_compile_options(/utf-8)
  target_compile_options(naim_execution_runtime PRIVATE /utf-8)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_sources(naim_execution_runtime PRIVATE src/linux_hands_task.cpp)
endif()
add_library(NaimExecution::Runtime ALIAS naim_execution_runtime)
set_target_properties(naim_execution_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON EXPORT_NAME Runtime)
target_compile_features(naim_execution_runtime PUBLIC cxx_std_23)
target_include_directories(naim_execution_runtime PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>" "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_link_libraries(naim_execution_runtime PUBLIC nlohmann_json::nlohmann_json
  PRIVATE Threads::Threads OpenSSL::Crypto SQLite3::SQLite3 ZLIB::ZLIB naim_execution_vterm)

if(NAIM_EXECUTION_BUILD_HANDS)
  find_package(Boost 1.83 CONFIG REQUIRED)
  if(WIN32)
    add_library(naim_execution_hands STATIC src/local_hands_windows.cpp src/windows_hands_task.cpp
      src/hands_workspace.cpp src/workspace_task_host.cpp src/workspace_task_router.cpp src/workspace_owner.cpp src/workspace_import.cpp)
  else()
    add_library(naim_execution_hands STATIC src/local_hands.cpp src/hands_workspace.cpp
      src/workspace_task_host.cpp src/workspace_task_router.cpp src/workspace_owner.cpp src/workspace_import.cpp)
  endif()
  add_library(NaimExecution::LocalHands ALIAS naim_execution_hands)
  set_target_properties(naim_execution_hands PROPERTIES POSITION_INDEPENDENT_CODE ON EXPORT_NAME LocalHands)
  target_link_libraries(naim_execution_hands PUBLIC NaimExecution::Runtime
    PRIVATE Boost::headers Threads::Threads OpenSSL::Crypto)
  install(FILES LICENSES/BSL-1.0.txt
    DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/naim-execution/boost COMPONENT NaimExecution)
  if(WIN32)
    add_executable(naim-hands-windows src/windows_hands_main.cpp)
    add_executable(naim-workspace-owner src/workspace_owner_windows_main.cpp)
    foreach(owner IN ITEMS naim-hands-windows naim-workspace-owner)
      target_link_libraries(${owner} PRIVATE NaimExecution::LocalHands)
      target_link_options(${owner} PRIVATE "/MANIFEST:EMBED" "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/cmake/windows.manifest")
      install(TARGETS ${owner} RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/naim-execution COMPONENT NaimExecutionOwner)
    endforeach()
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(naim-hands-linux src/linux_hands_main.cpp)
    target_link_libraries(naim-hands-linux PRIVATE NaimExecution::LocalHands Boost::headers)
    set_target_properties(naim-hands-linux PROPERTIES
      INSTALL_RPATH "$ORIGIN/runtime-libs"
      INSTALL_RPATH_USE_LINK_PATH FALSE)
    install(TARGETS naim-hands-linux
      RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/naim-execution
      COMPONENT NaimExecutionOwner)
    add_executable(naim-workspace-owner src/workspace_owner_main.cpp)
    target_link_libraries(naim-workspace-owner PRIVATE NaimExecution::LocalHands Boost::headers)
    set_target_properties(naim-workspace-owner PROPERTIES
      INSTALL_RPATH "$ORIGIN/runtime-libs"
      INSTALL_RPATH_USE_LINK_PATH FALSE)
    install(TARGETS naim-workspace-owner
      RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/naim-execution
      COMPONENT NaimExecutionOwner)
    install(FILES LICENSES/BSL-1.0.txt
      DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/naim-execution/boost
      COMPONENT NaimExecutionOwner)
    install(FILES ${naim_execution_vterm_SOURCE_DIR}/LICENSE
      DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/naim-execution/libvterm
      COMPONENT NaimExecutionOwner)
    if(NAIM_EXECUTION_BUILD_SANDBOX_HELPER)
      add_dependencies(naim-hands-linux naim_execution_bwrap_build)
    endif()
  endif()
endif()

if(NAIM_EXECUTION_INSTALL_SDK)
  install(TARGETS naim_execution_runtime naim_execution_vterm EXPORT NaimExecutionTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT NaimExecution)
  if(NAIM_EXECUTION_BUILD_HANDS)
    install(TARGETS naim_execution_hands EXPORT NaimExecutionTargets
      ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT NaimExecution)
  endif()
  install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} COMPONENT NaimExecution)
  set(package_dir ${CMAKE_INSTALL_LIBDIR}/cmake/NaimExecution)
  configure_package_config_file(cmake/NaimExecutionConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/NaimExecutionConfig.cmake INSTALL_DESTINATION ${package_dir})
  write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/NaimExecutionConfigVersion.cmake
    VERSION ${PROJECT_VERSION} COMPATIBILITY ExactVersion)
  install(FILES ${CMAKE_CURRENT_BINARY_DIR}/NaimExecutionConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/NaimExecutionConfigVersion.cmake DESTINATION ${package_dir} COMPONENT NaimExecution)
  install(EXPORT NaimExecutionTargets NAMESPACE NaimExecution:: DESTINATION ${package_dir} COMPONENT NaimExecution)
endif()
install(FILES ${naim_execution_vterm_SOURCE_DIR}/LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/naim-execution/libvterm COMPONENT NaimExecution)

if(NAIM_EXECUTION_BUILD_TESTS)
  enable_testing()
  if(WIN32)
    add_executable(naim_windows_sandbox_probe tests/windows_sandbox_probe.cpp)
    target_link_libraries(naim_windows_sandbox_probe PRIVATE ws2_32 advapi32)
    add_executable(naim_windows_sandbox_tests tests/windows_sandbox_tests.cpp)
    target_link_libraries(naim_windows_sandbox_tests PRIVATE NaimExecution::Runtime ws2_32)
    add_test(NAME naim_windows_sandbox COMMAND naim_windows_sandbox_tests $<TARGET_FILE:naim_windows_sandbox_probe>)
    set_tests_properties(naim_windows_sandbox PROPERTIES TIMEOUT 40)
    foreach(check IN ITEMS file process)
      add_executable(naim_windows_${check}_tests tests/windows_${check}_tests.cpp)
      target_link_libraries(naim_windows_${check}_tests PRIVATE NaimExecution::Runtime)
      add_test(NAME naim_windows_${check} COMMAND naim_windows_${check}_tests)
      set_tests_properties(naim_windows_${check} PROPERTIES TIMEOUT 30)
    endforeach()
  endif()
  if(NAIM_EXECUTION_BUILD_HANDS AND WIN32)
    add_executable(naim_windows_workspace_owner_tests tests/windows_workspace_owner_tests.cpp)
      add_dependencies(naim_windows_workspace_owner_tests naim-hands-windows)
    target_link_libraries(naim_windows_workspace_owner_tests PRIVATE NaimExecution::LocalHands)
    add_test(NAME naim_windows_workspace_owner COMMAND naim_windows_workspace_owner_tests $<TARGET_FILE:naim-hands-windows>)
    set_tests_properties(naim_windows_workspace_owner PROPERTIES TIMEOUT 50)
    add_executable(naim_windows_local_hands_tests tests/windows_local_hands_tests.cpp)
    target_link_libraries(naim_windows_local_hands_tests PRIVATE NaimExecution::LocalHands)
    add_test(NAME naim_windows_local_hands COMMAND naim_windows_local_hands_tests)
    set_tests_properties(naim_windows_local_hands PROPERTIES TIMEOUT 20)
  endif()
  if(NAIM_EXECUTION_BUILD_HANDS AND UNIX)
    add_executable(naim_local_hands_tests tests/local_hands_tests.cpp)
    target_link_libraries(naim_local_hands_tests PRIVATE NaimExecution::LocalHands Boost::headers)
    add_test(NAME naim_local_hands COMMAND naim_local_hands_tests)
    set_tests_properties(naim_local_hands PROPERTIES TIMEOUT 20)
    add_executable(naim_hands_workspace_tests tests/hands_workspace_tests.cpp)
    target_link_libraries(naim_hands_workspace_tests PRIVATE NaimExecution::LocalHands)
    add_test(NAME naim_hands_workspace COMMAND naim_hands_workspace_tests)
    set_tests_properties(naim_hands_workspace PROPERTIES TIMEOUT 15)
    add_executable(naim_workspace_owner_tests tests/workspace_owner_tests.cpp)
    target_link_libraries(naim_workspace_owner_tests PRIVATE NaimExecution::LocalHands)
    add_test(NAME naim_workspace_owner COMMAND naim_workspace_owner_tests)
    set_tests_properties(naim_workspace_owner PROPERTIES TIMEOUT 25)
    if(TARGET naim-workspace-owner)
      find_package(Python3 REQUIRED COMPONENTS Interpreter)
      add_test(NAME naim_workspace_owner_cli COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/workspace_owner_cli_tests.py
        $<TARGET_FILE:naim-workspace-owner>)
      set_tests_properties(naim_workspace_owner_cli PROPERTIES TIMEOUT 20)
    endif()
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NAIM_EXECUTION_SANDBOX_TESTS)
    add_executable(naim_linux_sandbox_tests tests/linux_sandbox_tests.cpp)
    target_link_libraries(naim_linux_sandbox_tests PRIVATE NaimExecution::Runtime)
    if(NAIM_EXECUTION_BUILD_HANDS)
      target_link_libraries(naim_linux_sandbox_tests PRIVATE NaimExecution::LocalHands)
      target_compile_definitions(naim_linux_sandbox_tests PRIVATE NAIM_TEST_HAS_HANDS=1)
    endif()
    add_test(NAME naim_linux_sandbox COMMAND naim_linux_sandbox_tests "${NAIM_EXECUTION_BWRAP}")
    set_tests_properties(naim_linux_sandbox PROPERTIES TIMEOUT 45)
    add_test(NAME naim_buffer_diff_sandbox COMMAND $<TARGET_FILE:naim_buffer_diff_tests> --sandbox "${NAIM_EXECUTION_BWRAP}")
    set_tests_properties(naim_buffer_diff_sandbox PROPERTIES TIMEOUT 20)
    if(NAIM_EXECUTION_BUILD_HANDS)
      find_package(Python3 REQUIRED COMPONENTS Interpreter)
      add_test(NAME naim_linux_hands_cli COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/linux_hands_cli_tests.py
        $<TARGET_FILE:naim-hands-linux> "${NAIM_EXECUTION_BWRAP}")
      set_tests_properties(naim_linux_hands_cli PROPERTIES TIMEOUT 30)
      add_executable(naim_workspace_task_host_tests tests/workspace_task_host_tests.cpp)
      target_link_libraries(naim_workspace_task_host_tests PRIVATE NaimExecution::LocalHands)
      add_test(NAME naim_workspace_task_host COMMAND naim_workspace_task_host_tests
        $<TARGET_FILE:naim-hands-linux> "${NAIM_EXECUTION_BWRAP}")
      set_tests_properties(naim_workspace_task_host PROPERTIES TIMEOUT 30)
      add_test(NAME naim_workspace_owner_sandbox COMMAND naim_workspace_owner_tests
        $<TARGET_FILE:naim-hands-linux> "${NAIM_EXECUTION_BWRAP}")
      set_tests_properties(naim_workspace_owner_sandbox PROPERTIES TIMEOUT 35)
    endif()
  endif()
  if(NAIM_EXECUTION_INSTALL_SDK)
    set(naim_execution_package_targets naim_execution_runtime)
    if(NAIM_EXECUTION_BUILD_HANDS)
      list(APPEND naim_execution_package_targets naim_execution_hands)
    endif()
    set(naim_execution_owner_relative "")
    if(TARGET naim-hands-linux)
      list(APPEND naim_execution_package_targets naim-hands-linux naim-workspace-owner)
      set(naim_execution_owner_relative
        "${CMAKE_INSTALL_LIBEXECDIR}/naim-execution/$<TARGET_FILE_NAME:naim-hands-linux>")
    endif()
    add_custom_target(naim_execution_package_check
      COMMAND ${CMAKE_COMMAND}
        "-Dparent_build=${CMAKE_BINARY_DIR}"
        "-Dwork=${CMAKE_CURRENT_BINARY_DIR}/package-check"
        "-Dconsumer_source=${CMAKE_CURRENT_SOURCE_DIR}/tests/package"
        "-Dcompiler=${CMAKE_CXX_COMPILER}"
        "-Dflags=${CMAKE_CXX_FLAGS}"
        "-Dprefixes=${CMAKE_PREFIX_PATH}"
        "-Dgenerator=${CMAKE_GENERATOR}"
        "-Dplatform=${CMAKE_GENERATOR_PLATFORM}"
        "-Dtoolset=${CMAKE_GENERATOR_TOOLSET}"
        "-Dconfig=$<CONFIG>"
        "-Dctest=${CMAKE_CTEST_COMMAND}"
        "-Downer_relative=${naim_execution_owner_relative}"
        "-Dworkspace_owner_relative=${CMAKE_INSTALL_LIBEXECDIR}/naim-execution/naim-workspace-owner"
        "-Dreadelf=${CMAKE_READELF}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_package.cmake
      DEPENDS ${naim_execution_package_targets}
      USES_TERMINAL VERBATIM)
  endif()
  foreach(check IN ITEMS process_output process_wait code_buffer terminal_screen terminal_snapshot)
    add_executable(naim_${check}_tests tests/${check}_tests.cpp)
    target_link_libraries(naim_${check}_tests PRIVATE NaimExecution::Runtime)
    add_test(NAME naim_${check} COMMAND naim_${check}_tests)
    set_tests_properties(naim_${check} PROPERTIES TIMEOUT 15)
  endforeach()
  if(UNIX)
    foreach(check IN ITEMS process_session process_storage_failure task_file workspace_file workspace_transfer process_sessions process_protocol buffer_diff baseline_store reviewed_file_changes)
      add_executable(naim_${check}_tests tests/${check}_tests.cpp)
      target_link_libraries(naim_${check}_tests PRIVATE NaimExecution::Runtime)
      add_test(NAME naim_${check} COMMAND naim_${check}_tests)
      set_tests_properties(naim_${check} PROPERTIES TIMEOUT 30)
    endforeach()
    # This fixture checks the actual owner journal after an interrupted write.
    target_link_libraries(naim_workspace_file_tests PRIVATE SQLite3::SQLite3)
    set_tests_properties(naim_process_session PROPERTIES TIMEOUT 45)
  endif()
endif()

if(WIN32)
  get_property(execution_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
  foreach(execution_target IN LISTS execution_targets)
    get_target_property(execution_target_type ${execution_target} TYPE)
    if(execution_target_type STREQUAL "EXECUTABLE")
      get_target_property(execution_sources ${execution_target} SOURCES)
      if(NOT "${CMAKE_CURRENT_SOURCE_DIR}/cmake/windows.manifest" IN_LIST execution_sources AND
         NOT "cmake/windows.manifest" IN_LIST execution_sources)
        target_sources(${execution_target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/windows.manifest")
      endif()
    endif()
  endforeach()
endif()
