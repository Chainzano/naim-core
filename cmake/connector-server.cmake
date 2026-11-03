# naim-server-connector target (delegation feature, experimental).
# Included from the root CMakeLists.txt only when NAIM_FEATURE_DELEGATION is ON.
# Requires: naim-common target to be defined.

add_executable(
  naim-server-connector
  server-connector/src/main.cpp
  server-connector/src/signal_handler.cpp
  server-connector/src/connector_server.cpp
  server-connector/src/connector_store.cpp
  server-connector/src/connector_relay.cpp
  controller/src/training/training_controller_transport.cpp
  server-connector/src/connector_runtime_config_loader.cpp
  server-connector/src/connector_command_line.cpp

  # network
  controller/src/http/controller_http_transport.cpp
  controller/src/http/scoped_interaction_client_cancellation.cpp
  controller/src/http/controller_http_server_support.cpp
  controller/src/infra/controller_network_manager.cpp

)

target_include_directories(naim-server-connector PRIVATE server-connector/include controller/include)
target_link_libraries(
  naim-server-connector
  PRIVATE
    naim-common
    CURL::libcurl
)
