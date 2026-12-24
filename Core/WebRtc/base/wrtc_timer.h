//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): temporizadores (retransmissao de STUN e DTLS, consentimento do ICE,
//  T3 do SCTP, relatorios RTCP...).
//
//  Fila de prioridade por prazo, de uma thread so (a thread de rede da conexao). Quem dirige
//  pergunta o proximo prazo, espera o socket ate la e chama wrtc_timers_trigger.
//  Um callback pode agendar e cancelar outros (inclusive reagendar a si mesmo). Prazos iguais
//  disparam na ordem em que foram agendados.

#ifndef WRTC_TIMER_H
#define WRTC_TIMER_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*WrtcTimerFn)(void* ctx, uint64_t now_us);

typedef struct WrtcTimers WrtcTimers;

WrtcTimers* wrtc_timers_create(void);
void     wrtc_timers_destroy(WrtcTimers* t);

/* Agenda fn(ctx) para quando agora >= prazo_us. Devolve o id (> 0) ou 0 se faltou memoria. */
uint32_t wrtc_timer_schedule(WrtcTimers* t, uint64_t deadline_us, WrtcTimerFn fn, void* ctx);
/* 1 se cancelou, 0 se o id nao estava pendente (ja disparou ou nunca existiu). */
int      wrtc_timer_cancel(WrtcTimers* t, uint32_t id);

/* Prazo mais proximo, ou UINT64_MAX se nao ha nenhum. */
uint64_t wrtc_timers_next(const WrtcTimers* t);
/* Dispara todos os vencidos ate agora_us. Devolve quantos disparou. */
int      wrtc_timers_trigger(WrtcTimers* t, uint64_t now_us);
size_t   wrtc_timers_pending(const WrtcTimers* t);

#ifdef __cplusplus
}
#endif

#endif
