//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  frag_context_internal: o que era global no fragmenter (frag_session.c e frag_process.c), num
//  contexto. Uma biblioteca de midia por FragContext: raiz das sessoes, travas, jobs em voo, modo
//  padrao de arquivo cortado e prefixo publico das URLs. So os dois .c do fragmenter veem os
//  campos; quem usa a biblioteca ve o tipo opaco (frag_session.h). Pendencia 3.1, 16/11.

#pragma once
#include "frag_process.h"    // FragContext (opaco), FragRunner, GwControl, GwCutMode
#include "memory_pool.h"     // MemPoolStats
#include "thread_handler.h"  // xmutex_t

#define FRAG_MAX_JOBS 16
#define FRAG_ID_MAX   64

typedef struct
{
    char        id[FRAG_ID_MAX];
    GwControl   ctl;
    int         in_use;
    int         has_session; // uma pasta avulsa e exclusiva, mas nao tem metadados para gravar
    MemPoolStats mem_begin;   // snapshot no job_begin; o delta e gravado no job_end
    FragWorkMemory mem;       // Valid: o delta veio pronto, de outro processo
}
FragJob;

struct FragContext
{
    char      root[512];
    int       ready;
    xmutex_t  lock;
    // Serializa toda gravacao de session.json (alteracoes e criacao). Sem ela, duas alteracoes ao
    // mesmo tempo liam a mesma versao e a ultima a gravar apagava o campo da outra; e duas criacoes
    // no mesmo segundo podiam escolher o mesmo id (RELEASE.html, item 2.1.7).
    xmutex_t  edit;
    FragJob   jobs[FRAG_MAX_JOBS];
    int       leak_scan;
    // frag_process.c
    GwCutMode cut_mode;           // padrao para arquivo cortado (frag_set_default_cut_mode)
    char      prefix[128];      // prefixo publico das URLs (frag_set_public_prefix)
    FragRunner runner;            // NULL = frag_work_run aqui mesmo
    void*     runner_user;
    int       created;            // 1 = frag_context_create (frag_context_destroy libera); 0 = o padrao
    // frag_live.c (pendencia 3.5): as transmissoes ao vivo deste contexto, criadas na primeira
    struct FragLiveSet* live_set;
};

// frag_live.c: para as transmissoes e libera a tabela (frag_context_destroy chama).
void frag_live_free_in(FragContext* ctx);
