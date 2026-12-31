# Worker runtime module (llama.cpp backed). Added only when
# NAIM_ENABLE_LLAMA_RUNTIME is ON.
#
#   naim-worker-runtime       worker app: engine host, config loader, model
#                             resolver and signal/status services.
#   naim-workerd              thin executable (main.cpp), non-Windows only.

file(GLOB_RECURSE NAIM_WORKER_RUNTIME_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_WORKER_RUNTIME_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-worker-runtime ${NAIM_WORKER_RUNTIME_SOURCES})
target_include_directories(
  naim-worker-runtime PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(
  naim-worker-runtime
  PUBLIC
    naim-common
  PRIVATE
    llama-common
    naim-http-decoder-headers
    Threads::Threads
)
naim_enable_strict_warnings(naim-worker-runtime)
# llama.cpp is built in this tree and is not part of the installed package,
# so the runtime is available in the build tree only.
naim_package_library(naim-worker-runtime Runtime::Worker IN_TREE_ONLY)

if(NOT WIN32)
  add_executable(naim-workerd main.cpp)
  target_link_libraries(naim-workerd PRIVATE naim-worker-runtime)
  naim_enable_strict_warnings(naim-workerd)

  if(NAIM_ENABLE_TESTS)
    add_executable(naim-worker-plane-gateway-tests tests/plane_gateway.cpp)
    target_link_libraries(naim-worker-plane-gateway-tests PRIVATE
      naim-worker-runtime naim-http-decoder-headers Threads::Threads)
    naim_enable_strict_warnings(naim-worker-plane-gateway-tests)
    add_test(NAME worker-plane-gateway COMMAND naim-worker-plane-gateway-tests)
    set_tests_properties(worker-plane-gateway PROPERTIES TIMEOUT 20)

    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
      add_test(NAME worker-local-engine
        COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/local_engine.py"
          "$<TARGET_FILE:naim-workerd>")
      set_tests_properties(worker-local-engine PROPERTIES TIMEOUT 45)
    endif()
  endif()
endif()
