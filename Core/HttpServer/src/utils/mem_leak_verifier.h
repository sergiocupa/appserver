//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Verificador de relatorio do mem_leak_watch (xplatbase) em C puro.
//  Permite que a aplicacao, testes e controladores verifiquem programaticamente
//  se houve vazamento real de memoria, filtrando raizes estaticas internas conhecidas.

#ifndef MEM_LEAK_VERIFIER_H
#define MEM_LEAK_VERIFIER_H

#ifdef __cplusplus
extern "C" {
#endif

#include "xplatbase.h"

#define MEM_LEAK_MAX_ITEMS 32

typedef struct MemLeakItem
{
    void*   SpanBase;
    uint64  Bytes;
    uint32  UsedBlocks;
    uint64  AgeMs;
    char    RawSite[384];
    char    PrimaryFunc[64];
    char    PrimaryFile[64];
    int     PrimaryLine;
    boolean IsInternalFalsePositive; /* Raiz estatica interna ao xplatbase (ex.: static list em thread_handler) */
}
MemLeakItem;

typedef struct MemLeakReport
{
    boolean ScanExecuted;
    boolean IsClean;                 /* true se AppLeakCandidates == 0 */
    uint32  TotalCandidates;         /* Total bruto retornado pela varredura */
    uint32  AppLeakCandidates;       /* Candidatos atribuidos a codigo da aplicacao */
    uint64  TotalBytes;              /* Total bruto em bytes */
    uint64  AppLeakBytes;            /* Bytes em vazamento da aplicacao */
    uint32  InternalRoots;           /* Raizes estaticas internas conhecidas filtradas */
    char    Summary[256];            /* Resumo legivel em texto */
}
MemLeakReport;

/* Analisa o texto em formato TSV gerado pelo mem_leak_watch.
 * Preenche out_report e opcionalmente ate max_items em out_items.
 * Retorna true se o parseamento foi bem-sucedido. */
boolean mem_leak_verify_report_text(const char* tsv_text, MemLeakReport* out_report, MemLeakItem* out_items, int max_items);

/* Dispara a varredura do mem_leak_watch no Windows, le a saida e verifica o relatorio.
 * Em outros sistemas operacionais, preenche o relatorio como limpo/no-op e retorna true. */
boolean mem_leak_verify_scan_now(MemLeakReport* out_report, MemLeakItem* out_items, int max_items);

/* Formata o relatorio e os itens em formato JSON estruturado */
int     mem_leak_report_to_json(const MemLeakReport* report, const MemLeakItem* items, int item_count, char* out, int out_size);

#ifdef __cplusplus
}
#endif

#endif /* MEM_LEAK_VERIFIER_H */
