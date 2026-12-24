//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Chama o servidor HTTP/CDP de 4.1. A logica de sinalizacao esta em
//  interop/signaling.py e na ponta C tools/signaling.c.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_util.h"
#include <stdio.h>
#include <stdlib.h>

void test_interop_signaling(TestResult* r)
{
    t_start(r);
#ifdef _WIN32
    WRTC_REQUIRE_BROWSER(r);   /* verificacao inicial: Chrome e extensoes RTP (7.1) */
    char command[1024];
    int n = snprintf(command, sizeof command,
                     "python \"%s/test/interop/signaling.py\" --output \"%s/test/interop/results\"",
                     WEBRTC_ROOT, WEBRTC_ROOT);
    T_ASSERT(r, n > 0 && (size_t)n < sizeof command, "signaling command does not fit");
    int rc = system(command);
    if (rc == 77) T_SKIP(r, "Chrome/Chromium not found");
    T_ASSERT(r, rc == 0, "Chrome/server did not exchange SDP and candidates in both roles (code %d; see test/interop/results)", rc);
#else
    T_SKIP(r, "4.1: headless Chrome and C tool validated on Windows");
#endif
}

void test_interop_datachannel(TestResult* r)
{
    t_start(r);
#ifdef _WIN32
    WRTC_REQUIRE_BROWSER(r);   /* verificacao inicial: Chrome e extensoes RTP (7.1) */
    char command[1024];
    int n = snprintf(command, sizeof command,
                     "python \"%s/test/interop/transport.py\" --idle-ms 125000 --output \"%s/test/interop/results\"",
                     WEBRTC_ROOT, WEBRTC_ROOT);
    T_ASSERT(r, n > 0 && (size_t)n < sizeof command, "DataChannel command does not fit");
    int rc = system(command);
    if (rc == 77) T_SKIP(r, "Chrome/Chromium not found");
    T_ASSERT(r, rc == 0, "DataChannel with Chrome failed (code %d; see test/interop/results)", rc);
#else
    T_SKIP(r, "4.2: headless Chrome and C tool validated on Windows");
#endif
}

void test_interop_video(TestResult* r)
{
    t_start(r);
#ifdef _WIN32
    WRTC_REQUIRE_BROWSER(r);   /* verificacao inicial: Chrome e extensoes RTP (7.1) */
    char command[1024];
    int n = snprintf(command, sizeof command,
                     "python \"%s/test/interop/video.py\" --output \"%s/test/interop/results\"",
                     WEBRTC_ROOT, WEBRTC_ROOT);
    T_ASSERT(r, n > 0 && (size_t)n < sizeof command, "video command does not fit");
    int rc = system(command);
    if (rc == 77) T_SKIP(r, "Chrome/Chromium not found");
    T_ASSERT(r, rc == 0, "Marked H.264 video with Chrome failed (code %d; see test/interop/results)", rc);
#else
    T_SKIP(r, "4.3: headless Chrome and C tool validated on Windows");
#endif
}

void test_interop_camera(TestResult* r)
{
    t_start(r);
#ifdef _WIN32
    WRTC_REQUIRE_BROWSER(r);   /* verificacao inicial: Chrome e extensoes RTP (7.1) */
    char command[1024];
    int n = snprintf(command, sizeof command,
                     "python \"%s/test/interop/camera.py\" --output \"%s/test/interop/results\"",
                     WEBRTC_ROOT, WEBRTC_ROOT);
    T_ASSERT(r, n > 0 && (size_t)n < sizeof command, "camera command does not fit");
    int rc = system(command);
    if (rc == 77) T_SKIP(r, "Chrome/Chromium not found");
    T_ASSERT(r, rc == 0, "Y4M camera with Chrome failed (code %d; see test/interop/results)", rc);
#else
    T_SKIP(r, "4.4: headless Chrome and MediaGateway validated on Windows");
#endif
}

void test_interop_av(TestResult* r)
{
    t_start(r);
#ifdef _WIN32
    WRTC_REQUIRE_BROWSER(r);   /* verificacao inicial: Chrome e extensoes RTP (7.1) */
    char command[1024];
    int n = snprintf(command, sizeof command,
                     "python \"%s/test/interop/av.py\" --output \"%s/test/interop/results\"",
                     WEBRTC_ROOT, WEBRTC_ROOT);
    T_ASSERT(r, n > 0 && (size_t)n < sizeof command, "A/V command does not fit");
    int rc = system(command);
    if (rc == 77) T_SKIP(r, "Chrome/Chromium not found");
    T_ASSERT(r, rc == 0, "A/V server to Chrome outside ±40 ms (code %d)", rc);
    n = snprintf(command, sizeof command,
                 "python \"%s/test/interop/av.py\" --input --output \"%s/test/interop/results\"",
                 WEBRTC_ROOT, WEBRTC_ROOT);
    T_ASSERT(r, n > 0 && (size_t)n < sizeof command, "incoming A/V command does not fit");
    rc = system(command);
    T_ASSERT(r, rc == 0, "A/V Chrome to server outside ±40 ms (code %d)", rc);
#else
    T_SKIP(r, "4.5: headless Chrome and A/V capture validated on Windows");
#endif
}

/* 4.6 e seguintes: um script por etapa, com o mesmo codigo de saida (0 ok, 77 sem navegador). */
static void run_script(TestResult* r, const char* script, const char* args, const char* etapa)
{
#ifdef _WIN32
    WRTC_REQUIRE_BROWSER(r);   /* verificacao inicial: Chrome e extensoes RTP (7.1) */
    char command[1024];
    int n = snprintf(command, sizeof command, "python \"%s/test/interop/%s\" %s", WEBRTC_ROOT, script, args);
    T_ASSERT(r, n > 0 && (size_t)n < sizeof command, "%s command does not fit", etapa);
    int rc = system(command);
    if (rc == 77) T_SKIP(r, "Chrome/Chromium not found");
    T_ASSERT(r, rc == 0, "%s with Chrome failed (code %d; see test/interop/results)", etapa, rc);
#else
    (void)script; (void)args;
    T_SKIP(r, "%s: headless Chrome and tools validated on Windows", etapa);
#endif
}

void test_interop_matriz(TestResult* r)
{
    t_start(r);
    run_script(r, "matrix.py", "", "4.6 mode matrix");
}

void test_interop_metadata(TestResult* r)
{
    t_start(r);
    run_script(r, "goal47.py", "", "4.7 subtitles and objects");
}

void test_interop_network(TestResult* r)
{
    t_start(r);
    run_script(r, "network48.py", "", "4.8 bad network");
}

void test_interop_relay(TestResult* r)
{
    t_start(r);
    run_script(r, "restart49.py", "", "4.9 relay and restart");
}

/* 8.2: o Chrome conecta ao appservertester (x64/Release) pela sinalizacao real (/api/realtime). */
void test_interop_realtime82(TestResult* r)
{
    t_start(r);
    run_script(r, "realtime82.py", "", "8.2 signaling in appservertester");
}

/* 8.3: um video da biblioteca (gerado, marcado) vai do appservertester ao Chrome sem recodificar. */
void test_interop_realtime83(TestResult* r)
{
    t_start(r);
    run_script(r, "realtime83.py", "", "8.3 file to the browser");
}

/* arquivo de ~9 Mbit/s: o ritmo tem de acompanhar (sem o credito no balde, 1,5 s de fila) */
void test_interop_realtime83_heavy(TestResult* r)
{
    t_start(r);
    run_script(r, "realtime83.py", "--noise 140 --role server", "8.3 ~9 Mbit/s file to the browser");
}

void test_interop_realtime83_bad_network(TestResult* r)
{
    t_start(r);
    run_script(r, "realtime83.py", "--loss 10", "8.3 file to the browser with 10% loss");
}

/* o primeiro pacote de cada quadro-chave derrubado: o Chrome monta o quadro a partir da copia dos
 * parametros (sem ela, nenhum quadro era mostrado) */
void test_interop_realtime83_in_keyframe_start(TestResult* r)
{
    t_start(r);
    run_script(r, "realtime83.py", "--cut-key-start --noise 8", "8.3 without the first packet of each keyframe");
}

/* 8.4: codificacao ao vivo -> Chrome: quadros B recodificados, apagao (pedido de chave -> IDR,
 * congelamento curto) e banda limitada (o bitrate do codificador acompanha) */
void test_interop_realtime84(TestResult* r)
{
    t_start(r);
    run_script(r, "realtime84.py", "", "8.4 live encoding to the browser");
}

/* 8.5: a camera do Chrome gravada pelo MediaGateway sem recodificar (MP4 nos dois papeis, HLS
 * com corte a cada 2 s, 10% de perda): os quadros do arquivo sao os mandados, e o FFmpeg toca */
void test_interop_realtime85(TestResult* r)
{
    t_start(r);
    run_script(r, "realtime85.py", "", "8.5 browser to the server, recorded");
}

/* 8.6: o audio do arquivo (AAC -> Opus) para o Chrome, arquivo e ao vivo, nos dois papeis: o bipe
 * junto do quadro claro, sem escorregar, e o servidor sem mandar audio atrasado */
void test_interop_realtime86(TestResult* r)
{
    t_start(r);
    run_script(r, "realtime86.py", "", "8.6 file audio to the browser");
}

/* 8.7: sala com dois Chromes e quatro participantes (doze conexoes): encaminhamento sem
 * recodificar, quadros conferidos, admissao, silenciar, expulsar, sair; CPU e memoria medidas */
void test_interop_room87(TestResult* r)
{
    t_start(r);
    run_script(r, "room87.py", "", "8.7 room with several browsers");
}

/* 8.8: legendas (WebVTT) e objetos de um video da biblioteca pelo canal, no quadro certo,
 * arquivo e ao vivo, com a volta ao comeco do arquivo (epoca 2) */
void test_interop_realtime88(TestResult* r)
{
    t_start(r);
    run_script(r, "realtime88.py", "", "8.8 metadata and subtitles by channel");
}

/* 8.9: a camera do Chrome gravada em MP4 de partes de 2 s sem buraco (com troca de resolucao no
 * meio e o audio em todas as partes), e duas fontes compostas lado a lado no navegador */
void test_interop_realtime89(TestResult* r)
{
    t_start(r);
    run_script(r, "realtime89.py", "", "8.9 continuous recording and composition");
}

/* 8.10: a tela de WebRTC do appservertester com o servidor de verdade, nos 4 modos: video
 * tocando e as metricas da tela batendo com as da conexao e as do servidor */
void test_interop_screen810(TestResult* r)
{
    t_start(r);
    run_script(r, "screen810.py", "", "8.10 appservertester screen");
}

/* pendencia 6.1: o rotulo de codec do player no HLS e o da variante (H.264, H.265, AV1), nao fixo */
void test_interop_screen61(TestResult* r)
{
    t_start(r);
    run_script(r, "screen61.py", "", "6.1 player label on HLS");
}

void test_interop_long(TestResult* r)
{
    /* 1 hora (WEBRTC_LONG_MINUTES muda, para ensaios curtos) */
    char args[64];
    const char* m = getenv("WEBRTC_LONG_MINUTES");
    snprintf(args, sizeof args, "--minutes %d", m && atoi(m) > 0 ? atoi(m) : 60);
    t_start(r);
    run_script(r, "long410.py", args, "4.10 long duration");
}
