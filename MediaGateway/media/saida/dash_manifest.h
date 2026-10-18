//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//  Manifesto DASH WebM compartilhado pelos dois modos de producao de segmentos.
#pragma once
#include "mpd_util.h"
#include "aud_fmp4.h"

typedef struct
{
    const char* Id;
    int Width, Height, Bandwidth;
    const MpdSeg* Timeline;
    int Count;
} DashManifestTrack;

// Toda politica de nomes, tempos, banda medida e audio fica na saida.
// 1 = manifesto inteiro gravado; 0 = falha (nenhum manifesto publicado).
int dash_manifest_write(const char* dir, int av1, int opus, int64_t duration_ms,
                        const DashManifestTrack* tracks, int count,
                        AudFmp4* const* audio, int audio_count);
void dash_manifest_remove(const char* dir, int av1);
