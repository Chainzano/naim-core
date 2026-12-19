# Client module: the C++ client of the HTTP API (Naim::Client).
#
#   naim-client   calls an operation of the registry (Naim::Operations) on a
#                 controller. It uses libcurl for HTTP and HTTPS, and OpenSSL
#                 for the hash of an uploaded file. It does not use
#                 Naim::Control or Naim::Api.

file(GLOB_RECURSE NAIM_CLIENT_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_CLIENT_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-client ${NAIM_CLIENT_SOURCES})
target_include_directories(
  naim-client PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(
  naim-client
  PUBLIC
    naim-operations
    nlohmann_json::nlohmann_json
  PRIVATE
    CURL::libcurl
    OpenSSL::Crypto
)
naim_enable_strict_warnings(naim-client)
naim_package_library(naim-client Client)
