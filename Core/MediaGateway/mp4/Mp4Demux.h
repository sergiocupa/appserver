//  MIT License – Modified for Mandatory Attribution
//  
//  Copyright(c) 2025 Sergio Paludo
//
//  github.com/sergiocupa
//  
//  Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files, 
//  to use, copy, modify, merge, publish, distribute, and sublicense the software, including for commercial purposes, provided that:
//  
//     01. The original author’s credit is retained in all copies of the source code;
//     02. The original author’s credit is included in any code generated, derived, or distributed from this software, including templates, libraries, or code - generating scripts.
//  
//  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED.


#ifndef MP4_DEMUX_H
#define MP4_DEMUX_H

#ifdef __cplusplus
extern "C" {
#endif

    #include "Mp4Diag.h"
    #include "Mp4Types.h"


	// Leitura de MP4 (camada MediaGateway): amostras do arquivo -> Annex-B. O DECODE H.26x
	// (h26x_decoder_create / h26x_decode_frames / h26x_decoder_release) e da camada de codecs
	// e esta declarado em codec_video.h, que o Mp4Types.h ja inclui.
	int h26x_create_annexb(VideoMetadata* meta, MediaBuffer* output);
	int h26x_put_single_frame(FILE* f, FrameIndex* frame, VideoMetadata* meta, MediaBuffer* output);


	// Manipuladores de MP4
	FrameIndexList* mp4builder_get_frames(const char* path);


#ifdef __cplusplus
}
#endif

#endif /* MP4_DEMUX_H */