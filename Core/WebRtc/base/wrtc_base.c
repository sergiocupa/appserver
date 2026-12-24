//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): versao, textos de erro e contadores de objetos vivos.

#include "base/wrtc_base.h"
#include "atomics.h"
#include <string.h>
#ifndef _WIN32
#include <pthread.h>
#endif

uint64_t wrtc_thread_id(void)
{
#ifdef _WIN32
    return (uint64_t)GetCurrentThreadId();
#else
    return (uint64_t)(uintptr_t)pthread_self();
#endif
}

/* O contador publico usa inteiros comuns (o cabecalho tambem e lido por C++, que nao tem
 * _Atomic); aqui eles sao tratados como os tipos atomicos do xplatbase, de mesmo tamanho. */
_Static_assert(sizeof(xatomic_int64) == sizeof(int64_t), "counter: xatomic_int64 has another size");
_Static_assert(sizeof(xatomic_int) == sizeof(int32_t), "counter: xatomic_int has another size");

static xatomic_ptr g_counters;

static void register_counter(WrtcCounter* c)
{
    int expected = 0;
    if (!atomic_cas_inline((xatomic_int*)&c->registered, &expected, 1)) return;   /* outra thread registrou */
    void* top = atomic_get_ptr_inline(&g_counters);
    do c->next = (WrtcCounter*)top;
    while (!atomic_cas_ptr_inline(&g_counters, &top, c));
}

void wrtc_counter_add(WrtcCounter* c)
{
    if (!c) return;
    if (!atomic_get_inline((xatomic_int*)&c->registered)) register_counter(c);
    atomic_add64_inline((xatomic_int64*)&c->alive, 1);
}

void wrtc_counter_remove(WrtcCounter* c)
{
    if (!c) return;
    if (!atomic_get_inline((xatomic_int*)&c->registered)) register_counter(c);   /* morrer sem nascer tambem aparece */
    atomic_sub64_inline((xatomic_int64*)&c->alive, 1);
}

long long wrtc_counter_live(const WrtcCounter* c)
{
    return c ? (long long)atomic_get64_inline((xatomic_int64*)&((WrtcCounter*)c)->alive) : 0;
}

const WrtcCounter* wrtc_counters(void)
{
    return (const WrtcCounter*)atomic_get_ptr_inline(&g_counters);
}

const WrtcCounter* wrtc_counter_find(const char* name)
{
    if (!name) return NULL;
    for (const WrtcCounter* c = wrtc_counters(); c; c = c->next)
        if (strcmp(c->name, name) == 0) return c;
    return NULL;
}

const char* wrtc_version(void)
{
    return "WebRtc 0.1 (own implementation in C)";
}

const char* wrtc_error_text(int error)
{
    switch (error)
    {
        case WRTC_OK:             return "ok";
        case WRTC_ERROR:           return "error";
        case WRTC_ERROR_ARGUMENT: return "invalid argument";
        case WRTC_ERROR_SHORT:     return "short data";
        case WRTC_ERROR_FORMAT:   return "invalid format";
        case WRTC_ERROR_MEMORY:   return "out of memory";
        case WRTC_ERROR_CRYPTO:    return "cryptographic failure";
        case WRTC_ERROR_STATE:    return "invalid state";
        case WRTC_ERROR_SUPPORT:   return "not supported";
        case WRTC_ERROR_REPEATED:  return "repeated or too old packet";
        case WRTC_ERROR_CLOSED:   return "closed by the other side";
        default:                  return error >= 0 ? "ok" : "unknown error";
    }
}
