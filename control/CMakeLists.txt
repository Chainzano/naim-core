# Control module: the domain services of the control node (Naim::Control).
#
#   naim-control   planes, models, training, skills, knowledge, office,
#                  campus, auth, scheduler, telemetry and the other domains.
#                  It has no HTTP server or router. These are in Naim::Api
#                  (api/). Some domain services read HttpRequest from
#                  Naim::Common. It uses the HTTP client transport of
#                  Naim::Common to call the runtime services.

file(GLOB_RECURSE NAIM_CONTROL_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_CONTROL_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-control ${NAIM_CONTROL_SOURCES})
target_include_directories(
  naim-control
  PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  PRIVATE
    # Generated MCP skill header (templates/mcp_common_skill.h.in).
    "${CMAKE_BINARY_DIR}/generated"
)
target_link_libraries(
  naim-control
  PUBLIC
    naim-common
    naim-http
  PRIVATE
    CURL::libcurl
    OpenSSL::Crypto
    RocksDB::rocksdb
    Boost::json
    nlohmann_json_schema_validator::validator
)
if(TARGET zstd::libzstd_shared)
  target_link_libraries(naim-control PRIVATE zstd::libzstd_shared)
elseif(TARGET zstd::libzstd_static)
  target_link_libraries(naim-control PRIVATE zstd::libzstd_static)
endif()
target_compile_definitions(
  naim-control
  PRIVATE
    NAIM_LLAMA_CPP_SOURCE_TREE="${llama_cpp_SOURCE_DIR}"
    NAIM_LLAMA_CPP_RUNTIME_OUTPUT_DIR="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
)
naim_enable_strict_warnings(naim-control)
naim_package_library(naim-control Control)
