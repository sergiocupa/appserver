//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  A cascata de selecao. Ver enc_select.h.
//
//  O que existe neste build NAO esta mais escrito aqui: vem dos DESCRITORES que cada
//  projeto de codec exporta (codec_plugin.h). Este arquivo so DECIDE -- percorre os
//  backends na ordem de tentativa (hardware antes de software), calcula o degrau efetivo
//  nesta maquina e abre o primeiro que atender.
//
//  Antes, a tabela daqui carregava h264_encoder_open, x265, svt-av1, a faixa de SIMD de
//  cada lib... Codec novo mexia neste arquivo. Agora nao mexe.

#include "enc_select.h"
#include "codec_plugin.h"
#include <string.h>
#include <stdio.h>


static const char* isa_name(int r)
{
    switch (r)
    {
        case ISA_SSE2:   return "SSE2";
        case ISA_SSSE3:  return "SSSE3";
        case ISA_SSE41:  return "SSE4.1";
        case ISA_AVX:    return "AVX";
        case ISA_AVX2:   return "AVX2";
        case ISA_AVX512: return "AVX-512";
        default:         return "?";
    }
}

static int cpu_isa_rank(void)
{
    const CpuFeatures* f = cpu_features();
    if (f->avx512) return ISA_AVX512;
    if (f->avx2)   return ISA_AVX2;
    if (f->avx)    return ISA_AVX;
    if (f->sse41)  return ISA_SSE41;
    if (f->ssse3)  return ISA_SSSE3;
    if (f->sse2)   return ISA_SSE2;
    return ISA_NONE;
}

// Degrau efetivo de um backend de software NESTA maquina.
static EncTier sw_tier(int x64_min, int x64_max, int arm64_neon, char* detail, int size)
{
    if (enc_current_arch() == ENC_ARCH_ARM64)
    {
        if (arm64_neon && cpu_features()->neon) { snprintf(detail, size, "NEON"); return ENC_TIER_SIMD; }
        snprintf(detail, size, "plain C");
        return ENC_TIER_THREADS;
    }

    int cpu = cpu_isa_rank();
    if (x64_min != ISA_NONE && cpu >= x64_min)
    {
        int use = cpu < x64_max ? cpu : x64_max;   // o que a CPU tem, limitado ao que a lib usa
        snprintf(detail, size, "%s", isa_name(use));
        return ENC_TIER_SIMD;
    }
    if (x64_min != ISA_NONE) snprintf(detail, size, "plain C (CPU without %s)", isa_name(x64_min));
    else                     snprintf(detail, size, "plain C");
    return ENC_TIER_THREADS;
}

static int for_this_platform(unsigned os, unsigned arch)
{
    return (os & enc_current_os()) && (arch & enc_current_arch());
}

static void set_backend(MediaEncoder* e, const char* name, EncTier tier, const char* detail)
{
    e->Backend = name;
    e->Tier = (int)tier;
    snprintf(e->BackendDetail, sizeof(e->BackendDetail), "%s", detail ? detail : "");
}

#ifdef _MSC_VER
static __declspec(thread) char g_refused[480];
#else
static __thread char g_refused[480];
#endif

const char* media_encoder_refused(void) { return g_refused; }

static void note_refused(const CodecPlugin* b, const MediaEncoderParams* p)
{
    size_t n = strlen(g_refused);
    snprintf(g_refused + n, sizeof(g_refused) - n, "%s%s: %s", n ? "; " : "", b->Name,
             b->Hardware ? "no hardware encoder here accepted this format, or its session limit was reached"
                         : "the library did not accept these parameters");
    (void)p;
}

void enc_hw_order(const int* integrated, int n, int* order)
{
    int k = 0;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < n; i++) if ((integrated[i] != 0) == pass) order[k++] = i;
}

static MediaEncoder* open_first(const MediaEncoderParams* p)      // inside codec_enter
{
    // Abrir E carregar sao a mesma chamada: se o codec mora num modulo, ele entra aqui.
    codec_plugin_ensure(p->Codec);

    for (int i = 0, n = codec_plugin_count(); i < n; i++)
    {
        const CodecPlugin* b = codec_plugin_at(i);
        char detail[96] = { 0 };
        MediaEncoder* e;
        EncTier tier;

        if (b->Codec != p->Codec || !(b->Role & CODEC_ROLE_ENCODE)) continue;
        if (!b->Compiled || !b->EncoderOpen)                        continue;
        if (!for_this_platform(b->Os, b->Arch))                     continue;
        if (b->Hardware  && p->Accel == MEDIA_ACCEL_SOFTWARE)       continue;
        if (!b->Hardware && p->Accel == MEDIA_ACCEL_HARDWARE)       continue;
        if (codec_set_blocked(codec_plugin_set_of(b)))              continue;

        if (b->Hardware) tier = ENC_TIER_HARDWARE;
        else             tier = sw_tier(b->IsaMin, b->IsaMax, b->Neon, detail, sizeof(detail));

        e = b->EncoderOpen(p, detail, sizeof(detail));

        // Degrau que nao abriu -- nao existe aqui, nao aceita esta resolucao, ou esgotou
        // sessoes (a GeForce limita quantos NVENC rodam juntos) -- cai para o proximo.
        if (!e) { note_refused(b, p); continue; }

        set_backend(e, b->Name, tier, detail);
        // Se este backend veio de um modulo carregado, o modulo fica preso ate o Close.
        codec_use_track_encoder(codec_plugin_set_of(b), e);
        return e;
    }
    return 0;
}

MediaEncoder* media_encoder_open(const MediaEncoderParams* p)
{
    g_refused[0] = 0;
    if (!p) return 0;
    codec_enter();
    MediaEncoder* e = open_first(p);
    codec_leave();
    const char* why = e || p->Accel == MEDIA_ACCEL_HARDWARE ? "" : media_codec_missing(p->Codec);
    size_t n = strlen(g_refused);
    if (why[0]) snprintf(g_refused + n, sizeof(g_refused) - n, "%s%s", n ? "; " : "", why);
    return e;
}

static void info_fill(EncBackendInfo* o, const char* name, MediaCodec codec, EncTier tier,
                      unsigned os, unsigned arch, int avail, const char* why, const char* detail)
{
    memset(o, 0, sizeof(*o));
    o->Name = name; o->Codec = codec; o->Tier = tier; o->Os = os; o->Arch = arch;
    o->Available = avail; o->Why = why;
    snprintf(o->Detail, sizeof(o->Detail), "%s", detail ? detail : "");
}

// Percorre os descritores no papel pedido e descreve cada um: degrau efetivo nesta
// maquina, se da para usar aqui e agora, e por que nao quando for o caso.
// As duas listas publicas sao a MESMA funcao -- antes eram duas tabelas separadas (g_enc e
// g_dec), que podiam divergir uma da outra.
static int list_by_role(MediaCodec codec, int role, EncBackendInfo* out, int max)
{
    int n = 0;
    codec_enter();
    codec_plugin_ensure(codec);      // a lista tem de mostrar tambem o que vem de modulo
    for (int i = 0, total = codec_plugin_count(); i < total; i++)
    {
        const CodecPlugin* b = codec_plugin_at(i);
        char detail[96] = { 0 };
        EncTier tier;
        int avail = 0;
        const char* why = 0;

        if (!(b->Role & role)) continue;
        if (codec != MEDIA_CODEC_NONE && b->Codec != codec) continue;

        if (b->Hardware) tier = ENC_TIER_HARDWARE;
        else
        {
            tier = sw_tier(b->IsaMin, b->IsaMax, b->Neon, detail, sizeof(detail));
            if (role == CODEC_ROLE_DECODE && b->DecDetail)
                snprintf(detail, sizeof(detail), "%s", b->DecDetail);
        }

        if (!b->Compiled)                            why = "not built in this build";
        else if (!for_this_platform(b->Os, b->Arch)) why = "does not run on this platform";
        else if (codec_set_blocked(codec_plugin_set_of(b))) why = "removed from the server";
        else if (b->Probe)
        {
            if (b->Probe(b->Codec, detail, sizeof(detail)) > 0) avail = 1;
            else
            {
                why = (role == CODEC_ROLE_ENCODE)
                    ? "no hardware encoder for this codec on this machine"
                    : "no GPU decoding for this codec on this machine";
                if (b->Note) snprintf(detail, sizeof(detail), "%s", b->Note);
            }
        }
        else avail = 1;

        if (n < max) info_fill(&out[n], codec_name_keep(b->Name), b->Codec, tier, b->Os, b->Arch, avail, why, detail);
        n++;
    }
    codec_leave();
    return n;
}

int media_encoder_list(MediaCodec codec, EncBackendInfo* out, int max)
{ return list_by_role(codec, CODEC_ROLE_ENCODE, out, max); }

int media_decoder_list(MediaCodec codec, EncBackendInfo* out, int max)
{ return list_by_role(codec, CODEC_ROLE_DECODE, out, max); }
