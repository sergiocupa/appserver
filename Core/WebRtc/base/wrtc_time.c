//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): relogios (ver wrtc_time.h).

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "base/wrtc_time.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif

uint64_t wrtc_now_us(void)
{
#ifdef _WIN32
    static LARGE_INTEGER freq;          /* constante desde o boot: corrida aqui e inofensiva */
    LARGE_INTEGER c;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    /* divide em duas partes para nao estourar 64 bits em maquinas ligadas ha muito tempo */
    uint64_t s = (uint64_t)(c.QuadPart / freq.QuadPart);
    uint64_t r = (uint64_t)(c.QuadPart % freq.QuadPart);
    return s * 1000000ULL + r * 1000000ULL / (uint64_t)freq.QuadPart;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000ULL + (uint64_t)t.tv_nsec / 1000ULL;
#endif
}

uint64_t wrtc_unix_us(void)
{
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t t100 = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;   /* 100 ns desde 1601 */
    return t100 / 10ULL - 11644473600ULL * 1000000ULL;
#else
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (uint64_t)t.tv_sec * 1000000ULL + (uint64_t)t.tv_nsec / 1000ULL;
#endif
}

uint64_t wrtc_ntp_from_unix_us(uint64_t unix_us)
{
    uint64_t seg = unix_us / 1000000ULL + WRTC_NTP_UNIX_DELTA;
    uint64_t us  = unix_us % 1000000ULL;
    uint64_t fraction = (us << 32) / 1000000ULL;
    return ((seg & 0xFFFFFFFFULL) << 32) | fraction;
}

uint64_t wrtc_unix_us_from_ntp(uint64_t ntp)
{
    uint64_t seg = ntp >> 32;
    uint64_t fraction = ntp & 0xFFFFFFFFULL;
    /* arredonda a fracao para o microssegundo mais proximo: ida e volta nao perde 1 us */
    return (seg - WRTC_NTP_UNIX_DELTA) * 1000000ULL + ((fraction * 1000000ULL + 0x80000000ULL) >> 32);
}

uint64_t wrtc_ntp_now(void)
{
    return wrtc_ntp_from_unix_us(wrtc_unix_us());
}

void wrtc_sleep_ms(uint32_t ms)
{
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec t;
    t.tv_sec = ms / 1000;
    t.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&t, &t) != 0) { }
#endif
}
