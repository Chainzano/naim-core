# NAIM common module: shared state, planning, runtime and storage code.
#
# naim-common is the base library of the project. Every other module library
# links it. Test sources (*_tests.cpp) stay out of the library and are
# compiled only into the test executables (see tests/CMakeLists.txt).

file(GLOB_RECURSE NAIM_COMMON_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_COMMON_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-common ${NAIM_COMMON_SOURCES})
target_include_directories(naim-common PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(
  naim-common
  PUBLIC
    # Header-only HTTP decoder for the sources of the modules. No public
    # header includes it, so the installed package does not need it.
    $<BUILD_INTERFACE:naim-http-decoder-headers>
    nlohmann_json::nlohmann_json
    OpenSSL::Crypto
    unofficial-sodium::sodium
    unofficial::sqlite3::sqlite3
    RocksDB::rocksdb
    Boost::headers
    ICU::uc
    LibArchive::LibArchive
    Threads::Threads
)
if(WIN32)
  target_link_libraries(naim-common PRIVATE ws2_32 advapi32)
endif()
naim_enable_strict_warnings(naim-common)
naim_package_library(naim-common Common)
