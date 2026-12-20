# AMD FidelityFX SDK v1.1.4 Brixelizer (thirdparty/FidelityFX-SDK) with its D3D12 backend, as a static library.
# The pass shaders are compiled by gen_ffx_permutations.py with the DXC the Test Harness downloads, in place of
# AMD's FidelityFX_SC.exe; on macOS that DXC runs through the D3DMetal Wine.
set(FFX_SDK "${CMAKE_SOURCE_DIR}/thirdparty/FidelityFX-SDK/sdk")
set(FFX_SHADER_OUT "${CMAKE_BINARY_DIR}/ffx_shaders")

file(GLOB FFX_PASS_SHADERS "${FFX_SDK}/src/backends/dx12/shaders/brixelizer/*.hlsl")
file(GLOB_RECURSE FFX_GPU_HEADERS "${FFX_SDK}/include/FidelityFX/gpu/brixelizer/*.h")
set(FFX_DXC "${CMAKE_SOURCE_DIR}/external/dxc/bin/x64/dxc.exe")
if(CMAKE_HOST_WIN32)
    set(FFX_DXC_CMD "${FFX_DXC}")
else()
    set(FFX_WINE "/Applications/Game Porting Toolkit.app/Contents/Resources/wine/bin/wine64" CACHE FILEPATH "Wine that runs DXC for the FidelityFX shaders")
    set(FFX_DXC_CMD "'${FFX_WINE}' '${FFX_DXC}'")
endif()
add_custom_command(
    OUTPUT "${FFX_SHADER_OUT}/stamp"
    COMMAND ${CMAKE_COMMAND} -E env "WINEPREFIX=${CMAKE_BINARY_DIR}/wineprefix" WINEDEBUG=-all
            python3 -I "${CMAKE_CURRENT_SOURCE_DIR}/gen_ffx_permutations.py" "${FFX_DXC_CMD}" "${FFX_SDK}" "${FFX_SHADER_OUT}"
    COMMAND ${CMAKE_COMMAND} -E touch "${FFX_SHADER_OUT}/stamp"
    DEPENDS ${FFX_PASS_SHADERS} ${FFX_GPU_HEADERS} "${CMAKE_CURRENT_SOURCE_DIR}/gen_ffx_permutations.py"
    COMMENT "Compiling FidelityFX Brixelizer shaders")
add_custom_target(ffx_brixelizer_shaders DEPENDS "${FFX_SHADER_OUT}/stamp")

# The D3D12 backend, patched for MinGW-w64 (patch_ffx_dx12.py)
set(FFX_DX12_SRC "${CMAKE_CURRENT_BINARY_DIR}/ffx_dx12_mingw.cpp")
add_custom_command(
    OUTPUT "${FFX_DX12_SRC}"
    COMMAND python3 -I "${CMAKE_CURRENT_SOURCE_DIR}/patch_ffx_dx12.py" "${FFX_SDK}/src/backends/dx12/ffx_dx12.cpp" "${FFX_DX12_SRC}"
    DEPENDS "${FFX_SDK}/src/backends/dx12/ffx_dx12.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/patch_ffx_dx12.py")

add_library(ffx_brixelizer STATIC
    "${FFX_SDK}/src/components/brixelizer/ffx_brixelizer.cpp"
    "${FFX_SDK}/src/components/brixelizer/ffx_brixelizer_raw.cpp"
    "${FFX_SDK}/src/shared/ffx_assert.cpp"
    "${FFX_SDK}/src/shared/ffx_message.cpp"
    "${FFX_SDK}/src/shared/ffx_object_management.cpp"
    "${FFX_SDK}/src/shared/ffx_breadcrumbs_list.cpp"
    "${FFX_SDK}/src/backends/shared/ffx_shader_blobs.cpp"
    "${FFX_SDK}/src/backends/shared/blob_accessors/ffx_brixelizer_shaderblobs.cpp"
    "${FFX_DX12_SRC}")
add_dependencies(ffx_brixelizer ffx_brixelizer_shaders)
target_compile_definitions(ffx_brixelizer PRIVATE FFX_BRIXELIZER FFX_CPU UNICODE _UNICODE)
target_compile_options(ffx_brixelizer PRIVATE "SHELL:-include cmath")
target_include_directories(ffx_brixelizer PUBLIC "${FFX_SDK}/include"
    PRIVATE "${CMAKE_SOURCE_DIR}/rtxgi-sdk/include" "${FFX_SDK}/src/backends/dx12" "${FFX_SDK}/src/shared" "${FFX_SDK}/src/backends/shared" "${FFX_SDK}/src/components" "${FFX_SDK}/libs" "${FFX_SHADER_OUT}")
target_link_libraries(ffx_brixelizer PUBLIC d3d12 dxgi)
