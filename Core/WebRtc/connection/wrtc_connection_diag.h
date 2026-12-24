//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 5 (conexao): diagnostico das voltas de 16 e 32 bits (etapa 3.4). Faz uma
//  conexao nova comecar com SEQ RTP, timestamp RTP e TSN SCTP perto da volta, e le os valores
//  atuais, para os testes de longa duracao atravessarem as voltas em segundos. Nao e para uso
//  normal da aplicacao.

#ifndef WRTC_CONNECTION_DIAG_H
#define WRTC_CONNECTION_DIAG_H

#include "connection/wrtc_connection.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrtcConnectionWraps
{
    uint16_t  next_seq[2];
    uint32_t  next_ts[2];
    long long roc[2];
    uint32_t  next_tsn;
    int       consents_sent, consents_ok;
} WrtcConnectionWraps;

/* Antes de negociar: as trilhas e o canal comecam perto da volta. */
int wrtc_connection_diag_near_wrap(WrtcConnection* c);
/* Valores atuais das duas primeiras trilhas, do canal e do consentimento do ICE. */
int wrtc_connection_diag_wraps(WrtcConnection* c, WrtcConnectionWraps* f);

#ifdef __cplusplus
}
#endif

#endif
