// Grupo Protecao (etapa 6.3): os quatro modos de protecao da sessao direta.
CASE(Protection, AuthenticatedNullWithHmac,     test_protection_authenticated_null_with_hmac)
CASE(Protection, VerifiedCrc32c,           test_protection_checked_crc32c)
CASE(Protection, FourModesRoundTrip,       test_protection_four_modes_there_e_return)
CASE(Protection, CorruptedDoesNotPass,         test_protection_corrupted_not_passes)
CASE(Protection, CostPerMode,               test_protection_cost_per_mode)
