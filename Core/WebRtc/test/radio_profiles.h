//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Perfis de rede de radio para o proxy UDP dos testes (etapa 6.8): programas de passos com
//  quedas, rajadas de perda (Gilbert-Elliott), banda que muda e RTT de 50 a 500 ms. Os dois
//  sentidos iguais. Usados pela ferramenta direct_client (--profile), pelos casos de teste e pela
//  ponta C do Chrome (comando R).
//
//    quedas         5 Mbit/s, RTT 60 ms; quedas de 1, 5, 15 e 40 s com 10 s normais entre elas (116 s)
//    quedas_curtas  o mesmo com quedas de 1 e 4 s (26 s; cabe no consentimento do ICE do Chrome, 30 s)
//    rajadas        3 Mbit/s, RTT 100 ms, Gilbert-Elliott p = 1,5%, r = 25% (perda media ~5,7%, em
//                   rajadas de ~4 pacotes) (30 s)
//    banda          RTT 80 ms; 5 Mbit/s 10 s -> 300 kbit/s 15 s -> 5 Mbit/s 15 s (40 s)
//    rtt            3 Mbit/s; RTT 50 -> 200 -> 500 -> 50 ms, 10 s cada, variacao de 5% (40 s)
//    radio          RTT 150 ms +-20; rajadas leves; 2 Mbit/s 10 s -> 500 kbit/s 10 s -> queda de 1 s
//                   -> 2 Mbit/s 14 s (35 s)
//    minima         150 kbit/s, RTT 200 ms (30 s): a sessao nao pode cair

#ifndef WRTC_TEST_PROFILES_RADIO_H
#define WRTC_TEST_PROFILES_RADIO_H

#include "test_proxy_udp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PROFILE_MAX_PASSOS 16

typedef struct ProfileRadio
{
    const char* name;
    const char* description;
    int         n;
    ProxyStep  passos[PROFILE_MAX_PASSOS];
    uint32_t    length_ms;
} ProfileRadio;

/* NULL se nao existe. */
const ProfileRadio* profile_radio(const char* name);
/* Todos (n = quantos). */
const ProfileRadio* profiles_radio(int* n);
/* Aplica o perfil no proxy (programa sem repeticao). */
int profile_radio_apply(ProxyUdp* p, const ProfileRadio* f);

#ifdef __cplusplus
}
#endif

#endif
