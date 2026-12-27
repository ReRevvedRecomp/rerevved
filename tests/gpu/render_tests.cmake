# The renderer, presentation, fixture and adapter test sources of rerevved_tests.
# Included from CMakeLists.txt after
# tests/rerevved_tests.cmake, in the same directory scope, so target_sources()
# on rerevved_tests applies. The cases are discovered there: each one was a
# CTest registration and keeps its name, and the [native_gpu], [run_serial] and
# [timeout-N] tags in the sources replace the lock and timeout properties.
# Fixture emitters and renderer proofs run as `rerevved_tests --helper <name>`.

if(BUILD_TESTING)
    # Sources that compile on every platform. The Windows fixture core object
    # library (CMakeLists.txt) already holds the replay, solid-draw and renderer
    # sources, so other platforms add those directly, plus the ticket Export that
    # the renderer source would define.
    target_sources(rerevved_tests PRIVATE
        tests/support/manual_cases.cpp
        tests/support/native_gameplay_fixture_inputs.cpp
        tests/support/native_gameplay_fixture_snapshot.cpp

        src/gpu/native_executor.cpp
        src/gpu/renderer_backend.cpp
        src/gpu/completion/completion_ledger.cpp
        src/gpu/guest_d3d/guest_resolve_encoder.cpp
        src/gpu/guest_d3d/drain_census.cpp
        src/gpu/guest_d3d/native_draw_dispatch.cpp
        src/gpu/guest_d3d/native_draw_hit.cpp
        src/gpu/guest_d3d/native_scene_lane.cpp
        src/gpu/guest_d3d/shadow_record.cpp
        src/gpu/guest_d3d/native_frame_assembler.cpp

        tests/gpu/label_draw_inputs_test.cpp
        tests/gpu/ledger_draw_run_lane_test.cpp
        tests/gpu/native_corpus_draw_test.cpp
        tests/gpu/native_corpus_pack_test.cpp
        tests/gpu/native_app_route_test.cpp
        tests/gpu/native_draw_replay_test.cpp
        tests/gpu/native_draw_shader_words_test.cpp
        tests/gpu/native_frame_assembler_test.cpp
        tests/gpu/native_frame_replay_test.cpp
        tests/gpu/native_gameplay_draw_test.cpp
        tests/gpu/native_gameplay_frame_test.cpp
        tests/gpu/native_gameplay_fixture_inputs_test.cpp
        tests/gpu/native_gameplay_render_frame_test.cpp
        tests/gpu/native_gameplay_shaders_test.cpp
        tests/gpu/native_menu_draw_test.cpp
        tests/gpu/native_menu_panel_test.cpp
        tests/gpu/native_presentation_test.cpp
        tests/gpu/native_texture_upload_test.cpp
        tests/gpu/native_executor_test.cpp
        tests/gpu/native_vulkan_parts_test.cpp
        tests/gpu/renderer_backend_test.cpp
        tests/gpu/shader_resource_literals_test.cpp
        tests/gpu/shadow_record_test.cpp
        tests/gpu/owned_state_test.cpp
        tests/gpu/solid_draw_adapter_test.cpp
        tests/gpu/solid_draw_samples_test.cpp
        tests/gpu/vertex_fetch_replay_test.cpp
    )
    if(REREVVED_DEVELOPER)
        target_sources(rerevved_tests PRIVATE
            src/gpu/guest_d3d/draw_effect_probe.cpp
            src/gpu/present/native_cadence_trace.cpp
            src/gpu/diagnostics/scene_resource_decode.cpp
            src/gpu/diagnostics/shader_harvest.cpp
            tests/gpu/native_cadence_trace_test.cpp
            tests/gpu/shader_harvest_test.cpp
        )
    endif()
    if(NOT WIN32)
        target_sources(rerevved_tests PRIVATE
            tests/support/native_render_frame_ticket_export.cpp
            src/gpu/present/native_output_lease.cpp
            src/gpu/d3d12/native_draw_replay.cpp
            src/gpu/d3d12/native_frame_replay.cpp
            src/gpu/d3d12/native_gameplay_clear.cpp
            src/gpu/d3d12/native_gameplay_draw.cpp
            src/gpu/d3d12/native_gameplay_frame.cpp
            src/gpu/d3d12/native_gameplay_render_frame.cpp
            src/gpu/d3d12/native_gameplay_shaders.cpp
            src/gpu/d3d12/native_menu_draw.cpp
            src/gpu/d3d12/native_menu_panel.cpp
            src/gpu/d3d12/native_render_frame.cpp
            src/gpu/d3d12/native_texture_upload.cpp
            src/gpu/native_texture_footprint.cpp
            src/gpu/guest_d3d/solid_draw_adapter.cpp
            src/gpu/guest_d3d/solid_draw_samples.cpp
        )
    endif()

    target_include_directories(rerevved_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tools
    )
    target_link_libraries(rerevved_tests PRIVATE rerevved_guest_d3d_adapters)

    # Fixture builders of the Prepared families, compiled for the smoke cases below.
    set(REREVVED_PREPARED_FIXTURE_SOURCES
        tests/gpu/native_pixel_lod_fixture.cpp
        tests/gpu/native_prepared_bc1_fixture.cpp
        tests/gpu/native_prepared_cube_matrix_fixture.cpp
        tests/gpu/native_prepared_float_matrix_fixture.cpp
    )

    if(WIN32)
        target_sources(rerevved_tests PRIVATE
            ${REREVVED_PREPARED_FIXTURE_SOURCES}
            src/gpu/present/native_immediate_drawer.cpp
            src/gpu/present/native_presentation.cpp
            src/gpu/present/plume_host.cpp
            src/gpu/present/vulkan_pipeline_cache.cpp
            src/gpu/plume/native_pipeline_precache.cpp
            src/gpu/plume/native_plume_executor.cpp
            src/gpu/plume/native_plume_frame_resources.cpp
            src/gpu/plume/native_plume_helpers.cpp
            src/gpu/plume/native_plume_objects.cpp
            src/gpu/plume/native_plume_producer.cpp
            src/gpu/plume/native_plume_recorder.cpp
            src/gpu/plume/native_plume_resolve.cpp
            src/gpu/plume/native_plume_timeline.cpp
            src/gpu/offline/guest_shader_generator.cpp

            tests/gpu/corpus_families_test.cpp
            tests/gpu/corpus_leader_movie_test.cpp
            tests/gpu/corpus_mesh_menu_test.cpp
            tests/gpu/frame_replay_bench_test.cpp
            tests/gpu/hit_admit_bench_test.cpp
            tests/gpu/scene_lane_serve_bench_test.cpp
            tests/gpu/gfx_draw_adapter_test.cpp
            tests/gpu/guest_shader_generator_test.cpp
            tests/gpu/label_draw_adapter_test.cpp
            tests/gpu/leader_draw_adapter_test.cpp
            tests/gpu/movie_draw_adapter_test.cpp
            tests/gpu/native_backend_formats_test.cpp
            tests/gpu/native_command_stream_test.cpp
            tests/gpu/native_d3d12_draw_recorder_test.cpp
            tests/gpu/native_corpus_controls_d3d12_test.cpp
            tests/gpu/native_depth_only_frame_test.cpp
            tests/gpu/native_frame_assembler_d3d12_test.cpp
            tests/gpu/native_frame_stream_test.cpp
            tests/gpu/native_format_smoke_fixtures.cpp
            tests/gpu/native_format_smoke_test.cpp
            tests/gpu/native_pack_admission_test.cpp
            tests/gpu/native_pipeline_hints_test.cpp
            tests/gpu/native_pipeline_precache_test.cpp
            tests/gpu/native_plume_executor_test.cpp
            tests/gpu/native_plume_features_test.cpp
            tests/gpu/native_plume_frame_resources_test.cpp
            tests/gpu/native_plume_helpers_test.cpp
            tests/gpu/native_plume_output_test.cpp
            tests/gpu/native_plume_producer_test.cpp
            tests/gpu/native_plume_recorder_cost_test.cpp
            tests/gpu/native_plume_shared_cube_set_test.cpp
            tests/gpu/native_plume_readback_test.cpp
            tests/gpu/native_plume_recorder_test.cpp
            tests/gpu/native_plume_resolve_test.cpp
            tests/gpu/native_plume_speed_test.cpp
            tests/gpu/native_plume_timeline_test.cpp
            tests/gpu/plume_fork_features_test.cpp
            tests/gpu/plume_host_vulkan_test.cpp
            tests/gpu/vulkan_pipeline_cache_test.cpp
            tests/gpu/native_recording_keys_test.cpp
            tests/gpu/native_recording_vulkan_helpers.cpp
            tests/gpu/native_presentation_d3d12_test.cpp
            tests/gpu/native_readback_pool_test.cpp
            tests/gpu/native_texture_footprint_test.cpp
            tests/gpu/native_render_frame_mrt_test.cpp
            tests/gpu/native_upload_pool_test.cpp
            tests/gpu/native_vertex_proof_test.cpp
            tests/gpu/native_vertex_residency_test.cpp
            tests/gpu/scene_draw_adapter_test.cpp
            tests/gpu/scene_mesh_draw_adapter_test.cpp
        )

        # The research benchmarks build only when their cases are to be
        # registered; the default build keeps the shared helpers and the
        # automatic recording-key case.
        if(REREVVED_REGISTER_RESEARCH_TESTS)
            target_sources(rerevved_tests PRIVATE
                tests/gpu/draw_packet_derive_bench_test.cpp
                tests/gpu/native_recording_bench_test.cpp
                tests/gpu/particle_commit_bench_test.cpp
                tests/gpu/ui_admit_bench_test.cpp
                tests/gpu/ui_hit_split_bench_test.cpp
                tests/gpu/ui_state_patch_bench_test.cpp
            )
            target_compile_definitions(rerevved_tests PRIVATE REREVVED_RESEARCH_BENCHES=1)
        endif()
        target_include_directories(rerevved_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_BINARY_DIR}/generated
        )
        target_link_libraries(rerevved_tests PRIVATE
            rerevved_native_fixture_core
            d3d12 dxgi dxguid d3dcompiler user32 plume
            rerevved_spirv_shader_parts
        )
        add_dependencies(rerevved_tests rerevved_present_shaders)
        add_dependencies(rerevved_tests rerevved_plume_helper_shaders)
        # The helper test reads the raw executor's helper HLSL as its reference.
        set_source_files_properties(tests/gpu/native_plume_helpers_test.cpp PROPERTIES COMPILE_DEFINITIONS
            "REREVVED_RAW_HELPER_SOURCE=\"${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/d3d12/native_renderer_d3d12.cpp\"")
        # Test discovery runs rerevved_tests as soon as it links, so stage its
        # DLLs in a prerequisite rather than a later POST_BUILD step; staging
        # first also leaves other targets' copies of them nothing to rewrite.
        # TARGET_RUNTIME_DLLS omits the runtime-loaded original GPU plugin.
        add_custom_target(rerevved_tests_runtime
            COMMAND "$<$<BOOL:$<TARGET_RUNTIME_DLLS:rerevved_tests>>:${CMAKE_COMMAND};-E;copy_if_different;$<TARGET_RUNTIME_DLLS:rerevved_tests>;${CMAKE_CURRENT_BINARY_DIR}>"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:rex::gpu-xenos>
                ${CMAKE_CURRENT_BINARY_DIR}
            COMMAND_EXPAND_LISTS
            VERBATIM
        )
        add_dependencies(rerevved_tests rerevved_tests_runtime)
    endif()

    include(tests/gpu/native_app_smoke.cmake)

    # Targets that copy the same DLLs into this directory wait for staging,
    # so no two copies of one file run at once.
    if(TARGET rerevved_tests_runtime)
        foreach(_copier IN ITEMS rerevved rerevved_native_app_smoke
                                 native_draw_replay)
            if(TARGET ${_copier})
                add_dependencies(${_copier} rerevved_tests_runtime)
            endif()
        endforeach()
    endif()
endif()
