# Consumer of the installed Naim package. tests/package/check_package.cmake
# installs the package of the parent build and builds this project against it.
cmake_minimum_required(VERSION 3.22)
project(NaimPackageConsumer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Naim ${NAIM_EXPECTED_VERSION} EXACT CONFIG REQUIRED
  COMPONENTS Common Http Control Operations Api Host)

# Links the control, API and host parts together.
add_executable(naim-package-consumer consumer_main.cpp)
target_link_libraries(naim-package-consumer
  PRIVATE Naim::Common Naim::Http Naim::Control Naim::Operations Naim::Api Naim::Host)

# Naim::Control must link without Naim::Api.
add_executable(naim-package-control-consumer control_consumer_main.cpp)
target_link_libraries(naim-package-control-consumer PRIVATE Naim::Control)

enable_testing()
add_test(NAME installed-naim-package COMMAND naim-package-consumer)
add_test(NAME installed-naim-control COMMAND naim-package-control-consumer)
set_tests_properties(installed-naim-package installed-naim-control
  PROPERTIES TIMEOUT 30)
