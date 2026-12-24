//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): log. Ver o .h.

#include "base/wrtc_log.h"
#include "base/wrtc_time.h"
#include "atomics.h"
#include <stdarg.h>
#include <stdio.h>

static xatomic_int g_level;                                   /* 0 = desligado */
static xatomic_ptr g_fn;
static xatomic_ptr g_user;

void wrtc_log_define(WrtcLogLevel level, WrtcLogFn fn, void* user)
{
    /* desliga, troca o destino, liga: quem estiver registrando agora ve um ou outro, inteiro */
    atomic_set_inline(&g_level, 0);
    atomic_set_ptr_inline(&g_fn, (void*)fn);
    atomic_set_ptr_inline(&g_user, user);
    atomic_set_inline(&g_level, (int)level);
}

int wrtc_log_active(WrtcLogLevel level)
{
    return level != WRTC_LOG_NONE && (int)level <= atomic_get_inline(&g_level);
}

const char* wrtc_log_level_text(WrtcLogLevel level)
{
    static const char* T[] = { "none", "error", "warning", "info", "debug" };
    return (unsigned)level < 5 ? T[level] : "?";
}

void wrtc_log(WrtcLogLevel level, const char* module, const char* fmt, ...)
{
    if (!wrtc_log_active(level) || !fmt) return;
    char text[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    WrtcLogFn fn = (WrtcLogFn)atomic_get_ptr_inline(&g_fn);
    if (fn) { fn(level, module ? module : "", text, atomic_get_ptr_inline(&g_user)); return; }
    uint64_t us = wrtc_now_us();
    fprintf(stderr, "[%llu.%06llu] webrtc %s %s: %s\n", (unsigned long long)(us / 1000000u), (unsigned long long)(us % 1000000u),
            wrtc_log_level_text(level), module ? module : "", text);
}
