//  Registro dos testes no Gerenciador de Testes do Visual Studio.
//
//  Este e o UNICO arquivo C++ do projeto, e de proposito: ele nao tem logica de teste
//  nenhuma. Cada entrada e uma linha que chama a funcao C correspondente e reporta o
//  resultado. A logica esta nos .c, na mesma linguagem das bibliotecas testadas.
//
//  O framework (CppUnitTest) ja vem instalado com o Visual Studio e o adaptador dele e
//  embutido -- nao ha dependencia externa para baixar.

#include "CppUnitTest.h"
#include <string>

extern "C" {
#include "testes.h"
}

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
    // A mensagem de falha vem em char* do lado C; o framework espera wchar_t*.
    std::wstring largura(const char* s)
    {
        std::string texto(s ? s : "");
        return std::wstring(texto.begin(), texto.end());
    }

    void executa(void (*teste)(TestResult*))
    {
        TestResult r;
        teste(&r);
        // Pulado aparece na saida do teste: verde silencioso nao diz o que foi exercitado.
        if (r.ok && r.skipped) Logger::WriteMessage((L"PULADO: " + largura(r.msg)).c_str());
        Assert::IsTrue(r.ok != 0, largura(r.msg).c_str());
    }
}

// Uma linha por teste. O nome aqui e o que aparece no Gerenciador.
#define CASO(nome, funcao) TEST_METHOD(nome) { executa(funcao); }

namespace Suite
{
TEST_CLASS(InstanciaUnica)
{
public:
    CASO(ProcessoTemUmaSoInstancia,        teste_instancia_unica)
    CASO(InstanciaVemDaBibliotecaCompartilhada, teste_instancia_vem_da_compartilhada)
};

TEST_CLASS(PoolDeMemoria)
{
public:
    CASO(ContabilizaAlocacaoELiberacao, teste_memoria_contabiliza_alocacao)
    CASO(EscreveELeBlocoGrande,         teste_memoria_escreve_e_le)
};

TEST_CLASS(ServidorRede)
{
public:
    CASO(PollAcordar,           teste_poll_acordar)
    CASO(PollLeituraEDesarme,   teste_poll_leitura_e_desarme)
    CASO(PollEscritaEVarios,    teste_poll_escrita_e_varios)
};

TEST_CLASS(ParserHttp)
{
public:
    CASO(PedacosDeUmByte, teste_parser_pedacos_de_um_byte)
    CASO(PipeliningEmOrdem, teste_parser_pipelining_em_ordem)
    CASO(CorpoGrandeEmMemoria, teste_parser_corpo_grande_em_memoria)
    CASO(CorpoGrandeVaiParaDisco, teste_parser_corpo_grande_vai_para_disco)
    CASO(CorpoSalvarMoveOArquivo, teste_parser_corpo_salvar_move_o_arquivo)
    CASO(LimitesEErros, teste_parser_limites_e_erros)
    CASO(DestruirNoMeioApagaTemporario, teste_parser_destruir_no_meio_apaga_temporario)
    CASO(HeadersSemDistinguirCaixa, teste_parser_headers_sem_distinguir_caixa)
    CASO(QueryComBarra, teste_parser_query_com_barra)
    CASO(ContentLengthEstrito, teste_parser_content_length_estrito)
    CASO(ContentLengthDuplicado, teste_parser_content_length_duplicado)
    CASO(RecusaTransferEncoding, teste_parser_recusa_transfer_encoding)
    CASO(LinhaInicialEHeadersInvalidos, teste_parser_linha_inicial_e_headers_invalidos)
};

TEST_CLASS(Reator)
{
public:
    CASO(EcoEmOrdem, teste_reator_eco_em_ordem)
    CASO(ConexoesSemThread, teste_reator_conexoes_sem_thread)
    CASO(PausaERetoma, teste_reator_pausa_e_retoma)
    CASO(ClienteQueNaoLeCai, teste_reator_cliente_que_nao_le_cai)
    CASO(FechaOcioso, teste_reator_fecha_ocioso)
    CASO(SincronoComUmCliente, teste_reator_sincrono_com_um_cliente)
    CASO(ParaleloSobDisputa, teste_reator_paralelo_sob_disputa)
    CASO(DisputaLeveFicaNoReator, teste_reator_disputa_leve_fica_no_reator)
    CASO(MuitosClientesUsamOPool, teste_reator_muitos_clientes_usam_o_pool)
    CASO(PistaSobDemandaEReuso, teste_pista_sob_demanda_e_reuso)
    CASO(ParadoNaoAcorda, teste_reator_parado_nao_acorda)
    CASO(EnviaArquivo, teste_reator_envia_arquivo)
    CASO(EnviaArquivoClienteParado, teste_reator_envia_arquivo_cliente_parado)
    CASO(ArquivosSimultaneos, teste_reator_arquivos_simultaneos)
};

TEST_CLASS(WebSocketETopicos)
{
public:
    CASO(QuadrosPartidosEJuntos, teste_ws_quadros_partidos_e_juntos)
    CASO(FragmentadaPingEClose, teste_ws_fragmentada_ping_e_close)
    CASO(TopicoRetidoEAoVivo, teste_topico_retido_e_ao_vivo)
    CASO(TopicoAssinantesSemThread, teste_topico_assinantes_sem_thread)
    CASO(RotaLentaAprendida, teste_rota_lenta_aprendida)
    CASO(PerfilEconomiaEJobs, teste_perfil_economia_e_jobs)
    CASO(SsePoucosAssinantesSemPista, teste_sse_poucos_assinantes_sem_pista)
    CASO(SsePistasOrdemETodos, teste_sse_pistas_ordem_e_todos)
    CASO(SsePistasAssinantesSaem, teste_sse_pistas_assinantes_saem)
    CASO(SsePistasDoisPublicadores, teste_sse_pistas_dois_publicadores)
};

TEST_CLASS(ArquivosEstaticos)
{
public:
    CASO(RangeArquivoEstatico, teste_estatico_range)
    CASO(CondicionalArquivoEstatico, teste_estatico_condicional)
};

TEST_CLASS(Arquitetura)
{
public:
    CASO(FronteirasEntreCamadas, teste_fronteiras_entre_camadas)
    CASO(CamadasDeMidia, teste_camadas_de_midia)
};

TEST_CLASS(PoolDeTarefas)
{
public:
    CASO(ExecutaTodasAsTarefas, teste_pool_executa_tarefas)
};

TEST_CLASS(Pipeline)
{
public:
    CASO(WebmRoundtripVp9,        teste_webm_roundtrip_vp9)
    CASO(WebmRoundtripAv1,        teste_webm_roundtrip_av1)
    CASO(GatewayDashVp9,          teste_gateway_dash_vp9)
    CASO(GatewayHlsH264,          teste_gateway_hls_h264)
    CASO(GatewayMemoriaNaoCresce, teste_gateway_memoria_nao_cresce)
};

TEST_CLASS(Video)
{
public:
    CASO(TemposArquivoComum,           teste_video_tempos_arquivo_comum)
    CASO(TemposArquivoCortado,         teste_video_tempos_arquivo_cortado)
    CASO(TemposAudioAtrasado,          teste_video_tempos_audio_atrasado)
    CASO(CopiaMp4ComQuadrosB,          teste_video_copia_mp4_com_quadros_b)
    CASO(CopiaHlsComecaEmZero,         teste_video_copia_hls_comeca_em_zero)
    CASO(HlsCortadoRecodifica,         teste_video_hls_cortado_recodifica)
    CASO(HlsAudioAtrasadoGanhaSilencio, teste_video_hls_audio_atrasado_ganha_silencio)
    CASO(DashAudioAtrasadoE2997,       teste_video_dash_audio_atrasado_e_2997)
    CASO(Manifestos2997,               teste_video_manifestos_2997)
    CASO(HlsH265InitECodec,            teste_video_hls_h265_init_e_codec)
    CASO(CodecH264PorResolucao,        teste_video_codec_h264_por_resolucao)
    CASO(SessaoGuardaFormatos,         teste_video_sessao_guarda_formatos)
    CASO(HlsUltimoSegmentoNaoFicaMinusculo, teste_video_hls_ultimo_segmento_nao_fica_minusculo)
    CASO(HlsCortadoCopiaMandaComecarDepois, teste_video_hls_cortado_copia_manda_comecar_depois)
    CASO(HlsCortadoSoPrimeiroGrupo,    teste_video_hls_cortado_so_primeiro_grupo)
    CASO(HlsTargetCobreSegmentoLongo,  teste_video_hls_target_cobre_segmento_longo)
    CASO(DashVp9UltimoSegmentoNaoFicaMinusculo, teste_video_dash_vp9_ultimo_segmento_nao_fica_minusculo)
    CASO(HlsCortadoSoPrimeiroGrupoH265, teste_video_hls_cortado_so_primeiro_grupo_h265)
    CASO(DecodeH265ComQuadrosB,        teste_video_decode_h265_com_quadros_b)
    CASO(DashAv1SegmentosSeguemOAlvo,  teste_video_dash_av1_segmentos_seguem_o_alvo)
    CASO(PadraoUsaFormatoAceitoPorTodos, teste_video_padrao_usa_formato_aceito_por_todos)
    CASO(CortadoLinhaDoTempoToda,      teste_video_cortado_linha_do_tempo_toda)
    CASO(HlsH265SegmentosSeguemOAlvo,  teste_video_hls_h265_segmentos_seguem_o_alvo)
    CASO(HlsCortadoH265QuadrosBEmendaInteira, teste_video_hls_cortado_h265_quadros_b_emenda_inteira)
};

TEST_CLASS(Orquestracao)
{
public:
    CASO(EscadaCabeNaFonte, teste_orq_escada_cabe_na_fonte)
    CASO(PlanoDaFonte, teste_orq_plano_da_fonte)
    CASO(HlsRegistraResultadoNaSessao, teste_orq_hls_registra_resultado_na_sessao)
    CASO(CancelamentoNaoPublica, teste_orq_cancelamento_nao_publica)
    CASO(UmPorSessaoEFonteAusente, teste_orq_um_por_sessao_e_fonte_ausente)
    CASO(ArquivoUnico, teste_orq_arquivo_unico)
    CASO(PastaProntaParaFonteNova, teste_orq_pasta_pronta_para_fonte_nova)
    CASO(ApagarEsperaOJob, teste_orq_apagar_espera_o_job)
    CASO(EncerrarCancelaEEsperaOsJobs, teste_orq_encerrar_cancela_e_espera_os_jobs)
    CASO(FalhaMetadadosFinaisNaoEnviaDone, teste_orq_falha_metadados_finais_nao_envia_done)
};

TEST_CLASS(Hardware)
{
public:
    CASO(EncoderPorHardwareH264,        teste_encoder_hardware_h264)
    CASO(DecodificaOQueOEncoderProduziu, teste_decode_do_que_o_encoder_produziu)
};

TEST_CLASS(InstanciaEntreModulos)
{
public:
    CASO(ModuloCompartilhadoUsaMesmoPool,     teste_modulo_compartilhado_mesmo_pool)
    CASO(ModuloCompartilhadoMesmasThreads,    teste_modulo_compartilhado_mesmo_registro_de_threads)
    CASO(ModuloUsaMesmoPoolDeTarefas,         teste_modulo_usa_mesmo_pool_de_tarefas)
    CASO(DuplicataEDenunciada,                teste_duplicata_e_denunciada)
    CASO(CicloCarregaDescarrega,              teste_ciclo_carrega_descarrega)
};

TEST_CLASS(Codecs)
{
public:
    CASO(IdaEVoltaH264,           teste_ida_e_volta_h264)
    CASO(IdaEVoltaH265,           teste_ida_e_volta_h265)
    CASO(IdaEVoltaVp9,            teste_ida_e_volta_vp9)
    CASO(IdaEVoltaAv1,            teste_ida_e_volta_av1)
    CASO(EncodeOpus,              teste_encode_opus)
};

TEST_CLASS(GatewayMatriz)
{
public:
    CASO(AlternaCodec,            teste_gateway_alterna_codec)
    CASO(AlternaResolucaoEFps,    teste_gateway_alterna_resolucao_e_fps)
    CASO(AlternaEntrada,          teste_gateway_alterna_entrada)
};


TEST_CLASS(Plugins)
{
public:
    CASO(Carregado,               teste_plugin_e_carregado)
    CASO(UsaOPoolDoHost,          teste_plugin_usa_o_pool_do_host)
    CASO(NaoSaiEmUso,             teste_plugin_nao_sai_em_uso)
    CASO(DescarregaEVolta,        teste_plugin_descarrega_e_volta)
    CASO(AacVemDoRegistro,        teste_plugin_aac_vem_do_registro)
};

TEST_CLASS(Bench)
{
public:
    CASO(H264Threads,             teste_bench_h264_threads)
    CASO(TodosCodecs,             teste_bench_todos_codecs)
    CASO(Varredura,               teste_bench_varredura)
};
TEST_CLASS(Mp4Ruim)
{
public:
    CASO(Truncado, teste_mp4ruim_truncado)
    CASO(Corrompido, teste_mp4ruim_corrompido)
    CASO(LeituraQueFalhaViraErro, teste_mp4ruim_leitura_que_falha_vira_erro)
};
TEST_CLASS(Memoria)
{
public:
    CASO(DashVp9NaoGuardaAFonteInteira, teste_memoria_dash_vp9_nao_guarda_a_fonte_inteira)
    CASO(DashVp9Acima1080pNaoGuardaSegmentos, teste_memoria_dash_vp9_acima_1080p_nao_guarda_segmentos)
};
TEST_CLASS(Gravacao)
{
public:
    CASO(DiscoCheioNaoPublica, teste_gravacao_disco_cheio_nao_publica)
    CASO(LimiteRealDeArquivo, teste_gravacao_limite_real_de_arquivo)
};
TEST_CLASS(Saida)
{
public:
    CASO(PistaSemEncoderNaoPublica, teste_saida_pista_sem_encoder_nao_publica)
    CASO(LarguraDeBandaCobreOPico, teste_saida_largura_de_banda_cobre_o_pico)
    CASO(LarguraDeBandaDashCobreOPico, teste_saida_largura_de_banda_dash_cobre_o_pico)
};
TEST_CLASS(SseJson)
{
public:
    CASO(TextoComAspasEControles, teste_sse_json_texto_com_aspas_e_controles)
    CASO(TextoLongoNaoDerruba, teste_sse_json_texto_longo_nao_derruba)
};
TEST_CLASS(Sessao)
{
public:
    CASO(EdicoesSimultaneasNaoPerdemCampo, teste_sessao_edicoes_simultaneas_nao_perdem_campo)
    CASO(LeituraDuranteGravacaoVeArquivoInteiro, teste_sessao_leitura_durante_gravacao_ve_arquivo_inteiro)
    CASO(InterrompidaNaQuedaVoltaComoErro, teste_sessao_interrompida_na_queda_volta_como_erro)
    CASO(InicioExigeEstadoPersistido, teste_sessao_inicio_exige_estado_persistido)
    CASO(FimAtomicoEFalhaSemResultadoParcial, teste_sessao_fim_atomico_e_falha_sem_resultado_parcial)
    CASO(JournalRecuperaSemInventarSucesso, teste_sessao_journal_recupera_sem_inventar_sucesso)
    CASO(CloneFalhaNaoPublicaSessaoIncompleta, teste_sessao_clone_falha_nao_publica_sessao_incompleta)
    CASO(AdocaoFalhaPreservaAmbosOsVideos, teste_sessao_adocao_falha_preserva_ambos_os_videos)
    CASO(TrocaFinalFalhaRecuperaJournal, teste_sessao_troca_final_falha_recupera_journal)
};
TEST_CLASS(Grande)
{
public:
    CASO(Mp4AcimaDe4GB, teste_grande_mp4_acima_de_4gb)
};
TEST_CLASS(Escada)
{
public:
    CASO(PeloBitrateDaFonte, teste_escada_pelo_bitrate_da_fonte)
    CASO(ResolucoesPadraoEOriginal, teste_escada_resolucoes_padrao_e_original)
    CASO(Fonte4K, teste_escada_fonte_4k)
    CASO(FatorPorCodec, teste_escada_fator_por_codec)
    CASO(VideoEmPe, teste_escada_video_em_pe)
};
TEST_CLASS(Aac)
{
public:
    CASO(IdaEVoltaLc, teste_aac_ida_e_volta_lc)
    CASO(IdaEVoltaHe, teste_aac_ida_e_volta_he)
};
TEST_CLASS(Audio)
{
public:
    CASO(DuasFaixasNaEscadaHls, teste_audio_duas_faixas_na_escada_hls)
    CASO(EmSincroniaComOVideo, teste_audio_em_sincronia_com_o_video)
    CASO(CopiaQuandoCabe, teste_audio_copia_quando_cabe)
    CASO(DuasFaixasNoDash, teste_audio_duas_faixas_no_dash)
    CASO(FonteComOutroAudioAvisa, teste_audio_fonte_com_outro_audio_avisa)
};
TEST_CLASS(HttpRegressoes)
{
public:
    CASO(HeadersMinusculosEQuery, teste_http_headers_minusculos_e_query)
    CASO(RecusaFramingSemHandler, teste_http_recusa_framing_sem_handler)
    CASO(ErroDeParserRespeitaPipeline, teste_http_erro_de_parser_respeita_pipeline)
    CASO(HeadEOptionsSemHandler, teste_http_head_e_options_sem_handler)
    CASO(MetodoEVersaoRecusados, teste_http_metodo_e_versao_recusados)
};

TEST_CLASS(Lifecycle)
{
public:
    CASO(DestroyEReinicio, teste_lifecycle_destroy_e_reinicio)
};

}   // namespace Suite
