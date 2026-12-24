//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  frag_continuous: gravacao continua de quadros codificados que chegam de fora (fase 8.9), por cima
//  do frag_recording (8.5/8.6), com duas coisas a mais:
//
//  1) A escrita sai da thread de quem entrega. Cada chamada (quadro, relogio, audio) so copia para
//     uma fila e volta; uma thread propria da gravacao faz o trabalho (o sink e o disco). Na 8.5 o
//     corte do HLS levava ate ~20 ms (~50 ms com o audio da 8.6) na thread de rede. Fila cheia: o
//     quadro e descartado e contado (descartados_fila) -- a thread de rede nunca espera o disco.
//
//  2) MP4 em partes (parte_ms > 0): a gravacao vira uma sequencia de MP4, cada um uma gravacao
//     completa e publicada ao fechar (<pasta>/parte-0001/source.mp4, ... -- cada parte e um video da
//     biblioteca). A troca acontece num quadro-chave depois de a parte ter parte_ms: esse quadro e o
//     primeiro da parte nova, entao nenhum quadro falta entre as partes. frag_continuous_wants_key diz
//     quando pedir o quadro-chave (o navegador so manda quando pedido). Parametros que mudam no meio
//     (SPS/PPS novo num quadro-chave, como a resolucao trocada): em vez de parar (o que a gravacao de
//     arquivo unico faz), fecha a parte e abre a proxima com o quadro novo (trocas_de_parametros). Na
//     pasta fica partes.txt: "parte-0001 inicio_ms duracao_ms quadros largura altura", com o tempo de
//     cada parte na linha do tempo da gravacao (o timestamp RTP desde o primeiro quadro-chave).
//     Audio: cada pacote vai para a parte do instante de captura dele -- a parte anterior fica aberta
//     depois da troca (1 s de video depois de ter a referencia do relogio, ou 10 s), porque o audio
//     chega depois do video do mesmo instante. Com audio, a primeira troca so acontece depois do
//     primeiro instante de captura do video e do audio (os SR de quem manda, segundos depois do comeco;
//     sem audio chegando nao espera, e com audio sem SR espera ate 10 s): antes dele o audio
//     espera a referencia, e uma parte fechada sem ela perderia o audio todo -- a primeira parte fica
//     mais longa.
//
//  Sem partes (parte_ms = 0) e uma gravacao so, como a do frag_recording, com a escrita na thread:
//  MP4 em <pasta>/source.mp4, HLS em <pasta>/hls. Parametros que mudam tambem nao param a gravacao:
//  ela continua em outra pasta, <pasta>-parte-0002, ... (frag_continuous_piece), um video cada.
//
//  Testes: Gravacao.ContinuaEmPartesSemBuraco e Gravacao.ContinuaTrocaDeResolucao (unittests); com
//  o Chrome, Core/WebRtc/test/interop/realtime89.py.

#pragma once
#include "frag_recording.h"

typedef struct
{
    const char*      folder;         // nao pode existir (nunca grava por cima)
    FragRecordFormat format;
    MediaCodec       codec;         // MEDIA_CODEC_H264
    int              part_ms;      // MP4: duracao alvo de cada parte (0 = arquivo unico)
    int              segment_ms;   // HLS
    int              rate_bps;      // HLS
    int              audio_opus;    // canais do Opus (0 = sem audio)
    int              queue;          // itens na fila da thread (0 = 1024)
    int              resume;         // MP4 in parts: goes on in a folder left by frag_continuous_recover
    int              piece;          // without parts: the piece to begin at (frag_continuous_next_piece; 0 = 'folder')
} FragContinuousConfig;

typedef struct
{
    FragRecordingCounters ct;      // somados de todas as partes (largura/altura/qps: os da corrente)
    int       parts;               // partes abertas (MP4 em partes; 1 nos outros)
    int       parts_published;
    int       param_changes; // partes abertas por SPS/PPS novo
    int       pieces;        // without parts: the last piece used + 1 (the ones of before included)
    long long dropped_queue;     // fila cheia
    int       queue_max;
    long long call_max_us;       // maior tempo de uma chamada de quem entrega (so a fila)
} FragContinuousCounters;

typedef struct FragContinuous FragContinuous;

// A recording whose process died: publishes what it left (frag_recording_recover; in parts, each part
// that was open, and partes.txt). 'parts' and the totals are only of what was published now. -1 = some
// part could not be finished (its files stay). Then frag_continuous_open with 'resume' goes on in the
// next part, on the same timeline (the same RTP clock). Without parts a folder holds one recording:
// whoever goes on opens another one, frag_continuous_piece says with which name.
typedef struct { int parts; long long frames, duration_ms; } FragContinuousRecovered;
int   frag_continuous_recover(const char* folder, FragRecordFormat format, int part_ms, FragContinuousRecovered* out);
// The folder of the piece k of a recording without parts: k = 0 is 'folder' itself, then <folder>-parte-0002, ...
char* frag_continuous_piece(char* out, size_t size, const char* folder, int k);
// The piece after the last one on the disk. 'known': how many there were, as far as the caller knows.
int   frag_continuous_next_piece(const char* folder, int known);

FragContinuous* frag_continuous_open(const FragContinuousConfig* c, const char** reason);
// 1 = na fila, 0 = descartado (fila cheia ou argumento vazio), -1 = a gravacao falhou
int  frag_continuous_frame(FragContinuous* f, const uint8_t* data, int n, uint32_t ts_90k, int key);
void frag_continuous_clock(FragContinuous* f, uint32_t ts_90k, int64_t capture_us);
int  frag_continuous_audio(FragContinuous* f, const uint8_t* opus, int n, uint32_t ts_48k, int64_t capture_us);
// 1 = pedir um quadro-chave agora (HLS: o corte do segmento; MP4 em partes: o fim da parte).
// 'pedido' = 1 registra que quem chama pediu.
int  frag_continuous_wants_key(FragContinuous* f, int requested);
void frag_continuous_counters(FragContinuous* f, FragContinuousCounters* out);
// Espera a fila, fecha a parte corrente e publica. 0 = alguma coisa publicada; -1 = nada.
int  frag_continuous_close(FragContinuous* f, FragContinuousCounters* out);
