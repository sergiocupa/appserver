//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 5 (direto): diagnostico da sessao direta, para os testes. Nao e API para a
//  aplicacao.

#ifndef WRTC_DIRECT_DIAG_H
#define WRTC_DIRECT_DIAG_H

#include "direct/wrtc_direct.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Endereco do socket UDP da sessao (o servidor abre o dele no OLA). */
int wrtc_direct_diag_udp_local(WrtcDirect* d, WrtcAddress* e);
/* Endereco UDP do outro lado como a troca de mensagens deu (IP do TCP com a porta do OLA ou da
 * SESSAO), sem o destino fixo nem a origem aprendida. Depois da tabela. */
int wrtc_direct_diag_udp_remote(WrtcDirect* d, WrtcAddress* e);
/* A midia vai sempre para 'e' (um proxy no meio): vale ja, e no lugar do que a SESSAO ou o OLA
 * disserem; a origem dos pacotes que chegam deixa de mudar o destino. */
int wrtc_direct_diag_fixed_destination(WrtcDirect* d, const WrtcAddress* e);
/* Fecha o TCP do canal sem FIM nem close_notify (como uma queda): o cliente religa com RETOMA. */
int wrtc_direct_diag_kill_channel(WrtcDirect* d);

#ifdef __cplusplus
}
#endif

#endif
