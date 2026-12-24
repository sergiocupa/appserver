//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 1 (cripto): estruturas internas da camada, compartilhadas entre os .c de
//  crypto/ (certificado usado pelo DTLS). So arquivos de crypto/ incluem este cabecalho.

#ifndef WRTC_CRYPTO_INTERNAL_H
#define WRTC_CRYPTO_INTERNAL_H

#include "crypto/wrtc_crypto.h"
#include <openssl/evp.h>
#include <openssl/x509.h>

struct WrtcCertificate
{
    X509*     x509;
    EVP_PKEY* key;
    uint8_t*  der;          /* pool do xplatbase */
    size_t    n_der;
    char      fingerprint[WRTC_FINGERPRINT_TEXT];
};

#endif
