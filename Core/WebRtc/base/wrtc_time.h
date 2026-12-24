//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): relogios.
//    wrtc_now_us   monotonico (nao volta com ajuste de hora): prazos, temporizadores, RTT
//    wrtc_unix_us    hora de parede, microssegundos desde 1970
//    wrtc_ntp_now  hora de parede no formato NTP de 64 bits (RTCP SR, sincronia labial)

#ifndef WRTC_TIME_H
#define WRTC_TIME_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Segundos entre 1900 (epoca NTP) e 1970 (epoca Unix). */
#define WRTC_NTP_UNIX_DELTA 2208988800ULL

uint64_t wrtc_now_us(void);
uint64_t wrtc_unix_us(void);
uint64_t wrtc_ntp_now(void);

/* Conversoes NTP de 64 bits (32 bits de segundos desde 1900 + 32 bits de fracao). */
uint64_t wrtc_ntp_from_unix_us(uint64_t unix_us);
uint64_t wrtc_unix_us_from_ntp(uint64_t ntp);

void wrtc_sleep_ms(uint32_t ms);

#ifdef __cplusplus
}
#endif

#endif
