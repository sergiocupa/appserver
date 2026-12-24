//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Quality adaptation for continuous sending, simulcast and SVC (steps 19 and 20).
//  Plain C, compatible with xplatbase and MSVC/GCC/Clang.

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "quality_adaptation.h"
#include <string.h>

/* ============================================================================
 *  Step 19: quality adapter and network hysteresis
 * ========================================================================== */

void video_quality_controller_init(VideoQualityController* ctrl,
                                  VideoDirection dir,
                                  const VideoQualityLimits* limits)
{
    if (!ctrl) return;
    memset(ctrl, 0, sizeof(*ctrl));

    ctrl->Direction = dir;

    if (limits)
    {
        ctrl->Limits = *limits;
    }
    else
    {
        /* Default limits for continuous video transmission */
        ctrl->Limits.MinBitrateBps = 300000;      /* 300 kbps */
        ctrl->Limits.TargetBitrateBps = 2500000;  /* 2.5 Mbps */
        ctrl->Limits.MaxBitrateBps = 6000000;     /* 6.0 Mbps */
        ctrl->Limits.MinFps = 15;
        ctrl->Limits.TargetFps = 30;
        ctrl->Limits.MaxFps = 60;
        ctrl->Limits.MinWidth = 640;
        ctrl->Limits.MinHeight = 360;
        ctrl->Limits.TargetWidth = 1280;
        ctrl->Limits.TargetHeight = 720;
        ctrl->Limits.MaxWidth = 1920;
        ctrl->Limits.MaxHeight = 1080;
    }

    ctrl->CurrentBitrateBps = ctrl->Limits.TargetBitrateBps;
    ctrl->CurrentFps = ctrl->Limits.TargetFps;
    ctrl->CurrentWidth = ctrl->Limits.TargetWidth;
    ctrl->CurrentHeight = ctrl->Limits.TargetHeight;
    ctrl->CongestionState = CONGESTION_NORMAL;

    ctrl->ConsecutiveGoodCycles = 0;
    ctrl->RequiredGoodCyclesForStepUp = 5; /* 5 consecutive stable cycles to step up (hysteresis) */
    ctrl->StepDownPercent = 30;            /* Immediate 30% cut under loss/congestion */
    ctrl->StepUpPercent = 10;              /* Gradual 10% increase */
}

NetworkCongestionState video_quality_evaluate_network_feedback(VideoQualityController* ctrl,
                                                              float loss_percent,
                                                              uint32_t rtt_ms,
                                                              uint32_t jitter_ms)
{
    if (!ctrl) return CONGESTION_NORMAL;

    ctrl->ObservedLossPercent = loss_percent;
    ctrl->ObservedRttMs = rtt_ms;
    ctrl->ObservedJitterMs = jitter_ms;

    /* congestion by the RTT increase over the lowest seen (a growing queue), not by the absolute */
    if (rtt_ms > 0 && (ctrl->RttBaseMs == 0 || rtt_ms < ctrl->RttBaseMs)) ctrl->RttBaseMs = rtt_ms;
    uint32_t rise = rtt_ms > ctrl->RttBaseMs ? rtt_ms - ctrl->RttBaseMs : 0;

    /* FPS and resolution thresholds proportional to the configured target rate (finding QOS-06);
     * with the 2.5 Mbps default they are the old ones: 1 Mbps, 600 kbps, 1.5 Mbps and 1.2 Mbps */
    uint64_t target = ctrl->Limits.TargetBitrateBps;
    uint32_t fps_down = (uint32_t)(target * 40 / 100), res_down = (uint32_t)(target * 24 / 100);
    uint32_t fps_up = (uint32_t)(target * 60 / 100), res_up = (uint32_t)(target * 48 / 100);

    if (loss_percent >= 5.0f || rise >= 200)
    {
        ctrl->CongestionState = CONGESTION_CRITICAL;
        ctrl->ConsecutiveGoodCycles = 0;
        uint32_t cut = (uint32_t)((uint64_t)ctrl->CurrentBitrateBps * ctrl->StepDownPercent / 100);
        if (ctrl->CurrentBitrateBps > cut && (ctrl->CurrentBitrateBps - cut) >= ctrl->Limits.MinBitrateBps)
            ctrl->CurrentBitrateBps -= cut;
        else
            ctrl->CurrentBitrateBps = ctrl->Limits.MinBitrateBps;
        if (ctrl->CurrentBitrateBps < fps_down && ctrl->CurrentFps > ctrl->Limits.MinFps)
            ctrl->CurrentFps = ctrl->Limits.MinFps;
        if (ctrl->CurrentBitrateBps < res_down)
        {
            ctrl->CurrentWidth = ctrl->Limits.MinWidth;
            ctrl->CurrentHeight = ctrl->Limits.MinHeight;
        }
        ctrl->DowngradeCount++;
    }
    else if (loss_percent >= 1.0f || rise >= 100)
    {
        ctrl->CongestionState = CONGESTION_WARNING;
        ctrl->ConsecutiveGoodCycles = 0;
        uint32_t cut = (uint32_t)((uint64_t)ctrl->CurrentBitrateBps * 15 / 100);
        if (ctrl->CurrentBitrateBps > cut && (ctrl->CurrentBitrateBps - cut) >= ctrl->Limits.MinBitrateBps)
            ctrl->CurrentBitrateBps -= cut;
        else
            ctrl->CurrentBitrateBps = ctrl->Limits.MinBitrateBps;
        ctrl->DowngradeCount++;
    }
    else
    {
        ctrl->CongestionState = CONGESTION_NORMAL;
        ctrl->ConsecutiveGoodCycles++;
        if (ctrl->ConsecutiveGoodCycles >= ctrl->RequiredGoodCyclesForStepUp)
        {
            uint32_t boost = (uint32_t)((uint64_t)ctrl->CurrentBitrateBps * ctrl->StepUpPercent / 100);
            if (boost == 0) boost = 50000;
            ctrl->CurrentBitrateBps += boost;
            if (ctrl->CurrentBitrateBps > ctrl->Limits.MaxBitrateBps)
                ctrl->CurrentBitrateBps = ctrl->Limits.MaxBitrateBps;
            if (ctrl->CurrentBitrateBps >= fps_up && ctrl->CurrentFps < ctrl->Limits.TargetFps)
                ctrl->CurrentFps = ctrl->Limits.TargetFps;
            if (ctrl->CurrentBitrateBps >= res_up &&
                (ctrl->CurrentWidth < ctrl->Limits.TargetWidth || ctrl->CurrentHeight < ctrl->Limits.TargetHeight))
            {
                ctrl->CurrentWidth = ctrl->Limits.TargetWidth;
                ctrl->CurrentHeight = ctrl->Limits.TargetHeight;
            }
            ctrl->UpgradeCount++;
            ctrl->ConsecutiveGoodCycles = 0;
        }
    }
    return ctrl->CongestionState;
}

boolean video_quality_adapt_receiver(VideoQualityController* receiver_ctrl,
                                     boolean is_isolated_branch,
                                     float loss_percent,
                                     uint32_t rtt_ms)
{
    if (!receiver_ctrl || !is_isolated_branch) return false;   /* shared branch: left alone */
    uint32_t before = receiver_ctrl->CurrentBitrateBps;
    video_quality_evaluate_network_feedback(receiver_ctrl, loss_percent, rtt_ms, receiver_ctrl->ObservedJitterMs);
    return receiver_ctrl->CurrentBitrateBps != before;
}

/* ============================================================================
 *  Step 20: simulcast and Scalable Video Coding (SVC)
 * ========================================================================== */

void video_simulcast_config_init_default(VideoSimulcastConfig* cfg, boolean enable_simulcast, boolean enable_svc)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));

    cfg->Enabled = enable_simulcast;
    cfg->SvcEnabled = enable_svc;
    cfg->SpatialLayerCount = 3;
    cfg->TemporalLayerCount = 3;

    /* S0: low (640x360) */
    cfg->Layers[0][0] = (VideoSimulcastLayerConfig){ SIMULCAST_SPATIAL_S0, SVC_TEMPORAL_T0, 640, 360, 15, 300000, true };
    cfg->Layers[0][1] = (VideoSimulcastLayerConfig){ SIMULCAST_SPATIAL_S0, SVC_TEMPORAL_T1, 640, 360, 30, 500000, true };
    cfg->Layers[0][2] = (VideoSimulcastLayerConfig){ SIMULCAST_SPATIAL_S0, SVC_TEMPORAL_T2, 640, 360, 60, 750000, true };

    /* S1: medium (1280x720) */
    cfg->Layers[1][0] = (VideoSimulcastLayerConfig){ SIMULCAST_SPATIAL_S1, SVC_TEMPORAL_T0, 1280, 720, 15, 800000, true };
    cfg->Layers[1][1] = (VideoSimulcastLayerConfig){ SIMULCAST_SPATIAL_S1, SVC_TEMPORAL_T1, 1280, 720, 30, 1500000, true };
    cfg->Layers[1][2] = (VideoSimulcastLayerConfig){ SIMULCAST_SPATIAL_S1, SVC_TEMPORAL_T2, 1280, 720, 60, 2200000, true };

    /* S2: high (1920x1080) */
    cfg->Layers[2][0] = (VideoSimulcastLayerConfig){ SIMULCAST_SPATIAL_S2, SVC_TEMPORAL_T0, 1920, 1080, 15, 2000000, true };
    cfg->Layers[2][1] = (VideoSimulcastLayerConfig){ SIMULCAST_SPATIAL_S2, SVC_TEMPORAL_T1, 1920, 1080, 30, 4000000, true };
    cfg->Layers[2][2] = (VideoSimulcastLayerConfig){ SIMULCAST_SPATIAL_S2, SVC_TEMPORAL_T2, 1920, 1080, 60, 6000000, true };
}

void video_layer_selector_init(VideoLayerSelector* sel,
                               const char* receiver_id,
                               boolean simulcast_supported)
{
    if (!sel) return;
    memset(sel, 0, sizeof(*sel));

    if (receiver_id)
        strncpy(sel->ReceiverId, receiver_id, sizeof(sel->ReceiverId) - 1);

    sel->SimulcastSupported = simulcast_supported;
    sel->FallbackToSingleStream = !simulcast_supported;

    /* Starts at the default medium layer */
    sel->DesiredSpatial = SIMULCAST_SPATIAL_S1;
    sel->DesiredTemporal = SVC_TEMPORAL_T1;
    sel->ActiveSpatial = SIMULCAST_SPATIAL_S1;
    sel->ActiveTemporal = SVC_TEMPORAL_T1;
}

/* Requests layer (s, t): the temporal one changes at once; the spatial one stays pending until the keyframe. */
static void change_layer(VideoLayerSelector* sel, SimulcastSpatialLayer s, SvcTemporalLayer t)
{
    sel->DesiredSpatial = s;
    sel->DesiredTemporal = t;
    sel->ActiveTemporal = t;
    if (s != sel->ActiveSpatial) { sel->SwitchPending = true; sel->NeedsKeyframe = true; }
    else { sel->SwitchPending = false; sel->NeedsKeyframe = false; }
}

void video_layer_selector_set_target(VideoLayerSelector* sel,
                                     SimulcastSpatialLayer spatial,
                                     SvcTemporalLayer temporal)
{
    if (!sel) return;
    change_layer(sel, spatial, temporal);
}

static int layer_exists(const VideoSimulcastConfig* cfg, uint32_t s, uint32_t t)
{
    return s < cfg->SpatialLayerCount && s < SIMULCAST_MAX_SPATIAL_LAYERS && t < cfg->TemporalLayerCount &&
           t < SIMULCAST_MAX_TEMPORAL_LAYERS && cfg->Layers[s][t].Active;
}

void video_layer_selector_auto_select(VideoLayerSelector* sel,
                                      const VideoSimulcastConfig* cfg,
                                      uint32_t available_bandwidth_bps)
{
    if (!sel) return;
    if (!sel->SimulcastSupported || !cfg || !cfg->Enabled) { sel->FallbackToSingleStream = true; return; }
    sel->Svc = cfg->SvcEnabled;
    int best_s = -1, best_t = -1, low_s = -1, low_t = -1;
    uint32_t best_rate = 0, low_rate = 0xFFFFFFFFu;
    for (uint32_t s = 0; s < SIMULCAST_MAX_SPATIAL_LAYERS; s++)
        for (uint32_t t = 0; t < SIMULCAST_MAX_TEMPORAL_LAYERS; t++)
        {
            if (!layer_exists(cfg, s, t)) continue;
            uint32_t rate = cfg->Layers[s][t].TargetBitrateBps;
            if (rate <= available_bandwidth_bps && (best_s < 0 || rate > best_rate)) { best_s = (int)s; best_t = (int)t; best_rate = rate; }
            if (rate < low_rate) { low_s = (int)s; low_t = (int)t; low_rate = rate; }
        }
    if (low_s < 0) { sel->FallbackToSingleStream = true; return; }   /* the publisher announces no layer */
    sel->FallbackToSingleStream = false;
    if (best_s < 0) { best_s = low_s; best_t = low_t; }
    change_layer(sel, (SimulcastSpatialLayer)best_s, (SvcTemporalLayer)best_t);
}

int video_simulcast_filter_packet(VideoLayerSelector* sel,
                                  SimulcastSpatialLayer packet_spatial,
                                  SvcTemporalLayer packet_temporal,
                                  boolean is_keyframe)
{
    if (!sel) return 1;
    if (sel->FallbackToSingleStream) { sel->PacketsForwarded++; return 1; }
    if (sel->SwitchPending && packet_spatial == sel->DesiredSpatial && is_keyframe)
    {
        sel->ActiveSpatial = sel->DesiredSpatial;
        sel->SwitchPending = false;
        sel->NeedsKeyframe = false;
    }
    int spatial_ok = sel->Svc ? packet_spatial <= sel->ActiveSpatial : packet_spatial == sel->ActiveSpatial;
    if (spatial_ok && packet_temporal <= sel->ActiveTemporal) { sel->PacketsForwarded++; return 1; }
    sel->PacketsDropped++;
    return 0;
}
