//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Declaracao de todos os casos de teste do WebRtc, a partir das listas em cases/*.inc.

#ifndef WRTC_CASES_H
#define WRTC_CASES_H

#include "ctest_core.h"

#define CASE(group, name, function) void function(TestResult* r);
/* Caso longo (pendencia 4.13): fora do "Executar todos" padrao -- categoria Longo no Gerenciador de
 * Testes, rotulo longo no CTest, e o run_windows.bat so roda com WEBRTC_LONG=1. Exige a maquina
 * livre: com outro processo pesado as medidas de tempo mudam (A6). */
#define CASE_LONG(group, name, function) CASE(group, name, function)
#include "cases/all.inc"
#undef CASE
#undef CASE_LONG

#endif
