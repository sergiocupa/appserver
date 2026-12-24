//  Fonte sintetica para testes do gateway: quadros crus I420 gerados em memoria (sem arquivo,
//  sem decoder). Serve para medir e exercitar o que o gateway faz com a entrada, sem o custo nem
//  a variacao de gerar e ler um MP4.

#ifndef SOURCE_SYNTHETIC_H
#define SOURCE_SYNTHETIC_H

#include "media_source.h"

// 'quadros' quadros de w x h a 'fps' quadros por segundo, com um desenho que muda a cada quadro.
// Close() libera tudo. NULL se faltar memoria.
MediaSource* source_synthetic(int w, int h, int fps, int frames);

// A mesma, com uma faixa de AUDIO AAC-LC estereo a 48 kHz, codificada pelo plugin de AAC a 'aac_bps'
// a partir do PCM de fonte_sintetica_pcm (o audio comeca em zero, como o video). NULL sem encoder de
// AAC. Stream 0 = video cru, 1 = AAC.
MediaSource* source_synthetic_aac(int w, int h, int fps, int frames, int aac_bps);

#define SOURCE_SYNTH_RATE 48000
// O PCM que vai na faixa de audio: 'n' amostras por canal a partir da amostra 'inicio', estereo
// intercalado. Varreduras de 200 Hz a 4 kHz (esquerda) e de 4 kHz a 200 Hz (direita) que se repetem
// a cada 2 s: sem periodo curto, a correlacao com a saida acha o deslocamento sem ambiguidade.
void source_synthetic_pcm(int16_t* pcm, long long start, int n);

#endif
