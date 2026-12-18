# Knowledge vault runtime module.
#
#   naim-knowledge-runtime    knowledge graph/store and HTTP server. The HTTP
#                             transport comes from naim-http.
#   naim-knowledged           thin executable (main.cpp), non-Windows only.

file(GLOB_RECURSE NAIM_KNOWLEDGE_RUNTIME_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NAIM_KNOWLEDGE_RUNTIME_SOURCES EXCLUDE REGEX "_tests\\.cpp$")

add_library(naim-knowledge-runtime ${NAIM_KNOWLEDGE_RUNTIME_SOURCES})
target_include_directories(
  naim-knowledge-runtime PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(
  naim-knowledge-runtime
  PUBLIC
    naim-common
    naim-http
  PRIVATE
    RocksDB::rocksdb
)
naim_enable_strict_warnings(naim-knowledge-runtime)
naim_package_library(naim-knowledge-runtime Runtime::Knowledge)

if(NOT WIN32)
  add_executable(naim-knowledged main.cpp)
  target_link_libraries(
    naim-knowledged
    PRIVATE
      naim-knowledge-runtime
      naim-common
      RocksDB::rocksdb
      Threads::Threads
  )
  naim_enable_strict_warnings(naim-knowledged)
endif()
