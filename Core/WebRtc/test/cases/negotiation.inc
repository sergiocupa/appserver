// Grupo Negociacao: oferta e resposta do JSEP (etapa 3.1), sem threads nem rede.
CASE(Negotiation, OfferAndAnswerBetweenUs,      test_neg_between_nodes)
CASE(Negotiation, AnswersChromeOffer,       test_neg_offer_of_chrome)
CASE(Negotiation, ChromeReceiveOnly,               test_neg_chrome_only_receive)
CASE(Negotiation, FormatVariants,           test_neg_variants)
CASE(Negotiation, OutOfOrderUse,               test_neg_outside_of_order)
CASE(Negotiation, InCommonCodecRefuses,        test_neg_without_codec_refuses)
CASE(Negotiation, IceRestartKeepsSession,      test_neg_restart_ice)

CASE(Negotiation, RestartRefusesChangedPt, test_neg_restart_refuses_pt)
CASE(Negotiation, RestartRefusesChangedDirection, test_neg_restart_refuses_direction)
CASE(Negotiation, RestartRequiresBothCredentials, test_neg_restart_requires_both_credentials)
CASE(Negotiation, RestartKeepsIceRole, test_neg_restart_preserves_role)

CASE(Negotiation, RestartRequiresNewUfrag, test_neg_restart_ufrag_new)
CASE(Negotiation, RestartRefusesChangedFmtp, test_neg_restart_refuses_fmtp)
CASE(Negotiation, RestartRefusesChangedExtension, test_neg_restart_refuses_extension)
CASE(Negotiation, RestartRefusesRtxRemoval, test_neg_restart_refuses_rtx)

CASE(Negotiation, RestartAcceptsEquivalentFmtp, test_neg_restart_fmtp_equivalent)
CASE(Negotiation, RestartRefusesChangedAnswer, test_neg_restart_response_altered)
