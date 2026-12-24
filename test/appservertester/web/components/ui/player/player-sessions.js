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

//  video-player: sessoes de fragmentacao.
//  Metodos do <video-player>, separados por assunto (RELEASE.html, item 2.3.2). Nao e uma classe
//  para instanciar: o video-player.js instala estes metodos no prototipo do VideoPlayer, e
//  'this' e o proprio player. O corpo e o mesmo de antes da divisao.

export class PlayerSessoes
{
    // ---- sessoes de fragmentacao -------------------------------------------
    // Cada sessao e uma subpasta com os videos gerados e um session.json de controle.
    // O id da sessao substitui o antigo nome de pasta digitado a mao: e ele que vai no
    // X-Hls-Folder e nas rotas de fragmentacao.

    session_id()
    {
        return this.session_select ? this.session_select.value : '';
    }

    // Recarrega a lista, preservando a selecao atual quando ela ainda existir.
    async refresh_sessions(prefer_id)
    {
        const wanted = prefer_id || this.session_id();
        let list = [];
        try
        {
            const response = await fetch('/api/session/list', { cache: 'no-store' });
            const data = await response.json();
            list = data.sessions || [];
        }
        catch (error)
        {
            this.set_session_info('Falha ao listar sessoes: ' + error.message);
            return;
        }

        this._sessions = list;
        this.session_select.innerHTML = '';

        if (list.length === 0)
        {
            const opt = document.createElement('option');
            opt.value = '';
            opt.textContent = 'Nenhuma sessao - clique em "Nova sessao"';
            this.session_select.appendChild(opt);
        }
        else
        {
            // Mais recentes primeiro: o id comeca com a data/hora, entao ordenar por id basta.
            list.sort((a, b) => (b.id || '').localeCompare(a.id || ''));
            list.forEach((item) =>
            {
                const opt = document.createElement('option');
                opt.value = item.id;
                // Video preparado: o titulo (metadados ou nome do arquivo); senao o nome da sessao.
                const rotulo = this.media_title(item) || (item.name && item.name !== item.id ? item.name : '');
                opt.textContent = rotulo ? `${rotulo} (${item.id})` : item.id;
                this.session_select.appendChild(opt);
            });
            this.session_select.value = list.some(i => i.id === wanted) ? wanted : list[0].id;
        }

        this.render_library(list);
        this.on_session_changed();
    }
}
