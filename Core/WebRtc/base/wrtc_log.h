//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): log da biblioteca.
//
//  Desligado por padrao (uma biblioteca nao escreve sozinha). A aplicacao escolhe o nivel e para
//  onde vai: wrtc_log_define(nivel, fn, usuario); sem fn, vai para a saida de erro padrao com a
//  hora. A funcao e chamada da thread que registrou (thread de rede, tarefa no pool, aplicacao):
//  tem de aguentar chamadas de varias threads ao mesmo tempo.
//  Nivel desligado custa um teste atomico (wrtc_log_active): nada e formatado. Nada por pacote:
//  as camadas so registram mudancas de estado, falhas e descartes (com limite de frequencia).

#ifndef WRTC_LOG_H
#define WRTC_LOG_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum WrtcLogLevel
{
    WRTC_LOG_NONE = 0,
    WRTC_LOG_ERROR,
    WRTC_LOG_WARNING,
    WRTC_LOG_INFO,
    WRTC_LOG_DEBUG
} WrtcLogLevel;

typedef void (*WrtcLogFn)(WrtcLogLevel level, const char* module, const char* text, void* user);

/* Registra ate 'nivel' (NADA desliga). fn NULL = saida de erro padrao. */
void        wrtc_log_define(WrtcLogLevel level, WrtcLogFn fn, void* user);
int         wrtc_log_active(WrtcLogLevel level);
void        wrtc_log(WrtcLogLevel level, const char* module, const char* fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;
const char* wrtc_log_level_text(WrtcLogLevel level);

#ifdef __cplusplus
}
#endif

#endif
