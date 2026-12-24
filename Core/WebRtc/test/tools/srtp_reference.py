#!/usr/bin/env python3
#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  uso (WSL, precisa de python3-cryptography): python3 -I srtp_reference.py
# Referencia independente de SRTP/SRTCP (RFC 3711 e RFC 7714) para gerar e conferir vetores.
# Primeiro confere contra os vetores oficiais (RFC 3711 B.2/B.3, RFC 7714 16.1.1 e 17.1);
# so depois gera os vetores que os RFCs nao trazem (pacote AES-CM-HMAC-SHA1-80 completo, SRTCP
# AES-CM, derivacao com sal de 12 bytes do GCM).
import hmac, hashlib, struct
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.ciphers.aead import AESGCM

H = bytes.fromhex
def ctr(k, iv, data):
    e = Cipher(algorithms.AES(k), modes.CTR(iv)).encryptor()
    return e.update(data) + e.finalize()

def kdf(mk, ms, label, n):
    x = bytearray(ms + b'\x00' * (14 - len(ms)))   # sal de 12 (GCM) alinhado a esquerda, completado com zeros
    x[7] ^= label
    return ctr(mk, bytes(x) + b'\x00\x00', b'\x00' * n)

def rtp_hdr(p):
    cc = p[0] & 0x0F
    n = 12 + 4 * cc
    if p[0] & 0x10:
        ext = struct.unpack('>H', p[n + 2:n + 4])[0]
        n += 4 + 4 * ext
    return n

def iv_cm(ks, ssrc, index_):
    v = int.from_bytes(ks, 'big') << 16
    v ^= ssrc << 64
    v ^= index_ << 16
    return v.to_bytes(16, 'big')

def srtp_cm(ke, ks, ka, roc, p):
    n = rtp_hdr(p)
    seq = struct.unpack('>H', p[2:4])[0]
    ssrc = struct.unpack('>I', p[8:12])[0]
    c = p[:n] + ctr(ke, iv_cm(ks, ssrc, (roc << 16) | seq), p[n:])
    return c + hmac.new(ka, c + struct.pack('>I', roc), hashlib.sha1).digest()[:10]

def srtcp_cm(ke, ks, ka, index_, p):
    ssrc = struct.unpack('>I', p[4:8])[0]
    c = p[:8] + ctr(ke, iv_cm(ks, ssrc, index_), p[8:]) + struct.pack('>I', 0x80000000 | index_)
    return c + hmac.new(ka, c, hashlib.sha1).digest()[:10]

def srtp_gcm(ke, ks, roc, p):
    n = rtp_hdr(p)
    iv = bytes(a ^ b for a, b in zip(b'\x00\x00' + p[8:12] + struct.pack('>I', roc) + p[2:4], ks))
    return p[:n] + AESGCM(ke).encrypt(iv, p[n:], p[:n])

def srtcp_gcm(ke, ks, index_, p):
    iv = bytes(a ^ b for a, b in zip(b'\x00\x00' + p[4:8] + b'\x00\x00' + struct.pack('>I', index_), ks))
    e = struct.pack('>I', 0x80000000 | index_)
    return p[:8] + AESGCM(ke).encrypt(iv, p[8:], p[:8] + e) + e

ok = True
def check(name, got, expected_value):
    global ok
    good = got == expected_value
    ok = ok and good
    print(('ok    ' if good else 'FAIL  ') + name)

# RFC 3711 B.2: keystream do AES-CM
k = H('2B7E151628AED2A6ABF7158809CF4F3C')
ks = ctr(k, H('F0F1F2F3F4F5F6F7F8F9FAFBFCFD0000'), b'\x00' * 48)
check('RFC 3711 B.2 tres primeiros blocos', ks, H('E03EAD0935C95E80E166B16DD92B4EB4D23513162B02D0F72A43A2FE4A5F97AB41E95B3BB0A2E8DD477901E4FCA894C0'))
end = ctr(k, H('F0F1F2F3F4F5F6F7F8F9FAFBFCFDFEFF'), b'\x00' * 48)
check('RFC 3711 B.2 blocks FEFF..FF01', end, H('EC8CDF7398607CB0F2D21675EA9EA1E4362B7C3C6773516318A077D7FC5073AE6A2CC3787889374FBEB4C81B17BA6C44'))

# RFC 3711 B.3: derivacao de chaves
mk, ms = H('E1F97A0D3E018BE0D64FA32C06DE4139'), H('0EC675AD498AFEEBB6960B3AABE6')
check('RFC 3711 B.3 cipher key', kdf(mk, ms, 0, 16), H('C61E7A93744F39EE10734AFE3FF7A087'))
check('RFC 3711 B.3 cipher salt', kdf(mk, ms, 2, 14), H('30CBBC08863D8C85D49DB34A9AE1'))
check('RFC 3711 B.3 auth key (94 bytes)', kdf(mk, ms, 1, 94), H(
    'CEBE321F6FF7716B6FD4AB49AF256A156D38BAA48F0A0ACF3C34E2359E6CDBCE'
    'E049646C43D9327AD175578EF72270986371C10C9A369AC2F94A8C5FBCDDDC25'
    '6D6E919A48B610EF17C2041E474035766B68642C59BBFC2F34DB60DBDFB2'))

# RFC 7714 16.1.1 e 17.1 (chaves de sessao dadas)
gk, gs = H('000102030405060708090a0b0c0d0e0f'), H('517569642070726f2071756f')
rtp = H('8040f17b8041f8d35501a0b247616c6c696120657374206f6d6e697320646976'
        '69736120696e20706172746573207472' '6573')
check('RFC 7714 16.1.1 SRTP GCM', srtp_gcm(gk, gs, 0, rtp), H(
    '8040f17b8041f8d35501a0b2f24de3a3fb34de6cacba861c9d7e4bcabe633bd5'
    '0d294e6f42a5f47a51c7d19b36de3adf8833899d7f27beb16a9152cf765ee439' '0cce'))
rtcp = H('81c8000d4d6172734e5450314e54503252545020' '0000042a0000e9304c756e61'
         'deadbeefdeadbeefdeadbeefdeadbeefdeadbeef')
check('RFC 7714 17.1 SRTCP GCM', srtcp_gcm(gk, gs, 0x5d4, rtcp), H(
    '81c8000d4d61727363e94885dcdab67ca727d7662f6b7e997ff5c0f76c06f32d'
    'c676a5f1730d6fda4ce09b4686303ded0bb9275bc84aa45896cf4d2fc5abf872' '45d9eade800005d4'))

if not ok:
    raise SystemExit('the reference does not match the official vectors: generate nothing')

print('\n-- vectors generated (the reference matched all the official ones) --')
# AES-CM-HMAC-SHA1-80, a partir da chave mestra do RFC 3711 B.3
ke, ksal, ka = kdf(mk, ms, 0, 16), kdf(mk, ms, 2, 14), kdf(mk, ms, 1, 20)
print('cm_rtp      ', srtp_cm(ke, ksal, ka, 0, rtp).hex())
print('cm_rtp_roc1 ', srtp_cm(ke, ksal, ka, 1, rtp).hex())
rke, rks, rka = kdf(mk, ms, 3, 16), kdf(mk, ms, 5, 14), kdf(mk, ms, 4, 20)
print('cm_rtcp     ', srtcp_cm(rke, rks, rka, 0x5d4, rtcp).hex())
# GCM a partir de chave mestra (sal de 12) -- convencao do libsrtp
gms = H('517569642070726f2071756f')
gke, gks = kdf(gk, gms, 0, 16), kdf(gk, gms, 2, 12)
print('gcm_kdf_k   ', gke.hex(), 'sal', gks.hex())
print('gcm_rtp_m   ', srtp_gcm(gke, gks, 0, rtp).hex())
grke, grks = kdf(gk, gms, 3, 16), kdf(gk, gms, 5, 12)
print('gcm_rtcp_m  ', srtcp_gcm(grke, grks, 0x5d4, rtcp).hex())
# pacote com CSRC e extensao de cabecalho (o cabecalho todo e AAD / fica em claro)
ext = H('9240f17b8041f8d35501a0b2' 'cafebabe' 'deadc0de' 'bede0002' '10aa2101' '02000000') + b'payload com csrc e extensao'
print('cm_rtp_ext  ', srtp_cm(ke, ksal, ka, 0, ext).hex())
print('gcm_rtp_ext ', srtp_gcm(gk, gs, 0, ext).hex())
