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
)
naim_enable_strict_warnings(naim-worker-runtime)
# llama.cpp is built in this tree and is not part of the installed package,
# so the runtime is available in the build tree only.
naim_package_library(naim-worker-runtime Runtime::Worker IN_TREE_ONLY)

if(NOT WIN32)
  add_executable(naim-workerd main.cpp)
  target_link_libraries(naim-workerd PRIVATE naim-worker-runtime)
  naim_enable_strict_warnings(naim-workerd)
endif()
