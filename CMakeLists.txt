cmake_minimum_required(VERSION 3.25)
project(rerevved VERSION 0.9.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Embed source-relative paths in __FILE__ and debug info, not the build host's.
add_compile_options(-ffile-prefix-map=${CMAKE_CURRENT_SOURCE_DIR}/=)

find_package(rexglue 0.14.0 REQUIRED CONFIG)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/rexglue-sdk.lock.json" REREVVED_SDK_LOCK)
foreach(_property repository commit version dirty)
    string(JSON REREVVED_SDK_LOCK_${_property} ERROR_VARIABLE _json_error
        GET "${REREVVED_SDK_LOCK}" ${_property})
    if(_json_error)
        message(FATAL_ERROR "rexglue-sdk.lock.json is missing '${_property}'")
    endif()
endforeach()
if(WIN32)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64)$")
        set(REREVVED_SDK_PLATFORM "win-amd64")
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(ARM64|arm64|aarch64)$")
        set(REREVVED_SDK_PLATFORM "win-arm64")
    endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64)$")
        set(REREVVED_SDK_PLATFORM "mac-amd64")
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(ARM64|arm64|aarch64)$")
        set(REREVVED_SDK_PLATFORM "mac-arm64")
    endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64)$")
        set(REREVVED_SDK_PLATFORM "linux-amd64")
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(ARM64|arm64|aarch64)$")
        set(REREVVED_SDK_PLATFORM "linux-arm64")
    endif()
endif()
if(NOT DEFINED REREVVED_SDK_PLATFORM)
    message(FATAL_ERROR "Unsupported ReRevved target platform")
endif()
if(NOT REREVVED_SDK_LOCK_commit STREQUAL REXGLUE_GIT_REVISION OR
   NOT REREVVED_SDK_LOCK_version STREQUAL REXGLUE_VERSION_STRING OR
   NOT REREVVED_SDK_LOCK_dirty STREQUAL REXGLUE_GIT_DIRTY OR
   NOT REREVVED_SDK_PLATFORM STREQUAL REXGLUE_BUILD_PLATFORM)
    message(FATAL_ERROR
        "Installed ReXGlue package does not match the SDK lock or target platform")
endif()

include(cmake/build_info.cmake)
rerevved_write_build_info("${CMAKE_CURRENT_BINARY_DIR}/generated/build_info.h")

if(WIN32)
    # Plume is the title-owned host layer for native presentation. Its D3D12
    # backend runs on the system runtime and its Vulkan backend builds with it.
    set(PLUME_BUILD_EXAMPLES OFF CACHE BOOL "Build Plume example applications" FORCE)
    set(PLUME_D3D12_AGILITY_SDK_ENABLED OFF CACHE BOOL "Enable the D3D12 Agility SDK in Plume" FORCE)
    add_subdirectory(thirdparty/plume)

    # Prefer the newest Windows SDK dxc to PATH tools; a Vulkan SDK dxc may be
    # unable to sign DXIL. A compiler outside the Windows SDK needs dxil.dll.
    if(NOT REREVVED_DXC)
        file(GLOB _rerevved_sdk_dxc "$ENV{ProgramFiles\(x86\)}/Windows Kits/10/bin/*/x64/dxc.exe")
        list(SORT _rerevved_sdk_dxc COMPARE NATURAL ORDER DESCENDING)
        if(_rerevved_sdk_dxc)
            list(GET _rerevved_sdk_dxc 0 _rerevved_dxc_newest)
            set(REREVVED_DXC "${_rerevved_dxc_newest}" CACHE FILEPATH "DirectX Shader Compiler" FORCE)
        else()
            find_program(REREVVED_DXC NAMES dxc HINTS "$ENV{WindowsSdkVerBinPath}/x64")
        endif()
    endif()
    get_filename_component(_rerevved_dxc_dir "${REREVVED_DXC}" DIRECTORY)
    if(NOT EXISTS "${REREVVED_DXC}")
        message(FATAL_ERROR "Presentation shaders require dxc.exe. Install the Windows SDK or set REREVVED_DXC.")
    endif()
    if(NOT REREVVED_DXC MATCHES "/Windows Kits/" AND NOT EXISTS "${_rerevved_dxc_dir}/dxil.dll")
        message(FATAL_ERROR "A dxc.exe outside the Windows SDK needs dxil.dll beside it to sign DXIL (selected: ${REREVVED_DXC}).")
    endif()
    set(REREVVED_PRESENT_SHADER_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/present/native_present.hlsl")
    set(REREVVED_PRESENT_SHADER_VERTEX "${CMAKE_CURRENT_BINARY_DIR}/generated/native_present_vertex.h")
    set(REREVVED_PRESENT_SHADER_PIXEL "${CMAKE_CURRENT_BINARY_DIR}/generated/native_present_pixel.h")
    add_custom_command(
        OUTPUT "${REREVVED_PRESENT_SHADER_VERTEX}" "${REREVVED_PRESENT_SHADER_PIXEL}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated"
        COMMAND "${REREVVED_DXC}" -T vs_6_0 -E VSMain -O3
            -Fh "${REREVVED_PRESENT_SHADER_VERTEX}" -Vn kNativePresentVertexDxil
            "${REREVVED_PRESENT_SHADER_SOURCE}"
        COMMAND "${REREVVED_DXC}" -T ps_6_0 -E PSMain -O3
            -Fh "${REREVVED_PRESENT_SHADER_PIXEL}" -Vn kNativePresentPixelDxil
            "${REREVVED_PRESENT_SHADER_SOURCE}"
        DEPENDS "${REREVVED_PRESENT_SHADER_SOURCE}"
        COMMENT "Compiling native presentation shaders"
        VERBATIM)
    add_custom_target(rerevved_present_shaders
        DEPENDS "${REREVVED_PRESENT_SHADER_VERTEX}" "${REREVVED_PRESENT_SHADER_PIXEL}"
            "${CMAKE_CURRENT_BINARY_DIR}/generated/native_immediate_vertex.h"
            "${CMAKE_CURRENT_BINARY_DIR}/generated/native_immediate_pixel.h")
    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/native_immediate_vertex.h"
            "${CMAKE_CURRENT_BINARY_DIR}/generated/native_immediate_pixel.h"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated"
        COMMAND "${REREVVED_DXC}" -T vs_6_0 -E VSMain -O3
            -Fh "${CMAKE_CURRENT_BINARY_DIR}/generated/native_immediate_vertex.h" -Vn kNativeImmediateVertexDxil
            "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/present/native_immediate.hlsl"
        COMMAND "${REREVVED_DXC}" -T ps_6_0 -E PSMain -O3
            -Fh "${CMAKE_CURRENT_BINARY_DIR}/generated/native_immediate_pixel.h" -Vn kNativeImmediatePixelDxil
            "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/present/native_immediate.hlsl"
        DEPENDS src/gpu/present/native_immediate.hlsl
        COMMENT "Compiling native overlay shaders"
        VERBATIM)

    # Plume helper passes: the HLSL of the raw executor's helpers built to DXIL,
    # one header per variant. The raw executor keeps its runtime FXC copies.
    set(REREVVED_PLUME_HELPER_HEADERS)
    function(rerevved_plume_helper_shader header_name var_name source profile entry)
        set(_out "${CMAKE_CURRENT_BINARY_DIR}/generated/native_plume_helper_${header_name}.h")
        set(_defines)
        foreach(_define IN LISTS ARGN)
            list(APPEND _defines -D "${_define}")
        endforeach()
        add_custom_command(
            OUTPUT "${_out}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated"
            COMMAND "${REREVVED_DXC}" -T ${profile} -E ${entry} -O3 ${_defines}
                -Fh "${_out}" -Vn ${var_name}
                "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/plume/${source}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/plume/${source}"
            COMMENT "Compiling Plume helper shader ${header_name}"
            VERBATIM)
        set(REREVVED_PLUME_HELPER_HEADERS ${REREVVED_PLUME_HELPER_HEADERS} "${_out}" PARENT_SCOPE)
    endfunction()
    rerevved_plume_helper_shader(copy_vertex kNativePlumeHelperCopyVertexDxil native_plume_helper_copy.hlsl vs_6_0 copy_vs)
    rerevved_plume_helper_shader(copy_pixel kNativePlumeHelperCopyPixelDxil native_plume_helper_copy.hlsl ps_6_0 copy_ps)
    rerevved_plume_helper_shader(gamma kNativePlumeHelperGammaDxil native_plume_helper_gamma.hlsl ps_6_0 gamma_ps)
    rerevved_plume_helper_shader(frame_resolve_single kNativePlumeHelperFrameResolveSingleDxil native_plume_helper_resolve.hlsl ps_6_0 resolve_frame SINGLE_SAMPLE)
    rerevved_plume_helper_shader(frame_resolve_multi kNativePlumeHelperFrameResolveMultiDxil native_plume_helper_resolve.hlsl ps_6_0 resolve_frame)
    rerevved_plume_helper_shader(guest_word_color_single kNativePlumeHelperGuestWordColorSingleDxil native_plume_helper_guest_word.hlsl ps_6_0 resolve_guest_words SINGLE_SAMPLE)
    rerevved_plume_helper_shader(guest_word_color_multi kNativePlumeHelperGuestWordColorMultiDxil native_plume_helper_guest_word.hlsl ps_6_0 resolve_guest_words)
    rerevved_plume_helper_shader(guest_word_depth_single kNativePlumeHelperGuestWordDepthSingleDxil native_plume_helper_guest_word.hlsl ps_6_0 resolve_guest_words SINGLE_SAMPLE DEPTH)
    rerevved_plume_helper_shader(guest_word_depth_multi kNativePlumeHelperGuestWordDepthMultiDxil native_plume_helper_guest_word.hlsl ps_6_0 resolve_guest_words DEPTH)
    rerevved_plume_helper_shader(surface_depth kNativePlumeHelperSurfaceDepthDxil native_plume_helper_surface_depth.hlsl ps_6_0 convert_depth)
    add_custom_target(rerevved_plume_helper_shaders DEPENDS ${REREVVED_PLUME_HELPER_HEADERS})

    # SPIR-V helper and presentation shaders for native_api=vulkan. They build only
    # when REREVVED_DXC_SPIRV names a DXC 1.8.2407.7, the compiler of the dual shader
    # pack; the DXIL shaders above keep REREVVED_DXC. Without it nothing SPIR-V is
    # built or defined, and the Vulkan startup gate keeps listing both shader sets.
    set(REREVVED_DXC_SPIRV "" CACHE FILEPATH "DXC 1.8.2407.7 that emits SPIR-V for native_api=vulkan; empty builds no SPIR-V shaders")
    set(REREVVED_DXC_SPIRV_SHA256 "" CACHE STRING "Optional SHA-256 the SPIR-V compiler must match")
    set(REREVVED_DXC_SPIRV_DLL_SHA256 "" CACHE STRING "Optional SHA-256 the dxcompiler.dll beside the SPIR-V compiler must match")
    set(REREVVED_SPIRV_VAL "" CACHE FILEPATH "Optional spirv-val that checks each SPIR-V shader as it is built")
    # Carries the SPIR-V macros and the header build to every target that compiles the
    # native sources: link it. Empty when no SPIR-V compiler is set.
    add_library(rerevved_spirv_shader_parts INTERFACE)
    if(REREVVED_DXC_SPIRV)
        if(NOT EXISTS "${REREVVED_DXC_SPIRV}")
            message(FATAL_ERROR "REREVVED_DXC_SPIRV does not exist: ${REREVVED_DXC_SPIRV}")
        endif()
        # The compiler is dxc.exe plus the dxcompiler.dll beside it; a rule depends on both.
        get_filename_component(_rerevved_spirv_dxc_dir "${REREVVED_DXC_SPIRV}" DIRECTORY)
        set(_rerevved_spirv_dxc_dll "${_rerevved_spirv_dxc_dir}/dxcompiler.dll")
        if(NOT EXISTS "${_rerevved_spirv_dxc_dll}")
            message(FATAL_ERROR "REREVVED_DXC_SPIRV needs dxcompiler.dll beside it: ${_rerevved_spirv_dxc_dll}")
        endif()
        # The checks live in one script that runs now and again before every shader rule, so
        # replacing the compiler or its dll after configure cannot skip them. A pin that is set
        # must be a 64-digit hex digest; "0" or "OFF" is an error, not a disabled check.
        set(_rerevved_spirv_check "${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_spirv_compiler.cmake")
        set(_rerevved_spirv_check_args
            "-DCOMPILER=${REREVVED_DXC_SPIRV}" "-DDLL=${_rerevved_spirv_dxc_dll}"
            "-DCOMPILER_SHA256=${REREVVED_DXC_SPIRV_SHA256}" "-DDLL_SHA256=${REREVVED_DXC_SPIRV_DLL_SHA256}")
        execute_process(COMMAND "${CMAKE_COMMAND}" ${_rerevved_spirv_check_args} -P "${_rerevved_spirv_check}"
            RESULT_VARIABLE _rerevved_spirv_check_result OUTPUT_VARIABLE _rerevved_spirv_check_out ERROR_VARIABLE _rerevved_spirv_check_err)
        if(NOT _rerevved_spirv_check_result EQUAL 0)
            message(FATAL_ERROR "${_rerevved_spirv_check_out}${_rerevved_spirv_check_err}")
        endif()
        # A replaced compiler or dll also re-runs configure.
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${REREVVED_DXC_SPIRV}" "${_rerevved_spirv_dxc_dll}")
        if(REREVVED_SPIRV_VAL AND NOT EXISTS "${REREVVED_SPIRV_VAL}")
            message(FATAL_ERROR "REREVVED_SPIRV_VAL does not exist: ${REREVVED_SPIRV_VAL}")
        endif()

        # One header per shader holding a SPIR-V byte array. BIND maps the HLSL registers
        # to the Vulkan bindings Plume's layouts use; the build's shared flags match the
        # pack's target environment.
        set(REREVVED_SPIRV_HELPER_HEADERS)
        set(REREVVED_SPIRV_PRESENT_HEADERS)
        function(rerevved_spirv_shader group header var_name source profile entry)
            cmake_parse_arguments(ARG "" "" "BIND;DEFINES" ${ARGN})
            set(_out "${CMAKE_CURRENT_BINARY_DIR}/generated/${header}.h")
            set(_spv "${CMAKE_CURRENT_BINARY_DIR}/generated/spirv/${header}.spv")
            # The flags of the shader pack's SPIR-V build: DX constant layout, the vertex stage
            # inverts Y so Vulkan's downward framebuffer matches the HLSL clip space under a
            # positive-height viewport, and the pixel stage keeps the HLSL SV_Position.w.
            set(_flags -fvk-use-dx-layout)
            if(profile MATCHES "^vs_")
                list(APPEND _flags -fvk-invert-y)
            else()
                list(APPEND _flags -fvk-use-dx-position-w)
            endif()
            foreach(_define IN LISTS ARG_DEFINES)
                list(APPEND _flags -D "${_define}")
            endforeach()
            foreach(_bind IN LISTS ARG_BIND)
                string(REPLACE "," ";" _bind_args "${_bind}")
                list(APPEND _flags -fvk-bind-register ${_bind_args})
            endforeach()
            set(_validate)
            if(REREVVED_SPIRV_VAL)
                set(_validate COMMAND "${REREVVED_SPIRV_VAL}" --target-env vulkan1.2 --scalar-block-layout "${_spv}")
            endif()
            add_custom_command(
                OUTPUT "${_out}"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated/spirv"
                COMMAND "${CMAKE_COMMAND}" ${_rerevved_spirv_check_args} -P "${_rerevved_spirv_check}"
                COMMAND "${REREVVED_DXC_SPIRV}" -spirv -fspv-target-env=vulkan1.2 -T ${profile} -E ${entry} -O3 ${_flags}
                    -Fo "${_spv}" -Fh "${_out}" -Vn ${var_name} "${source}"
                ${_validate}
                DEPENDS "${source}" "${REREVVED_DXC_SPIRV}" "${_rerevved_spirv_dxc_dll}" "${_rerevved_spirv_check}" ${REREVVED_SPIRV_VAL}
                COMMENT "Compiling SPIR-V shader ${header}"
                VERBATIM)
            set(${group} ${${group}} "${_out}" PARENT_SCOPE)
        endfunction()
        set(_rerevved_present_hlsl "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/present/native_present.hlsl")
        # Presentation: t0 and s1 of space 0 are already bindings 0 and 1 of set 0.
        rerevved_spirv_shader(REREVVED_SPIRV_PRESENT_HEADERS native_present_vertex_spirv kNativePresentVertexSpirv "${_rerevved_present_hlsl}" vs_6_0 VSMain)
        rerevved_spirv_shader(REREVVED_SPIRV_PRESENT_HEADERS native_present_pixel_spirv kNativePresentPixelSpirv "${_rerevved_present_hlsl}" ps_6_0 PSMain)
        # Overlays ship with the present pass: t0 and s1 are set 0 bindings 0 and 1, and the
        # coordinates are a push constant (HLSL guards it with __spirv__), so no BIND is needed.
        set(_rerevved_immediate_hlsl "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/present/native_immediate.hlsl")
        rerevved_spirv_shader(REREVVED_SPIRV_PRESENT_HEADERS native_immediate_vertex_spirv kNativeImmediateVertexSpirv "${_rerevved_immediate_hlsl}" vs_6_0 VSMain)
        rerevved_spirv_shader(REREVVED_SPIRV_PRESENT_HEADERS native_immediate_pixel_spirv kNativeImmediatePixelSpirv "${_rerevved_immediate_hlsl}" ps_6_0 PSMain)
        # Helpers: the textures are set 0 bindings 0 and 1, the constants b0 set 1 binding 0.
        function(rerevved_plume_helper_spirv header_name var_name source profile entry)
            cmake_parse_arguments(ARG "" "" "TEXTURES;DEFINES" ${ARGN})
            set(_binds)
            if(NOT profile STREQUAL "vs_6_0")
                set(_binds "b0,0,0,1")
                foreach(_slot IN LISTS ARG_TEXTURES)
                    list(APPEND _binds "t${_slot},0,${_slot},0")
                endforeach()
            endif()
            rerevved_spirv_shader(REREVVED_SPIRV_HELPER_HEADERS native_plume_helper_${header_name}_spirv ${var_name}
                "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/plume/${source}" ${profile} ${entry} BIND ${_binds} DEFINES ${ARG_DEFINES})
            set(REREVVED_SPIRV_HELPER_HEADERS ${REREVVED_SPIRV_HELPER_HEADERS} PARENT_SCOPE)
        endfunction()
        rerevved_plume_helper_spirv(copy_vertex kNativePlumeHelperCopyVertexSpirv native_plume_helper_copy.hlsl vs_6_0 copy_vs)
        rerevved_plume_helper_spirv(copy_pixel kNativePlumeHelperCopyPixelSpirv native_plume_helper_copy.hlsl ps_6_0 copy_ps TEXTURES 0)
        rerevved_plume_helper_spirv(gamma kNativePlumeHelperGammaSpirv native_plume_helper_gamma.hlsl ps_6_0 gamma_ps TEXTURES 0)
        rerevved_plume_helper_spirv(frame_resolve_single kNativePlumeHelperFrameResolveSingleSpirv native_plume_helper_resolve.hlsl ps_6_0 resolve_frame TEXTURES 0 DEFINES SINGLE_SAMPLE)
        rerevved_plume_helper_spirv(frame_resolve_multi kNativePlumeHelperFrameResolveMultiSpirv native_plume_helper_resolve.hlsl ps_6_0 resolve_frame TEXTURES 0)
        rerevved_plume_helper_spirv(guest_word_color_single kNativePlumeHelperGuestWordColorSingleSpirv native_plume_helper_guest_word.hlsl ps_6_0 resolve_guest_words TEXTURES 0 DEFINES SINGLE_SAMPLE)
        rerevved_plume_helper_spirv(guest_word_color_multi kNativePlumeHelperGuestWordColorMultiSpirv native_plume_helper_guest_word.hlsl ps_6_0 resolve_guest_words TEXTURES 0)
        rerevved_plume_helper_spirv(guest_word_depth_single kNativePlumeHelperGuestWordDepthSingleSpirv native_plume_helper_guest_word.hlsl ps_6_0 resolve_guest_words TEXTURES 0 1 DEFINES SINGLE_SAMPLE DEPTH)
        rerevved_plume_helper_spirv(guest_word_depth_multi kNativePlumeHelperGuestWordDepthMultiSpirv native_plume_helper_guest_word.hlsl ps_6_0 resolve_guest_words TEXTURES 0 1 DEFINES DEPTH)
        rerevved_plume_helper_spirv(surface_depth kNativePlumeHelperSurfaceDepthSpirv native_plume_helper_surface_depth.hlsl ps_6_0 convert_depth TEXTURES 0)
        add_custom_target(rerevved_spirv_shaders DEPENDS ${REREVVED_SPIRV_PRESENT_HEADERS} ${REREVVED_SPIRV_HELPER_HEADERS})
        # Every target that waits for the DXIL sets waits for these too.
        add_dependencies(rerevved_present_shaders rerevved_spirv_shaders)
        add_dependencies(rerevved_plume_helper_shaders rerevved_spirv_shaders)
        # The macros that open the gate's two parts travel with the dependency on the headers.
        target_compile_definitions(rerevved_spirv_shader_parts INTERFACE REREVVED_NATIVE_HELPER_SPIRV=1 REREVVED_NATIVE_PRESENT_SPIRV=1)
        add_dependencies(rerevved_spirv_shader_parts rerevved_spirv_shaders)
    endif()
endif()

option(REREVVED_DEVELOPER "Build the developer diagnostics recorders and replay tools; never packaged" OFF)
if(REREVVED_DEVELOPER)
    add_compile_definitions(REREVVED_DEVELOPER=1)
else()
    add_compile_definitions(REREVVED_DEVELOPER=0)
endif()

option(REREVVED_HOOK_LEAF_SETTERS "Hook the leaf D3D setters (sampler, render state, constants, declaration) for diagnostics; off leaves their guest bodies unhooked" OFF)
if(REREVVED_HOOK_LEAF_SETTERS)
    add_compile_definitions(REREVVED_HOOK_LEAF_SETTERS=1)
else()
    add_compile_definitions(REREVVED_HOOK_LEAF_SETTERS=0)
endif()

set(REREVVED_SOURCES
    src/app.cpp
    src/app_close.cpp
    src/rerevved_hooks.cpp
    src/xenos_frame_counter.cpp
    src/xenos_frame_counter.h
    src/mesh_buffer_reuse.h
    src/mesh_buffer_reuse_hooks.cpp
    src/game_content.cpp
    src/release_id.cpp
    src/release_id.h
    src/great_general_attachment.cpp
    src/great_general_attachment.h
    src/gameplay_state.cpp
    src/gameplay_state.h
    src/display_aspect.cpp
    src/display_aspect.h
    src/display_aspect_hooks.cpp
    src/display_aspect_hooks.h
    src/display_aspect_narrow_hooks.cpp
    src/portable_mode.cpp
    src/portable_mode.h
    src/screenshots.cpp
    src/screenshots.h
    src/gpu/guest_gpu_service.cpp
    src/gpu/guest_gpu_service.h
    src/gpu/completion/completion_ledger.cpp
    src/gpu/completion/completion_ledger.h
    src/gpu/completion/guest_progress_hooks.cpp
    src/gpu/completion/guest_progress_hooks.h
    src/gpu/present/native_output_lease.cpp
    src/gpu/present/native_output_lease.h
    src/usb_camera_stubs.cpp
    src/main.cpp
    src/gpu/d3d12/native_d3d12_bindings.cpp
    src/gpu/d3d12/native_d3d12_bindings.h
    src/gpu/d3d12/native_d3d12_pipeline.cpp
    src/gpu/d3d12/native_d3d12_pipeline.h
    src/gpu/d3d12/native_buffer_desc.h
    src/gpu/d3d12/native_d3d12_buffer.cpp
    src/gpu/d3d12/native_d3d12_buffer.h
    src/gpu/d3d12/native_d3d12_texture.cpp
    src/gpu/d3d12/native_d3d12_texture.h
    src/gpu/d3d12/native_texture_desc.h
    src/gpu/d3d12/native_graphics_pipeline_desc.cpp
    src/gpu/d3d12/native_graphics_pipeline_desc.h
    src/gpu/d3d12/native_frame_texture_key.h
    src/gpu/d3d12/native_pipeline_hints.h
    src/gpu/d3d12/native_renderer_d3d12.cpp
    src/gpu/d3d12/native_render_frame.cpp
    src/gpu/d3d12/native_render_frame.h
    src/gpu/d3d12/native_renderer_d3d12.h
    src/gpu/d3d12/native_resource_pool.h
    src/gpu/d3d12/native_upload_buffer_d3d12.cpp
    src/gpu/d3d12/native_upload_buffer_d3d12.h
    src/gpu/d3d12/native_upload_pool.cpp
    src/gpu/d3d12/native_upload_pool.h
    src/gpu/d3d12/native_completion_source.cpp
    src/gpu/d3d12/native_completion_source.h
    src/gpu/d3d12/native_draw_replay.cpp
    src/gpu/d3d12/native_draw_replay.h
    src/gpu/d3d12/native_frame_replay.cpp
    src/gpu/d3d12/native_frame_replay.h
    src/gpu/d3d12/native_gpu_timeline.h
    src/gpu/d3d12/native_graphics_device.h
    src/gpu/d3d12/native_gameplay_draw.cpp
    src/gpu/d3d12/native_gameplay_draw.h
    src/gpu/d3d12/native_gameplay_shaders.cpp
    src/gpu/d3d12/native_gameplay_shaders.h
    src/gpu/d3d12/native_gameplay_frame.cpp
    src/gpu/d3d12/native_gameplay_frame.h
    src/gpu/d3d12/native_gameplay_render_frame.cpp
    src/gpu/d3d12/native_gameplay_clear.cpp
    src/gpu/d3d12/native_gameplay_render_frame.h
    src/gpu/d3d12/native_menu_panel.cpp
    src/gpu/d3d12/native_menu_panel.h
    src/gpu/d3d12/native_menu_draw.cpp
    src/gpu/d3d12/native_menu_draw.h
    src/gpu/d3d12/native_texture_upload.cpp
    src/gpu/d3d12/native_texture_upload.h
    src/gpu/native_texture_footprint.cpp
    src/gpu/native_texture_footprint.h
    src/gpu/guest_d3d/developer_hooks.h
    src/gpu/guest_d3d/guest_api_entries.inc
    src/gpu/guest_d3d/guest_api_hooks.cpp
    src/gpu/guest_d3d/leaf_setter_hooks.h
    src/gpu/guest_d3d/route_entries.inc
    src/gpu/guest_d3d/route_hooks.cpp
    src/gpu/guest_d3d/guest_render_capture.h
    src/gpu/guest_d3d/guest_resource_read.h
    src/gpu/guest_d3d/draw_hooks.cpp
    src/gpu/guest_d3d/guest_memory.cpp
    src/gpu/guest_d3d/guest_memory.h
    src/gpu/guest_d3d/guest_resolve_encoder.cpp
    src/gpu/guest_d3d/guest_resolve_encoder.h
    src/gpu/guest_d3d/clear_consume.cpp
    src/gpu/guest_d3d/clear_derive.cpp
    src/gpu/guest_d3d/gamma_observer.cpp
    src/gpu/guest_d3d/clear_consume.h
    src/gpu/guest_d3d/clear_derive.h
    src/gpu/guest_d3d/gamma_observer.h
    src/gpu/guest_d3d/completion_probe_hooks.cpp
    src/gpu/guest_d3d/resolve_consume.cpp
    src/gpu/guest_d3d/resolve_derive.cpp
    src/gpu/guest_d3d/resolve_consume.h
    src/gpu/guest_d3d/resolve_derive.h
    src/gpu/guest_d3d/set_predication_consume.cpp
    src/gpu/guest_d3d/set_predication_derive.cpp
    src/gpu/guest_d3d/set_predication_consume.h
    src/gpu/guest_d3d/set_predication_derive.h
    src/gpu/guest_d3d/stack_guard.h
    src/gpu/guest_d3d/indexed_buffer_consume.cpp
    src/gpu/guest_d3d/indexed_buffer_gate.cpp
    src/gpu/guest_d3d/lowerer_consume.cpp
    src/gpu/guest_d3d/lowerer_derive.cpp
    src/gpu/guest_d3d/user_pointer_consume.cpp
    src/gpu/guest_d3d/window_writer_consume.cpp
    src/gpu/guest_d3d/window_writer_derive.cpp
    src/gpu/guest_d3d/window_writer_hooks.cpp
    src/gpu/guest_d3d/drain_census.cpp
    src/gpu/guest_d3d/native_draw_dispatch.cpp
    src/gpu/guest_d3d/native_draw_hit.cpp
    src/gpu/guest_d3d/native_scene_lane.cpp
    src/gpu/guest_d3d/shadow_record.cpp
    src/gpu/guest_d3d/indexed_buffer_consume.h
    src/gpu/guest_d3d/indexed_buffer_gate.h
    src/gpu/guest_d3d/lowerer_consume.h
    src/gpu/guest_d3d/lowerer_derive.h
    src/gpu/guest_d3d/user_pointer_consume.h
    src/gpu/guest_d3d/window_writer_consume.h
    src/gpu/guest_d3d/window_writer_derive.h
    src/gpu/guest_d3d/drain_census.h
    src/gpu/guest_d3d/native_draw_dispatch.h
    src/gpu/guest_d3d/native_draw_hit.h
    src/gpu/guest_d3d/native_scene_lane.h
    src/gpu/guest_d3d/native_draw_profile.h
    src/gpu/guest_d3d/scene_lane_memo.h
    src/gpu/guest_d3d/scene_lane_prefetch.h
    src/gpu/guest_d3d/draw_run_tally.h
    src/gpu/guest_d3d/scene_input_epoch.h
    src/gpu/guest_d3d/hit_constant_delta.h
    src/gpu/guest_d3d/shadow_record.h
    src/gpu/guest_d3d/native_draw_hook.h
    src/gpu/guest_d3d/native_frame_assembler.cpp
    src/gpu/guest_d3d/native_frame_assembler.h
    src/gpu/guest_d3d/present_hook.cpp
    src/gpu/guest_d3d/guest_resource_observers.h
    src/gpu/guest_d3d/resolve_surface_hooks.cpp
    src/gpu/guest_d3d/resolve_surface_hooks.h
    src/gpu/guest_d3d/resolve_surface_registry.h
    src/gpu/guest_d3d/resource_mirror_hooks.cpp
    src/gpu/guest_d3d/resource_mirror_hooks.h
    src/gpu/guest_d3d/owned_state_guest.cpp
    src/gpu/guest_d3d/owned_state_hooks.h
    src/gpu/guest_d3d/resource_mirror_registry.cpp
    src/gpu/guest_d3d/resource_mirror_registry.h
    src/gpu/guest_d3d/ring_stub_hooks.cpp
    src/gpu/guest_d3d/ring_stubs.cpp
    src/gpu/guest_d3d/ring_stubs.h
    src/gpu/guest_d3d/ring_words.h
    src/gpu/guest_d3d/solid_draw_adapter.cpp
    src/gpu/guest_d3d/solid_draw_adapter.h
    src/gpu/diagnostics/native_renderer_guest_state.cpp
    src/gpu/diagnostics/native_renderer_guest_state.h
    src/nation_select_text.cpp
    src/nation_select_text_hooks.cpp
    src/nation_select_text_registry.h
    src/gfx_movie_rows.cpp
    src/place_badges.cpp
    src/main_menu_logo_asset.cpp
    src/main_menu_logo_hooks.cpp
    src/map_packs.cpp
    src/map_packs_hooks.cpp
    src/retail_dlc.cpp
    src/retail_dlc_register.cpp
    src/gpu/native_executor.cpp
    src/gpu/native_executor.h
    src/gpu/native_shader_format.h
    src/gpu/native_shader_pack_pins.h
    src/gpu/native_vulkan_parts.h
    src/gpu/renderer_backend.cpp
    src/gpu/renderer_backend.h
    src/unique_era_abilities.cpp
    src/unique_era_abilities_hooks.cpp
    src/unique_era_abilities_registry.h
    src/unique_unit_rules.cpp
    src/unique_unit_rules_hooks.cpp
    src/unique_unit_rules_registry.h
    src/unit_movement_rules.cpp
    src/unit_movement_rules_hooks.cpp
    src/unit_movement_rules_registry.h
    src/unit_production_cost_rules.cpp
    src/unit_production_cost_rules_hooks.cpp
    src/unit_production_cost_rules_registry.h
    src/unit_combat_rules.cpp
    src/unit_combat_rules_hooks.cpp
    src/unit_combat_rules_registry.h
    src/unit_effect_rules.cpp
    src/unit_effect_rules_hooks.cpp
    src/unit_effect_rules_registry.h
    src/unit_body_names.cpp
    src/unit_body_names.h
    src/unit_body_names_hooks.cpp
    src/crossbow_archer_unit.cpp
    src/crossbow_archer_unit.h
    src/crossbow_archer_unit_hooks.cpp
    src/terrain_yield_rules.cpp
    src/terrain_yield_rules_hooks.cpp
    src/terrain_yield_rules_registry.h
    src/rules_bundle.cpp
    src/rules_bundle.h
    src/mod_script_rules.cpp
    src/mod_script_rules.h
    src/building_effect_rules_hooks.cpp
    src/building_effect_rules_registry.h
    src/building_wonder_effect_rules.cpp
    src/wonder_effect_rules_hooks.cpp
    src/wonder_effect_rules_registry.h
    src/discord_invites.cpp
    src/discord_invites.h
    src/discord_presence.cpp
    src/discord_presence.h
    src/discord_presence_text.cpp
    src/discord_presence_text.h
    src/rush_cost.cpp
    src/rush_cost.h
    src/unit_sale_value.cpp
    src/unit_sale_value.h
    src/unit_sale_hooks.cpp
    src/gameplay_fixes.cpp
    src/gameplay_fixes.h
    src/gameplay_fixes_hooks.cpp
    src/spy_mission_ai.cpp
    src/spy_mission_ai.h
    src/spy_mission_ai_hooks.cpp
    src/button_icons.cpp
    src/button_icons.h
    src/button_icons_hooks.cpp
    src/keybind_defaults.cpp
    src/keybind_defaults.h
    src/keyboard_icons.cpp
    src/keyboard_icons.h
    src/intro_movie.h
    src/intro_movie_hooks.cpp
    src/legal_screen.h
    src/legal_screen_hooks.cpp
    src/support_log.cpp
    src/support_log.h
    src/version_label.h
    src/version_label_hooks.cpp
    src/online_host.cpp
    src/online_host.h
    src/online_host_status.cpp
    src/online_host_status.h
    src/pause_menu.cpp
    src/pause_menu.h
    src/pause_menu_hooks.cpp
    src/title_text.cpp
    src/title_text.h
    src/native_settings.cpp
    src/native_settings.h
    src/native_settings_host.cpp
    src/main_menu_options.cpp
    src/main_menu_options.h
    src/main_menu_options_hooks.cpp
    src/options_modal.cpp
    src/options_modal.h
    src/options_modal_guest.h
    src/options_modal_hooks.cpp
    src/options_glyphs.cpp
    src/options_glyphs.h
    src/keybind_capture.cpp
    src/keybind_capture.h
    src/options_skin.cpp
    src/options_skin.h
    src/tab_bar_layout.cpp
    src/tab_bar_layout.h
    src/text_entry.cpp
    src/text_entry.h
    src/options_page.cpp
    src/options_page.h
    src/page_set.h
    src/achievements_list.cpp
    src/achievements_list.h
    src/achievement_icons.cpp
    src/achievement_icons.h
    src/maps_tab.cpp
    src/content_tab.h
    src/maps_tab.h
    src/mods_sections.h
    src/assets_list.cpp
    src/assets_list.h
    src/mods_list.cpp
    src/mods_list.h
    src/retail_audio.cpp
    src/retail_audio.h
    src/retail_audio_hooks.cpp
    src/overlay_palette.h
    src/overlay_settings.cpp
    src/overlay_settings.h
    src/overlay_skin.cpp
    src/retail_ui_art.cpp
    src/retail_ui_art.h
    src/system_link_trace.cpp
    src/system_link_trace.h
    src/system_link_trace_hooks.cpp
    src/resync_catch_up_hooks.cpp
    src/resync_record.cpp
    src/resync_record.h
    src/resync_record_hooks.cpp
    src/turn_order_trace_hooks.cpp
    src/network_admission.cpp
    src/network_admission.h
    src/network_admission_hooks.cpp
    src/network_admission_hooks.h
    src/join_refusal_hooks.cpp
    src/join_refusal_hooks.h
    src/human_limit.h
    src/human_limit_hooks.cpp
    src/human_limit_hooks.h
    src/host_left_hooks.cpp
    src/lobby_content_watch.cpp
    src/lobby_content_watch.h
    src/host_mod_match.cpp
    src/host_mod_match.h
    src/research_prompt.h
    src/research_prompt_hooks.cpp
    src/advisor_popups.h
    src/advisor_popup_hooks.cpp
    src/barbarian_messages.h
    src/barbarian_message_hooks.cpp
    src/ai_civilizations.h
    src/ai_civilizations_hooks.cpp
    src/always_at_war_hooks.cpp
    src/always_at_war_hooks.h
    src/apollo_discovery.h
    src/apollo_discovery_hooks.cpp
    src/apollo_discovery_hooks.h
    src/backfill_government.h
    src/backfill_government_hooks.cpp
    src/backfill_government_hooks.h
    src/silent_player.h
    src/silent_player_hooks.cpp
    src/ai_civilization_setup.h
    src/ai_civilization_setup.cpp
    src/ai_economy_settings.h
    src/ai_economy_settings.cpp
    src/ai_economy_hooks.cpp
    src/custom_achievements.h
    src/custom_achievements.cpp
    src/custom_achievement_hooks.cpp
    src/custom_achievement_event_hooks.cpp
    src/custom_achievement_event_hooks.h
    src/custom_achievement_movement_hooks.cpp
    src/custom_achievement_combat_hooks.cpp
    src/custom_achievement_combat_hooks.h
    src/network_pause.h
    src/network_pause_hooks.cpp
    src/resync_guard_hooks.cpp
    src/host_settings.cpp
    src/host_settings.h
    src/gameplay_session_settings.cpp
    src/gameplay_session_settings.h
    src/unit_catalog_api.cpp
    src/unit_catalog_api.h
)

# The guest D3D draw families and their readers, built once for the title and
# the adapter tests. Their assembler, converter and texture dependencies come
# from the linking target.
add_library(rerevved_guest_d3d_adapters STATIC
    src/gpu/guest_d3d/label_draw_inputs.cpp
    src/gpu/guest_d3d/label_draw_inputs.h
    src/gpu/guest_d3d/owned_state.cpp
    src/gpu/guest_d3d/owned_state.h
    src/gpu/guest_d3d/label_draw_adapter.cpp
    src/gpu/guest_d3d/label_draw_adapter.h
    src/gpu/guest_d3d/gfx_draw_inputs.cpp
    src/gpu/guest_d3d/gfx_draw_inputs.h
    src/gpu/guest_d3d/gfx_draw_adapter.cpp
    src/gpu/guest_d3d/gfx_draw_adapter.h
    src/gpu/guest_d3d/indexed_buffer_draw_inputs.cpp
    src/gpu/guest_d3d/indexed_buffer_draw_inputs.h
    src/gpu/guest_d3d/leader_draw_adapter.cpp
    src/gpu/guest_d3d/leader_draw_adapter.h
    src/gpu/guest_d3d/leader_geometry_store.cpp
    src/gpu/guest_d3d/leader_geometry_store.h
    src/gpu/guest_d3d/scene_mesh_draw_adapter.cpp
    src/gpu/guest_d3d/scene_mesh_draw_adapter.h
    src/gpu/guest_d3d/shader_resource_literals.cpp
    src/gpu/guest_d3d/shader_resource_literals.h
    src/gpu/guest_d3d/movie_draw_inputs.cpp
    src/gpu/guest_d3d/movie_draw_inputs.h
    src/gpu/guest_d3d/movie_draw_adapter.cpp
    src/gpu/guest_d3d/movie_draw_adapter.h
    src/gpu/guest_d3d/scene_draw_adapter.cpp
    src/gpu/guest_d3d/scene_draw_adapter.h
    src/gpu/guest_d3d/scene_draw_coverage.cpp
    src/gpu/guest_d3d/scene_draw_coverage.h
    src/gpu/guest_d3d/native_draw_families.cpp
    src/gpu/guest_d3d/native_draw_families.h
    src/gpu/guest_d3d/ui_draw_fast.cpp
    src/gpu/guest_d3d/ui_draw_fast.h
    src/gpu/guest_d3d/native_draw_shader_words.cpp
    src/gpu/guest_d3d/native_draw_shader_words.h
    src/gpu/guest_d3d/vertex_fetch_replay.cpp
    src/gpu/guest_d3d/vertex_fetch_replay.h
)
# The vertex shader code probe and watch observe consumed dirty vertex fetch
# draws; only a developer build links them.
if(REREVVED_DEVELOPER)
    target_sources(rerevved_guest_d3d_adapters PRIVATE
        src/gpu/guest_d3d/frame_capture.cpp
        src/gpu/guest_d3d/frame_capture.h
        src/gpu/guest_d3d/frame_capture_format.h
        src/gpu/guest_d3d/frame_replay.cpp
        src/gpu/guest_d3d/frame_replay.h
        src/gpu/guest_d3d/vs_code_probe.cpp
        src/gpu/guest_d3d/vs_code_probe.h
        src/gpu/guest_d3d/vs_code_watch.cpp
        src/gpu/guest_d3d/vs_code_watch.h
    )
endif()
target_include_directories(rerevved_guest_d3d_adapters PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(rerevved_guest_d3d_adapters PRIVATE rex::runtime)
rexglue_apply_target_settings(rerevved_guest_d3d_adapters)

if(WIN32)
    set(REREVVED_RC_ICON "${CMAKE_CURRENT_SOURCE_DIR}/res/rerevved.ico")
    configure_file(res/rerevved.rc.in
        "${CMAKE_CURRENT_BINARY_DIR}/rerevved.rc" @ONLY)
    list(APPEND REREVVED_SOURCES "${CMAKE_CURRENT_BINARY_DIR}/rerevved.rc")
    list(APPEND REREVVED_SOURCES
        src/gpu/present/native_app_session.cpp
        tools/presentation_fixture.cpp
        src/gpu/present/native_presentation.cpp
        src/gpu/present/native_immediate_drawer.cpp
        src/gpu/present/native_presentation.h
        src/gpu/present/native_present_output.h
        src/gpu/present/plume_host.cpp
        src/gpu/present/plume_host.h
        src/gpu/present/vulkan_pipeline_cache.cpp
        src/gpu/present/vulkan_pipeline_cache.h
        src/gpu/plume/native_pipeline_precache.cpp
        src/gpu/plume/native_pipeline_precache.h
        src/gpu/plume/native_plume_copy_recorder.h
        src/gpu/plume/native_plume_executor.cpp
        src/gpu/plume/native_plume_executor.h
        src/gpu/plume/native_plume_executor_internal.h
        src/gpu/plume/native_plume_frame_resources.cpp
        src/gpu/plume/native_plume_frame_resources.h
        src/gpu/plume/native_plume_helpers.cpp
        src/gpu/plume/native_plume_helpers.h
        src/gpu/plume/native_plume_objects.cpp
        src/gpu/plume/native_plume_objects.h
        src/gpu/plume/native_plume_admission.h
        src/gpu/plume/native_plume_producer.cpp
        src/gpu/plume/native_plume_producer.h
        src/gpu/plume/native_plume_release_queue.h
        src/gpu/plume/native_plume_recorder.cpp
        src/gpu/plume/native_plume_recorder.h
        src/gpu/plume/native_plume_resolve.cpp
        src/gpu/plume/native_plume_timeline.cpp
        src/gpu/plume/native_plume_timeline.h
    )
endif()

list(APPEND REREVVED_SOURCES
    src/raging_barbarians_settings.cpp
    src/raging_barbarians_settings.h
    src/raging_barbarians_hooks.cpp
    src/raging_barbarians_hooks.h
    src/civilization_bonus_rules.cpp
    src/civilization_bonus_rules.h
    src/custom_civilization_definition.cpp
    src/custom_civilization_definition.h
    src/custom_civilization_figure.cpp
    src/custom_civilization_figure.h
    src/custom_civilization_figure_hooks.cpp
    src/custom_civilization_lobby.cpp
    src/custom_civilization_lobby.h
    src/custom_civilization_lobby_hooks.cpp
    src/custom_civilization_probe.cpp
    src/custom_civilization_probe.h
    src/custom_civilization_probe_bonuses.cpp
    src/custom_civilization_probe_music.cpp
    src/custom_civilization_probe_names.cpp
    src/custom_civilization_probe_select.cpp
    src/capital_grace.cpp
    src/capital_grace.h
    src/capital_grace_hooks.cpp
    src/capital_grace_hooks.h
    src/capital_grace_special.cpp
    src/capital_grace_nuclear.cpp
    src/capital_grace_special.h
    src/capital_grace_nuclear.h
    src/occ_settings.cpp
    src/occ_settings.h
    src/occ_hooks.cpp
    src/occ_hooks.h
    src/guest_unit_creator.cpp
    src/guest_unit_creator.h
    src/city_founding_unit_rules.cpp
    src/city_founding_unit_rules.h
    src/city_founding_unit_hooks.cpp
    src/city_founding_unit_hooks.h
    src/naval_city_attack_rules.cpp
    src/naval_city_attack_rules.h
    src/naval_city_attack_hooks.cpp
    src/shore_ship_attack_rules.cpp
    src/shore_ship_attack_rules.h
    src/unit_stealth_rules.cpp
    src/unit_stealth_rules.h
    src/unit_stealth_hooks.cpp
    src/naval_air_rank_rules.cpp
    src/naval_air_rank_rules.h
    src/naval_air_rank_hooks.cpp
    src/naval_air_upgrade_rules.cpp
    src/naval_air_upgrade_rules.h
    src/naval_air_upgrade_hooks.cpp
    src/building_veteran_rules.cpp
    src/building_veteran_rules.h
    src/building_veteran_hooks.cpp
    src/game_language.cpp
    src/game_language.h
    src/gotw_practice.cpp
    src/gotw_practice.h
    src/gotw_settings.cpp
    src/gotw_settings.h
    src/gotw_hooks.cpp
    src/gotw_hooks.h
    src/save_sidecar.h
    src/save_sidecar.cpp
    src/save_sidecar_hooks.cpp
    src/save_slots.h
    src/save_slots.cpp
    src/save_slot_hooks.cpp
    src/resource_settings.h
    src/resource_settings.cpp
    src/start_resources.h
    src/start_resources.cpp
    src/start_resources_runtime.h
    src/resource_identity_overrides.h
    src/resource_identity_overrides.cpp
    src/resource_identity_hooks.cpp
    src/start_resources_runtime.cpp
)

# Developer recorders: scene resource, payload and target capture, route and
# effect traces, shader harvest, Xenos frame reference, the guest API census and
# the completion, original residue, tiling and vertex shader readback probes,
# and the default-off tiling restore and video import replacements. The
# shipping binary links none of them.
if(REREVVED_DEVELOPER)
    list(APPEND REREVVED_SOURCES
        src/gpu/guest_d3d/completion_probe.cpp
        src/gpu/guest_d3d/completion_probe.h
        src/gpu/guest_d3d/original_census.cpp
        src/gpu/guest_d3d/original_census.h
        src/gpu/guest_d3d/original_residue_probe.cpp
        src/gpu/guest_d3d/original_residue_probe.h
        src/gpu/guest_d3d/tiling_dependency_hooks.cpp
        src/gpu/guest_d3d/tiling_probe.cpp
        src/gpu/guest_d3d/tiling_probe.h
        src/gpu/guest_d3d/tiling_restore_consume.cpp
        src/gpu/guest_d3d/tiling_restore_consume.h
        src/gpu/guest_d3d/video_display_mode_stub.cpp
        src/gpu/guest_d3d/video_display_mode_stub.h
        src/gpu/guest_d3d/video_import_stub_table.cpp
        src/gpu/guest_d3d/video_import_stub_table.h
        src/gpu/guest_d3d/video_scaler_stub.cpp
        src/gpu/guest_d3d/video_scaler_stub.h
        src/gpu/guest_d3d/vs_readback_probe.cpp
        src/gpu/guest_d3d/vs_readback_probe.h
        src/gpu/guest_d3d/vs_readback_probe_hooks.cpp
        src/gpu/diagnostics/draw_capture_frame_inputs.cpp
        src/gpu/diagnostics/draw_capture_frame_inputs.h
        src/gpu/guest_d3d/draw_effect_probe.cpp
        src/gpu/guest_d3d/draw_effect_probe.h
        src/gpu/present/native_cadence_trace.cpp
        src/gpu/present/native_cadence_trace.h
        src/gpu/diagnostics/label_draw_capture.cpp
        src/gpu/diagnostics/label_draw_capture.h
        src/gpu/diagnostics/route_effect_trace.cpp
        src/gpu/diagnostics/route_effect_trace.h
        src/gpu/diagnostics/route_trace.cpp
        src/gpu/diagnostics/route_trace.h
        src/gpu/diagnostics/route_trace_calls.inc
        src/gpu/diagnostics/scene_payload_store.cpp
        src/gpu/diagnostics/scene_payload_store.h
        src/gpu/diagnostics/scene_resource_capture.cpp
        src/gpu/diagnostics/scene_resource_capture.h
        src/gpu/diagnostics/scene_resource_decode.cpp
        src/gpu/diagnostics/scene_target_readback.cpp
        src/gpu/diagnostics/scene_target_readback.h
        src/gpu/diagnostics/shader_harvest.cpp
        src/gpu/diagnostics/shader_harvest.h
        src/gpu/diagnostics/shader_harvest_hook.h
        src/gpu/diagnostics/swap_record.cpp
        src/gpu/diagnostics/swap_record.h
        src/gpu/diagnostics/thread_cpu_report.cpp
        src/gpu/diagnostics/thread_cpu_report.h
        $<$<BOOL:${WIN32}>:src/gpu/diagnostics/thread_pc_sampler.cpp>
        $<$<BOOL:${WIN32}>:src/gpu/diagnostics/thread_pc_sampler.h>
        src/gpu/diagnostics/xenos_frame_reference.cpp
        src/gpu/diagnostics/xenos_frame_reference.h
        src/gpu/guest_d3d/guest_api_census.cpp
        src/gpu/guest_d3d/guest_api_census.h
    )
endif()

if(WIN32)
    add_executable(rerevved WIN32 ${REREVVED_SOURCES})
else()
    add_executable(rerevved ${REREVVED_SOURCES})
endif()

target_link_libraries(rerevved PRIVATE rerevved_guest_d3d_adapters)

if(WIN32)
    target_link_libraries(rerevved PRIVATE d3d12 dxgi dxguid d3dcompiler winmm)
    target_link_libraries(rerevved PRIVATE plume)
    add_dependencies(rerevved rerevved_present_shaders)
    add_dependencies(rerevved rerevved_plume_helper_shaders)
    target_link_libraries(rerevved PRIVATE rerevved_spirv_shader_parts)
    if(REREVVED_DEVELOPER)
        # Names native_swap_pc_samples offsets offline; this preset writes no PDB.
        target_link_options(rerevved PRIVATE "-Wl,/MAP:$<TARGET_FILE_DIR:rerevved>/rerevved.map")
        # The executable's hash beside the map, to match it to a run's identity.
        add_custom_command(TARGET rerevved POST_BUILD
            COMMAND ${CMAKE_COMMAND} "-DEXE=$<TARGET_FILE:rerevved>" "-DMAP=$<TARGET_FILE_DIR:rerevved>/rerevved.map"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/map_identity.cmake"
            COMMENT "Recording the executable hash beside rerevved.map"
            VERBATIM)
    endif()
endif()

if(WIN32)
    # The replay sources the tool, the pixel fixtures and the adapter tests all
    # compile with one command, built once as objects. Targets that need other
    # include directories or options list these sources themselves.
    set(REREVVED_NATIVE_FIXTURE_SOURCES
        src/gpu/d3d12/native_gameplay_frame.cpp
        src/gpu/d3d12/native_gameplay_draw.cpp
        src/gpu/d3d12/native_gameplay_shaders.cpp
        src/gpu/d3d12/native_gameplay_render_frame.cpp
        src/gpu/d3d12/native_gameplay_clear.cpp
        src/gpu/d3d12/native_menu_draw.cpp
        src/gpu/guest_d3d/solid_draw_adapter.cpp
        src/gpu/d3d12/native_menu_panel.cpp
        src/gpu/guest_d3d/solid_draw_samples.cpp
        src/gpu/d3d12/native_d3d12_bindings.cpp
        src/gpu/d3d12/native_d3d12_bindings.h
        src/gpu/d3d12/native_d3d12_pipeline.cpp
        src/gpu/d3d12/native_d3d12_pipeline.h
        src/gpu/d3d12/native_buffer_desc.h
        src/gpu/d3d12/native_d3d12_buffer.cpp
        src/gpu/d3d12/native_d3d12_buffer.h
        src/gpu/d3d12/native_d3d12_texture.cpp
        src/gpu/d3d12/native_d3d12_texture.h
        src/gpu/d3d12/native_texture_desc.h
        src/gpu/d3d12/native_graphics_pipeline_desc.cpp
        src/gpu/d3d12/native_graphics_pipeline_desc.h
        src/gpu/d3d12/native_frame_texture_key.h
        src/gpu/d3d12/native_pipeline_hints.h
        src/gpu/d3d12/native_renderer_d3d12.cpp
        src/gpu/d3d12/native_render_frame.cpp
        src/gpu/d3d12/native_render_frame.h
        src/gpu/d3d12/native_renderer_d3d12.h
        src/gpu/d3d12/native_resource_pool.h
        src/gpu/d3d12/native_upload_buffer_d3d12.cpp
        src/gpu/d3d12/native_upload_buffer_d3d12.h
        src/gpu/d3d12/native_upload_pool.cpp
        src/gpu/d3d12/native_upload_pool.h
        src/gpu/d3d12/native_draw_replay.cpp
        src/gpu/d3d12/native_draw_replay.h
        src/gpu/d3d12/native_frame_replay.cpp
        src/gpu/d3d12/native_frame_replay.h
        src/gpu/d3d12/native_gpu_timeline.h
        src/gpu/d3d12/native_graphics_device.h
        src/gpu/d3d12/native_texture_upload.cpp
        src/gpu/d3d12/native_texture_upload.h
        src/gpu/native_texture_footprint.cpp
        src/gpu/native_texture_footprint.h
        src/gpu/diagnostics/native_renderer_guest_state.cpp
        src/gpu/diagnostics/native_renderer_guest_state.h
        src/gpu/present/native_output_lease.cpp
        src/gpu/present/native_output_lease.h
    )
    add_library(rerevved_native_fixture_core OBJECT ${REREVVED_NATIVE_FIXTURE_SOURCES})
    target_include_directories(rerevved_native_fixture_core PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(rerevved_native_fixture_core PRIVATE
        rex::runtime
        d3d12
        dxgi
        dxguid
        d3dcompiler
        plume
    )
    # PUBLIC: the targets that link the fixture core compile its sources' flags in step.
    target_link_libraries(rerevved_native_fixture_core PUBLIC rerevved_spirv_shader_parts)
    rexglue_apply_target_settings(rerevved_native_fixture_core)

    # The replay tools are developer-only; the fixture core above stays because
    # the adapter tests link it.
    if(REREVVED_DEVELOPER)
        add_executable(native_draw_replay
            tools/main.cpp
        )
        target_include_directories(native_draw_replay PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/src
        )
        target_link_libraries(native_draw_replay PRIVATE
            rerevved_native_fixture_core
            rex::runtime
            d3d12
            dxgi
            dxguid
            d3dcompiler
        )
        rexglue_apply_target_settings(native_draw_replay)
        add_custom_command(TARGET native_draw_replay POST_BUILD
            COMMAND "$<$<BOOL:$<TARGET_RUNTIME_DLLS:native_draw_replay>>:${CMAKE_COMMAND};-E;copy_if_different;$<TARGET_RUNTIME_DLLS:native_draw_replay>;$<TARGET_FILE_DIR:native_draw_replay>>"
            COMMAND_EXPAND_LISTS
            VERBATIM
        )
    endif()
endif()

target_include_directories(rerevved PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/api
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_BINARY_DIR}/generated
    ${CMAKE_CURRENT_SOURCE_DIR}/generated/default
)
target_compile_definitions(rerevved PRIVATE
    GAMEPLAY_API_EXPORTS
    NATION_SELECT_TEXT_API_EXPORTS
    ERA_ABILITIES_API_EXPORTS
    UNIQUE_UNIT_RULES_API_EXPORTS
    UNIT_MOVEMENT_RULES_API_EXPORTS
    UNIT_PRODUCTION_COST_RULES_API_EXPORTS
    UNIT_COMBAT_RULES_API_EXPORTS
    UNIT_EFFECT_RULES_API_EXPORTS
    TERRAIN_YIELD_RULES_API_EXPORTS
    BUILDING_EFFECT_RULES_API_EXPORTS
    WONDER_EFFECT_RULES_API_EXPORTS
    UNIT_CATALOG_API_EXPORTS
    REREVVED_VERSION="${PROJECT_VERSION}"
)
if(APPLE)
    target_link_options(rerevved PRIVATE -Wl,-export_dynamic -Wl,-headerpad_max_install_names)
elseif(UNIX)
    target_link_options(rerevved PRIVATE -Wl,--export-dynamic)
endif()
# Asset-free builds compile the standalone tests without codegen input; the
# title executable needs generated guest code, so it leaves the build.
option(REREVVED_TESTS_ONLY "Build only the standalone tests, without codegen" OFF)
if(REREVVED_TESTS_ONLY)
    set_target_properties(rerevved PROPERTIES EXCLUDE_FROM_ALL ON)
else()
    rexglue_setup_recompiled_target(rerevved
        MANIFEST rerevved_manifest.toml
        OUTPUT_DIR generated/default
        GPU_PLUGINS xenos)
endif()

set(REREVVED_BUNDLED_ASSET_ROOT
    "${CMAKE_CURRENT_SOURCE_DIR}/assets/asset-overrides")
add_custom_command(TARGET rerevved POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
        "$<TARGET_FILE_DIR:rerevved>/asset-overrides"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${REREVVED_BUNDLED_ASSET_ROOT}/default_asset_order.txt"
        "$<TARGET_FILE_DIR:rerevved>/asset-overrides/default_asset_order.txt"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${REREVVED_BUNDLED_ASSET_ROOT}/rerevved-logo"
        "$<TARGET_FILE_DIR:rerevved>/asset-overrides/rerevved-logo"
    COMMENT "Staging bundled asset overrides"
    VERBATIM)
add_custom_command(TARGET rerevved POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/button-icons/xelu-light"
        "$<TARGET_FILE_DIR:rerevved>/button-icons/xelu-light"
    COMMENT "Staging keyboard button icons"
    VERBATIM)
add_custom_command(TARGET rerevved POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/sdl-gamecontrollerdb/gamecontrollerdb.txt"
        "$<TARGET_FILE_DIR:rerevved>/gamecontrollerdb.txt"
    COMMENT "Staging SDL controller mappings"
    VERBATIM)
if(WIN32)
    # Xenos works without the translated pack. Native validates it at startup.
    set(REREVVED_NATIVE_SHADER_PACK "" CACHE PATH "Translated native shaders staged beside the executable")
    set(_rerevved_shader_pack "${REREVVED_NATIVE_SHADER_PACK}")
    if(_rerevved_shader_pack AND NOT EXISTS "${_rerevved_shader_pack}/pack.toml")
        message(FATAL_ERROR "REREVVED_NATIVE_SHADER_PACK has no pack.toml: ${_rerevved_shader_pack}")
    endif()
    foreach(_rerevved_assets ../rerevved-private-assets ../../rerevved-private-assets)
        cmake_path(ABSOLUTE_PATH _rerevved_assets BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
        if(NOT _rerevved_shader_pack AND EXISTS "${_rerevved_assets}/native-shaders/pack/pack.toml")
            set(_rerevved_shader_pack "${_rerevved_assets}/native-shaders/pack")
        endif()
    endforeach()
    if(_rerevved_shader_pack)
        cmake_path(ABSOLUTE_PATH _rerevved_shader_pack
            BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
        if(REREVVED_DEVELOPER)
            add_custom_target(rerevved_native_shaders
                COMMAND ${CMAKE_COMMAND} -E copy_directory
                    "${_rerevved_shader_pack}" "$<TARGET_FILE_DIR:rerevved>/native-shaders"
                COMMENT "Staging native shaders for developer tools"
                VERBATIM)
        else()
            add_custom_target(rerevved_native_shaders
                COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/stage_native_shaders.py"
                    "${_rerevved_shader_pack}"
                    "$<TARGET_FILE_DIR:rerevved>/native-shaders"
                    --allow-existing
                DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/scripts/stage_native_shaders.py"
                COMMENT "Staging translated native shaders"
                VERBATIM)
        endif()
        add_dependencies(rerevved rerevved_native_shaders)
    else()
        message(WARNING "No native shader pack found; renderer=native will refuse to start. Set REREVVED_NATIVE_SHADER_PACK.")
    endif()
endif()
set(REREVVED_NATIVE_PRESENT_CATALOG "" CACHE PATH "Admitted native presentation shader catalog")
include(CTest)
if(BUILD_TESTING)
    # Catch2 v3 builds the unified native test executable. Only its library
    # target is wanted: no install rules, docs, extras or its own tests.
    set(CATCH_INSTALL_DOCS OFF CACHE BOOL "Install Catch2 documentation" FORCE)
    set(CATCH_INSTALL_EXTRAS OFF CACHE BOOL "Install Catch2 extras" FORCE)
    set(CATCH_DEVELOPMENT_BUILD OFF CACHE BOOL "Build Catch2 tests and warnings" FORCE)
    add_subdirectory(thirdparty/catch2 EXCLUDE_FROM_ALL)
    # The title's own copy, not a module path an SDK or other project added.
    include("${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/catch2/extras/Catch.cmake")

    # include() rather than add_subdirectory(): the test targets and their
    # registrations keep this directory's scope.
    include(tests/rerevved_tests.cmake)
    include(tests/gpu/render_tests.cmake)
    include(tests/gpu/hook_tests.cmake)
endif()

# Shipping bridges for the VdInitializeScalerCommandBuffer and VdSetDisplayMode
# import hooks; the stubs and their observations are developer-only.
target_sources(rerevved PRIVATE
    src/gpu/guest_d3d/video_scaler_hooks.cpp
    src/gpu/guest_d3d/video_display_mode_hooks.cpp)

# Preflight-then-commit decision of the VdSwap call-site replacement.
target_sources(rerevved PRIVATE
    src/gpu/guest_d3d/present_swap.cpp
    src/gpu/guest_d3d/present_swap.h)

# Shipping bridge for the VdIsHSIOTrainingSucceeded and VdRetrainEDRAMWorker
# import hooks; the stub table and its observations are developer-only.
target_sources(rerevved PRIVATE
    src/gpu/guest_d3d/video_import_stub_hooks.cpp)

# Windowless guest shader generator harness. It reuses the title's sources so
# every guest hook resolves as in the title; built only when named explicitly.
if(WIN32 AND REREVVED_DEVELOPER AND NOT REREVVED_TESTS_ONLY AND TARGET rerevved_recomp)
    get_target_property(_harness_sources rerevved SOURCES)
    list(REMOVE_ITEM _harness_sources
        src/main.cpp
        "${REXGLUE_SHARE_DIR}/windowed_app_main_sdl.cpp"
        "${REXGLUE_SHARE_DIR}/rex_app.cpp"
        "${CMAKE_CURRENT_BINARY_DIR}/rerevved.rc")
    add_executable(rerevved_guest_shader_harness EXCLUDE_FROM_ALL ${_harness_sources} tools/guest_shader_harness.cpp src/gpu/offline/guest_shader_generator.cpp)
    set_target_properties(rerevved_guest_shader_harness PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/guest_shader_harness")
    target_include_directories(rerevved_guest_shader_harness PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/api
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_BINARY_DIR}/generated
        ${CMAKE_CURRENT_SOURCE_DIR}/generated/default)
    target_compile_definitions(rerevved_guest_shader_harness PRIVATE
        GAMEPLAY_API_EXPORTS
        NATION_SELECT_TEXT_API_EXPORTS
        ERA_ABILITIES_API_EXPORTS
        UNIQUE_UNIT_RULES_API_EXPORTS
        UNIT_MOVEMENT_RULES_API_EXPORTS
        UNIT_PRODUCTION_COST_RULES_API_EXPORTS
        UNIT_COMBAT_RULES_API_EXPORTS
        UNIT_EFFECT_RULES_API_EXPORTS
        TERRAIN_YIELD_RULES_API_EXPORTS
        BUILDING_EFFECT_RULES_API_EXPORTS
        WONDER_EFFECT_RULES_API_EXPORTS
        UNIT_CATALOG_API_EXPORTS
        REREVVED_VERSION="${PROJECT_VERSION}")
    target_link_libraries(rerevved_guest_shader_harness PRIVATE
        rerevved_guest_d3d_adapters
        rerevved_recomp
        rex::runtime
        d3d12 dxgi dxguid d3dcompiler plume
        rerevved_spirv_shader_parts)
    add_dependencies(rerevved_guest_shader_harness rerevved_codegen rerevved_present_shaders rerevved_plume_helper_shaders)
    # The SDK helper re-adds its windowed entry point, which needs an app
    # creator the harness does not define.
    rexglue_configure_target(rerevved_guest_shader_harness GPU_PLUGINS xenos)
    get_target_property(_harness_all_sources rerevved_guest_shader_harness SOURCES)
    list(REMOVE_ITEM _harness_all_sources "${REXGLUE_SHARE_DIR}/windowed_app_main_sdl.cpp")
    set_property(TARGET rerevved_guest_shader_harness PROPERTY SOURCES ${_harness_all_sources})
    # No console window; the SDK reads the program path from wide startup state.
    target_link_options(rerevved_guest_shader_harness PRIVATE
        "-Wl,/SUBSYSTEM:WINDOWS" "-Wl,/ENTRY:wmainCRTStartup"
        "-Wl,/MAP:$<TARGET_FILE_DIR:rerevved_guest_shader_harness>/rerevved_guest_shader_harness.map")
endif()
