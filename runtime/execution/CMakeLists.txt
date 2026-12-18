cmake_minimum_required(VERSION 3.22...4.3)
project(NaimExecution VERSION 0.1.0 LANGUAGES C CXX)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(FetchContent)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
if(NOT TARGET SQLite3::SQLite3)
  # CMake before 4.3 names the FindSQLite3 target SQLite::SQLite3.
  add_library(SQLite3::SQLite3 ALIAS SQLite::SQLite3)
endif()
find_package(ZLIB REQUIRED)
find_package(nlohmann_json 3.11 CONFIG REQUIRED)
option(NAIM_EXECUTION_BUILD_TESTS "Build native execution runtime checks" OFF)
option(NAIM_EXECUTION_INSTALL_SDK "Install execution development headers and archives" ${PROJECT_IS_TOP_LEVEL})
# The root naim-node build sets NAIM_EXECUTION_PACKAGE_EXPORT and
# NAIM_EXECUTION_PACKAGE_COMPONENT. Then the SDK is part of the Naim package.
# A standalone build installs its own NaimExecution package. Maglev adds this
# folder with FetchContent SOURCE_SUBDIR. Both packages use the same Naim::
# target names.
if(NAIM_EXECUTION_PACKAGE_EXPORT)
  set(naim_execution_export ${NAIM_EXECUTION_PACKAGE_EXPORT})
  set(naim_execution_component ${NAIM_EXECUTION_PACKAGE_COMPONENT})
  set(naim_execution_own_package OFF)
else()
  set(naim_execution_export NaimExecutionTargets)
  set(naim_execution_component NaimExecution)
  set(naim_execution_own_package ON)
endif()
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
file(GLOB NAIM_EXECUTION_VTERM_SOURCES CONFIGURE_DEPENDS
  "${naim_execution_vterm_SOURCE_DIR}/src/*.c")
add_library(naim_execution_vterm STATIC ${NAIM_EXECUTION_VTERM_SOURCES})
set_target_properties(naim_execution_vterm PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON EXPORT_NAME Execution::VTerm)
target_include_directories(naim_execution_vterm PUBLIC "$<BUILD_INTERFACE:${naim_execution_vterm_SOURCE_DIR}/include>")

# Source layout: platform-specific implementations live in their own
# directories (src/posix, src/windows, src/linux, src/hands/<platform>), so
# every target is a plain glob of directories - no individual source file is
# ever listed.

# naim_execution_runtime: cross-platform sources (src/ root + src/detail/),
# the current platform's implementations, and - on Linux only - the Linux
# helpers. Standalone executables are added explicitly below.
file(GLOB NAIM_EXECUTION_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/detail/*.cpp")
if(WIN32)
  file(GLOB NAIM_EXECUTION_PLATFORM_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/windows/*.cpp")
else()
  file(GLOB NAIM_EXECUTION_PLATFORM_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/posix/*.cpp")
endif()
list(APPEND NAIM_EXECUTION_SOURCES ${NAIM_EXECUTION_PLATFORM_SOURCES})
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  file(GLOB NAIM_EXECUTION_LINUX_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/linux/*.cpp")
  list(APPEND NAIM_EXECUTION_SOURCES ${NAIM_EXECUTION_LINUX_SOURCES})
endif()

# The local-hands transport module (src/hands/): its own library, never part
# of naim_execution_runtime; src/hands/<platform> supplies the entry point
# for the current system.
file(GLOB NAIM_EXECUTION_HANDS_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/hands/*.cpp")
if(WIN32)
  file(GLOB NAIM_EXECUTION_HANDS_PLATFORM_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/hands/windows/*.cpp")
else()
  file(GLOB NAIM_EXECUTION_HANDS_PLATFORM_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/hands/posix/*.cpp")
endif()
list(APPEND NAIM_EXECUTION_HANDS_SOURCES ${NAIM_EXECUTION_HANDS_PLATFORM_SOURCES})

add_library(naim_execution_runtime STATIC ${NAIM_EXECUTION_SOURCES})
if(UNIX)
  if(NOT APPLE AND NOT ANDROID)
    target_link_libraries(naim_execution_runtime PRIVATE util)
  endif()
endif()
if(WIN32)
  target_compile_definitions(naim_execution_runtime PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
  target_link_libraries(naim_execution_runtime PRIVATE advapi32 userenv shell32 ole32)
endif()
if(MSVC)
  add_compile_options(/utf-8)
  target_compile_options(naim_execution_runtime PRIVATE /utf-8)
endif()
add_library(Naim::Execution ALIAS naim_execution_runtime)
set_target_properties(naim_execution_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON EXPORT_NAME Execution)
target_compile_features(naim_execution_runtime PUBLIC cxx_std_23)
target_include_directories(naim_execution_runtime PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>" "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_link_libraries(naim_execution_runtime PUBLIC nlohmann_json::nlohmann_json
  PRIVATE Threads::Threads OpenSSL::Crypto SQLite3::SQLite3 ZLIB::ZLIB naim_execution_vterm)

# The start helper of skill programs: an AppContainer and a job for each call.
if(WIN32)
  add_executable(naim-skill-sandbox skill_sandbox_main.cpp)
  add_executable(Naim::Execution::SkillSandbox ALIAS naim-skill-sandbox)
  target_link_libraries(naim-skill-sandbox PRIVATE Naim::Execution userenv advapi32)
  install(TARGETS naim-skill-sandbox
    RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/naim-execution COMPONENT ${naim_execution_component})
endif()

if(NAIM_EXECUTION_BUILD_HANDS)
  find_package(Boost 1.83 CONFIG REQUIRED)
  add_library(naim_execution_hands STATIC ${NAIM_EXECUTION_HANDS_SOURCES})
  add_library(Naim::Execution::LocalHands ALIAS naim_execution_hands)
  set_target_properties(naim_execution_hands PROPERTIES POSITION_INDEPENDENT_CODE ON EXPORT_NAME Execution::LocalHands)
  target_link_libraries(naim_execution_hands PUBLIC Naim::Execution
    PRIVATE Boost::headers Threads::Threads OpenSSL::Crypto)
  install(FILES LICENSES/BSL-1.0.txt
    DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/naim-execution/boost COMPONENT ${naim_execution_component})
  if(WIN32)
    add_executable(naim-hands-windows windows_hands_main.cpp)
    add_executable(naim-workspace-owner workspace_owner_windows_main.cpp)
    foreach(owner IN ITEMS naim-hands-windows naim-workspace-owner)
      target_link_libraries(${owner} PRIVATE Naim::Execution::LocalHands)
      install(TARGETS ${owner} RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/naim-execution COMPONENT NaimExecutionOwner)
    endforeach()
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(naim-hands-linux linux_hands_main.cpp)
    target_link_libraries(naim-hands-linux PRIVATE Naim::Execution::LocalHands Boost::headers)
    set_target_properties(naim-hands-linux PROPERTIES
      INSTALL_RPATH "$ORIGIN/runtime-libs"
      INSTALL_RPATH_USE_LINK_PATH FALSE)
    install(TARGETS naim-hands-linux
      RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/naim-execution
      COMPONENT NaimExecutionOwner)
    add_executable(naim-workspace-owner workspace_owner_main.cpp)
    target_link_libraries(naim-workspace-owner PRIVATE Naim::Execution::LocalHands Boost::headers)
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
  install(TARGETS naim_execution_runtime naim_execution_vterm EXPORT ${naim_execution_export}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT ${naim_execution_component})
  if(NAIM_EXECUTION_BUILD_HANDS)
    install(TARGETS naim_execution_hands EXPORT ${naim_execution_export}
      ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT ${naim_execution_component})
  endif()
  install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} COMPONENT ${naim_execution_component})
  if(naim_execution_own_package)
    set(package_dir ${CMAKE_INSTALL_LIBDIR}/cmake/NaimExecution)
    configure_package_config_file(cmake/NaimExecutionConfig.cmake.in
      ${CMAKE_CURRENT_BINARY_DIR}/NaimExecutionConfig.cmake INSTALL_DESTINATION ${package_dir})
    write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/NaimExecutionConfigVersion.cmake
      VERSION ${PROJECT_VERSION} COMPATIBILITY ExactVersion)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/NaimExecutionConfig.cmake
      ${CMAKE_CURRENT_BINARY_DIR}/NaimExecutionConfigVersion.cmake DESTINATION ${package_dir} COMPONENT NaimExecution)
    install(EXPORT NaimExecutionTargets NAMESPACE Naim:: DESTINATION ${package_dir} COMPONENT NaimExecution)
  endif()
endif()
install(FILES ${naim_execution_vterm_SOURCE_DIR}/LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/naim-execution/libvterm COMPONENT ${naim_execution_component})

if(NAIM_EXECUTION_BUILD_TESTS)
  enable_testing()
  if(WIN32)
    add_executable(naim_windows_sandbox_probe tests/windows_sandbox_probe.cpp)
    set_property(TARGET naim_windows_sandbox_probe PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    target_link_libraries(naim_windows_sandbox_probe PRIVATE ws2_32 advapi32)
    add_executable(naim_windows_sandbox_tests tests/windows_sandbox_tests.cpp)
    target_link_libraries(naim_windows_sandbox_tests PRIVATE Naim::Execution ws2_32)
    add_test(NAME naim_windows_sandbox COMMAND naim_windows_sandbox_tests $<TARGET_FILE:naim_windows_sandbox_probe>)
    set_tests_properties(naim_windows_sandbox PROPERTIES TIMEOUT 40)
    foreach(check IN ITEMS file process)
      add_executable(naim_windows_${check}_tests tests/windows_${check}_tests.cpp)
      target_link_libraries(naim_windows_${check}_tests PRIVATE Naim::Execution)
      add_test(NAME naim_windows_${check} COMMAND naim_windows_${check}_tests)
      set_tests_properties(naim_windows_${check} PROPERTIES TIMEOUT 30)
    endforeach()
  endif()
  if(NAIM_EXECUTION_BUILD_HANDS AND WIN32)
    add_executable(naim_windows_workspace_owner_tests tests/windows_workspace_owner_tests.cpp)
      add_dependencies(naim_windows_workspace_owner_tests naim-hands-windows)
    target_link_libraries(naim_windows_workspace_owner_tests PRIVATE Naim::Execution::LocalHands)
    add_test(NAME naim_windows_workspace_owner COMMAND naim_windows_workspace_owner_tests $<TARGET_FILE:naim-hands-windows>)
    set_tests_properties(naim_windows_workspace_owner PROPERTIES TIMEOUT 50)
    add_executable(naim_windows_local_hands_tests tests/windows_local_hands_tests.cpp)
    target_link_libraries(naim_windows_local_hands_tests PRIVATE Naim::Execution::LocalHands)
    add_test(NAME naim_windows_local_hands COMMAND naim_windows_local_hands_tests)
    set_tests_properties(naim_windows_local_hands PROPERTIES TIMEOUT 20)
  endif()
  if(NAIM_EXECUTION_BUILD_HANDS AND UNIX)
    add_executable(naim_local_hands_tests tests/local_hands_tests.cpp)
    target_link_libraries(naim_local_hands_tests PRIVATE Naim::Execution::LocalHands Boost::headers)
    add_test(NAME naim_local_hands COMMAND naim_local_hands_tests)
    set_tests_properties(naim_local_hands PROPERTIES TIMEOUT 20)
    add_executable(naim_hands_workspace_tests tests/hands_workspace_tests.cpp)
    target_link_libraries(naim_hands_workspace_tests PRIVATE Naim::Execution::LocalHands)
    add_test(NAME naim_hands_workspace COMMAND naim_hands_workspace_tests)
    set_tests_properties(naim_hands_workspace PROPERTIES TIMEOUT 15)
    add_executable(naim_workspace_owner_tests tests/workspace_owner_tests.cpp)
    target_link_libraries(naim_workspace_owner_tests PRIVATE Naim::Execution::LocalHands)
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
    target_link_libraries(naim_linux_sandbox_tests PRIVATE Naim::Execution)
    if(NAIM_EXECUTION_BUILD_HANDS)
      target_link_libraries(naim_linux_sandbox_tests PRIVATE Naim::Execution::LocalHands)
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
      target_link_libraries(naim_workspace_task_host_tests PRIVATE Naim::Execution::LocalHands)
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
    target_link_libraries(naim_${check}_tests PRIVATE Naim::Execution)
    add_test(NAME naim_${check} COMMAND naim_${check}_tests)
    set_tests_properties(naim_${check} PROPERTIES TIMEOUT 15)
  endforeach()
  if(UNIX)
    foreach(check IN ITEMS process_session process_storage_failure task_file workspace_file workspace_transfer process_sessions process_protocol buffer_diff baseline_store reviewed_file_changes)
      add_executable(naim_${check}_tests tests/${check}_tests.cpp)
      target_link_libraries(naim_${check}_tests PRIVATE Naim::Execution)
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
