# Webgateway (CEF browsing) runtime module.
#
#   naim-webgateway-runtime   browsing server + CEF backend. The HTTP
#                             transport comes from naim-http.
#   naim-webgatewayd          thin executable (main.cpp), non-Windows only.

file(GLOB_RECURSE NAIM_WEBGATEWAY_RUNTIME_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_WEBGATEWAY_RUNTIME_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-webgateway-runtime ${NAIM_WEBGATEWAY_RUNTIME_SOURCES})
target_include_directories(
  naim-webgateway-runtime PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(
  naim-webgateway-runtime
  PUBLIC
    naim-common
    naim-http
  PRIVATE
    Boost::regex
)
if(WIN32)
  target_link_libraries(naim-webgateway-runtime PRIVATE reproc++)
endif()
if(TARGET zstd::libzstd_shared)
  target_link_libraries(naim-webgateway-runtime PRIVATE zstd::libzstd_shared)
elseif(TARGET zstd::libzstd_static)
  target_link_libraries(naim-webgateway-runtime PRIVATE zstd::libzstd_static)
endif()
if(NAIM_WITH_CEF)
  target_link_libraries(
    naim-webgateway-runtime PRIVATE naim-cef naim-cef-wrapper)
  target_compile_definitions(
    naim-webgateway-runtime PRIVATE NAIM_WITH_CEF=1 USING_CEF_SHARED=1)
endif()
naim_enable_strict_warnings(naim-webgateway-runtime)
if(NAIM_WITH_CEF)
  # The package does not install CEF, so a CEF build keeps the runtime in the
  # build tree only.
  naim_package_library(naim-webgateway-runtime Runtime::Browsing IN_TREE_ONLY)
else()
  naim_package_library(naim-webgateway-runtime Runtime::Browsing)
endif()

if(NOT WIN32)
  add_executable(naim-webgatewayd main.cpp)
  target_link_libraries(
    naim-webgatewayd
    PRIVATE
      naim-webgateway-runtime
      naim-common
      Threads::Threads
  )
  if(NAIM_WITH_CEF)
    target_compile_definitions(
      naim-webgatewayd PRIVATE NAIM_WITH_CEF=1 USING_CEF_SHARED=1)
    set_target_properties(
      naim-webgatewayd
      PROPERTIES
        BUILD_RPATH "$ORIGIN;$ORIGIN/runtime-libs"
        INSTALL_RPATH "$ORIGIN;$ORIGIN/runtime-libs"
    )
    naim_stage_cef_runtime(naim-webgatewayd)
  endif()
  naim_enable_strict_warnings(naim-webgatewayd)
endif()
