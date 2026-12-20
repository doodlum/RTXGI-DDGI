# Cross-compile Capsaicin for Windows x64 from macOS (or Linux) with Clang and the MinGW-w64 runtime.
# Needs LLVM's clang (not Apple's) and the mingw-w64 GCC toolchain (for its headers, libraries, libstdc++ and linker):
#   brew install llvm mingw-w64 ninja cmake
#   cmake -B build-win -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake -DCMAKE_BUILD_TYPE=Release
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(_triple x86_64-w64-mingw32)

find_program(_mingw_gcc ${_triple}-gcc HINTS /opt/homebrew/opt/mingw-w64/bin /usr/local/opt/mingw-w64/bin /usr/bin REQUIRED)
get_filename_component(_mingw_root "${_mingw_gcc}" REALPATH)
get_filename_component(_mingw_root "${_mingw_root}/../.." ABSOLUTE)
if(EXISTS "${_mingw_root}/toolchain-x86_64")
    set(_mingw_root "${_mingw_root}/toolchain-x86_64") # Homebrew layout
endif()
set(MINGW_SYSROOT "${_mingw_root}" CACHE PATH "MinGW-w64 toolchain root holding ${_triple}/ and lib/gcc/")

# Wrappers around LLVM's clang that always pass --target (set LLVM_BIN to pick a specific LLVM).
set(CMAKE_C_COMPILER "${CMAKE_CURRENT_LIST_DIR}/mingw-clang/${_triple}-clang")
set(CMAKE_CXX_COMPILER "${CMAKE_CURRENT_LIST_DIR}/mingw-clang/${_triple}-clang++")
find_program(CMAKE_RC_COMPILER ${_triple}-windres HINTS "${MINGW_SYSROOT}/bin" /opt/homebrew/opt/mingw-w64/bin)
set(CMAKE_SYSROOT "${MINGW_SYSROOT}")

# MSVC extensions used by gfx and Capsaicin (__pragma, in-class specialisations, __uuidof).
set(CMAKE_C_FLAGS_INIT "-fms-extensions -B${MINGW_SYSROOT}/bin")
set(CMAKE_CXX_FLAGS_INIT "-fms-extensions -B${MINGW_SYSROOT}/bin")
# Ship the C++ runtime (and winpthread, which it needs) inside the binaries so only system DLLs are needed at run time.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static -static-libgcc -static-libstdc++ -pthread")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-static -static-libgcc -static-libstdc++ -pthread")

set(CMAKE_FIND_ROOT_PATH "${MINGW_SYSROOT}/${_triple}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
