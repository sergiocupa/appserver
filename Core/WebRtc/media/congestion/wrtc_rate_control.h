//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): controle de congestionamento do que nos enviamos (uma conexao).
//
//  Cada pacote que sai para a rede (depois do ritmo) ganha o SEQ de transporte na extensao
//  transport-cc (o envio deixa o espaco) e fica no historico com a hora e o tamanho. O feedback
//  TWCC do outro lado diz quando cada um chegou; dai saem duas estimativas, como no GoogCC do
//  libwebrtc (em versao enxuta):
//
//    Atraso:  os pacotes viram grupos de rajada (5 ms de envio); entre grupos, a variacao do
//             atraso = (chegada - chegada anterior) - (envio - envio anterior). A soma suavizada
//             dessa variacao entra numa reta (ultimos 20 grupos); a inclinacao, vezes um ganho,
//             vai ao detector com limiar adaptativo (6 a 600 ms): acima = fila crescendo
//             (sobrecarga), abaixo do negativo = fila esvaziando. So a variacao entra: o atraso
//             absoluto (RTT de 300 ms de satelite ou LTE) nao derruba a taxa (defeito QOS-01 da
//             auditoria). Taxa: sobrecarga cai para 85% do que o outro lado de fato recebeu, no
//             maximo uma queda por RTT; fila esvaziando segura; normal sobe 8% por segundo, ou
//             devagar (um pacote por RTT) perto da capacidade ja vista. Nunca passa de 1,5 vez o
//             recebido + 10 kbps (sem trafego, nao ha o que confirmar).
//    Perda:   medida em janelas de pelo menos 1 s e 20 pacotes; pacote informado perdido que um
//             feedback seguinte da como recebido so estava atrasado e sai da conta. Perda > 10%
//             corta a taxa por (1 - perda/2), no maximo uma vez a cada 300 ms + RTT; perda < 2%
//             libera subir 8% por segundo.
//    Apagao (opcional, ignora_apagao_ms; a sessao direta liga, 6.8): perdidos seguidos que cobrem
//             ao menos esse tempo de envio, sem nenhum recebido no meio (e 10 ou mais), sao o enlace
//             caido (tunel, troca de celula), nao congestionamento: saem da conta da perda. Sem
//             isso, a queda de 1 s no radio dava 100% de perda na janela e a taxa caia a metade, e
//             subia de volta a 8% por segundo. A sequencia que ainda nao terminou fica fora da
//             janela ate terminar (se nao for apagao, entra na seguinte).
//    Sondagem (opcional: so para quem chama wrtc_control_probe; a sessao direta, 6.8): depois de
//             uma queda grande (a taxa abaixo de 2/3 da maior dos ultimos 5 s), a taxa so voltaria
//             a 8% por segundo, ou um pacote por RTT perto da capacidade ja vista (depois de 15 s a
//             300 kbit/s, 17 s ou mais para voltar a 80% de 3 Mbit/s). Entao, 1 s depois da queda,
//             e de novo com espera dobrando ate 4 s, por no maximo 60 s: quem chama manda uma
//             sonda, uns poucos pacotes de uma vez (wrtc_control_send_probe), e o espaco entre
//             as chegadas deles no feedback da a capacidade do caminho. Se o caminho voltou (0,9
//             dela chega a metade da taxa de antes da queda, e passa de 1,2 vez a taxa de agora), a
//             taxa sobe para 0,9 dela, no maximo 85% da de antes da queda, e a capacidade ja vista
//             e esquecida; a capacidade parcial (ainda o gargalo) nao muda nada. Os pacotes da sonda ficam fora do atraso, da perda e do
//             recebido. Se a taxa cai de novo ate 10 s depois de uma sonda que subiu (a sonda pode
//             ter visto mais do que havia, num caminho dividido), espera 5 s para sondar de novo,
//             e o dobro a cada vez seguida, ate 60 s.
//    REMB:    teto, se o outro lado mandar; sem TWCC, e a propria estimativa.
//
//  A taxa final (alvo) vai para o ritmo (x 2,5) e para quem codifica.

#ifndef WRTC_CONTROL_H
#define WRTC_CONTROL_H

#include "base/wrtc_base.h"
#include "rtp/wrtc_rtcp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrtcControlConfig
{
    uint8_t  ext_twcc;                    /* id da extensao transport-cc nos pacotes que saem */
    uint32_t rate_initial;                /* bps; 0 = 1 Mbps */
    uint32_t rate_min;                    /* 0 = 50 kbps */
    uint32_t rate_max;                    /* 0 = 10 Mbps */
    uint32_t ignore_blackout_ms;            /* 0 = conta toda perda (como o libwebrtc) */
} WrtcControlConfig;

typedef enum WrtcSignal { WRTC_SIGNAL_NORMAL = 0, WRTC_SIGNAL_OVERLOAD = 1, WRTC_SIGNAL_DRAINING = 2 } WrtcSignal;

typedef struct WrtcControlCounters
{
    long long sent, no_extension, feedbacks, reported_count, lost_count, late_count, unknown,
              overloads, drops_delay, drops_loss, mal_formed, blackouts, lost_blackout,
              drops_large, probes, probes_rose, probes_without_result;
    uint32_t  last_probe_bps;           /* capacidade vista pela ultima sonda */
} WrtcControlCounters;

typedef struct WrtcControl WrtcControl;

WrtcControl* wrtc_control_create(const WrtcControlConfig* c);
void          wrtc_control_destroy(WrtcControl* c);
/* Pacote saindo agora: grava o SEQ de transporte na extensao e guarda envio e tamanho.
 * Devolve o SEQ (0..65535), WRTC_ERROR_SUPPORT se o pacote nao tem a extensao, ou erro. */
int           wrtc_control_send(WrtcControl* c, uint8_t* packet, size_t n, uint64_t now_us);
/* Sondagem: se uma sonda deve sair agora, devolve a taxa que ela quer confirmar (bps) e a abre;
 * quem chama manda logo, de uma vez, os pacotes dela por wrtc_control_send_probe (3 a 10,
 * do tamanho dos de midia). 0 = nada agora. */
uint32_t      wrtc_control_probe(WrtcControl* c, uint64_t now_us);
/* Como wrtc_control_send, para um pacote da sonda aberta. */
int           wrtc_control_send_probe(WrtcControl* c, uint8_t* packet, size_t n, uint64_t now_us);
/* Feedback TWCC recebido (RTPFB FMT 15). */
int           wrtc_control_twcc(WrtcControl* c, const WrtcRtcpPacket* p, uint64_t now_us);
void          wrtc_control_remb(WrtcControl* c, uint64_t bps, uint64_t now_us);
/* Perda do RR (fracao x/256), para quando nao ha TWCC. */
void          wrtc_control_rr(WrtcControl* c, uint8_t fraction, uint64_t now_us);
void          wrtc_control_rtt(WrtcControl* c, uint32_t rtt_us);

uint32_t      wrtc_control_rate(const WrtcControl* c);          /* alvo, bps */
uint32_t      wrtc_control_received(const WrtcControl* c);      /* o que o outro lado recebeu (ultimos 500 ms), bps */
WrtcSignal     wrtc_control_signal(const WrtcControl* c);
double        wrtc_control_threshold(const WrtcControl* c);         /* limiar do detector, ms */
const WrtcControlCounters* wrtc_control_counters(const WrtcControl* c);

#ifdef __cplusplus
}
#endif

#endif
