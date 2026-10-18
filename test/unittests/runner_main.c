//  Executor dos testes em C, para o Linux (e para rodar na linha de comando no Windows).
//
//  Os MESMOS arquivos .c dos testes rodam nas duas plataformas. O que muda e so quem os
//  chama: no Windows, o registro.cpp entrega os casos ao Gerenciador de Testes do Visual
//  Studio; aqui, este executor os roda direto. Nenhuma logica de teste vive nos dois lugares.
//
//  Uso:
//    unittests            -> roda todos
//    unittests <nome>     -> roda so aquele caso (e assim que o CTest registra um por um)
//    unittests --lista    -> imprime os nomes

#include "testes.h"
#include <stdio.h>
#include <string.h>

// Codigo de saida de caso pulado: o CTest o reconhece por SKIP_RETURN_CODE (CMakeLists).
#define RUNNER_PULADO 77

typedef struct { const char* nome; void (*fn)(TestResult*); } Caso;

static const Caso CASOS[] = {
    { "Sessao.InicioExigeEstadoPersistido", teste_sessao_inicio_exige_estado_persistido },
    { "Sessao.FimAtomicoEFalhaSemResultadoParcial", teste_sessao_fim_atomico_e_falha_sem_resultado_parcial },
    { "Sessao.JournalRecuperaSemInventarSucesso", teste_sessao_journal_recupera_sem_inventar_sucesso },
    { "Sessao.CloneFalhaNaoPublicaSessaoIncompleta", teste_sessao_clone_falha_nao_publica_sessao_incompleta },
    { "Sessao.AdocaoFalhaPreservaAmbosOsVideos", teste_sessao_adocao_falha_preserva_ambos_os_videos },
    { "Sessao.TrocaFinalFalhaRecuperaJournal", teste_sessao_troca_final_falha_recupera_journal },
    { "Orquestracao.FalhaMetadadosFinaisNaoEnviaDone", teste_orq_falha_metadados_finais_nao_envia_done },
    { "ParserHttp.HeadersSemDistinguirCaixa", teste_parser_headers_sem_distinguir_caixa },
    { "ParserHttp.QueryComBarra", teste_parser_query_com_barra },
    { "ParserHttp.ContentLengthEstrito", teste_parser_content_length_estrito },
    { "ParserHttp.ContentLengthDuplicado", teste_parser_content_length_duplicado },
    { "ParserHttp.RecusaTransferEncoding", teste_parser_recusa_transfer_encoding },
    { "ParserHttp.LinhaInicialEHeadersInvalidos", teste_parser_linha_inicial_e_headers_invalidos },
    { "HttpRegressoes.HeadersMinusculosEQuery", teste_http_headers_minusculos_e_query },
    { "HttpRegressoes.RecusaFramingSemHandler", teste_http_recusa_framing_sem_handler },
    { "HttpRegressoes.ErroDeParserRespeitaPipeline", teste_http_erro_de_parser_respeita_pipeline },
    { "HttpRegressoes.HeadEOptionsSemHandler", teste_http_head_e_options_sem_handler },
    { "HttpRegressoes.MetodoEVersaoRecusados", teste_http_metodo_e_versao_recusados },
    { "Lifecycle.DestroyEReinicio", teste_lifecycle_destroy_e_reinicio },
    { "InstanciaUnica.ProcessoTemUmaSoInstancia",          teste_instancia_unica },
    { "InstanciaUnica.InstanciaVemDaCompartilhada",        teste_instancia_vem_da_compartilhada },
    { "PoolDeMemoria.ContabilizaAlocacaoELiberacao",       teste_memoria_contabiliza_alocacao },
    { "PoolDeMemoria.EscreveELeBlocoGrande",               teste_memoria_escreve_e_le },
    { "ServidorRede.PollAcordar",                          teste_poll_acordar },
    { "ServidorRede.PollLeituraEDesarme",                  teste_poll_leitura_e_desarme },
    { "ServidorRede.PollEscritaEVarios",                   teste_poll_escrita_e_varios },
    { "ParserHttp.PedacosDeUmByte", teste_parser_pedacos_de_um_byte },
    { "ParserHttp.PipeliningEmOrdem", teste_parser_pipelining_em_ordem },
    { "ParserHttp.CorpoGrandeEmMemoria", teste_parser_corpo_grande_em_memoria },
    { "ParserHttp.CorpoGrandeVaiParaDisco", teste_parser_corpo_grande_vai_para_disco },
    { "ParserHttp.CorpoSalvarMoveOArquivo", teste_parser_corpo_salvar_move_o_arquivo },
    { "ParserHttp.LimitesEErros", teste_parser_limites_e_erros },
    { "ParserHttp.DestruirNoMeioApagaTemporario", teste_parser_destruir_no_meio_apaga_temporario },
    { "Reator.EcoEmOrdem", teste_reator_eco_em_ordem },
    { "Reator.ConexoesSemThread", teste_reator_conexoes_sem_thread },
    { "Reator.PausaERetoma", teste_reator_pausa_e_retoma },
    { "Reator.ClienteQueNaoLeCai", teste_reator_cliente_que_nao_le_cai },
    { "Reator.FechaOcioso", teste_reator_fecha_ocioso },
    { "Reator.SincronoComUmCliente", teste_reator_sincrono_com_um_cliente },
    { "Reator.ParaleloSobDisputa", teste_reator_paralelo_sob_disputa },
    { "Reator.DisputaLeveFicaNoReator", teste_reator_disputa_leve_fica_no_reator },
    { "Reator.MuitosClientesUsamOPool", teste_reator_muitos_clientes_usam_o_pool },
    { "Reator.PistaSobDemandaEReuso", teste_pista_sob_demanda_e_reuso },
    { "Reator.ParadoNaoAcorda", teste_reator_parado_nao_acorda },
    { "Reator.EnviaArquivo", teste_reator_envia_arquivo },
    { "Reator.EnviaArquivoClienteParado", teste_reator_envia_arquivo_cliente_parado },
    { "Reator.ArquivosSimultaneos", teste_reator_arquivos_simultaneos },
    { "WebSocketETopicos.QuadrosPartidosEJuntos", teste_ws_quadros_partidos_e_juntos },
    { "WebSocketETopicos.FragmentadaPingEClose", teste_ws_fragmentada_ping_e_close },
    { "WebSocketETopicos.TopicoRetidoEAoVivo", teste_topico_retido_e_ao_vivo },
    { "WebSocketETopicos.TopicoAssinantesSemThread", teste_topico_assinantes_sem_thread },
    { "WebSocketETopicos.RotaLentaAprendida", teste_rota_lenta_aprendida },
    { "WebSocketETopicos.PerfilEconomiaEJobs", teste_perfil_economia_e_jobs },
    { "WebSocketETopicos.SsePoucosAssinantesSemPista", teste_sse_poucos_assinantes_sem_pista },
    { "WebSocketETopicos.SsePistasOrdemETodos", teste_sse_pistas_ordem_e_todos },
    { "WebSocketETopicos.SsePistasAssinantesSaem", teste_sse_pistas_assinantes_saem },
    { "WebSocketETopicos.SsePistasDoisPublicadores", teste_sse_pistas_dois_publicadores },
    { "ArquivosEstaticos.RangeArquivoEstatico", teste_estatico_range },
    { "ArquivosEstaticos.CondicionalArquivoEstatico", teste_estatico_condicional },
    { "Arquitetura.FronteirasEntreCamadas", teste_fronteiras_entre_camadas },
    { "Arquitetura.CamadasDeMidia", teste_camadas_de_midia },
    { "PoolDeTarefas.ExecutaTodasAsTarefas",               teste_pool_executa_tarefas },
    { "Pipeline.WebmRoundtripVp9",                         teste_webm_roundtrip_vp9 },
    { "Pipeline.WebmRoundtripAv1",                         teste_webm_roundtrip_av1 },
    { "Pipeline.GatewayDashVp9",                           teste_gateway_dash_vp9 },
    { "Pipeline.GatewayHlsH264",                           teste_gateway_hls_h264 },
    { "Pipeline.GatewayMemoriaNaoCresce",                  teste_gateway_memoria_nao_cresce },
    { "Video.TemposArquivoComum",                          teste_video_tempos_arquivo_comum },
    { "Video.TemposArquivoCortado",                        teste_video_tempos_arquivo_cortado },
    { "Video.TemposAudioAtrasado",                         teste_video_tempos_audio_atrasado },
    { "Video.CopiaMp4ComQuadrosB",                         teste_video_copia_mp4_com_quadros_b },
    { "Video.CopiaHlsComecaEmZero",                        teste_video_copia_hls_comeca_em_zero },
    { "Video.HlsCortadoRecodifica",                        teste_video_hls_cortado_recodifica },
    { "Video.HlsAudioAtrasadoGanhaSilencio",               teste_video_hls_audio_atrasado_ganha_silencio },
    { "Video.DashAudioAtrasadoE2997",                      teste_video_dash_audio_atrasado_e_2997 },
    { "Video.Manifestos2997",                              teste_video_manifestos_2997 },
    { "Video.HlsH265InitECodec",                           teste_video_hls_h265_init_e_codec },
    { "Video.CodecH264PorResolucao",                       teste_video_codec_h264_por_resolucao },
    { "Video.SessaoGuardaFormatos",                        teste_video_sessao_guarda_formatos },
    { "Video.HlsUltimoSegmentoNaoFicaMinusculo",           teste_video_hls_ultimo_segmento_nao_fica_minusculo },
    { "Video.HlsCortadoCopiaMandaComecarDepois",           teste_video_hls_cortado_copia_manda_comecar_depois },
    { "Video.HlsCortadoSoPrimeiroGrupo",                   teste_video_hls_cortado_so_primeiro_grupo },
    { "Video.HlsTargetCobreSegmentoLongo",                 teste_video_hls_target_cobre_segmento_longo },
    { "Video.DashVp9UltimoSegmentoNaoFicaMinusculo",       teste_video_dash_vp9_ultimo_segmento_nao_fica_minusculo },
    { "Video.HlsCortadoSoPrimeiroGrupoH265",               teste_video_hls_cortado_so_primeiro_grupo_h265 },
    { "Video.DecodeH265ComQuadrosB",                       teste_video_decode_h265_com_quadros_b },
    { "Video.DashAv1SegmentosSeguemOAlvo",                 teste_video_dash_av1_segmentos_seguem_o_alvo },
    { "Video.PadraoUsaFormatoAceitoPorTodos",              teste_video_padrao_usa_formato_aceito_por_todos },
    { "Video.CortadoLinhaDoTempoToda",                     teste_video_cortado_linha_do_tempo_toda },
    { "Video.HlsH265SegmentosSeguemOAlvo",                 teste_video_hls_h265_segmentos_seguem_o_alvo },
    { "Video.HlsCortadoH265QuadrosBEmendaInteira",         teste_video_hls_cortado_h265_quadros_b_emenda_inteira },
    { "Orquestracao.EscadaCabeNaFonte", teste_orq_escada_cabe_na_fonte },
    { "Orquestracao.PlanoDaFonte", teste_orq_plano_da_fonte },
    { "Orquestracao.HlsRegistraResultadoNaSessao", teste_orq_hls_registra_resultado_na_sessao },
    { "Orquestracao.CancelamentoNaoPublica", teste_orq_cancelamento_nao_publica },
    { "Orquestracao.UmPorSessaoEFonteAusente", teste_orq_um_por_sessao_e_fonte_ausente },
    { "Orquestracao.ArquivoUnico", teste_orq_arquivo_unico },
    { "Orquestracao.PastaProntaParaFonteNova", teste_orq_pasta_pronta_para_fonte_nova },
    { "Hardware.EncoderPorHardwareH264",                  teste_encoder_hardware_h264 },
    { "Hardware.DecodificaOQueOEncoderProduziu",          teste_decode_do_que_o_encoder_produziu },
    { "Codecs.IdaEVoltaH264",                                    teste_ida_e_volta_h264 },
    { "Codecs.IdaEVoltaH265",                                    teste_ida_e_volta_h265 },
    { "Codecs.IdaEVoltaVp9",                                     teste_ida_e_volta_vp9 },
    { "Codecs.IdaEVoltaAv1",                                     teste_ida_e_volta_av1 },
    { "Codecs.EncodeOpus",                                       teste_encode_opus },
    { "GatewayMatriz.AlternaCodec",                              teste_gateway_alterna_codec },
    { "GatewayMatriz.AlternaResolucaoEFps",                      teste_gateway_alterna_resolucao_e_fps },
    { "GatewayMatriz.AlternaEntrada",                            teste_gateway_alterna_entrada },
    { "Plugins.Carregado",                                       teste_plugin_e_carregado },
    { "Plugins.UsaOPoolDoHost",                                  teste_plugin_usa_o_pool_do_host },
    { "Plugins.NaoSaiEmUso",                                     teste_plugin_nao_sai_em_uso },
    { "Plugins.DescarregaEVolta",                                teste_plugin_descarrega_e_volta },
    { "Plugins.AacVemDoRegistro",        teste_plugin_aac_vem_do_registro },
    { "Bench.H264Threads",                              teste_bench_h264_threads },
    { "Bench.TodosCodecs",                             teste_bench_todos_codecs },
    { "Bench.Varredura",                               teste_bench_varredura },
    { "InstanciaEntreModulos.ModuloCompartilhadoUsaMesmoPool",  teste_modulo_compartilhado_mesmo_pool },
    { "InstanciaEntreModulos.ModuloCompartilhadoMesmasThreads", teste_modulo_compartilhado_mesmo_registro_de_threads },
    { "InstanciaEntreModulos.ModuloUsaMesmoPoolDeTarefas",      teste_modulo_usa_mesmo_pool_de_tarefas },
    { "InstanciaEntreModulos.DuplicataEDenunciada",             teste_duplicata_e_denunciada },
    { "InstanciaEntreModulos.CicloCarregaDescarrega",           teste_ciclo_carrega_descarrega },
    { "Mp4Ruim.Truncado", teste_mp4ruim_truncado },
    { "Mp4Ruim.Corrompido", teste_mp4ruim_corrompido },
    { "Mp4Ruim.LeituraQueFalhaViraErro", teste_mp4ruim_leitura_que_falha_vira_erro },
    { "Memoria.DashVp9NaoGuardaAFonteInteira", teste_memoria_dash_vp9_nao_guarda_a_fonte_inteira },
    { "Gravacao.DiscoCheioNaoPublica", teste_gravacao_disco_cheio_nao_publica },
    { "Gravacao.LimiteRealDeArquivo", teste_gravacao_limite_real_de_arquivo },
    { "Saida.PistaSemEncoderNaoPublica", teste_saida_pista_sem_encoder_nao_publica },
    { "SseJson.TextoComAspasEControles", teste_sse_json_texto_com_aspas_e_controles },
    { "SseJson.TextoLongoNaoDerruba", teste_sse_json_texto_longo_nao_derruba },
    { "Orquestracao.ApagarEsperaOJob", teste_orq_apagar_espera_o_job },
    { "Sessao.EdicoesSimultaneasNaoPerdemCampo", teste_sessao_edicoes_simultaneas_nao_perdem_campo },
    { "Sessao.LeituraDuranteGravacaoVeArquivoInteiro", teste_sessao_leitura_durante_gravacao_ve_arquivo_inteiro },
    { "Sessao.InterrompidaNaQuedaVoltaComoErro", teste_sessao_interrompida_na_queda_volta_como_erro },
    { "Orquestracao.EncerrarCancelaEEsperaOsJobs", teste_orq_encerrar_cancela_e_espera_os_jobs },
    { "Saida.LarguraDeBandaCobreOPico", teste_saida_largura_de_banda_cobre_o_pico },
    { "Saida.LarguraDeBandaDashCobreOPico", teste_saida_largura_de_banda_dash_cobre_o_pico },
    { "Grande.Mp4AcimaDe4GB", teste_grande_mp4_acima_de_4gb },
    { "Escada.PeloBitrateDaFonte", teste_escada_pelo_bitrate_da_fonte },
    { "Escada.ResolucoesPadraoEOriginal", teste_escada_resolucoes_padrao_e_original },
    { "Escada.Fonte4K", teste_escada_fonte_4k },
    { "Escada.FatorPorCodec", teste_escada_fator_por_codec },
    { "Escada.VideoEmPe", teste_escada_video_em_pe },
    { "Memoria.DashVp9Acima1080pNaoGuardaSegmentos", teste_memoria_dash_vp9_acima_1080p_nao_guarda_segmentos },
    { "Aac.IdaEVoltaLc", teste_aac_ida_e_volta_lc },
    { "Aac.IdaEVoltaHe", teste_aac_ida_e_volta_he },
    { "Audio.DuasFaixasNaEscadaHls", teste_audio_duas_faixas_na_escada_hls },
    { "Audio.EmSincroniaComOVideo", teste_audio_em_sincronia_com_o_video },
    { "Audio.CopiaQuandoCabe", teste_audio_copia_quando_cabe },
    { "Audio.DuasFaixasNoDash", teste_audio_duas_faixas_no_dash },
    { "Audio.FonteComOutroAudioAvisa", teste_audio_fonte_com_outro_audio_avisa },
};
#define TOTAL (int)(sizeof(CASOS) / sizeof(CASOS[0]))

static int roda(const Caso* c)
{
    TestResult r;
    memset(&r, 0, sizeof(r));
    c->fn(&r);
    // Pulado NAO e "ok": nada foi verificado, e o motivo tem de aparecer.
    printf("%-52s %s\n", c->nome, !r.ok ? "FALHOU" : r.skipped ? "pulado" : "ok");
    if (!r.ok || r.skipped) printf("    %s\n", r.msg);
    return !r.ok ? 1 : r.skipped ? RUNNER_PULADO : 0;
}

int main(int argc, char** argv)
{
    int i, falhas = 0;

    if (argc > 1 && strcmp(argv[1], "--lista") == 0)
    {
        for (i = 0; i < TOTAL; i++) printf("%s\n", CASOS[i].nome);
        return 0;
    }

    if (argc > 1)
    {
        for (i = 0; i < TOTAL; i++)
            if (strcmp(CASOS[i].nome, argv[1]) == 0) return roda(&CASOS[i]);
        printf("caso desconhecido: %s\n", argv[1]);
        return 2;
    }

    int pulados = 0;
    for (i = 0; i < TOTAL; i++)
    {
        int rc = roda(&CASOS[i]);
        if (rc == RUNNER_PULADO) pulados++; else falhas += rc;
    }
    printf("\n%d de %d aprovados, %d pulados, %d falhas\n", TOTAL - falhas - pulados, TOTAL, pulados, falhas);
    return falhas ? 1 : 0;
}
