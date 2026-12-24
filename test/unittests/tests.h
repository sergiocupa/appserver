//  Lista dos testes. O registro (registro.cpp) inclui este cabecalho dentro de extern "C"
//  e nao precisa saber mais nada sobre eles.
#ifndef TESTES_H
#define TESTES_H

#include "ctest_core.h"

// ---- instancia unica do xplatbase (ver prep-xplatbase/PLANO.md) -------------
// Os testes de instancia unica (um so pool de memoria, registro de threads e pool de tarefas
// para o host e os plugins) so valem com o xplatbase COMPARTILHADO: estatico
// (XPLATBASE_SHARED=OFF), cada modulo carrega a propria copia e a premissa nao existe. Ali eles
// aparecem como pulados, com o motivo, em vez de falhar. XPLATBASE_USE_SHARED vem do CMake
// (XPLATBASE_SHARED=ON) e do unittests.vcxproj (no Windows a biblioteca e sempre a DLL).
#ifdef XPLATBASE_USE_SHARED
#define PULA_SE_XPLATBASE_ESTATICO(r) ((void)0)
#else
#define PULA_SE_XPLATBASE_ESTATICO(r) T_SKIP((r), "xplatbase estatico neste build (XPLATBASE_SHARED=OFF): cada modulo tem a propria copia -- a instancia unica so existe com a biblioteca compartilhada")
#endif
void teste_instancia_unica(TestResult* r);
void teste_instancia_vem_da_compartilhada(TestResult* r);

// ---- pool de memoria --------------------------------------------------------
void teste_memoria_contabiliza_alocacao(TestResult* r);
void teste_memoria_escreve_e_le(TestResult* r);

// ---- servidor: camada de rede (appserver/src/net) --------------------------
void teste_poll_acordar(TestResult* r);
void teste_poll_leitura_e_desarme(TestResult* r);
void teste_poll_escrita_e_varios(TestResult* r);

// ---- servidor: parser HTTP (appserver/src/http) ---------------------------
void teste_parser_pedacos_de_um_byte(TestResult* r);
void teste_parser_pipelining_em_ordem(TestResult* r);
void teste_parser_corpo_grande_em_memoria(TestResult* r);
void teste_parser_corpo_grande_vai_para_disco(TestResult* r);
void teste_parser_corpo_salvar_move_o_arquivo(TestResult* r);
void teste_parser_limites_e_erros(TestResult* r);
void teste_parser_destruir_no_meio_apaga_temporario(TestResult* r);

// ---- servidor: reator (appserver/src/net/net_servidor.c) ------------------
void teste_reator_eco_em_ordem(TestResult* r);
void teste_reator_conexoes_sem_thread(TestResult* r);
void teste_reator_pausa_e_retoma(TestResult* r);
void teste_reator_cliente_que_nao_le_cai(TestResult* r);
void teste_reator_fecha_ocioso(TestResult* r);
void teste_reator_sincrono_com_um_cliente(TestResult* r);
void teste_reator_paralelo_sob_disputa(TestResult* r);
void teste_reator_disputa_leve_fica_no_reator(TestResult* r);
void teste_reator_muitos_clientes_usam_o_pool(TestResult* r);
void teste_pista_sob_demanda_e_reuso(TestResult* r);
void teste_reator_parado_nao_acorda(TestResult* r);
void teste_reator_envia_arquivo(TestResult* r);
void teste_reator_envia_arquivo_cliente_parado(TestResult* r);
void teste_reator_arquivos_simultaneos(TestResult* r);

// ---- servidor: WebSocket incremental e topicos ----------------------------
void teste_ws_quadros_partidos_e_juntos(TestResult* r);
void teste_ws_fragmentada_ping_e_close(TestResult* r);
void teste_topico_retido_e_ao_vivo(TestResult* r);
void teste_topico_assinantes_sem_thread(TestResult* r);
void teste_rota_lenta_aprendida(TestResult* r);
void teste_perfil_economia_e_jobs(TestResult* r);
void teste_sse_poucos_assinantes_sem_pista(TestResult* r);
void teste_sse_pistas_ordem_e_todos(TestResult* r);
void teste_sse_pistas_assinantes_saem(TestResult* r);
void teste_sse_pistas_dois_publicadores(TestResult* r);
void teste_estatico_range(TestResult* r);
void teste_estatico_condicional(TestResult* r);

// ---- fronteiras entre camadas (le os fontes): servidor e midia --------------
void teste_fronteiras_entre_camadas(TestResult* r);
void teste_camadas_de_midia(TestResult* r);

// ---- pool de tarefas --------------------------------------------------------
void teste_pool_executa_tarefas(TestResult* r);

// ---- pipeline de midia (vieram do webmtest, mkvtest e gwtest) ---------------
void teste_webm_roundtrip_vp9(TestResult* r);
void teste_webm_roundtrip_av1(TestResult* r);
void teste_gateway_dash_vp9(TestResult* r);
void teste_gateway_hls_h264(TestResult* r);
void teste_gateway_memoria_nao_cresce(TestResult* r);

// ---- video: tempos do MP4, copia sem recodificar, manifestos, sessao --------
void teste_video_tempos_arquivo_comum(TestResult* r);
void teste_video_tempos_arquivo_cortado(TestResult* r);
void teste_video_tempos_audio_atrasado(TestResult* r);
void teste_video_copia_mp4_com_quadros_b(TestResult* r);
void teste_video_copia_hls_comeca_em_zero(TestResult* r);
void teste_video_hls_cortado_recodifica(TestResult* r);
void teste_video_hls_audio_atrasado_ganha_silencio(TestResult* r);
void teste_video_dash_audio_atrasado_e_2997(TestResult* r);
void teste_video_manifestos_2997(TestResult* r);
void teste_video_hls_h265_init_e_codec(TestResult* r);
void teste_video_codec_h264_por_resolucao(TestResult* r);
void teste_video_sessao_guarda_formatos(TestResult* r);
void teste_video_hls_ultimo_segmento_nao_fica_minusculo(TestResult* r);
void teste_video_hls_cortado_copia_manda_comecar_depois(TestResult* r);
void teste_video_hls_cortado_so_primeiro_grupo(TestResult* r);
void teste_video_hls_target_cobre_segmento_longo(TestResult* r);
void teste_video_dash_vp9_ultimo_segmento_nao_fica_minusculo(TestResult* r);
void teste_video_hls_cortado_so_primeiro_grupo_h265(TestResult* r);
void teste_video_decode_h265_com_quadros_b(TestResult* r);
void teste_video_dash_av1_segmentos_seguem_o_alvo(TestResult* r);
void teste_video_padrao_usa_formato_aceito_por_todos(TestResult* r);
void teste_video_cortado_linha_do_tempo_toda(TestResult* r);
void teste_video_hls_h265_segmentos_seguem_o_alvo(TestResult* r);
void teste_video_hls_cortado_h265_quadros_b_emenda_inteira(TestResult* r);

// ---- orquestracao do processamento (MediaGateway/fragmenter) ---------------
void teste_orq_escada_cabe_na_fonte(TestResult* r);
void teste_orq_plano_da_fonte(TestResult* r);
void teste_orq_hls_registra_resultado_na_sessao(TestResult* r);
void teste_orq_cancelamento_nao_publica(TestResult* r);
void teste_orq_um_por_sessao_e_fonte_ausente(TestResult* r);
void teste_orq_arquivo_unico(TestResult* r);
void teste_orq_pasta_pronta_para_fonte_nova(TestResult* r);

// ---- dependem de hardware (pulam sozinhos onde nao houver) ------------------
void teste_encoder_hardware_h264(TestResult* r);
void teste_decode_do_que_o_encoder_produziu(TestResult* r);

// ---- instancia unica vista de fora (carregando modulos) --------------------
void teste_modulo_compartilhado_mesmo_pool(TestResult* r);
void teste_modulo_compartilhado_mesmo_registro_de_threads(TestResult* r);
void teste_duplicata_e_denunciada(TestResult* r);

void teste_ciclo_carrega_descarrega(TestResult* r);

void teste_modulo_usa_mesmo_pool_de_tarefas(TestResult* r);

// ---- ida e volta por codec -------------------------------------------------
void teste_ida_e_volta_h264(TestResult* r);
void teste_ida_e_volta_h265(TestResult* r);
void teste_ida_e_volta_vp9(TestResult* r);
void teste_ida_e_volta_av1(TestResult* r);
void teste_encode_opus(TestResult* r);

// ---- transicao entre codecs no gateway -------------------------------------
void teste_gateway_alterna_codec(TestResult* r);
void teste_gateway_alterna_resolucao_e_fps(TestResult* r);
void teste_gateway_alterna_entrada(TestResult* r);

// ---- codec carregado em tempo de execucao ----------------------------------
void teste_plugin_e_carregado(TestResult* r);
void teste_plugin_usa_o_pool_do_host(TestResult* r);
void teste_plugin_nao_sai_em_uso(TestResult* r);
void teste_plugin_descarrega_e_volta(TestResult* r);
void teste_plugin_aac_vem_do_registro(TestResult* r);

// ---- medicao com video real (pula se o arquivo nao estiver na maquina) -----
void teste_bench_h264_threads(TestResult* r);

void teste_bench_todos_codecs(TestResult* r);

void teste_bench_varredura(TestResult* r);

// ---- entrada ruim: MP4 truncado ou corrompido (test_mp4_ruim.c) ------------
void teste_mp4ruim_truncado(TestResult* r);
void teste_mp4ruim_corrompido(TestResult* r);
void teste_mp4ruim_leitura_que_falha_vira_erro(TestResult* r);
void teste_memoria_dash_vp9_nao_guarda_a_fonte_inteira(TestResult* r);
void teste_gravacao_disco_cheio_nao_publica(TestResult* r);
void teste_gravacao_limite_real_de_arquivo(TestResult* r);
void teste_saida_pista_sem_encoder_nao_publica(TestResult* r);
void teste_sse_json_texto_com_aspas_e_controles(TestResult* r);
void teste_sse_json_texto_longo_nao_derruba(TestResult* r);
void teste_orq_apagar_espera_o_job(TestResult* r);
void teste_sessao_edicoes_simultaneas_nao_perdem_campo(TestResult* r);
void teste_sessao_leitura_durante_gravacao_ve_arquivo_inteiro(TestResult* r);
void teste_sessao_interrompida_na_queda_volta_como_erro(TestResult* r);
void teste_orq_encerrar_cancela_e_espera_os_jobs(TestResult* r);
void teste_saida_largura_de_banda_cobre_o_pico(TestResult* r);
void teste_saida_largura_de_banda_dash_cobre_o_pico(TestResult* r);
void teste_grande_mp4_acima_de_4gb(TestResult* r);
void teste_escada_pelo_bitrate_da_fonte(TestResult* r);
void teste_escada_resolucoes_padrao_e_original(TestResult* r);
void teste_escada_fonte_4k(TestResult* r);
void teste_escada_fator_por_codec(TestResult* r);
void teste_escada_video_em_pe(TestResult* r);
void teste_memoria_dash_vp9_acima_1080p_nao_guarda_segmentos(TestResult* r);
void teste_aac_ida_e_volta_lc(TestResult* r);
void teste_aac_ida_e_volta_he(TestResult* r);
void teste_audio_duas_faixas_na_escada_hls(TestResult* r);
void teste_audio_em_sincronia_com_o_video(TestResult* r);
void teste_audio_copia_quando_cabe(TestResult* r);
void teste_audio_duas_faixas_no_dash(TestResult* r);
void teste_audio_fonte_com_outro_audio_avisa(TestResult* r);

// Regressao do protocolo e ciclo de vida (17/10/2026).
void teste_parser_headers_sem_distinguir_caixa(TestResult* r);
void teste_parser_query_com_barra(TestResult* r);
void teste_parser_content_length_estrito(TestResult* r);
void teste_parser_content_length_duplicado(TestResult* r);
void teste_parser_recusa_transfer_encoding(TestResult* r);
void teste_parser_linha_inicial_e_headers_invalidos(TestResult* r);
void teste_http_headers_minusculos_e_query(TestResult* r);
void teste_http_recusa_framing_sem_handler(TestResult* r);
void teste_http_erro_de_parser_respeita_pipeline(TestResult* r);
void teste_http_head_e_options_sem_handler(TestResult* r);
void teste_http_metodo_e_versao_recusados(TestResult* r);
void teste_lifecycle_destroy_e_reinicio(TestResult* r);

void teste_sessao_inicio_exige_estado_persistido(TestResult* r);
void teste_sessao_fim_atomico_e_falha_sem_resultado_parcial(TestResult* r);
void teste_sessao_journal_recupera_sem_inventar_sucesso(TestResult* r);
void teste_sessao_clone_falha_nao_publica_sessao_incompleta(TestResult* r);
void teste_sessao_adocao_falha_preserva_ambos_os_videos(TestResult* r);
void teste_sessao_troca_final_falha_recupera_journal(TestResult* r);
void teste_orq_falha_metadados_finais_nao_envia_done(TestResult* r);

#endif
