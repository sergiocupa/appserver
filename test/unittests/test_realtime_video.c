#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif
//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Testes da logica pura de Core/appserver/src/realtime_video/core (fase 8.1 de docs/webrtc.html; antes no streammanager): contratos de sessao,
//  fila de captura, histerese de qualidade, salas e reconexao, linha do tempo de metadados e
//  admissao. Os casos dos modulos simulados (transporte RTP, sinalizacao, adaptador, pipeline,
//  metricas, gravacao, composicao) foram descartados (a auditoria fica em docs/streammanager-audit-r1/).

#include "tests.h"
#include "realtime_video/core/protocol_contracts.h"
#include "realtime_video/core/camera_capture.h"
#include "realtime_video/core/sfu_session_manager.h"
#include "realtime_video/core/quality_adaptation.h"
#include "realtime_video/core/datachannel_sync.h"
#include "realtime_video/core/admission_moderation.h"
#include "memory_pool.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

void test_contracts_session_and_directions(TestResult* r)
{
    VideoLogicalSession session;
    t_start(r);

    video_session_init(&session, "session-cctv-drone-01", "participante-operador-01");

    T_ASSERT(r, session.State == VSESSION_CREATED, "the initial state should be VSESSION_CREATED");
    T_ASSERT(r, session.CurrentEpoch == 1, "the initial epoch should be 1");
    T_ASSERT(r, strcmp(session.SessionId, "session-cctv-drone-01") == 0, "SessionId incorreto");
    T_ASSERT(r, strcmp(session.ParticipantId, "participante-operador-01") == 0, "ParticipantId incorreto");

    /* Configuracao assimetrica e independente por direcao */
    session.IngressConfig.Codec = VCODEC_H264;
    session.IngressConfig.Width = 1920;
    session.IngressConfig.Height = 1080;
    session.IngressConfig.Fps = 30;
    session.IngressConfig.BitrateKbps = 4000;

    session.EgressConfig.Codec = VCODEC_H265;
    session.EgressConfig.Width = 1280;
    session.EgressConfig.Height = 720;
    session.EgressConfig.Fps = 15;
    session.EgressConfig.BitrateKbps = 1200;

    /* Verifica independencia: envio H.264 nao impoe H.264 ao retorno */
    T_ASSERT(r, session.IngressConfig.Codec == VCODEC_H264, "the ingress codec must be H.264");
    T_ASSERT(r, session.EgressConfig.Codec == VCODEC_H265, "the egress codec must be H.265");
    T_ASSERT(r, session.IngressConfig.Width != session.EgressConfig.Width, "resolutions must be independent");

    /* Vinculo e reconexao de transporte mantendo a identidade logica */
    video_session_attach_transport(&session, "webrtc-transport-conn-401");
    T_ASSERT(r, strcmp(session.TransportConnectionId, "webrtc-transport-conn-401") == 0, "transportId incorreto");

    /* Troca de transporte (ex.: recuperacao ICE ou mudanca de rede Wi-Fi -> 4G) */
    video_session_attach_transport(&session, "webrtc-transport-conn-402");
    T_ASSERT(r, strcmp(session.TransportConnectionId, "webrtc-transport-conn-402") == 0, "wrong new transportId");
    T_ASSERT(r, strcmp(session.SessionId, "session-cctv-drone-01") == 0, "SessionId must be preserved on reconnection");

    /* Troca de fonte ou reinicio da camera incrementa a epoca temporal */
    vepoch_t next_epoch = video_session_bump_epoch(&session);
    T_ASSERT(r, next_epoch == 2, "expected epoch 2");
    T_ASSERT(r, session.CurrentEpoch == 2, "the session current epoch must be 2");

    /* Estados de sessao e pausa: DataChannel pode permanecer pronto */
    T_ASSERT(r, video_session_set_state(&session, VSESSION_NEGOTIATING), "criada -> negociando");
    T_ASSERT(r, video_session_set_state(&session, VSESSION_ACTIVE), "negotiating -> active");
    session.DataChannelReady = true;
    session.MediaActiveIngress = true;

    T_ASSERT(r, session.State == VSESSION_ACTIVE, "the session must be active");
    T_ASSERT(r, session.DataChannelReady, "datachannel must be ready");

    /* Pausa do video nao derruba a sessao nem os dados */
    video_session_set_state(&session, VSESSION_PAUSED);
    session.MediaActiveIngress = false;
    T_ASSERT(r, session.State == VSESSION_PAUSED, "the session must be paused");
    T_ASSERT(r, session.DataChannelReady, "the datachannel stays available even with video paused");
}

void test_contracts_zero_transcode(TestResult* r)
{
    VideoStreamConfig source;
    VideoStreamConfig receiver;
    VideoForwardReason reason;
    VideoForwardMode mode;

    t_start(r);
    /* zerados: Profile e Level (0 = nao informado) vieram depois e ficavam com lixo da pilha,
     * o que fazia o caso 1 cair em REASON_PROFILE_INCOMPATIBLE de vez em quando (Linux, 13/11) */
    memset(&source, 0, sizeof source);
    memset(&receiver, 0, sizeof receiver);

    source.Codec = VCODEC_H264;
    source.Width = 1920;
    source.Height = 1080;
    source.Fps = 30;
    source.BitrateKbps = 3500;

    /* Caso 1: Receptor compativel com H.264 e mesma resolucao -> repasse direto (Zero-Transcode) */
    receiver.Codec = VCODEC_H264;
    receiver.Width = 1920;
    receiver.Height = 1080;
    receiver.Fps = 30;
    receiver.BitrateKbps = 3500;

    mode = video_forward_evaluate(&source, &receiver, &reason);
    T_ASSERT(r, mode == FORWARD_DIRECT, "expected FORWARD_DIRECT for compatible codecs and resolutions");
    T_ASSERT(r, reason == REASON_MATCHING_CODEC_AND_PROFILE, "the reason should be matching codec");

    /* Caso 2: Receptor incompativel (ex.: exige VP8 ou H.265) -> transcodificacao obrigatoria */
    receiver.Codec = VCODEC_H265;
    mode = video_forward_evaluate(&source, &receiver, &reason);
    T_ASSERT(r, mode == TRANSCODE_REQUIRED, "expected TRANSCODE_REQUIRED for different codecs");
    T_ASSERT(r, reason == REASON_CODEC_MISMATCH, "the reason should be codec mismatch");

    /* Caso 3: Receptor com mesmo codec mas exigindo redimensionamento (downscale 720p) */
    receiver.Codec = VCODEC_H264;
    receiver.Width = 1280;
    receiver.Height = 720;
    mode = video_forward_evaluate(&source, &receiver, &reason);
    T_ASSERT(r, mode == TRANSCODE_REQUIRED, "expected TRANSCODE_REQUIRED for a different resolution");
    T_ASSERT(r, reason == REASON_SCALING_REQUIRED, "the reason should be scaling required");

    /* Pacote de midia codificado preserva tempos e modo de encaminhamento */
    const uint8_t bitstream_dummy[] = { 0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00 };
    VideoEncodedPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.Epoch = 1;
    pkt.FrameId = 100;
    pkt.PtsUs = 33333;
    pkt.DtsUs = 33333;
    pkt.DurationUs = 33333;
    pkt.Codec = VCODEC_H264;
    pkt.IsKeyFrame = true;
    pkt.Data = bitstream_dummy;
    pkt.Size = sizeof(bitstream_dummy);
    pkt.ForwardMode = FORWARD_DIRECT;
    pkt.ForwardReason = REASON_MATCHING_CODEC_AND_PROFILE;

    T_ASSERT(r, pkt.Codec == VCODEC_H264, "the packet codec must be H.264");
    T_ASSERT(r, pkt.ForwardMode == FORWARD_DIRECT, "the packet must have the direct forwarding flag");
    T_ASSERT(r, pkt.IsKeyFrame, "an IDR packet must be a keyframe");
}

void test_contracts_data_channel_sync(TestResult* r)
{
    VideoDataMessage msg;
    const uint8_t payload_box[] = "{\"bbox\":[100,150,300,400],\"label\":\"drone\"}";

    t_start(r);

    /* Mensagem efemera associada ao quadro */
    memset(&msg, 0, sizeof(msg));
    msg.Epoch = 2;
    msg.FrameId = 420;
    msg.PtsStartUs = 14000000;
    msg.PtsEndUs = 14033333;
    msg.Type = VDATA_EPHEMERAL_FRAME_BOX;
    msg.Payload = payload_box;
    msg.PayloadSize = sizeof(payload_box);

    T_ASSERT(r, msg.Epoch == 2, "the data epoch must match the video");
    T_ASSERT(r, msg.FrameId == 420, "the associated frameId must be 420");
    T_ASSERT(r, msg.Type == VDATA_EPHEMERAL_FRAME_BOX, "the type must be ephemeral per frame");

    /* Mensagem persistente versionada */
    memset(&msg, 0, sizeof(msg));
    msg.Epoch = 2;
    msg.Version = 3;
    msg.Type = VDATA_PERSISTENT_OBJECT;
    strncpy(msg.ObjectId, "target-north-road", sizeof(msg.ObjectId) - 1);

    T_ASSERT(r, msg.Type == VDATA_PERSISTENT_OBJECT, "the type must be a persistent object");
    T_ASSERT(r, msg.Version == 3, "the object version must be 3");
    T_ASSERT(r, strcmp(msg.ObjectId, "target-north-road") == 0, "ObjectId incorreto");
}

void test_camera_capture_cycle_and_drop(TestResult* r)
{
    t_start(r);

    CameraFormatInfo fmt = { VCODEC_RAW, VPIX_I420, 640, 360, 30, false };
    /* Cria sessao de captura com fila pequena (limite 3) para testar descarte controlado */
    CameraCaptureSession* session = camera_capture_create("test-camera", &fmt, 3);
    T_ASSERT(r, session != NULL, "failed to create the capture session");
    T_ASSERT(r, session->QueueLimit == 3, "QueueLimit must be 3");

    /* Inicializacao e inicio */
    T_ASSERT(r, camera_capture_start(session, 1) == 1, "start must return 1");
    T_ASSERT(r, session->IsRunning == true, "the session must be running");
    T_ASSERT(r, session->IsPaused == false, "the session must not be paused");
    T_ASSERT(r, session->CurrentEpoch == 1, "the initial epoch must be 1");

    /* Insere 5 quadros: com limite 3, os 2 mais antigos devem ser descartados automaticamente */
    uint8_t pixel_buf[128] = { 0xAA, 0xBB, 0xCC };
    for (int i = 0; i < 5; i++)
    {
        int pushed = camera_capture_push_raw(session, pixel_buf, sizeof(pixel_buf), 1000000 + i * 33333);
        T_ASSERT(r, pushed == 1, "push_raw must succeed");
    }

    uint64_t captured = 0, dropped = 0;
    int depth = 0;
    camera_capture_get_stats(session, &captured, &dropped, &depth);
    T_ASSERT(r, captured == 5, "total captured must be 5");
    T_ASSERT(r, dropped == 2, "controlled drop must have been 2 frames");
    T_ASSERT(r, depth == 3, "the queue must contain exactly 3 frames");

    /* Consome o proximo quadro disponivel */
    CameraCapturedFrame frame;
    T_ASSERT(r, camera_capture_pop(session, &frame) == 1, "pop must return 1");
    T_ASSERT(r, frame.IsEncoded == false, "the frame must be raw");
    T_ASSERT(r, frame.Raw.FrameId == 3, "the first valid frame after the drop must be FrameId 3");
    T_ASSERT(r, frame.Raw.Epoch == 1, "the epoch must be 1");
    T_ASSERT(r, frame.BufferCopy != NULL, "the frame buffer must be valid");
    camera_capture_release_frame(session, &frame);

    /* Teste de pausa e retomada com nova epoca */
    T_ASSERT(r, camera_capture_pause(session) == 1, "pause must return 1");
    T_ASSERT(r, session->IsPaused == true, "the session must be paused");

    /* Durante pausa, novos quadros sao rejeitados/ignorados */
    T_ASSERT(r, camera_capture_push_raw(session, pixel_buf, sizeof(pixel_buf), 2000000) == 0, "push while paused must fail");

    /* Retomada com epoca 2 */
    T_ASSERT(r, camera_capture_resume(session, 2) == 1, "resume must return 1");
    T_ASSERT(r, session->IsPaused == false, "the session must run again");
    T_ASSERT(r, session->CurrentEpoch == 2, "the epoch must be updated to 2");

    /* Envia pacote codificado (ex.: H.264 pronto da camera) */
    uint8_t nal_data[] = { 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84 };
    T_ASSERT(r, camera_capture_push_encoded(session, nal_data, sizeof(nal_data), 3000000, true) == 1, "push_encoded must succeed");

    T_ASSERT(r, camera_capture_pop(session, &frame) == 1, "pop of the next frame");
    camera_capture_release_frame(session, &frame);

    /* Encerra e destroi sessao */
    T_ASSERT(r, camera_capture_stop(session) == 1, "stop must succeed");
    T_ASSERT(r, session->QueueCount == 0, "the queue must be emptied on stop");
    camera_capture_destroy(session);
}

/* Achado CAM-02 (rodada 1): a fila e usada por duas threads (quem captura e quem envia). Uma
 * poe 20000 quadros numerados, a outra tira e confere cada um: nenhum quadro estragado nem
 * fora de ordem, e capturados = tirados + descartados + na fila. Os buffers sao reaproveitados:
 * poucas alocacoes para 20000 quadros. */
#ifdef _WIN32
#include <windows.h>
typedef HANDLE FioCam;
static FioCam fio_cam_init(LPTHREAD_START_ROUTINE fn, void* arg) { return CreateThread(0, 0, fn, arg, 0, 0); }
static void   fio_cam_wait(FioCam f) { WaitForSingleObject(f, INFINITE); CloseHandle(f); }
#define FIO_CAM_RET DWORD WINAPI
#define FIO_CAM_END 0
#else
#include <pthread.h>
typedef pthread_t FioCam;
static FioCam fio_cam_init(void* (*fn)(void*), void* arg) { pthread_t t; pthread_create(&t, 0, fn, arg); return t; }
static void   fio_cam_wait(FioCam f) { pthread_join(f, 0); }
#define FIO_CAM_RET void*
#define FIO_CAM_END 0
#endif

#define CAM_FRAMES 20000
typedef struct { CameraCaptureSession* s; volatile long end; long taken, corrupted, outside_of_order; } CamTest;

static FIO_CAM_RET cam_produces(void* a)
{
    CamTest* t = (CamTest*)a;
    uint8_t q[600];
    for (uint32_t n = 1; n <= CAM_FRAMES; n++)
    {
        size_t tam = 64 + (n * 37u) % 500u;                   /* tamanhos variados: o buffer tem de servir ou crescer */
        for (size_t k = 0; k < tam; k++) q[k] = (uint8_t)(n * 7u + k);
        memcpy(q, &n, sizeof n);
        camera_capture_push_raw(t->s, q, tam, (vtime_us)n);
    }
    t->end = 1;
    return FIO_CAM_END;
}

static FIO_CAM_RET cam_consumes(void* a)
{
    CamTest* t = (CamTest*)a;
    uint32_t last = 0;
    for (;;)
    {
        CameraCapturedFrame f;
        if (!camera_capture_pop(t->s, &f))
        {
            if (t->end) { if (!camera_capture_pop(t->s, &f)) break; }
            else continue;
        }
        uint32_t n;
        memcpy(&n, f.BufferCopy, sizeof n);
        size_t tam = 64 + (n * 37u) % 500u;
        int ok = f.BufferSize == tam && (vtime_us)n == f.Raw.PtsUs;
        for (size_t k = sizeof n; ok && k < tam; k++) ok = f.BufferCopy[k] == (uint8_t)(n * 7u + k);
        if (!ok) t->corrupted++;
        if (n <= last) t->outside_of_order++;
        last = n;
        t->taken++;
        camera_capture_release_frame(t->s, &f);
    }
    return FIO_CAM_END;
}

void test_camera_queue_across_threads(TestResult* r)
{
    t_start(r);
    CameraFormatInfo fmt = { VCODEC_RAW, VPIX_I420, 64, 64, 30, false };
    CamTest t;
    memset(&t, 0, sizeof t);
    t.s = camera_capture_create("test-camera", &fmt, 8);
    T_ASSERT(r, t.s != NULL, "create the session");
    camera_capture_start(t.s, 1);
    FioCam c = fio_cam_init(cam_consumes, &t), p = fio_cam_init(cam_produces, &t);
    fio_cam_wait(p);
    fio_cam_wait(c);
    uint64_t capturedCount = 0, discarded_count = 0;
    int queue = 0;
    camera_capture_get_stats(t.s, &capturedCount, &discarded_count, &queue);
    uint64_t allocations = t.s->Allocations;
    camera_capture_destroy(t.s);
    T_ASSERT(r, capturedCount == CAM_FRAMES, "captured %llu of %d", (unsigned long long)capturedCount, CAM_FRAMES);
    T_ASSERT(r, t.corrupted == 0 && t.outside_of_order == 0, "%ld broken frames and %ld out of order", t.corrupted, t.outside_of_order);
    T_ASSERT(r, (uint64_t)t.taken + discarded_count + (uint64_t)queue == capturedCount, "taken %ld + dropped %llu + in the queue %d != captured %llu",
             t.taken, (unsigned long long)discarded_count, queue, (unsigned long long)capturedCount);
    T_ASSERT(r, t.taken > 0, "nothing was taken");
    T_ASSERT(r, allocations <= 64, "%llu allocations for %d frames: the buffers are not being reused", (unsigned long long)allocations, CAM_FRAMES);
}

void test_sfu_rooms_and_roles(TestResult* r)
{
    t_start(r);

    VideoRoom room;
    video_room_init(&room, "surveillance-room-01", "Security Room", 3);

    T_ASSERT(r, room.Active == true, "room active");
    T_ASSERT(r, room.MaxParticipants == 3, "capacidade maxima 3");
    T_ASSERT(r, room.ParticipantCount == 0, "initially empty");

    /* Adiciona participantes com papeis distintos */
    int idx1 = video_room_add_participant(&room, "drone-01", "Drone Principal", ROLE_PUBLISHER, NULL, 0);
    int idx2 = video_room_add_participant(&room, "operador-01", "Operador Central", ROLE_MODERATOR, NULL, 0);
    int idx3 = video_room_add_participant(&room, "auditor-01", "Auditor Externo", ROLE_SUBSCRIBER, NULL, 0);

    T_ASSERT(r, idx1 == 0, "drone-01 at index 0");
    T_ASSERT(r, idx2 == 1, "operador-01 at index 1");
    T_ASSERT(r, idx3 == 2, "auditor-01 at index 2");
    T_ASSERT(r, room.ParticipantCount == 3, "total of 3 participants");

    /* Tenta adicionar 4º participante alem do limite da sala */
    int idx4 = video_room_add_participant(&room, "intruso-01", "Intruso", ROLE_SUBSCRIBER, NULL, 0);
    T_ASSERT(r, idx4 == -1, "must refuse a participant over the quota");

    /* Busca participante */
    VideoParticipant* p = video_room_find_participant(&room, "operador-01");
    T_ASSERT(r, p != NULL, "operador encontrado");
    T_ASSERT(r, p->Role == ROLE_MODERATOR, "moderator role preserved");

    /* Remove participante */
    int rem = video_room_remove_participant(&room, "drone-01");
    T_ASSERT(r, rem == 1, "drone removed successfully");
    T_ASSERT(r, room.ParticipantCount == 2, "participantes restantes = 2");
    T_ASSERT(r, video_room_find_participant(&room, "drone-01") == NULL, "the drone must no longer be found");
}

void test_sfu_automatic_recovery_backoff(TestResult* r)
{
    t_start(r);

    VideoReconnectionPolicy pol;
    video_reconnect_policy_init(&pol, 4, 100, 1000, 2);

    VideoReconnectionState state;
    video_reconnect_state_init(&state);

    /* Falha 1 */
    uint32_t d1 = video_reconnect_on_failure(&state, &pol, 1000);
    T_ASSERT(r, d1 == 100, "delay 1 must be 100ms");
    T_ASSERT(r, state.CurrentAttempt == 1, "tentativa 1");
    T_ASSERT(r, state.IsReconnecting == true, "reconectando");

    /* Falha 2 */
    uint32_t d2 = video_reconnect_on_failure(&state, &pol, 1100);
    T_ASSERT(r, d2 == 200, "delay 2 must be 200ms");
    T_ASSERT(r, state.CurrentAttempt == 2, "tentativa 2");

    /* Falha 3 */
    uint32_t d3 = video_reconnect_on_failure(&state, &pol, 1300);
    T_ASSERT(r, d3 == 400, "delay 3 must be 400ms");

    /* Falha 4 */
    uint32_t d4 = video_reconnect_on_failure(&state, &pol, 1700);
    T_ASSERT(r, d4 == 800, "delay 4 must be 800ms");

    /* Falha 5 alem do maximo de 4 tentativas */
    uint32_t d5 = video_reconnect_on_failure(&state, &pol, 2500);
    T_ASSERT(r, d5 == 0, "after exceeding max attempts, delay must be 0");
    T_ASSERT(r, state.IsReconnecting == false, "reconexao esgotada");
}

void test_adaptive_quality_hysteresis(TestResult* r)
{
    t_start(r);

    VideoQualityLimits limits;
    memset(&limits, 0, sizeof(limits));
    limits.MinBitrateBps = 300000;
    limits.TargetBitrateBps = 2500000;
    limits.MaxBitrateBps = 6000000;
    limits.MinFps = 15;
    limits.TargetFps = 30;
    limits.MaxFps = 60;
    limits.MinWidth = 640;
    limits.MinHeight = 360;
    limits.TargetWidth = 1280;
    limits.TargetHeight = 720;
    limits.MaxWidth = 1920;
    limits.MaxHeight = 1080;

    VideoQualityController ctrl;
    video_quality_controller_init(&ctrl, VIDEO_DIR_EGRESS, &limits);

    T_ASSERT(r, ctrl.CurrentBitrateBps == 2500000, "bitrate inicial target = 2.5 Mbps");
    T_ASSERT(r, ctrl.CurrentFps == 30, "fps inicial target = 30");
    T_ASSERT(r, ctrl.CongestionState == CONGESTION_NORMAL, "congestao inicial = normal");

    /* 1. Injeção de perda crítica (6.5% de perda e RTT de 280ms) */
    NetworkCongestionState state = video_quality_evaluate_network_feedback(&ctrl, 6.5f, 280, 25);
    T_ASSERT(r, state == CONGESTION_CRITICAL, "the state must go to CONGESTION_CRITICAL");
    T_ASSERT(r, ctrl.CongestionState == CONGESTION_CRITICAL, "congestao critica registrada");
    T_ASSERT(r, ctrl.CurrentBitrateBps < 2500000, "bitrate reduzido prontamente");
    T_ASSERT(r, ctrl.DowngradeCount == 1, "downgrade registrado");
    T_ASSERT(r, ctrl.ConsecutiveGoodCycles == 0, "stable cycles reset under loss");

    /* Reducao adicional forçando abaixo de 1Mbps para testar reducao de FPS */
    video_quality_evaluate_network_feedback(&ctrl, 7.0f, 300, 30);
    video_quality_evaluate_network_feedback(&ctrl, 8.0f, 320, 35);
    T_ASSERT(r, ctrl.CurrentBitrateBps <= 1000000, "the bitrate must have gone below 1Mbps");
    T_ASSERT(r, ctrl.CurrentFps == 15, "fps reduced to MinFps under severe congestion");

    /* 2. Histerese: rede volta a ficar saudavel (perda 0.2%, RTT 45ms)
     * Nos primeiros 4 ciclos, NAO pode subir (evita oscillacao rapida / 'hunting') */
    for (int i = 0; i < 4; i++)
    {
        uint32_t up_before = ctrl.UpgradeCount;
        video_quality_evaluate_network_feedback(&ctrl, 0.2f, 45, 5);
        T_ASSERT(r, ctrl.UpgradeCount == up_before, "must not step up before 5 stable cycles");
        T_ASSERT(r, ctrl.ConsecutiveGoodCycles == (uint32_t)(i + 1), "good cycle counter increments");
    }

    /* No 5º ciclo estavel consecutivo, deve realizar step up gradual (+10%) */
    uint32_t b_before_step5 = ctrl.CurrentBitrateBps;
    video_quality_evaluate_network_feedback(&ctrl, 0.2f, 45, 5);
    T_ASSERT(r, ctrl.CurrentBitrateBps > b_before_step5, "must raise the bitrate after 5 stable cycles");
    T_ASSERT(r, ctrl.UpgradeCount == 1, "upgrade registrado");
    T_ASSERT(r, ctrl.ConsecutiveGoodCycles == 0, "hysteresis restarted for the next step");

    /* 3. Isolamento de Ramos: cliente individual com perda adapta apenas seu receptor */
    VideoQualityController healthy_rcvr;
    video_quality_controller_init(&healthy_rcvr, VIDEO_DIR_EGRESS, &limits);

    VideoQualityController slow_rcvr;
    video_quality_controller_init(&slow_rcvr, VIDEO_DIR_EGRESS, &limits);
    boolean isolated = video_quality_adapt_receiver(&slow_rcvr, true, 9.0f, 350);
    T_ASSERT(r, isolated == true, "the receiver branch is isolated");
    T_ASSERT(r, slow_rcvr.CongestionState == CONGESTION_CRITICAL, "slow receiver adapted locally");
    T_ASSERT(r, healthy_rcvr.CurrentBitrateBps > slow_rcvr.CurrentBitrateBps, "other branches preserved without degradation");
    T_ASSERT(r, healthy_rcvr.CongestionState == CONGESTION_NORMAL, "the healthy branch stays at CONGESTION_NORMAL");
}

void test_simulcast_and_svc_layer_selection(TestResult* r)
{
    t_start(r);

    VideoSimulcastConfig cfg;
    video_simulcast_config_init_default(&cfg, true, true);

    T_ASSERT(r, cfg.Enabled == true, "simulcast habilitado");
    T_ASSERT(r, cfg.SvcEnabled == true, "svc habilitado");
    T_ASSERT(r, cfg.SpatialLayerCount == 3, "3 camadas espaciais");
    T_ASSERT(r, cfg.TemporalLayerCount == 3, "3 camadas temporais");

    /* Camada S0 / T0 = 640x360 @ 15fps */
    T_ASSERT(r, cfg.Layers[0][0].Width == 640 && cfg.Layers[0][0].Fps == 15, "S0/T0 configurado");
    /* Camada S2 / T2 = 1920x1080 @ 60fps */
    T_ASSERT(r, cfg.Layers[2][2].Width == 1920 && cfg.Layers[2][2].Fps == 60, "S2/T2 configurado");

    /* 1. Seletor de camada para cliente com conexao de banda moderada (1.5 Mbps) */
    VideoLayerSelector sel;
    video_layer_selector_init(&sel, "subscriber-laptop-01", true);

    video_layer_selector_auto_select(&sel, &cfg, 1500000);
    T_ASSERT(r, sel.ActiveSpatial == SIMULCAST_SPATIAL_S1, "1.5 Mbps seleciona spatial S1 (720p)");
    T_ASSERT(r, sel.ActiveTemporal == SVC_TEMPORAL_T1, "1.5 Mbps seleciona temporal T1 (30fps)");

    /* Teste de filtro SFU para assinante S1/T1:
     * - S1 / T0 -> forward (1)
     * - S1 / T1 -> forward (1)
     * - S1 / T2 -> drop (0, pois cliente assina ate T1)
     * - S2 / T0 -> drop (0, pois cliente assina S1, nao S2) */
    T_ASSERT(r, video_simulcast_filter_packet(&sel, SIMULCAST_SPATIAL_S1, SVC_TEMPORAL_T0, false) == 1, "S1/T0 must be forwarded");
    T_ASSERT(r, video_simulcast_filter_packet(&sel, SIMULCAST_SPATIAL_S1, SVC_TEMPORAL_T1, false) == 1, "S1/T1 must be forwarded");
    T_ASSERT(r, video_simulcast_filter_packet(&sel, SIMULCAST_SPATIAL_S1, SVC_TEMPORAL_T2, false) == 0, "S1/T2 must be dropped");
    T_ASSERT(r, video_simulcast_filter_packet(&sel, SIMULCAST_SPATIAL_S2, SVC_TEMPORAL_T0, false) == 0, "S2/T0 must be dropped");

    T_ASSERT(r, sel.PacketsForwarded == 2, "2 packets forwarded");
    T_ASSERT(r, sel.PacketsDropped == 2, "2 packets filtered/discarded");

    /* 2. Cliente de baixa banda (350 kbps) */
    video_layer_selector_auto_select(&sel, &cfg, 350000);
    T_ASSERT(r, sel.DesiredSpatial == SIMULCAST_SPATIAL_S0 && sel.SwitchPending && sel.NeedsKeyframe, "350 kbps asks for S0 (360p) and waits for its keyframe");
    T_ASSERT(r, sel.ActiveTemporal == SVC_TEMPORAL_T0, "350 kbps seleciona temporal T0 (15fps)");
    video_simulcast_filter_packet(&sel, SIMULCAST_SPATIAL_S0, SVC_TEMPORAL_T0, true);
    T_ASSERT(r, sel.ActiveSpatial == SIMULCAST_SPATIAL_S0 && !sel.SwitchPending, "with the S0 keyframe the switch happens");

    /* 3. Fallback para cliente ou stream sem simulcast */
    VideoLayerSelector legacy_sel;
    video_layer_selector_init(&legacy_sel, "subscriber-legacy-browser", false);
    T_ASSERT(r, legacy_sel.FallbackToSingleStream == true, "fallback enabled for a client without support");
    T_ASSERT(r, video_simulcast_filter_packet(&legacy_sel, SIMULCAST_SPATIAL_S2, SVC_TEMPORAL_T2, false) == 1, "fallback forwards everything");
}

/* Achados QOS-01, QOS-05 e QOS-06 (rodada 1). */
void test_quality_high_rtt_and_branches(TestResult* r)
{
    t_start(r);
    /* QOS-01: satelite/LTE sem perda e RTT de base 300 ms: antes ia ao minimo e ficava; agora
     * sobe ate o maximo (o RTT nao aumenta, entao nao e fila) */
    VideoQualityController c;
    video_quality_controller_init(&c, VIDEO_DIR_EGRESS, NULL);
    for (int i = 0; i < 120; i++) video_quality_evaluate_network_feedback(&c, 0.0f, 300, 5);
    T_ASSERT(r, c.CurrentBitrateBps == c.Limits.MaxBitrateBps && c.CongestionState == CONGESTION_NORMAL,
             "base RTT 300 ms without loss: %u bps (state %d), expected the maximum %u", c.CurrentBitrateBps, (int)c.CongestionState, c.Limits.MaxBitrateBps);
    /* a fila crescendo (RTT subindo 250 ms sobre a base) continua sendo congestao */
    T_ASSERT(r, video_quality_evaluate_network_feedback(&c, 0.0f, 550, 5) == CONGESTION_CRITICAL, "RTT 250 ms above base is critical congestion");
    T_ASSERT(r, video_quality_evaluate_network_feedback(&c, 0.0f, 420, 5) == CONGESTION_WARNING, "RTT 120 ms above base is a warning");

    /* QOS-06: com alvo de 1 Mbps, o FPS so cai abaixo de 40% do alvo (400 kbps), nao em 1 Mbps fixo */
    VideoQualityLimits l;
    memset(&l, 0, sizeof l);
    l.MinBitrateBps = 100000; l.TargetBitrateBps = 1000000; l.MaxBitrateBps = 2000000;
    l.MinFps = 10; l.TargetFps = 30; l.MaxFps = 30;
    l.MinWidth = 320; l.MinHeight = 180; l.TargetWidth = 640; l.TargetHeight = 360; l.MaxWidth = 640; l.MaxHeight = 360;
    VideoQualityController b;
    video_quality_controller_init(&b, VIDEO_DIR_EGRESS, &l);
    video_quality_evaluate_network_feedback(&b, 6.0f, 50, 5);     /* 1 Mbps -> 700 kbps */
    T_ASSERT(r, b.CurrentBitrateBps == 700000 && b.CurrentFps == 30, "700 kbps of a 1 Mbps target keeps 30 qps (%u bps, %u qps)", b.CurrentBitrateBps, b.CurrentFps);
    video_quality_evaluate_network_feedback(&b, 6.0f, 50, 5);     /* -> 490 kbps */
    video_quality_evaluate_network_feedback(&b, 6.0f, 50, 5);     /* -> 343 kbps */
    T_ASSERT(r, b.CurrentFps == 10 && b.CurrentWidth == 640, "343 kbps: below 40%% of the target FPS drops, above 24%% the resolution stays (%u qps, %u px)", b.CurrentFps, b.CurrentWidth);

    /* QOS-05: ramo dividido nao e mexido; ramo isolado diz se mudou */
    VideoQualityController d;
    video_quality_controller_init(&d, VIDEO_DIR_EGRESS, NULL);
    uint32_t before = d.CurrentBitrateBps;
    T_ASSERT(r, !video_quality_adapt_receiver(&d, false, 9.0f, 40) && d.CurrentBitrateBps == before && d.DowngradeCount == 0, "split branch: nothing changes");
    T_ASSERT(r, video_quality_adapt_receiver(&d, true, 9.0f, 40) && d.CurrentBitrateBps < before, "isolated branch with loss: changes and says it changed");
    T_ASSERT(r, !video_quality_adapt_receiver(&d, true, 0.0f, 40), "clean isolated branch, before hysteresis: did not change");
}

/* Achados QOS-02, QOS-03 e QOS-04 (rodada 1). */
void test_simulcast_announced_layers_and_switch(TestResult* r)
{
    t_start(r);
    /* QOS-02: o publicador so manda S0 e S1; com banda de sobra nao se escolhe a S2 */
    VideoSimulcastConfig cfg;
    video_simulcast_config_init_default(&cfg, true, false);
    cfg.SpatialLayerCount = 2;
    VideoLayerSelector sel;
    video_layer_selector_init(&sel, "r", true);
    video_layer_selector_auto_select(&sel, &cfg, 10000000);
    T_ASSERT(r, sel.DesiredSpatial == SIMULCAST_SPATIAL_S1 && sel.DesiredTemporal == SVC_TEMPORAL_T2, "with S0 and S1 announced and spare bandwidth: S1/T2 (got S%d/T%d)", (int)sel.DesiredSpatial, (int)sel.DesiredTemporal);
    cfg.Layers[1][2].Active = false;
    video_layer_selector_auto_select(&sel, &cfg, 10000000);
    T_ASSERT(r, sel.DesiredSpatial == SIMULCAST_SPATIAL_S1 && sel.DesiredTemporal == SVC_TEMPORAL_T1, "S1/T2 desligada: S1/T1");
    video_layer_selector_auto_select(&sel, &cfg, 10000);
    T_ASSERT(r, sel.DesiredSpatial == SIMULCAST_SPATIAL_S0 && sel.DesiredTemporal == SVC_TEMPORAL_T0, "bandwidth below everything: the lowest layer");

    /* QOS-04: a troca espera o quadro-chave da camada nova; ate la segue a antiga */
    VideoLayerSelector t;
    video_layer_selector_init(&t, "t", true);
    video_simulcast_config_init_default(&cfg, true, false);
    video_layer_selector_auto_select(&t, &cfg, 1500000);           /* S1 (a inicial) */
    video_layer_selector_auto_select(&t, &cfg, 6000000);           /* pede S2 */
    T_ASSERT(r, t.SwitchPending && t.NeedsKeyframe && t.ActiveSpatial == SIMULCAST_SPATIAL_S1, "S2 requested: pending, asks keyframe, S1 goes on");
    T_ASSERT(r, video_simulcast_filter_packet(&t, SIMULCAST_SPATIAL_S1, SVC_TEMPORAL_T0, false) == 1, "until the switch, S1 keeps going");
    T_ASSERT(r, video_simulcast_filter_packet(&t, SIMULCAST_SPATIAL_S2, SVC_TEMPORAL_T0, false) == 0, "S2 without keyframe neither switches nor goes");
    T_ASSERT(r, video_simulcast_filter_packet(&t, SIMULCAST_SPATIAL_S2, SVC_TEMPORAL_T0, true) == 1 && t.ActiveSpatial == SIMULCAST_SPATIAL_S2 && !t.NeedsKeyframe,
             "the S2 keyframe makes the switch and goes");
    T_ASSERT(r, video_simulcast_filter_packet(&t, SIMULCAST_SPATIAL_S1, SVC_TEMPORAL_T0, false) == 0, "after the switch S1 stops");

    /* QOS-03: com SVC, quem assina S1 recebe tambem a base S0 (sem simulcast, S0 nao iria) */
    VideoSimulcastConfig svc;
    video_simulcast_config_init_default(&svc, true, true);
    VideoLayerSelector v;
    video_layer_selector_init(&v, "v", true);
    video_layer_selector_auto_select(&v, &svc, 1500000);
    T_ASSERT(r, v.ActiveSpatial == SIMULCAST_SPATIAL_S1 && v.Svc, "SVC, S1 active");
    T_ASSERT(r, video_simulcast_filter_packet(&v, SIMULCAST_SPATIAL_S0, SVC_TEMPORAL_T0, false) == 1, "SVC: the S0 base goes to whoever subscribes S1");
    T_ASSERT(r, video_simulcast_filter_packet(&v, SIMULCAST_SPATIAL_S2, SVC_TEMPORAL_T0, false) == 0, "SVC: S2, above, does not go");
    T_ASSERT(r, video_simulcast_filter_packet(&t, SIMULCAST_SPATIAL_S0, SVC_TEMPORAL_T0, false) == 0, "simulcast: S0 does not go to whoever is on S2");
}

void test_data_channel_timeline_sync(TestResult* r)
{
    t_start(r);

    VideoDataSyncManager mgr;
    int rc = video_datasync_init(&mgr, 64, 1);
    T_ASSERT(r, rc == 0, "queue initialized successfully");
    T_ASSERT(r, mgr.ChannelOpen == true, "channel open");
    T_ASSERT(r, mgr.CurrentEpoch == 1, "initial epoch = 1");

    /* 1. DataChannel ativo mesmo sem fluxo de video (Standby) */
    video_datasync_set_standby(&mgr, true);
    T_ASSERT(r, mgr.StandbyMode == true, "data channel active in standby mode");

    /* 2. Enfileiramento de metadados vinculados a PTS e frameId */
    VideoTimelineEntry e1;
    memset(&e1, 0, sizeof(e1));
    e1.Direction = VIDEO_DIR_EGRESS;
    e1.TrackId = 1001;
    e1.FrameId = 42;
    e1.PtsUs = 1000000; /* 1.0s */
    e1.Epoch = 1;
    e1.SchemaVersion = 1;
    strncpy(e1.ObjectType, "bounding_box", sizeof(e1.ObjectType) - 1);
    const char* payload_bb = "{\"class\":\"drone\",\"confidence\":0.97,\"box\":[100,120,300,400]}";
    memcpy(e1.Payload, payload_bb, strlen(payload_bb));
    e1.PayloadLen = strlen(payload_bb);
    e1.DeliveryMode = DATA_DELIVERY_RELIABLE_ORDERED;

    rc = video_datasync_push(&mgr, &e1);
    T_ASSERT(r, rc == 0, "e1 inserted successfully");
    T_ASSERT(r, mgr.TotalPushed == 1, "total pushed = 1");

    /* Insercao de entrada 2 (telemetria em 1.033s) */
    VideoTimelineEntry e2 = e1;
    e2.FrameId = 43;
    e2.PtsUs = 1033333; /* 1.033s */
    strncpy(e2.ObjectType, "telemetry", sizeof(e2.ObjectType) - 1);
    e2.DeliveryMode = DATA_DELIVERY_UNRELIABLE_TIMED;
    e2.MaxLifetimeUs = 50000; /* 50ms */
    e2.EnqueueTimeUs = 1033333;
    video_datasync_push(&mgr, &e2);

    /* 3. Match de entradas por PTS com janela de tolerancia de +- 33ms (33333us) */
    VideoTimelineEntry matched[4];
    uint32_t match_count = 0;
    rc = video_datasync_match_frame(&mgr, 1, 1000000, 10000, matched, 4, &match_count);
    T_ASSERT(r, rc == 0, "match ran successfully");
    T_ASSERT(r, match_count == 1, "exactly 1 object associated with the 1.0s frame");
    T_ASSERT(r, strcmp(matched[0].ObjectType, "bounding_box") == 0, "objeto recuperado: bounding_box");
    T_ASSERT(r, matched[0].FrameId == 42, "frameId correspondente = 42");

    /* 4. Protecao contra aplicacao de metadados antigos apos troca de epoca (Epoch Bump) */
    video_datasync_set_epoch(&mgr, 2);
    T_ASSERT(r, mgr.CurrentEpoch == 2, "new epoch = 2");

    /* Tentar inserir objeto com a epoca antiga (1) */
    VideoTimelineEntry stale_entry = e1;
    stale_entry.Epoch = 1;
    rc = video_datasync_push(&mgr, &stale_entry);
    T_ASSERT(r, rc == -2, "an object with an old epoch must be rejected");
    T_ASSERT(r, mgr.TotalEpochMismatchDropped == 1, "drop for epoch mismatch recorded");

    /* Match com epoca 2 nao deve retornar objetos da epoca 1 */
    match_count = 0;
    video_datasync_match_frame(&mgr, 2, 1000000, 100000, matched, 4, &match_count);
    T_ASSERT(r, match_count == 0, "no epoch 1 object recovered for epoch 2");

    /* 5. Purge de itens desatualizados ou expirados */
    uint32_t purged = video_datasync_purge_stale(&mgr, 2, 2000000);
    T_ASSERT(r, purged >= 1, "old epoch items purged");

    video_datasync_destroy(&mgr);
    T_ASSERT(r, mgr.Entries == NULL, "memory released without leaks");
}

/* Achados DC-01, DC-02 e DC-03 (rodada 1). */
static VideoTimelineEntry input_dc(vtime_us pts, DataDeliveryMode mode_value)
{
    VideoTimelineEntry e;
    memset(&e, 0, sizeof e);
    e.Epoch = 1;
    e.PtsUs = pts;
    e.FrameId = (vframe_id_t)(pts / 1000);
    e.DeliveryMode = mode_value;
    e.PayloadLen = 4;
    memcpy(e.Payload, &pts, 4);
    return e;
}

void test_data_channel_full_queue_and_single_delivery(TestResult* r)
{
    t_start(r);
    VideoDataSyncManager m;
    T_ASSERT(r, video_datasync_init(&m, 4, 1) == 0, "create");
    VideoTimelineEntry e;
    e = input_dc(1000, DATA_DELIVERY_RELIABLE_ORDERED); video_datasync_push(&m, &e);
    e = input_dc(2000, DATA_DELIVERY_UNRELIABLE_TIMED); video_datasync_push(&m, &e);
    e = input_dc(3000, DATA_DELIVERY_RELIABLE_ORDERED); video_datasync_push(&m, &e);
    e = input_dc(4000, DATA_DELIVERY_RELIABLE_ORDERED); video_datasync_push(&m, &e);
    /* DC-01: cheia, sai o de prazo mais antigo (2000), nao o confiavel mais antigo (1000) */
    e = input_dc(5000, DATA_DELIVERY_RELIABLE_ORDERED);
    T_ASSERT(r, video_datasync_push(&m, &e) == 0 && m.Count == 4 && m.TotalExpiredDropped == 1, "full with a deadline one: it leaves and the reliable one gets in");
    VideoTimelineEntry output[8];
    uint32_t n = 0;
    video_datasync_match_frame(&m, 1, 1000, 0, output, 8, &n);
    T_ASSERT(r, n == 1 && output[0].PtsUs == 1000, "the oldest reliable one (1000) stays in the queue");
    /* so confiaveis: o novo e recusado com erro, nada some */
    e = input_dc(6000, DATA_DELIVERY_RELIABLE_ORDERED);
    T_ASSERT(r, video_datasync_push(&m, &e) == -3 && m.TotalReliableRefused == 1 && m.Count == 4, "full of reliable ones only: refuses (-3) and counts");
    /* DC-02: a entrada entregue nao sai de novo */
    n = 9;
    video_datasync_match_frame(&m, 1, 1000, 0, output, 8, &n);
    T_ASSERT(r, n == 0, "the same entry came out again (%u)", n);
    video_datasync_match_frame(&m, 1, 4000, 0, output, 8, &n);
    T_ASSERT(r, n == 1 && output[0].PtsUs == 4000 && m.TotalDelivered == 2, "the other one comes out once");
    /* purge tira as entregues e mantem a ordem das outras */
    uint32_t took = video_datasync_purge_stale(&m, 1, 0);
    T_ASSERT(r, took == 2 && m.Count == 2, "purge removed %u (expected 2: both delivered), %u remained", took, m.Count);
    T_ASSERT(r, m.Entries[m.Tail].PtsUs == 3000 && m.Entries[(m.Tail + 1) % m.Capacity].PtsUs == 5000, "order kept: 3000, 5000");
    e = input_dc(7000, DATA_DELIVERY_RELIABLE_ORDERED);
    T_ASSERT(r, video_datasync_push(&m, &e) == 0 && m.Count == 3, "after the purge it fits again");
    /* DC-03: purge nao aloca (antes alocava e copiava a capacidade inteira a cada chamada) */
    MemPoolStats a, b;
    memop_get_stats(&a);
    for (int i = 0; i < 200; i++)
    {
        e = input_dc((vtime_us)(10000 + i), DATA_DELIVERY_UNRELIABLE_TIMED);
        e.MaxLifetimeUs = 1;
        e.EnqueueTimeUs = 0;
        video_datasync_push(&m, &e);
        video_datasync_purge_stale(&m, 1, 10);
    }
    memop_get_stats(&b);
    uint64_t allocated = b.alloc_count - a.alloc_count;
    video_datasync_destroy(&m);
    T_ASSERT(r, allocated < 20, "200 purges allocated %llu times", (unsigned long long)allocated);
}

void test_automatic_admission_and_moderation(TestResult* r)
{
    t_start(r);

    VideoAdmissionModerator mod;
    video_admission_init(&mod, true); /* RequireLobbyForGuests = true */

    /* 1. Registro de token pré-autorizado para drone/câmera */
    int rc = video_admission_register_token(&mod, "TOKEN_DRONE_SURVEILLANCE_SECRET_88", "drone-operacional-01", ROLE_PUBLISHER);
    T_ASSERT(r, rc == 0, "pre-authorization token registered");

    /* 2. Admissão automatica de dispositivo autorizado para streaming continuo */
    ParticipantRole role = ROLE_NONE;
    ParticipantAdmissionStatus status = video_admission_request_entry(&mod,
                                                                      "drone-operacional-01",
                                                                      "TOKEN_DRONE_SURVEILLANCE_SECRET_88",
                                                                      &role);
    T_ASSERT(r, status == ADMISSION_GRANTED_AUTO, "an authorized device gets in immediately without waiting");
    T_ASSERT(r, role == ROLE_PUBLISHER, "PUBLISHER role granted");
    T_ASSERT(r, video_moderation_can_publish(&mod, "drone-operacional-01") == true, "drone pode publicar video");

    /* 3. Visitante sem token em sala com lobby ativado vai para fila de espera */
    ParticipantRole guest_role = ROLE_NONE;
    ParticipantAdmissionStatus guest_status = video_admission_request_entry(&mod,
                                                                            "guest-anonymous-99",
                                                                            NULL,
                                                                            &guest_role);
    T_ASSERT(r, guest_status == ADMISSION_WAITING_LOBBY, "a visitor without token goes to the lobby");
    T_ASSERT(r, video_moderation_can_publish(&mod, "guest-anonymous-99") == false, "a visitor in the lobby cannot publish");
    T_ASSERT(r, video_moderation_can_subscribe(&mod, "guest-anonymous-99") == false, "a visitor in the lobby cannot receive");

    /* Moderador admite visitante manualmente */
    rc = video_moderation_admit_from_lobby(&mod, "guest-anonymous-99");
    T_ASSERT(r, rc == 0, "guest admitted manually by the moderator");
    T_ASSERT(r, video_moderation_can_subscribe(&mod, "guest-anonymous-99") == true, "admitted guest can now receive");
    T_ASSERT(r, video_moderation_can_publish(&mod, "guest-anonymous-99") == false, "but cannot publish (SUBSCRIBER role)");

    /* 4. Ações de moderação: muting de vídeo */
    video_moderation_set_video_mute(&mod, "drone-operacional-01", true);
    T_ASSERT(r, video_moderation_can_publish(&mod, "drone-operacional-01") == false, "video mutado impede publicacao");

    video_moderation_set_video_mute(&mod, "drone-operacional-01", false);
    T_ASSERT(r, video_moderation_can_publish(&mod, "drone-operacional-01") == true, "video desmutado restaura publicacao");

    /* 5. Revogação de papel e Kick */
    video_moderation_revoke_role(&mod, "drone-operacional-01", ROLE_SUBSCRIBER);
    T_ASSERT(r, video_moderation_can_publish(&mod, "drone-operacional-01") == false, "revoked role blocks publishing immediately");

    video_moderation_kick(&mod, "guest-anonymous-99", "security policy violation");
    T_ASSERT(r, video_moderation_can_subscribe(&mod, "guest-anonymous-99") == false, "kicked user loses all access");
}

/* Achados ADM-01 a ADM-04 (rodada 1). */
void test_admission_slots_kicked_and_demoted(TestResult* r)
{
    t_start(r);
    VideoAdmissionModerator* m = (VideoAdmissionModerator*)calloc(1, sizeof(VideoAdmissionModerator));
    T_ASSERT(r, m != NULL, "memory");
    video_admission_init(m, false);
    video_admission_register_token(m, "tok-camera", "camera-01", ROLE_PUBLISHER);
    /* ADM-04: 200 identificacoes que entram e saem cabem (antes, da 65a em diante eram recusadas) */
    int refused = 0;
    for (int i = 0; i < 200; i++)
    {
        char id[32];
        snprintf(id, sizeof id, "visitante-%d", i);
        ParticipantRole role_value;
        if (video_admission_request_entry(m, id, NULL, &role_value) != ADMISSION_GRANTED_AUTO) refused++;
        video_admission_leave(m, id);
    }
    uint32_t surplus = m->ParticipantCount;
    /* ADM-01: com token, expulso pede de novo e continua recusado */
    ParticipantRole role_value;
    T_ASSERT(r, video_admission_request_entry(m, "camera-01", "tok-camera", &role_value) == ADMISSION_GRANTED_AUTO && role_value == ROLE_PUBLISHER, "camera joins with the token");
    video_moderation_kick(m, "camera-01", "test");
    T_ASSERT(r, video_admission_request_entry(m, "camera-01", "tok-camera", &role_value) == ADMISSION_REJECTED && !video_moderation_can_publish(m, "camera-01"),
             "kicked with the token asks again: refused");
    video_admission_leave(m, "camera-01");
    T_ASSERT(r, video_admission_request_entry(m, "camera-01", "tok-camera", &role_value) == ADMISSION_REJECTED, "leaving does not erase the kick");
    /* ADM-02: visitante expulso (sem sala de espera) nao volta como assinante */
    video_admission_request_entry(m, "visitante-x", NULL, &role_value);
    video_moderation_kick(m, "visitante-x", NULL);
    T_ASSERT(r, video_admission_request_entry(m, "visitante-x", NULL, &role_value) == ADMISSION_REJECTED && !video_moderation_can_subscribe(m, "visitante-x"),
             "kicked visitor: refused, no subscription");
    /* ADM-03: rebaixar publicador a assinante tira so a publicacao */
    video_admission_register_token(m, "tok-drone", "drone-01", ROLE_PUBLISHER);
    video_admission_request_entry(m, "drone-01", "tok-drone", &role_value);
    T_ASSERT(r, video_moderation_revoke_role(m, "drone-01", ROLE_SUBSCRIBER) == 0, "rebaixar");
    T_ASSERT(r, !video_moderation_can_publish(m, "drone-01") && video_moderation_can_subscribe(m, "drone-01"), "demoted: does not publish, keeps subscribing");
    T_ASSERT(r, video_moderation_revoke_role(m, "drone-01", ROLE_NONE) == 0 && !video_moderation_can_subscribe(m, "drone-01"), "to no role: no subscription");
    free(m);
    T_ASSERT(r, refused == 0, "%d of 200 visitors refused with an empty table (the table was not cleared)", refused);
    T_ASSERT(r, surplus == 0, "%u slots taken after everyone left", surplus);
}

/* Achado SIG-05 (rodada 1): so as transicoes do ciclo de vida; de CLOSED nao se sai. */
void test_contracts_session_transitions(TestResult* r)
{
    t_start(r);
    VideoLogicalSession s;
    video_session_init(&s, "s", "p");
    T_ASSERT(r, !video_session_set_state(&s, VSESSION_ACTIVE) && s.State == VSESSION_CREATED, "created -> active without negotiating is refused");
    T_ASSERT(r, !video_session_set_state(&s, VSESSION_PAUSED), "created -> paused is refused");
    T_ASSERT(r, video_session_set_state(&s, VSESSION_NEGOTIATING) && video_session_set_state(&s, VSESSION_ACTIVE), "created -> negotiating -> active");
    T_ASSERT(r, video_session_set_state(&s, VSESSION_PAUSED) && video_session_set_state(&s, VSESSION_ACTIVE), "active -> paused -> active");
    T_ASSERT(r, video_session_set_state(&s, VSESSION_NEGOTIATING) && video_session_set_state(&s, VSESSION_ACTIVE), "renegotiation: active -> negotiating -> active");
    T_ASSERT(r, video_session_set_state(&s, VSESSION_ACTIVE), "the same state again is accepted");
    T_ASSERT(r, video_session_set_state(&s, VSESSION_CLOSING) && !video_session_set_state(&s, VSESSION_ACTIVE), "closing -> active is refused");
    T_ASSERT(r, video_session_set_state(&s, VSESSION_CLOSED), "fechando -> fechada");
    T_ASSERT(r, !video_session_set_state(&s, VSESSION_ACTIVE) && !video_session_set_state(&s, VSESSION_NEGOTIATING) && s.State == VSESSION_CLOSED, "there is no way out of closed");
    T_ASSERT(r, !video_session_set_state(&s, (VideoSessionState)99), "a state that does not exist is refused");
    VideoLogicalSession t;
    video_session_init(&t, "t", "p");
    T_ASSERT(r, video_session_set_state(&t, VSESSION_CLOSED), "close directly from created");
}

/* Achado PIPE-03 (rodada 1): perfil diferente, ou nivel acima do que o receptor decodifica,
 * nao e encaminhado direto. Perfil 0 (nao informado) aceita qualquer. */
void test_contracts_profile_and_level(TestResult* r)
{
    t_start(r);
    VideoForwardReason why;
    VideoStreamConfig source = { VCODEC_H264, 1280, 720, 30, 2000, 100, 31 };       /* High 3.1 */
    VideoStreamConfig base  = { VCODEC_H264, 1280, 720, 30, 2000, 66, 31 };        /* Baseline 3.1 */
    VideoStreamConfig level = { VCODEC_H264, 1280, 720, 30, 2000, 100, 30 };       /* High 3.0 */
    VideoStreamConfig above = { VCODEC_H264, 1280, 720, 30, 2000, 100, 40 };       /* High 4.0 */
    VideoStreamConfig free_slot = { VCODEC_H264, 1280, 720, 30, 2000, 0, 0 };
    T_ASSERT(r, video_forward_evaluate(&source, &base, &why) == TRANSCODE_REQUIRED && why == REASON_PROFILE_INCOMPATIBLE, "High for who only decodes Baseline");
    T_ASSERT(r, video_forward_evaluate(&source, &level, &why) == TRANSCODE_REQUIRED && why == REASON_PROFILE_INCOMPATIBLE, "level 3.1 for who decodes up to 3.0");
    T_ASSERT(r, video_forward_evaluate(&source, &above, &why) == FORWARD_DIRECT, "level 3.1 for who decodes up to 4.0: direct");
    T_ASSERT(r, video_forward_evaluate(&source, &free_slot, &why) == FORWARD_DIRECT, "receiver without profile or level: direct");
    T_ASSERT(r, video_forward_evaluate(&free_slot, &base, &why) == FORWARD_DIRECT, "source without a declared profile: direct");
}

/* Achados SFU-05 e SFU-06 (rodada 1): a sala nao libera a conexao de quem chamou, e um
 * participante nao muda de lugar quando outro sai (o ponteiro de find continua dele). */
void test_sfu_fixed_slots_and_caller_connection(TestResult* r)
{
    t_start(r);
    VideoRoom room;
    int connection_a = 1, connection_c = 3;
    video_room_init(&room, "room", "Room", 4);
    T_ASSERT(r, video_room_add_participant(&room, "a", "A", ROLE_PUBLISHER, &connection_a, 10) == 0, "a in slot 0");
    T_ASSERT(r, video_room_add_participant(&room, "b", "B", ROLE_SUBSCRIBER, NULL, 20) == 1, "b in slot 1");
    T_ASSERT(r, video_room_add_participant(&room, "c", "C", ROLE_SUBSCRIBER, &connection_c, 30) == 2, "c in slot 2");
    VideoParticipant* pc = video_room_find_participant(&room, "c");
    T_ASSERT(r, pc && pc->Connection == &connection_c && pc->JoinTimeMs == 30, "c with the connection and the instant given");
    T_ASSERT(r, video_room_remove_participant(&room, "a") == 1, "a leaves");
    T_ASSERT(r, connection_a == 1, "a's connection was not touched");
    T_ASSERT(r, pc == video_room_find_participant(&room, "c") && strcmp(pc->ParticipantId, "c") == 0, "c's pointer is still c's after a left");
    T_ASSERT(r, room.ParticipantCount == 2, "2 in the room");
    T_ASSERT(r, video_room_remove_participant(&room, "a") == 0, "leaving again: was not there");
    T_ASSERT(r, video_room_add_participant(&room, "d", "D", ROLE_SUBSCRIBER, NULL, 40) == 0, "d takes the free slot");
    char long_item[80]; memset(long_item, 'x', sizeof long_item - 1); long_item[sizeof long_item - 1] = 0;
    T_ASSERT(r, video_room_add_participant(&room, long_item, "", ROLE_SUBSCRIBER, NULL, 0) == -1, "an id that does not fit is refused (truncated it would become another)");
    T_ASSERT(r, video_room_add_participant(&room, "", "", ROLE_SUBSCRIBER, NULL, 0) == -1, "an empty id is refused");
}

/* Achado SFU-08 (rodada 1): a espera nao transborda com multiplicador grande, e o sorteio fica
 * dentro da faixa e e reproduzivel pela semente. */
void test_sfu_backoff_without_overflow_and_jitter(TestResult* r)
{
    t_start(r);
    VideoReconnectionPolicy pol;
    VideoReconnectionState st;
    video_reconnect_policy_init(&pol, 40, 1000, 60000, 0x80000000u);   /* 2^31: em 32 bits o produto da 0 */
    video_reconnect_state_init(&st);
    uint32_t last = 0;
    for (int i = 0; i < 40; i++)
    {
        uint32_t d = video_reconnect_on_failure(&st, &pol, (vtime_us)i);
        T_ASSERT(r, d >= 1000 && d <= 60000, "attempt %d: wait %u outside [1000, 60000]", i + 1, d);
        T_ASSERT(r, d >= last, "attempt %d: wait %u lower than the previous %u (overflowed)", i + 1, d, last);
        last = d;
    }
    T_ASSERT(r, video_reconnect_on_failure(&st, &pol, 41) == 0, "after the maximum: 0");
    video_reconnect_policy_init(&pol, 10, 100, 1000, 2);
    pol.JitterPct = 50;
    VideoReconnectionState s1, s2;
    video_reconnect_state_init(&s1); video_reconnect_state_init(&s2);
    s1.Seed = s2.Seed = 1234;
    int varied = 0;
    for (int i = 0; i < 10; i++)
    {
        uint32_t base = i == 0 ? 100 : (s1.NextDelayMs * 2 > 1000 ? 1000 : s1.NextDelayMs * 2);
        uint32_t d1 = video_reconnect_on_failure(&s1, &pol, 0), d2 = video_reconnect_on_failure(&s2, &pol, 0);
        T_ASSERT(r, d1 == d2, "same seed, same wait (%u x %u)", d1, d2);
        T_ASSERT(r, d1 <= base && d1 >= base - base / 2, "attempt %d: wait %u outside [%u, %u]", i + 1, d1, base - base / 2, base);
        if (d1 != base) varied = 1;
    }
    T_ASSERT(r, varied, "with JitterPct 50 some wait has to come out below the base");
}

/* ---- Fase 8.7: o roteador da sala (video_sfu_router) ---------------------------------------------
 * Conexoes falsas (enderecos de inteiros); as funcoes de saida anotam o que sairia. Confere:
 * encaminhamento so para quem assina, sem copiar o quadro errado; o video de quem chega comeca num
 * quadro-chave (pedido ao publicador); o tempo de captura segue o timestamp RTP do publicador
 * (inclusive na volta dos 32 bits) e o deslocamento entre video e audio pelo SR passa intacto;
 * pedidos de chave dos assinantes com intervalo minimo; e a moderacao a cada quadro (achado ADM-05):
 * expulsar para o encaminhamento e fecha as conexoes, rebaixar bloqueia e a volta espera a chave,
 * silenciar o video nao corta o audio e vice-versa; a conexao que cai sai sem Fecha; quem sai
 * pode voltar e o expulso nao. */

#include "realtime_video/core/sfu_router.h"

typedef struct
{
    int  sends, per_connection[16][2], requests[16], closedCount[16], n_closed;
    uint64_t last_capture[16][2];
    uint8_t  last_byte[16];
    int  fail;
} R87;

static int c87[16];
static int r87_idx(void* c) { return (int)((int*)c - c87) & 15; }

static int r87_send(void* u, void* c, SfuMedia m, const uint8_t* q, size_t n, uint64_t cap)
{
    R87* x = (R87*)u;
    if (x->fail) return -1;
    int k = r87_idx(c);
    x->sends++; x->per_connection[k][m]++; x->last_capture[k][m] = cap; x->last_byte[k] = n ? q[0] : 0;
    return 0;
}
static int  r87_ask(void* u, void* c) { ((R87*)u)->requests[r87_idx(c)]++; return 0; }
static void r87_close(void* u, void* c) { R87* x = (R87*)u; x->closedCount[r87_idx(c)]++; x->n_closed++; }

#define C87(n) ((void*)&c87[(n)])

void test_sfu_router_forwards_and_moderates(TestResult* r)
{
    t_start(r);
    VideoRoom* room_ref = (VideoRoom*)calloc(1, sizeof(VideoRoom));
    VideoAdmissionModerator* mod = (VideoAdmissionModerator*)calloc(1, sizeof(VideoAdmissionModerator));
    VideoSfuRouter* rt = (VideoSfuRouter*)calloc(1, sizeof(VideoSfuRouter));
    T_ASSERT(r, room_ref && mod && rt, "memory");
    R87 x; memset(&x, 0, sizeof x);
    SfuOutput s = { r87_send, r87_ask, r87_close, &x };
    video_room_init(room_ref, "room", "Room", 8);
    video_admission_init(mod, false);
    video_admission_register_token(mod, "tok-a", "a", ROLE_PUBLISHER);
    video_admission_register_token(mod, "tok-b", "b", ROLE_PUBLISHER);
    sfu_router_init(rt, room_ref, mod, &s);
    ParticipantRole role_value;
    const char* ids[3] = { "a", "b", "c" };
    const char* toks[3] = { "tok-a", "tok-b", NULL };
    for (int i = 0; i < 3; i++)
    {
        T_ASSERT(r, video_admission_request_entry(mod, ids[i], toks[i], &role_value) == ADMISSION_GRANTED_AUTO, "%s entra", ids[i]);
        T_ASSERT(r, video_room_add_participant(room_ref, ids[i], ids[i], role_value, NULL, 0) >= 0, "%s in the room", ids[i]);
    }
    /* conexoes: 1 pub a, 2 pub b, 3 b<-a, 4 c<-a, 5 c<-b, 6 a<-b */
    T_ASSERT(r, sfu_router_publish(rt, "outside", C87(9)) < 0, "who is not in the room does not publish");
    T_ASSERT(r, sfu_router_publish(rt, "a", C87(1)) >= 0, "a publishes");
    T_ASSERT(r, sfu_router_publish(rt, "a", C87(7)) < 0 && sfu_router_publish(rt, "b", C87(1)) < 0, "repeated publication or repeated connection");
    T_ASSERT(r, sfu_router_subscribe(rt, "a", "a", C87(8), 0) < 0, "subscribe to itself");
    T_ASSERT(r, sfu_router_subscribe(rt, "outside", "a", C87(8), 0) < 0, "subscriber outside the room");
    T_ASSERT(r, sfu_router_subscribe(rt, "b", "a", C87(3), 1000) >= 0 && x.requests[1] == 1, "b subscribes a: keyframe requested from a");
    T_ASSERT(r, sfu_router_subscribe(rt, "c", "a", C87(4), 2000) >= 0 && x.requests[1] == 2, "c subscribes a: keyframe requested again (a newcomer does not wait)");
    T_ASSERT(r, sfu_router_subscribe(rt, "c", "b", C87(5), 2000) >= 0 && x.requests[2] == 0, "c subscribes b before b publishes");
    T_ASSERT(r, sfu_router_subscribe(rt, "c", "b", C87(10), 2000) < 0, "repeated subscription");

    uint8_t d[8] = { 0 };
    SfuFrame q; memset(&q, 0, sizeof q);
    q.Data = d; q.N = sizeof d; q.CaptureNtpUs = -1;
    /* video de a: delta antes da chave nao sai; a chave e o que vem depois saem para b e c */
    q.Media = SFU_MEDIA_VIDEO; q.Ts = 0xFFFFF000u; d[0] = 1;
    int left1 = sfu_router_frame(rt, C87(1), &q, 1000000);
    q.Key = 1; q.Ts += 3000; d[0] = 2;
    int left2 = sfu_router_frame(rt, C87(1), &q, 1033333);
    uint64_t cap_key = x.last_capture[3][0];
    q.Key = 0; q.Ts += 3000; d[0] = 3;                                  /* passa pela volta dos 32 bits */
    int left3 = sfu_router_frame(rt, C87(1), &q, 1066666);
    T_ASSERT(r, left1 == 0 && left2 == 2 && left3 == 2 && x.per_connection[3][0] == 2 && x.per_connection[4][0] == 2 && x.last_byte[4] == 3,
             "before keyframe %d, at keyframe %d, after %d (b %d, c %d frames)", left1, left2, left3, x.per_connection[3][0], x.per_connection[4][0]);
    T_ASSERT(r, sfu_router_subscription(rt, "b", "a")->BeforeKeyframe == 1, "the delta before the keyframe counted");
    T_ASSERT(r, x.last_capture[3][0] - cap_key == 33333, "time follows RTP across the 32-bit wrap: %lld us between frames",
             (long long)(x.last_capture[3][0] - cap_key));
    T_ASSERT(r, x.per_connection[5][0] == 0 && x.per_connection[6][0] == 0, "only who subscribes a receives a's video");

    /* b publica: c (que ja assinava) espera a chave; o SR de b ancora video e audio juntos */
    T_ASSERT(r, sfu_router_publish(rt, "b", C87(2)) >= 0, "b publishes");
    T_ASSERT(r, sfu_router_subscribe(rt, "a", "b", C87(6), 1400000) >= 0 && x.requests[2] == 1, "a subscribes b: keyframe requested from b");
    q.Media = SFU_MEDIA_VIDEO; q.Key = 1; q.Ts = 90000; q.CaptureNtpUs = 5000000; d[0] = 9;
    sfu_router_frame(rt, C87(2), &q, 1500000);
    q.Media = SFU_MEDIA_AUDIO; q.Key = 0; q.Ts = 48000; q.CaptureNtpUs = 5020000;
    sfu_router_frame(rt, C87(2), &q, 2000000);                         /* chega 500 ms depois, mas foi capturado 20 ms depois */
    T_ASSERT(r, x.per_connection[5][0] == 1 && x.per_connection[6][0] == 1 && x.per_connection[5][1] == 1, "b's video and audio reach a and c");
    T_ASSERT(r, x.last_capture[5][1] - x.last_capture[5][0] == 20000, "b's audio goes out %lld us after the video (the SR said 20000)",
             (long long)(x.last_capture[5][1] - x.last_capture[5][0]));
    q.Ts += 960; q.CaptureNtpUs = -1;
    sfu_router_frame(rt, C87(2), &q, 2020000);
    T_ASSERT(r, x.last_capture[5][1] - x.last_capture[5][0] == 40000, "the next audio packet, 20 ms later by RTP");

    /* pedido de chave de um assinante: vai ao publicador, com intervalo minimo */
    int p0 = x.requests[1];
    int k1 = sfu_router_request_keyframe(rt, C87(3), 2100000);
    int k2 = sfu_router_request_keyframe(rt, C87(4), 2200000);
    int k3 = sfu_router_request_keyframe(rt, C87(4), 2500000);
    T_ASSERT(r, k1 == 1 && k2 == 0 && k3 == 1 && x.requests[1] == p0 + 2, "keyframe requests: %d %d %d (2 reach a, the middle one is held)", k1, k2, k3);
    T_ASSERT(r, sfu_router_request_keyframe(rt, C87(1), 0) == -1, "the publishing connection is not a subscription one");

    /* silenciar: o video de a para, o audio continua; depois o contrario */
    video_moderation_set_video_mute(mod, "a", true);
    q.Media = SFU_MEDIA_VIDEO; q.Key = 0; q.Ts = 3000; q.CaptureNtpUs = -1;
    int v_muted = sfu_router_frame(rt, C87(1), &q, 3100000);
    q.Media = SFU_MEDIA_AUDIO; q.Ts = 0;
    int a_with_video_muted = sfu_router_frame(rt, C87(1), &q, 3100000);
    video_moderation_set_video_mute(mod, "a", false);
    video_moderation_set_audio_mute(mod, "a", true);
    int a_muted = sfu_router_frame(rt, C87(1), &q, 3120000);
    q.Media = SFU_MEDIA_VIDEO; q.Ts = 6000;
    int v_return_delta = sfu_router_frame(rt, C87(1), &q, 3133333);
    q.Key = 1; q.Ts = 9000;
    int v_return_key = sfu_router_frame(rt, C87(1), &q, 3166666);
    video_moderation_set_audio_mute(mod, "a", false);
    T_ASSERT(r, v_muted == 0 && a_with_video_muted == 2 && a_muted == 0, "video muted: video %d, audio %d; audio muted: audio %d", v_muted, a_with_video_muted, a_muted);
    T_ASSERT(r, v_return_delta == 0 && v_return_key == 2, "video comes back on a keyframe (delta %d, keyframe %d)", v_return_delta, v_return_key);

    /* rebaixar a: nada sai; de volta a publicador, o video espera a chave */
    video_moderation_revoke_role(mod, "a", ROLE_SUBSCRIBER);
    q.Key = 1; q.Ts = 12000;
    int downgraded = sfu_router_frame(rt, C87(1), &q, 3200000);
    T_ASSERT(r, downgraded == 0 && sfu_router_publication(rt, "a")->Blocked[0] >= 2, "downgraded: %d outputs", downgraded);
    T_ASSERT(r, x.per_connection[6][0] == 1, "demoted a keeps subscribing b (b's video already reached it)");
    video_moderation_revoke_role(mod, "a", ROLE_PUBLISHER);
    q.Key = 0; q.Ts = 15000;
    int return_delta = sfu_router_frame(rt, C87(1), &q, 3233333);
    q.Key = 1; q.Ts = 18000;
    int return_key = sfu_router_frame(rt, C87(1), &q, 3266666);
    T_ASSERT(r, return_delta == 0 && return_key == 2, "publisher again: delta %d, keyframe %d", return_delta, return_key);

    /* ADM-05: expulsar b para o encaminhamento e fecha as conexoes dele e as que o assinavam */
    int closed = sfu_router_kick(rt, "b", "test");
    T_ASSERT(r, closed == 4 && x.closedCount[2] == 1 && x.closedCount[3] == 1 && x.closedCount[5] == 1 && x.closedCount[6] == 1 && x.closedCount[4] == 0,
             "kicking b closed %d connections (pub b, b<-a, c<-b, a<-b)", closed);
    q.Media = SFU_MEDIA_VIDEO; q.Key = 1; q.Ts = 180000;
    T_ASSERT(r, sfu_router_frame(rt, C87(2), &q, 11000000) == -1, "the frame of kicked b goes to nobody");
    q.Ts = 21000;
    T_ASSERT(r, sfu_router_frame(rt, C87(1), &q, 3300000) == 1, "a's video goes only to c (b left)");
    T_ASSERT(r, video_admission_request_entry(mod, "b", "tok-b", &role_value) == ADMISSION_REJECTED && !video_room_find_participant(room_ref, "b"),
             "kicked b does not come back, not even with the token, and left the room");
    T_ASSERT(r, sfu_router_kick(rt, "nobody", NULL) == -1, "kick who is not there");

    /* a conexao que cai sai sem Fecha; quem sai pode voltar */
    int closed_before = x.n_closed;
    T_ASSERT(r, sfu_router_connection_lost(rt, C87(4)) == 1 && sfu_router_connection_lost(rt, C87(4)) == 0 && x.n_closed == closed_before, "c<-a dropped");
    T_ASSERT(r, sfu_router_frame(rt, C87(1), &q, 3333333) == 0, "a without subscribers");
    T_ASSERT(r, sfu_router_leave(rt, "a") == 1 && x.closedCount[1] == 1, "a leaves: the publication closes");
    T_ASSERT(r, video_admission_request_entry(mod, "a", "tok-a", &role_value) == ADMISSION_GRANTED_AUTO, "who left can come back");
    /* falha no envio e contada */
    video_room_add_participant(room_ref, "a", "a", role_value, NULL, 0);
    sfu_router_publish(rt, "a", C87(1));
    sfu_router_subscribe(rt, "c", "a", C87(4), 5000000);
    x.fail = 1; q.Key = 1;
    sfu_router_frame(rt, C87(1), &q, 5100000);
    T_ASSERT(r, sfu_router_subscription(rt, "c", "a")->Failures[0] == 1, "send failure counted");
    /* o assinante sem permissao (papel retirado) nao recebe, mesmo com a assinatura no roteador */
    x.fail = 0;
    int before_c = x.per_connection[4][0];
    video_moderation_revoke_role(mod, "c", ROLE_NONE);
    q.Ts += 3000;
    int without_permission = sfu_router_frame(rt, C87(1), &q, 5200000);
    T_ASSERT(r, without_permission == 0 && x.per_connection[4][0] == before_c && sfu_router_subscription(rt, "c", "a")->Blocked[0] == 1,
             "c without a role received %d frames", without_permission);
    free(rt); free(mod); free(room_ref);
}

/* ---- Fase 8.8: metadados de um video da biblioteca (core/file_metadata) ---------------------------
 * WebVTT com BOM, cabecalho, NOTE, identificador de deixa, texto de duas linhas, "mm:ss.mmm" e uma
 * linha de tempo ruim; objetos.txt com comentario, linha ruim e fora de ordem. Confere a leitura, a
 * ordem, a carga util (texto escapado), a ida para a linha do tempo (tempo da sessao, epoca, aos
 * poucos), a entrega unica no quadro certo, a epoca anterior ainda casando ate a purga e o objeto
 * vencido saindo enquanto a legenda fica. */

#include "realtime_video/core/file_metadata.h"

void test_file_metadata_on_timeline(TestResult* r)
{
    t_start(r);
    static const char VTT[] =
        "\xEF\xBB\xBFWEBVTT - subtitles\r\n\r\n"
        "NOTE this is not a subtitle\r\n00:00:09.000 --> 00:00:10.000\r\n\r\n"
        "1\r\n00:00:01.000 --> 00:00:02.000\r\nFirst \"line\"\r\nsecond\r\n\r\n"
        "00:05.500 --> 00:06.000 align:center\r\nB\r\n\r\n"
        "00:00:07.000 --> 00:00:06.000\r\nRUIM\r\n";
    static const char OBJ[] =
        "# t_ms x y w h label\n"
        "66 30 40 50 60 three\n"
        "0 10 20 30 40 zero\n"
        "33 20 30 40 50\n"
        "this is not an object\n"
        "100 1 1 0 5 no-width\n";
    VideoMetaFile m; memset(&m, 0, sizeof m);
    int nv = video_meta_parse_vtt(&m, VTT, sizeof VTT - 1);
    int in = video_meta_parse_objects(&m, OBJ, sizeof OBJ - 1);
    T_ASSERT(r, nv == 2 && in == 3 && m.Subtitles == 2 && m.Objects == 3, "read: %d subtitles (expected 2), %d objects (expected 3)", nv, in);
    T_ASSERT(r, m.BadLines == 3, "bad lines %d (expected 3: the inverted time, the text and the 0 width)", m.BadLines);
    int order = 1;
    for (int i = 1; i < m.N; i++) if (m.Items[i].T < m.Items[i - 1].T) order = 0;
    T_ASSERT(r, order && m.Items[0].T == 0 && m.Items[1].T == 33000 && m.Items[2].T == 66000 && m.Items[3].T == 1000000 && m.Items[4].T == 5500000,
             "time order: %lld %lld %lld %lld %lld", (long long)m.Items[0].T, (long long)m.Items[1].T, (long long)m.Items[2].T, (long long)m.Items[3].T, (long long)m.Items[4].T);
    T_ASSERT(r, m.Items[3].Subtitle && m.Items[3].Dur == 1000000 && !strcmp(m.Items[3].Text, "First \"line\"\nsecond"), "two-line subtitle: '%s'", m.Items[3].Text);
    T_ASSERT(r, !strcmp(m.Items[0].Text, "zero") && m.Items[0].W == 30 && m.Items[1].Text[0] == 0, "objects with and without label");

    VideoDataSyncManager ds;
    T_ASSERT(r, video_datasync_init(&ds, 16, 2) == 0, "timeline");
    video_datasync_set_channel_open(&ds, true);
    /* aos poucos: ate 50 ms do arquivo entram so os objetos de 0 e 33 ms */
    int p1 = video_meta_push_until(&m, &ds, 50000, 5000000, 2);
    int p2 = video_meta_push_until(&m, &ds, 1000000, 5000000, 2);
    T_ASSERT(r, p1 == 2 && p2 == 2 && ds.Count == 4, "%d got in and then %d (expected 2 and 2)", p1, p2);
    VideoTimelineEntry e[4]; uint32_t n = 0;
    video_datasync_match_frame(&ds, 2, 5033333, 16666, e, 4, &n);
    T_ASSERT(r, n == 1 && e[0].PtsUs == 5033000 && !strcmp(e[0].ObjectType, "box") && e[0].DeliveryMode == DATA_DELIVERY_UNRELIABLE_TIMED,
             "the 33 ms frame (session 5.033 s) took %u items", n);
    T_ASSERT(r, strstr((const char*)e[0].Payload, "\"type\":\"box\",\"x\":20,\"y\":30,\"w\":40,\"h\":50,\"label\":\"\"") != NULL, "box load: %s", (const char*)e[0].Payload);
    video_datasync_match_frame(&ds, 2, 5033333, 16666, e, 4, &n);
    T_ASSERT(r, n == 0, "the same item does not come out twice");
    video_datasync_match_frame(&ds, 2, 6000000, 16666, e, 4, &n);
    T_ASSERT(r, n == 1 && e[0].DeliveryMode == DATA_DELIVERY_RELIABLE_ORDERED &&
             strstr((const char*)e[0].Payload, "\"text\":\"First \\\"line\\\"\\nsecond\",\"dur\":1000000") != NULL,
             "the subtitle in the 1 s frame: %s", n ? (const char*)e[0].Payload : "(nothing)");
    /* objeto de 66 ms nao pego: vence 1 s depois do quadro dele; a legenda de 5,5 s fica */
    video_meta_push_until(&m, &ds, 6000000, 5000000, 2);
    video_datasync_purge_stale(&ds, 2, 5000000 + 66000 + 1100000);
    uint32_t expired = ds.TotalExpiredDropped;
    video_datasync_match_frame(&ds, 2, 5000000 + 66000, 16666, e, 4, &n);
    uint32_t n66 = n;
    video_datasync_match_frame(&ds, 2, 10500000, 16666, e, 4, &n);
    T_ASSERT(r, expired >= 1 && n66 == 0 && n == 1, "expired object %u (taken later: %u), 5.5 s subtitle %u", expired, n66, n);
    /* volta: epoca 3; o que ficou da 2 ainda casa ate a purga com a epoca 3 */
    video_meta_restart(&m);
    video_datasync_set_epoch(&ds, 3);
    T_ASSERT(r, video_meta_push_until(&m, &ds, 50000, 13000000, 2) == 0, "an old epoch does not get in after the switch");
    video_meta_restart(&m);
    int p3 = video_meta_push_until(&m, &ds, 50000, 13000000, 3);
    video_datasync_match_frame(&ds, 3, 13000000, 16666, e, 4, &n);
    T_ASSERT(r, p3 == 2 && n == 1 && e[0].Epoch == 3 && e[0].PtsUs == 13000000, "the new round: %d items, %u in frame 0 of epoch 3", p3, n);
    video_datasync_destroy(&ds);
    video_meta_free(&m);
    T_ASSERT(r, m.Items == NULL && m.N == 0, "liberado");
}


/* PIPE-03 completo (8.11): o reempacotamento e escolhido -- o formato dos NALs (codigo de inicio x
 * prefixo de tamanho) e os parametros fora de banda --, e o perfil e o nivel saem do SPS (H.264 e
 * H.265, este com bytes de prevencao de emulacao no meio). */
void test_contracts_repackaging_and_sps(TestResult* r)
{
    t_start(r);
    VideoForwardReason why;
    VideoStreamConfig rtp   = { VCODEC_H264, 1280, 720, 30, 2000, 100, 31, VFORMAT_ANNEXB, 0 };   /* do navegador: Annex-B, SPS nos quadros-chave */
    VideoStreamConfig mp4   = { VCODEC_H264, 1280, 720, 30, 2000, 100, 31, VFORMAT_LENGTH, 1 };   /* um MP4: prefixo de tamanho, exige o avcC */
    VideoStreamConfig other = { VCODEC_H264, 1280, 720, 30, 2000, 100, 31, VFORMAT_ANNEXB, 0 };
    VideoStreamConfig requires = { VCODEC_H264, 1280, 720, 30, 2000, 0, 0, VFORMAT_ANNEXB, 1 };       /* Annex-B, mas exige SPS/PPS fora de banda */
    VideoStreamConfig comsps = rtp; comsps.ParamsOutOfBand = 1;
    VideoStreamConfig base  = { VCODEC_H264, 1280, 720, 30, 2000, 66, 31, VFORMAT_LENGTH, 1 };
    T_ASSERT(r, video_forward_evaluate(&rtp, &other, &why) == FORWARD_DIRECT && why == REASON_MATCHING_CODEC_AND_PROFILE, "same format: direct");
    T_ASSERT(r, video_forward_evaluate(&rtp, &mp4, &why) == FORWARD_REPACK && why == REASON_REPACK_REQUIRED, "Annex-B to MP4: repackage");
    T_ASSERT(r, video_forward_evaluate(&mp4, &other, &why) == FORWARD_REPACK && why == REASON_REPACK_REQUIRED, "MP4 to Annex-B: repackage");
    T_ASSERT(r, video_forward_evaluate(&rtp, &requires, &why) == FORWARD_REPACK && why == REASON_REPACK_REQUIRED, "the receiver requires out-of-band SPS/PPS, the source only sends in-band: repackage");
    T_ASSERT(r, video_forward_evaluate(&comsps, &requires, &why) == FORWARD_DIRECT, "the source has out-of-band SPS/PPS: direct");
    T_ASSERT(r, video_forward_evaluate(&rtp, &base, &why) == TRANSCODE_REQUIRED && why == REASON_PROFILE_INCOMPATIBLE, "an incompatible profile beats repackaging");
    T_ASSERT(r, strcmp(video_forward_reason_name(REASON_REPACK_REQUIRED), "Unknown") != 0, "the new reason has a name");
    /* SPS */
    static const uint8_t sps264[] = { 0x67, 0x64, 0x00, 0x1F, 0xAC, 0xD9, 0x40, 0x50 };
    static const uint8_t sps265[] = { 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x5D, 0xA0, 0x02 };
    static const uint8_t pps264[] = { 0x68, 0xEB, 0xE3, 0xCB };
    VideoStreamConfig c; memset(&c, 0, sizeof c);
    T_ASSERT(r, video_stream_config_from_sps(&c, VCODEC_H264, sps264, sizeof sps264) == 1 && c.Profile == 100 && c.Level == 31, "SPS H.264: High 3.1 (%d %d)", c.Profile, c.Level);
    memset(&c, 0, sizeof c);
    T_ASSERT(r, video_stream_config_from_sps(&c, VCODEC_H265, sps265, sizeof sps265) == 1 && c.Profile == 1 && c.Level == 93, "SPS H.265: Main 3.1 (%d %d)", c.Profile, c.Level);
    T_ASSERT(r, video_stream_config_from_sps(&c, VCODEC_H264, pps264, sizeof pps264) == 0 && video_stream_config_from_sps(&c, VCODEC_H265, sps264, sizeof sps264) == 0
             && video_stream_config_from_sps(&c, VCODEC_H264, sps264, 3) == 0, "PPS, wrong codec and short SPS: refused");
}
