# Controller program.
#
#   naim-controller-app   composition root, command line and serve wiring
#                         of the control node. It joins Naim::Control and
#                         Naim::Api. It is not part of the installed package.
#   naim-controller       thin executable (main.cpp) over the app library.

file(GLOB_RECURSE NAIM_CONTROLLER_APP_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_CONTROLLER_APP_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-controller-app ${NAIM_CONTROLLER_APP_SOURCES})
target_include_directories(naim-controller-app PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(
  naim-controller-app
  PUBLIC
    naim-api
    naim-client
    naim-control
    naim-common
    naim-http
  PRIVATE
    CURL::libcurl
)
# Build tree places of the llama.cpp model conversion tools. They go to the
# app only: the installed Naim::Control has no build tree paths.
target_compile_definitions(
  naim-controller-app
  PRIVATE
    NAIM_LLAMA_CPP_SOURCE_TREE="${llama_cpp_SOURCE_DIR}"
    NAIM_LLAMA_CPP_RUNTIME_OUTPUT_DIR="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
)
naim_enable_strict_warnings(naim-controller-app)

add_executable(naim-controller main.cpp)
target_link_libraries(naim-controller PRIVATE naim-controller-app)
if(NAIM_CONTROLLER_BUILD_LLAMA_QUANTIZE AND TARGET llama-quantize)
  add_dependencies(naim-controller llama-quantize)
endif()
naim_enable_strict_warnings(naim-controller)
