//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  gw_audio: o audio da escada do HLS e do DASH (RELEASE.html, item 2.2.3).
//
//  Antes o AAC da fonte era copiado como estava, numa faixa so: os 260 kbps de uma fonte iam
//  junto ate a pista de 144p, onde eram metade da banda. Agora, com a escada de audio pedida no
//  perfil (MediaProfile.AudioMainBps > 0), sao ate duas faixas:
//    - a PRINCIPAL, em AAC-LC a AudioMainBps (128 kbps), para as pistas de lado menor acima de
//      AudioLowSide (240);
//    - a BAIXA, em HE-AAC a AudioLowBps (64 kbps), para as pistas de 240p e 144p.
//  Faixa em que o AAC da fonte cabe (AudioSourceBps ate o bitrate dela, com 5% de folga) e copia,
//  sem recodificar; se as duas couberem, fica uma faixa so, copiada. Faixa que nenhuma pista usa
//  nao e criada. Sem a escada no perfil, uma faixa copiada, como antes.
//
//  As faixas recodificadas saem do MESMO decode da fonte e comecam em zero, alinhadas ao video:
//  o atraso do encoder e descontado no tempo dos pacotes, o audio que entra atrasado na fonte
//  ganha silencio na frente, e o primeiro pacote de cada faixa cai exatamente em zero. Quadro da
//  fonte que nao decodifica vira silencio da mesma duracao (a linha do tempo nao anda), e no fim
//  sai um aviso. Saida em mono ou estereo (fonte com mais canais e misturada pelo decoder).
//
//  Fonte em Opus (WebM enviado, pendencia 3.3): toda faixa e recodificada para AAC (nao ha copia).
//  Fonte de outro formato (ou de quadros crus): sem audio (NULL). O aviso de "audio de outro
//  formato" e de quem conhece o arquivo (frag_process), porque a fonte nem entrega esse audio.

#pragma once
#include "gw_types.h"

#define GW_AUDIO_MAX_RENDITIONS 2

typedef struct
{
    int            Copy;               // 1 = o AAC da fonte, sem recodificar
    int            Aot;                 // tipo de objeto do AudioSpecificConfig: 2 = AAC-LC, 5 = HE-AAC
    int            Bps;                 // bitrate pedido (copia: o medido da fonte; 0 = nao se sabe)
    int            SampleRate, Channels;
    const uint8_t* Asc; int AscLen;     // vale enquanto o GwAudio estiver aberto
    const char*    Name;                // prefixo dos arquivos: "audio" (principal), "audio-he" (baixa)
}
GwAudioRendition;

typedef struct GwAudio GwAudio;

// Recebe cada pacote de saida (tempo em us, ja na linha do tempo da apresentacao).
typedef void (*GwAudioOutFn)(void* user, int rendition, const GwPacket* pkt);

// Decide as faixas e abre decoder e encoders. 'lados': lado menor de cada pista de video
// ('nrend' pistas; 0 pistas = uma saida so, que usa a principal). NULL = sem audio.
GwAudio* gw_audio_open(const MediaStreamInfo* ain, const MediaProfile* p, const int* sides, int nrend, const GwFeedback* fb);

int                 gw_audio_renditions(const GwAudio* a);               // 1 ou 2
const GwAudioRendition* gw_audio_rendition(const GwAudio* a, int i);
int                 gw_audio_of_track(const GwAudio* a, int r);      // faixa que acompanha a pista r

// Um pacote de audio da fonte (tempo >= 0). Copia: passa como esta; recodificada: decodifica uma
// vez e alimenta os encoders.
void gw_audio_write(GwAudio* a, const GwPacket* pkt, GwAudioOutFn out, void* user);
// Fim da fonte: esvazia os encoders (e avisa se algum quadro virou silencio).
void gw_audio_end(GwAudio* a, GwAudioOutFn out, void* user);
void gw_audio_close(GwAudio* a);
