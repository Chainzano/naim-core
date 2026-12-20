# Installs the Naim package of a build into a new prefix and builds and runs
# the consumer project (tests/package) against the installed files only.
#
# On Linux with vcpkg the consumer uses the folder of the package image
# (pack_script), so it also checks the packages without their debug part.
#
# Variables: parent_build, work, consumer_source, version, generator,
# compiler, flags, platform, toolset, config, ctest, prefixes, toolchain,
# vcpkg_installed_dir, vcpkg_triplet, pack_script.
cmake_minimum_required(VERSION 3.22)

function(naim_package_check_run)
  execute_process(COMMAND ${ARGV} RESULT_VARIABLE result)
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "Installed Naim package check failed (${result}): ${ARGV}")
  endif()
endfunction()

string(REPLACE "|" ";" prefixes "${prefixes}")
file(REMOVE_RECURSE "${work}/prefix" "${work}/package" "${work}/build")
file(MAKE_DIRECTORY "${work}")

set(build_config)
set(test_config)
if(config)
  list(APPEND build_config --config "${config}")
  list(APPEND test_config --build-config "${config}")
endif()

if(toolchain AND pack_script)
  naim_package_check_run(bash "${pack_script}" "${parent_build}" "${work}/package")
  if(EXISTS "${work}/package/scripts")
    message(FATAL_ERROR "The installed SDK contains deployment scripts")
  endif()
  set(prefix "${work}/package/naim")
  set(toolchain "${work}/package/vcpkg/scripts/buildsystems/vcpkg.cmake")
  # The consumer must not see the packages of the parent build.
  list(FILTER prefixes EXCLUDE REGEX "^${vcpkg_installed_dir}/")
  set(vcpkg_installed_dir "${work}/package/vcpkg/installed")
else()
  set(prefix "${work}/prefix")
  naim_package_check_run("${CMAKE_COMMAND}" --install "${parent_build}" --prefix "${prefix}"
    --component Naim ${build_config})
endif()

foreach(notice LICENSE COPYING cpp-httplib/LICENSE)
  if(NOT EXISTS "${prefix}/share/naim/licenses/${notice}")
    message(FATAL_ERROR "The installed SDK lacks ${notice}")
  endif()
endforeach()

set(configure_options
  -S "${consumer_source}" -B "${work}/build" -G "${generator}"
  "-DCMAKE_CXX_COMPILER=${compiler}"
  "-DCMAKE_BUILD_TYPE=${config}"
  "-DNAIM_EXPECTED_VERSION=${version}"
  "-DCMAKE_CXX_FLAGS=${flags}"
  "-DCMAKE_PREFIX_PATH=${prefix};${prefixes}")
if(platform)
  list(APPEND configure_options -A "${platform}")
endif()
if(toolset)
  list(APPEND configure_options -T "${toolset}")
endif()
if(toolchain)
  # The consumer does not install third-party packages.
  list(APPEND configure_options
    "-DCMAKE_TOOLCHAIN_FILE=${toolchain}"
    "-DVCPKG_INSTALLED_DIR=${vcpkg_installed_dir}"
    "-DVCPKG_TARGET_TRIPLET=${vcpkg_triplet}"
    "-DVCPKG_MANIFEST_MODE=OFF")
endif()
naim_package_check_run("${CMAKE_COMMAND}" ${configure_options})
naim_package_check_run("${CMAKE_COMMAND}" -E env --unset=MAKEFLAGS --
  "${CMAKE_COMMAND}" --build "${work}/build" ${build_config} -j 2)
naim_package_check_run("${ctest}" --test-dir "${work}/build" ${test_config} --output-on-failure)
