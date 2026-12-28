# Safe C toolchain file for CMake:
#
#   cmake -DCMAKE_TOOLCHAIN_FILE="$(safecc -print-cmake-toolchain)" -S . -B build
#
# CMake learns about a compiler by building small probe programs: compiler
# identification, ABI detection, find_package(Threads), check_c_source_compiles.
# Those are ordinary unchecked C and C++, which safecc and safec++ refuse, so
# CC=safecc leaves the compiler unidentified. Here CMake is given the package's
# own clang, which it identifies as Clang, and safecc and safec++ are put in
# front of it only for the project's own sources and links.
#
# Lives in share/safe-c/cmake/ of a release package. Needs CMake 3.21 or later.
get_filename_component(_safe_c_root "${CMAKE_CURRENT_LIST_DIR}/../../.." REALPATH)
set(CMAKE_C_COMPILER "${_safe_c_root}/bin/clang")
set(CMAKE_CXX_COMPILER "${_safe_c_root}/bin/clang++")

# What safecc and safec++ add on Linux when the package has its own linker and
# C++ library. The probes get the same, so what CMake detects is what builds.
if(NOT APPLE)
  if(EXISTS "${_safe_c_root}/bin/ld.lld")
    foreach(_safe_c_kind EXE SHARED MODULE)
      set(CMAKE_${_safe_c_kind}_LINKER_FLAGS_INIT "-fuse-ld=lld --rtlib=compiler-rt --unwindlib=none")
    endforeach()
  endif()
  if(EXISTS "${_safe_c_root}/include/c++/v1")
    set(CMAKE_CXX_FLAGS_INIT "-stdlib=libc++")
  endif()
endif()

# A probe is its own small CMake project, which loads this file again.
get_property(_safe_c_probe GLOBAL PROPERTY IN_TRY_COMPILE)
if(NOT _safe_c_probe)
  set(CMAKE_C_COMPILER_LAUNCHER "${_safe_c_root}/bin/safecc" --cmake-launcher)
  set(CMAKE_C_LINKER_LAUNCHER "${_safe_c_root}/bin/safecc" --cmake-launcher)
  set(CMAKE_CXX_COMPILER_LAUNCHER "${_safe_c_root}/bin/safec++" --cmake-launcher)
  set(CMAKE_CXX_LINKER_LAUNCHER "${_safe_c_root}/bin/safec++" --cmake-launcher)
endif()
