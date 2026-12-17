# Resolves the prebuilt libwebrtc release for the current target.
#
# The manifest (libwebrtc_version.ini) has one common set of keys and optional
# per-OS overrides. An override wins when it is present and non-empty:
#
#   binary_version[_linux|_windows]
#   download_url[_linux|_windows]
#   sha256[_linux|_windows]
#
# Keeping the version in the cache and extraction paths means changing the
# manifest downloads a fresh archive instead of reusing an older one.
#
# Call this before downloading (third_party/CMakeLists.txt) or when only the
# resulting path is needed (the example runners). The function sets the
# following variables in the caller's scope:
#
#   LIBWEBRTC_BINARY_VERSION  release tag
#   LIBWEBRTC_DOWNLOAD_URL    full asset URL
#   LIBWEBRTC_SHA256          expected SHA-256, or empty when not pinned
#   LIBWEBRTC_OS              win / linux
#   LIBWEBRTC_ARCH            x64 / arm64
#   LIBWEBRTC_ASSET           release asset name without the .zip suffix
#   LIBWEBRTC_DIR             versioned extraction directory
#   LIBWEBRTC_ZIPFILE         versioned archive cache path
function(libwebrtc_resolve_paths third_party_dir)
  set(_ini "${third_party_dir}/libwebrtc_version.ini")
  if(NOT EXISTS "${_ini}")
    message(FATAL_ERROR "libwebrtc: missing version manifest at ${_ini}")
  endif()

  file(STRINGS "${_ini}" _lines)
  foreach(_line IN LISTS _lines)
    string(STRIP "${_line}" _line)
    # Skip blanks, comments (# or ;) and section headers ([name]).
    if(_line STREQUAL "" OR _line MATCHES "^[#;]" OR _line MATCHES "^\\[.*\\]$")
      continue()
    endif()
    if(NOT _line MATCHES "^([^=]+)=(.*)$")
      continue()
    endif()
    string(STRIP "${CMAKE_MATCH_1}" _key)
    string(STRIP "${CMAKE_MATCH_2}" _value)
    set(_ini_value_${_key} "${_value}")
  endforeach()

  if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set(_suffix windows)
    set(_os win)
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_suffix linux)
    set(_os linux)
  else()
    message(FATAL_ERROR
      "libwebrtc: unsupported target OS '${CMAKE_SYSTEM_NAME}'")
  endif()

  set(_version "${_ini_value_binary_version}")
  if(NOT "${_ini_value_binary_version_${_suffix}}" STREQUAL "")
    set(_version "${_ini_value_binary_version_${_suffix}}")
  endif()

  set(_url "${_ini_value_download_url}")
  if(NOT "${_ini_value_download_url_${_suffix}}" STREQUAL "")
    set(_url "${_ini_value_download_url_${_suffix}}")
  endif()

  set(_sha256 "${_ini_value_sha256}")
  if(NOT "${_ini_value_sha256_${_suffix}}" STREQUAL "")
    set(_sha256 "${_ini_value_sha256_${_suffix}}")
  endif()

  if(_version STREQUAL "" OR _url STREQUAL "")
    message(FATAL_ERROR
      "libwebrtc: ${_ini} must define binary_version and download_url "
      "(or the ${_suffix} overrides)")
  endif()

  # Strip any trailing slashes so the URL is composed with one separator.
  string(REGEX REPLACE "/+$" "" _url "${_url}")

  if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    # Visual Studio exposes the selected arch through the generator platform.
    string(TOLOWER "${CMAKE_GENERATOR_PLATFORM}" _platform)
    if(_platform STREQUAL "arm64")
      set(_arch arm64)
    elseif(_platform STREQUAL "x64" OR _platform STREQUAL "")
      if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(_arch x64)
      else()
        message(FATAL_ERROR "libwebrtc: 32-bit Windows is not supported")
      endif()
    else()
      message(FATAL_ERROR
        "libwebrtc: unsupported Windows arch '${CMAKE_GENERATOR_PLATFORM}'")
    endif()
  else()
    if(DEFINED FLUTTER_TARGET_PLATFORM AND
       FLUTTER_TARGET_PLATFORM MATCHES "arm64")
      set(_arch arm64)
    elseif(DEFINED FLUTTER_TARGET_PLATFORM AND
           FLUTTER_TARGET_PLATFORM MATCHES "x64")
      set(_arch x64)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
      set(_arch arm64)
    else()
      set(_arch x64)
    endif()
  endif()

  set(_asset "libwebrtc-${_os}-${_arch}-release")
  set(_download_url "${_url}/${_version}/${_asset}.zip")
  set(_zipfile "${third_party_dir}/downloads/${_asset}-${_version}.zip")
  set(_dir "${third_party_dir}/libwebrtc-${_version}")

  set(LIBWEBRTC_BINARY_VERSION "${_version}" PARENT_SCOPE)
  set(LIBWEBRTC_DOWNLOAD_URL "${_download_url}" PARENT_SCOPE)
  set(LIBWEBRTC_SHA256 "${_sha256}" PARENT_SCOPE)
  set(LIBWEBRTC_OS "${_os}" PARENT_SCOPE)
  set(LIBWEBRTC_ARCH "${_arch}" PARENT_SCOPE)
  set(LIBWEBRTC_ASSET "${_asset}" PARENT_SCOPE)
  set(LIBWEBRTC_DIR "${_dir}" PARENT_SCOPE)
  set(LIBWEBRTC_ZIPFILE "${_zipfile}" PARENT_SCOPE)
endfunction()
