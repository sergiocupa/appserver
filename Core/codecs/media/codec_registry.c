//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  O registro dos codecs: a lista unica que o nucleo percorre.
//
//  Ela tem duas origens, e o resto do sistema nao distingue uma da outra:
//    EMBUTIDOS  - so o caminho de hardware;
//    PLUGINS    - todos os codecs, trazidos de uma DLL/.so em tempo de execucao.
//
//  ORDEM: hardware antes de software, que e a ordem de tentativa da cascata (enc_select.c)
//  e tambem a ordem em que as listas de diagnostico aparecem. Entre os de software, os
//  plugins vem DEPOIS dos embutidos -- assim um plugin nao rouba silenciosamente o lugar de
//  um codec que ja estava no binario.

#include "codec_plugin.h"
#include "codec_lock.h"
#include <stddef.h>
#include <string.h>

extern const CodecPluginSet codec_set_hw;

// Codec e SEMPRE plugin: H.264, H.265, VP9, AV1 e Opus vivem em modulos proprios, carregados
// sob demanda (ver codec_loader.c). Aqui dentro fica so o caminho de HARDWARE, que nao e
// plugin porque o gw_decode fala com a GPU direto, por outra via.
static const CodecPluginSet* const BUILT_IN[] =
{
    &codec_set_hw,     // mf-hw (encode), dxva / vaapi (decode)
};
#define N_BUILT_IN ((int)(sizeof(BUILT_IN) / sizeof(BUILT_IN[0])))

#define MAX_EXTRA    16
#define MAX_PLUGINS  128

static const CodecPluginSet* g_extra[MAX_EXTRA];
static int g_nextra;

static const CodecPlugin*     g_flat[MAX_PLUGINS];
static const CodecPluginSet*  g_owner[MAX_PLUGINS];
static int g_count = -1;

// Readers walk g_flat by index without a lock, while another thread may be loading a module. So the
// list never empties and never reorders under them: a new module goes to the END, and the count is
// published after the items. Removing reorders it: codec_plugin_unload does it with nobody inside
// (codec_enter).
static CodecLock g_lock = CODEC_LOCK_INIT;

static int add_set(const CodecPluginSet* cs, int hardware, int count)
{
    if (!cs || cs->Abi != CODEC_PLUGIN_ABI) return count;   // conjunto de outra versao: ignorado
    for (int i = 0; i < cs->Count && count < MAX_PLUGINS; i++)
    {
        const CodecPlugin* p = &cs->Items[i];
        if (p->Abi != CODEC_PLUGIN_ABI) continue;
        if (!!p->Hardware != !!hardware) continue;
        g_owner[count] = cs;
        g_flat[count] = p;
        count++;
    }
    return count;
}

// Resolucao SOB DEMANDA. Nao ha um comando de carga para chamar antes: quem pede um codec
// carrega o modulo daquele codec, se houver, e so ele. Antes isto era uma varredura da
// pasta inteira na primeira consulta -- funcionava, mas trazia para o processo modulos que
// ninguem tinha pedido.
//
// codec_plugins_autoload(0) desliga, para quem quiser carregar na mao.
int codec_plugin_load_for(MediaCodec codec);
int codec_plugins_load(const char* folder);

static int g_autoload = 1;

void codec_plugins_autoload(int enabled) { g_autoload = enabled; }

// Garante que o modulo desse codec, se existir, ja entrou. MEDIA_CODEC_NONE = "quero ver
// tudo o que existe" (as listas de diagnostico), e ai nao ha como fugir da varredura.
void codec_plugin_ensure(MediaCodec codec)
{
    if (!g_autoload) return;

    if (codec == MEDIA_CODEC_NONE)
    {
        codec_plugins_load(0);
        return;
    }
    codec_plugin_load_for(codec);
}

static void rebuild(void)   // with g_lock held
{
    int n = 0;
    for (int s = 0; s < N_BUILT_IN; s++) n = add_set(BUILT_IN[s], 1, n);   // hardware primeiro
    for (int s = 0; s < g_nextra;   s++) n = add_set(g_extra[s],   1, n);
    for (int s = 0; s < N_BUILT_IN; s++) n = add_set(BUILT_IN[s], 0, n);   // depois software
    for (int s = 0; s < g_nextra;   s++) n = add_set(g_extra[s],   0, n);
    CODEC_PUBLISH(g_count, n);
}

static void build_list(void)
{
    if (CODEC_READ(g_count) >= 0) return;
    codec_lock(&g_lock);
    if (g_count < 0) rebuild();
    codec_unlock(&g_lock);
}

// ---- o que o carregador usa ------------------------------------------------

void codec_registry_add(const CodecPluginSet* cs)
{
    if (!cs) return;
    codec_lock(&g_lock);
    int known = g_nextra >= MAX_EXTRA;
    for (int i = 0; i < g_nextra; i++) if (g_extra[i] == cs) known = 1;
    if (!known)
    {
        int hardware = 0;
        for (int i = 0; i < cs->Count; i++) if (cs->Items[i].Hardware) hardware = 1;
        g_extra[g_nextra++] = cs;
        if (g_count < 0 || hardware) rebuild();                          // hardware goes before the software ones
        else                         CODEC_PUBLISH(g_count, add_set(cs, 0, g_count));
    }
    codec_unlock(&g_lock);
}

void codec_registry_remove(const CodecPluginSet* cs)
{
    codec_lock(&g_lock);
    for (int i = 0; i < g_nextra; i++)
    {
        if (g_extra[i] != cs) continue;
        for (int k = i; k < g_nextra - 1; k++) g_extra[k] = g_extra[k + 1];
        g_nextra--;
        g_extra[g_nextra] = 0;
        rebuild();
        break;
    }
    codec_unlock(&g_lock);
}

// ---- consulta --------------------------------------------------------------

int codec_plugin_count(void)
{
    build_list();
    return (int)CODEC_READ(g_count);
}

const CodecPlugin* codec_plugin_at(int index)
{
    build_list();
    return (index >= 0 && index < (int)CODEC_READ(g_count)) ? g_flat[index] : 0;
}

// De qual conjunto este backend veio. E o que permite segurar o modulo enquanto ha
// encoder aberto (codec_loader.c).
const CodecPluginSet* codec_plugin_set_of(const CodecPlugin* p)
{
    build_list();
    for (int i = 0; i < (int)CODEC_READ(g_count); i++) if (g_flat[i] == p) return g_owner[i];
    return 0;
}

const CodecPlugin* codec_plugin_find(MediaCodec codec, int role)
{
    codec_plugin_ensure(codec);
    build_list();
    for (int i = 0; i < (int)CODEC_READ(g_count); i++)
    {
        const CodecPlugin* p = g_flat[i];
        if (p->Codec == codec && (p->Role & role) && p->Compiled) return p;
    }
    return 0;
}

// The names of the backends live in the module, and the lists go on being read after it leaves.
const char* codec_name_keep(const char* name)
{
    static char kept[64][40];
    static int  n;
    const char* r = "?";
    if (!name) return name;
    codec_lock(&g_lock);
    for (int i = 0; i < n && r[0] == '?'; i++) if (strcmp(kept[i], name) == 0) r = kept[i];
    if (r[0] == '?' && n < 64 && strlen(name) < sizeof kept[0]) { strcpy(kept[n], name); r = kept[n++]; }
    codec_unlock(&g_lock);
    return r;
}
