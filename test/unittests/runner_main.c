//  Executor dos testes em C, para o Linux (e para rodar na linha de comando no Windows).
//
//  Os MESMOS arquivos .c dos testes rodam nas duas plataformas. O que muda e so quem os
//  chama: no Windows, o registry.cpp entrega os casos ao Gerenciador de Testes do Visual
//  Studio; aqui, este executor os roda direto. Nenhuma logica de teste vive nos dois lugares.
//
//  Uso:
//    unittests            -> roda todos
//    unittests <nome>     -> roda so aquele caso (e assim que o CTest registra um por um)
//    unittests --list    -> imprime os nomes

#include "tests.h"
#include "gw_path.h"
#include <stdio.h>
#include <string.h>

// Codigo de saida de caso pulado: o CTest o reconhece por SKIP_RETURN_CODE (CMakeLists).
#define RUNNER_SKIPPED 77

typedef struct { const char* name; void (*fn)(TestResult*); } Caso;

static const Caso CASES[] = {
    { "Session.StartRequiresPersistedState", test_start_requires_persisted_state },
    { "Session.AtomicEndAndNoPartialResultOnFailure", test_atomic_end_and_in_partial_result_on_failure },
    { "Session.JournalRecoversWithoutFakingSuccess", test_journal_recovers_without_faking_success },
    { "Session.FailedCloneDoesNotPublishIncompleteSession", test_failed_clone_does_not_publish_incomplete_session },
    { "Session.FailedAdoptionKeepsBothVideos", test_failed_adoption_keeps_both_videos },
    { "Session.FailedFinalSwapRecoversJournal", test_failed_final_swap_recovers_journal },
    { "Orchestration.FinalMetadataFailureSendsNoDone", test_final_metadata_failure_sends_in_done },
    { "HttpParser.HeadersAreCaseInsensitive", test_headers_are_case_insensitive },
    { "HttpParser.QueryWithSlash", test_query_with_slash },
    { "HttpParser.StrictContentLength", test_strict_content_length },
    { "HttpParser.DuplicateContentLength", test_duplicate_content_length },
    { "HttpParser.RefusesTransferEncoding", test_refuses_transfer_encoding },
    { "HttpParser.InvalidStartLineAndHeaders", test_invalid_start_line_and_headers },
    { "HttpRegressions.LowercaseHeadersAndQuery", test_lowercase_headers_and_query },
    { "HttpRegressions.RefusesFramingWithoutHandler", test_refuses_framing_without_handler },
    { "HttpRegressions.ParserErrorRespectsPipeline", test_parser_error_respects_pipeline },
    { "HttpRegressions.HeadAndOptionsWithoutHandler", test_head_and_options_without_handler },
    { "HttpRegressions.MethodAndVersionRefused", test_method_and_version_refused },
    { "Lifecycle.DestroyAndRestart", test_destroy_and_restart },
    { "SingleInstance.ProcessHasASingleInstance",          test_process_has_a_single_instance },
    { "SingleInstance.InstanceComesFromTheSharedLibrary",        test_instance_comes_from_the_shared_library },
    { "MemoryPool.CountsAllocationAndFree",       test_counts_allocation_and_free },
    { "MemoryPool.WritesAndReadsALargeBlock",               test_writes_and_reads_a_large_block },
    { "MemoryPool.ChecksTheMemLeakWatchReport",       test_checks_the_mem_leak_watch_report },
    { "NetworkServer.PollWake",                          test_poll_wake },
    { "NetworkServer.PollReadAndDisarm",                  test_poll_read_and_disarm },
    { "NetworkServer.PollWriteAndMany",                   test_poll_write_and_many },
    { "HttpParser.OneByteChunks", test_one_byte_chunks },
    { "HttpParser.PipeliningInOrder", test_pipelining_in_order },
    { "HttpParser.LargeBodyInMemory", test_large_body_in_memory },
    { "HttpParser.LargeBodyGoesToDisk", test_large_body_goes_to_disk },
    { "HttpParser.BodySaveMovesTheFile", test_body_save_moves_the_file },
    { "HttpParser.LimitsAndErrors", test_limits_and_errors },
    { "HttpParser.DestroyMidwayDeletesTemporary", test_destroy_midway_deletes_temporary },
    { "Reactor.EchoInOrder", test_echo_in_order },
    { "Reactor.ConnectionsWithoutThread", test_connections_without_thread },
    { "Reactor.PauseAndResume", test_pause_and_resume },
    { "Reactor.ClientThatDoesNotReadIsDropped", test_client_that_does_not_read_is_dropped },
    { "Reactor.ClosesIdle", test_closes_idle },
    { "Reactor.InlineWithOneClient", test_inline_with_one_client },
    { "Reactor.ParallelUnderContention", test_parallel_under_contention },
    { "Reactor.LightContentionStaysInReactor", test_light_contention_stays_in_reactor },
    { "Reactor.ManyClientsUseThePool", test_many_clients_use_the_pool },
    { "Reactor.LaneOnDemandAndReuse", test_lane_on_demand_and_reuse },
    { "Reactor.IdleDoesNotWake", test_idle_does_not_wake },
    { "Reactor.SendsFile", test_sends_file },
    { "Reactor.SendsFileToStalledClient", test_sends_file_to_stalled_client },
    { "Reactor.ConcurrentFiles", test_concurrent_files },
    { "WebSocketAndTopics.SplitAndJoinedFrames", test_split_and_joined_frames },
    { "WebSocketAndTopics.FragmentedPingAndClose", test_fragmented_ping_and_close },
    { "WebSocketAndTopics.RetainedAndLiveTopic", test_retained_and_live_topic },
    { "WebSocketAndTopics.TopicSubscribersWithoutThread", test_topic_subscribers_without_thread },
    { "WebSocketAndTopics.SlowRouteLearned", test_slow_route_learned },
    { "WebSocketAndTopics.EconomyProfileAndJobs", test_economy_profile_and_jobs },
    { "WebSocketAndTopics.SseFewSubscribersWithoutLane", test_sse_few_subscribers_without_lane },
    { "WebSocketAndTopics.SseLanesOrderAndAll", test_sse_lanes_order_and_all },
    { "WebSocketAndTopics.SseLanesSubscribersLeave", test_sse_lanes_subscribers_leave },
    { "WebSocketAndTopics.SseLanesTwoPublishers", test_sse_lanes_two_publishers },
    { "StaticFiles.StaticFileRange", test_static_file_range },
    { "StaticFiles.StaticFileConditional", test_static_file_conditional },
    { "Architecture.BoundariesBetweenLayers", test_boundaries_between_layers },
    { "Architecture.MediaLayers", test_media_layers },
    { "TaskPool.RunsAllTasks",               test_runs_all_tasks },
    { "Pipeline.WebmRoundtripVp9",                         test_webm_roundtrip_vp9 },
    { "Pipeline.WebmRoundtripAv1",                         test_webm_roundtrip_av1 },
    { "Pipeline.GatewayDashVp9",                           test_gateway_dash_vp9 },
    { "Pipeline.GatewayHlsH264",                           test_gateway_hls_h264 },
    { "Pipeline.GatewayMemoryDoesNotGrow",                  test_gateway_memory_does_not_grow },
    { "Video.TimesRegularFile",                          test_times_regular_file },
    { "Video.TimesCutFile",                        test_times_cut_file },
    { "Video.TimesLateAudio",                         test_times_late_audio },
    { "Video.Mp4CopyWithBFrames",                         test_mp4_copy_with_b_frames },
    { "Video.HlsCopyStartsAtZero",                        test_hls_copy_starts_at_zero },
    { "Video.HlsCutReencodes",                        test_hls_cut_reencodes },
    { "Video.HlsLateAudioGetsSilence",               test_hls_late_audio_gets_silence },
    { "Video.DashLateAudioAnd2997",                      test_dash_late_audio_and2997 },
    { "Video.Manifests2997",                              test_manifests2997 },
    { "Video.HlsH265InitAndCodec",                           test_hls_h265_init_and_codec },
    { "Video.H264CodecPerResolution",                       test_h264_codec_per_resolution },
    { "Video.SessionKeepsFormats",                        test_session_keeps_formats },
    { "Video.HlsLastSegmentIsNotTiny",           test_hls_last_segment_is_not_tiny },
    { "Video.HlsCutCopyTellsToStartLater",           test_hls_cut_copy_tells_to_start_later },
    { "Video.HlsCutOnlyFirstGroup",                   test_hls_cut_only_first_group },
    { "Video.HlsTargetCoversLongSegment",                 test_hls_target_covers_long_segment },
    { "Video.DashVp9LastSegmentIsNotTiny",       test_dash_vp9_last_segment_is_not_tiny },
    { "Video.HlsCutOnlyFirstGroupH265",               test_hls_cut_only_first_group_h265 },
    { "Video.DecodesH265WithBFrames",                       test_decodes_h265_with_b_frames },
    { "Video.DecodesVp8", test_decodes_vp8 },
    { "Video.Vp8StartsAtKeyframe", test_vp8_starts_at_keyframe },
    { "Video.DamagedVp8", test_damaged_vp8 },
    { "Video.WebmVp8", test_webm_vp8 },
    { "Video.HlsTimescale90000", test_hls_timescale90000 },
    { "Video.HlsSegmentOnTarget", test_hls_segment_on_target },
    { "Video.CompositionOfTwoSources", test_composition_of_two_sources },
    { "Video.DashAv1SegmentsFollowTheTarget",                 test_dash_av1_segments_follow_the_target },
    { "Video.DefaultUsesAFormatEveryoneAccepts",              test_default_uses_a_format_everyone_accepts },
    { "Video.CutFileWholeTimeline",                     test_cut_file_whole_timeline },
    { "Video.HlsH265SegmentsFollowTheTarget",                 test_hls_h265_segments_follow_the_target },
    { "Video.HlsCutH265BFramesCleanSplice",         test_hls_cut_h265_b_frames_clean_splice },
    { "RealtimeVideo.ContractsSessionAndDirections",                    test_contracts_session_and_directions },
    { "RealtimeVideo.ContractsZeroTranscode",                      test_contracts_zero_transcode },
    { "RealtimeVideo.ContractsDataChannelSync",                    test_contracts_data_channel_sync },
    { "RealtimeVideo.CameraCaptureCycleAndDrop",        test_camera_capture_cycle_and_drop },
    { "RealtimeVideo.SfuRoomsAndRoles",              test_sfu_rooms_and_roles },
    { "RealtimeVideo.SfuAutomaticRecoveryBackoff",    test_sfu_automatic_recovery_backoff },
    { "RealtimeVideo.SfuFixedSlotsAndCallerConnection",   test_sfu_fixed_slots_and_caller_connection },
    { "RealtimeVideo.SfuBackoffWithoutOverflowAndJitter",     test_sfu_backoff_without_overflow_and_jitter },
    { "RealtimeVideo.AdaptiveQualityHysteresis",       test_adaptive_quality_hysteresis },
    { "RealtimeVideo.SimulcastAndSvcLayerSelection",        test_simulcast_and_svc_layer_selection },
    { "RealtimeVideo.DataChannelTimelineSync",   test_data_channel_timeline_sync },
    { "RealtimeVideo.AutomaticAdmissionAndModeration",       test_automatic_admission_and_moderation },
    { "RealtimeVideo.ContractsSessionTransitions", test_contracts_session_transitions },
    { "RealtimeVideo.ContractsProfileAndLevel", test_contracts_profile_and_level },
    { "RealtimeVideo.ContractsRepackagingAndSps", test_contracts_repackaging_and_sps },
    { "RealtimeVideo.CameraQueueAcrossThreads", test_camera_queue_across_threads },
    { "RealtimeVideo.QualityHighRttAndBranches", test_quality_high_rtt_and_branches },
    { "RealtimeVideo.SimulcastAnnouncedLayersAndSwitch", test_simulcast_announced_layers_and_switch },
    { "RealtimeVideo.DataChannelFullQueueAndSingleDelivery", test_data_channel_full_queue_and_single_delivery },
    { "RealtimeVideo.AdmissionSlotsKickedAndDemoted", test_admission_slots_kicked_and_demoted },
    { "RealtimeVideo.SfuRouterForwardsAndModerates", test_sfu_router_forwards_and_moderates },
    { "RealtimeVideo.FileMetadataOnTimeline", test_file_metadata_on_timeline },
    { "RealtimeVideo.RoomCoordinatorLifecycle", test_room_coordinator_lifecycle },
    { "RealtimeVideo.AttachAndDetach", test_attach_and_detach },
    { "RealtimeVideo.ConfigFromCallerNotEnvironment", test_config_from_caller_not_environment },
    { "Orchestration.LadderFitsTheSource", test_ladder_fits_the_source },
    { "Defaults.BitrateByCodecSizeAndRate", test_default_bitrate },
    { "Defaults.ProfileInheritsAndLimits", test_default_profile },
    { "Defaults.RawSourceBecomesMp4H264", test_default_raw_source },
    { "Defaults.FileIsCopiedOrReduced", test_default_file },
    { "Defaults.CameraModeChoice", test_default_camera_choice },
    { "Defaults.CameraModeRequested", test_default_camera_requested },
    { "Defaults.EncoderOrder", test_default_encoder_order },
    { "Defaults.LiveSettings", test_default_live_settings },
    { "Defaults.CameraJpeg", test_default_camera_jpeg },
    { "Disk.SpaceOfAFolder", test_disk_space },
    { "Disk.OrphanTemporariesRemoved", test_disk_orphan_temporaries },
    { "Disk.BodyRefusedWithoutSpace", test_disk_body_refused },
    { "Disk.GuardMinimumFree", test_disk_guard_minimum },
    { "Disk.LibraryLimit", test_disk_library_limit },
    { "Ipc.FramingRoundTrip", test_ipc_framing },
    { "Ipc.PeerGone", test_ipc_peer_gone },
    { "Ipc.StalledReaderDoesNotBlock", test_ipc_stalled_reader },
    { "Supervisor.StartsAndStops", test_supervisor_starts_and_stops },
    { "Supervisor.RestartOnCrash", test_supervisor_restart_on_crash },
    { "Supervisor.RestartOnHang", test_supervisor_restart_on_hang },
    { "Supervisor.DiesWithServer", test_supervisor_dies_with_server },
    { "Supervisor.MissingExecutable", test_supervisor_missing_executable },
    { "Supervisor.IncidentFiles", test_incident_files },
    { "Supervisor.LeavesRecord", test_supervisor_leaves_record },
    { "MediaLink.IncidentTellsSessions", test_link_incident },
    { "MediaLink.EncoderFails", test_link_encoder_fails },
    { "MediaLink.CloseWhileListing", test_link_close_listing },
    { "MediaLink.RemovesACodec", test_link_removes_codec },
    { "MediaLink.DefaultCodecFromTheStart", test_link_default_codec },
    { "MediaLink.RemovesAStuckCodec", test_link_removes_stuck_codec },
    { "MediaLink.SameOutputInBothModes", test_link_same_output },
    { "MediaLink.Orders", test_link_orders },
    { "MediaLink.RecordsAndDecodes", test_link_sink },
    { "MediaLink.ReopensAfterFall", test_link_reopens },
    { "MediaLink.Camera", test_link_camera },
    { "MediaLink.NothingLeft", test_link_nothing_left },
    { "MediaLink.StuckSource", test_link_stuck },
    { "MediaLink.RecordingContinues", test_link_recording_continues },
    { "Prepare.StartsOverAfterFall", test_prepare_starts_over },
    { "Prepare.CrashLimit", test_prepare_crash_limit },
    { "Prepare.ReadsFilesAndDevices", test_prepare_probe },
    { "Prepare.LiveStartsOver", test_prepare_live_starts_over },
    { "Prepare.EndedByRemoval", test_prepare_ended_by_removal },
    { "Camera.OneCaptureForAll", test_camera_shared },
    { "Camera.LateReader", test_camera_late_reader },
    { "Camera.StartsAtKeyFrame", test_camera_key_frame },
    { "Camera.ReplacedWhenItStops", test_camera_replaced },
    { "Camera.OpenAndCloseInThreads", test_camera_threads },
    { "Live.PlaylistAfterRestart", test_live_playlist_after_restart },
    { "Rtp.ContinuityAcrossRestart", test_rtp_continuity },
    { "Orchestration.SourcePlan", test_source_plan },
    { "Orchestration.HlsRecordsResultInSession", test_hls_records_result_in_session },
    { "Orchestration.CancelDoesNotPublish", test_cancel_does_not_publish },
    { "Orchestration.OnePerSessionAndMissingSource", test_one_per_session_and_missing_source },
    { "Orchestration.SingleFile", test_single_file },
    { "Orchestration.FolderReadyForNewSource", test_folder_ready_for_new_source },
    { "Hardware.HardwareEncoderH264",                  test_hardware_encoder_h264 },
    { "Hardware.DecodesWhatTheEncoderProduced",          test_decodes_what_the_encoder_produced },
    { "Hardware.LiveRealCamera",                        test_live_real_camera },
    { "Live.StreamWithTestSource",                  test_stream_with_test_source },
    { "Live.StopAndSwitchRepeatedly",                            test_stop_and_switch_repeatedly },
    { "Live.RefusesWrongRequests",                        test_refuses_wrong_requests },
    { "Codecs.RoundTripH264",                                    test_round_trip_h264 },
    { "Codecs.RoundTripH265",                                    test_round_trip_h265 },
    { "Codecs.RoundTripVp9",                                     test_round_trip_vp9 },
    { "Codecs.RoundTripAv1",                                     test_round_trip_av1 },
    { "Codecs.RequestedKeyframeH264",                            test_requested_keyframe_h264 },
    { "Codecs.RequestedKeyframeH265",                            test_requested_keyframe_h265 },
    { "Codecs.RequestedKeyframeVp9",                             test_requested_keyframe_vp9 },
    { "Codecs.RequestedKeyframeAv1",                             test_requested_keyframe_av1 },
    { "Codecs.RequestedKeyframeH264Hw",                          test_requested_keyframe_h264_hw },
    { "Codecs.RequestedKeyframeH265Hw",                          test_requested_keyframe_h265_hw },
    { "Codecs.RateChangeH264",                                 test_rate_change_h264 },
    { "Codecs.RateChangeH264Hw",                               test_rate_change_h264_hw },
    { "Codecs.LiveRateH264",                                   test_live_rate_h264 },
    { "Codecs.OpenCloseHwInThreadsH264",                        test_open_close_hw_in_threads_h264 },
    { "Codecs.EncodesOpus",                                       test_encodes_opus },
    { "GatewayMatrix.AlternateCodec",                              test_alternate_codec },
    { "GatewayMatrix.AlternateResolutionAndFps",                      test_alternate_resolution_and_fps },
    { "GatewayMatrix.AlternateInput",                            test_alternate_input },
    { "Plugins.IsLoaded",                                       test_is_loaded },
    { "Plugins.UsesTheHostPool",                                  test_uses_the_host_pool },
    { "Plugins.NotUnloadedWhileInUse",                                     test_not_unloaded_while_in_use },
    { "Plugins.UnloadAndReload",                                test_unload_and_reload },
    { "Plugins.FirstUseTogether", test_first_use_together },
    { "Plugins.CodecCopiedLater", test_codec_copied_later },
    { "Plugins.BlockedCodec", test_blocked_codec },
    { "Plugins.ManyUsesAndOwners", test_many_uses_and_owners },
    { "Plugins.UnloadBesideOpenings", test_unload_beside_openings },
    { "Plugins.EveryModuleUnloads", test_every_module_unloads },
    { "Plugins.AacComesFromTheRegistry",        test_aac_comes_from_the_registry },
    { "Bench.H264Threads",                              test_h264_threads },
    { "Bench.AllCodecs",                             test_all_codecs },
    { "Bench.Sweep",                               test_sweep },
    { "InstanceAcrossModules.SharedModuleUsesTheSamePool",  test_shared_module_uses_the_same_pool },
    { "InstanceAcrossModules.SharedModuleSameThreads", test_shared_module_same_threads },
    { "InstanceAcrossModules.ModuleUsesTheSameTaskPool",      test_module_uses_the_same_task_pool },
    { "InstanceAcrossModules.DuplicateIsReported",             test_duplicate_is_reported },
    { "InstanceAcrossModules.HostSeesTheSecondInstance",       test_host_sees_the_second_instance },
    { "MemoryLog.GrowthWarnsOnlyWhenTheFloorStaysUp",          test_growth_warns_only_when_the_floor_stays_up },
    { "MemoryLog.LinesOfASinkCarryTheMemory",                  test_lines_of_a_sink_carry_the_memory },
    { "InstanceAcrossModules.LoadUnloadCycle",           test_load_unload_cycle },
    { "BadMp4.Truncated", test_truncated },
    { "BadMp4.Corrupted", test_corrupted },
    { "BadMp4.FailedReadBecomesError", test_failed_read_becomes_error },
    { "Memory.DashVp9DoesNotKeepTheWholeSource", test_dash_vp9_does_not_keep_the_whole_source },
    { "Recording.FullDiskDoesNotPublish", test_full_disk_does_not_publish },
    { "Recording.RealFileSizeLimit", test_real_file_size_limit },
    { "Recording.ReceivedFramesMp4", test_received_frames_mp4 },
    { "Recording.ReceivedFramesHls", test_received_frames_hls },
    { "Recording.ReceivedFramesCases", test_received_frames_cases },
    { "Recording.ContinuousPartsWithoutGap", test_continuous_parts_without_gap },
    { "Recording.ContinuousResolutionChange", test_continuous_resolution_change },
    { "Recording.ResolutionChangesOneFile", test_resolution_changes_one_file },
    { "Output.TrackWithoutEncoderDoesNotPublish", test_track_without_encoder_does_not_publish },
    { "SseJson.TextWithQuotesAndControls", test_text_with_quotes_and_controls },
    { "SseJson.LongTextDoesNotCrash", test_long_text_does_not_crash },
    { "Orchestration.DeleteWaitsForTheJob", test_delete_waits_for_the_job },
    { "Orchestration.TwoIndependentLibraries", test_two_independent_libraries },
    { "Session.ConcurrentEditsKeepEveryField", test_concurrent_edits_keep_every_field },
    { "Session.ReadDuringWriteSeesTheWholeFile", test_read_during_write_sees_the_whole_file },
    { "Session.CrashedJobComesBackAsError", test_crashed_job_comes_back_as_error },
    { "Orchestration.ShutdownCancelsAndWaitsForJobs", test_shutdown_cancels_and_waits_for_jobs },
    { "Output.BandwidthCoversThePeak", test_bandwidth_covers_the_peak },
    { "Output.DashBandwidthCoversThePeak", test_dash_bandwidth_covers_the_peak },
    { "Large.Mp4Above4GB", test_mp4_above4_gb },
    { "Ladder.FromTheSourceBitrate", test_from_the_source_bitrate },
    { "Ladder.DefaultResolutionsAndOriginal", test_default_resolutions_and_original },
    { "Ladder.Source4K", test_source4_k },
    { "Ladder.FactorPerCodec", test_factor_per_codec },
    { "Ladder.PortraitVideo", test_portrait_video },
    { "Memory.DashVp9Above1080pKeepsNoSegments", test_dash_vp9_above1080p_keeps_in_segments },
    { "Aac.RoundTripLc", test_round_trip_lc },
    { "Aac.RoundTripHe", test_round_trip_he },
    { "Audio.TwoRenditionsInTheHlsLadder", test_two_renditions_in_the_hls_ladder },
    { "Audio.InSyncWithTheVideo", test_in_sync_with_the_video },
    { "Audio.CopiesWhenItFits", test_copies_when_it_fits },
    { "Audio.TwoRenditionsInDash", test_two_renditions_in_dash },
    { "Audio.SourceWithOtherAudioWarns", test_source_with_other_audio_warns },
    { "Audio.HlsCutDoesNotDependOnVideoLatency", test_hls_cut_does_not_depend_on_video_latency },
    { "Audio.UploadWebmVp9OpusBecomesHls", test_upload_webm_vp9_opus_becomes_hls },
    { "Audio.UploadWebmVp8WithoutAudio", test_upload_webm_vp8_without_audio },
    { "Audio.BadWebmUploadRefused", test_bad_webm_upload_refused },
    { "Audio.OpusRoundTrip", test_opus_round_trip },
    { "Audio.RecordingWithOpusBecomesAac", test_recording_with_opus_becomes_aac },
    { "Audio.FileOpusToWebRtc", test_file_opus_to_web_rtc },
};
#define TOTAL (int)(sizeof(CASES) / sizeof(CASES[0]))

static int run_case(const Caso* c)
{
    TestResult r;
    memset(&r, 0, sizeof(r));
    c->fn(&r);
    // Pulado NAO e "ok": nada foi verificado, e o motivo tem de aparecer.
    printf("%-52s %s\n", c->name, !r.ok ? "FAILED" : r.skipped ? "skipped" : "ok");
    if (!r.ok || r.skipped) printf("    %s\n", r.msg);
    return !r.ok ? 1 : r.skipped ? RUNNER_SKIPPED : 0;
}

int main(int argc, char** argv)
{
    int i, failures = 0;

    if (argc > 1 && strcmp(argv[1], "--list") == 0)
    {
        for (i = 0; i < TOTAL; i++) printf("%s\n", CASES[i].name);
        return 0;
    }

    if (argc > 1)
    {
        for (i = 0; i < TOTAL; i++)
            if (strcmp(CASES[i].name, argv[1]) == 0)
            {
                // um caso por processo (o CTest, que roda varios juntos): pasta de trabalho so
                // deste processo; apagada se o caso passou, guardada para olhar se falhou
                t_tmp_per_process();
                int rc = run_case(&CASES[i]);
                if (rc != 1) gw_rmtree(t_tmp_root());
                return rc;
            }
        printf("unknown case: %s\n", argv[1]);
        return 2;
    }

    int skipped_count = 0;
    for (i = 0; i < TOTAL; i++)
    {
        int rc = run_case(&CASES[i]);
        if (rc == RUNNER_SKIPPED) skipped_count++; else failures += rc;
    }
    printf("\n%d of %d passed, %d skipped, %d failures\n", TOTAL - failures - skipped_count, TOTAL, skipped_count, failures);
    return failures ? 1 : 0;
}
