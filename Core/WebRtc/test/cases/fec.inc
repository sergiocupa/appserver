// Grupo Fec (etapa 6.5): FEC de paridade do RFC 8627 com L colunas e D linhas.
CASE(Fec, Rfc8627Format,               test_fec_format_of_rfc8627)
CASE(Fec, OnePerRow,                    test_fec_one_per_line)
CASE(Fec, BurstByColumn,                test_fec_burst_per_column)
CASE(Fec, LossMatrix,                 test_fec_matriz_of_losses)
CASE(Fec, InRepairAndCorrupted,           test_fec_without_repair_e_corrupted)
CASE(Fec, ThroughReceiverWithoutNack,            test_fec_by_reception_without_nack)
CASE(Fec, RepairWithExtension,              test_fec_repair_with_extension)
