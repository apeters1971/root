# Copyright (C) 1995-2026, Rene Brun and Fons Rademakers.
# All rights reserved.
#
# For the licensing terms see $ROOTSYS/LICENSE.
# For the list of contributors see $ROOTSYS/README/CREDITS.

# Build spectra8 as part of ROOT. Upstream:
#   https://github.com/apeters1971/spectra8.git
#
# If SPECTRA8_SOURCE_DIR is set, that checkout is built via add_subdirectory
# (offline / development). Otherwise the source is fetched with ExternalProject
# (clad-style git clone; requires network).

include(ExternalProject)

# **PLEASE UPDATE ALSO THE FOLLOWING LINE WHEN UPDATING THE VERSION**
# 7 Dec 2026, https://github.com/apeters1971/spectra8.git main @ d4d675b (spectra8 2.0.0)
set(ROOT_SPECTRA8_VERSION 2.0.0)
set(ROOT_SPECTRA8_GIT_REPOSITORY "https://github.com/apeters1971/spectra8.git")
set(ROOT_SPECTRA8_GIT_TAG "d4d675b34b2dee363e4222ca64254fb55f4d7fc6")

# Bzip3 stays off: it is an optional LGPL backend and not a ROOT dependency.
# Zstd and lzma are AUTO so a system library can satisfy Codec::Zstd / Codec::Lzma;
# ROOT already links those. CUDA and HIP stay off. Metal is on for Apple so the
# default Crystal decompress path can use the GPU.
if(APPLE)
  set(_spectra8_metal ON)
else()
  set(_spectra8_metal OFF)
endif()
set(_spectra8_build_args
  -DSPECTRA8_BUILD_CLI=OFF
  -DSPECTRA8_BUILD_TESTS=OFF
  -DSPECTRA8_METAL=${_spectra8_metal}
  -DSPECTRA8_HIP=OFF
  -DSPECTRA8_CUDA=OFF
  -DSPECTRA8_NATIVE=OFF
  -DSPECTRA8_LTO=OFF
  -DSPECTRA8_ZSTD=AUTO
  -DSPECTRA8_LZMA=AUTO
  -DSPECTRA8_BZIP3=OFF
  -DCMAKE_CXX_STANDARD=20
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON
)

# OpenZL is an optional backend (Codec::OpenZl) and not a ROOT dependency. AUTO links it
# when its CMake package is found, ON requires it, OFF leaves it out. Pages written with
# OpenZL can only be read by a ROOT whose spectra8 links OpenZL as well.
set(SPECTRA8_OPENZL "AUTO" CACHE STRING "Link OpenZL into the builtin spectra8 (AUTO/ON/OFF)")
set_property(CACHE SPECTRA8_OPENZL PROPERTY STRINGS AUTO ON OFF)

# spectra8 is a static library, so Core links the packages spectra8 depends on (OpenZL
# and, through it, zstd and lz4). Their imported targets have to be visible in core/.
set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL ON)

if(SPECTRA8_SOURCE_DIR)
  if(NOT EXISTS "${SPECTRA8_SOURCE_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "SPECTRA8_SOURCE_DIR=\"${SPECTRA8_SOURCE_DIR}\" does not contain a CMake project")
  endif()

  message(STATUS "Building builtin spectra8 from ${SPECTRA8_SOURCE_DIR}")

  set(SPECTRA8_BUILD_CLI OFF CACHE BOOL "" FORCE)
  set(SPECTRA8_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(SPECTRA8_METAL ${_spectra8_metal} CACHE BOOL "" FORCE)
  set(SPECTRA8_HIP OFF CACHE BOOL "" FORCE)
  set(SPECTRA8_NATIVE OFF CACHE BOOL "" FORCE)
  set(SPECTRA8_LTO OFF CACHE BOOL "" FORCE)
  set(SPECTRA8_CUDA OFF CACHE STRING "" FORCE)
  set(SPECTRA8_ZSTD AUTO CACHE STRING "" FORCE)
  set(SPECTRA8_LZMA AUTO CACHE STRING "" FORCE)
  set(SPECTRA8_BZIP3 OFF CACHE STRING "" FORCE)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)

  add_subdirectory(${SPECTRA8_SOURCE_DIR} ${CMAKE_BINARY_DIR}/builtins/spectra8-build EXCLUDE_FROM_ALL)

  set(SPECTRA8_INCLUDE_DIRS ${SPECTRA8_SOURCE_DIR}/include)
  set(SPECTRA8_LIBRARIES spectra8_static)

  if(NOT TARGET SPECTRA8::SPECTRA8)
    add_library(SPECTRA8::SPECTRA8 ALIAS spectra8_static)
  endif()
else()
  message(STATUS "Downloading and building spectra8 ${ROOT_SPECTRA8_VERSION} from "
                  "${ROOT_SPECTRA8_GIT_REPOSITORY} (${ROOT_SPECTRA8_GIT_TAG})")

  # The nested build cannot hand its dependencies back, so OpenZL is located here and the
  # nested build is told to use that package or none. OpenZL's exported target references
  # zstd::libzstd and LZ4::lz4, which have to exist before find_package(openzl).
  set(_spectra8_openzl_args -DSPECTRA8_OPENZL=OFF)
  set(_spectra8_openzl_target "")
  if(NOT SPECTRA8_OPENZL STREQUAL "OFF")
    find_package(zstd CONFIG QUIET)
    find_package(lz4 CONFIG QUIET)
    find_package(openzl CONFIG QUIET)
    if(TARGET OpenZL::openzl)
      set(_spectra8_openzl_target OpenZL::openzl)
      set(_spectra8_openzl_args -DSPECTRA8_OPENZL=ON -Dopenzl_DIR=${openzl_DIR})
      foreach(_spectra8_dep zstd lz4)
        if(${_spectra8_dep}_DIR)
          list(APPEND _spectra8_openzl_args -D${_spectra8_dep}_DIR=${${_spectra8_dep}_DIR})
        endif()
      endforeach()
      message(STATUS "Builtin spectra8: OpenZL found (${openzl_DIR}); Codec::OpenZl enabled")
    elseif(SPECTRA8_OPENZL STREQUAL "ON")
      message(FATAL_ERROR "SPECTRA8_OPENZL=ON but the OpenZL CMake package was not found "
                          "(set openzl_DIR or CMAKE_PREFIX_PATH)")
    else()
      message(STATUS "Builtin spectra8: OpenZL not found; Codec::OpenZl unavailable")
    endif()
  endif()

  set(ROOT_SPECTRA8_PREFIX ${CMAKE_BINARY_DIR}/builtins/spectra8-prefix)
  set(ROOT_SPECTRA8_SOURCE_DIR ${ROOT_SPECTRA8_PREFIX}/src/BUILTIN_SPECTRA8)
  set(ROOT_SPECTRA8_BUILD_DIR ${ROOT_SPECTRA8_PREFIX}/src/BUILTIN_SPECTRA8-build)
  # Staged headers live outside the git tree so the path exists at configure time
  # (CMake validates INTERFACE_INCLUDE_DIRECTORIES on imported targets).
  set(ROOT_SPECTRA8_INCLUDE_DIR ${ROOT_SPECTRA8_PREFIX}/include)
  set(ROOT_SPECTRA8_LIBRARY
      ${ROOT_SPECTRA8_BUILD_DIR}/${CMAKE_STATIC_LIBRARY_PREFIX}spectra8${CMAKE_STATIC_LIBRARY_SUFFIX})
  file(MAKE_DIRECTORY ${ROOT_SPECTRA8_INCLUDE_DIR})

  if(MSVC)
    set(_spectra8_build_type Release)
    if(winrtdebug)
      set(_spectra8_build_type Debug)
    endif()
    if(NOT CMAKE_GENERATOR MATCHES Ninja)
      set(_spectra8_build_flags --config ${_spectra8_build_type})
    endif()
    set(_spectra8_extra_cmake_args
      -DCMAKE_CXX_FLAGS_RELWITHDEBINFO=${CMAKE_CXX_FLAGS_RELWITHDEBINFO}
      -DCMAKE_CXX_FLAGS_RELEASE=${CMAKE_CXX_FLAGS_RELEASE}
      -DCMAKE_CXX_FLAGS_DEBUG=${CMAKE_CXX_FLAGS_DEBUG})
  else()
    set(_spectra8_build_type Release)
    set(_spectra8_build_flags "")
    set(_spectra8_extra_cmake_args "")
  endif()

  ExternalProject_Add(
    BUILTIN_SPECTRA8
    GIT_REPOSITORY ${ROOT_SPECTRA8_GIT_REPOSITORY}
    GIT_TAG ${ROOT_SPECTRA8_GIT_TAG}
    GIT_SUBMODULES ""
    PREFIX ${ROOT_SPECTRA8_PREFIX}
    UPDATE_COMMAND ""
    CMAKE_ARGS -G ${CMAKE_GENERATOR}
      -DCMAKE_INSTALL_PREFIX=<INSTALL_DIR>
      -DCMAKE_BUILD_TYPE=${_spectra8_build_type}
      ${_spectra8_build_args}
      ${_spectra8_openzl_args}
      ${_spectra8_extra_cmake_args}
    BUILD_COMMAND ${CMAKE_COMMAND} --build <BINARY_DIR> ${_spectra8_build_flags}
                  --target spectra8_static
    INSTALL_COMMAND ""
    LOG_DOWNLOAD 1 LOG_CONFIGURE 1 LOG_BUILD 1 LOG_OUTPUT_ON_FAILURE 1
    BUILD_BYPRODUCTS ${ROOT_SPECTRA8_LIBRARY}
    TIMEOUT 600
  )
  # Listed so that the clone is reported at the end of the configuration, and refused with forbid_downloads=ON.
  set_property(GLOBAL APPEND PROPERTY ROOT_EXTERNAL_PROJECTS BUILTIN_SPECTRA8)

  # Copy public headers after the git clone, before the nested configure/build.
  ExternalProject_Add_Step(BUILTIN_SPECTRA8 stage-headers
    COMMAND ${CMAKE_COMMAND} -E rm -rf ${ROOT_SPECTRA8_INCLUDE_DIR}/spectra8
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            <SOURCE_DIR>/include/spectra8
            ${ROOT_SPECTRA8_INCLUDE_DIR}/spectra8
    DEPENDEES download
    DEPENDERS configure
  )

  add_library(SPECTRA8::SPECTRA8 IMPORTED STATIC GLOBAL)
  add_dependencies(SPECTRA8::SPECTRA8 BUILTIN_SPECTRA8)
  set_target_properties(SPECTRA8::SPECTRA8 PROPERTIES
    IMPORTED_LOCATION ${ROOT_SPECTRA8_LIBRARY}
    INTERFACE_INCLUDE_DIRECTORIES ${ROOT_SPECTRA8_INCLUDE_DIR}
  )
  if(_spectra8_openzl_target)
    set_property(TARGET SPECTRA8::SPECTRA8 APPEND PROPERTY
      INTERFACE_LINK_LIBRARIES ${_spectra8_openzl_target})
  endif()
  # The Metal objects in libspectra8.a need these frameworks when Core is linked. The
  # nested build enables Metal under the same condition (both frameworks found).
  if(_spectra8_metal)
    find_library(SPECTRA8_METAL_FRAMEWORK Metal)
    find_library(SPECTRA8_FOUNDATION_FRAMEWORK Foundation)
    mark_as_advanced(SPECTRA8_METAL_FRAMEWORK SPECTRA8_FOUNDATION_FRAMEWORK)
    if(SPECTRA8_METAL_FRAMEWORK AND SPECTRA8_FOUNDATION_FRAMEWORK)
      set_property(TARGET SPECTRA8::SPECTRA8 APPEND PROPERTY
        INTERFACE_LINK_LIBRARIES ${SPECTRA8_METAL_FRAMEWORK} ${SPECTRA8_FOUNDATION_FRAMEWORK})
    endif()
  endif()

  set(SPECTRA8_INCLUDE_DIRS ${ROOT_SPECTRA8_INCLUDE_DIR})
  set(SPECTRA8_LIBRARIES ${ROOT_SPECTRA8_LIBRARY})
endif()

set(SPECTRA8_FOUND TRUE)
set(SPECTRA8_VERSION ${ROOT_SPECTRA8_VERSION})

set(SPECTRA8_INCLUDE_DIRS ${SPECTRA8_INCLUDE_DIRS} PARENT_SCOPE)
set(SPECTRA8_LIBRARIES ${SPECTRA8_LIBRARIES} PARENT_SCOPE)
set(SPECTRA8_FOUND ${SPECTRA8_FOUND} PARENT_SCOPE)
set(SPECTRA8_VERSION ${SPECTRA8_VERSION} PARENT_SCOPE)
