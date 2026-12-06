# Infer runtime module (llama.cpp backed). Added only when
# NAIM_ENABLE_LLAMA_RUNTIME is ON.
#
#   naim-infer-runtime        inference engines (llama library/RPC, local,
#                             vLLM), control support, prewarm and the local
#                             HTTP server.
#   naim-inferctl             thin executable (main.cpp), non-Windows only.
#   naim-plane-link           relay of a plane link (plane_link_main.cpp),
#                             non-Windows only. It does not link llama.cpp: the
#                             link services run without GPUs, where libcuda is
#                             not available.

file(GLOB_RECURSE NAIM_INFER_RUNTIME_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_INFER_RUNTIME_SOURCES EXCLUDE REGEX "_tests\\.cpp$")
list(FILTER NAIM_INFER_RUNTIME_SOURCES EXCLUDE REGEX "/plane_link_relay\\.cpp$")

add_library(naim-infer-runtime ${NAIM_INFER_RUNTIME_SOURCES})
target_include_directories(
  naim-infer-runtime PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
# llama.cpp is an external dependency; its headers must win over the system
# ones for the engine sources.
target_include_directories(
  naim-infer-runtime
  BEFORE PUBLIC
    "${llama_cpp_SOURCE_DIR}/include"
    "${llama_cpp_SOURCE_DIR}/ggml/include"
)
target_link_libraries(
  naim-infer-runtime
  PUBLIC
    naim-common
    llama
)
naim_enable_strict_warnings(naim-infer-runtime)

if(NOT WIN32)
  add_executable(naim-inferctl main.cpp)
  target_link_libraries(naim-inferctl PRIVATE naim-infer-runtime)
  naim_enable_strict_warnings(naim-inferctl)

  add_executable(naim-plane-link plane_link_main.cpp src/runtime/plane_link_relay.cpp)
  target_include_directories(naim-plane-link PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_link_libraries(naim-plane-link PRIVATE naim-common)
  naim_enable_strict_warnings(naim-plane-link)
endif()
