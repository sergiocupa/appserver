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

//  video-player: transporte (tocar, pausar, pular, buscar).
//  Metodos do <video-player>, separados por assunto (RELEASE.html, item 2.3.2). Nao e uma classe
//  para instanciar: o video-player.js instala estes metodos no prototipo do VideoPlayer, e
//  'this' e o proprio player. O corpo e o mesmo de antes da divisao.

export class PlayerTransport
{
    // ---- Transporte ----------------------------------------------------------------
    // Os cinco handlers estavam VAZIOS: os botoes existiam e nao faziam nada.

    // Posiciona o video em 't', dentro do que existe. Em live a duracao e infinita; ali o
    // limite de cima e o fim do que ja esta carregado (seekable).
    seek_to(t)
    {
        const v = this.video;
        if (!v || !isFinite(t)) return;
        let end = v.duration;
        if (!isFinite(end) && v.seekable && v.seekable.length) end = v.seekable.end(v.seekable.length - 1);
        if (!isFinite(end)) end = t;
        v.currentTime = Math.max(0, Math.min(t, Math.max(0, end - 0.05)));
    }

    // Quadros por segundo da fonte, para o passo de um quadro. Sem o dado, 30 -- errar por
    // pouco aqui so move meio quadro a mais ou a menos.
    current_fps()
    {
        const f = parseFloat(this._plan?.source?.fps);
        return f > 0 && f < 1000 ? f : 30;
    }

    on_stop()
    {
        if (!this.video) return;
        this._wants_play = false;
        this.video.pause();
        this.seek_to(0);
    }

    on_back()    { if (this.video) this.seek_to(this.video.currentTime - 10); }
    on_forward() { if (this.video) this.seek_to(this.video.currentTime + 10); }

    // Passo de um quadro pausa antes: com o video rodando, o quadro exibido ja teria mudado.
    on_back_step()
    {
        if (!this.video) return;
        this.video.pause();
        this.seek_to(this.video.currentTime - 1 / this.current_fps());
    }

    on_forward_step()
    {
        if (!this.video) return;
        this.video.pause();
        this.seek_to(this.video.currentTime + 1 / this.current_fps());
    }

    on_open_file()
    {
        const dev = this.current_device();
        if (!dev || dev.kind !== 'file') return;
        this.file_input.click();
    }

    // Fonte de captura (camera): entrada ao vivo, sem arquivo e sem escada de resolucoes.
    is_camera()
    {
        const dev = this.current_device();
        return !!dev && dev.kind !== 'file';
    }

    // O botao de abrir arquivo so vale com Fonte = Arquivo, com sessao e sem envio em curso.
    update_source_button()
    {
        const dev = this.current_device();
        const is_file = !!dev && dev.kind === 'file';
        this.source_button.disabled = !is_file || !this.session_id() || !!this._uploading;
        // WebRTC: basta a sessao (envio de camera ou recepcao pura do servidor).
        // Camera: basta a sessao (nao ha upload). Arquivo: precisa do plano ja lido.
        const is_webrtc = this.protocol_select && this.protocol_select.value === 'webrtc';
        this.frag_start_btn.disabled = is_webrtc
            ? (!this.session_id() || !!this._uploading)
            : this.is_camera()
                ? (!this.session_id() || !!this._uploading)
                : (!this._plan || !this.session_id() || !!this._uploading);
    }
}
