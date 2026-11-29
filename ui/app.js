// Hyper-DERP web UI. Plain JS, no build step, no third-party
// code: the CSP only allows scripts from this origin.
//
// Everything the user typed (peer names, labels) is rendered
// with textContent via el(); nothing goes through innerHTML.
'use strict';

const S = {
  csrf: null,
  status: null,
  route: null,
  timers: [],
};

// -- Helpers -------------------------------------------------

function el(tag, attrs, ...children) {
  const n = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs || {})) {
    if (v === null || v === undefined || v === false) continue;
    if (k === 'class') n.className = v;
    else if (k.startsWith('on')) n.addEventListener(k.slice(2), v);
    else if (v === true) n.setAttribute(k, '');
    else n.setAttribute(k, v);
  }
  for (const c of children.flat()) {
    if (c === null || c === undefined || c === false) continue;
    n.append(c instanceof Node ? c : document.createTextNode(String(c)));
  }
  return n;
}

function fmtBytes(n) {
  const u = ['B', 'KB', 'MB', 'GB', 'TB', 'PB'];
  let i = 0;
  n = Number(n) || 0;
  while (n >= 1000 && i < u.length - 1) { n /= 1000; i++; }
  return (i ? n.toFixed(n < 10 ? 2 : 1) : n) + ' ' + u[i];
}

function fmtBits(n) {
  const u = ['bit/s', 'kbit/s', 'Mbit/s', 'Gbit/s', 'Tbit/s'];
  let i = 0;
  n = Number(n) || 0;
  while (n >= 1000 && i < u.length - 1) { n /= 1000; i++; }
  return (i ? n.toFixed(n < 10 ? 2 : 1) : n) + ' ' + u[i];
}

function fmtDuration(s) {
  s = Math.floor(Number(s) || 0);
  const d = Math.floor(s / 86400);
  const h = Math.floor((s % 86400) / 3600);
  const m = Math.floor((s % 3600) / 60);
  if (d) return `${d}d ${h}h`;
  if (h) return `${h}h ${m}m`;
  if (m) return `${m}m`;
  return `${s}s`;
}

function shortKey(k) {
  return k.length > 20 ? k.slice(0, 12) + '\u2026' + k.slice(-6) : k;
}

function toast(msg, bad) {
  const t = el('div', {class: 'toast' + (bad ? ' bad' : '')}, msg);
  document.body.append(t);
  setTimeout(() => t.remove(), bad ? 6000 : 2500);
}

async function copy(text) {
  try {
    await navigator.clipboard.writeText(text);
    toast('Copied');
  } catch {
    toast('Copy failed: select the text and copy it manually', true);
  }
}

class ApiError extends Error {
  constructor(status, body) {
    super((body && body.message) || `HTTP ${status}`);
    this.status = status;
    this.code = body && body.error;
  }
}

async function api(method, path, body) {
  const opts = {method, headers: {}, credentials: 'same-origin'};
  if (method !== 'GET') opts.headers['X-CSRF-Token'] = S.csrf || '';
  if (body !== undefined) {
    opts.headers['Content-Type'] = 'application/json';
    opts.body = JSON.stringify(body);
  }
  const r = await fetch(path, opts);
  let data = null;
  try { data = await r.json(); } catch { /* empty body */ }
  if (r.status === 401 && path !== '/api/login') {
    S.csrf = null;
    renderLogin();
    throw new ApiError(401, data);
  }
  if (!r.ok) throw new ApiError(r.status, data);
  return data;
}

function act(fn) {
  return async (ev) => {
    if (ev) ev.preventDefault();
    const btn = ev && ev.submitter ? ev.submitter : ev && ev.currentTarget;
    if (btn && btn.tagName === 'BUTTON') btn.disabled = true;
    try {
      await fn(ev);
    } catch (e) {
      if (e.status !== 401) toast(e.message, true);
    } finally {
      if (btn && btn.tagName === 'BUTTON') btn.disabled = false;
    }
  };
}

function every(ms, fn) {
  fn();
  S.timers.push(setInterval(fn, ms));
}

function clearTimers() {
  S.timers.forEach(clearInterval);
  S.timers = [];
}

function isLoopback(host) {
  return host === 'localhost' || host === '::1' || host === '[::1]' ||
    host.startsWith('127.');
}

function relayHost() {
  return (S.status && S.status.public_host) || location.hostname;
}

// -- Theme ---------------------------------------------------

// "dark"/"light" are pinned, "auto" follows the OS. Stored per
// browser; dark is the default, like hyper-derp.dev.
const THEMES = ['dark', 'light', 'auto'];
const THEME_LABEL = {auto: 'Auto', dark: 'Dark', light: 'Light'};

function currentTheme() {
  try {
    const t = localStorage.getItem('hd-theme');
    return THEMES.includes(t) ? t : 'dark';
  } catch {
    return 'dark';
  }
}

function applyTheme(t) {
  if (t === 'auto') delete document.documentElement.dataset.theme;
  else document.documentElement.dataset.theme = t;
}

function themeButton() {
  const b = el('button', {class: 'theme', type: 'button',
    title: 'Colour theme'}, 'Theme: ' + THEME_LABEL[currentTheme()]);
  b.addEventListener('click', () => {
    const next = THEMES[(THEMES.indexOf(currentTheme()) + 1) %
      THEMES.length];
    try { localStorage.setItem('hd-theme', next); } catch { /* private */ }
    applyTheme(next);
    b.textContent = 'Theme: ' + THEME_LABEL[next];
  });
  return b;
}

applyTheme(currentTheme());

// -- Login ---------------------------------------------------

function renderLogin(message) {
  clearTimers();
  const app = document.getElementById('app');
  const pw = el('input', {type: 'password', id: 'pw', autocomplete:
    'current-password', required: true, autofocus: true});
  const err = el('div', {class: 'notice bad', hidden: !message},
    message || '');
  const form = el('form', {onsubmit: act(async () => {
    try {
      const r = await api('POST', '/api/login', {password: pw.value});
      S.csrf = r.csrf;
      route();
    } catch (e) {
      err.textContent = e.message;
      err.hidden = false;
      pw.select();
    }
  })},
  el('div', {class: 'logo-plate'},
    el('img', {src: 'logo.svg', alt: 'Hyper-DERP'})),
  el('p', {class: 'muted'}, 'Sign in to manage this relay.'),
  err,
  el('label', {for: 'pw'}, 'Password', pw),
  el('div', {class: 'hint'},
    'First start? The initial password is printed in the relay\u2019s ',
    'log (look for \u201cweb ui: initial password\u201d).'),
  el('button', {class: 'primary', type: 'submit'}, 'Sign in'));
  app.replaceChildren(el('div', {class: 'login-wrap'},
    el('div', {class: 'login'}, form)));
  pw.focus();
}

// -- Shell ---------------------------------------------------

function tabs() {
  const st = S.status || {};
  const t = [['#/overview', 'Overview']];
  if (st.mode === 'wireguard') {
    t.push(['#/wireguard', 'WireGuard']);
  } else {
    t.push(['#/clients', 'Clients']);
    if (st.hd_enabled) {
      t.push(['#/approvals',
        'Approvals' + (st.hd_pending ? ` (${st.hd_pending})` : '')]);
    }
    t.push(['#/connect', 'Connect Tailscale']);
  }
  t.push(['#/settings', 'Settings']);
  return t;
}

function shell(content) {
  const cur = location.hash || '#/overview';
  const nav = el('nav', {class: 'tabs'}, tabs().map(([href, name]) =>
    el('a', {href, class: cur === href ? 'active' : null}, name)));
  const st = S.status || {};
  const header = el('header', {class: 'top'},
    el('a', {class: 'brand', href: '#/overview', title: 'Overview'},
      el('img', {src: 'logo.svg', alt: 'Hyper-DERP'})),
    nav,
    el('div', {class: 'spacer'}),
    el('span', {class: 'host hide-sm'},
      st.hostname ? `${st.hostname} \u00b7 v${st.version}` : ''),
    themeButton());
  const main = el('main', {}, content);
  document.getElementById('app').replaceChildren(header, main);
  return main;
}

async function refreshStatus() {
  S.status = await api('GET', '/api/status');
  return S.status;
}

// -- Overview ------------------------------------------------

function drawChart(canvas, rx, tx) {
  const dpr = window.devicePixelRatio || 1;
  const w = canvas.clientWidth;
  const h = canvas.clientHeight;
  canvas.width = w * dpr;
  canvas.height = h * dpr;
  const c = canvas.getContext('2d');
  c.scale(dpr, dpr);
  const css = getComputedStyle(document.documentElement);
  const max = Math.max(1, ...rx, ...tx);
  const n = Math.max(rx.length, 2);
  const pad = 4;
  c.strokeStyle = css.getPropertyValue('--border');
  c.lineWidth = 1;
  for (let i = 1; i < 4; i++) {
    const y = Math.round(pad + (h - 2 * pad) * i / 4) + 0.5;
    c.beginPath(); c.moveTo(0, y); c.lineTo(w, y); c.stroke();
  }
  const line = (data, color) => {
    c.strokeStyle = color;
    c.lineWidth = 2;
    c.beginPath();
    data.forEach((v, i) => {
      const x = (w * i) / (n - 1);
      const y = h - pad - ((h - 2 * pad) * v) / max;
      if (i) c.lineTo(x, y); else c.moveTo(x, y);
    });
    c.stroke();
  };
  line(rx, css.getPropertyValue('--rx'));
  line(tx, css.getPropertyValue('--tx'));
  // The axis needs a non-zero top; the reported peak doesn't.
  return Math.max(0, ...rx, ...tx);
}

function card(label, value) {
  return el('div', {class: 'card'},
    el('div', {class: 'label'}, label),
    el('div', {class: 'value'}, value));
}

async function pageOverview() {
  const st = await refreshStatus();
  const cards = el('div', {class: 'cards'});
  const canvas = el('canvas', {class: 'chart'});
  const peak = el('span', {class: 'muted'});
  const now = el('span', {class: 'muted'});
  const notices = el('div');

  const isWg = st.mode === 'wireguard';
  const intro = isWg
    ? 'This relay forwards WireGuard traffic between linked peers ' +
      'that can\u2019t reach each other directly.'
    : 'This relay forwards traffic for Tailscale (DERP) clients that ' +
      'can\u2019t reach each other directly.';

  shell([
    el('h1', {}, 'Overview'),
    el('p', {class: 'lede'}, intro),
    notices,
    cards,
    el('div', {class: 'panel'},
      el('div', {class: 'row'},
        el('h2', {}, 'Traffic, last 5 minutes'),
        el('div', {class: 'spacer'}),
        el('div', {class: 'legend'},
          el('span', {}, el('span', {class: 'sw rx'}), 'received'),
          el('span', {}, el('span', {class: 'sw tx'}), 'forwarded'))),
      canvas,
      el('div', {class: 'row'}, now, el('span', {class: 'muted'},
        '\u00b7'), peak)),
  ]);

  const fill = (s) => {
    const c = [
      card('Status', el('span', {class: 'pill ok'}, 'running')),
      card('Mode', isWg ? 'WireGuard relay' : (s.hd_enabled ?
        'DERP + HD' : 'DERP')),
      card('Uptime', fmtDuration(s.uptime_s)),
      card(isWg ? 'Peers' : 'Connected clients', s.peers_active),
    ];
    if (isWg) {
      c.push(card('Links', s.wg.link_count));
      c.push(card('Fast path', s.wg.xdp_attached ? 'XDP (kernel)' :
        'userspace'));
      c.push(card('Packets forwarded', s.wg.fwd_packets.toLocaleString()));
      c.push(card('Packets dropped', s.wg.drops.toLocaleString()));
    } else {
      c.push(card('Workers', s.workers));
      c.push(card('TLS', s.tls ? 'on (kTLS)' : 'off'));
    }
    c.push(card('Received', fmtBytes(s.rx_bytes)));
    c.push(card('Forwarded', fmtBytes(s.tx_bytes)));
    cards.replaceChildren(...c);

    const n = [];
    if (!isWg && !s.tls) {
      n.push(el('div', {class: 'notice warn'},
        'TLS is off. Tailscale clients only connect to DERP servers over ' +
        'HTTPS, so set tls_cert and tls_key before adding this relay to ' +
        'your tailnet. ', el('a', {href: '#/connect'}, 'How to connect')));
    }
    if (s.hd_pending) {
      n.push(el('div', {class: 'notice warn'},
        `${s.hd_pending} client(s) waiting for approval. `,
        el('a', {href: '#/approvals'}, 'Review')));
    }
    if (isWg && s.wg.peer_count === 0) {
      n.push(el('div', {class: 'notice ok'},
        'No peers yet. ', el('a', {href: '#/wireguard'},
          'Add your first two WireGuard devices'), '.'));
    }
    notices.replaceChildren(...n);
  };
  fill(st);

  every(2000, act(async () => {
    const [s, t] = await Promise.all([
      api('GET', '/api/status'), api('GET', '/api/traffic')]);
    S.status = s;
    fill(s);
    const max = drawChart(canvas, t.rx_bps, t.tx_bps);
    peak.textContent = 'peak ' + fmtBits(max);
    const last = (a) => a.length ? a[a.length - 1] : 0;
    now.textContent = `now ${fmtBits(last(t.rx_bps))} in, ` +
      `${fmtBits(last(t.tx_bps))} out`;
  }));
}

// -- DERP clients --------------------------------------------

async function pageClients() {
  await refreshStatus();
  const body = el('tbody');
  const count = el('span', {class: 'muted'});
  shell([
    el('h1', {}, 'Clients'),
    el('p', {class: 'lede'},
      'Devices currently connected to this relay. Tailscale clients ' +
      'connect on their own once the relay is in your DERP map; each ' +
      'is identified by its node key.'),
    el('div', {class: 'panel'},
      el('div', {class: 'row'}, el('h2', {}, 'Connected'), count),
      el('table', {},
        el('thead', {}, el('tr', {},
          el('th', {}, 'Node key'),
          el('th', {}, 'Protocol'),
          el('th', {class: 'num'}, 'Worker'))),
        body)),
  ]);
  every(3000, act(async () => {
    const {peers} = await api('GET', '/api/derp/peers');
    count.textContent = `${peers.length} connected`;
    body.replaceChildren(...(peers.length ? peers.map((p) =>
      el('tr', {},
        el('td', {class: 'key', title: p.key}, shortKey(p.key)),
        el('td', {}, p.protocol === 'hd' ? 'HD' : 'DERP'),
        el('td', {class: 'num'}, p.worker))) :
      [el('tr', {}, el('td', {colspan: 3, class: 'empty'},
        'No clients connected.'))]));
  }));
}

// -- HD approvals --------------------------------------------

async function pageApprovals() {
  const st = await refreshStatus();
  const body = el('tbody');
  shell([
    el('h1', {}, 'Approvals'),
    el('p', {class: 'lede'},
      'HD clients ask to enroll with this relay. ' +
      (st.hd_enroll_mode === 'auto'
        ? 'Enrollment is automatic; you can still deny or revoke clients here.'
        : 'Enrollment is manual: approve the ones you recognise.')),
    el('div', {class: 'panel'},
      el('table', {},
        el('thead', {}, el('tr', {},
          el('th', {}, 'Client key'),
          el('th', {}, 'State'),
          el('th', {}, 'Connected'),
          el('th', {}, ''))),
        body)),
  ]);
  const load = act(async () => {
    const {peers} = await api('GET', '/api/hd/peers');
    const order = {pending: 0, approved: 1, denied: 2};
    peers.sort((a, b) => order[a.state] - order[b.state]);
    const op = (method, path, msg) => act(async () => {
      await api(method, path);
      toast(msg);
      load();
    });
    body.replaceChildren(...(peers.length ? peers.map((p) => {
      const k = encodeURIComponent(p.key);
      const cls = {pending: 'warn', approved: 'ok', denied: 'bad'}[p.state];
      return el('tr', {},
        el('td', {class: 'key', title: p.key}, shortKey(p.key)),
        el('td', {}, el('span', {class: 'pill ' + cls}, p.state)),
        el('td', {}, p.connected ? 'yes' : 'no'),
        el('td', {class: 'num'},
          p.state === 'pending' ? el('button', {class: 'primary',
            onclick: op('POST', `/api/hd/peers/${k}/approve`,
              'Approved')}, 'Approve') : null,
          p.state === 'pending' ? el('button', {
            onclick: op('POST', `/api/hd/peers/${k}/deny`, 'Denied')},
          'Deny') : null,
          p.state === 'approved' ? el('button', {class: 'danger',
            onclick: (e) => {
              if (confirm('Revoke this client? It will be disconnected ' +
                  'and can\u2019t enroll again.')) {
                return op('DELETE', `/api/hd/peers/${k}`, 'Revoked')(e);
              }
            }}, 'Revoke') : null));
    }) : [el('tr', {}, el('td', {colspan: 4, class: 'empty'},
      'No enrollment requests yet.'))]));
  });
  every(3000, load);
}

// -- Connect Tailscale ---------------------------------------

async function pageConnect() {
  const st = await refreshStatus();
  const host = el('input', {value: relayHost(), spellcheck: 'false'});
  const port = el('input', {type: 'number', value: st.tls ? 443 : st.port,
    min: 1, max: 65535});
  const tsOut = el('pre', {class: 'config'});
  const hsOut = el('pre', {class: 'config'});
  const render = () => {
    const h = host.value.trim() || 'relay.example.com';
    const p = Number(port.value) || 443;
    tsOut.textContent = JSON.stringify({derpMap: {
      OmitDefaultRegions: false,
      Regions: {'900': {
        RegionID: 900, RegionCode: 'hd', RegionName: 'Hyper-DERP',
        Nodes: [{Name: '900a', RegionID: 900, HostName: h,
          DERPPort: p, STUNPort: -1}],
      }},
    }}, null, 2);
    hsOut.textContent = [
      'regions:',
      '  900:',
      '    regionid: 900',
      '    regioncode: hd',
      '    regionname: Hyper-DERP',
      '    nodes:',
      '      - name: 900a',
      '        regionid: 900',
      `        hostname: ${h}`,
      `        derpport: ${p}`,
      '        stunport: -1',
      '        stunonly: false',
    ].join('\n') + '\n';
  };
  host.addEventListener('input', render);
  port.addEventListener('input', render);
  render();

  shell([
    el('h1', {}, 'Connect Tailscale'),
    el('p', {class: 'lede'},
      'Tailscale (and Headscale) clients use DERP relays from the ' +
      'tailnet\u2019s DERP map. Add this relay as a custom region and ' +
      'clients will use it when they can\u2019t connect directly.'),
    isLoopback(relayHost()) ? el('div', {class: 'notice warn'},
      'You opened this UI through localhost, so the hostname below is a ' +
      'loopback address. Enter the relay\u2019s public DNS name (or set ' +
      'web_ui.public_host in the config).') : null,
    st.tls ? null : el('div', {class: 'notice warn'},
      'This relay is running without TLS. Tailscale clients require ' +
      'HTTPS with a certificate valid for the hostname below. Configure ' +
      'tls_cert and tls_key (for example from Let\u2019s Encrypt) first.'),
    el('div', {class: 'panel'},
      el('h2', {}, 'Relay address'),
      el('form', {class: 'grid', onsubmit: (e) => e.preventDefault()},
        el('label', {}, 'Public hostname', host,
          el('div', {class: 'hint'}, 'Must match the TLS certificate.')),
        el('label', {}, 'Port', port,
          el('div', {class: 'hint'},
            `The relay listens on ${st.port}; use the port clients ` +
            'reach, e.g. 443 behind port forwarding.')))),
    el('div', {class: 'panel'},
      el('div', {class: 'row'},
        el('h2', {}, 'Tailscale: tailnet policy file'),
        el('div', {class: 'spacer'}),
        el('button', {onclick: () => copy(tsOut.textContent)}, 'Copy')),
      el('ol', {class: 'steps'},
        el('li', {}, 'Open the Tailscale admin console \u2192 Access ' +
          'controls.'),
        el('li', {}, 'Add the derpMap block below at the top level of ' +
          'the policy file and save.'),
        el('li', {}, 'Run ', el('code', {}, 'tailscale netcheck'),
          ' on a client: the region \u201cHyper-DERP\u201d should be ' +
          'listed with a latency.')),
      tsOut,
      el('div', {class: 'hint'},
        'Set OmitDefaultRegions to true to use only this relay. ' +
        'STUNPort -1 means clients use Tailscale\u2019s STUN servers.')),
    el('div', {class: 'panel'},
      el('div', {class: 'row'},
        el('h2', {}, 'Headscale: DERP map file'),
        el('div', {class: 'spacer'}),
        el('button', {onclick: () => copy(hsOut.textContent)}, 'Copy')),
      el('p', {class: 'muted'},
        'Save as a YAML file, list it under derp.paths in Headscale\u2019s ' +
        'config.yaml, and restart Headscale.'),
      hsOut),
  ]);
}

// -- WireGuard -----------------------------------------------

function wgPeerState(p, freshest) {
  if (!p.last_seen_ns) return ['idle', 'never seen'];
  const age = (freshest - p.last_seen_ns) / 1e9;
  if (age < 180) return ['ok', 'active'];
  return ['idle', `quiet ${fmtDuration(age)}`];
}

// `side` is 1 for the first peer of its link and 2 for the
// second, which picks non-clashing default tunnel addresses.
async function showConfig(name, partner, side) {
  const st = S.status || {};
  const self = side === 2 ? 2 : 1;
  const other = 3 - self;
  const ep = el('input', {value: `${relayHost()}:${st.port || 51820}`,
    spellcheck: 'false'});
  const addr = el('input', {value: `10.99.0.${self}/24`,
    spellcheck: 'false'});
  const allowed = el('input', {value: `10.99.0.${other}/32`,
    spellcheck: 'false', disabled: !partner});
  const out = el('pre', {class: 'config'}, 'Loading\u2026');
  const load = act(async () => {
    const q = new URLSearchParams({endpoint: ep.value.trim(),
      address: addr.value.trim()});
    if (partner) q.set('allowed_ips', allowed.value.trim());
    const r = await api('GET',
      `/api/wg/peers/${encodeURIComponent(name)}/config?${q}`);
    out.textContent = r.config;
  });
  for (const f of [ep, addr, allowed]) f.addEventListener('change', load);
  const dlg = el('dialog', {},
    el('h2', {}, `WireGuard config for \u201c${name}\u201d`),
    partner ? null : el('div', {class: 'notice warn'},
      'This peer isn\u2019t linked yet, so the config has no [Peer] ' +
      'section. Link it first.'),
    isLoopback(relayHost()) ? el('div', {class: 'notice warn'},
      'You opened this UI through localhost, so the relay endpoint below ' +
      'is a loopback address. Replace it with the relay\u2019s public IP ' +
      'or hostname, or set web_ui.public_host in the config.') : null,
    el('p', {class: 'muted'},
      'Save this as the device\u2019s WireGuard config (for example ' +
      '/etc/wireguard/wg0.conf, or import it in the WireGuard app) and ' +
      'replace the PrivateKey comment with the device\u2019s private key.'),
    el('form', {class: 'grid', onsubmit: (e) => e.preventDefault()},
      el('label', {}, 'Relay endpoint', ep),
      el('label', {}, 'This device\u2019s tunnel address', addr),
      el('label', {}, partner ? `${partner}\u2019s tunnel IP` :
        'Other device\u2019s tunnel IP', allowed)),
    out,
    el('div', {class: 'hint'},
      'Use the same two tunnel addresses on both devices, swapped. ' +
      'The defaults are fine unless 10.99.0.0/24 is already in use.'),
    el('div', {class: 'row'},
      el('button', {class: 'primary', onclick: () => copy(out.textContent)},
        'Copy'),
      el('button', {onclick: () => dlg.close()}, 'Close')));
  dlg.addEventListener('close', () => dlg.remove());
  document.body.append(dlg);
  dlg.showModal();
  await load();
}

async function pageWireguard() {
  const st = await refreshStatus();
  const peersBody = el('tbody');
  const linksBody = el('tbody');
  const blockBody = el('tbody');
  const selA = el('select', {required: true});
  const selB = el('select', {required: true});

  const fName = el('input', {name: 'name', required: true,
    pattern: '[A-Za-z0-9_.\\-]+', placeholder: 'alice-laptop'});
  const fEndpoint = el('input', {name: 'endpoint', required: true,
    placeholder: '203.0.113.7:51820'});
  const fLabel = el('input', {name: 'label', placeholder: 'optional'});
  const fKey = el('input', {name: 'pubkey', placeholder: 'optional',
    spellcheck: 'false'});

  const load = act(async () => {
    const [{peers}, {links}, {blocked}] = await Promise.all([
      api('GET', '/api/wg/peers'), api('GET', '/api/wg/links'),
      api('GET', '/api/wg/blocklist')]);
    const freshest = Math.max(0, ...peers.map((p) => p.last_seen_ns));
    const side = {};
    for (const l of links) { side[l.a] = 1; side[l.b] = 2; }
    peersBody.replaceChildren(...(peers.length ? peers.map((p) => {
      const [cls, txt] = wgPeerState(p, freshest);
      return el('tr', {},
        el('td', {}, el('strong', {}, p.name),
          p.label ? el('div', {class: 'muted'}, p.label) : null),
        el('td', {class: 'mono'}, p.endpoint),
        el('td', {}, el('span', {class: 'pill ' + cls}, txt)),
        el('td', {}, p.linked_to || el('span', {class: 'muted'}, '\u2014')),
        el('td', {}, p.has_pubkey
          ? el('span', {class: 'mono', title: p.pubkey},
            p.pubkey.slice(0, 8) + '\u2026')
          : el('button', {onclick: act(async () => {
            const k = prompt(`WireGuard public key of \u201c${p.name}\u201d ` +
              '(from `wg pubkey` or the WireGuard app):');
            if (!k) return;
            await api('PUT',
              `/api/wg/peers/${encodeURIComponent(p.name)}/pubkey`,
              {pubkey: k.trim()});
            toast('Public key saved');
            load();
          })}, 'Set key')),
        el('td', {class: 'num hide-sm'}, fmtBytes(p.rx_bytes)),
        el('td', {class: 'num'},
          el('button', {onclick: () => showConfig(p.name, p.linked_to,
            side[p.name])}, 'Config'),
          el('button', {class: 'danger', onclick: act(async () => {
            if (!confirm(`Remove peer \u201c${p.name}\u201d and its link?`)) {
              return;
            }
            await api('DELETE', `/api/wg/peers/${encodeURIComponent(p.name)}`);
            toast('Peer removed');
            load();
          })}, 'Remove')));
    }) : [el('tr', {}, el('td', {colspan: 7, class: 'empty'},
      'No peers yet. Add the two devices you want to connect below.'))]));

    const unlinked = peers.filter((p) => !p.linked_to).map((p) => p.name);
    for (const sel of [selA, selB]) {
      const prev = sel.value;
      sel.replaceChildren(el('option', {value: ''}, 'choose a peer'),
        ...unlinked.map((n) => el('option', {value: n,
          selected: n === prev}, n)));
    }

    linksBody.replaceChildren(...(links.length ? links.map((l) =>
      el('tr', {},
        el('td', {}, el('strong', {}, l.a), el('span', {class: 'muted'},
          ' \u2194 '), el('strong', {}, l.b)),
        el('td', {class: 'num'}, el('button', {class: 'danger',
          onclick: act(async () => {
            await api('DELETE', `/api/wg/links?a=${encodeURIComponent(l.a)}` +
              `&b=${encodeURIComponent(l.b)}`);
            toast('Link removed');
            load();
          })}, 'Unlink')))) :
      [el('tr', {}, el('td', {colspan: 2, class: 'empty'},
        'No links. Traffic only flows between linked peers.'))]));

    blockBody.replaceChildren(...(blocked.length ? blocked.map((b) =>
      el('tr', {},
        el('td', {class: 'mono'}, b.ip),
        el('td', {class: 'num'}, b.total_strikes),
        el('td', {class: 'num'}, fmtDuration(b.seconds_left)))) :
      [el('tr', {}, el('td', {colspan: 3, class: 'empty'},
        'Nothing blocked.'))]));
  });

  const addPeer = act(async () => {
    await api('POST', '/api/wg/peers', {
      name: fName.value.trim(), endpoint: fEndpoint.value.trim(),
      label: fLabel.value.trim(), pubkey: fKey.value.trim(),
    });
    toast(`Added ${fName.value.trim()}`);
    for (const f of [fName, fEndpoint, fLabel, fKey]) f.value = '';
    load();
  });

  const addLink = act(async () => {
    await api('POST', '/api/wg/links', {a: selA.value, b: selB.value});
    toast('Linked');
    load();
  });

  shell([
    el('h1', {}, 'WireGuard'),
    el('p', {class: 'lede'},
      'Each WireGuard device is a peer. Link two peers and the relay ' +
      'forwards their traffic to each other. The devices run stock ' +
      'WireGuard and point their Endpoint at this relay.'),
    el('div', {class: 'panel'},
      el('h2', {}, 'Getting started'),
      el('ol', {class: 'steps'},
        el('li', {}, 'On each device, set a fixed ',
          el('code', {}, 'ListenPort'),
          ' in its WireGuard config (51820 is fine).'),
        el('li', {}, 'Add each device below with the public IP:port its ' +
          'traffic arrives from. Behind NAT that is the router\u2019s ' +
          'public address and the forwarded port.'),
        el('li', {}, 'Link the two peers.'),
        el('li', {}, 'Click Config on each peer and paste the result into ' +
          'that device\u2019s config, then bring the tunnel up.')),
      el('div', {class: 'hint'},
        `Relay UDP port: ${st.port}. It must be reachable from both ` +
        'devices (open it in the firewall).')),
    el('div', {class: 'panel'},
      el('h2', {}, 'Peers'),
      el('table', {},
        el('thead', {}, el('tr', {},
          el('th', {}, 'Name'), el('th', {}, 'Endpoint'),
          el('th', {}, 'Status'), el('th', {}, 'Linked to'),
          el('th', {}, 'Public key'),
          el('th', {class: 'num hide-sm'}, 'Received'),
          el('th', {}, ''))),
        peersBody)),
    el('div', {class: 'panel'},
      el('h2', {}, 'Add a peer'),
      el('form', {class: 'grid', onsubmit: addPeer},
        el('label', {}, 'Name', fName),
        el('label', {}, 'Endpoint (IP:port)', fEndpoint),
        el('label', {}, 'Label', fLabel),
        el('label', {}, 'WireGuard public key', fKey),
        el('div', {}, el('button', {class: 'primary', type: 'submit'},
          'Add peer'))),
      el('div', {class: 'hint'},
        'Names may use letters, digits, dot, dash and underscore. The ' +
        'public key is optional; with it the relay checks handshakes and ' +
        'follows the device automatically when its IP changes.')),
    el('div', {class: 'panel'},
      el('h2', {}, 'Links'),
      el('table', {}, linksBody),
      el('form', {class: 'grid', onsubmit: addLink},
        el('label', {}, 'Peer', selA),
        el('label', {}, 'Peer', selB),
        el('div', {}, el('button', {class: 'primary', type: 'submit'},
          'Link peers'))),
      el('div', {class: 'hint'}, 'Each peer can be in one link.')),
    el('div', {class: 'panel'},
      el('h2', {}, 'Blocked sources'),
      el('p', {class: 'muted'},
        'Addresses that repeatedly sent forged handshakes are blocked ' +
        'for a while automatically.'),
      el('table', {},
        el('thead', {}, el('tr', {},
          el('th', {}, 'Source IP'), el('th', {class: 'num'}, 'Strikes'),
          el('th', {class: 'num'}, 'Unblocked in'))),
        blockBody)),
  ]);
  every(4000, load);
}

// -- Settings ------------------------------------------------

async function pageSettings() {
  const st = await refreshStatus();
  const cur = el('input', {type: 'password', required: true,
    autocomplete: 'current-password'});
  const next = el('input', {type: 'password', required: true,
    minlength: 10, autocomplete: 'new-password'});
  const again = el('input', {type: 'password', required: true,
    minlength: 10, autocomplete: 'new-password'});
  shell([
    el('h1', {}, 'Settings'),
    el('div', {class: 'panel'},
      el('h2', {}, 'Change password'),
      el('form', {class: 'grid', onsubmit: act(async () => {
        if (next.value !== again.value) {
          throw new Error('The new passwords don\u2019t match');
        }
        const r = await api('POST', '/api/password',
          {current: cur.value, new: next.value});
        for (const f of [cur, next, again]) f.value = '';
        toast(r.persisted ? 'Password changed' :
          'Password changed for this run only (could not save it)',
        !r.persisted);
      })},
      el('label', {}, 'Current password', cur),
      el('label', {}, 'New password', next),
      el('label', {}, 'Repeat new password', again),
      el('div', {}, el('button', {class: 'primary', type: 'submit'},
        'Change password'))),
      el('div', {class: 'hint'},
        'At least 10 characters. Other signed-in browsers are signed out.')),
    el('div', {class: 'panel'},
      el('h2', {}, 'Session'),
      el('button', {onclick: act(async () => {
        await api('POST', '/api/logout');
        S.csrf = null;
        renderLogin();
      })}, 'Sign out')),
    el('div', {class: 'panel'},
      el('h2', {}, 'About'),
      el('table', {}, el('tbody', {},
        el('tr', {}, el('td', {class: 'muted'}, 'Version'),
          el('td', {}, st.version)),
        el('tr', {}, el('td', {class: 'muted'}, 'Host'),
          el('td', {}, st.hostname)),
        el('tr', {}, el('td', {class: 'muted'}, 'Mode'),
          el('td', {}, st.mode)),
        el('tr', {}, el('td', {class: 'muted'}, 'Documentation'),
          el('td', {}, el('a', {href:
            'https://github.com/hyper-derp/Hyper-DERP#readme',
          target: '_blank', rel: 'noopener'}, 'github.com/hyper-derp')))))),
  ]);
}

// -- Router --------------------------------------------------

const PAGES = {
  '#/overview': pageOverview,
  '#/clients': pageClients,
  '#/approvals': pageApprovals,
  '#/connect': pageConnect,
  '#/wireguard': pageWireguard,
  '#/settings': pageSettings,
};

async function route() {
  clearTimers();
  document.querySelectorAll('dialog').forEach((d) => d.remove());
  if (!S.csrf) {
    const s = await api('GET', '/api/session').catch(() => null);
    if (!s || !s.authenticated) return renderLogin();
    S.csrf = s.csrf;
  }
  const page = PAGES[location.hash] || pageOverview;
  try {
    await page();
  } catch (e) {
    if (e.status !== 401) {
      shell(el('div', {class: 'notice bad'},
        'Could not load this page: ' + e.message));
    }
  }
}

window.addEventListener('hashchange', route);
document.addEventListener('DOMContentLoaded', route);
