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
//
//  Login over the appserver's user control (/api/auth, appserver_users.h). The session is an
//  HttpOnly cookie set by the server: nothing (user, password, token) is kept by this page.
//
//  <login-box>   overlay: create the administrator (first use, server machine only), sign in,
//                create an account (when the administrator opened public sign-up).
//  <logoff-box>  header: who is signed in, "Users" (administrator), "Sign in", "Sign out".

const AUTH = '/api/auth';

async function auth(action, body)
{
    const r = await fetch(`${AUTH}/${action}`, body === undefined ? { cache: 'no-store' }
        : { method: 'POST', cache: 'no-store', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) });
    let data = {};
    try { data = await r.json(); } catch {}
    return { status: r.status, ...data };
}

export async function AuthStatus() { return auth('status'); }

const PANEL = `
<div class="login-container-overlay" id="modalOverlay"></div>
<div id="login-box" class="login-container">
    <h2 id="title">Login</h2>
    <p id="note" class="note"></p>
    <input type="text" id="username" placeholder="User" autocomplete="username">
    <input type="password" id="password" placeholder="Password" autocomplete="current-password">
    <input type="password" id="password2" placeholder="Repeat the password" autocomplete="new-password" hidden>
    <button id="login-button">Sign in</button>
    <p class="note error" id="error" hidden></p>
    <button id="switch" class="link" hidden></button>
    <button id="close" class="link" hidden>Continue without signing in</button>
</div>`;

const EXTRA_CSS = `
.note { font-size: .85rem; margin: 0 0 10px; }
.error { color: #ff9a9a; }
button.link { background: none; border: none; color: #9cc4ff; text-decoration: underline; cursor: pointer; margin-top: 8px; width: auto; }
[hidden] { display: none !important; }`;

export class LoginBox extends HTMLElement
{
    constructor()
    {
        super();
        this.attachShadow({ mode: 'open' });
        this.mode = 'login';   // login | setup | signup
        this.status = null;
    }

    async connectedCallback()
    {
        const css = await fetch(new URL('./login-box.css', import.meta.url)).then(r => r.text());
        this.shadowRoot.innerHTML = `<style>${css}${EXTRA_CSS}</style>${PANEL}`;
        const $ = (id) => this.shadowRoot.getElementById(id);
        this.el = { overlay: $('modalOverlay'), box: $('login-box'), title: $('title'), note: $('note'), user: $('username'),
                    pass: $('password'), pass2: $('password2'), go: $('login-button'), error: $('error'),
                    sw: $('switch'), close: $('close') };
        this.el.go.addEventListener('click', () => this.submit());
        this.el.pass.addEventListener('keydown', (e) => { if (e.key === 'Enter' && this.mode !== 'setup' && this.mode !== 'signup') this.submit(); });
        this.el.pass2.addEventListener('keydown', (e) => { if (e.key === 'Enter') this.submit(); });
        this.el.sw.addEventListener('click', () => this.set_mode(this.mode === 'signup' ? 'login' : 'signup'));
        this.el.close.addEventListener('click', () => this.hide());
        this.refresh();
    }

    // Decides from the server's status whether the panel is needed and in which form.
    async refresh()
    {
        let st;
        try { st = await AuthStatus(); }
        catch { return; }
        this.status = st;
        document.dispatchEvent(new CustomEvent('auth-changed', { detail: st }));
        if (st.needsSetup && st.local) { this.set_mode('setup'); this.show(!st.publicAccess); return; }
        if (st.needsSetup && !st.publicAccess)
        {
            this.set_mode('login');
            this.el.note.textContent = 'This server has no administrator yet. Create it on the server machine.';
            this.show(true);
            return;
        }
        if (!st.user && !st.publicAccess) { this.set_mode('login'); this.show(true); return; }
        this.hide();
    }

    // Opened by the header ("Sign in").
    open_login()
    {
        this.set_mode('login');
        this.show(!(this.status && this.status.publicAccess));
    }

    set_mode(mode)
    {
        const st = this.status || {};
        this.mode = mode;
        const el = this.el;
        el.error.hidden = true;
        el.pass2.hidden = mode === 'login';
        el.title.textContent = mode === 'setup' ? 'Create the administrator' : mode === 'signup' ? 'Create an account' : 'Login';
        el.go.textContent = mode === 'login' ? 'Sign in' : 'Create';
        el.note.textContent = mode === 'setup'
            ? 'First use: this user administers the server and signs in only on this machine.'
            : mode === 'signup' ? 'Choose a name and a password (at least 6 characters).' : '';
        el.sw.hidden = mode === 'setup' || !st.allowSignup || st.needsSetup;
        el.sw.textContent = mode === 'signup' ? 'I already have a user' : 'Create an account';
        el.pass.autocomplete = mode === 'login' ? 'current-password' : 'new-password';
    }

    async submit()
    {
        const el = this.el;
        const name = el.user.value.trim(), password = el.pass.value;
        el.error.hidden = true;
        if (!name || !password) return this.error('Fill in the user and the password.');
        if (this.mode !== 'login' && password !== el.pass2.value) return this.error('The passwords do not match.');
        el.go.disabled = true;
        let r;
        try { r = await auth(this.mode, { name, password }); }
        catch { r = { error: 'The server did not answer.' }; }
        el.go.disabled = false;
        if (!r.ok) return this.error(r.error || `Error ${r.status}`);
        el.pass.value = ''; el.pass2.value = '';
        // Signed in: reload so every part of the page asks the server again, now with the session.
        location.reload();
    }

    error(text) { this.el.error.textContent = text; this.el.error.hidden = false; }

    show(required)
    {
        this.el.overlay.style.display = 'block';
        this.el.box.style.display = 'block';
        this.el.close.hidden = !!required;
        this.el.user.focus();
    }

    hide()
    {
        this.el.overlay.style.display = 'none';
        this.el.box.style.display = 'none';
    }
}


export class LogoffBox extends HTMLElement
{
    constructor()
    {
        super();
        this.attachShadow({ mode: 'open' });
    }

    async connectedCallback()
    {
        const css = await fetch(new URL('./login-box.css', import.meta.url)).then(r => r.text());
        this.shadowRoot.innerHTML = `<style>${css}
            .bar { display: flex; gap: 8px; align-items: center; position: absolute; left: 10px; top: 10px; }
            .bar .btn-default { position: static; width: auto; padding: 5px 14px; }   /* the old style pinned each one top-right, under the health panel */
            .who { font-size: .9rem; opacity: .85; }
            [hidden] { display: none !important; }</style>
            <div class="bar">
              <span class="who" id="who"></span>
              <button class="btn-default" id="users" type="button" hidden>Users</button>
              <button class="btn-default" id="login" type="button" hidden>Sign in</button>
              <button class="btn-default" id="logoff-box" type="button" hidden>Sign out</button>
            </div>`;
        const $ = (id) => this.shadowRoot.getElementById(id);
        $('logoff-box').addEventListener('click', async () => { await auth('logout', {}); location.reload(); });
        $('login').addEventListener('click', () => document.querySelector('login-box')?.open_login());
        $('users').addEventListener('click', () => document.querySelector('users-admin')?.open());
        document.addEventListener('auth-changed', (e) => this.render(e.detail));
        const box = document.querySelector('login-box');
        if (box && box.status) this.render(box.status);
    }

    render(st)
    {
        const $ = (id) => this.shadowRoot.getElementById(id);
        const u = st && st.user;
        $('who').textContent = u ? `${u.name}${u.admin ? ' (administrator)' : ''}` : (st && st.publicAccess ? 'Public access' : '');
        $('logoff-box').hidden = !u;
        $('login').hidden = !!u || (st && st.needsSetup && !st.local);
        $('users').hidden = !(u && u.admin && st.local);
    }
}


customElements.define('login-box', LoginBox);
customElements.define('logoff-box', LogoffBox);
