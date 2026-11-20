function(naim_configure_cef_support)
  if(NOT NAIM_ENABLE_CEF_BROWSING)
    set(NAIM_WITH_CEF OFF PARENT_SCOPE)
    return()
  endif()

  if(NOT UNIX OR APPLE)
    message(FATAL_ERROR "NAIM_ENABLE_CEF_BROWSING is currently supported only on Linux")
  endif()

  if(NOT NAIM_CEF_ROOT AND NOT NAIM_CEF_DOWNLOAD_URL)
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _cef_arch)
    if(_cef_arch MATCHES "^(x86_64|amd64)$")
      set(NAIM_CEF_DOWNLOAD_URL "https://cef-builds.spotifycdn.com/cef_binary_154.0.23%2Bg062ebe4%2Bchromium-154.0.8037.17_linux64_minimal.tar.bz2")
      set(NAIM_CEF_DOWNLOAD_SHA256 "8beed3410b79aa4ae964bb7f955f08ac550eb2a377a6d12090be8bdb7de1369d")
    elseif(_cef_arch MATCHES "^(aarch64|arm64)$")
      set(NAIM_CEF_DOWNLOAD_URL "https://cef-builds.spotifycdn.com/cef_binary_154.0.23%2Bg062ebe4%2Bchromium-154.0.8037.17_linuxarm64_minimal.tar.bz2")
      set(NAIM_CEF_DOWNLOAD_SHA256 "0d52ceed3ec40244ad2d330a370968cd1fa1442191edb762cd8e3f2dd20e045f")
    else()
      message(FATAL_ERROR "CEF requires Linux AMD64 or ARM64")
    endif()
  endif()
  if(NAIM_CEF_DOWNLOAD_URL AND NOT NAIM_CEF_DOWNLOAD_SHA256)
    message(FATAL_ERROR "CEF download requires NAIM_CEF_DOWNLOAD_SHA256")
  endif()

  set(_naim_cef_root "${NAIM_CEF_ROOT}")
  if(NOT _naim_cef_root AND NAIM_CEF_DOWNLOAD_URL)
    set(_naim_cef_archive_dir "${CMAKE_BINARY_DIR}/_deps/cef")
    set(_naim_cef_archive "${_naim_cef_archive_dir}/cef-binary-distribution.archive")
    set(_naim_cef_extract_dir "${_naim_cef_archive_dir}/unpacked")
    # NAIM_CEF_CACHE_DIR keeps verified archives by SHA256, so new build
    # directories on the same builder do not download CEF again.
    string(TOLOWER "${NAIM_CEF_DOWNLOAD_SHA256}" _naim_cef_expected_sha256)
    if(DEFINED ENV{NAIM_CEF_CACHE_DIR} AND NOT "$ENV{NAIM_CEF_CACHE_DIR}" STREQUAL "")
      set(_naim_cef_archive "$ENV{NAIM_CEF_CACHE_DIR}/${_naim_cef_expected_sha256}.archive")
      file(MAKE_DIRECTORY "$ENV{NAIM_CEF_CACHE_DIR}")
    endif()
    file(MAKE_DIRECTORY "${_naim_cef_archive_dir}")
    set(_naim_cef_archive_sha256 "")
    if(EXISTS "${_naim_cef_archive}")
      file(SHA256 "${_naim_cef_archive}" _naim_cef_archive_sha256)
    endif()
    if(_naim_cef_archive_sha256 STREQUAL _naim_cef_expected_sha256)
      message(STATUS "Using verified CEF binary distribution archive ${_naim_cef_archive}")
    else()
      # Concurrent configures write to their own partial file; the rename to
      # the final name is atomic.
      string(RANDOM LENGTH 12 _naim_cef_download_suffix)
      set(_naim_cef_partial_archive "${_naim_cef_archive}.${_naim_cef_download_suffix}.partial")
      message(STATUS "Downloading CEF binary distribution from ${NAIM_CEF_DOWNLOAD_URL}")
      file(
        DOWNLOAD
        "${NAIM_CEF_DOWNLOAD_URL}"
        "${_naim_cef_partial_archive}"
        SHOW_PROGRESS
        STATUS _naim_cef_download_status
        TLS_VERIFY ON
        EXPECTED_HASH "SHA256=${NAIM_CEF_DOWNLOAD_SHA256}"
      )
      list(GET _naim_cef_download_status 0 _naim_cef_download_code)
      list(GET _naim_cef_download_status 1 _naim_cef_download_message)
      if(NOT _naim_cef_download_code EQUAL 0)
        file(REMOVE "${_naim_cef_partial_archive}")
        message(FATAL_ERROR "Failed to download CEF binary distribution: ${_naim_cef_download_message}")
      endif()
      file(RENAME "${_naim_cef_partial_archive}" "${_naim_cef_archive}")
    endif()

    file(REMOVE_RECURSE "${_naim_cef_extract_dir}")
    file(MAKE_DIRECTORY "${_naim_cef_extract_dir}")
    file(ARCHIVE_EXTRACT INPUT "${_naim_cef_archive}" DESTINATION "${_naim_cef_extract_dir}")

    set(_naim_cef_candidate_root "${_naim_cef_extract_dir}")
    if(NOT EXISTS "${_naim_cef_candidate_root}/include/cef_app.h")
      file(GLOB _naim_cef_children LIST_DIRECTORIES true "${_naim_cef_extract_dir}/*")
      foreach(_naim_cef_child IN LISTS _naim_cef_children)
        if(EXISTS "${_naim_cef_child}/include/cef_app.h")
          set(_naim_cef_candidate_root "${_naim_cef_child}")
          break()
        endif()
      endforeach()
    endif()

    set(_naim_cef_root "${_naim_cef_candidate_root}")
    set(NAIM_CEF_ROOT "${_naim_cef_root}" CACHE PATH "Path to an unpacked CEF binary distribution" FORCE)
  endif()

  if(NOT _naim_cef_root)
    message(FATAL_ERROR
      "CEF browsing was enabled but no CEF binary distribution was provided. "
      "Set NAIM_CEF_ROOT to an unpacked distribution or NAIM_CEF_DOWNLOAD_URL to an archive URL.")
  endif()

  if(NOT EXISTS "${_naim_cef_root}/include/cef_app.h")
    message(FATAL_ERROR "NAIM_CEF_ROOT does not look like a valid CEF binary distribution: ${_naim_cef_root}")
  endif()
  if(NOT EXISTS "${_naim_cef_root}/Release/libcef.so")
    message(FATAL_ERROR "CEF binary distribution is missing Release/libcef.so: ${_naim_cef_root}")
  endif()

  add_library(naim-cef SHARED IMPORTED GLOBAL)
  set_target_properties(
    naim-cef
    PROPERTIES
      IMPORTED_LOCATION "${_naim_cef_root}/Release/libcef.so"
      INTERFACE_INCLUDE_DIRECTORIES "${_naim_cef_root}"
  )

  file(
    GLOB_RECURSE
    _naim_cef_wrapper_sources
    CONFIGURE_DEPENDS
    "${_naim_cef_root}/libcef_dll/*.cc"
    "${_naim_cef_root}/libcef_dll/*.cpp"
  )
  if(NOT _naim_cef_wrapper_sources)
    message(FATAL_ERROR "CEF binary distribution is missing libcef_dll wrapper sources: ${_naim_cef_root}")
  endif()

  add_library(naim-cef-wrapper STATIC ${_naim_cef_wrapper_sources})
  target_include_directories(
    naim-cef-wrapper
    PUBLIC
      "${_naim_cef_root}"
      "${_naim_cef_root}/libcef_dll"
  )
  target_compile_definitions(naim-cef-wrapper PRIVATE WRAPPING_CEF_SHARED=1)
  target_link_libraries(naim-cef-wrapper PUBLIC naim-cef)

  set(NAIM_WITH_CEF ON PARENT_SCOPE)
  set(NAIM_CEF_ROOT_RESOLVED "${_naim_cef_root}" PARENT_SCOPE)
endfunction()

function(naim_stage_cef_runtime target_name)
  if(NOT NAIM_WITH_CEF)
    return()
  endif()

  set(_naim_cef_root "${NAIM_CEF_ROOT_RESOLVED}")
  if(NOT _naim_cef_root)
    message(FATAL_ERROR "NAIM_WITH_CEF is ON but NAIM_CEF_ROOT_RESOLVED is empty")
  endif()

  add_custom_command(
    TARGET ${target_name}
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${_naim_cef_root}/Release/libcef.so"
            "$<TARGET_FILE_DIR:${target_name}>/libcef.so"
  )

  foreach(_cef_release_file chrome-sandbox libEGL.so libGLESv2.so libvk_swiftshader.so libvulkan.so.1 vk_swiftshader_icd.json v8_context_snapshot.bin)
    if(EXISTS "${_naim_cef_root}/Release/${_cef_release_file}")
      add_custom_command(
        TARGET ${target_name}
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_naim_cef_root}/Release/${_cef_release_file}"
                "$<TARGET_FILE_DIR:${target_name}>/${_cef_release_file}"
      )
    endif()
  endforeach()

  foreach(_cef_release_dir swiftshader)
    if(EXISTS "${_naim_cef_root}/Release/${_cef_release_dir}")
      add_custom_command(
        TARGET ${target_name}
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${_naim_cef_root}/Release/${_cef_release_dir}"
                "$<TARGET_FILE_DIR:${target_name}>/${_cef_release_dir}"
      )
    endif()
  endforeach()

  foreach(_cef_resource_entry icudtl.dat snapshot_blob.bin v8_context_snapshot.bin resources.pak chrome_100_percent.pak chrome_200_percent.pak locales)
    if(EXISTS "${_naim_cef_root}/Resources/${_cef_resource_entry}")
      if(IS_DIRECTORY "${_naim_cef_root}/Resources/${_cef_resource_entry}")
        add_custom_command(
          TARGET ${target_name}
          POST_BUILD
          COMMAND ${CMAKE_COMMAND} -E copy_directory
                  "${_naim_cef_root}/Resources/${_cef_resource_entry}"
                  "$<TARGET_FILE_DIR:${target_name}>/${_cef_resource_entry}"
        )
      else()
        add_custom_command(
          TARGET ${target_name}
          POST_BUILD
          COMMAND ${CMAKE_COMMAND} -E copy_if_different
                  "${_naim_cef_root}/Resources/${_cef_resource_entry}"
                  "$<TARGET_FILE_DIR:${target_name}>/${_cef_resource_entry}"
        )
      endif()
    endif()
  endforeach()

  foreach(_cef_release_resource snapshot_blob.bin v8_context_snapshot.bin)
    if(EXISTS "${_naim_cef_root}/Release/${_cef_release_resource}")
      add_custom_command(
        TARGET ${target_name}
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_naim_cef_root}/Release/${_cef_release_resource}"
                "$<TARGET_FILE_DIR:${target_name}>/${_cef_release_resource}"
      )
    endif()
  endforeach()
endfunction()
