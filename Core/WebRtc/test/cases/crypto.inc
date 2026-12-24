// Grupo Cripto: camada crypto/ sobre a BoringSSL (etapa 1.2).
CASE(Crypto, HmacSha1Rfc2202,             test_crypto_hmac_sha1_rfc2202)
CASE(Crypto, Sha1AndSha256Vectors,          test_crypto_sha_vectors)
CASE(Crypto, AesCtrNistSp80038a,          test_crypto_aes_ctr_nist)
CASE(Crypto, AesGcmVectorsAndTampering,   test_crypto_aes_gcm_vectors)
CASE(Crypto, Random,                   test_crypto_random)
CASE(Crypto, CertificateAndFingerprint,       test_crypto_certificate_e_fingerprint)
CASE(Crypto, ConstantTimeEquals,        test_crypto_equal_time_constant)
