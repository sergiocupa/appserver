//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 2 (stun): mensagens STUN (RFC 8489) com os atributos do ICE (RFC 8445) e
//  do TURN (RFC 8656).
//
//  Leitura: valida cabecalho, cookie, tamanho e os TLVs dentro do pacote, confere a
//  FINGERPRINT se houver, indexa os atributos (sem copiar) e ignora o que vem depois da
//  MESSAGE-INTEGRITY (exceto FINGERPRINT), como o RFC manda.
//  Escrita: atributos com preenchimento a 4 bytes, MESSAGE-INTEGRITY e FINGERPRINT no fim.
//  Retransmissao: cronograma do RFC 8489 6.2.1 (RTO, 3 RTO, 7 RTO... e espera final 16 RTO).

#ifndef WRTC_STUN_H
#define WRTC_STUN_H

#include "base/wrtc_base.h"
#include "base/wrtc_bytes.h"
#include "base/wrtc_udp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_STUN_COOKIE     0x2112A442u
#define WRTC_STUN_HEADER  20
#define WRTC_STUN_MAX_ATRIB  40

/* metodos */
#define WRTC_STUN_BINDING            0x001
#define WRTC_STUN_ALLOCATE           0x003
#define WRTC_STUN_REFRESH            0x004
#define WRTC_STUN_SEND               0x006
#define WRTC_STUN_DATA               0x007
#define WRTC_STUN_CREATE_PERMISSION  0x008
#define WRTC_STUN_CHANNEL_BIND       0x009

/* classes */
#define WRTC_STUN_REQUEST     0
#define WRTC_STUN_INDICATION  1
#define WRTC_STUN_SUCCESS    2
#define WRTC_STUN_ERROR       3

/* atributos */
#define WRTC_STUN_A_MAPPED_ADDRESS      0x0001
#define WRTC_STUN_A_USERNAME            0x0006
#define WRTC_STUN_A_MESSAGE_INTEGRITY   0x0008
#define WRTC_STUN_A_ERROR_CODE          0x0009
#define WRTC_STUN_A_UNKNOWN_ATTRIBUTES  0x000A
#define WRTC_STUN_A_CHANNEL_NUMBER      0x000C
#define WRTC_STUN_A_LIFETIME            0x000D
#define WRTC_STUN_A_XOR_PEER_ADDRESS    0x0012
#define WRTC_STUN_A_DATA                0x0013
#define WRTC_STUN_A_REALM               0x0014
#define WRTC_STUN_A_NONCE               0x0015
#define WRTC_STUN_A_XOR_RELAYED_ADDRESS 0x0016
#define WRTC_STUN_A_REQUESTED_TRANSPORT 0x0019
#define WRTC_STUN_A_DONT_FRAGMENT       0x001A
#define WRTC_STUN_A_XOR_MAPPED_ADDRESS  0x0020
#define WRTC_STUN_A_PRIORITY            0x0024
#define WRTC_STUN_A_USE_CANDIDATE       0x0025
#define WRTC_STUN_A_SOFTWARE            0x8022
#define WRTC_STUN_A_FINGERPRINT         0x8028
#define WRTC_STUN_A_ICE_CONTROLLED      0x8029
#define WRTC_STUN_A_ICE_CONTROLLING     0x802A

/* Atributo de 0x0000 a 0x7FFF e de "compreensao obrigatoria": desconhecido gera erro 420. */
#define WRTC_STUN_REQUIRED(t) ((t) < 0x8000)

typedef struct WrtcStunAtrib
{
    uint16_t type;
    uint16_t n;
    uint32_t pos;      /* inicio do VALOR dentro da mensagem */
} WrtcStunAtrib;

typedef struct WrtcStunMsg
{
    uint16_t       metodo;
    uint8_t        cls;
    uint8_t        tid[12];
    const uint8_t* bytes;          /* aponta para o buffer de quem chamou */
    size_t         n;
    int            n_atrib;
    WrtcStunAtrib  atrib[WRTC_STUN_MAX_ATRIB];
    int            pos_integrity; /* inicio do atributo MESSAGE-INTEGRITY (cabecalho), ou -1 */
    int            has_fingerprint; /* presente e conferida */
} WrtcStunMsg;

uint16_t wrtc_stun_type(uint16_t metodo, uint8_t cls);
void     wrtc_stun_type_of(uint16_t type, uint16_t* metodo, uint8_t* cls);

/* Conferencia rapida para separar STUN de DTLS/RTP no mesmo socket (RFC 7983). */
int      wrtc_stun_looks_like(const void* data, size_t n);

int      wrtc_stun_read(WrtcStunMsg* m, const void* data, size_t n);
const uint8_t* wrtc_stun_value(const WrtcStunMsg* m, uint16_t type, uint16_t* n);
int      wrtc_stun_has(const WrtcStunMsg* m, uint16_t type);
int      wrtc_stun_u32(const WrtcStunMsg* m, uint16_t type, uint32_t* v);
int      wrtc_stun_u64(const WrtcStunMsg* m, uint16_t type, uint64_t* v);
int      wrtc_stun_text(const WrtcStunMsg* m, uint16_t type, char* buf, size_t cap);
/* MAPPED-ADDRESS (claro) ou XOR-*-ADDRESS (desfaz o XOR). */
int      wrtc_stun_address(const WrtcStunMsg* m, uint16_t type, WrtcAddress* e);
int      wrtc_stun_error(const WrtcStunMsg* m, int* code, char* reason, size_t cap);
/* WRTC_OK confere; WRTC_ERROR_CRYPTO nao confere; WRTC_ERROR se nao ha MESSAGE-INTEGRITY. */
int      wrtc_stun_check_integrity(const WrtcStunMsg* m, const void* key, size_t n_key);
/* Atributos obrigatorios que nao estao em 'conhecidos'. Devolve quantos (ate max em 'saida'). */
int      wrtc_stun_unknown(const WrtcStunMsg* m, const uint16_t* known, int n_known, uint16_t* output, int max);

typedef struct WrtcStunWriter
{
    WrtcWriter e;
    uint8_t      tid[12];
} WrtcStunWriter;

void wrtc_stun_new_tid(uint8_t tid[12]);
void wrtc_stun_begin(WrtcStunWriter* w, void* buf, size_t cap, uint16_t metodo, uint8_t cls, const uint8_t tid[12]);
void wrtc_stun_put(WrtcStunWriter* w, uint16_t type, const void* value, size_t n);
void wrtc_stun_put_empty(WrtcStunWriter* w, uint16_t type);
void wrtc_stun_put_u32(WrtcStunWriter* w, uint16_t type, uint32_t v);
void wrtc_stun_put_u64(WrtcStunWriter* w, uint16_t type, uint64_t v);
void wrtc_stun_put_text(WrtcStunWriter* w, uint16_t type, const char* s);
void wrtc_stun_put_address(WrtcStunWriter* w, uint16_t type, const WrtcAddress* e);
void wrtc_stun_put_error(WrtcStunWriter* w, int code, const char* reason);
/* Fecha: chave != NULL acrescenta MESSAGE-INTEGRITY; fingerprint != 0 acrescenta FINGERPRINT.
 * Devolve o tamanho total ou erro. */
int  wrtc_stun_close(WrtcStunWriter* w, const void* key, size_t n_key, int fingerprint);

/* Chave de longo prazo: MD5(usuario ":" realm ":" senha) (senha ja em SASLprep). */
int  wrtc_stun_long_term_key(const char* user, const char* realm, const char* password, uint8_t key[16]);

/* Transacao de pedido com retransmissao (RFC 8489 6.2.1). Sem resposta, o pedido sai em
 * 0, RTO, 3 RTO, 7 RTO... ate max_envios (Rc, normalmente 7) e falha 16 RTO depois do ultimo. */
typedef struct WrtcStunTransaction
{
    uint8_t  tid[12];
    int      sent;
    int      max_sends;
    uint32_t rto_ms;
    uint32_t interval_ms;
    uint64_t next_us;
    int      finished;          /* 1 respondida/cancelada, -1 esgotou */
} WrtcStunTransaction;

#define WRTC_STUN_DO_SEND    1
#define WRTC_STUN_DO_WAIT   0
#define WRTC_STUN_EXHAUSTED  (-1)

void     wrtc_stun_transaction_init(WrtcStunTransaction* t, uint64_t now_us, uint32_t rto_ms, int max_sends);
int      wrtc_stun_transaction_step(WrtcStunTransaction* t, uint64_t now_us);
uint64_t wrtc_stun_transaction_deadline(const WrtcStunTransaction* t);
void     wrtc_stun_transaction_end(WrtcStunTransaction* t);

#ifdef __cplusplus
}
#endif

#endif
