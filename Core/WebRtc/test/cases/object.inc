// Grupo Objeto (etapa 6.4): objetos sincronizados com o video pelo proprio RTP.
CASE(Object, RoundTripFrom0To64KB,            test_object_there_e_return)
CASE(Object, ManyAtTheSameInstant,        test_object_several_in_same_instant)
CASE(Object, LostChunkOnlyThatObject,  test_object_chunk_lost)
CASE(Object, CorruptedDoesNotBreak,          test_object_corrupted_not_split)
CASE(Object, PacerPriority,            test_object_priority_in_pacer)
CASE(Object, RecoveredByNack,            test_object_recovered_per_nack)
