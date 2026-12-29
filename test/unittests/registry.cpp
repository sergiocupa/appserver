//  Registro dos testes no Gerenciador de Testes do Visual Studio.
//
//  Este e o UNICO arquivo C++ do projeto, e de proposito: ele nao tem logica de teste
//  nenhuma. Cada entrada e uma linha que chama a funcao C correspondente e reporta o
//  resultado. A logica esta nos .c, na mesma linguagem das bibliotecas testadas.
//
//  O framework (CppUnitTest) ja vem instalado com o Visual Studio e o adaptador dele e
//  embutido -- nao ha dependencia externa para baixar.

#include "CppUnitTest.h"
#include <string>

extern "C" {
#include "tests.h"
}

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
    // A mensagem de falha vem em char* do lado C; o framework espera wchar_t*.
    std::wstring width(const char* s)
    {
        std::string text(s ? s : "");
        return std::wstring(text.begin(), text.end());
    }

    void runs(void (*test)(TestResult*))
    {
        TestResult r;
        test(&r);
        // Pulado aparece na saida do teste: verde silencioso nao diz o que foi exercitado.
        if (r.ok && r.skipped) Logger::WriteMessage((L"SKIPPED: " + width(r.msg)).c_str());
        Assert::IsTrue(r.ok != 0, width(r.msg).c_str());
    }
}

// Uma linha por teste. O nome aqui e o que aparece no Gerenciador.
#define CASE(name, function) TEST_METHOD(name) { runs(function); }

namespace Suite
{
TEST_CLASS(SingleInstance)
{
public:
    CASE(ProcessHasASingleInstance,        test_process_has_a_single_instance)
    CASE(InstanceComesFromTheSharedLibrary, test_instance_comes_from_the_shared_library)
};

TEST_CLASS(MemoryPool)
{
public:
    CASE(CountsAllocationAndFree, test_counts_allocation_and_free)
    CASE(WritesAndReadsALargeBlock,         test_writes_and_reads_a_large_block)
    CASE(ChecksTheMemLeakWatchReport, test_checks_the_mem_leak_watch_report)
};

TEST_CLASS(NetworkServer)
{
public:
    CASE(PollWake,           test_poll_wake)
    CASE(PollReadAndDisarm,   test_poll_read_and_disarm)
    CASE(PollWriteAndMany,    test_poll_write_and_many)
};

TEST_CLASS(HttpParser)
{
public:
    CASE(OneByteChunks, test_one_byte_chunks)
    CASE(PipeliningInOrder, test_pipelining_in_order)
    CASE(LargeBodyInMemory, test_large_body_in_memory)
    CASE(LargeBodyGoesToDisk, test_large_body_goes_to_disk)
    CASE(BodySaveMovesTheFile, test_body_save_moves_the_file)
    CASE(LimitsAndErrors, test_limits_and_errors)
    CASE(DestroyMidwayDeletesTemporary, test_destroy_midway_deletes_temporary)
    CASE(HeadersAreCaseInsensitive, test_headers_are_case_insensitive)
    CASE(QueryWithSlash, test_query_with_slash)
    CASE(StrictContentLength, test_strict_content_length)
    CASE(DuplicateContentLength, test_duplicate_content_length)
    CASE(RefusesTransferEncoding, test_refuses_transfer_encoding)
    CASE(InvalidStartLineAndHeaders, test_invalid_start_line_and_headers)
};

TEST_CLASS(Reactor)
{
public:
    CASE(EchoInOrder, test_echo_in_order)
    CASE(ConnectionsWithoutThread, test_connections_without_thread)
    CASE(PauseAndResume, test_pause_and_resume)
    CASE(ClientThatDoesNotReadIsDropped, test_client_that_does_not_read_is_dropped)
    CASE(ClosesIdle, test_closes_idle)
    CASE(InlineWithOneClient, test_inline_with_one_client)
    CASE(ParallelUnderContention, test_parallel_under_contention)
    CASE(LightContentionStaysInReactor, test_light_contention_stays_in_reactor)
    CASE(ManyClientsUseThePool, test_many_clients_use_the_pool)
    CASE(LaneOnDemandAndReuse, test_lane_on_demand_and_reuse)
    CASE(IdleDoesNotWake, test_idle_does_not_wake)
    CASE(SendsFile, test_sends_file)
    CASE(SendsFileToStalledClient, test_sends_file_to_stalled_client)
    CASE(ConcurrentFiles, test_concurrent_files)
};

TEST_CLASS(WebSocketAndTopics)
{
public:
    CASE(SplitAndJoinedFrames, test_split_and_joined_frames)
    CASE(FragmentedPingAndClose, test_fragmented_ping_and_close)
    CASE(RetainedAndLiveTopic, test_retained_and_live_topic)
    CASE(TopicSubscribersWithoutThread, test_topic_subscribers_without_thread)
    CASE(SlowRouteLearned, test_slow_route_learned)
    CASE(EconomyProfileAndJobs, test_economy_profile_and_jobs)
    CASE(SseFewSubscribersWithoutLane, test_sse_few_subscribers_without_lane)
    CASE(SseLanesOrderAndAll, test_sse_lanes_order_and_all)
    CASE(SseLanesSubscribersLeave, test_sse_lanes_subscribers_leave)
    CASE(SseLanesTwoPublishers, test_sse_lanes_two_publishers)
};

TEST_CLASS(StaticFiles)
{
public:
    CASE(StaticFileRange, test_static_file_range)
    CASE(StaticFileConditional, test_static_file_conditional)
};

TEST_CLASS(Architecture)
{
public:
    CASE(BoundariesBetweenLayers, test_boundaries_between_layers)
    CASE(MediaLayers, test_media_layers)
};

TEST_CLASS(TaskPool)
{
public:
    CASE(RunsAllTasks, test_runs_all_tasks)
};

TEST_CLASS(Pipeline)
{
public:
    CASE(WebmRoundtripVp9,        test_webm_roundtrip_vp9)
    CASE(WebmRoundtripAv1,        test_webm_roundtrip_av1)
    CASE(GatewayDashVp9,          test_gateway_dash_vp9)
    CASE(GatewayHlsH264,          test_gateway_hls_h264)
    CASE(GatewayMemoryDoesNotGrow, test_gateway_memory_does_not_grow)
};

TEST_CLASS(Video)
{
public:
    CASE(TimesRegularFile,           test_times_regular_file)
    CASE(TimesCutFile,         test_times_cut_file)
    CASE(TimesLateAudio,          test_times_late_audio)
    CASE(Mp4CopyWithBFrames,          test_mp4_copy_with_b_frames)
    CASE(HlsCopyStartsAtZero,         test_hls_copy_starts_at_zero)
    CASE(HlsCutReencodes,         test_hls_cut_reencodes)
    CASE(HlsLateAudioGetsSilence, test_hls_late_audio_gets_silence)
    CASE(DashLateAudioAnd2997,       test_dash_late_audio_and2997)
    CASE(Manifests2997,               test_manifests2997)
    CASE(HlsH265InitAndCodec,            test_hls_h265_init_and_codec)
    CASE(H264CodecPerResolution,        test_h264_codec_per_resolution)
    CASE(SessionKeepsFormats,         test_session_keeps_formats)
    CASE(HlsLastSegmentIsNotTiny, test_hls_last_segment_is_not_tiny)
    CASE(HlsCutCopyTellsToStartLater, test_hls_cut_copy_tells_to_start_later)
    CASE(HlsCutOnlyFirstGroup,    test_hls_cut_only_first_group)
    CASE(HlsTargetCoversLongSegment,  test_hls_target_covers_long_segment)
    CASE(DashVp9LastSegmentIsNotTiny, test_dash_vp9_last_segment_is_not_tiny)
    CASE(HlsCutOnlyFirstGroupH265, test_hls_cut_only_first_group_h265)
    CASE(DecodesH265WithBFrames,        test_decodes_h265_with_b_frames)
    CASE(DecodesVp8, test_decodes_vp8)
    CASE(Vp8StartsAtKeyframe, test_vp8_starts_at_keyframe)
    CASE(DamagedVp8, test_damaged_vp8)
    CASE(WebmVp8, test_webm_vp8)
    CASE(HlsTimescale90000, test_hls_timescale90000)
    CASE(HlsSegmentOnTarget, test_hls_segment_on_target)
    CASE(CompositionOfTwoSources, test_composition_of_two_sources)
    CASE(DashAv1SegmentsFollowTheTarget,  test_dash_av1_segments_follow_the_target)
    CASE(DefaultUsesAFormatEveryoneAccepts, test_default_uses_a_format_everyone_accepts)
    CASE(CutFileWholeTimeline,      test_cut_file_whole_timeline)
    CASE(HlsH265SegmentsFollowTheTarget,  test_hls_h265_segments_follow_the_target)
    CASE(HlsCutH265BFramesCleanSplice, test_hls_cut_h265_b_frames_clean_splice)
};

TEST_CLASS(RealtimeVideo)
{
public:
    CASE(ContractsSessionAndDirections, test_contracts_session_and_directions)
    CASE(ContractsZeroTranscode, test_contracts_zero_transcode)
    CASE(ContractsDataChannelSync, test_contracts_data_channel_sync)
    CASE(CameraCaptureCycleAndDrop, test_camera_capture_cycle_and_drop)
    CASE(SfuRoomsAndRoles, test_sfu_rooms_and_roles)
    CASE(SfuAutomaticRecoveryBackoff, test_sfu_automatic_recovery_backoff)
    CASE(SfuFixedSlotsAndCallerConnection, test_sfu_fixed_slots_and_caller_connection)
    CASE(SfuBackoffWithoutOverflowAndJitter, test_sfu_backoff_without_overflow_and_jitter)
    CASE(AdaptiveQualityHysteresis, test_adaptive_quality_hysteresis)
    CASE(SimulcastAndSvcLayerSelection, test_simulcast_and_svc_layer_selection)
    CASE(DataChannelTimelineSync, test_data_channel_timeline_sync)
    CASE(AutomaticAdmissionAndModeration, test_automatic_admission_and_moderation)
    CASE(ContractsSessionTransitions, test_contracts_session_transitions)
    CASE(ContractsProfileAndLevel, test_contracts_profile_and_level)
    CASE(ContractsRepackagingAndSps, test_contracts_repackaging_and_sps)
    CASE(CameraQueueAcrossThreads, test_camera_queue_across_threads)
    CASE(QualityHighRttAndBranches, test_quality_high_rtt_and_branches)
    CASE(SimulcastAnnouncedLayersAndSwitch, test_simulcast_announced_layers_and_switch)
    CASE(DataChannelFullQueueAndSingleDelivery, test_data_channel_full_queue_and_single_delivery)
    CASE(AdmissionSlotsKickedAndDemoted, test_admission_slots_kicked_and_demoted)
    CASE(SfuRouterForwardsAndModerates, test_sfu_router_forwards_and_moderates)
    CASE(FileMetadataOnTimeline, test_file_metadata_on_timeline)
    CASE(RoomCoordinatorLifecycle, test_room_coordinator_lifecycle)
    CASE(AttachAndDetach, test_attach_and_detach)
    CASE(ConfigFromCallerNotEnvironment, test_config_from_caller_not_environment)
};

TEST_CLASS(Orchestration)
{
public:
    CASE(LadderFitsTheSource, test_ladder_fits_the_source)
    CASE(SourcePlan, test_source_plan)
    CASE(HlsRecordsResultInSession, test_hls_records_result_in_session)
    CASE(CancelDoesNotPublish, test_cancel_does_not_publish)
    CASE(OnePerSessionAndMissingSource, test_one_per_session_and_missing_source)
    CASE(SingleFile, test_single_file)
    CASE(FolderReadyForNewSource, test_folder_ready_for_new_source)
    CASE(DeleteWaitsForTheJob, test_delete_waits_for_the_job)
    CASE(TwoIndependentLibraries, test_two_independent_libraries)
    CASE(ShutdownCancelsAndWaitsForJobs, test_shutdown_cancels_and_waits_for_jobs)
    CASE(FinalMetadataFailureSendsInDone, test_final_metadata_failure_sends_in_done)
};

TEST_CLASS(Defaults)
{
public:
    CASE(BitrateByCodecSizeAndRate, test_default_bitrate)
    CASE(ProfileInheritsAndLimits, test_default_profile)
    CASE(RawSourceBecomesMp4H264, test_default_raw_source)
    CASE(FileIsCopiedOrReduced, test_default_file)
    CASE(CameraModeChoice, test_default_camera_choice)
    CASE(CameraModeRequested, test_default_camera_requested)
    CASE(EncoderOrder, test_default_encoder_order)
    CASE(LiveSettings, test_default_live_settings)
    CASE(CameraJpeg, test_default_camera_jpeg)
};

TEST_CLASS(Hardware)
{
public:
    CASE(HardwareEncoderH264,        test_hardware_encoder_h264)
    CASE(DecodesWhatTheEncoderProduced, test_decodes_what_the_encoder_produced)
    CASE(LiveRealCamera,              test_live_real_camera)
};

TEST_CLASS(Camera)
{
public:
    CASE(OneCaptureForAll, test_camera_shared)
    CASE(LateReader, test_camera_late_reader)
    CASE(StartsAtKeyFrame, test_camera_key_frame)
    CASE(ReplacedWhenItStops, test_camera_replaced)
    CASE(OpenAndCloseInThreads, test_camera_threads)
};

TEST_CLASS(Live)
{
public:
    CASE(StreamWithTestSource, test_stream_with_test_source)
    CASE(StopAndSwitchRepeatedly,           test_stop_and_switch_repeatedly)
    CASE(RefusesWrongRequests,       test_refuses_wrong_requests)
    CASE(PlaylistAfterRestart, test_live_playlist_after_restart)
};

TEST_CLASS(MemoryLog)
{
public:
    CASE(GrowthWarnsOnlyWhenTheFloorStaysUp, test_growth_warns_only_when_the_floor_stays_up)
    CASE(LinesOfASinkCarryTheMemory,         test_lines_of_a_sink_carry_the_memory)
};

TEST_CLASS(InstanceAcrossModules)
{
public:
    CASE(SharedModuleUsesTheSamePool,     test_shared_module_uses_the_same_pool)
    CASE(SharedModuleSameThreads,    test_shared_module_same_threads)
    CASE(ModuleUsesTheSameTaskPool,         test_module_uses_the_same_task_pool)
    CASE(DuplicateIsReported,                test_duplicate_is_reported)
    CASE(HostSeesTheSecondInstance,          test_host_sees_the_second_instance)
    CASE(LoadUnloadCycle,              test_load_unload_cycle)
};

TEST_CLASS(Codecs)
{
public:
    CASE(RoundTripH264,           test_round_trip_h264)
    CASE(RoundTripH265,           test_round_trip_h265)
    CASE(RoundTripVp9,            test_round_trip_vp9)
    CASE(RoundTripAv1,            test_round_trip_av1)
    CASE(RequestedKeyframeH264,   test_requested_keyframe_h264)
    CASE(RequestedKeyframeH265,   test_requested_keyframe_h265)
    CASE(RequestedKeyframeVp9,    test_requested_keyframe_vp9)
    CASE(RequestedKeyframeAv1,    test_requested_keyframe_av1)
    CASE(RequestedKeyframeH264Hw, test_requested_keyframe_h264_hw)
    CASE(RequestedKeyframeH265Hw, test_requested_keyframe_h265_hw)
    CASE(RateChangeH264,         test_rate_change_h264)
    CASE(RateChangeH264Hw,       test_rate_change_h264_hw)
    CASE(LiveRateH264,           test_live_rate_h264)
    CASE(OpenCloseHwInThreadsH264, test_open_close_hw_in_threads_h264)
    CASE(EncodesOpus,              test_encodes_opus)
};

TEST_CLASS(GatewayMatrix)
{
public:
    CASE(AlternateCodec,            test_alternate_codec)
    CASE(AlternateResolutionAndFps,    test_alternate_resolution_and_fps)
    CASE(AlternateInput,          test_alternate_input)
};


TEST_CLASS(Plugins)
{
public:
    CASE(IsLoaded,               test_is_loaded)
    CASE(UsesTheHostPool,          test_uses_the_host_pool)
    CASE(NotUnloadedWhileInUse,             test_not_unloaded_while_in_use)
    CASE(UnloadAndReload,        test_unload_and_reload)
    CASE(FirstUseTogether,       test_first_use_together)
    CASE(CodecCopiedLater, test_codec_copied_later)
    CASE(BlockedCodec, test_blocked_codec)
    CASE(ManyUsesAndOwners, test_many_uses_and_owners)
    CASE(UnloadBesideOpenings, test_unload_beside_openings)
    CASE(EveryModuleUnloads, test_every_module_unloads)
    CASE(AacComesFromTheRegistry,        test_aac_comes_from_the_registry)
};

TEST_CLASS(Bench)
{
public:
    CASE(H264Threads,             test_h264_threads)
    CASE(AllCodecs,             test_all_codecs)
    CASE(Sweep,               test_sweep)
};
TEST_CLASS(BadMp4)
{
public:
    CASE(Truncated, test_truncated)
    CASE(Corrupted, test_corrupted)
    CASE(FailedReadBecomesError, test_failed_read_becomes_error)
};
TEST_CLASS(Memory)
{
public:
    CASE(DashVp9DoesNotKeepTheWholeSource, test_dash_vp9_does_not_keep_the_whole_source)
    CASE(DashVp9Above1080pKeepsInSegments, test_dash_vp9_above1080p_keeps_in_segments)
};
TEST_CLASS(Recording)
{
public:
    CASE(FullDiskDoesNotPublish, test_full_disk_does_not_publish)
    CASE(RealFileSizeLimit, test_real_file_size_limit)
    CASE(ReceivedFramesMp4, test_received_frames_mp4)
    CASE(ReceivedFramesHls, test_received_frames_hls)
    CASE(ReceivedFramesCases, test_received_frames_cases)
    CASE(ContinuousPartsWithoutGap, test_continuous_parts_without_gap)
    CASE(ContinuousResolutionChange, test_continuous_resolution_change)
    CASE(ResolutionChangesOneFile, test_resolution_changes_one_file)
};
TEST_CLASS(Output)
{
public:
    CASE(TrackWithoutEncoderDoesNotPublish, test_track_without_encoder_does_not_publish)
    CASE(BandwidthCoversThePeak, test_bandwidth_covers_the_peak)
    CASE(DashBandwidthCoversThePeak, test_dash_bandwidth_covers_the_peak)
};
TEST_CLASS(SseJson)
{
public:
    CASE(TextWithQuotesAndControls, test_text_with_quotes_and_controls)
    CASE(LongTextDoesNotCrash, test_long_text_does_not_crash)
};
TEST_CLASS(Session)
{
public:
    CASE(ConcurrentEditsKeepEveryField, test_concurrent_edits_keep_every_field)
    CASE(ReadDuringWriteSeesTheWholeFile, test_read_during_write_sees_the_whole_file)
    CASE(CrashedJobComesBackAsError, test_crashed_job_comes_back_as_error)
    CASE(StartRequiresPersistedState, test_start_requires_persisted_state)
    CASE(AtomicEndAndInPartialResultOnFailure, test_atomic_end_and_in_partial_result_on_failure)
    CASE(JournalRecoversWithoutFakingSuccess, test_journal_recovers_without_faking_success)
    CASE(FailedCloneDoesNotPublishIncompleteSession, test_failed_clone_does_not_publish_incomplete_session)
    CASE(FailedAdoptionKeepsBothVideos, test_failed_adoption_keeps_both_videos)
    CASE(FailedFinalSwapRecoversJournal, test_failed_final_swap_recovers_journal)
};
TEST_CLASS(Large)
{
public:
    CASE(Mp4Above4GB, test_mp4_above4_gb)
};
TEST_CLASS(Ladder)
{
public:
    CASE(FromTheSourceBitrate, test_from_the_source_bitrate)
    CASE(DefaultResolutionsAndOriginal, test_default_resolutions_and_original)
    CASE(Source4K, test_source4_k)
    CASE(FactorPerCodec, test_factor_per_codec)
    CASE(PortraitVideo, test_portrait_video)
};
TEST_CLASS(Aac)
{
public:
    CASE(RoundTripLc, test_round_trip_lc)
    CASE(RoundTripHe, test_round_trip_he)
};
TEST_CLASS(Audio)
{
public:
    CASE(TwoRenditionsInTheHlsLadder, test_two_renditions_in_the_hls_ladder)
    CASE(InSyncWithTheVideo, test_in_sync_with_the_video)
    CASE(CopiesWhenItFits, test_copies_when_it_fits)
    CASE(TwoRenditionsInDash, test_two_renditions_in_dash)
    CASE(SourceWithOtherAudioWarns, test_source_with_other_audio_warns)
    CASE(HlsCutDoesNotDependOnVideoLatency, test_hls_cut_does_not_depend_on_video_latency)
    CASE(UploadWebmVp9OpusBecomesHls, test_upload_webm_vp9_opus_becomes_hls)
    CASE(UploadWebmVp8WithoutAudio, test_upload_webm_vp8_without_audio)
    CASE(BadWebmUploadRefused, test_bad_webm_upload_refused)
    CASE(OpusRoundTrip, test_opus_round_trip)
    CASE(RecordingWithOpusBecomesAac, test_recording_with_opus_becomes_aac)
    CASE(FileOpusToWebRtc, test_file_opus_to_web_rtc)
};
TEST_CLASS(Disk)
{
public:
    CASE(SpaceOfAFolder, test_disk_space)
    CASE(OrphanTemporariesRemoved, test_disk_orphan_temporaries)
    CASE(BodyRefusedWithoutSpace, test_disk_body_refused)
    CASE(GuardMinimumFree, test_disk_guard_minimum)
    CASE(LibraryLimit, test_disk_library_limit)
};
TEST_CLASS(Ipc)
{
public:
    CASE(FramingRoundTrip, test_ipc_framing)
    CASE(PeerGone, test_ipc_peer_gone)
    CASE(StalledReaderDoesNotBlock, test_ipc_stalled_reader)
};
TEST_CLASS(Supervisor)
{
public:
    CASE(StartsAndStops, test_supervisor_starts_and_stops)
    CASE(RestartOnCrash, test_supervisor_restart_on_crash)
    CASE(RestartOnHang, test_supervisor_restart_on_hang)
    CASE(DiesWithServer, test_supervisor_dies_with_server)
    CASE(MissingExecutable, test_supervisor_missing_executable)
    CASE(IncidentFiles, test_incident_files)
    CASE(LeavesRecord, test_supervisor_leaves_record)
};
TEST_CLASS(MediaLink)
{
public:
    CASE(SameOutputInBothModes, test_link_same_output)
    CASE(Orders, test_link_orders)
    CASE(RecordsAndDecodes, test_link_sink)
    CASE(ReopensAfterFall, test_link_reopens)
    CASE(Camera, test_link_camera)
    CASE(NothingLeft, test_link_nothing_left)
    CASE(StuckSource, test_link_stuck)
    CASE(RecordingContinues, test_link_recording_continues)
    CASE(IncidentTellsSessions, test_link_incident)
    CASE(EncoderFails, test_link_encoder_fails)
    CASE(CloseWhileListing, test_link_close_listing)
    CASE(RemovesACodec, test_link_removes_codec)
    CASE(DefaultCodecFromTheStart, test_link_default_codec)
    CASE(RemovesAStuckCodec, test_link_removes_stuck_codec)
};
TEST_CLASS(Prepare)
{
public:
    CASE(StartsOverAfterFall, test_prepare_starts_over)
    CASE(CrashLimit, test_prepare_crash_limit)
    CASE(ReadsFilesAndDevices, test_prepare_probe)
    CASE(LiveStartsOver, test_prepare_live_starts_over)
    CASE(EndedByRemoval, test_prepare_ended_by_removal)
};
TEST_CLASS(Rtp)
{
public:
    CASE(ContinuityAcrossRestart, test_rtp_continuity)
};

TEST_CLASS(HttpRegressions)
{
public:
    CASE(LowercaseHeadersAndQuery, test_lowercase_headers_and_query)
    CASE(RefusesFramingWithoutHandler, test_refuses_framing_without_handler)
    CASE(ParserErrorRespectsPipeline, test_parser_error_respects_pipeline)
    CASE(HeadAndOptionsWithoutHandler, test_head_and_options_without_handler)
    CASE(MethodAndVersionRefused, test_method_and_version_refused)
};

TEST_CLASS(Lifecycle)
{
public:
    CASE(DestroyAndRestart, test_destroy_and_restart)
};

}   // namespace Suite
