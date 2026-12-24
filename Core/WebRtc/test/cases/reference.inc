// Grupo Referencia (etapas 7.4 e 7.5): formatos de carga contra o FFmpeg, nos dois sentidos.
// Pacotes do FFmpeg em test/data/rtp_ref/ (generate_rtp_ref.py, pelo prepare_data.py).
CASE(Reference, H264FromFfmpeg,                  test_ref_h264_of_ffmpeg)
CASE(Reference, H265FromFfmpeg,                  test_ref_h265_of_ffmpeg)
CASE(Reference, Vp8FromFfmpeg,                   test_ref_vp8_of_ffmpeg)
CASE(Reference, Vp9FromFfmpeg,                   test_ref_vp9_of_ffmpeg)
CASE(Reference, Av1FromFfmpeg,                   test_ref_av1_of_ffmpeg)
CASE(Reference, OpusFromFfmpeg,                  test_ref_opus_of_ffmpeg)
CASE(Reference, PcmuFromFfmpeg,                  test_ref_pcmu_of_ffmpeg)
CASE(Reference, PcmaFromFfmpeg,                  test_ref_pcma_of_ffmpeg)
CASE(Reference, FfmpegReadsOurPacketization,   test_ref_ffmpeg_read_o_our)
