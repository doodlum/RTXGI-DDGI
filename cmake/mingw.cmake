# Settings for building the Windows binaries with Clang and MinGW-w64 (cross-compiling from macOS):
# see cmake/mingw-w64-x86_64.cmake. Included from the top CMakeLists.txt before any target.
if(NOT MINGW)
    return()
endif()
include_directories(BEFORE "${CMAKE_CURRENT_LIST_DIR}/mingw-include")
# MSVC pulls these in through its own headers.
add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include cstddef>"
                    "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include cstdint>"
                    "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include cstdio>"
                    "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include cstring>")
add_compile_options(-Wno-everything)
# Newer Windows SDKs name WIC's locked-bitmap pointer type; MinGW-w64's wincodec.h uses BYTE*.
add_compile_definitions("WICInProcPointer=BYTE*")
# MinGW-w64's __uuidof needs each interface's GUID declared (__CRT_UUID_DECL); the Agility SDK's headers
# don't, so rtxgi/D3D12Compat.h includes Microsoft's DirectX-Headers dxguids.h (matching the Agility SDK).
include(FetchContent)
FetchContent_Declare(
    DirectX-Headers
    GIT_REPOSITORY https://github.com/microsoft/DirectX-Headers.git
    GIT_TAG        v1.606.4
    GIT_SHALLOW    TRUE
    SOURCE_DIR     "${CMAKE_SOURCE_DIR}/external/DirectX-Headers"
    SOURCE_SUBDIR  headers-only # only the headers are needed
)
FetchContent_MakeAvailable(DirectX-Headers)
include_directories("${CMAKE_SOURCE_DIR}/external/DirectX-Headers/include")
# Every target (the SDK library too) takes d3d12.h from the Agility SDK, as the Test Harness does:
# MinGW-w64's own d3d12.h declares the GUIDs itself and would clash with dxguids.h.
include_directories(BEFORE "${CMAKE_SOURCE_DIR}/external/agilitysdk/build/native/include")
