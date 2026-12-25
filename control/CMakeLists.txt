# Control module: the domain services of the control node (Naim::Control).
#
#   naim-control   planes, models, training, skills, knowledge, office,
#                  campus, auth, scheduler, telemetry and the other domains.
#                  It has no HTTP server or router. These are in Naim::Api
#                  (api/). No service takes an HttpRequest. The services use
#                  the HTTP client transport of Naim::Http to call the
#                  runtime services.

file(GLOB_RECURSE NAIM_CONTROL_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_CONTROL_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

# MSVC limits the size of one raw literal. Keep the data files unchanged
# because the Python checks also read them as JSON.
if(MSVC)
  function(naim_split_literal source delimiter)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/${source}")
    file(READ "${source}" content)
    string(STRIP "${content}" content)
    string(REPLACE "\n" ")${delimiter}\" \"\\n\"\nR\"${delimiter}(" content "${content}")
    get_filename_component(name "${source}" NAME)
    file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/generated/msvc/${name}"
      CONTENT "@content@" @ONLY)
  endfunction()
  naim_split_literal(src/plane/plane_schema.inc SCHEMA)
  naim_split_literal(src/training/training_workflow_catalog.inc CATALOG)
endif()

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
if(WIN32)
  target_link_libraries(naim-control PRIVATE reproc++)
endif()
if(TARGET zstd::libzstd_shared)
  target_link_libraries(naim-control PRIVATE zstd::libzstd_shared)
elseif(TARGET zstd::libzstd_static)
  target_link_libraries(naim-control PRIVATE zstd::libzstd_static)
endif()
naim_enable_strict_warnings(naim-control)
naim_package_library(naim-control Control)
