//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Quality adaptation for continuous sending, simulcast and SVC (steps 19 and 20).
//  Plain C, compatible with xplatbase and MSVC/GCC/Clang.

#ifndef RTV_QUALITY_ADAPTATION_H
#define RTV_QUALITY_ADAPTATION_H

#ifdef __cplusplus
extern "C" {
#endif

#include "xplatbase.h"
#include "protocol_contracts.h"
#include <stdint.h>
#include <stddef.h>

/* ---- Congestion and network health state (step 19) ---- */
typedef enum NetworkCongestionState
{
    CONGESTION_NORMAL   = 0, /* Loss < 1%, stable RTT */
    CONGESTION_WARNING  = 1, /* Loss 1% - 5% or high RTT */
    CONGESTION_CRITICAL = 2  /* Loss > 5% or critical RTT (> 250 ms) */
} NetworkCongestionState;

/* ---- Adaptive quality configuration and limits (step 19) ---- */
typedef struct VideoQualityLimits
{
    uint32_t MinBitrateBps;
    uint32_t TargetBitrateBps;
    uint32_t MaxBitrateBps;
    uint32_t MinFps;
    uint32_t TargetFps;
    uint32_t MaxFps;
    uint32_t MinWidth;
    uint32_t MinHeight;
    uint32_t TargetWidth;
    uint32_t TargetHeight;
    uint32_t MaxWidth;
    uint32_t MaxHeight;
} VideoQualityLimits;

/* ---- Adaptive quality controller per direction (step 19) ---- */
typedef struct VideoQualityController
{
    VideoDirection          Direction;
    VideoQualityLimits      Limits;

    /* Current state */
    uint32_t                CurrentBitrateBps;
    uint32_t                CurrentFps;
    uint32_t                CurrentWidth;
    uint32_t                CurrentHeight;
    NetworkCongestionState  CongestionState;

    /* Hysteresis: fast step down, gradual recovery */
    uint32_t                ConsecutiveGoodCycles;
    uint32_t                RequiredGoodCyclesForStepUp; /* e.g. 5 stable cycles to step up */
    uint32_t                StepDownPercent;             /* e.g. 30% cut under congestion */
    uint32_t                StepUpPercent;               /* e.g. 10% gradual increase */

    /* Observed feedback metrics */
    float                   ObservedLossPercent;
    uint32_t                ObservedRttMs;
    uint32_t                ObservedJitterMs;
    /* Lowest RTT seen: congestion is measured by the increase over it, not by the absolute value
     * (finding QOS-01: a lossless satellite link with a 300 ms RTT stayed at the minimum forever) */
    uint32_t                RttBaseMs;
    uint32_t                DowngradeCount;
    uint32_t                UpgradeCount;
} VideoQualityController;

/* ---- Simulcast and SVC layers (step 20) ---- */
typedef enum SvcTemporalLayer
{
    SVC_TEMPORAL_T0 = 0, /* Temporal base (e.g. 15 fps) */
    SVC_TEMPORAL_T1 = 1, /* Intermediate (e.g. 30 fps) */
    SVC_TEMPORAL_T2 = 2  /* Highest smoothness (e.g. 60 fps) */
} SvcTemporalLayer;

typedef enum SimulcastSpatialLayer
{
    SIMULCAST_SPATIAL_S0 = 0, /* Low resolution (e.g. 360p / low) */
    SIMULCAST_SPATIAL_S1 = 1, /* Medium resolution (e.g. 720p / med) */
    SIMULCAST_SPATIAL_S2 = 2  /* High resolution (e.g. 1080p / high) */
} SimulcastSpatialLayer;

typedef struct VideoSimulcastLayerConfig
{
    SimulcastSpatialLayer Spatial;
    SvcTemporalLayer      Temporal;
    uint32_t              Width;
    uint32_t              Height;
    uint32_t              Fps;
    uint32_t              TargetBitrateBps;
    boolean               Active;
} VideoSimulcastLayerConfig;

#define SIMULCAST_MAX_SPATIAL_LAYERS 3
#define SIMULCAST_MAX_TEMPORAL_LAYERS 3

typedef struct VideoSimulcastConfig
{
    boolean                   Enabled;
    boolean                   SvcEnabled;
    uint32_t                  SpatialLayerCount;
    uint32_t                  TemporalLayerCount;
    VideoSimulcastLayerConfig Layers[SIMULCAST_MAX_SPATIAL_LAYERS][SIMULCAST_MAX_TEMPORAL_LAYERS];
} VideoSimulcastConfig;

/* ---- Layer selector per receiver (step 20) ---- */
typedef struct VideoLayerSelector
{
    char                  ReceiverId[64];
    SimulcastSpatialLayer DesiredSpatial;
    SvcTemporalLayer      DesiredTemporal;
    SimulcastSpatialLayer ActiveSpatial;
    SvcTemporalLayer      ActiveTemporal;
    boolean               SimulcastSupported;
    boolean               FallbackToSingleStream;
    uint64_t              PacketsForwarded;
    uint64_t              PacketsDropped;
    /* SVC: spatial layers depend on the lower ones, which are sent too (finding QOS-03) */
    boolean               Svc;
    /* Spatial layer switch: only when a keyframe of the new layer arrives; until then the old one
     * keeps going (finding QOS-04). NeedsKeyframe tells the sender it must request one (PLI). */
    boolean               SwitchPending;
    boolean               NeedsKeyframe;
} VideoLayerSelector;

/* ---- Step 19 API ---- */
void video_quality_controller_init(VideoQualityController* ctrl,
                                  VideoDirection dir,
                                  const VideoQualityLimits* limits);

/* Evaluates network feedback (loss, RTT, jitter) and adjusts bitrate/FPS with hysteresis */
NetworkCongestionState video_quality_evaluate_network_feedback(VideoQualityController* ctrl,
                                                              float loss_percent,
                                                              uint32_t rtt_ms,
                                                              uint32_t jitter_ms);

/* Adapts only this receiver's branch. A branch that is not isolated (direct forwarding shared with
 * others) is left alone. Returns true if this receiver's rate changed (finding QOS-05: it used to
 * return its own argument). Wiring to the encoder and the layer comes with 8.4. */
boolean video_quality_adapt_receiver(VideoQualityController* receiver_ctrl,
                                     boolean is_isolated_branch,
                                     float loss_percent,
                                     uint32_t rtt_ms);

/* ---- Step 20 API ---- */
void video_simulcast_config_init_default(VideoSimulcastConfig* cfg, boolean enable_simulcast, boolean enable_svc);

void video_layer_selector_init(VideoLayerSelector* sel,
                               const char* receiver_id,
                               boolean simulcast_supported);

/* Sets the layers wanted by the client or by the downlink estimator */
void video_layer_selector_set_target(VideoLayerSelector* sel,
                                     SimulcastSpatialLayer spatial,
                                     SvcTemporalLayer temporal);

/* Picks, among the layers the publisher sends (SpatialLayerCount, TemporalLayerCount and Active),
 * the highest that fits the bandwidth; if none fits, the lowest (finding QOS-02). */
void video_layer_selector_auto_select(VideoLayerSelector* sel,
                                      const VideoSimulcastConfig* cfg,
                                      uint32_t available_bandwidth_bps);

/* Filters a packet for the receiver: 1 = forward, 0 = drop. is_keyframe: the packet belongs to a
 * keyframe (completes a pending spatial layer switch). */
int video_simulcast_filter_packet(VideoLayerSelector* sel,
                                  SimulcastSpatialLayer packet_spatial,
                                  SvcTemporalLayer packet_temporal,
                                  boolean is_keyframe);

#ifdef __cplusplus
}
#endif

#endif /* RTV_QUALITY_ADAPTATION_H */
