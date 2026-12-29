//  Lista dos testes. O registro (registry.cpp) inclui este cabecalho dentro de extern "C"
//  e nao precisa saber mais nada sobre eles.
#ifndef TESTS_H
#define TESTS_H

#include "ctest_core.h"

// ---- instancia unica do xplatbase (ver prep-xplatbase/PLANO.md) -------------
// Os testes de instancia unica (um so pool de memoria, registro de threads e pool de tarefas
// para o host e os plugins) so valem com o xplatbase COMPARTILHADO: estatico
// (XPLATBASE_SHARED=OFF), cada modulo carrega a propria copia e a premissa nao existe. Ali eles
// aparecem como pulados, com o motivo, em vez de falhar. XPLATBASE_USE_SHARED vem do CMake
// (XPLATBASE_SHARED=ON) e do unittests.vcxproj (no Windows a biblioteca e sempre a DLL).
#ifdef XPLATBASE_USE_SHARED
#define SKIP_SE_XPLATBASE_STATIC(r) ((void)0)
#else
#define SKIP_SE_XPLATBASE_STATIC(r) T_SKIP((r), "static xplatbase in this build (XPLATBASE_SHARED=OFF): each module has its own copy -- the single instance only exists with the shared library")
#endif
void test_process_has_a_single_instance(TestResult* r);
void test_instance_comes_from_the_shared_library(TestResult* r);

// ---- pool de memoria --------------------------------------------------------
void test_counts_allocation_and_free(TestResult* r);
void test_writes_and_reads_a_large_block(TestResult* r);
void test_checks_the_mem_leak_watch_report(TestResult* r);

// ---- servidor: camada de rede (Core/appserver/src/net) --------------------------
void test_poll_wake(TestResult* r);
void test_poll_read_and_disarm(TestResult* r);
void test_poll_write_and_many(TestResult* r);

// ---- servidor: parser HTTP (Core/appserver/src/http) ---------------------------
void test_one_byte_chunks(TestResult* r);
void test_pipelining_in_order(TestResult* r);
void test_large_body_in_memory(TestResult* r);
void test_large_body_goes_to_disk(TestResult* r);
void test_body_save_moves_the_file(TestResult* r);
void test_limits_and_errors(TestResult* r);
void test_destroy_midway_deletes_temporary(TestResult* r);

// ---- servidor: reator (Core/appserver/src/net/net_server.c) ------------------
void test_echo_in_order(TestResult* r);
void test_connections_without_thread(TestResult* r);
void test_pause_and_resume(TestResult* r);
void test_client_that_does_not_read_is_dropped(TestResult* r);
void test_closes_idle(TestResult* r);
void test_inline_with_one_client(TestResult* r);
void test_parallel_under_contention(TestResult* r);
void test_light_contention_stays_in_reactor(TestResult* r);
void test_many_clients_use_the_pool(TestResult* r);
void test_lane_on_demand_and_reuse(TestResult* r);
void test_idle_does_not_wake(TestResult* r);
void test_sends_file(TestResult* r);
void test_sends_file_to_stalled_client(TestResult* r);
void test_concurrent_files(TestResult* r);

// ---- servidor: WebSocket incremental e topicos ----------------------------
void test_split_and_joined_frames(TestResult* r);
void test_fragmented_ping_and_close(TestResult* r);
void test_retained_and_live_topic(TestResult* r);
void test_topic_subscribers_without_thread(TestResult* r);
void test_slow_route_learned(TestResult* r);
void test_economy_profile_and_jobs(TestResult* r);
void test_sse_few_subscribers_without_lane(TestResult* r);
void test_sse_lanes_order_and_all(TestResult* r);
void test_sse_lanes_subscribers_leave(TestResult* r);
void test_sse_lanes_two_publishers(TestResult* r);
void test_static_file_range(TestResult* r);
void test_static_file_conditional(TestResult* r);

// ---- fronteiras entre camadas (le os fontes): servidor e midia --------------
void test_boundaries_between_layers(TestResult* r);
void test_media_layers(TestResult* r);

// ---- pool de tarefas --------------------------------------------------------
void test_runs_all_tasks(TestResult* r);

// ---- pipeline de midia (vieram do webmtest, mkvtest e gwtest) ---------------
void test_webm_roundtrip_vp9(TestResult* r);
void test_webm_roundtrip_av1(TestResult* r);
void test_gateway_dash_vp9(TestResult* r);
void test_gateway_hls_h264(TestResult* r);
void test_gateway_memory_does_not_grow(TestResult* r);

// ---- video: tempos do MP4, copia sem recodificar, manifestos, sessao --------
void test_times_regular_file(TestResult* r);
void test_times_cut_file(TestResult* r);
void test_times_late_audio(TestResult* r);
void test_mp4_copy_with_b_frames(TestResult* r);
void test_hls_copy_starts_at_zero(TestResult* r);
void test_hls_cut_reencodes(TestResult* r);
void test_hls_late_audio_gets_silence(TestResult* r);
void test_dash_late_audio_and2997(TestResult* r);
void test_manifests2997(TestResult* r);
void test_hls_h265_init_and_codec(TestResult* r);
void test_h264_codec_per_resolution(TestResult* r);
void test_session_keeps_formats(TestResult* r);
void test_hls_last_segment_is_not_tiny(TestResult* r);
void test_hls_cut_copy_tells_to_start_later(TestResult* r);
void test_hls_cut_only_first_group(TestResult* r);
void test_hls_target_covers_long_segment(TestResult* r);
void test_dash_vp9_last_segment_is_not_tiny(TestResult* r);
void test_hls_cut_only_first_group_h265(TestResult* r);
void test_decodes_h265_with_b_frames(TestResult* r);
void test_decodes_vp8(TestResult* r);
void test_vp8_starts_at_keyframe(TestResult* r);
void test_damaged_vp8(TestResult* r);
void test_webm_vp8(TestResult* r);
void test_dash_av1_segments_follow_the_target(TestResult* r);
void test_default_uses_a_format_everyone_accepts(TestResult* r);
void test_cut_file_whole_timeline(TestResult* r);
void test_hls_h265_segments_follow_the_target(TestResult* r);
void test_hls_cut_h265_b_frames_clean_splice(TestResult* r);

// ---- protocolo de video WebRTC continuo (Etapas 02 a 14 do plano) ---------
void test_contracts_session_and_directions(TestResult* r);
void test_contracts_zero_transcode(TestResult* r);
void test_contracts_data_channel_sync(TestResult* r);
void test_camera_capture_cycle_and_drop(TestResult* r);
void test_sfu_rooms_and_roles(TestResult* r);
void test_sfu_automatic_recovery_backoff(TestResult* r);
void test_sfu_fixed_slots_and_caller_connection(TestResult* r);
void test_sfu_backoff_without_overflow_and_jitter(TestResult* r);
void test_adaptive_quality_hysteresis(TestResult* r);
void test_simulcast_and_svc_layer_selection(TestResult* r);
void test_data_channel_timeline_sync(TestResult* r);
void test_automatic_admission_and_moderation(TestResult* r);
void test_contracts_session_transitions(TestResult* r);
void test_contracts_profile_and_level(TestResult* r);
void test_contracts_repackaging_and_sps(TestResult* r);
void test_camera_queue_across_threads(TestResult* r);
void test_quality_high_rtt_and_branches(TestResult* r);
void test_data_channel_full_queue_and_single_delivery(TestResult* r);
void test_admission_slots_kicked_and_demoted(TestResult* r);
void test_sfu_router_forwards_and_moderates(TestResult* r);
void test_file_metadata_on_timeline(TestResult* r);
void test_room_coordinator_lifecycle(TestResult* r);
void test_attach_and_detach(TestResult* r);
void test_config_from_caller_not_environment(TestResult* r);
void test_simulcast_announced_layers_and_switch(TestResult* r);

// ---- orquestracao do processamento (Core/MediaGateway/fragmenter) ---------------
void test_ladder_fits_the_source(TestResult* r);
void test_default_bitrate(TestResult* r);
void test_default_profile(TestResult* r);
void test_default_raw_source(TestResult* r);
void test_default_file(TestResult* r);
void test_default_camera_choice(TestResult* r);
void test_default_camera_requested(TestResult* r);
void test_default_encoder_order(TestResult* r);
void test_default_live_settings(TestResult* r);
void test_default_camera_jpeg(TestResult* r);
void test_source_plan(TestResult* r);
void test_hls_records_result_in_session(TestResult* r);
void test_cancel_does_not_publish(TestResult* r);
void test_one_per_session_and_missing_source(TestResult* r);
void test_single_file(TestResult* r);
void test_folder_ready_for_new_source(TestResult* r);

// ---- dependem de hardware (pulam sozinhos onde nao houver) ------------------
void test_hardware_encoder_h264(TestResult* r);
void test_decodes_what_the_encoder_produced(TestResult* r);

// ---- instancia unica vista de fora (carregando modulos) --------------------
void test_shared_module_uses_the_same_pool(TestResult* r);
void test_shared_module_same_threads(TestResult* r);
void test_duplicate_is_reported(TestResult* r);
void test_host_sees_the_second_instance(TestResult* r);
void test_growth_warns_only_when_the_floor_stays_up(TestResult* r);
void test_lines_of_a_sink_carry_the_memory(TestResult* r);

void test_load_unload_cycle(TestResult* r);

void test_module_uses_the_same_task_pool(TestResult* r);

// ---- ida e volta por codec -------------------------------------------------
void test_round_trip_h264(TestResult* r);
void test_round_trip_h265(TestResult* r);
void test_round_trip_vp9(TestResult* r);
void test_round_trip_av1(TestResult* r);
void test_requested_keyframe_h264(TestResult* r);
void test_requested_keyframe_h265(TestResult* r);
void test_requested_keyframe_vp9(TestResult* r);
void test_requested_keyframe_av1(TestResult* r);
void test_requested_keyframe_h264_hw(TestResult* r);
void test_requested_keyframe_h265_hw(TestResult* r);
void test_rate_change_h264(TestResult* r);
void test_rate_change_h264_hw(TestResult* r);
void test_live_rate_h264(TestResult* r);
void test_open_close_hw_in_threads_h264(TestResult* r);
void test_encodes_opus(TestResult* r);

// ---- transicao entre codecs no gateway -------------------------------------
void test_alternate_codec(TestResult* r);
void test_alternate_resolution_and_fps(TestResult* r);
void test_alternate_input(TestResult* r);

// ---- codec carregado em tempo de execucao ----------------------------------
void test_is_loaded(TestResult* r);
void test_uses_the_host_pool(TestResult* r);
void test_not_unloaded_while_in_use(TestResult* r);
void test_unload_and_reload(TestResult* r);
void test_first_use_together(TestResult* r);
void test_codec_copied_later(TestResult* r);
void test_blocked_codec(TestResult* r);
void test_many_uses_and_owners(TestResult* r);
void test_unload_beside_openings(TestResult* r);
void test_every_module_unloads(TestResult* r);
void test_aac_comes_from_the_registry(TestResult* r);

// ---- medicao com video real (pula se o arquivo nao estiver na maquina) -----
void test_h264_threads(TestResult* r);

void test_all_codecs(TestResult* r);

void test_sweep(TestResult* r);

// ---- entrada ruim: MP4 truncado ou corrompido (test_bad_mp4.c) ------------
void test_truncated(TestResult* r);
void test_corrupted(TestResult* r);
void test_failed_read_becomes_error(TestResult* r);
void test_dash_vp9_does_not_keep_the_whole_source(TestResult* r);
void test_full_disk_does_not_publish(TestResult* r);
void test_real_file_size_limit(TestResult* r);
void test_received_frames_mp4(TestResult* r);
void test_received_frames_hls(TestResult* r);
void test_received_frames_cases(TestResult* r);
void test_continuous_parts_without_gap(TestResult* r);
void test_continuous_resolution_change(TestResult* r);
void test_resolution_changes_one_file(TestResult* r);
void test_track_without_encoder_does_not_publish(TestResult* r);
void test_text_with_quotes_and_controls(TestResult* r);
void test_long_text_does_not_crash(TestResult* r);
void test_delete_waits_for_the_job(TestResult* r);
void test_two_independent_libraries(TestResult* r);
void test_concurrent_edits_keep_every_field(TestResult* r);
void test_read_during_write_sees_the_whole_file(TestResult* r);
void test_crashed_job_comes_back_as_error(TestResult* r);
void test_shutdown_cancels_and_waits_for_jobs(TestResult* r);
void test_bandwidth_covers_the_peak(TestResult* r);
void test_dash_bandwidth_covers_the_peak(TestResult* r);
void test_mp4_above4_gb(TestResult* r);
void test_from_the_source_bitrate(TestResult* r);
void test_default_resolutions_and_original(TestResult* r);
void test_source4_k(TestResult* r);
void test_factor_per_codec(TestResult* r);
void test_portrait_video(TestResult* r);
void test_dash_vp9_above1080p_keeps_in_segments(TestResult* r);
void test_round_trip_lc(TestResult* r);
void test_round_trip_he(TestResult* r);
void test_two_renditions_in_the_hls_ladder(TestResult* r);
void test_in_sync_with_the_video(TestResult* r);
void test_copies_when_it_fits(TestResult* r);
void test_two_renditions_in_dash(TestResult* r);
void test_source_with_other_audio_warns(TestResult* r);
void test_hls_cut_does_not_depend_on_video_latency(TestResult* r);
void test_upload_webm_vp9_opus_becomes_hls(TestResult* r);
void test_upload_webm_vp8_without_audio(TestResult* r);
void test_bad_webm_upload_refused(TestResult* r);
void test_opus_round_trip(TestResult* r);
void test_recording_with_opus_becomes_aac(TestResult* r);
void test_file_opus_to_web_rtc(TestResult* r);
void test_hls_timescale90000(TestResult* r);
void test_hls_segment_on_target(TestResult* r);
void test_composition_of_two_sources(TestResult* r);
void test_camera_shared(TestResult* r);
void test_camera_late_reader(TestResult* r);
void test_camera_key_frame(TestResult* r);
void test_camera_replaced(TestResult* r);
void test_camera_threads(TestResult* r);
void test_stream_with_test_source(TestResult* r);
void test_stop_and_switch_repeatedly(TestResult* r);
void test_refuses_wrong_requests(TestResult* r);
void test_live_real_camera(TestResult* r);

// Regressao do protocolo e ciclo de vida (17/10/2026).
void test_headers_are_case_insensitive(TestResult* r);
void test_query_with_slash(TestResult* r);
void test_strict_content_length(TestResult* r);
void test_duplicate_content_length(TestResult* r);
void test_refuses_transfer_encoding(TestResult* r);
void test_invalid_start_line_and_headers(TestResult* r);
void test_lowercase_headers_and_query(TestResult* r);
void test_refuses_framing_without_handler(TestResult* r);
void test_parser_error_respects_pipeline(TestResult* r);
void test_head_and_options_without_handler(TestResult* r);
void test_method_and_version_refused(TestResult* r);
void test_destroy_and_restart(TestResult* r);

void test_start_requires_persisted_state(TestResult* r);
void test_atomic_end_and_in_partial_result_on_failure(TestResult* r);
void test_journal_recovers_without_faking_success(TestResult* r);
void test_failed_clone_does_not_publish_incomplete_session(TestResult* r);
void test_failed_adoption_keeps_both_videos(TestResult* r);
void test_failed_final_swap_recovers_journal(TestResult* r);
void test_final_metadata_failure_sends_in_done(TestResult* r);
void test_disk_space(TestResult* r);
void test_disk_orphan_temporaries(TestResult* r);
void test_disk_body_refused(TestResult* r);
void test_disk_guard_minimum(TestResult* r);
void test_disk_library_limit(TestResult* r);

// ---- media process: channel and supervisor (Core/appserver/src/ipc) ----
void test_ipc_framing(TestResult* r);
void test_ipc_peer_gone(TestResult* r);
void test_ipc_stalled_reader(TestResult* r);
void test_supervisor_starts_and_stops(TestResult* r);
void test_supervisor_restart_on_crash(TestResult* r);
void test_supervisor_restart_on_hang(TestResult* r);
void test_supervisor_dies_with_server(TestResult* r);
void test_supervisor_missing_executable(TestResult* r);
void test_incident_files(TestResult* r);
void test_supervisor_leaves_record(TestResult* r);
void test_link_incident(TestResult* r);
void test_link_encoder_fails(TestResult* r);
void test_link_close_listing(TestResult* r);
void test_link_removes_codec(TestResult* r);
void test_link_default_codec(TestResult* r);
void test_link_removes_stuck_codec(TestResult* r);
void test_prepare_ended_by_removal(TestResult* r);
// ---- media work through media_link, in both modes ----
void test_link_same_output(TestResult* r);
void test_link_orders(TestResult* r);
void test_link_sink(TestResult* r);
void test_link_reopens(TestResult* r);
void test_link_camera(TestResult* r);
void test_link_nothing_left(TestResult* r);
void test_link_stuck(TestResult* r);
void test_link_recording_continues(TestResult* r);
void test_prepare_starts_over(TestResult* r);
void test_prepare_crash_limit(TestResult* r);
void test_prepare_probe(TestResult* r);
void test_prepare_live_starts_over(TestResult* r);
void test_live_playlist_after_restart(TestResult* r);
void test_rtp_continuity(TestResult* r);

#endif
