//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  prepbench: mede UM preparo de video -- tempo, uso de CPU, pico de memoria e tamanho da saida
//  (RELEASE.html, item 2.2.1).
//
//  Um caso por processo: o pico de memoria e do processo inteiro, e um caso nao pode herdar o
//  pico do anterior. Quem roda a matriz (fontes x formatos x repeticoes) e o prepbench.py, ao lado.
//  O caminho medido e o mesmo do servidor (frag_process_*), sem HTTP: sessao numa pasta de
//  trabalho, fonte copiada para ela, preparo, saida medida, sessao apagada.
//
//  uso: prepbench <fonte.mp4> <hls|dash-vp9|dash-av1|mp4-h264|mp4-h265> <pasta de trabalho>
//       prepbench --reduce <fonte.mp4> <saida.mp4> <largura> <altura>   (gera uma fonte menor, em H.264)
//       prepbench --generate <saida.mp4> <largura> <altura> <segundos>     (fonte sintetica, H.264 + AAC)
//  O resultado sai numa linha "PREPBENCH {json}" na saida padrao; o resto do que o processo
//  imprime nao segue esse formato.

#include "xplatbase.h"        // platform_init
#include "frag_process.h"
#include "frag_session.h"
#include "media_source.h"
#include "sync_gateway.h"
#include "gw_path.h"
#include "mp4_timing.h"      // --open: cada leitura do moov
#include "synthetic_source.h" // --generate (test/unittests/synthetic_source.c)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#include <sys/time.h>
#endif

// ---- relogio, CPU e pico de memoria do processo ---------------------------------------------

static double now_s(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
#endif
}

// tempo de CPU do processo (todas as threads, usuario + sistema), em segundos
static double cpu_s(void)
{
#ifdef _WIN32
    FILETIME c, e, k, u; ULARGE_INTEGER a, b;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return 0;
    a.LowPart = k.dwLowDateTime; a.HighPart = k.dwHighDateTime; b.LowPart = u.dwLowDateTime; b.HighPart = u.dwHighDateTime;
    return (double)(a.QuadPart + b.QuadPart) / 1e7;
#else
    struct rusage ru; getrusage(RUSAGE_SELF, &ru);
    return ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 + ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
#endif
}

// pico do conjunto de trabalho (memoria fisica) do processo, em MB
static double peak_mb(void)
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc;
    return GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)) ? pmc.PeakWorkingSetSize / 1048576.0 : 0;
#else
    struct rusage ru; getrusage(RUSAGE_SELF, &ru);
    return ru.ru_maxrss / 1024.0;   // KB no Linux
#endif
}

// ---- arquivos ---------------------------------------------------------------------------------

static int copy(const char* from, const char* to)
{
    FILE *a = fopen(from, "rb"), *b; char* buf; size_t n; int ok = 1;
    if (!a) return 0;
    b = fopen(to, "wb");
    if (!b) { fclose(a); return 0; }
    buf = (char*)malloc(1 << 20);
    while (buf && (n = fread(buf, 1, 1 << 20, a)) > 0) if (fwrite(buf, 1, n, b) != n) { ok = 0; break; }
    free(buf); fclose(a); if (fclose(b) != 0) ok = 0;
    return ok && buf;
}

typedef struct { const char* dir; double mb; int files; } Sum;

static void sum_output(void* user, const char* name, int is_dir)
{
    Sum* s = (Sum*)user; char p[1200]; FILE* f;
    if (is_dir || !strncmp(name, "source.", 7) || !strncmp(name, "session.json", 12)) return;
    snprintf(p, sizeof(p), "%s/%s", s->dir, name);
    f = gw_fopen_rb(p);
    if (f) { gw_fseek64(f, 0, SEEK_END); s->mb += gw_ftell64(f) / 1048576.0; s->files++; fclose(f); }
}

// ---- eventos ----------------------------------------------------------------------------------

typedef struct { int tracks, ready; char encoder[200], error[240], ladder[600]; } Ev;

static void on_event(void* user, const FragRun* run, const GwEvent* e)
{
    Ev* ev = (Ev*)user; (void)run;
    if (e->Kind == GW_EV_START) ev->tracks = e->Total;
    if (e->Kind == GW_EV_TRACK_START && !ev->encoder[0] && e->Message) snprintf(ev->encoder, sizeof(ev->encoder), "%s", e->Message);
    if (e->Kind == GW_EV_TRACK_START)   // a escada que rodou: "nome LxA kbps" por pista
    {
        size_t L = strlen(ev->ladder);
        snprintf(ev->ladder + L, sizeof(ev->ladder) - L, "%s%s %dx%d %d", L ? ", " : "", e->Name ? e->Name : "?", e->Width, e->Height, e->Bandwidth / 1000);
    }
    if (e->Kind == GW_EV_ERROR && !ev->error[0] && e->Message) snprintf(ev->error, sizeof(ev->error), "%s", e->Message);
    if (e->Kind == GW_EV_DONE) ev->ready = 1;
}

static void on_event_gw(void* user, const GwEvent* e) { on_event(user, 0, e); }

static int compare_d(const void* a, const void* b) { double x = *(const double*)a, y = *(const double*)b; return x < y ? -1 : (x > y); }

// texto para dentro de uma string JSON
static void esc(const char* in, char* out, size_t cap)
{
    size_t o = 0;
    for (; in && *in && o + 7 < cap; in++)
    {
        unsigned char c = (unsigned char)*in;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c);
        else out[o++] = (char)c;
    }
    out[o] = 0;
}

// ---- --reduce: uma fonte menor, em H.264, para a matriz ter as resolucoes que precisa -----------

// Grava 'src' num MP4 (H.264 + AAC) de w x h em 'saida'; 0 = ok. Fecha 'src'.
static int record_mp4(MediaSource* src, const char* output, int w, int h)
{
    char tmp[1200], arq[1300]; MediaProfile p; GwFeedback fb; Ev ev; int rc;
    snprintf(tmp, sizeof(tmp), "%s.dir", output);
    gw_rmtree(tmp); gw_mkdir_p(tmp);
    memset(&p, 0, sizeof(p)); p.Container = CONT_MP4_FILE; p.VideoCodec = MEDIA_CODEC_H264; p.AudioCodec = MEDIA_CODEC_AAC;
    p.Width = w; p.Height = h; p.Mode = GW_VOD;
    memset(&ev, 0, sizeof(ev)); memset(&fb, 0, sizeof(fb)); fb.Fn = on_event_gw; fb.User = &ev;
    rc = gateway_run(src, &p, tmp, &fb, 0);
    src->Close(src);
    snprintf(arq, sizeof(arq), "%s/output.mp4", tmp);
    if (rc == 0) { remove(output); if (rename(arq, output) != 0) rc = 3; }
    gw_rmtree(tmp);
    return rc;
}

static int reduz(const char* source, const char* output, int w, int h)
{
    MediaSource* src = source_file_open(source); int rc;
    if (!src) { fprintf(stderr, "prepbench: did not open %s\n", source); return 2; }
    rc = record_mp4(src, output, w, h);
    {
        char e[2400]; esc(output, e, sizeof(e));
        printf("PREPBENCH {\"reduce\":\"%s\",\"rc\":%d}\n", e, rc);
    }
    return rc == 0 ? 0 : 1;
}

// ---- --generate: uma fonte sintetica gravada em MP4 (H.264 + AAC), sem depender de arquivo de fora --
// E a fonte do teste de rotas (test/rotas; RELEASE.html, item 2.4.3): o desenho muda a cada quadro e
// o audio e a varredura de fonte_sintetica_pcm, os mesmos dos testes de unidade.

static int generate(const char* output, int w, int h, double seconds)
{
    int frames = (int)(seconds * 30 + 0.5), rc;
    MediaSource* src;
    if (w < 16 || h < 16 || frames < 1) { fprintf(stderr, "prepbench: --generate with invalid size or duration\n"); return 2; }
    src = source_synthetic_aac(w, h, 30, frames, 128000);
    if (!src) { fprintf(stderr, "prepbench: no AAC encoder for the synthetic source\n"); return 2; }
    rc = record_mp4(src, output, w, h);
    {
        char e[2400]; esc(output, e, sizeof(e));
        printf("PREPBENCH {\"generate\":\"%s\",\"width\":%d,\"height\":%d,\"frames\":%d,\"rc\":%d}\n", e, w, h, frames, rc);
    }
    return rc == 0 ? 0 : 1;
}

int main(int argc, char** argv)
{
    const char *source, *format, *work;
    char id[80], dir[900], src_path[1000], e_enc[400], e_err[500], e_source[1200];
    FragPlan pl; Ev ev; Sum s; double t0, c0, t, c; int rc = -1;

    platform_init();
    if (argc == 6 && !strcmp(argv[1], "--reduce")) return reduz(argv[2], argv[3], atoi(argv[4]), atoi(argv[5]));
    if (argc == 6 && !strcmp(argv[1], "--generate")) return generate(argv[2], atoi(argv[3]), atoi(argv[4]), atof(argv[5]));
    if (argc == 4 && !strcmp(argv[1], "--open"))
    {
        // Custo de LER a fonte, sem preparar (RELEASE.html, item 2.2.6): o plano (frag_plan) e a
        // abertura da fonte (source_file_open + Close), cada um repetido N vezes. Mediana em ms.
        int n = atoi(argv[3]), i, ok = 1; double tp = 0, ta = 0, *vp, *va;
        if (n < 1) n = 1;
        vp = (double*)calloc((size_t)n, sizeof(double)); va = (double*)calloc((size_t)n, sizeof(double));
        for (i = 0; i < n && ok; i++)
        {
            FragPlan p; MediaSource* m; double t0 = now_s();
            ok = frag_plan(argv[2], &p) == 1;
            vp[i] = (now_s() - t0) * 1000.0; t0 = now_s();
            m = source_file_open(argv[2]); if (m) m->Close(m); else ok = 0;
            va[i] = (now_s() - t0) * 1000.0;
        }
        qsort(vp, (size_t)n, sizeof(double), compare_d); qsort(va, (size_t)n, sizeof(double), compare_d);
        tp = vp[n / 2]; ta = va[n / 2];
        printf("PREPBENCH {\"open\":1,\"rc\":%d,\"times\":%d,\"plan_ms\":%.2f,\"opening_ms\":%.2f}\n", ok ? 0 : 1, n, tp, ta);
        {
            // cada leitura do moov que a abertura e o plano fazem, sozinha (uma vez cada)
            int64_t *a = 0, *b = 0; uint32_t c = 0; int w, h; double fps, dur; char cod[8]; int64_t vo, on; uint8_t* mv = 0; uint32_t ml = 0;
            double t0 = now_s(); mp4_moov_read(argv[2], &mv, &ml, 0); double t_moov = now_s() - t0; if (mv) mp4_moov_free(mv);
            t0 = now_s(); mp4_samples_in_file(argv[2]); double t_samples = now_s() - t0;
            t0 = now_s(); mp4_video_times_us(argv[2], &a, &b, &c); double t_times = now_s() - t0; memop_free_raw(a); memop_free_raw(b);
            t0 = now_s(); mp4_video_pts_ms(argv[2], &a, &c); double t_pts = now_s() - t0; memop_free_raw(a);
            t0 = now_s(); mp4_edit_offsets(argv[2], &vo, &on); double t_edit = now_s() - t0;
            t0 = now_s(); mp4_video_info(argv[2], &w, &h, &fps, cod, &dur); double t_info = now_s() - t0;
            char vid[40]; int pm = 0; t0 = now_s(); frag_video_id(argv[2], vid, sizeof(vid), &pm, 0); double t_id = now_s() - t0;
            printf("PREPBENCH {\"identity_ms\":%.2f,\"by_metadata\":%d}\n", t_id * 1e3, pm);
            printf("PREPBENCH {\"open_parts\":1,\"moov_bytes\":%u,\"samples\":%u,\"ms\":{\"moov_read\":%.2f,\"samples_in_file\":%.2f,\"video_times_us\":%.2f,\"video_pts_ms\":%.2f,\"edit_offsets\":%.2f,\"video_info\":%.2f}}\n",
                   ml, c, t_moov * 1e3, t_samples * 1e3, t_times * 1e3, t_pts * 1e3, t_edit * 1e3, t_info * 1e3);
        }
        free(vp); free(va);
        return ok ? 0 : 1;
    }
    if (argc != 4)
    {
        fprintf(stderr, "usage: prepbench <source.mp4> <hls|dash-vp9|dash-av1|mp4-h264|mp4-h265> <working folder>\n"
                        "     prepbench --reduce <source.mp4> <output.mp4> <width> <height>\n"
                        "     prepbench --generate <output.mp4> <width> <height> <seconds>\n");
        return 2;
    }
    source = argv[1]; format = argv[2]; work = argv[3];

    memset(&pl, 0, sizeof(pl));
    if (!frag_plan(source, &pl)) { fprintf(stderr, "prepbench: %s produced no plan\n", source); return 2; }
    if (frag_session_init(work) != 1 || frag_session_create("prepbench", id, sizeof(id)) != 1 ||
        !frag_session_dir(id, dir, sizeof(dir)) || !frag_session_source_path(id, src_path, sizeof(src_path)) ||
        !copy(source, src_path))
    { fprintf(stderr, "prepbench: did not prepare the session in %s\n", work); return 2; }

    memset(&ev, 0, sizeof(ev));
    t0 = now_s(); c0 = cpu_s();
    if      (!strcmp(format, "hls"))      rc = frag_process_hls(id, on_event, &ev);
    else if (!strcmp(format, "dash-vp9")) rc = frag_process_dash(id, 0, on_event, &ev);
    else if (!strcmp(format, "dash-av1")) rc = frag_process_dash(id, 1, on_event, &ev);
    else if (!strcmp(format, "mp4-h264")) rc = frag_process_file(id, "h264", on_event, &ev);
    else if (!strcmp(format, "mp4-h265")) rc = frag_process_file(id, "h265", on_event, &ev);
    else { fprintf(stderr, "prepbench: unknown format: %s\n", format); frag_session_delete(id); return 2; }
    t = now_s() - t0; c = cpu_s() - c0;

    memset(&s, 0, sizeof(s)); s.dir = dir;
    gw_dir_list(dir, sum_output, &s);
    esc(ev.encoder, e_enc, sizeof(e_enc)); esc(ev.error, e_err, sizeof(e_err)); esc(source, e_source, sizeof(e_source));
    printf("PREPBENCH {\"source\":\"%s\",\"format\":\"%s\",\"width\":%d,\"height\":%d,\"duration_s\":%.3f,\"source_video_kbps\":%d,\"source_audio\":\"%s\",\"source_audio_kbps\":%d,\"lanes\":%d,"
           "\"rc\":%d,\"ready\":%d,\"time_s\":%.3f,\"cpu_s\":%.3f,\"cores\":%.2f,\"peak_mb\":%.1f,\"output_mb\":%.2f,\"files\":%d,"
           "\"encoder\":\"%s\",\"error\":\"%s\",\"ladder\":\"%s\"}\n",
           e_source, format, pl.Width, pl.Height, pl.Duration, pl.VideoBitrate / 1000, pl.AudioCodec, pl.AudioBitrate / 1000, ev.tracks, rc, ev.ready, t, c, t > 0 ? c / t : 0, peak_mb(), s.mb, s.files,
           e_enc, e_err, ev.ladder);
    fflush(stdout);
    frag_session_delete(id);
    return rc == 0 && ev.ready ? 0 : 1;
}
