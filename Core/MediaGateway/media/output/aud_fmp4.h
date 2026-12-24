//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Faixa de AUDIO do DASH em WebM: AAC em segmentos fMP4 proprios (init-<prefixo>.mp4 +
//  <prefixo>-N.m4s) e um AdaptationSet separado no manifesto. O AAC chega pronto: o da fonte,
//  copiado, ou o recodificado pela escada de audio (gw_audio.h), ja no tempo da apresentacao.
//
//  Por que assim: o WebM so carrega Opus/Vorbis. O DASH aceita video e audio em conteineres
//  diferentes -- e o que os grandes servicos fazem: faixas separadas, o player junta pelo
//  relogio. O mesmo AAC serve o HLS e o DASH.
//
//  O audio corta por conta propria, a cada seg_ms acumulados (sempre em fronteira de quadro
//  AAC); os cortes exatos vao para o manifesto (SegmentTimeline).
//
//  Com a escada de audio (gw_audio.h, item 2.2.3) sao ate duas faixas -- AAC-LC e HE-AAC --, cada
//  uma num AudFmp4 com prefixo proprio, e o manifesto as poe como Representations do MESMO
//  AdaptationSet, para o player trocar entre elas pela banda. O codec de cada uma ("mp4a.40.2"
//  ou "mp4a.40.5") sai do AudioSpecificConfig dela.

#pragma once
#include "media_sink.h"
#include <stdio.h>

typedef struct AudFmp4 AudFmp4;

// Abre e grava o init. NULL se nao der (sem ASC, sem disco).
AudFmp4* aud_fmp4_open(const char* base_dir, const char* prefixo, const uint8_t* asc, int asc_len,
                       int rate, int channels, int seg_ms);

// Um pacote AAC da fonte (Pts/Dur em mtime_us).
void aud_fmp4_write(AudFmp4* a, const GwPacket* pkt);

// Grava o ultimo segmento. Chamar antes de aud_fmp4_mpd.
void aud_fmp4_finish(AudFmp4* a);
// 1 = alguma gravacao da faixa falhou (init foi conferido na abertura; aqui, os segmentos).
int  aud_fmp4_falhou(const AudFmp4* a);

// Duracao total gravada, em segundos.
double aud_fmp4_duration(const AudFmp4* a);

// Escreve o <AdaptationSet> de audio no manifesto aberto, com uma Representation para cada faixa
// de 'v' que gravou segmento (as nulas ficam de fora). Cada uma com a propria lista de segmentos:
// o quadro do HE-AAC tem o dobro de amostras, entao os cortes nao caem nos mesmos pontos.
void aud_fmp4_mpd(AudFmp4* const* v, int n, FILE* f);

void aud_fmp4_close(AudFmp4* a);
