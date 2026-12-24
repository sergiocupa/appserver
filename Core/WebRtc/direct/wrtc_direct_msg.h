//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 5 (direto): mensagens do canal de controle da sessao direta (especificacao no
//  plano, 6.1). Sem I/O: escreve e le bytes.
//
//  Cada mensagem: tipo (1 byte), reservado (1, zero), tamanho do corpo (2, big-endian), corpo.
//    1 OLA      cliente -> servidor: versao, modos de protecao aceitos (mascara), FEC aceito
//               (mascara), porta UDP do cliente, formatos que aceita receber (mascara 1 << formato)
//               e os fluxos que quer mandar (tipo, formato, canais).
//    2 SESSAO   servidor -> cliente: id, segredo de retomada (16), modo, chaves e sais dos dois
//               sentidos, porta UDP do servidor, CNAME, ids das extensoes, tabela de fluxos.
//    3 PRONTO   cliente -> servidor (corpo vazio).
//    4 MENSAGEM os dois: corpo = bytes da aplicacao.
//    5 RETOMA   cliente -> servidor: id, segredo e quantas MENSAGEM o cliente ja recebeu.
//    6 FIM      os dois: codigo do motivo (1 byte).
//    7 CONFIRMA os dois: quantas MENSAGEM recebeu desde o comeco da sessao (4 bytes). Quem manda
//               guarda cada MENSAGEM ate ela ser confirmada e, depois de um RETOMA, manda de novo
//               as que o outro lado nao confirmou: o comando chega mesmo se o TCP cair no meio.
//               Tambem serve de batimento do canal (a cada 5 s).

#ifndef WRTC_DIRECT_MSG_H
#define WRTC_DIRECT_MSG_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_DIRECT_VERSION      1
#define WRTC_DIRECT_MAX_FLOWS  16
#define WRTC_DIRECT_HEADER   4
#define WRTC_DIRECT_BODY_MAX   65535

enum
{
    WRTC_DMSG_HELLO = 1,
    WRTC_DMSG_SESSION,
    WRTC_DMSG_READY,
    WRTC_DMSG_MESSAGE,
    WRTC_DMSG_RESUME,
    WRTC_DMSG_END,
    WRTC_DMSG_CONFIRM
};

/* Motivos do FIM. */
enum
{
    WRTC_DIRECT_END_NORMAL = 0,           /* a aplicacao fechou */
    WRTC_DIRECT_END_NO_MODE,             /* nenhum modo de protecao em comum */
    WRTC_DIRECT_END_NO_SESSION,           /* RETOMA de sessao que nao existe (ou segredo errado) */
    WRTC_DIRECT_END_REFUSED,             /* o servidor nao aceita mais sessoes */
    WRTC_DIRECT_END_PROTOCOL             /* mensagem fora de ordem ou malformada */
};

/* Tipos de fluxo da tabela (spec 6.1). */
enum { WRTC_DIRECT_VIDEO = 1, WRTC_DIRECT_AUDIO = 2, WRTC_DIRECT_OBJECT = 3 };
/* Sentido de um fluxo. */
enum { WRTC_DIRECT_FROM_SERVER = 0, WRTC_DIRECT_FROM_CLIENT = 1 };
/* FEC aceito (mascara do OLA). */
enum { WRTC_DIRECT_FEC_ROWS = 1, WRTC_DIRECT_FEC_2D = 2 };

typedef struct WrtcDirectRequest
{
    uint8_t type;                         /* WRTC_DIRECT_VIDEO/AUDIO/OBJETO */
    uint8_t format;                      /* WrtcFormat */
    uint8_t channels;                       /* audio: 1 ou 2 */
} WrtcDirectRequest;

typedef struct WrtcDirectHello
{
    uint8_t          version;
    uint8_t          modes;               /* WRTC_PROTECTION_* aceitos */
    uint8_t          fec;                 /* WRTC_DIRECT_FEC_* aceitos */
    uint16_t         port_udp;
    uint32_t         receive;              /* formatos que aceita receber: bit (1 << formato) */
    int              n_send;
    WrtcDirectRequest do_send[WRTC_DIRECT_MAX_FLOWS];
} WrtcDirectHello;

typedef struct WrtcDirectFlow
{
    uint8_t  idx;
    uint8_t  flow_dir;                     /* WRTC_DIRECT_FROM_SERVER / DO_CLIENTE */
    uint8_t  type;                        /* WRTC_DIRECT_VIDEO/AUDIO/OBJETO */
    uint8_t  format;                     /* WrtcFormat */
    uint8_t  pt, channels;
    uint32_t ssrc, clock_rate;
    uint8_t  pt_rtx;                      /* 0 = sem RTX */
    uint32_t ssrc_rtx;
    uint8_t  reference;                  /* objeto: indice do video a que se refere (255 = nenhum) */
    uint8_t  pt_fec;                      /* 0 = sem FEC */
    uint32_t ssrc_fec;
} WrtcDirectFlow;

typedef struct WrtcDirectSessionMsg
{
    uint32_t        id;
    uint8_t         secret[16];
    uint8_t         mode;                 /* WRTC_PROTECTION_* */
    uint8_t         server_key[16], server_salt[14];   /* protege o que o servidor manda */
    uint8_t         client_key[16], client_salt[14];     /* protege o que o cliente manda */
    uint16_t        port_udp;
    char            cname[33];
    uint8_t         ext_twcc, ext_crc;
    int             n_flows;
    WrtcDirectFlow flows[WRTC_DIRECT_MAX_FLOWS];
} WrtcDirectSessionMsg;

/* Escrevem a mensagem inteira (cabecalho + corpo) em 'buf'. Devolvem o tamanho ou erro. */
int wrtc_dmsg_hello(const WrtcDirectHello* m, uint8_t* buf, size_t cap);
int wrtc_dmsg_session(const WrtcDirectSessionMsg* m, uint8_t* buf, size_t cap);
int wrtc_dmsg_ready(uint8_t* buf, size_t cap);
int wrtc_dmsg_message(const void* data, size_t n, uint8_t* buf, size_t cap);
int wrtc_dmsg_resume(uint32_t id, const uint8_t secret[16], uint32_t received, uint8_t* buf, size_t cap);
int wrtc_dmsg_end(uint8_t reason, uint8_t* buf, size_t cap);
int wrtc_dmsg_confirm(uint32_t received, uint8_t* buf, size_t cap);

/* Proxima mensagem inteira no comeco de 'buf': bytes que ela ocupa (>0), 0 se ainda falta
 * chegar, ou erro (tipo desconhecido, reservado diferente de zero). */
int wrtc_dmsg_next(const uint8_t* buf, size_t n, uint8_t* type, const uint8_t** body, size_t* n_body);

/* Leem o corpo. WRTC_OK ou erro (FORMATO/CURTO; SUPORTE para versao ou limites). */
int wrtc_dmsg_read_hello(const uint8_t* body, size_t n, WrtcDirectHello* m);
int wrtc_dmsg_read_session(const uint8_t* body, size_t n, WrtcDirectSessionMsg* m);
int wrtc_dmsg_read_resume(const uint8_t* body, size_t n, uint32_t* id, uint8_t secret[16], uint32_t* received);
int wrtc_dmsg_read_end(const uint8_t* body, size_t n, uint8_t* reason);
int wrtc_dmsg_read_confirm(const uint8_t* body, size_t n, uint32_t* received);

#ifdef __cplusplus
}
#endif

#endif
