//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Utilitarios dos testes do WebRtc: dados de teste em arquivo e hexadecimal.

#ifndef WRTC_TEST_UTIL_H
#define WRTC_TEST_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include "base/wrtc_udp.h"

/* Le Core/WebRtc/test/data/<relativo> inteiro (malloc + '\0' no fim; libere com free). NULL se falhar. */
char*  wrtc_test_read_data(const char* relative, size_t* n);
/* Hexadecimal (pares, sem separador) para bytes; devolve quantos bytes escreveu. */
size_t wrtc_test_hex(const char* s, uint8_t* output, size_t cap);
/* Servidor TURN de referencia (coturn) para interoperabilidade, em WRTC_TURN_EXTERNAL =
 * "ip:porta usuario senha" (o run_linux.sh sobe um em loopback). Devolve 1 se configurado. */
int    wrtc_test_turn_external(WrtcAddress* server, char* user, size_t cap_u, char* password, size_t cap_s);

/* Dados gerados por demanda (etapa 7.2): confere test/data/generated/manifest.txt (cada arquivo
 * listado existe com o tamanho anotado) e, se faltar algo, roda test/tools/prepare_data.py
 * uma vez e confere de novo. Feito uma vez por processo, no wrtc_test_init. Devolve 1 pronto,
 * ou 0 com o motivo (a mensagem da verificacao, de test/data/generated/failure.txt). */
int    wrtc_test_data_ready(char* reason, size_t cap);
/* Situacao do navegador anotada pela verificacao: 1 ok (com as extensoes RTP), 0 ausente (os
 * casos Interop saem pulados), -1 sem as extensoes ou nao abriu (os casos Interop reprovam). */
int    wrtc_test_browser(char* reason, size_t cap);

/* No comeco de cada caso Interop: pula sem navegador, reprova sem as extensoes RTP. */
#define WRTC_REQUIRE_BROWSER(r)                                                     \
    do {                                                                            \
        char m_nav_[400];                                                           \
        int e_nav_ = wrtc_test_browser(m_nav_, sizeof m_nav_);                   \
        if (e_nav_ == 0) T_SKIP((r), "%s", m_nav_);                                 \
        T_ASSERT((r), e_nav_ > 0, "browser: %s", m_nav_);                         \
    } while (0)

#endif
