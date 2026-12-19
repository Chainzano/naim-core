# Consumer of the installed Naim package. tests/package/check_package.cmake
# installs the package of the parent build and builds this project against it.
cmake_minimum_required(VERSION 3.22)
project(NaimPackageConsumer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Naim ${NAIM_EXPECTED_VERSION} EXACT CONFIG REQUIRED
  COMPONENTS Common Http Control Operations Client Api Host Install Connector)

# Links the control, API, host and installation parts together.
add_executable(naim-package-consumer consumer_main.cpp)
target_link_libraries(naim-package-consumer
  PRIVATE Naim::Common Naim::Http Naim::Control Naim::Operations Naim::Api Naim::Host
    Naim::Install)

# Naim::Control must link without Naim::Api.
add_executable(naim-package-control-consumer control_consumer_main.cpp)
target_link_libraries(naim-package-control-consumer PRIVATE Naim::Control)

# Naim::Client must link without Naim::Control and Naim::Api.
add_executable(naim-package-client-consumer client_consumer_main.cpp)
target_link_libraries(naim-package-client-consumer PRIVATE Naim::Client)

# Naim::Connector must link without Naim::Control.
add_executable(naim-package-connector-consumer connector_consumer_main.cpp)
target_link_libraries(naim-package-connector-consumer PRIVATE Naim::Connector)

enable_testing()
add_test(NAME installed-naim-package COMMAND naim-package-consumer)
add_test(NAME installed-naim-control COMMAND naim-package-control-consumer)
add_test(NAME installed-naim-client COMMAND naim-package-client-consumer)
add_test(NAME installed-naim-connector COMMAND naim-package-connector-consumer)
set_tests_properties(installed-naim-package installed-naim-control installed-naim-client
  installed-naim-connector
  PROPERTIES TIMEOUT 30)
