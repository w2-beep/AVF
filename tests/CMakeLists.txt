include(FetchContent)

set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)

FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.14.0)
FetchContent_MakeAvailable(googletest)

add_executable(avf_unit_tests
    test_intrusive_ptr.cc
    test_buffer_cow.cc
    test_caps_intersect.cc
    test_pipeline_state.cc
    test_queue.cc
    test_file_sink.cc
    test_clip_time_map.cc
    test_placed_clip_map.cc
    test_audio_mix_plan.cc
    test_aspect_fit.cc
    test_pcm_convert.cc
    test_audio_time.cc
    test_decode_ahead_ring.cc
    test_preview_sample_policy.cc
    test_scrub_cache_policy.cc
    test_scrub_fill_plan.cc
    test_segment_running_time.cc
    test_audio_pll.cc
    test_audio_block_math.cc
    test_track_source.cc
    test_timeline_validate.cc
    test_reconcile_plan.cc
    test_ring_write_session.cc
    test_image_rgba_ops.cc
    test_still_clip.cc
    test_layout_rect.cc
    test_mux_interleave.cc
    test_playback_clock.cc
    test_project_resolution.cc
    test_frame_pool_policy.cc
    test_render_plan_synth.cc
    test_reverse_trim_mirror.cc
    test_property_curve.cc
    test_clip_transform.cc
    test_text_shape.cc
    test_glyph_atlas.cc
    test_text_layout.cc
    test_text_fill.cc
    test_text_cache_key.cc
    test_text_anim.cc
    test_text_cjk.cc
    test_text_clip.cc
    test_scenario_matrix.cc)

target_link_libraries(avf_unit_tests
    PRIVATE
        avf::core
        GTest::gtest
        GTest::gtest_main)

# Path to the deterministic test font fixture (ADR-0036 / issue 0034). Not the
# engine's runtime font — just a small Latin face for shaping tests.
target_compile_definitions(avf_unit_tests PRIVATE
    AVF_TEST_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/Roboto-Regular.ttf"
    AVF_CJK_TEST_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/assets/NotoSansSC-subset.ttf")

include(GoogleTest)
gtest_discover_tests(avf_unit_tests)
