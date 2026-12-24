//  MIT License – Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Users screen of the administrator (/api/auth/users, appserver_users.h): create, follow the
//  activity, enable and disable, and open or close the public sign-up. Only the administrator, on
//  the server machine, gets an answer; the server decides, this screen only shows it.

const CSS = `
:host { font-family: "Segoe UI", system-ui, sans-serif; }
.overlay { position: fixed; inset: 0; background: rgba(0,0,0,.55); z-index: 10000; }
.panel { position: fixed; z-index: 10001; top: 6vh; left: 50%; transform: translateX(-50%); width: min(920px, 94vw);
         max-height: 86vh; overflow: auto; background: #fff; color: #1d2b3a; border-radius: 10px; padding: 18px 20px; }
h2 { margin: 0 0 12px; font-size: 1.2rem; display: flex; justify-content: space-between; align-items: center; }
.row { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; margin: 10px 0; }
input[type=text], input[type=password] { padding: 6px 8px; border: 1px solid #b6c2d2; border-radius: 5px; font: inherit; }
button { font: inherit; padding: 6px 12px; border-radius: 5px; border: 1px solid #9fb0c6; background: #f3f6fa; cursor: pointer; }
button.main { background: #1f5fae; border-color: #1f5fae; color: #fff; }
table { width: 100%; border-collapse: collapse; font-size: .88rem; margin-top: 8px; }
th, td { text-align: left; padding: 6px 8px; border-bottom: 1px solid #e3e8ef; }
th { color: #56677c; font-weight: 600; }
.on { color: #1b7f3b; font-weight: 600; }
.off { color: #a33; }
.muted { color: #7a8796; }
.error { color: #b3261e; }
.settings { background: #f5f8fc; border-radius: 6px; padding: 8px 10px; }
[hidden] { display: none !important; }`;

const HTML = `
<div class="overlay" id="overlay"></div>
<div class="panel">
  <h2>Users <button id="close">Close</button></h2>
  <div class="row settings">
    <label><input type="checkbox" id="signup"> Allow visitors to create their own user (public sign-up)</label>
    <span class="muted" id="access"></span>
  </div>
  <div class="row">
    <input type="text" id="name" placeholder="New user" autocomplete="off">
    <input type="password" id="password" placeholder="Password (6+)" autocomplete="new-password">
    <button class="main" id="create">Create user</button>
    <span class="error" id="error" hidden></span>
  </div>
  <table>
    <thead><tr><th>User</th><th>Status</th><th>Online</th><th>Last activity</th><th>Address</th><th>Logins</th><th>Created</th><th></th></tr></thead>
    <tbody id="list"></tbody>
  </table>
</div>`;

const API = '/api/auth';

function when(t, now)
{
    if (!t) return '—';
    const s = Math.max(0, now - t);
    if (s < 60) return 'now';
    if (s < 3600) return `${Math.floor(s / 60)} min ago`;
    if (s < 86400) return `${Math.floor(s / 3600)} h ago`;
    return new Date(t * 1000).toLocaleString();
}

export class UsersAdmin extends HTMLElement
{
    constructor()
    {
        super();
        this.attachShadow({ mode: 'open' });
        this.timer = null;
    }

    connectedCallback()
    {
        this.hidden = true;
        this.shadowRoot.innerHTML = `<style>${CSS}</style>${HTML}`;
        const $ = (id) => this.shadowRoot.getElementById(id);
        this.el = { list: $('list'), signup: $('signup'), access: $('access'), name: $('name'), password: $('password'), error: $('error') };
        $('close').addEventListener('click', () => this.close());
        $('overlay').addEventListener('click', () => this.close());
        $('create').addEventListener('click', () => this.create());
        this.el.password.addEventListener('keydown', (e) => { if (e.key === 'Enter') this.create(); });
        this.el.signup.addEventListener('change', () => this.post('settings', { allowSignup: this.el.signup.checked }));
    }

    open()
    {
        this.hidden = false;
        this.load();
        clearInterval(this.timer);
        this.timer = setInterval(() => this.load(), 5000);   // activity: who is online, last request
    }

    close()
    {
        this.hidden = true;
        clearInterval(this.timer);
        this.timer = null;
    }

    async load()
    {
        try
        {
            const r = await fetch(`${API}/users`, { cache: 'no-store' });
            const data = await r.json();
            if (!data.ok) return this.error(data.error || `Error ${r.status}`);
            this.render(data);
        }
        catch { this.error('The server did not answer.'); }
    }

    async post(action, body)
    {
        this.el.error.hidden = true;
        try
        {
            const r = await fetch(`${API}/${action}`, { method: 'POST', cache: 'no-store',
                headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) });
            const data = await r.json();
            if (!data.ok) { this.error(data.error || `Error ${r.status}`); this.load(); return false; }
            this.render(data);
            return true;
        }
        catch { this.error('The server did not answer.'); return false; }
    }

    async create()
    {
        const name = this.el.name.value.trim(), password = this.el.password.value;
        if (!name || !password) return this.error('Fill in the name and the password.');
        if (await this.post('users/create', { name, password })) { this.el.name.value = ''; this.el.password.value = ''; }
    }

    error(text) { this.el.error.textContent = text; this.el.error.hidden = false; }

    render(data)
    {
        this.el.signup.checked = !!data.allowSignup;
        this.el.access.textContent = data.publicAccess ? 'Public access is on in the server configuration: no login is needed to watch.'
                                                       : 'The server asks for login.';
        const now = data.now || Math.floor(Date.now() / 1000);
        this.el.list.innerHTML = '';
        for (const u of data.users || [])
        {
            const tr = document.createElement('tr');
            const cell = (text, cls) => { const td = document.createElement('td'); td.textContent = text; if (cls) td.className = cls; tr.appendChild(td); return td; };
            cell(u.admin ? `${u.name} (administrator)` : u.name);
            cell(u.active ? 'active' : 'disabled', u.active ? 'on' : 'off');
            cell(u.sessions > 0 ? `yes (${u.sessions})` : 'no', u.sessions > 0 ? 'on' : 'muted');
            cell(when(u.lastSeen || u.lastLogin, now));
            cell(u.address || '—', 'muted');
            cell(String(u.logins || 0));
            cell(`${when(u.created, now)}${u.createdBy ? ` · by ${u.createdBy}` : ''}`, 'muted');
            const td = cell('');
            if (!u.admin)
            {
                const b = document.createElement('button');
                b.textContent = u.active ? 'Disable' : 'Enable';
                b.addEventListener('click', () => this.post('users/active', { name: u.name, active: !u.active }));
                td.appendChild(b);
            }
            this.el.list.appendChild(tr);
        }
    }
}

customElements.define('users-admin', UsersAdmin);
