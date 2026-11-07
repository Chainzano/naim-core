# Controller module.
#
#   naim-controller-http   shared HTTP transport / network infrastructure.
#                          Linked by the controller core and by the runtime
#                          daemons (webgateway, knowledge, skills, interaction,
#                          server-connector) that embed HTTP endpoints.
#   naim-controller-core   all controller logic except the shared HTTP
#                          transport and the entry point.
#   naim-controller        thin executable (main.cpp) over the core library.

# --- Shared HTTP transport ---------------------------------------------------
# The shared transport lives in its own directory (http/); the rest of
# controller/src belongs to the controller core.
file(GLOB NAIM_CONTROLLER_HTTP_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/http/*.cpp")
add_library(naim-controller-http ${NAIM_CONTROLLER_HTTP_SOURCES})
target_include_directories(naim-controller-http PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(
  naim-controller-http
  PUBLIC naim-common
  PRIVATE naim-http-decoder-headers
)
if(WIN32)
  target_link_libraries(naim-controller-http PRIVATE ws2_32)
endif()
naim_enable_strict_warnings(naim-controller-http)

# --- Controller core ----------------------------------------------------------
file(GLOB_RECURSE NAIM_CONTROLLER_CORE_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_CONTROLLER_CORE_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-controller-core ${NAIM_CONTROLLER_CORE_SOURCES})
target_include_directories(
  naim-controller-core
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    # Generated MCP skill header (controller/include/skills/mcp_common_skill.h.in).
    "${CMAKE_BINARY_DIR}/generated"
)
target_link_libraries(
  naim-controller-core
  PUBLIC
    naim-controller-http
    naim-common
  PRIVATE
    CURL::libcurl
    OpenSSL::Crypto
    RocksDB::rocksdb
    Boost::json
    nlohmann_json_schema_validator::validator
)
if(TARGET zstd::libzstd_shared)
  target_link_libraries(naim-controller-core PRIVATE zstd::libzstd_shared)
elseif(TARGET zstd::libzstd_static)
  target_link_libraries(naim-controller-core PRIVATE zstd::libzstd_static)
endif()
target_compile_definitions(
  naim-controller-core
  PRIVATE
    NAIM_LLAMA_CPP_SOURCE_TREE="${llama_cpp_SOURCE_DIR}"
    NAIM_LLAMA_CPP_RUNTIME_OUTPUT_DIR="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
)
naim_enable_strict_warnings(naim-controller-core)

# --- Controller executable ------------------------------------------------------
add_executable(naim-controller main.cpp)
target_link_libraries(naim-controller PRIVATE naim-controller-core)
if(NAIM_CONTROLLER_BUILD_LLAMA_QUANTIZE AND TARGET llama-quantize)
  add_dependencies(naim-controller llama-quantize)
endif()
naim_enable_strict_warnings(naim-controller)
