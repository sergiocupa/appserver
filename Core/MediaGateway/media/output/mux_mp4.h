//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Muxers MP4 embutidos (sem ffmpeg) para H.264 codificado (amostras AVCC = NALs
//  prefixados por tamanho de 4 bytes), video-only:
//    1) PROGRESSIVO single-file (convert -> .mp4 tocavel no Chrome): ftyp + mdat + moov.
//    2) FRAGMENTADO/CMAF (HLS): init.mp4 (ftyp+moov+mvex) + segment_*.m4s (moof+mdat).
//  Timescale = 1000 (ms). Testes: Video.*, GatewayMatriz.*, Gravacao.QuadrosRecebidos*.

#pragma once
#include <stdint.h>

// ---------- Progressivo single-file H.264 (+ AAC opcional) ----------
typedef struct Mp4Mux Mp4Mux;
Mp4Mux* mp4_open(const char* path, int width, int height, const uint8_t* avcc, int avcc_len);
// Variante com faixa de audio AAC (passthrough). Passe asc=NULL p/ video-only.
// A faixa de audio usa timescale = rate (durations em amostras).
Mp4Mux* mp4_open2(const char* path, int width, int height, const uint8_t* avcc, int avcc_len,
                  const uint8_t* asc, int asc_len, int rate, int channels);
// HEVC: sample entry hvc1 + hvcC (cfg = HEVCDecoderConfigurationRecord). asc=NULL p/ video-only.
Mp4Mux* mp4_open_hevc(const char* path, int width, int height, const uint8_t* hvcc, int hvcc_len,
                      const uint8_t* asc, int asc_len, int rate, int channels);
// VP9 e AV1 em MP4 (para o arquivo unico poder levar o AAC original: o WebM so aceita
// Opus/Vorbis). 'kind': MP4_KIND_VP9 -> sample entry vp09 + vpcC, cfg = os 8 bytes do vpcC
// depois de version/flags; MP4_KIND_AV1 -> av01 + av1C, cfg = o av1C inteiro (4 bytes + o OBU
// de cabecalho de sequencia). As amostras vao como o encoder as entrega (no AV1, sem os OBUs
// delimitadores de tempo).
#define MP4_KIND_H264 0
#define MP4_KIND_HEVC 1
#define MP4_KIND_VP9  2
#define MP4_KIND_AV1  3
#define MP4_KIND_AVC3 4   // H.264 com SPS/PPS dentro das amostras: entrada 'avc3' + avcC
#define MP4_KIND_HEV1 5   // H.265 com VPS/SPS/PPS dentro das amostras: entrada 'hev1' + hvcC
Mp4Mux* mp4_open_kind(const char* path, int kind, int width, int height, const uint8_t* cfg, int cfg_len,
                      const uint8_t* asc, int asc_len, int rate, int channels);
void    mp4_write_video(Mp4Mux* m, int64_t pts_ms, int keyframe, const uint8_t* avcc_sample, int size);
// Com os DOIS tempos (copia sem recodificar de fonte com quadros B): as amostras chegam na ordem
// de decodificacao, dts cresce, pts nao. O arquivo ganha a tabela de composicao (ctts) e a lista
// de edicao (edts/elst) que poe o primeiro quadro APRESENTADO no instante zero -- tempos
// negativos sao aceitos: e o que fica antes de zero que a lista de edicao esconde.
void    mp4_write_video2(Mp4Mux* m, int64_t pts_ms, int64_t dts_ms, int keyframe, const uint8_t* avcc_sample, int size);
// Instante de apresentacao (ms) da PRIMEIRA amostra de audio. Sem isto o audio comeca em zero.
// Positivo: a faixa entra atrasada (edicao vazia); negativo: o comeco fica escondido.
void    mp4_set_audio_start(Mp4Mux* m, int64_t pts_ms);
// Escreve 1 sample AAC codificado (bufferizado, gravado no fim). dur_units em unidades do timescale de audio.
void    mp4_write_audio(Mp4Mux* m, int dur_units, const uint8_t* aac_sample, int size);
int     mp4_close(Mp4Mux* m);   // 0 = arquivo gravado inteiro; -1 = alguma gravacao falhou (disco cheio, E/S)
// Recordings: from here on every sample is also noted in 'journal' (sizes, times and the audio, which
// otherwise is only in memory until the end), and both files are handed to the system at each sample:
// if the process dies, mp4_recover makes the file playable. mp4_close deletes the journal. Call it
// right after mp4_open*. A journal that cannot be written is dropped; the recording goes on.
void    mp4_journal(Mp4Mux* m, const char* journal);
// Finishes a file whose process died: cuts it after the last whole frame and writes the index.
// Returns the number of frames (0 = none; -1 = could not write), and size and duration.
int     mp4_recover(const char* path, const char* journal, int* width, int* height, int64_t* duration_ms);
// So para teste: o proximo mp4_open* deixa um trecho esparso de 'bytes' no comeco do mdat, antes
// das amostras -- um arquivo de varios GB sem gravar GB (RELEASE.html, item 2.1.11). 0 desliga.
void    mp4_test_gap_in_mdat(long long bytes);

// ---------- Fragmentado/CMAF (video-only H.264) ----------
// init.mp4: ftyp + moov (trak + mvex/trex), sem amostras. Retorna 0 em sucesso.
int mp4_write_init(const char* path, int width, int height, const uint8_t* avcc, int avcc_len);
// Mesmo init, com o tipo da amostra (MP4_KIND_H264 ou MP4_KIND_HEVC): no HEVC a entrada e
// hvc1 + hvcC. Gravar um HEVC com mp4_write_init deixava um init "avc1" com hvcC dentro.
int mp4_write_init_kind(const char* path, int kind, int width, int height, const uint8_t* cfg, int cfg_len);
// O mesmo, com a escala de tempo da faixa (mdhd) escolhida: o HLS grava o video em 90000 (pendencia
// 3.4, 16/11), para que 29,97 qps tenha duracao exata por quadro (3003) e nao 33/34 ms alternados.
// As amostras do segmento (mp4_write_segment*) vao entao nessa escala. 0 = 1000.
int mp4_write_init_kind_scale(const char* path, int kind, int width, int height, const uint8_t* cfg, int cfg_len, uint32_t timescale);

// Uma amostra codificada para um segmento em construcao.
// duration_ms e base_dt estao na escala da faixa: 1000 no padrao, a de mp4_write_init_kind_scale
// quando foi ela que gravou o init, e o 'rate' na faixa de audio.
typedef struct { const uint8_t* data; int size; int duration_ms; int keyframe; } Mp4Sample;

// segment_*.m4s: moof(mfhd+traf[tfhd+tfdt+trun]) + mdat. base_dt_ms = tempo do 1o sample (ms).
// Retorna 0 em sucesso.
int mp4_write_segment(const char* path, uint32_t seq, int64_t base_dt_ms,
                      const Mp4Sample* samples, int count);

// Variante com deslocamento de composicao por amostra (pts - dts, em ms; NULL = nenhum): para
// segmento copiado de fonte com quadros B. base_dt_ms e as duracoes sao de DECODIFICACAO.
int mp4_write_segment_cts(const char* path, uint32_t seq, int64_t base_dt_ms,
                          const Mp4Sample* samples, int count, const int* cts_ms);

// Mesmas caixas, montadas em MEMORIA (o ao vivo de camera serve da RAM, sem tocar o disco).
// Em sucesso devolve 0 e um buffer do memory_pool que o CHAMADOR libera (memop_free_raw).
int mp4_build_init(uint8_t** out, int* out_len, int width, int height,
                   const uint8_t* avcc, int avcc_len);
int mp4_build_segment(uint8_t** out, int* out_len, uint32_t seq, int64_t base_dt_ms,
                      const Mp4Sample* samples, int count);

// ---------- Fragmentado/CMAF: rendition de AUDIO AAC (para HLS) ----------
// init-audio.mp4 (timescale de audio = rate). Retorna 0 em sucesso.
int mp4_write_init_audio(const char* path, const uint8_t* asc, int asc_len, int rate, int channels);
// Os segmentos de audio reutilizam mp4_write_segment (samples AAC, keyframe=1, durations em 'rate' units).
