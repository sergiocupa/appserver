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

//  video-player: tela cheia.
//  Metodos do <video-player>, separados por assunto (RELEASE.html, item 2.3.2). Nao e uma classe
//  para instanciar: o video-player.js instala estes metodos no prototipo do VideoPlayer, e
//  'this' e o proprio player. O corpo e o mesmo de antes da divisao.

export class PlayerFullscreen
{
    // ================================================================
    //  Tela cheia
    // ================================================================
    //
    //  Vai para tela cheia a CASCA (#player-shell = video + barra de controles). Mandar o
    //  proprio <video> entregaria a tela ao navegador, que desenha os controles nativos
    //  dele -- e a barra de busca, o seletor de qualidade e os botoes daqui sumiriam.

    isTyping(e)
    {
        const target = e.composedPath ? e.composedPath()[0] : e.target;
        if (!target || !target.tagName) return false;
        const t = target.tagName.toUpperCase();
        return t === 'INPUT' || t === 'TEXTAREA' || t === 'SELECT' || target.isContentEditable === true;
    }

    fullscreen_active()
    {
        const el = document.fullscreenElement || document.webkitFullscreenElement || null;
        // Em shadow DOM o fullscreenElement do documento e o HOST, nao o elemento interno.
        return el === this || el === this.player_shell;
    }

    async fullscreen_toggle()
    {
        if (!this.player_shell) return;
        try
        {
            if (this.fullscreen_active())
            {
                const exit = document.exitFullscreen || document.webkitExitFullscreen;
                if (exit) await exit.call(document);
            }
            else
            {
                const ask = this.player_shell.requestFullscreen
                           || this.player_shell.webkitRequestFullscreen;
                if (ask) await ask.call(this.player_shell);
            }
        }
        catch (err)
        {
            // Sem permissao (gesto do usuario exigido) ou nao suportado: avisa em vez de
            // falhar calado, senao o botao parece quebrado.
            if (this.status_field) this.status_field.textContent = `Fullscreen unavailable: ${err.message}`;
        }
        this.fullscreen_sync();
    }

    fullscreen_sync()
    {
        const active = this.fullscreen_active();
        if (this.fullscreen_btn)
        {
            this.fullscreen_btn.setAttribute('aria-pressed', active ? 'true' : 'false');
            this.fullscreen_btn.setAttribute('aria-label', active ? 'Exit fullscreen' : 'Fullscreen');
            this.fullscreen_btn.title = active
                ? 'Exit fullscreen (F or Esc)'
                : 'Fullscreen (F, or double click on the video). Esc exits.';
        }
    }
}
