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

export class PlayerTelaCheia
{
    // ================================================================
    //  Tela cheia
    // ================================================================
    //
    //  Vai para tela cheia a CASCA (#player-shell = video + barra de controles). Mandar o
    //  proprio <video> entregaria a tela ao navegador, que desenha os controles nativos
    //  dele -- e a barra de busca, o seletor de qualidade e os botoes daqui sumiriam.

    digitando(e)
    {
        const alvo = e.composedPath ? e.composedPath()[0] : e.target;
        if (!alvo || !alvo.tagName) return false;
        const t = alvo.tagName.toUpperCase();
        return t === 'INPUT' || t === 'TEXTAREA' || t === 'SELECT' || alvo.isContentEditable === true;
    }

    tela_cheia_ativa()
    {
        const el = document.fullscreenElement || document.webkitFullscreenElement || null;
        // Em shadow DOM o fullscreenElement do documento e o HOST, nao o elemento interno.
        return el === this || el === this.player_shell;
    }

    async tela_cheia_alternar()
    {
        if (!this.player_shell) return;
        try
        {
            if (this.tela_cheia_ativa())
            {
                const sair = document.exitFullscreen || document.webkitExitFullscreen;
                if (sair) await sair.call(document);
            }
            else
            {
                const pedir = this.player_shell.requestFullscreen
                           || this.player_shell.webkitRequestFullscreen;
                if (pedir) await pedir.call(this.player_shell);
            }
        }
        catch (err)
        {
            // Sem permissao (gesto do usuario exigido) ou nao suportado: avisa em vez de
            // falhar calado, senao o botao parece quebrado.
            if (this.status_field) this.status_field.textContent = `Tela cheia indisponivel: ${err.message}`;
        }
        this.tela_cheia_sincronizar();
    }

    tela_cheia_sincronizar()
    {
        const ativa = this.tela_cheia_ativa();
        if (this.fullscreen_btn)
        {
            this.fullscreen_btn.setAttribute('aria-pressed', ativa ? 'true' : 'false');
            this.fullscreen_btn.setAttribute('aria-label', ativa ? 'Sair da tela cheia' : 'Tela cheia');
            this.fullscreen_btn.title = ativa
                ? 'Sair da tela cheia (F ou Esc)'
                : 'Tela cheia (F, ou duplo clique no video). Esc sai.';
        }
    }
}
