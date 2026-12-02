# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# SPDX-License-Identifier: GPL-2.0-or-later

# Optimizing the tests' own files takes longer than running them faster saves. The code they test
# keeps its flags, apart from what sits in headers and the sources a test program compiles itself.
if (NOT MSVC)
    add_compile_options($<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Release,RelWithDebInfo>>:-O1>)
endif()

add_executable(tests
    common/addon_config.cpp
    common/atomic_ref.cpp
    common/cpu_features.cpp
    common/thread_worker.cpp
    lichii/vibration_strengths.cpp
    lichii/vulkan_device_selection.cpp
    core/guest_ns_to_host_ns.cpp
    lichii_cmd/display_target.cpp
    lichii_cmd/key_script.cpp
    video_core/sw_blitter_bounds.cpp
    video_core/vulkan_overlay_filter.cpp
    video_core/vulkan_pipeline_cache_save_oom.cpp
    video_core/dirty_layers.cpp
    video_core/vk_shader_pool_reuse.cpp
    video_core/buffer_cache_ports.cpp
    video_core/astc_decompress.cpp
    video_core/bcn_compress.cpp
    video_core/decode_etc.cpp
    video_core/unswizzle_workers.cpp
    video_core/block_linear_swizzle.cpp
    video_core/download_landing_sources.cpp
    video_core/astc_decompress_bounds.cpp
    video_core/aftermath_dump.cpp
    video_core/image_pool.cpp
    video_core/cdma_pusher_teardown.cpp
    video_core/cdma_pusher_wait_stop.cpp
    video_core/clear_targets.cpp
    video_core/disabled_color_aliases.cpp
    video_core/host1x_test_process.h
    video_core/vic_geometry.cpp
    video_core/attachmentless_render_area.cpp
    video_core/frame_dump_schedule.cpp
    video_core/frame_dump_decode.cpp
    video_core/frame_dump_readback.cpp
    video_core/frame_gen_generations.cpp
    video_core/frame_pacer.cpp
    video_core/nx2_stutter_trace.cpp
    video_core/depth_image_reuse.cpp
    video_core/back_idle_trace.cpp
    video_core/list_macro_trace.cpp
    video_core/line_stipple_factor.cpp
    video_core/host_mip_limits.cpp
    video_core/writeback_ranges.cpp
    video_core/writeback_switches.cpp
    video_core/gpu_timestamp.cpp
    video_core/semaphore_waiters.cpp
    video_core/hdr_output.cpp
    video_core/host_vsync.cpp
    video_core/wait_stall.cpp
    video_core/present_recovery.cpp
    video_core/present_submitted.cpp
    core/mii_model.cpp
    core/news_msgpack.cpp
    core/mii_ver3_tables.cpp
    core/address_space.cpp
    core/am_event_observer.cpp
    core/nx2_streamplay.cpp
    core/steady_clock_base_time.cpp
    core/nx2_gpu_only_regions.cpp
    core/nx2_decoder_image_pool.cpp
    core/nx2_hdr_notifications.cpp
    core/nx2_video_ready.cpp
    core/general_channel.cpp
    core/hle_reply_address.cpp
    core/home_menu.cpp
    core/window_system.cpp
    core/applet_system_data.cpp
    core/applet_window_replies.cpp
    core/native_home_bootstrap.cpp
    core/guest_memory_commit.cpp
    core/kernel_core_threads.cpp
    core/kernel_finish_termination.cpp
    core/debugger_connection.cpp
    core/kernel_starved_worker.cpp
    core/ldn_ssid.cpp
    core/nx2_thread_stats.cpp
    core/nx2_debug_server.cpp
    core/nx2_zip.cpp
    core/nx2_bug_bundle_order.cpp
    core/nx2_freeze_watch.cpp
    core/nx2_report_parts.cpp
    core/nx2_report_text.cpp
    core/nx2_frames_ahead.cpp
    core/nx2_present_pacer.cpp
    core/nx2_present_queue.cpp
    core/nx2_syncpoint_allocator.cpp
    core/nvdrv_file_descriptors.cpp
    core/nvdrv_syncpoint_complete.cpp
    core/nvhost_ctrl_escalated_wait.cpp
    core/nvmap_device_share.cpp
    core/nx2_closed_session_mappings.cpp
    core/nx2_copyright_picture.cpp
    core/nx2_queued_release_teardown.cpp
    core/switch2_metadata.h
    core/nx2_fence_action.cpp
    core/nx2_frame_interval.cpp
    core/nx2_fe_dynamic.cpp
    core/fps_target.cpp
    core/ldn_lan_protocol.cpp
    core/ldn_scan_cap.cpp
    core/perf_stats.cpp
    core/service_auto_stub.cpp
    core/service_sessions.cpp
    core/ipc_latency.cpp
    core/key_derivation.cpp
    core/profile_manager_reset.cpp
    core/eticket_title_key.cpp
    core/ringcon_command.cpp
    core/keyblob_cmac.cpp
    core/aes_xts.cpp
    common/display_hdr.cpp
    common/restore_eden_path.cpp
    common/dkb_cpu_trace.cpp
    common/dkb_frame_trace.cpp
    audio_core/nx2_sysmix.cpp
    audio_core/drop_voices_bounds.cpp
    audio_core/nx2_input_service.cpp
    audio_core/audio_in.cpp
    audio_core/mix_buffer_index.cpp
    audio_core/sysmix_sink.cpp
    audio_core/renderer_stalled_stream.cpp
    audio_core/sysmix_test_context.h
    video_core/ampere_starfox_test10.cpp
    video_core/ampere_yoshi_title.cpp
    video_core/ampere_yoshi_compute.cpp
    video_core/scaled_image_fits.cpp
    video_core/vulkan_address_map.cpp
    video_core/texture_rect_descriptor.cpp
    video_core/compute_handle_banks.cpp
    video_core/compute_storage_images.cpp
    video_core/join_whole_copy.cpp
    video_core/padded_square.cpp
    audio_core/command_generator_bounds.cpp
    audio_core/batch_decoder.cpp
    audio_core/memory_pool_contains.cpp
    audio_core/adpcm_decode.cpp
    audio_core/renderer_revision.cpp
    audio_core/edge_matrix.cpp
    audio_core/mix_update_bounds.cpp
    audio_core/resample.cpp
    audio_core/sound_renderer_bounds.cpp
    audio_core/microphone.cpp
    audio_core/hardware_audio_codec.cpp
    audio_core/hardware_audio_codec_client.cpp
    audio_core/sink_input_count.cpp
    core/gpu_dirty_memory.cpp
    core/nso_loader.cpp
    core/nro_layout.cpp
    core/nro_load.cpp
    core/nsp_loader.cpp
    core/loader_delivered_reads.cpp
    core/memory_acquire.cpp
    core/kip_load.cpp
    core/memory_read_traps.cpp
    core/nx2_protect_stats.cpp
    core/kip_sections.cpp
    core/memory_span.cpp
    core/kip_blz.cpp
    core/builtin_patches.cpp
    core/cheat_parser.cpp
    core/cheat_vm.cpp
    core/builtin_font_glyphs.cpp
    core/parser_regressions.cpp
    core/error_applet_code.cpp
    core/applet_argument_sizes.cpp
    core/async_ipc_buffer.cpp
    core/frontend_applet_launch.cpp
    core/guest_service_stop.cpp
    core/nx2_web_applet.cpp
    core/swkbd_config_140010.cpp
    core/scoped_system_test_context.cpp
    core/system_test_context.cpp
    core/kernel_start_commits.h
    core/system_test_context.h
    video_core/ampere_branch_modifiers.cpp
    video_core/ampere_capture_end.cpp
    video_core/ampere_fast_fusion_logged.cpp
    video_core/fast_fusion_surface_store.cpp
    video_core/native_local_memory.cpp
    video_core/fast_fusion_byte_store.cpp
    video_core/transform_feedback.cpp
    video_core/typeless_read_format.cpp
    video_core/vk_byte_addressed_shadow.cpp
    video_core/global_memory_coherence.cpp
    video_core/storage_buffer_pointer_tracking.cpp
    video_core/storage_write_extent.cpp
    video_core/storage_buffer_control_flow.cpp
    video_core/cfg_program_bound.cpp
    video_core/conditional_barrier.cpp
    video_core/merge_leftover.cpp
    video_core/warp_shared_order.cpp
    video_core/shared_memory_bounds.cpp
    video_core/far_plane_position.cpp
    video_core/storage_buffer_shared_tracking.cpp
    video_core/native_route_cbuf_declared.cpp
    core/nup_validation.cpp
    core/fs_read_throttle.cpp
    core/fs_storage_read_bounds.cpp
    core/npdm_kac.cpp
    core/nx_archive.cpp
    frontend_common/mod_manager.cpp
    frontend_common/nx_archive.cpp
    core/vfs_vector.cpp
    core/vfs_bounds.cpp
    core/compressed_storage_read_count.cpp
    core/vfs_real.cpp
    core/multi_wait_bounds.cpp
    core/lm_log_reader.cpp
    core/placeholder_cache_write.cpp
    core/vfs_file_flush.cpp
    core/parcel_bounds.cpp
    core/kip_ini.cpp
    core/sf_path_terminated.cpp
    core/add_on_application_id.cpp
    core/ncz_cache.cpp
    core/kip_truncated.cpp
    core/ncz_decompressor.cpp
    core/ncz_io_guards.cpp
    core/ncz_container.cpp
    scratch_cache_dir.cpp
    core/compressed_storage.cpp
    core/file_sys_parsers.cpp
    core/nca_header_authentication.cpp
    core/nca_verify_integrity.cpp
    core/system_data_view.cpp
    input_common/calibration_lifetime.cpp
    video_core/ampere_logged_numeric.cpp
    video_core/ampere_logged_textures.cpp
    video_core/native_texture_header_index.cpp
    video_core/texture_alias_ticks.cpp
    video_core/texture_cache_gob_layout.cpp
    video_core/image_view_slots.cpp
    video_core/sampled_views.cpp
    video_core/texture_handles.cpp
    video_core/ampere_selevet_modes.cpp
    video_core/ampere_selevet_spills.cpp
    video_core/blit_dither.cpp
    video_core/maxwell_numeric.cpp
    video_core/maxwell_shf.cpp
    video_core/maxwell_r2p.cpp
    video_core/maxwell_atom_inc.cpp
    video_core/maxwell_bitfield.cpp
    video_core/lower_fp64_to_fp32.cpp
    video_core/lower_fp16_to_fp32.cpp
    video_core/lower_fp64_conversion.cpp
    video_core/maxwell_half_fmz.cpp
    video_core/constant_fold_immediates.cpp
    video_core/maxwell_permute_lod.cpp
    video_core/submission_policy.cpp
    video_core/vertex_bind_tracker.cpp
    video_core/native_pending_policy.cpp
    video_core/framebuffer_clear_layers.cpp
    video_core/framebuffer_limits.cpp
    video_core/descriptor_limits.cpp
    video_core/device_buffer_pool.cpp
    video_core/integrated_vram_cap.cpp
    video_core/texel_view_cache.cpp
    video_core/device_memory_asid.cpp
    video_core/unbacked_fallback.cpp
    video_core/eviction_age.cpp
    video_core/host_memory_limit.cpp
    video_core/fire_emblem_upscale.cpp
    video_core/query_copy.cpp
    video_core/dlss_contract.cpp
    video_core/dlss_mode.cpp
    video_core/frame_gen_choice.cpp
    video_core/ampere_fast_fusion.cpp
    video_core/ampere_async_copy.cpp
    video_core/ampere_trap_guards.cpp
    video_core/astc_bcn_batches.cpp
    video_core/async_draw_policy.cpp
    video_core/bounded_store.cpp
    video_core/pipeline_eviction_policy.cpp
    video_core/async_shader_emission.cpp
    video_core/oot_network.cpp
    video_core/page_filter.cpp
    video_core/query_flush_race.cpp
    video_core/quad_index_table.cpp
    video_core/query_prefix_scan.cpp
    video_core/query_stream.cpp
    video_core/pipeline_optimization.cpp
    video_core/spirv_atomic_retry.cpp
    video_core/spirv_storage_alignment.cpp
    video_core/spirv_fragment_shuffle.cpp
    video_core/phi_identity_operand.cpp
    video_core/mesh_fallback.cpp
    video_core/mesh_fallback_distribution.cpp
    video_core/mesh_vertex_input.cpp
    video_core/multi_range_refresh.cpp
    video_core/command_fetch_order.cpp
    video_core/gpu_busy_sample.cpp
    video_core/gpu_trace.cpp
    video_core/gpu_trace_replay.cpp
    video_core/nx2_render_follower.cpp
    video_core/nx2_lend_stats.cpp
    video_core/buffer_arena.cpp
    video_core/nx2_render_view.cpp
    video_core/gpu_written_pages.cpp
    video_core/nx2_semaphore_mirror.cpp
    video_core/bad_commands_report.cpp
    video_core/command_writer.cpp
    video_core/kepler_memory_methods.cpp
    video_core/split_fence_wait.cpp
    video_core/nx2_written_pages.cpp
    video_core/command_snapshot_suspensions.cpp
    video_core/nx2_list_slot_reads.cpp
    video_core/render_follower_sessions.cpp
    video_core/buffer_write_waits.cpp
    video_core/rasterizer_lend_hooks.cpp
    video_core/safe_command_reads.cpp
    video_core/pending_maps.cpp
    video_core/maxwell_entry_point.cpp
    video_core/maxwell_fast_method.cpp
    video_core/dma_copy_split.cpp
    video_core/dma_line_tail.cpp
    video_core/minecraft_visual_fixes.cpp
    video_core/maxwell_dma_const_a.cpp
    video_core/nx2_fast_draw_landing.cpp
    hid_core/capture_button.cpp
    hid_core/emulated_controller_config.cpp
    hid_core/emulated_controller_devices.cpp
    hid_core/gesture_sampling.cpp
    hid_core/emulated_controller_overlay.cpp
    hid_core/joycon2_pair.cpp
    hid_core/jcms.cpp
    hid_core/nmouse.cpp
    hid_core/npad_assignment.cpp
    hid_core/npad_system_ext_style.cpp
    hid_core/second_button_binding.cpp
    hid_core/sensor_info.cpp
    hid_core/joycon2link_reconnect_replay.cpp
    common/flat_allocator.cpp
    common/paged_scalar.cpp
    common/queue_lifetime.cpp
    common/queue_timed_wait.cpp
    common/range_set_move.cpp
    common/range_set_subtract.cpp
    video_core/uniform_cache_history.cpp
    video_core/format_lookup_table.cpp
    video_core/x8d24_conversion.cpp
    video_core/vulkan_depth_stencil_download.cpp
    video_core/vulkan_rescale_depth_stencil.cpp
    video_core/ampere_ported_half_compare.cpp
    video_core/ampere_geometry_capture.cpp
    video_core/ampere_duskbloods_forms.cpp
    video_core/ampere_geometry_exit.cpp
    video_core/ampere_geometry_lowering.cpp
    video_core/ampere_ported_conversions.cpp
    video_core/ampere_ported_uniform_vote.cpp
    video_core/ampere_ported_textures.cpp
    video_core/ampere_tennis_i2f.cpp
    video_core/ampere_tennis_tessellation.cpp
    video_core/ampere_stage_buffer_output.cpp
    video_core/per_pixel_image_scale.cpp
    video_core/pipeline_cache_files.cpp
    video_core/shader_cache_v2.cpp
    video_core/evicted_pointer_slots.cpp
    video_core/shader_cache_v2_programs.cpp
    video_core/shader_cache_v2_driver.cpp
    video_core/vk_scale_draw.cpp
    video_core/vulkan_physical_device_enumeration.cpp
    video_core/vulkan_pipeline_binaries.cpp
    video_core/vulkan_push_descriptor_limit.cpp
    video_core/vulkan_queue_families.cpp
    video_core/vulkan_allocation_spills.cpp
    video_core/vulkan_buffer_oom.cpp
    video_core/vulkan_instance_extensions.cpp
    video_core/vk_opaque_astc_usage.cpp
    video_core/vk_staging_buffer_entries.cpp
    video_core/vk_staging_buffer_pool.cpp
    video_core/vk_mesh_buffers.cpp
    video_core/vk_msaa_alias_copy.cpp
    video_core/vk_msaa_storage_usage.cpp
    video_core/vk_typeless_storage_view.cpp
    video_core/vk_depth_stencil_transfer.cpp
    video_core/vk_framebuffer_clear.cpp
    video_core/vk_alpha_coverage_state.cpp
    video_core/window_filters.cpp
    video_core/vk_depth_reinterpret.cpp
    video_core/line_rasterization.cpp
    video_core/vk_upload_staging_memory.cpp
    video_core/pipeline_layout_cache.cpp
    video_core/shader_precache.cpp
    video_core/shader_object_pool.cpp
    video_core/storage_binding_capacity.cpp
    video_core/native_indirect_reset.cpp
    video_core/native_qmd.cpp
    video_core/fast_draw.cpp
    video_core/inline_upload_state.cpp
    video_core/gpu_command_safety.cpp
    video_core/syncpoint_actions.cpp
    video_core/syncpoint_invalid_ids.cpp
    video_core/due_composites.cpp
    video_core/nx2_video_av1.cpp
    video_core/nx2_video_render.cpp
    video_core/ampere_matrix.cpp
    video_core/spirv_software_matrix.cpp
    video_core/spirv_program_name.cpp
    video_core/spirv_builtin_capabilities.cpp
    video_core/spirv_frag_depth_d24.cpp
    video_core/spirv_min_max_denorms.cpp
    video_core/spirv_nan_safe_min_max.cpp
    video_core/spirv_scalar_constants.cpp
    video_core/spirv_emit_twice.cpp
    video_core/spirv_image_query_levels.cpp
    video_core/spirv_shared_memory_interface.cpp
    video_core/ssa_fixed_variables.cpp
    video_core/virtual_range_cache.cpp
    video_core/ocarina_upscale.cpp
    video_core/ocarina_camera.cpp
    video_core/front_sleep.cpp
    video_core/fsr4_support.cpp
    common/bit_field.cpp
    common/bit_util.cpp
    common/fixed_point.cpp
    common/ca_store.cpp
    common/cityhash.cpp
    common/container_hash.cpp
    common/core_pinning.cpp
    common/data_directories.cpp
    common/event.cpp
    common/fibers.cpp
    common/fixed_string_buffer.cpp
    common/fs_iterate.cpp
    common/fs_utf8_path.cpp
    common/crash_record.cpp
    frontend_common/automatic_report.cpp
    frontend_common/bug_report_upload.cpp
    frontend_common/install_keys.cpp
    frontend_common/play_time.cpp
    common/game_presets.cpp
    common/host_memory.cpp
    common/host_memory_failure.cpp
    common/committed_guest_memory.h
    common/host_memory_test_access.h
    core/host_memory_failure.cpp
    common/input_device_callback.cpp
    common/library_exceptions.cpp
    common/memory_detect.cpp
    common/multi_level_page_table.cpp
    common/nextendo.cpp
    common/npln_patch_manifest.cpp
    common/page_table.cpp
    common/param_package.cpp
    common/poll_window.cpp
    common/range_map.cpp
    common/ring_buffer.cpp
    common/scratch_buffer.cpp
    common/slot_vector.cpp
    common/sparse_large_vector.cpp
    common/unique_function.cpp
    common/utf_convert.cpp
    common/zstd_compression.cpp
    core/cert_store.cpp
    core/core_timing.cpp
    core/host_wait_margin.cpp
    core/local_redirect.cpp
    core/nextendo_bcat.cpp
    core/nextendo_redirect.cpp
    core/filesystem_full_disk.cpp
    core/filesystem_rename.cpp
    core/thread_startup_policy.cpp
    core/nup_convert.cpp
    core/nup_writer.cpp
    core/launch_params.cpp
    core/loose_romfs.cpp
    core/nup_metadata.cpp
    core/nup_read_bench.cpp
    core/nup_zstd_read.cpp
    core/nx2_image_layout.cpp
    core/nx2_movie_clock.cpp
    core/nx2_video_input_queue.cpp
    core/font_merge.cpp
    core/framebuffer_layout.cpp
    core/ldn.cpp
    core/internal_network/socket_proxy.cpp
    core/priority_queue.cpp
    core/internal_network/network.cpp
    core/bsd_sockopt_ipc.cpp
    core/bsd_ipv6_ipc.cpp
    core/bsd_airplane_loopback_ipc.cpp
    core/block_game_network.cpp
    core/bsd_nosf_nomem_ipc.cpp
    core/bsd_sockets_stop.cpp
    core/ipv6_sockets.cpp
    core/numeric_name_info.cpp
    core/numeric_name_info_ipc.cpp
    core/nifm_request.cpp
    core/prepo_async_context.cpp
    core/acc_licence_kind_async.cpp
    core/friend_profile_image_url.cpp
    core/npns_listen_ipc.cpp
    core/cmif_out_buffer.cpp
    core/ipc_request_bounds.cpp
    core/time_zone_fallback.cpp
    video_core/memory_tracker.cpp
    video_core/invalidation_accumulator.cpp
    video_core/memory_manager_runs.cpp
    video_core/inline_write_pieces.cpp
    video_core/nx2_perf_draw_binds.cpp
    video_core/nx2_perf_texture_writes.cpp
    video_core/h264_packet.cpp
    video_core/h264_bit_writer.cpp
    video_core/vp9_range_encoder.cpp
    video_core/nx2_gpu_mapping.cpp
    video_core/vertex_repack.cpp
    video_core/vk_texel_buffer_format.cpp
    video_core/vk_texel_buffer_range.cpp
    video_core/ampere_lowering.cpp
    video_core/ampere_register_pressure.cpp
    video_core/ampere_iadd3_carry.cpp
    video_core/ampere_physical_attributes.cpp
    video_core/ampere_geometry.cpp
    video_core/ampere_i2f.cpp
    video_core/ampere_gradient.cpp
    video_core/ampere_returns.cpp
    video_core/ampere_guarded_bindless_cbuf.cpp
    video_core/ampere_guarded_ulea.cpp
    video_core/ampere_compute_lowering.cpp
    video_core/ampere_store_zero_wide.cpp
    video_core/ampere_uniform_immediate_shift.cpp
    video_core/ampere_bindless_surfaces.cpp
    video_core/native_macro_fifo.cpp
    video_core/turing_macro_effects.cpp
    video_core/turing_macro_ram.cpp
    video_core/uniform_stream_reuse.cpp
    video_core/vk_stream_ring.cpp
    video_core/usage_tracker.cpp
    video_core/nx2_backx.cpp
    video_core/vertex_input_cache.cpp
    video_core/detached_graphics_environment.cpp
    video_core/graphics_pipeline_library_policy.cpp
    video_core/push_descriptor_policy.cpp
    video_core/shader_invalidation.cpp
    video_core/descriptor_table.cpp
    video_core/descriptor_payload_growth.cpp
    video_core/global_address_tracking.cpp
    video_core/global_atomic_routing.cpp
    video_core/global_memory_routes.cpp
    video_core/nvn_storage_descriptor.cpp
    video_core/ampere_f2i.cpp
    video_core/ampere_ldc.cpp
    video_core/ampere_vote.cpp
    video_core/shader_attributes.cpp
    video_core/indirect_reset.cpp
    video_core/stale_pages.cpp
    input_common/amiibo_files.cpp
    input_common/calibration_configuration_job.cpp
    input_common/keyboard_bound_key.cpp
    input_common/udp_release.cpp
    input_common/udp_rumble.cpp
    input_common/joycon2link_direct_senders.cpp
)

if (LICHII_ENABLE_VTX_HLE)
    target_sources(tests PRIVATE core/page_tracker.cpp)
endif()

create_target_directory_groups(tests)

target_link_libraries(tests PRIVATE common core audio_core input_common video_core frontend_common tz ZLIB::ZLIB)
target_link_libraries(tests PRIVATE ${PLATFORM_LIBRARIES} Catch2::Catch2WithMain Threads::Threads)
target_link_libraries(tests PRIVATE nlohmann_json::nlohmann_json OpenSSL::Crypto)

add_executable(room_enet_tests core/room_enet.cpp)
target_link_libraries(room_enet_tests PRIVATE enet::enet Catch2::Catch2WithMain ${PLATFORM_LIBRARIES})
if (SOLARIS)
    target_link_libraries(room_enet_tests PRIVATE socket nsl)
endif()
add_test(NAME room_enet_tests COMMAND room_enet_tests)

add_executable(network_tests network/packet.cpp ../network/packet.cpp)
target_link_libraries(network_tests PRIVATE Catch2::Catch2WithMain ${PLATFORM_LIBRARIES})
add_test(NAME network_tests COMMAND network_tests)

add_executable(room_packet_tests network/room_packets.cpp)
target_link_libraries(room_packet_tests PRIVATE common network enet::enet Catch2::Catch2WithMain
    ${PLATFORM_LIBRARIES} Threads::Threads)
if (ENABLE_WEB_SERVICE)
    target_sources(room_packet_tests PRIVATE web_service/player_token.cpp
        web_service/room_announcement.cpp)
    target_link_libraries(room_packet_tests PRIVATE web_service OpenSSL::SSL OpenSSL::Crypto
        nlohmann_json::nlohmann_json httplib::httplib cpp-jwt::cpp-jwt)
endif()
add_test(NAME room_packet_tests COMMAND room_packet_tests)

add_executable(ncz_tests
    core/ncz_cache.cpp
    core/ncz_decompressor.cpp
    core/ncz_io_guards.cpp
    scratch_cache_dir.cpp
    ../core/crypto/ncz_cache.cpp
    ../core/crypto/ncz_decompressor.cpp
    ../core/crypto/aes_util.cpp
    ../core/file_sys/vfs/vfs.cpp
    ../core/file_sys/vfs/vfs_vector.cpp)
target_sources(ncz_tests PRIVATE
    ../core/file_sys/fssystem/fssystem_utility.cpp
    ../core/file_sys/fssystem/fssystem_aes_ctr_storage.cpp
    ../core/file_sys/fssystem/fssystem_alignment_matching_storage_impl.cpp)
target_link_libraries(ncz_tests PRIVATE common OpenSSL::Crypto zstd::zstd
    ${PLATFORM_LIBRARIES} Catch2::Catch2WithMain Threads::Threads)
add_test(NAME ncz_tests COMMAND ncz_tests)

add_executable(syncpoint_publication_tests
    video_core/syncpoint_publication.cpp
    ../video_core/host1x/syncpoint_manager.cpp)
target_link_libraries(syncpoint_publication_tests PRIVATE common Catch2::Catch2WithMain
    ${PLATFORM_LIBRARIES} Threads::Threads)
add_test(NAME syncpoint_publication_tests COMMAND syncpoint_publication_tests)

add_executable(discord_ipc_tests
    qt_common/discord_ipc.cpp
    ../qt_common/discord/ipc/discord_ipc.cpp
    ../qt_common/discord/ipc/discord_socket.cpp)
target_link_libraries(discord_ipc_tests PRIVATE common nlohmann_json::nlohmann_json
    Catch2::Catch2WithMain ${PLATFORM_LIBRARIES} Threads::Threads)
add_test(NAME discord_ipc_tests COMMAND discord_ipc_tests)

add_executable(texture_conversion_oom_tests
    video_core/texture_conversion_oom.cpp
    ../video_core/textures/astc.cpp
    ../video_core/textures/bcn.cpp
    ../video_core/textures/workers.cpp)
target_link_libraries(texture_conversion_oom_tests PRIVATE common stb Catch2::Catch2WithMain
    ${PLATFORM_LIBRARIES} Threads::Threads)
add_test(NAME texture_conversion_oom_tests COMMAND texture_conversion_oom_tests)

add_executable(web_service_tests web_service/room_list_parse.cpp web_service/server_origin.cpp
    ../web_service/announce_room_json.cpp ../web_service/web_backend.cpp
    ../web_service/verify_login.cpp)
target_link_libraries(web_service_tests PRIVATE common OpenSSL::SSL nlohmann_json::nlohmann_json
    httplib::httplib Catch2::Catch2WithMain ${PLATFORM_LIBRARIES} Threads::Threads)
add_test(NAME web_service_tests COMMAND web_service_tests)

if (TARGET dynarmic::dynarmic)
    target_sources(tests PRIVATE core/jit_rsqrt_estimate.cpp)
    target_sources(tests PRIVATE core/host_cpu_features.cpp core/jit_block_links.cpp
        core/jit_codegen_options.cpp
        core/jit_recip_estimate.cpp
        core/jit_vector_fp_arith.cpp
        core/jit_fp_memory.cpp
        core/jit_fp_to_fixed.cpp
        core/jit_ordered_loads.cpp core/jit_round_int.cpp core/jit_scalar_ops.cpp
        core/jit_vector_round_int16.cpp
        core/jit_vector_forwarding.cpp
        core/window_trace.cpp)
    target_sources(tests PRIVATE core/jit_vector_insert.cpp)
    target_link_libraries(tests PRIVATE dynarmic::dynarmic)
    target_sources(tests PRIVATE core/jit_fp_branch.cpp)

    target_sources(tests PRIVATE core/jit_and_masks.cpp)
    # The shared code cache is x64 only.
    if (ARCHITECTURE_x86_64)
        target_sources(tests PRIVATE common/x64_call_reach.cpp core/jit_vector_min_max.cpp)

        set(a64_cache_tests
            core/jit_shared_cache.cpp
            core/static_bench.cpp
            core/static_guest.cpp
            core/static_invalidation.cpp
            core/static_plan.cpp)
        target_sources(tests PRIVATE core/jit_quad_addresses.cpp)
        target_sources(tests PRIVATE ${a64_cache_tests})
        target_sources(tests PRIVATE core/jit_vector_bench.cpp)
        if (DYNARMIC_ENABLE_NO_EXECUTE_SUPPORT)
            set_property(SOURCE core/jit_shared_cache.cpp APPEND PROPERTY
                COMPILE_DEFINITIONS DYNARMIC_ENABLE_NO_EXECUTE_SUPPORT)
        endif()
        target_sources(tests PRIVATE core/jit_fdiv_2s.cpp)

        # The shared code cache test on its own for ThreadSanitizer: configure a separate build with
        # -DCMAKE_C_FLAGS=-fsanitize=thread -DCMAKE_CXX_FLAGS=-fsanitize=thread (dynarmic must be
        # instrumented too), then build and run jit_shared_cache_tests.
        add_executable(jit_shared_cache_tests EXCLUDE_FROM_ALL ${a64_cache_tests})
        target_link_libraries(jit_shared_cache_tests PRIVATE common dynarmic::dynarmic
            Catch2::Catch2WithMain Threads::Threads)
    endif()
endif()

target_compile_definitions(tests PRIVATE
    LICHII_NX_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/core/nx_fixtures"
    LICHII_NEXTENDO_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/common/nextendo_fixtures"
    LICHII_TESTS_LOG_DIR="${CMAKE_CURRENT_BINARY_DIR}/test-log")

# Shard the Catch2 test binary across 16 CTest jobs instead of running the full suite serially in one
# process. Many tests wait rather than work, so CI runs twice as many jobs as it has CPUs. All shards
# share a fixed RNG seed so every process partitions the exact same shuffled test order without
# skipping or duplicating cases while keeping slow suites spread evenly across shards.
set(LICHII_TEST_SHARDS 16 CACHE STRING "Number of parallel Catch2 shards for the tests target")
if (LICHII_TEST_SHARDS GREATER 1)
    math(EXPR _last_shard "${LICHII_TEST_SHARDS} - 1")
    foreach(_shard RANGE 0 ${_last_shard})
        add_test(NAME tests_shard_${_shard}
                 COMMAND tests --order rand --rng-seed 1
                         --shard-count ${LICHII_TEST_SHARDS} --shard-index ${_shard})
    endforeach()
else()
    add_test(NAME tests COMMAND tests)
endif()

# The query prefix scans built with QUERY_SCAN_CHECK_BOUNDS, which count out-of-range indices.
set(QUERY_SCAN_SHADER_DIR ${CMAKE_CURRENT_BINARY_DIR}/query_scan_shaders)
set(QUERY_SCAN_HOST_SHADERS ${PROJECT_SOURCE_DIR}/src/video_core/host_shaders)
foreach(QUERY_SCAN_SHADER IN ITEMS queries_prefix_scan_sum queries_prefix_scan_sum_nosubgroups)
    string(TOUPPER ${QUERY_SCAN_SHADER}_CHECKED_SPV QUERY_SCAN_VARIABLE)
    set(QUERY_SCAN_HEADER ${QUERY_SCAN_SHADER_DIR}/${QUERY_SCAN_SHADER}_checked_spv.h)
    add_custom_command(
        OUTPUT ${QUERY_SCAN_HEADER}
        COMMAND ${CMAKE_COMMAND} -E make_directory "${QUERY_SCAN_SHADER_DIR}"
        COMMAND ${GLSLANGVALIDATOR} -V -DQUERY_SCAN_CHECK_BOUNDS
                --variable-name ${QUERY_SCAN_VARIABLE} -o ${QUERY_SCAN_HEADER}
                ${QUERY_SCAN_HOST_SHADERS}/${QUERY_SCAN_SHADER}.comp --target-env spirv1.3
        MAIN_DEPENDENCY ${QUERY_SCAN_HOST_SHADERS}/${QUERY_SCAN_SHADER}.comp
        DEPENDS ${QUERY_SCAN_HOST_SHADERS}/queries_prefix_scan_common.glsl
    )
    target_sources(tests PRIVATE ${QUERY_SCAN_HEADER})
endforeach()
target_include_directories(tests PRIVATE ${QUERY_SCAN_SHADER_DIR})
# The host shaders' SPIR-V headers, which tests that check a shader's module include.
target_include_directories(tests PRIVATE ${PROJECT_BINARY_DIR}/src/video_core/host_shaders/include)
add_dependencies(tests host_shaders)

if ((HAS_NCE AND LINUX) OR HAS_HYPERVISOR)
    enable_language(ASM)
    add_executable(arm_cpu_guest_tests core/arm_cpu_guest.cpp core/arm_cpu_guest.S)
    target_link_libraries(arm_cpu_guest_tests PRIVATE core video_core frontend_common
        ${PLATFORM_LIBRARIES})
    target_compile_options(arm_cpu_guest_tests PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-Wno-unused-variable>)
    if (HAS_HYPERVISOR)
        set(native_backend hvf)
        add_custom_command(TARGET arm_cpu_guest_tests POST_BUILD
            COMMAND /usr/bin/codesign --force --sign -
                --entitlements "${PROJECT_SOURCE_DIR}/dist/eglantine.entitlements"
                "$<TARGET_FILE:arm_cpu_guest_tests>"
            VERBATIM)
        add_test(NAME arm_cpu_guest_hvf_execute_fault COMMAND arm_cpu_guest_tests hvf --execute-fault)
        add_test(NAME arm_cpu_guest_hvf_revoke_fault COMMAND arm_cpu_guest_tests hvf --revoke-fault)
        add_test(NAME arm_cpu_guest_hvf_relaunch COMMAND arm_cpu_guest_tests hvf --relaunch)
        add_test(NAME arm_cpu_guest_hvf_ignored_fault
            COMMAND arm_cpu_guest_tests hvf --ignored-fault)
        set_tests_properties(arm_cpu_guest_hvf_execute_fault arm_cpu_guest_hvf_revoke_fault
            arm_cpu_guest_hvf_relaunch arm_cpu_guest_hvf_ignored_fault
            PROPERTIES LABELS arm_cpu_guest RESOURCE_LOCK arm_cpu_guest TIMEOUT 35)
    else()
        set(native_backend nce)
    endif()
    add_test(NAME arm_cpu_guest_${native_backend} COMMAND arm_cpu_guest_tests ${native_backend})
    add_test(NAME arm_cpu_guest_${native_backend}_nx2_clock
        COMMAND arm_cpu_guest_tests ${native_backend} --nx2-clock)
    add_test(NAME arm_cpu_guest_dynarmic COMMAND arm_cpu_guest_tests dynarmic)
    add_test(NAME arm_cpu_guest_${native_backend}_fault
        COMMAND arm_cpu_guest_tests ${native_backend} --fault)
    add_test(NAME arm_cpu_guest_${native_backend}_permission_fault
        COMMAND arm_cpu_guest_tests ${native_backend} --permission-fault)
    set_tests_properties(
        arm_cpu_guest_${native_backend} arm_cpu_guest_${native_backend}_nx2_clock
        arm_cpu_guest_dynarmic arm_cpu_guest_${native_backend}_fault
        arm_cpu_guest_${native_backend}_permission_fault
        PROPERTIES LABELS arm_cpu_guest RESOURCE_LOCK arm_cpu_guest TIMEOUT 35)
endif()

add_executable(profile_migration_tests
    common/profile_migration.cpp)
target_link_libraries(profile_migration_tests PRIVATE common Catch2::Catch2WithMain)
add_test(NAME profile_migration_tests COMMAND profile_migration_tests)

if (WIN32 OR APPLE OR LINUX)
    add_executable(save_recovery_tests
        frontend_common/save_recovery.cpp
        ../frontend_common/save_recovery.cpp)
    target_link_libraries(save_recovery_tests PRIVATE Catch2::Catch2WithMain)
    add_test(NAME save_recovery_tests COMMAND save_recovery_tests)
endif()

add_executable(ryujinx_save_link_tests common/ryujinx_save_link.cpp)
target_link_libraries(ryujinx_save_link_tests PRIVATE common Catch2::Catch2WithMain)
add_test(NAME ryujinx_save_link_tests COMMAND ryujinx_save_link_tests)

add_executable(log_file_flush_tests
    common/log_file_flush.cpp)
target_link_libraries(log_file_flush_tests PRIVATE common Catch2::Catch2WithMain)
add_test(NAME log_file_flush_tests COMMAND log_file_flush_tests)

add_executable(log_file_threads_tests
    common/log_file_threads.cpp)
target_link_libraries(log_file_threads_tests PRIVATE common Catch2::Catch2WithMain)
add_test(NAME log_file_threads_tests COMMAND log_file_threads_tests)

# One process per test case: the log backend is made once per process.
add_executable(log_file_lock_tests
    common/log_file_lock.cpp)
target_link_libraries(log_file_lock_tests PRIVATE common Catch2::Catch2WithMain)
add_test(NAME log_file_lock_parents
    COMMAND log_file_lock_tests "The log folder is created with its missing parents")
add_test(NAME log_file_lock_live
    COMMAND log_file_lock_tests "A second Lichii leaves a log another one still writes")
add_test(NAME log_file_lock_third
    COMMAND log_file_lock_tests "A third Lichii takes the next free log")
add_test(NAME log_file_lock_full
    COMMAND log_file_lock_tests "A Lichii that finds every log held keeps no log file")
# The live cases wait for child processes: fail instead of hanging the run if one never ends.
set_tests_properties(log_file_lock_parents log_file_lock_live log_file_lock_third
    log_file_lock_full PROPERTIES TIMEOUT 60)
# Catch2 exits with 4 when its only case skips (no posix_spawn on Windows): report it as skipped.
# Only from Catch2 3.7.1 on, where failed assertions exit with 42: before that the exit code was
# their count, and four failures would have read as a skip. The bundled Catch2 defines no version
# here and is newer; a system one says which it is.
if (NOT DEFINED Catch2_VERSION OR NOT Catch2_VERSION VERSION_LESS 3.7.1)
    set_tests_properties(log_file_lock_parents log_file_lock_live log_file_lock_third
        log_file_lock_full PROPERTIES SKIP_RETURN_CODE 4)
endif()

if (TARGET SDL3::SDL3)
    add_executable(sdl_window_state_tests lichii_cmd/sdl_window_state.cpp)
    target_link_libraries(sdl_window_state_tests PRIVATE SDL3::SDL3 Catch2::Catch2WithMain)
    add_test(NAME sdl_window_state_tests COMMAND sdl_window_state_tests)
endif()

if (WIN32 AND ARCHITECTURE_x86_64)
    target_sources(tests PRIVATE common/nx2_sampler.cpp)
    add_executable(event_wait_probe ../../tools/nx2/event_wait_probe.cpp)
    target_link_libraries(event_wait_probe PRIVATE common)
endif()

add_executable(update_checker_tests
    common/update_checker.cpp
    common/update_installer.cpp
    ../frontend_common/update_checker.cpp
    ../frontend_common/update_installer.cpp)
target_link_libraries(update_checker_tests PRIVATE common Catch2::Catch2WithMain)
add_test(NAME update_checker_tests COMMAND update_checker_tests)

# Has its own Common::Net::GetReleasesBody, so the refresh can be held without a network.
add_executable(news_refresh_tests
    core/news_refresh.cpp
    ../core/hle/service/bcat/news/builtin_news.cpp
    ../core/hle/service/bcat/news/msgpack.cpp
    ../core/hle/service/bcat/news/news_storage.cpp)
target_link_libraries(news_refresh_tests PRIVATE common fmt::fmt
    nlohmann_json::nlohmann_json Catch2::Catch2WithMain
    ${PLATFORM_LIBRARIES} Threads::Threads)
add_test(NAME news_refresh_tests COMMAND news_refresh_tests)

# A libFuzzer target for the shader cache v2 reader, where the compiler has libFuzzer. Built on
# request: ninja shader_cache_v2_fuzzer, then shader_cache_v2_fuzzer <corpus directory>
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS -fsanitize=fuzzer)
check_cxx_source_compiles("
    #include <cstddef>
    #include <cstdint>
    extern \"C\" int LLVMFuzzerTestOneInput(const std::uint8_t*, std::size_t) { return 0; }"
    HAVE_LIBFUZZER)
unset(CMAKE_REQUIRED_FLAGS)
if (HAVE_LIBFUZZER)
    add_executable(shader_cache_v2_fuzzer EXCLUDE_FROM_ALL
        fuzz/shader_cache_v2_reader.cpp
        ../video_core/shader_cache_v2/cache_format.cpp)
    target_compile_options(shader_cache_v2_fuzzer PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_options(shader_cache_v2_fuzzer PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_libraries(shader_cache_v2_fuzzer PRIVATE common xxhash)
    if (BOOST_NO_HEADERS)
        target_link_libraries(shader_cache_v2_fuzzer PRIVATE Boost::crc)
    endif()
endif()

# The shader job scheduler on its own, so it can be built with a sanitizer: configure with
# -DSHADER_JOBS_SANITIZER=thread (or address,undefined), then build and run shader_jobs_tests.
set(SHADER_JOBS_SANITIZER "" CACHE STRING "Build shader_jobs_tests with -fsanitize=<value>")
add_executable(shader_jobs_tests
    video_core/shader_jobs.cpp
    ../video_core/shader_jobs.cpp)
target_link_libraries(shader_jobs_tests PRIVATE common Catch2::Catch2WithMain Threads::Threads)
if (SHADER_JOBS_SANITIZER)
    target_compile_options(shader_jobs_tests PRIVATE -fsanitize=${SHADER_JOBS_SANITIZER}
        -fno-omit-frame-pointer -fno-sanitize-recover=all -g)
    target_link_options(shader_jobs_tests PRIVATE -fsanitize=${SHADER_JOBS_SANITIZER})
endif()
add_test(NAME shader_jobs_tests COMMAND shader_jobs_tests)

# Stage translation on shader job workers over the tools/shader-sweep fixtures. For
# ThreadSanitizer the shader recompiler needs instrumenting too: configure a separate build with
# -DCMAKE_C_FLAGS=-fsanitize=thread -DCMAKE_CXX_FLAGS=-fsanitize=thread, then build and run
# shader_translation_tests.
add_executable(shader_translation_tests
    video_core/ampere_outlaws_forms.cpp
    video_core/constant_buffer_binding_bound.cpp
    video_core/header_system_inputs.cpp
    video_core/maxwell_half_rounding.cpp
    video_core/sparse_gather_operands.cpp
    video_core/texture_gradient_1d.cpp
    video_core/texture_bound_buffer_bank.cpp
    video_core/stage_translation.cpp
    video_core/tcs_invocation_id.cpp
    video_core/undeclared_resource_access.cpp
    ../video_core/nx2_refused_shaders.cpp
    video_core/tcs_builtin_outputs.cpp
    ../video_core/shader_jobs.cpp
    video_core/texture_handle_program_depth.cpp
    video_core/texture_handle_program_stack.cpp
    video_core/storage_atomic_exchange64.cpp
    video_core/tess_indexed_attribute_load.cpp
    video_core/indexed_stores_direct_outputs.cpp
    video_core/spirv_declared_image_capabilities.cpp
    ../video_core/shader_stage_translation.cpp
    ../video_core/stage_cache.cpp)
target_sources(shader_translation_tests PRIVATE video_core/unreachable_software_hmma.cpp)
target_sources(shader_translation_tests PRIVATE video_core/unreached_code.cpp)
target_link_libraries(shader_translation_tests PRIVATE common shader_recompiler
    Catch2::Catch2WithMain Threads::Threads)
target_sources(shader_translation_tests PRIVATE video_core/storage_image_sampled_type.cpp)
target_sources(shader_translation_tests PRIVATE video_core/shader_call_recursion.cpp)
target_sources(shader_translation_tests PRIVATE video_core/shader_goto_statement_limit.cpp)
target_compile_definitions(shader_translation_tests PRIVATE
    SHADER_SWEEP_FIXTURES="${PROJECT_SOURCE_DIR}/tools/shader-sweep/fixtures")
target_sources(shader_translation_tests PRIVATE video_core/isberd_unhandled_fields.cpp)
add_test(NAME shader_translation_tests COMMAND shader_translation_tests)

if (TARGET vtx_shader_recompiler)
    add_executable(vtx_shader_tests video_core/vtx_shader.cpp)
    target_link_libraries(vtx_shader_tests PRIVATE vtx_shader_recompiler Catch2::Catch2WithMain)
    add_test(NAME vtx_shader_tests COMMAND vtx_shader_tests)
endif()

target_sources(shader_translation_tests PRIVATE video_core/shader_brx_track.cpp)
target_sources(shader_translation_tests PRIVATE video_core/shared_memory_outside_compute.cpp)

target_sources(shader_translation_tests PRIVATE video_core/texture_handle_shift_bound.cpp)
if (NOT ANDROID)
    target_sources(tests PRIVATE audio_core/sdl_sink_audio_ref.cpp
                                 input_common/dualsense_haptics.cpp
                                 input_common/joycon_subcommand_response.cpp
                                 input_common/rumble_mapping.cpp
                                 input_common/switch2_protocol.cpp)
    target_link_libraries(tests PRIVATE SDL3::SDL3)

    if (ENABLE_CUBEB AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_sources(tests PRIVATE audio_core/cubeb_alsa.cpp)
        target_link_libraries(tests PRIVATE cubeb::cubeb)
    endif()

    if (ENABLE_RENHDRUM)
        add_executable(renhdrum_tests input_common/renhdrum.cpp)
        target_link_libraries(renhdrum_tests PRIVATE input_common common renhdrum SDL3::SDL3
                                                    Catch2::Catch2WithMain)
        add_test(NAME renhdrum_tests COMMAND renhdrum_tests)
    endif()

    # Its own program, because it starts and stops SDL's joysticks.
    add_executable(two_controllers_tests
        core/scoped_system_test_context.cpp
        input_common/two_controllers.cpp
        ../lichii/util/controller_auto_assign.cpp)
    target_link_libraries(two_controllers_tests PRIVATE common core frontend_common hid_core
        input_common video_core
        SDL3::SDL3 Catch2::Catch2WithMain ${PLATFORM_LIBRARIES})
    # needed for vma
    if (NOT MSVC)
        target_compile_options(two_controllers_tests PRIVATE -Wno-conversion -Wno-unused-variable
            -Wno-unused-parameter -Wno-missing-field-initializers)
    endif()
    add_test(NAME two_controllers_tests COMMAND two_controllers_tests)

    add_executable(config_tests
        common/first_run_config.cpp
        common/online_speed.cpp
        common/recommended_settings.cpp
        common/resolution_scaling.cpp
        frontend_common/data_manager.cpp
        frontend_common/settings_transfer.cpp
        ../frontend_common/data_manager.cpp
        ../frontend_common/profile_import.cpp
        ../frontend_common/config.cpp
        ../frontend_common/recommended_settings.cpp
        ../frontend_common/settings_transfer.cpp)
    target_link_libraries(config_tests PRIVATE common SimpleIni::SimpleIni Catch2::Catch2WithMain
        ${PLATFORM_LIBRARIES})
    # Tests::InitializeTestLog, the same folder as the tests target's.
    target_compile_definitions(config_tests PRIVATE
        LICHII_TESTS_LOG_DIR="${CMAKE_CURRENT_BINARY_DIR}/test-log")
    add_test(NAME config_tests COMMAND config_tests)

    add_executable(profile_import_tests
        frontend_common/profile_import.cpp
        ../frontend_common/profile_import.cpp)
    target_link_libraries(profile_import_tests PRIVATE common SimpleIni::SimpleIni
        Catch2::Catch2WithMain ${PLATFORM_LIBRARIES})
    add_test(NAME profile_import_tests COMMAND profile_import_tests)

    # Its own program, because it stands in for SDL's hidapi.
    add_executable(joycon_driver_tests
        input_common/joycon_driver.cpp
        ../input_common/helpers/joycon_driver.cpp
        ../input_common/helpers/joycon_protocol/calibration.cpp
        ../input_common/helpers/joycon_protocol/common_protocol.cpp
        ../input_common/helpers/joycon_protocol/generic_functions.cpp
        ../input_common/helpers/joycon_protocol/irs.cpp
        ../input_common/helpers/joycon_protocol/nfc.cpp
        ../input_common/helpers/joycon_protocol/poller.cpp
        ../input_common/helpers/joycon_protocol/ringcon.cpp
        ../input_common/helpers/joycon_protocol/rumble.cpp)
    target_include_directories(joycon_driver_tests PRIVATE
        $<TARGET_PROPERTY:SDL3::SDL3,INTERFACE_INCLUDE_DIRECTORIES>)
    target_link_libraries(joycon_driver_tests PRIVATE common Catch2::Catch2WithMain)
    add_test(NAME joycon_driver_tests COMMAND joycon_driver_tests)
endif()

target_sources(shader_translation_tests PRIVATE video_core/isberd_register_index.cpp)

# Crashes on purpose for common/crash_record.cpp.
add_executable(crash_helper common/crash_helper.cpp)
target_link_libraries(crash_helper PRIVATE common ${PLATFORM_LIBRARIES})
target_compile_definitions(tests PRIVATE CRASH_HELPER="$<TARGET_FILE:crash_helper>")
add_dependencies(tests crash_helper)

# needed for vma
if (NOT MSVC)
    target_compile_options(tests PRIVATE
        $<$<COMPILE_LANGUAGE:C,CXX>:-Wno-conversion>
        $<$<COMPILE_LANGUAGE:C,CXX>:-Wno-unused-variable>
        $<$<COMPILE_LANGUAGE:C,CXX>:-Wno-unused-parameter>
        $<$<COMPILE_LANGUAGE:C,CXX>:-Wno-missing-field-initializers>)
endif()

# MEMBAR.CTA scope per stage.
target_sources(shader_translation_tests PRIVATE video_core/membar_cta_scope.cpp)
target_sources(shader_translation_tests PRIVATE video_core/texture_track_loop.cpp)
target_sources(shader_translation_tests PRIVATE video_core/texture_track_failure_cache.cpp)

if (LICHII_ENABLE_VTX_HLE)
    target_sources(tests PRIVATE
        nvn/ampere_direct_exec.cpp
        nvn/ampere_exec.cpp
        nvn/ampere_exec.h
        nvn/astc_gpu.cpp
        nvn/barrier_track.cpp
        nvn/bc_copy.cpp
        nvn/binding_repeats.cpp
        nvn/bridge.cpp
        nvn/command_stream.cpp
        nvn/compile_claims.cpp
        nvn/completion.cpp
        nvn/compute.cpp
        nvn/compute_legacy.cpp
        nvn/condition_lookahead.cpp
        nvn/condition_prefetch.cpp
        nvn/draw.cpp
        nvn/gpu_conversions.cpp
        nvn/gpu_writes.cpp
        nvn/handle_storage_memo.cpp
        nvn/hle_cmdbuf.cpp
        nvn/hle_cmdbuf_bind.cpp
        nvn/hle_core.cpp
        nvn/hle_device.cpp
        nvn/hle_dlss.cpp
        nvn/hle_native_image.cpp
        nvn/hle_queue.cpp
        nvn/hle_resources.cpp
        nvn/hle_rig.h
        nvn/hle_state.cpp
        nvn/hle_texture.cpp
        nvn/hle_window.cpp
        nvn/input_use.cpp
        nvn/lifecycle.cpp
        nvn/line_guard.cpp
        nvn/pass_state.cpp
        nvn/pending_write_index.cpp
        nvn/pipeline_cache.cpp
        nvn/pool_mirror.cpp
        nvn/present_pacing.cpp
        nvn/queue_sync.cpp
        nvn/recorder.cpp
        nvn/sampler_aniso.cpp
        nvn/screenshot.cpp
        nvn/sdk_device_info.cpp
        nvn/sdk_dlss_layout.cpp
        nvn/sdk_impl_table.cpp
        nvn/shaders.cpp
        nvn/shaders_position.cpp
        nvn/sparse_layout.cpp
        nvn/sparse_writes.cpp
        nvn/timestamps.cpp
        nvn/types.cpp
        nvn/uniform_snapshot.cpp
        nvn/untile_gpu.cpp
        nvn/upscale.cpp
        nvn/vulkan_fixture.h
        nvn/write_back.cpp
        video_core/vtx_device.cpp
    )
    target_link_libraries(tests PRIVATE vtx_shader_recompiler)
endif()
