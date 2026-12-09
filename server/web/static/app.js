/* UPS Lantern fleet UI — console design (design_handoff_ups_ui).
   Vanilla JS: hash routing, per-page render + poll, uPlot charts, SSE live stream. */

const $ = id => document.getElementById(id);
const api = (p, opt) => fetch('/api/v1/admin/' + p, opt).then(async r => {
  if (!r.ok) throw new Error((await r.text()).trim() || `HTTP ${r.status}`);
  const ct = r.headers.get('content-type') || '';
  return ct.includes('json') ? r.json() : r.text();
});
const esc = s => String(s ?? '').replace(/[&<>"]/g,
  c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));

let toastTimer;
function toast(msg) {
  const t = $('toast');
  t.textContent = msg;
  t.style.display = 'block';
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => t.style.display = 'none', 3500);
}

function ago(iso) {
  const s = (Date.now() - new Date(iso).getTime()) / 1000;
  if (s < 0 || isNaN(s)) return '–';
  if (s < 10) return 'just now';
  if (s < 90) return Math.round(s) + ' s';
  if (s < 5400) return Math.round(s / 60) + ' m';
  if (s < 172800) return Math.round(s / 3600) + ' h';
  return Math.round(s / 86400) + ' d';
}
const agoPhrase = iso => { const value = ago(iso); return value === 'just now' || value === '–' ? value : value + ' ago'; };
function fmtUptime(s) {
  if (s == null) return '–';
  if (s < 3600) return Math.floor(s / 60) + ' m';
  if (s < 86400) return Math.floor(s / 3600) + ' h ' + Math.floor(s % 3600 / 60) + ' m';
  return Math.floor(s / 86400) + ' d ' + Math.floor(s % 86400 / 3600) + ' h';
}
function fmtMin(sec) {
  if (sec == null) return '–';
  const m = Math.round(sec / 60);
  return m >= 90 ? Math.round(m / 6) / 10 + ' h' : m + ' min';
}
const kb = v => v == null ? '–' : Math.round(v / 1024) + ' KB';
const mb = v => v == null ? '–' : Math.round(v / 104857.6) / 10 + ' MB';
const r1 = v => Math.round(v * 10) / 10;

const name = d => d.name || d.id;
const live = (d, f) => ['fresh','legacy'].includes(Reliability.freshness(d)) && d.live && d.live[f] !== undefined ? d.live[f] : null;
// online / onbatt / offline
function statusOf(d) {
  const health = Reliability.freshness(d);
  if (health !== 'fresh' && health !== 'legacy') return health;
  return live(d, 'ac_present') === 0 ? 'onbatt' : live(d, 'ac_present') === 1 ? 'online' : 'unknown';
}

function sparkSVG(ys, w, h, color, sw = 1.3, fluid = false) {
  const style = fluid ? ` style="width:100%;height:${h}px"` : '';
  if (!ys || ys.length < 2) return `<svg width="${w}" height="${h}"${style}></svg>`;
  const min = Math.min(...ys), max = Math.max(...ys), span = (max - min) || 1;
  const pts = ys.map((v, i) =>
    `${(i / (ys.length - 1) * w).toFixed(1)},${(h - 2 - (v - min) / span * (h - 4)).toFixed(1)}`).join(' ');
  return `<svg width="${w}" height="${h}" viewBox="0 0 ${w} ${h}" preserveAspectRatio="none"${style}>
    <polyline points="${pts}" fill="none" stroke="${color}" stroke-width="${sw}"/></svg>`;
}

// query helper → {xs, ys} (empty arrays when no data)
async function series(id, metric, seconds, endTs) {
  const end = endTs || Math.floor(Date.now() / 1000);
  const start = end - seconds;
  try {
    const resp = await api(`query?device=${encodeURIComponent(id)}&metric=${metric}&start=${start}&end=${end}`);
    const s = resp?.data?.result?.[0];
    if (!s || !s.values?.length) return { xs: [], ys: [] };
    return { xs: s.values.map(v => +v[0]), ys: s.values.map(v => +v[1]) };
  } catch (e) { return { xs: [], ys: [] }; }
}
const downsample = (ys, n) => {
  if (ys.length <= n) return ys;
  const out = [];
  for (let i = 0; i < n; i++) out.push(ys[Math.floor(i * ys.length / n)]);
  return out;
};

/* ---------- global state ---------- */

const state = {
  page: 'fleet',
  deviceId: null,
  devices: [],
  server: null,             // /admin/status
  liveSecs: 5,              // fleet auto-refresh: 2/5/15/0(off)
  lastUpdated: 0,
  deviceLoadFailed: false,
  drain: {},                // id → {batt, ts, rate}  (%/min while discharging)
  sparks: {},               // id → {t, ys}
  energyToday: {},          // id → {t, wh}
  events: [],
  anMetric: 'output_watts',
  anRange: 21600,
  anLive: true,
  anSelected: null,
  detRange: 3600,
  evFilter: 'all',
  openWifi: false,
};
let plots = [];             // live uPlot instances (destroyed on nav)
let pageTimers = [];        // per-page intervals
let pageGeneration = 0;
let deviceRequest;
let liveFrame = 0;
let sse = null;             // Live page EventSource

function clearPage() {
  pageTimers.forEach(clearInterval);
  pageTimers = [];
  plots.forEach(p => p.destroy());
  plots = [];
  if (sse) { sse.close(); sse = null; }
  cancelAnimationFrame(liveFrame);
  liveFrame = 0;
}
const every = (ms, fn) => { pageTimers.push(setInterval(fn, ms)); };

/* ---------- shared data polling ---------- */

function loadDevices() {
  if (!deviceRequest) {
    deviceRequest = fetchDevices().finally(() => { deviceRequest = null; });
  }
  return deviceRequest;
}

async function fetchDevices() {
  try {
    const devices = await api('devices');
    // battery drain rate tracking (%/min) for on-battery devices
    const now = Date.now();
    for (const d of devices) {
      const b = live(d, 'battery_percent');
      if (b == null || statusOf(d) !== 'onbatt') {
        delete state.drain[d.id];
        continue;
      }
      const prev = state.drain[d.id];
      if (prev && b < prev.batt && now - prev.ts > 5000) {
        state.drain[d.id] = { batt: b, ts: now, rate: (prev.batt - b) / ((now - prev.ts) / 60000) };
      } else if (!prev || b !== prev.batt) {
        state.drain[d.id] = { batt: b, ts: now, rate: prev?.rate };
      }
    }
    state.devices = devices;
    state.lastUpdated = now;
    state.deviceLoadFailed = false;
    updateChrome();
  } catch (e) { state.deviceLoadFailed = true; }
}

async function loadServerStatus() {
  try {
    state.server = await api('status');
    $('brandVer').textContent = 'fleet v' + state.server.version;
  } catch (e) { state.server = null; }
  updateChrome();
}

function updateChrome() {
  const alerts = state.devices.filter(d => statusOf(d) !== 'online').length;
  const badge = $('alertBadge');
  badge.textContent = alerts;
  badge.classList.toggle('hidden', alerts === 0);
  const s = state.server;
  $('sideFoot').innerHTML = s ? `VictoriaMetrics · ${s.vm_ok ? 'ok' : '<span class="warn-text">unreachable</span>'}<br>
    MQTT watch · ${s.mqtt_watch ? 'connected' : 'not configured'}<br>
    Uptime ${fmtUptime(s.uptime_s)}${s.admin_auth === false ? '<br><span class="warn-text">Admin API has no password</span>' : ''}` : '';
}

/* ---------- router ---------- */

function navigate(page, deviceId) {
  location.hash = deviceId ? `#/device/${encodeURIComponent(deviceId)}` : `#/${page}`;
}
function route(event) {
  const h = location.hash.replace(/^#\/?/, '');
  const [p, arg] = h.split('/');
  state.openWifi = p === 'add' && arg === 'wifi';
  clearPage();
  const generation = ++pageGeneration;
  state.deviceId = null;
  if (p === 'device' && arg) {
    try { state.deviceId = decodeURIComponent(arg); } catch (_) { /* malformed route */ }
  }
  state.page = ['fleet', 'live', 'analytics', 'events', 'profiles', 'firmware', 'alerts', 'add'].includes(p) ? p : 'fleet';

  const more = $('mobileMore');
  more.open = false;
  more.classList.toggle('active', Boolean(more.querySelector(`[data-page="${state.page}"]`)));
  document.querySelectorAll('#sideNav a, #tabbar a').forEach(el => {
    const active = el.dataset.page === state.page;
    el.classList.toggle('active', active);
    if (active) el.setAttribute('aria-current', state.deviceId ? 'location' : 'page');
    else el.removeAttribute('aria-current');
  });
  const render = {
    fleet: state.deviceId ? renderDevice : renderFleet,
    live: renderLive, analytics: renderAnalytics, events: renderEvents,
    alerts: renderAlerts, profiles: renderProfiles, firmware: renderFirmware, add: renderAdd,
  }[state.page];
  const content = $('content');
  content.innerHTML = '<p class="muted" role="status">Loading…</p>';
  if (event?.type === 'hashchange') {
    window.scrollTo(0, 0);
    content.focus({ preventScroll: true });
  }
  render().catch(error => {
    if (generation !== pageGeneration) return;
    console.error(error);
    content.innerHTML = '<h1 class="page-title">Page unavailable</h1><p class="muted">Reload the page to try again.</p>';
  });
}
window.addEventListener('hashchange', route);
$('skipLink').onclick = event => {
  event.preventDefault();
  $('content').focus();
};
$('mobileMore').addEventListener('keydown', event => {
  if (event.key === 'Escape' && $('mobileMore').open) {
    $('mobileMore').open = false;
    $('mobileMore').querySelector('summary').focus();
  }
});
document.addEventListener('click', event => {
  const more = $('mobileMore');
  if (!more.contains(event.target) || event.target.closest('a')) more.open = false;
});

/* ================================================================
   Fleet (mockup 1b)
   ================================================================ */

async function renderFleet() {
  const generation = pageGeneration;
  const c = $('content');
  c.innerHTML = `
  <div class="page-head fleet-header">
    <div><h1 class="page-title">Fleet</h1><p class="page-sub" id="fleetSub">Loading devices…</p></div>
    <div class="fleet-controls">
      <label class="visually-hidden" for="liveInterval">Refresh interval</label>
      <select class="input" id="liveInterval">
        <option value="2">Every 2 s</option>
        <option value="5">Every 5 s</option>
        <option value="15">Every 15 s</option>
        <option value="0">Paused</option>
      </select>
      <button class="btn btn-secondary" id="manualRefresh">Refresh now</button>
      <a class="btn btn-primary" href="#/add">Add device</a>
    </div>
  </div>
  <div class="grid-4 card fleet-stats" id="fleetStats"></div>
  <div class="alerts-grid" id="fleetAlerts" style="margin-bottom:16px"></div>
  <h2 class="card-title device-list-title">UPS monitors</h2>
  <div class="card desktop-only fleet-table" role="region" aria-label="UPS devices" tabindex="0">
    <table class="table" id="fleetTable">
      <thead><tr><th scope="col" colspan="2">Device</th><th scope="col">UPS model</th><th scope="col">Power status</th>
        <th scope="col">Load</th><th scope="col">Battery</th><th scope="col">Output</th><th scope="col">1 h trend</th>
        <th scope="col">Firmware</th><th scope="col">Signal</th><th scope="col">Last seen</th></tr></thead>
      <tbody id="fleetRows"><tr><td colspan="11" class="muted">Loading…</td></tr></tbody>
    </table>
  </div>
  <div id="fleetList" class="card">Loading devices…</div>`;
  $('liveInterval').value = state.liveSecs;
  $('liveInterval').onchange = () => {
    state.liveSecs = Number($('liveInterval').value);
    schedFleet();
    if (state.liveSecs) loadDevices().then(paintFleet);
  };
  $('manualRefresh').onclick = async () => {
    await loadDevices();
    if (generation !== pageGeneration) return;
    paintFleet();
    refreshSparks();
    refreshEnergyToday();
  };
  await loadDevices();
  if (generation !== pageGeneration) return;
  paintFleet();
  refreshSparks();
  refreshEnergyToday();
  schedFleet();
}

function schedFleet() {
  pageTimers.forEach(clearInterval);
  pageTimers = [];
  if (state.liveSecs > 0) {
    every(state.liveSecs * 1000, async () => { await loadDevices(); paintFleet(); });
    every(60000, refreshSparks);
    every(60000, refreshEnergyToday);
  }
  every(10000, () => { const el = $('fleetSub'); if (el) paintFleetSub(); });
}

function paintFleetSub() {
  const counts = `${state.devices.filter(d => d.online).length} of ${state.devices.length} monitors connected`;
  const updated = state.lastUpdated ? `Updated ${agoPhrase(state.lastUpdated)}` : 'Loading devices…';
  const status = state.deviceLoadFailed
    ? (state.lastUpdated ? `Fleet refresh failed. Showing data from ${agoPhrase(state.lastUpdated)}.` : 'Could not load devices. Use Refresh now to retry.')
    : updated;
  $('fleetSub').textContent = state.lastUpdated ? `${counts} · ${status}` : status;
}

const renderedMarkup = new WeakMap();
function replaceMarkup(container, html) {
  if (renderedMarkup.get(container) === html) return;
  const focus = container.contains(document.activeElement) ? document.activeElement.getAttribute('href') : null;
  container.innerHTML = html;
  renderedMarkup.set(container, html);
  if (focus) [...container.querySelectorAll('a')].find(link => link.getAttribute('href') === focus)?.focus({ preventScroll: true });
}

const deviceLink = d => `#/device/${encodeURIComponent(d.id)}`;
const fleetStatusLabels = { online: 'On line', onbatt: 'On battery', offline: 'Offline', stale: 'UPS data stale', disconnected: 'UPS disconnected', unknown: 'Power unknown' };

function paintFleet() {
  if (!$('fleetRows')) return;
  paintFleetSub();

  // stat cards
  const on = state.devices.filter(d => d.online);
  const outputs = on.map(d => live(d, 'output_watts')).filter(Number.isFinite);
  const watts = outputs.length ? outputs.reduce((a, b) => a + b, 0) : null;
  const onBatt = state.devices.filter(d => statusOf(d) === 'onbatt');
  const batts = on.map(d => live(d, 'battery_percent')).filter(v => v != null);
  const avgBatt = batts.length ? Math.round(batts.reduce((a, b) => a + b) / batts.length) : null;
  const today = new Date().toDateString();
  const energy = state.devices.map(d => state.energyToday[d.id]).filter(e => e?.day === today);
  const kwh = energy.length ? energy.reduce((a, e) => a + e.wh, 0) / 1000 : null;
  $('fleetStats').innerHTML = `
    <div class="stat"><div class="v-lg">${watts == null ? '–' : watts < 1000 ? Math.round(watts) : r1(watts / 1000)} <span class="unit">${watts >= 1000 ? 'kW' : 'W'}</span></div><div class="k">Fleet output now</div></div>
    <div class="stat"><div class="v-lg">${kwh == null ? '–' : r1(kwh)} <span class="unit">kWh</span></div><div class="k">Energy today</div></div>
    <div class="stat"><div class="v-lg${onBatt.length ? ' warn-text' : ''}" ${onBatt.length ? 'style="color:var(--warn-text)"' : ''}>${onBatt.length}</div><div class="k">On battery</div></div>
    <div class="stat"><div class="v-lg">${avgBatt ?? '–'} <span class="unit">%</span></div><div class="k">Avg battery charge</div></div>`;

  // alert cards
  const cards = [];
  for (const d of onBatt) {
    const runtime = live(d, 'runtime_seconds');
    const w = live(d, 'output_watts');
    const b = live(d, 'battery_percent');
    const rate = state.drain[d.id]?.rate;
    const lost = state.events.find(e => e.device === d.id && /lost|battery/.test(e.kind));
    cards.push(`<div class="alert-card a-warn">
      <div style="min-width:0">
        <div class="fleet-alert-title">
          <a href="${deviceLink(d)}">${esc(name(d))}</a>
          <span class="tag tag-warn">ON BATTERY</span></div>
        <div style="font-size:11.5px;color:var(--text-2);margin-top:3px">
          ${lost ? 'Power lost ' + new Date(lost.ts).toLocaleTimeString() : 'Running on battery'}${rate ? ` · draining ${r1(rate)} %/min` : ''}${w != null ? ` at ${Math.round(w)} W` : ''}</div>
      </div>
      <div style="margin-left:auto;text-align:right;flex:none">
        <div style="font-size:19px;font-weight:600;color:var(--warn-text)">${fmtMin(runtime)}</div>
        <div class="hint">est. runtime${b != null ? ' · batt ' + Math.round(b) + '%' : ''}</div>
      </div></div>`);
  }
  for (const d of state.devices.filter(x => statusOf(x) === 'offline')) {
    cards.push(`<div class="alert-card a-bad">
      <div style="min-width:0">
        <div class="fleet-alert-title">
          <a href="${deviceLink(d)}">${esc(name(d))}</a>
          <span class="tag tag-bad">OFFLINE</span></div>
        <div style="font-size:11.5px;color:var(--text-2);margin-top:3px">
          Last seen ${agoPhrase(d.last_seen)} · fw ${esc(d.fw || '–')} · last RSSI ${d.health?.rssi ? d.health.rssi + ' dBm' : '–'}</div>
      </div>
    </div>`);
  }
  replaceMarkup($('fleetAlerts'), cards.join(''));
  $('fleetAlerts').style.display = cards.length ? '' : 'none';

  // device table
  const rows = state.devices.map(d => {
    const st = statusOf(d);
    const load = live(d, 'load_percent'), batt = live(d, 'battery_percent'), w = live(d, 'output_watts');
    const dot = st === 'online' ? 'dot-ok' : st === 'onbatt' ? 'dot-warn' : 'dot-bad';
    const statusColor = st === 'online' ? 'ok-text' : st === 'onbatt' ? 'warn-text' : 'bad-text';
    const stTxt = `<span class="${statusColor}">${fleetStatusLabels[st] || st}</span>`;
    const spark = state.sparks[d.id]?.ys?.length
      ? sparkSVG(state.sparks[d.id].ys, 76, 18, st === 'onbatt' ? 'oklch(0.78 0.1 80)' : '#968ae0')
      : '';
    const rowCls = st === 'onbatt' ? 'row-warn' : '';
    return `<tr class="${rowCls}">
      <td><span class="dot ${dot}"></span></td>
      <td><a class="device-link" href="${deviceLink(d)}">${esc(name(d))}</a></td>
      <td class="muted">${esc(d.ups?.product || '–')}</td>
      <td>${stTxt}</td>
      <td>${load != null ? Math.round(load) + '%' : '–'}</td>
      <td${st === 'onbatt' ? ' style="color:var(--warn-text)"' : ''}>${batt != null ? Math.round(batt) + '%' + (st === 'onbatt' ? ' ↓' : '') : '–'}</td>
      <td>${w != null ? Math.round(w) + ' W' : '–'}</td>
      <td>${spark}</td>
      <td class="muted">${esc(d.fw || '–')}</td>
      <td class="muted">${d.health?.rssi ? d.health.rssi + ' dBm' : '–'}</td>
      <td class="muted">${ago(d.last_seen)}</td></tr>`;
  });
  const empty = state.deviceLoadFailed
    ? 'No device data available.'
    : 'No devices yet. <a href="#/add">Add your first UPS monitor</a>.';
  replaceMarkup($('fleetRows'), rows.join('') ||
    `<tr><td colspan="11" class="muted">${empty}</td></tr>`);

  const list = state.devices.map(d => {
    const st = statusOf(d);
    const w = live(d, 'output_watts'), load = live(d, 'load_percent'), batt = live(d, 'battery_percent');
    const statusColor = st === 'online' ? 'ok-text' : st === 'onbatt' ? 'warn-text' : 'bad-text';
    const dot = st === 'online' ? 'dot-ok' : st === 'onbatt' ? 'dot-warn' : 'dot-bad';
    return `<a href="${deviceLink(d)}" class="m-row">
      <span class="dot dot-sm ${dot}" aria-hidden="true"></span>
      <span class="m-device"><strong>${esc(name(d))}</strong><span class="hint">${esc(d.ups?.product || '–')}</span></span>
      <span class="m-readings"><span class="${statusColor}">${fleetStatusLabels[st] || st}</span>
        <span class="hint">${st === 'offline' ? `Seen ${agoPhrase(d.last_seen)}` :
          [w != null ? Math.round(w) + ' W' : '', load != null ? Math.round(load) + '% load' : '', batt != null ? Math.round(batt) + '% charge' : ''].filter(Boolean).join(' · ')}</span>
      </span></a>`;
  }).join('');
  replaceMarkup($('fleetList'), list || `<p class="muted">${empty}</p>`);
}

async function refreshSparks() {
  for (const d of state.devices) {
    if (!d.online) continue;
    const s = await series(d.id, 'output_watts', 3600);
    state.sparks[d.id] = { t: Date.now(), ys: downsample(s.ys, 40) };
  }
  if (state.page === 'fleet' && !state.deviceId) paintFleet();
}

async function refreshEnergyToday() {
  const midnight = new Date(); midnight.setHours(0, 0, 0, 0);
  const secs = Math.floor((Date.now() - midnight.getTime()) / 1000);
  for (const d of state.devices) {
    const s = await series(d.id, 'energy_wh', secs);
    if (s.ys.length >= 2) {
      state.energyToday[d.id] = { day: midnight.toDateString(), wh: Math.max(0, s.ys[s.ys.length - 1] - s.ys[0]) };
    }
  }
  if (state.page === 'fleet' && !state.deviceId) paintFleet();
}

/* ================================================================
   Device detail (mockup 2a)
   ================================================================ */

function downloadJSON(value, filename) {
  const url = URL.createObjectURL(new Blob([JSON.stringify(value, null, 2)], {type:'application/json'}));
  const a = document.createElement('a'); a.href=url; a.download=filename; a.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}

async function renderDevice() {
  const id = state.deviceId, path = 'devices/' + encodeURIComponent(id);
  const generation = pageGeneration;
  let info;
  try { info = await api(path); } catch (_) {
    if (generation === pageGeneration) $('content').innerHTML = '<h1 class="page-title">Device unavailable</h1><p class="muted">Reload to retry or return to the <a href="#/fleet">fleet</a>.</p>';
    return;
  }
  if (generation !== pageGeneration) return;
  const d = info.device;
  $('content').innerHTML = `
    <header class="ops-header">
      <a class="back-link" href="#/fleet">Back to fleet</a>
      <div class="device-heading"><h1 class="page-title">${esc(name(d))}</h1><span id="devTag"></span></div>
      <p class="muted">${esc(d.ups?.vendor || '')} ${esc(d.ups?.product || '')}${d.name && d.name !== id ? ' · ' + esc(id) : ''}</p>
    </header>
    <section class="card telemetry-panel">
      <h2 class="card-title">UPS readings</h2>
      <div class="stat-grid" id="measGrid"></div>
      <p id="measAge" class="hint">Loading the latest readings…</p>
    </section>
    <details class="card disclosure">
      <summary>Controls and diagnostics</summary>
      <div class="action-row">
        <button class="btn btn-secondary" id="devTest" disabled>Run self-test</button>
        <button class="btn btn-secondary" id="beepOn" disabled>Enable beeper</button>
        <button class="btn btn-secondary" id="beepOff" disabled>Silence beeper</button>
        <button class="btn btn-secondary" id="devDiag" disabled>Refresh diagnostics</button>
        <a class="btn btn-secondary" href="/api/v1/admin/${path}/support" download>Download support bundle</a>
      </div>
      <h2 class="card-title">Component health</h2><div class="stat-grid" id="healthGrid"></div>
      <h2 class="card-title">NUT server</h2><p id="nutBox" class="hint"></p>
      <h2 class="card-title">Device commands</h2><div id="commandList" aria-live="polite" class="hint">Loading…</div>
    </details>
    <section class="device-history">
      <div class="section-head"><h2 class="card-title">Measurement history</h2><div class="chip-row" id="detRanges" role="group" aria-label="Chart time range"></div></div>
      <div class="grid-2" id="detCharts"></div>
    </section>
    <div class="card"><div class="card-title">Battery health</div><p class="hint">Full-charge runtime compared within a 10 W load band. Runtime is an estimate; this does not measure battery capacity.</p><div id="battHealth">Loading…</div><div class="action-row"><label>Battery installation / replacement date<input class="input" id="batteryDate" type="date" value="${esc((d.battery_installed_at || '').slice(0,10))}"></label><label>Maintenance note<input class="input" id="batteryNote" maxlength="500"></label><button class="btn btn-secondary" id="batterySave">Record replacement</button></div><div id="batteryHistory" class="hint"></div></div>
    <div class="card"><div class="card-title">Configuration</div><div class="grid-4">
    <label>Name<input class="input" id="cfName" value="${esc(d.name || '')}"></label><label>Group<input class="input" id="cfGroup" value="${esc(d.group || '')}"></label><label>Profile<input class="input" id="cfProfile" value="${esc(d.profile || '')}"></label><label>Firmware pin<input class="input" id="cfTarget" value="${esc(d.target_fw || '')}"></label></div>
    <label>Overrides (JSON)<textarea class="input" id="cfOverrides">${esc(JSON.stringify(d.overrides || {},null,2))}</textarea></label>
    <div class="action-row"><button class="btn btn-secondary" id="cfPreview">Preview changes</button><button class="btn btn-primary" id="cfPush" disabled>Apply reviewed changes</button></div><div id="configPreview"></div><p id="configAck" role="status" class="hint"></p></div>
    <div class="card"><div class="card-title">Device identity</div><p id="credentialState" class="hint"></p><div class="action-row"><button class="btn btn-danger-ghost" id="credentialRevoke">Revoke credential</button><button class="btn btn-secondary" id="credentialEnroll">Allow re-enrollment</button><button class="btn btn-danger-ghost" id="devDelete">Remove device</button></div></div>`;
  const cell = (label, value) => `<div class="stat"><div class="v">${esc(value ?? '–')}</div><div class="k">${esc(label)}</div></div>`;
  async function refresh() {
    try {
      await loadDevices();
      if (generation !== pageGeneration) return;
      info = await api(path);
      if (generation !== pageGeneration) return;
      const row = state.devices.find(x=>x.id===id) || info.device, h = row.health || {}, fresh = Reliability.freshness(row);
      const modernHealth = 'ups_attached' in h || 'last_usb_read_age_s' in h;
      const powerState = statusOf(row);
      const tone = powerState === 'online' ? 'tag-ok' : powerState === 'offline' ? 'tag-bad' : 'tag-warn';
      $('devTag').innerHTML = `<span class="tag ${tone}">${fleetStatusLabels[powerState] || powerState}</span>`;
      $('measAge').textContent=`ESP32 check-in ${agoPhrase(row.last_seen)} · UPS data ${fresh==='legacy'?'available (legacy health schema)':fresh} · successful USB read ${h.last_usb_read_age_s == null ? 'not reported' : fmtUptime(h.last_usb_read_age_s) + ' before check-in'}`;
      $('healthGrid').innerHTML=[['ESP32',row.online?'reachable':'offline'],['UPS',fresh==='legacy'?'legacy telemetry':fresh],['MQTT',h.mqtt_connected?'connected':'disconnected'],['History upload',h.upload_healthy===true?'healthy':h.upload_healthy===false?'waiting / failed':'unknown'],['Last upload age',h.last_upload_age_s==null?'unknown':fmtUptime(h.last_upload_age_s)],['Firmware',row.fw],['OTA',(h.ota_state || 'not reported')+(h.ota_rejected?' · rolled back '+h.ota_rejected:'')],['Reset reason',h.reset_reason || 'not reported'],['USB reconnects',modernHealth?h.usb_reconnects:'not reported'],['Buffer',h.buffer_capacity>0?`${h.buffered ?? '–'} / ${h.buffer_capacity}`:`${h.buffered ?? '–'} / unknown`],['Critical records dropped',modernHealth?h.critical_dropped:'not reported'],['Stack headroom',h.stack_min_bytes>0?h.stack_min_bytes+' B'+(h.stack_min_task?' ('+h.stack_min_task+')':''):'unknown'],['Free heap',kb(h.heap_free)],['Wi-Fi RSSI',h.rssi==null?'unknown':h.rssi+' dBm']].map(([l,v])=>cell(l,v)).join('');
      $('measGrid').innerHTML = [
        ['output_watts', 'Output', 'W'], ['battery_percent', 'Battery', '%'],
        ['runtime_seconds', 'Est. runtime', ''], ['load_percent', 'Load', '%'],
        ['input_voltage', 'Input voltage', 'V'], ['battery_voltage', 'Battery voltage', 'V'],
      ].map(([field, label, unit]) => {
        const value = live(row, field);
        return cell(label, value == null ? '–' : field === 'runtime_seconds' ? fmtMin(value) : r1(value) + ' ' + unit);
      }).join('');
      const nutOn = info.effective_config?.nut_enabled;
      $('nutBox').textContent = nutOn === true
        ? `Serving read-only NUT on TCP 3493 at ${d.ip || 'the device LAN address'}. Configure your UPS monitor to use ${id}@${d.ip || 'device-ip'}; authentication ${info.effective_config?.nut_pass ? 'is enabled' : 'is not configured'}.`
        : nutOn === false ? 'NUT is disabled by fleet configuration.' : 'NUT is using the device-local setting; its state is not reported by this firmware.';
      $('configAck').textContent=`Desired revision ${info.config_rev} · reported applied revision ${info.device.applied_config_rev ?? 'unknown'}${info.device.config_error ? ' · '+info.device.config_error : ''}`;
      $('credentialState').textContent='Credential: '+(info.device.credential_state || 'legacy enrollment');
      $('batteryHistory').textContent=(info.device.battery_replacements || []).map(x=>(x.installed_at || '')+' '+(x.note || '')).join(' · ');
      const commands = await api(path+'/commands');
      if (generation !== pageGeneration) return;
      ['devTest','beepOn','beepOff','devDiag'].forEach(key=>$(key).disabled=!modernHealth || !row.online);
      if ($('commandList') && state.deviceId===id) $('commandList').innerHTML=!modernHealth ? 'Update this device firmware to enable acknowledged remote commands.' : (commands || []).slice(-10).reverse().map(x=>`<div class="timeline-row"><span>${esc(x.kind)}</span><strong>${esc(x.state || x.status)}</strong><span>${esc(typeof x.result === 'object' ? JSON.stringify(x.result) : x.result || x.error || '')}</span></div>`).join('') || 'No commands queued.';
    } catch(e) { if (generation === pageGeneration) $('measAge').textContent='Server unavailable — displayed diagnostics may be stale.'; }
  }
  async function command(kind,args={}) {
    try { await api(path+'/commands',{method:'POST',body:JSON.stringify({kind,args})}); toast('Command queued; waiting for device acknowledgment'); refresh(); } catch(e) { toast('Command could not be queued'); }
  }
  $('devTest').onclick=()=>confirm('Run a UPS battery self-test?') && command('self_test',{deep:false});
  $('beepOn').onclick=()=>command('beeper',{enable:true}); $('beepOff').onclick=()=>command('beeper',{enable:false}); $('devDiag').onclick=()=>command('diagnostics');
  $('credentialRevoke').onclick=async()=>{ if(!confirm('Revoke this device credential? Monitoring stops until it is enrolled again.'))return; try{await api(path+'/credentials/revoke',{method:'POST'});refresh();}catch(e){toast('Revoke failed');} };
  $('credentialEnroll').onclick=async()=>{try{await api(path+'/credentials/reset',{method:'POST'});toast('Re-enrollment allowed; re-pair the device using Add device');refresh();}catch(e){toast('Re-enrollment failed');}};
  $('devDelete').onclick=async()=>{if(confirm('Remove this device from the registry?')){await api(path,{method:'DELETE'});navigate('fleet');}};
  let reviewed=null;
  const configBody=()=>({name:$('cfName').value,group:$('cfGroup').value,profile:$('cfProfile').value,target_fw:$('cfTarget').value,overrides:JSON.parse($('cfOverrides').value||'{}')});
  ['cfName','cfGroup','cfProfile','cfTarget','cfOverrides'].forEach(k=>$(k).oninput=()=>{reviewed=null;$('cfPush').disabled=true;});
  $('cfPreview').onclick=async()=>{try{const body=configBody(),p=await api(path+'/config/preview',{method:'POST',body:JSON.stringify(body)}); reviewed=JSON.stringify(body);$('configPreview').innerHTML='<p class="hint">'+(p.reboot_required?'A reboot is required for some changes.':'Changes apply at the next check-in.')+'</p>'+((p.changes||[]).map(x=>`<div class="config-diff"><strong>${esc(x.key)}</strong><span>${esc(JSON.stringify(x.before))} → ${esc(JSON.stringify(x.after))}${x.reboot_required?' · reboot required':''}</span></div>`).join('')||'<p>No effective setting changes.</p>');$('cfPush').disabled=false;}catch(e){toast('Cannot preview: '+(e instanceof SyntaxError?'overrides are not valid JSON':e.message));}};
  $('cfPush').onclick=async()=>{try{if(reviewed!==JSON.stringify(configBody()))return;await api(path+'/config',{method:'POST',body:reviewed});reviewed=null;$('cfPush').disabled=true;toast('Saved; waiting for device acknowledgment');refresh();}catch(e){toast('Configuration save failed: '+e.message);}};
  async function battery(){
    const [runtime,charge,load]=await Promise.all(['runtime_seconds','battery_percent','output_watts'].map(m=>series(id,m,30*86400)));
    if(!$('battHealth') || state.deviceId!==id)return;
    const t=Reliability.batteryTrend(runtime,charge,load,info.device.battery_installed_at);
    $('battHealth').innerHTML=!t || t.days<2 ? '<p class="hint">Insufficient comparable full-charge samples. At least two days in the same load band are needed.</p>' : `<div class="v-lg">${t.percent}% <span class="hint">runtime versus best comparable day</span></div><p class="hint">${t.watts}–${t.watts+10} W · ${t.samples} samples across ${t.days} days · ${t.confidence} confidence · latest ${fmtMin(t.current)}, best ${fmtMin(t.best)}</p>${sparkSVG(t.daily.map(x=>x.runtime),240,48,'#968ae0',1.5,true)}<p class="hint">Battery age, temperature and UPS runtime estimates also affect this trend. Confirm a suspected decline with a self-test.</p>`;
  }
  $('batterySave').onclick=async()=>{try{const installed_at=$('batteryDate').value;if(!installed_at)return toast('Choose an installation date');await api(path+'/battery',{method:'POST',body:JSON.stringify({installed_at,note:$('batteryNote').value})});await refresh();battery();toast('Battery maintenance recorded');}catch(e){toast('Battery history save failed');}};
  refresh(); every(5000,refresh); battery();
  const ranges=[['15m',900],['1h',3600],['6h',21600],['24h',86400],['7d',604800]];
  const rangeEl=$('detRanges');
  rangeEl.innerHTML = ranges.map(([label, seconds]) => `<button class="chip${seconds === state.detRange ? ' active' : ''}" aria-pressed="${seconds === state.detRange}" data-s="${seconds}">${label}</button>`).join('');
  rangeEl.querySelectorAll('.chip').forEach(button => button.onclick = () => {
    state.detRange = Number(button.dataset.s);
    rangeEl.querySelectorAll('.chip').forEach(chip => {
      chip.classList.toggle('active', chip === button);
      chip.setAttribute('aria-pressed', chip === button);
    });
    drawDeviceCharts();
  });
  let chartGeneration = 0;
  async function drawDeviceCharts() {
    const holder = $('detCharts');
    if (!holder || generation !== pageGeneration) return;
    const request = ++chartGeneration;
    plots.forEach(plot => plot.destroy());
    plots = [];
    const charts = [['output_watts','Output power (W)'], ['input_voltage','Input voltage (V)'],
      ['battery_percent','Battery (%)'], ['load_percent','Load (%)']];
    holder.innerHTML = charts.map(([,label]) => `<section class="chart-card">
      <h3 class="ct">${label}</h3><div class="chart-body">Loading…</div>
    </section>`).join('');
    const data = await Promise.all(charts.map(([metric]) => series(id, metric, state.detRange)));
    if (generation !== pageGeneration || request !== chartGeneration) return;
    holder.querySelectorAll('.chart-body').forEach((chart, index) => {
      const {xs, ys} = data[index];
      chart.textContent = '';
      if (!xs.length) {
        chart.textContent = 'No data in this time range.';
        return;
      }
      const color = charts[index][0] === 'battery_percent' ? 'oklch(0.78 0.1 80)' : '#968ae0';
      const plot = mountPlot(uplotOpts(chart.clientWidth, 140, color), [xs, ys], chart);
      plots.push(plot);
    });
  }

  drawDeviceCharts();
}

function mountPlot(options, data, holder) {
  const resize = new ResizeObserver(() => {
    const width = Math.max(holder.clientWidth, 200);
    if (width !== plot.width) plot.setSize({width, height: plot.height});
  });
  options.hooks = {...options.hooks, destroy: [() => resize.disconnect()]};
  const plot = new uPlot(options, data, holder);
  resize.observe(holder);
  return plot;
}

function uplotOpts(w, h, stroke, fill) {
  return {
    width: Math.max(w, 200), height: h,
    series: [{}, { stroke, width: 1.6, fill, spanGaps: true, points: { show: false } }],
    axes: [
      { stroke: '#a1a5ba', grid: { stroke: 'rgba(233,233,237,.06)', width: 1 }, ticks: { show: false }, font: '11px system-ui', size: 28 },
      { stroke: '#a1a5ba', grid: { stroke: 'rgba(233,233,237,.06)', width: 1 }, ticks: { show: false }, font: '11px system-ui', size: 44 },
    ],
    legend: { show: false },
    cursor: { drag: { x: true, y: false } },
  };
}

/* ================================================================
   Analytics (mockup 3a)
   ================================================================ */

const AN_METRICS = [
  ['output_watts', 'Output W', 'Output power'],
  ['battery_percent', 'Battery %', 'Battery charge'],
  ['load_percent', 'Load %', 'Load'],
  ['input_voltage', 'Input V', 'Input voltage'],
  ['energy_wh', 'Energy kWh', 'Energy'],
];
const AN_RANGES = [['1h', 3600], ['6h', 21600], ['24h', 86400], ['7d', 604800], ['30d', 2592000]];
const RANK_COLORS = ['#b5abfc', '#968ae0', '#796cbf', '#9397ab', '#75798c', '#595d6c', '#4c4f5e'];

let analyticsTimer;

async function renderAnalytics() {
  if (analyticsTimer) clearInterval(analyticsTimer);
  analyticsTimer = null;
  const c = $('content');
  c.innerHTML = `
  <header class="ops-header">
    <h1 class="page-title">Analytics</h1>
    <p class="muted">Compare power, battery, and load across your monitors.</p>
  </header>
  <div class="analytics-controls">
    <div class="seg" id="anMetric" role="group" aria-label="Measurement">${AN_METRICS.map(([k, l]) =>
      `<button class="seg-opt${k === state.anMetric ? ' active on-accent-light' : ''}" data-m="${k}" aria-pressed="${k === state.anMetric}">${l}</button>`).join('')}</div>
    <div class="chip-row" id="anRanges" role="group" aria-label="Time range">${AN_RANGES.map(([l, s]) =>
      `<button class="chip${s === state.anRange ? ' active' : ''}" data-s="${s}" aria-pressed="${s === state.anRange}">${l}</button>`).join('')}</div>
    <button class="live-chip${state.anLive ? '' : ' off'}" id="anLive" aria-pressed="${state.anLive}">
      <span class="dot dot-sm ${state.anLive ? 'dot-ok' : 'dot-idle'}" aria-hidden="true"></span>${state.anLive ? 'Auto-refresh on' : 'Auto-refresh off'}</button>
    <span style="margin-left:auto;font-size:11px;color:var(--dim)" id="anCount"></span>
  </div>
  <div class="card" style="margin-bottom:12px">
    <div style="display:flex;align-items:baseline;gap:16px;margin-bottom:8px;flex-wrap:wrap">
      <span class="card-title" id="anTitle"></span>
      <div style="display:flex;gap:14px;font-size:10.5px;color:var(--text-2);flex-wrap:wrap" id="anLegend"></div>
    </div>
    <div id="anOverlay"></div>
  </div>
  <div class="grid-4" id="anMinis" style="margin-bottom:12px"></div>
  <div id="anDrill"></div>`;

  $('anMetric').querySelectorAll('.seg-opt').forEach(b => b.onclick = () => {
    state.anMetric = b.dataset.m; renderAnalytics();
  });
  $('anRanges').querySelectorAll('.chip').forEach(b => b.onclick = () => {
    state.anRange = +b.dataset.s; renderAnalytics();
  });
  $('anLive').onclick = () => { state.anLive = !state.anLive; renderAnalytics(); };

  const overlay = $('anOverlay');
  await loadDevices();
  if ($('anOverlay') !== overlay) return;
  await drawAnalytics();
  if ($('anOverlay') === overlay && state.anLive) {
    analyticsTimer = setInterval(drawAnalytics, 10000);
    pageTimers.push(analyticsTimer);
  }
}

async function drawAnalytics() {
  if (!$('anOverlay')) return;
  const overlay = $('anOverlay');
  const metric = state.anMetric;
  const range = state.anRange;
  const label = AN_METRICS.find(m => m[0] === metric)[2];
  $('anTitle').textContent = `${label} — all devices`;
  $('anCount').textContent = `${state.devices.length} devices`;

  const data = [];
  for (const d of state.devices) {
    const s = await series(d.id, metric, range);
    if ($('anOverlay') !== overlay) return;
    data.push({ d, s, last: s.ys.length ? s.ys[s.ys.length - 1] : null });
  }
  data.sort((a, b) => (b.last ?? -1) - (a.last ?? -1));
  let ci = 0;
  for (const row of data) {
    row.color = statusOf(row.d) === 'onbatt' ? 'oklch(0.78 0.1 80)'
      : RANK_COLORS[Math.min(ci++, RANK_COLORS.length - 1)];
  }

  // legend
  $('anLegend').innerHTML = data.filter(r => r.last != null).map(r =>
    `<span><span style="display:inline-block;width:10px;height:2px;background:${r.color};vertical-align:middle;margin-right:5px"></span>${esc(name(r.d))} ${Math.round(r.last)}</span>`).join('');

  // overlay chart: merge onto a shared time base
  const withData = data.filter(r => r.s.xs.length > 1);
  const holder = $('anOverlay');
  plots.filter(p => p._an).forEach(p => p.destroy());
  plots = plots.filter(p => !p._an);
  holder.innerHTML = '';
  if (!withData.length) {
    holder.innerHTML = '<div class="hint">No data for this range.</div>';
  } else {
    const base = withData.reduce((a, r) => r.s.xs.length > a.s.xs.length ? r : a, withData[0]).s.xs;
    const cols = [base];
    const seriesOpts = [{}];
    for (const r of withData) {
      const map = new Map(r.s.xs.map((x, i) => [x, r.s.ys[i]]));
      cols.push(base.map(x => map.get(x) ?? null));
      seriesOpts.push({ stroke: r.color, width: statusOf(r.d) === 'onbatt' ? 1.8 : 1.4, spanGaps: true, points: { show: false } });
    }
    // power-lost event annotations in range
    const evs = state.events.filter(e => /lost/.test(e.kind) &&
      new Date(e.ts).getTime() / 1000 > base[0]);
    const opts = uplotOpts(holder.clientWidth, 220, '#968ae0');
    opts.series = seriesOpts;
    opts.hooks = {
      draw: [u => {
        const ctx = u.ctx;
        for (const e of evs) {
          const x = u.valToPos(new Date(e.ts).getTime() / 1000, 'x', true);
          if (x < u.bbox.left || x > u.bbox.left + u.bbox.width) continue;
          ctx.save();
          ctx.strokeStyle = 'oklch(0.78 0.1 80)';
          ctx.setLineDash([3, 3]);
          ctx.beginPath(); ctx.moveTo(x, u.bbox.top); ctx.lineTo(x, u.bbox.top + u.bbox.height); ctx.stroke();
          ctx.fillStyle = 'oklch(0.85 0.09 80)';
          ctx.font = '11px system-ui';
          ctx.fillText(`${e.device} → battery ${new Date(e.ts).toLocaleTimeString().slice(0, 5)}`, x + 5, u.bbox.top + 12);
          ctx.restore();
        }
      }],
    };
    const p = mountPlot(opts, cols, holder);
    p._an = true;
    plots.push(p);
  }

  // small multiples
  const focusedDevice = $('anMinis').contains(document.activeElement) ? document.activeElement.dataset.id : null;
  $('anMinis').innerHTML = data.map(r => {
    const st = statusOf(r.d);
    if (st === 'offline' || !r.s.ys.length) {
      return `<div class="mini-card no-data">
        <div style="display:flex;align-items:baseline"><span style="font-size:11.5px;font-weight:600">${esc(name(r.d))}</span>
          <span style="margin-left:auto;font-size:13px;font-weight:600">—</span></div>
        <div style="height:26px;display:flex;align-items:center;font-size:9.5px;color:var(--faint)">no data${st === 'offline' ? ' · offline ' + ago(r.d.last_seen) : ''}</div>
        <div style="font-size:9.5px;color:var(--faint)">last seen ${agoPhrase(r.d.last_seen)}</div></div>`;
    }
    const ys = downsample(r.s.ys, 60);
    const avg = r.s.ys.reduce((a, b) => a + b, 0) / r.s.ys.length;
    const sel = state.anSelected === r.d.id;
    return `<button class="mini-card${sel ? (st === 'onbatt' ? ' selected-warn' : ' selected') : ''}" data-id="${esc(r.d.id)}" aria-pressed="${sel}">
      <div style="display:flex;align-items:baseline"><span style="font-size:11.5px;font-weight:600">${esc(name(r.d))}</span>
        <span style="margin-left:auto;font-size:13px;font-weight:600${st === 'onbatt' ? ';color:var(--warn-text)' : ''}">${Math.round(r.last)}${metric === 'output_watts' ? ' W' : metric === 'input_voltage' ? ' V' : metric === 'energy_wh' ? ' Wh' : '%'}</span></div>
      ${sparkSVG(ys, 260, 26, r.color, 1.3, true)}
      <div style="font-size:9.5px;color:${sel && st === 'onbatt' ? 'var(--warn-text)' : 'var(--faint)'}">${sel ? 'selected — drill-down below' :
        `avg ${Math.round(avg)} · min ${Math.round(Math.min(...r.s.ys))} · max ${Math.round(Math.max(...r.s.ys))}`}</div></button>`;
  }).join('');
  $('anMinis').querySelectorAll('.mini-card[data-id]').forEach(button => {
    if (button.dataset.id === focusedDevice) button.focus({preventScroll:true});
    button.onclick = () => {
      state.anSelected = state.anSelected === button.dataset.id ? null : button.dataset.id;
      drawAnalytics();
    };
  });

  // drill-down
  const drill = $('anDrill');
  const selRow = data.find(r => r.d.id === state.anSelected);
  if (!selRow || !selRow.s.ys.length) { drill.innerHTML = ''; return; }
  const d = selRow.d, s = selRow.s, st = statusOf(d);
  drill.innerHTML = `<div class="card outline-accent">
    <div style="display:flex;align-items:center;gap:10px;margin-bottom:10px;flex-wrap:wrap">
      <span class="card-title">${esc(name(d))}</span>
      ${st === 'onbatt' ? '<span class="tag tag-warn">ON BATTERY</span>' : st === 'offline' ? '<span class="tag tag-bad">OFFLINE</span>' : '<span class="tag tag-ok">ON LINE</span>'}
      <span class="hint">drill-down · same range &amp; metric</span>
      <a class="btn btn-secondary" href="${deviceLink(d)}">Open device</a>
      <button class="btn btn-ghost" style="color:var(--text-2)" id="anClose">✕ Close</button>
    </div>
    <div style="display:flex;gap:16px;flex-wrap:wrap">
      <div id="anDrillChart" class="analytics-drill-chart"></div>
      <div style="flex:none;display:grid;grid-template-columns:1fr 1fr;gap:8px 20px;align-content:center;font-size:11px;color:var(--text-2)">
        <span>now <b style="color:var(--text);font-weight:600">${Math.round(selRow.last)}</b></span>
        <span>avg <b style="color:var(--text);font-weight:600">${Math.round(s.ys.reduce((a, b) => a + b, 0) / s.ys.length)}</b></span>
        <span>min <b style="color:var(--text);font-weight:600">${Math.round(Math.min(...s.ys))}</b></span>
        <span>max <b style="color:var(--text);font-weight:600">${Math.round(Math.max(...s.ys))}</b></span>
        <span>batt <b style="color:${st === 'onbatt' ? 'var(--warn-text)' : 'var(--text)'};font-weight:600">${live(d, 'battery_percent') != null ? Math.round(live(d, 'battery_percent')) + '%' + (st === 'onbatt' ? ' ↓' : '') : '–'}</b></span>
        <span>runtime <b style="color:${st === 'onbatt' ? 'var(--warn-text)' : 'var(--text)'};font-weight:600">${fmtMin(live(d, 'runtime_seconds'))}</b></span>
        <span>samples <b style="color:var(--text);font-weight:600">${s.ys.length.toLocaleString()}</b></span>
        <span>res <b style="color:var(--text);font-weight:600">µs</b></span>
      </div>
    </div></div>`;
  $('anClose').onclick = () => { state.anSelected = null; drawAnalytics(); };
  const holder2 = $('anDrillChart');
  const p2 = mountPlot(
    uplotOpts(holder2.clientWidth, 150,
      st === 'onbatt' ? 'oklch(0.78 0.1 80)' : '#968ae0', 'rgba(150,138,224,.10)'),
    [s.xs, s.ys], holder2);
  p2._an = true;
  plots.push(p2);
}

/* ================================================================
   Events & alerting (mockup 2b)
   ================================================================ */

function kindMeta(kind) {
  const k = kind.toLowerCase();
  if (/lost|brown|overload|imminent|low|alert|coredump|crash/.test(k))
    return { cls: 'kind-warn', cat: /battery|low/.test(k) ? 'battery' : 'power' };
  if (/restored|online|passed|resolved/.test(k))
    return { cls: k.includes('online') ? 'kind-ok' : 'kind-ok', cat: k.includes('online') ? 'device' : 'power' };
  if (/offline/.test(k)) return { cls: 'kind-bad', cat: 'device' };
  if (/battery/.test(k)) return { cls: 'kind-warn', cat: 'battery' };
  return { cls: 'kind-info', cat: 'device' };
}

const eventPageSize = 12;
let visibleEvents = eventPageSize;
let timelineUnavailable = false;

async function renderEvents() {
  $('content').innerHTML = `
    <header class="ops-header">
      <h1 class="page-title">Events</h1>
      <p class="muted">Power changes, outages, and monitor activity.</p>
    </header>
    <div class="events-grid">
      <section class="card">
        <div class="section-head">
          <h2 class="card-title">Timeline</h2>
          <div class="chip-row" id="evChips" role="group" aria-label="Filter events">
            ${[['all','All'],['power','Power'],['battery','Battery'],['device','Device']].map(([key,label]) =>
              `<button class="chip${state.evFilter === key ? ' active' : ''}" data-f="${key}" aria-pressed="${state.evFilter === key}">${label}</button>`).join('')}
          </div>
        </div>
        <div id="evList"><p class="hint">Loading events…</p></div>
        <div class="list-footer">
          <span class="hint" id="evSub" role="status"></span>
          <button class="btn btn-secondary" id="evMore" hidden>Show more</button>
        </div>
      </section>
      <div class="panel-stack">
        <section class="card" id="outages"></section>
        <section class="card">
          <h2 class="card-title">Crash reports</h2>
          <div id="cdList" class="hint">Loading crash reports…</div>
        </section>
        <section class="card">
          <div class="section-head">
            <h2 class="card-title">Server log</h2>
            <div class="chip-row">
              <button class="btn btn-secondary" id="srvLogRefresh">Refresh</button>
              <button class="btn btn-secondary" id="srvLogDownload">Download</button>
            </div>
          </div>
          <pre class="well server-log" id="srvLogBox">Select Refresh to load the log.</pre>
        </section>
      </div>
    </div>`;
  visibleEvents = eventPageSize;
  $('evMore').onclick = event => {
    visibleEvents += eventPageSize;
    paintTimeline();
    if (event.currentTarget.hidden) $('evList').lastElementChild?.querySelector('time')?.focus();
  };
  $('evChips').querySelectorAll('button').forEach(button => button.onclick = () => {
    state.evFilter = button.dataset.f;
    visibleEvents = eventPageSize;
    $('evChips').querySelectorAll('button').forEach(filter => {
      filter.classList.toggle('active', filter === button);
      filter.setAttribute('aria-pressed', filter === button);
    });
    paintTimeline();
  });
  loadDevices().then(paintTimeline);
  loadTimeline();
  loadCoredumps();
  mountOutages();
  every(15000, loadTimeline);
  $('srvLogRefresh').onclick = loadSrvLog;
  $('srvLogDownload').onclick = async () => {
    const t = await loadSrvLog();
    const a = document.createElement('a');
    a.href = URL.createObjectURL(new Blob([t], { type: 'text/plain' }));
    a.download = 'ups-lantern-server-log.txt';
    a.click();
  };
}

async function renderAlerts() {
  $('content').innerHTML = `
    <header class="ops-header">
      <h1 class="page-title">Alerts</h1>
      <p class="muted">Configure where notifications go and check their delivery.</p>
    </header>
    <div class="events-grid">
      <div class="panel-stack">
      <section class="card">
        <div style="display:flex;align-items:baseline;margin-bottom:10px">
          <h2 class="card-title">Notification channels</h2>
          <button class="btn btn-ghost" style="margin-left:auto;font-size:11.5px" id="chCfgToggle" aria-expanded="false" aria-controls="chCfg">Configure channels</button></div>
        <div id="chList" style="display:flex;flex-direction:column;gap:8px;font-size:12px"></div>
        <div class="hint-faint" id="chResult" role="status" style="margin-top:10px"></div>
        <div id="chCfg" class="hidden" style="margin-top:12px;padding-top:12px;border-top:1px solid rgba(233,233,237,.07)">
          <div class="row">
            <div class="field"><label for="alWebhook">Webhook URL (POST JSON)</label><input class="input" id="alWebhook"></div>
            <div class="field"><label for="alNtfy">ntfy topic URL</label><input class="input" id="alNtfy" placeholder="https://ntfy.sh/my-ups"></div>
          </div>
          <div class="row" style="margin-top:8px">
            <div class="field"><label for="alPoToken">Pushover app token</label><input class="input" id="alPoToken"></div>
            <div class="field"><label for="alPoUser">Pushover user key</label><input class="input" id="alPoUser"></div>
          </div>
          <div class="row" style="margin-top:8px">
            <div class="field"><label for="alTgToken">Telegram bot token</label><input class="input" id="alTgToken"></div>
            <div class="field"><label for="alTgChat">Telegram chat ID</label><input class="input" id="alTgChat"></div>
          </div>
          <div class="row" style="margin-top:8px">
            <div class="field"><label for="alSmtpHost">SMTP server</label><input class="input" id="alSmtpHost" placeholder="smtp.example.com" autocomplete="off"></div>
            <div class="field"><label for="alSmtpPort">Port (587 STARTTLS · 465 TLS)</label><input class="input" id="alSmtpPort" type="number" min="1" max="65535" placeholder="587"></div>
          </div>
          <div class="row" style="margin-top:8px">
            <div class="field"><label for="alSmtpUser">SMTP username</label><input class="input" id="alSmtpUser" autocomplete="off"></div>
            <div class="field"><label for="alSmtpPass">SMTP password</label><input class="input" id="alSmtpPass" type="password" autocomplete="new-password"></div>
          </div>
          <div class="row" style="margin-top:8px">
            <div class="field"><label for="alSmtpFrom">From address</label><input class="input" id="alSmtpFrom" placeholder="ups@example.com" autocomplete="off"></div>
            <div class="field"><label for="alSmtpTo">To (comma-separated)</label><input class="input" id="alSmtpTo" placeholder="you@example.com" autocomplete="off"></div>
          </div>
          <div style="display:flex;gap:8px;margin-top:10px">
            <button class="btn btn-primary" id="alSave" disabled>Save channels</button>
          </div>
        </div>
      </section>

        <details class="card disclosure">
          <summary>Notification rules</summary>
          <p class="hint">Rules filter notifications by device and event. Delay and deduplication use seconds. An empty list uses the default rules.</p>
          <label for="alertRulesEditor">Rules (JSON)</label>
          <textarea id="alertRulesEditor" class="input" rows="8" spellcheck="false" aria-describedby="ruleExample" disabled></textarea>
          <details class="rule-example"><summary>Example rule</summary><pre class="well" id="ruleExample">[{"device":"","kinds":["device_offline"],"delay_seconds":60,"dedup_seconds":300,"enabled":true}]</pre></details>
          <button id="alertRulesSave" class="btn btn-primary" disabled>Save notification rules</button>
        </details>
      </div>
      <section class="card">
        <h2 class="card-title">Delivery history</h2>
        <div id="deliveryHistory" class="hint">Loading delivery history…</div>
      </section>
    </div>`;
  $('chCfgToggle').onclick = event => {
    const open = !$('chCfg').classList.toggle('hidden');
    event.currentTarget.setAttribute('aria-expanded', open);
  };
  $('alertRulesSave').onclick = saveAlertRules;
  loadChannels();
  loadDeliveryHistory();
  every(15000, loadDeliveryHistory);
  $('alSave').onclick = async () => {
    try {
      await api('alerts', { method: 'POST', body: JSON.stringify({
        webhook_url: $('alWebhook').value.trim(), ntfy_url: $('alNtfy').value.trim(),
        pushover_token: $('alPoToken').value.trim(), pushover_user: $('alPoUser').value.trim(),
        telegram_token: $('alTgToken').value.trim(), telegram_chat: $('alTgChat').value.trim(),
        smtp_host: $('alSmtpHost').value.trim(), smtp_port: parseInt($('alSmtpPort').value, 10) || 0,
        smtp_user: $('alSmtpUser').value.trim(), smtp_pass: $('alSmtpPass').value,
        smtp_from: $('alSmtpFrom').value.trim(), smtp_to: $('alSmtpTo').value.trim(),
        rules: alertRules,
      })});
      toast('Alert channels saved');
      loadChannels();
    } catch (e) { toast('Save failed: ' + e.message); }
  };
}

async function loadTimeline() {
  try {
    state.events = (await api('events?limit=300')) || [];
    timelineUnavailable = false;
  } catch (e) { timelineUnavailable = true; }
  paintTimeline();
}

function paintTimeline() {
  const el = $('evList');
  if (!el) return;
  const list = state.events.filter(event =>
    state.evFilter === 'all' || kindMeta(event.kind).cat === state.evFilter);
  const shown = Math.min(list.length, visibleEvents);
  $('evSub').textContent = timelineUnavailable
    ? 'Event history could not be refreshed.'
    : (shown ? `Showing ${shown} of ${list.length} recent events` : '');
  $('evMore').hidden = shown === list.length;
  const html = list.slice(0, shown).map(event => {
    const meta = kindMeta(event.kind);
    const date = new Date(event.ts);
    const sameDay = date.toDateString() === new Date().toDateString();
    const time = sameDay ? date.toLocaleTimeString() : date.toLocaleDateString();
    const device = state.devices.find(d => d.id === event.device);
    return `<div class="timeline-row">
      <time class="ev-time" tabindex="-1" datetime="${esc(event.ts)}" title="${esc(date.toLocaleString())}">${esc(time)}</time>
      <span class="ev-dev">${device ? `<a href="${deviceLink(device)}">${esc(name(device))}</a>` : esc(event.device)}</span>
      <span class="ev-kind ${meta.cls}">${esc(event.kind.replaceAll('_', ' '))}</span>
      ${event.detail ? `<span class="ev-detail muted">${esc(event.detail)}</span>` : ''}
    </div>`;
  }).join('') || `<p class="hint">${timelineUnavailable ? 'Event history is unavailable.' : state.evFilter === 'all' ? 'No events recorded yet.' : 'No events match this filter.'}</p>`;
  replaceMarkup(el, html);
}

async function loadChannels() {
  const el = $('chList');
  const cfg = await api('alerts').catch(() => null);
  if (!el?.isConnected) return;
  if (!cfg) { el.innerHTML = '<span class="hint">Alerting unavailable.</span>'; return; }
  alertRules = cfg.rules || [];
  if ($('alertRulesEditor').disabled) {
    $('alertRulesEditor').value = JSON.stringify(alertRules, null, 2);
    $('alertRulesEditor').disabled = false;
    $('alertRulesSave').disabled = false;
  }
  $('alSave').disabled = false;
  $('alWebhook').value = cfg.webhook_url || '';
  $('alNtfy').value = cfg.ntfy_url || '';
  $('alPoToken').value = cfg.pushover_token || '';
  $('alPoUser').value = cfg.pushover_user || '';
  $('alTgToken').value = cfg.telegram_token || '';
  $('alTgChat').value = cfg.telegram_chat || '';
  $('alSmtpHost').value = cfg.smtp_host || '';
  $('alSmtpPort').value = cfg.smtp_port || '';
  $('alSmtpUser').value = cfg.smtp_user || '';
  $('alSmtpPass').value = cfg.smtp_pass || '';
  $('alSmtpFrom').value = cfg.smtp_from || '';
  $('alSmtpTo').value = cfg.smtp_to || '';
  const chans = [
    ['ntfy', cfg.ntfy_url],
    ['Telegram', cfg.telegram_token && cfg.telegram_chat],
    ['Webhook', cfg.webhook_url],
    ['Pushover', cfg.pushover_token && cfg.pushover_user],
    ['Email', cfg.smtp_host && cfg.smtp_from && cfg.smtp_to],
  ];
  el.innerHTML = chans.map(([label, on]) => `
    <div class="channel-row">
      <span class="dot ${on ? 'dot-ok' : 'dot-idle'}" aria-hidden="true"></span>
      <strong>${label}</strong>
      <span class="muted">${on ? 'Configured' : 'Not configured'}</span>
    </div>`).join('') + (chans.some(([, on]) => on)
      ? '<button class="btn btn-secondary" id="testChannels">Test all channels</button>' : '');
  const testButton = $('testChannels');
  if (testButton) testButton.onclick = async () => {
    $('chResult').textContent = 'sending test to all configured channels…';
    try {
      const res = await api('alerts/test', { method: 'POST' });
      $('chResult').textContent = Object.keys(res).length
        ? Object.entries(res).map(([k, v]) => `${k}: ${v}`).join(' · ')
        : 'no channels configured';
    } catch (e) { $('chResult').textContent = 'test failed'; }
  };
}

async function loadCoredumps() {
  const cds = await api('coredumps').catch(() => []);
  const el = $('cdList');
  if (!el) return;
  el.innerHTML = (cds || []).map(c =>
    `<div style="padding:4px 0;font-size:12px">
      <a href="/api/v1/admin/coredumps/${encodeURIComponent(c.name)}" class="mono">${esc(c.name)}</a>
      <span class="hint">${Math.round(c.size / 1024)} KB · ${new Date(c.time).toLocaleString()}</span></div>`).join('')
    || 'No crash reports — that’s a good thing.';
}

async function loadSrvLog() {
  try {
    const t = await fetch('/api/v1/admin/logs').then(r => r.text());
    const box = $('srvLogBox');
    box.textContent = t || '(log empty)';
    box.scrollTop = box.scrollHeight;
    return t;
  } catch (e) { toast('Log fetch failed'); return ''; }
}

/* ================================================================
   Profiles (mockup 5a)
   ================================================================ */

function settingChips(settings) {
  const chips = [];
  const s = settings || {};
  if (s.mqtt_uri) chips.push('MQTT configured');
  if (s.upload_mode !== undefined) chips.push('upload: ' + (['realtime', 'batched', 'auto'][s.upload_mode] || s.upload_mode));
  if (s.nut_enabled !== undefined) chips.push('NUT: ' + (s.nut_enabled ? 'on' : 'off'));
  if (s.hid_poll_ms) chips.push('poll: ' + s.hid_poll_ms + ' ms');
  if (s.batch_interval_s) chips.push('batch: ' + s.batch_interval_s + ' s');
  if (s.spill_to_flash) chips.push('spill to flash: on');
  if (s.wifi_tx_dbm !== undefined) chips.push('TX: ' + (s.wifi_tx_dbm === 0 ? 'auto' : s.wifi_tx_dbm + ' dBm'));
  const extra = Object.keys(s).filter(key =>
    !['mqtt_uri', 'upload_mode', 'nut_enabled', 'hid_poll_ms', 'batch_interval_s', 'spill_to_flash', 'wifi_tx_dbm'].includes(key)).length;
  if (extra) chips.push(`${extra} additional setting${extra === 1 ? '' : 's'}`);
  return chips;
}

let profEditing = null; // profile name being edited (null = closed)

async function renderProfiles() {
  const c = $('content');
  c.innerHTML = `
  <header class="ops-header">
    <div class="section-head"><h1 class="page-title">Profiles</h1>
      <button class="btn btn-primary" id="profNew" aria-expanded="false" aria-controls="profCreate">New profile</button>
    </div>
    <p class="muted">Share settings across monitors. Per-device overrides take priority.</p>
  </header>
  <form class="card profile-create" id="profCreate" hidden>
    <div class="section-head"><h2 class="card-title">Create a profile</h2><button type="button" class="btn btn-secondary" id="profCancel">Cancel</button></div>
    <label for="profName">Profile name</label>
    <input class="input" id="profName" required>
    <p class="hint" id="profCopyHelp"></p>
    <button class="btn btn-primary" type="submit">Create profile</button>
  </form>
  <div id="profCards" class="profile-grid"><p class="hint">Loading profiles…</p></div>
  <div id="profEditor"></div>`;

  const cardsContainer = $('profCards');
  const profs = await api('profiles').catch(() => null);
  await loadDevices();
  if ($('profCards') !== cardsContainer) return;
  const byProfile = n => state.devices.filter(d => d.profile === n);

  const cards = (profs || []).map(p => {
    const devs = byProfile(p.name);
    const editing = profEditing === p.name;
    return `<div class="card${editing ? ' outline-accent' : ''}" style="margin:0">
      <div style="display:flex;align-items:center;gap:8px;margin-bottom:2px">
        <span style="font-size:13.5px;font-weight:600">${esc(p.name)}</span>
        <span class="tag ${devs.length ? 'tag-accent' : 'tag-neutral'}">${devs.length} DEVICE${devs.length === 1 ? '' : 'S'}</span>
        <button class="btn btn-ghost" style="margin-left:auto;font-size:11.5px" data-edit="${esc(p.name)}">${editing ? 'Editing ↓' : 'Edit'}</button>
      </div>
      <div style="font-size:11px;color:var(--dim);margin-bottom:10px">${devs.length ? 'assigned to ' + devs.map(d => esc(name(d))).join(', ') : 'no devices assigned yet'}</div>
      <div style="display:flex;flex-wrap:wrap;gap:5px;font-size:10.5px">
        ${settingChips(p.settings).map(ch => `<span class="pill-neutral">${esc(ch)}</span>`).join('') || '<span class="hint">no settings yet</span>'}
      </div></div>`;
  });
  cardsContainer.innerHTML = cards.join('') || `<div class="card"><p class="hint">${profs ? 'No profiles yet.' : 'Profiles are unavailable.'}</p></div>`;
  const create = $('profCreate');
  const nameInput = $('profName');
  const profileButton = $('profNew');
  const base = profs?.[0];
  $('profCopyHelp').textContent = base ? `This profile starts with settings from ${base.name}.` : 'Set the profile options after creating it.';
  function toggleCreate(open) {
    create.hidden = !open;
    profileButton.setAttribute('aria-expanded', open);
    if (open) nameInput.focus();
    else profileButton.focus();
  }
  profileButton.disabled = !profs;
  profileButton.onclick = () => toggleCreate(create.hidden);
  $('profCancel').onclick = () => toggleCreate(false);
  create.onsubmit = async event => {
    event.preventDefault();
    const profile = nameInput.value.trim();
    if (!profile || profs.some(item => item.name === profile)) return toast('Enter a new profile name.');
    const button = create.querySelector('[type=submit]');
    button.disabled = true;
    try {
      await api('profiles', { method:'POST', body:JSON.stringify({name:profile, settings:{...base?.settings}}) });
      if (!create.isConnected) return;
      profEditing = profile;
      renderProfiles();
    } catch (e) {
      toast('Could not create the profile: ' + e.message);
      button.disabled = false;
    }
  };
  document.querySelectorAll('[data-edit]').forEach(button => button.onclick = () => {
    profEditing = profEditing === button.dataset.edit ? null : button.dataset.edit;
    renderProfiles();
  });

  // editor
  const ed = $('profEditor');
  const p = (profs || []).find(x => x.name === profEditing);
  if (!p) { ed.innerHTML = ''; return; }
  const s = p.settings || {};
  const devs = byProfile(p.name);
  const upMode = s.upload_mode ?? '';
  ed.innerHTML = `<div class="card">
    <div style="display:flex;align-items:baseline;gap:10px;margin-bottom:12px">
      <span class="card-title">Editing "${esc(p.name)}"</span>
        <a href="#" style="margin-left:auto;font-size:11px" id="profAdv">Advanced: edit as JSON</a></div>
    <div class="grid-4" style="gap:10px">
      <div class="field"><label>MQTT broker</label><input class="input" id="peMqtt" value="${esc(s.mqtt_uri || '')}" placeholder="mqtt://10.0.0.5:1883"></div>
      <div class="field"><label>Upload mode</label>
        <div class="seg seg-full" id="peUpload">
          ${['Realtime', 'Batched', 'Auto'].map((l, i) =>
            `<button class="seg-opt${upMode === i ? ' active' : ''}" data-v="${i}">${l}</button>`).join('')}
        </div></div>
      <div class="field"><label>HID poll interval (ms)</label><input class="input" id="pePoll" value="${esc(s.hid_poll_ms ?? '')}" placeholder="500"></div>
      <div class="field"><label>NUT server</label>
        <div class="seg seg-full" id="peNut">
          <button class="seg-opt${s.nut_enabled === true ? ' active' : ''}" data-v="1">On</button>
          <button class="seg-opt${s.nut_enabled === false ? ' active' : ''}" data-v="0">Off</button>
        </div></div>
    </div>
    <div class="field hidden" style="margin-top:10px" id="peJsonWrap"><label>Settings (JSON — device config keys)</label>
      <textarea class="input" id="peJson">${esc(JSON.stringify(s, null, 2))}</textarea></div>
    <div style="display:flex;align-items:center;gap:12px;margin-top:12px;flex-wrap:wrap">
      <button class="btn btn-primary" id="peSave">Save &amp; push to ${devs.length} device${devs.length === 1 ? '' : 's'}</button>
      <span style="font-size:11px;color:var(--dim)">Saving bumps the revision — assigned devices normally apply it within 15 s.
        Devices with their own override for a field keep it.</span>
    </div>
    <div style="display:flex;gap:6px;margin-top:12px;font-size:10.5px;color:var(--text-2);align-items:center;flex-wrap:wrap">
      <span style="color:var(--dim);flex:none">Assigned:</span>
      ${devs.map(d => {
        const n = Object.keys(d.overrides || {}).length;
        return `<span class="pill-neutral" style="padding:2px 9px;border-radius:6px">${esc(name(d))}${n ? ` <b style="color:var(--accent-light);font-weight:500">·${n} override${n === 1 ? '' : 's'}</b>` : ''}</span>`;
      }).join('') || '<span class="hint">Assign devices from their device page (Profile field).</span>'}
    </div></div>`;

  let peUploadV = upMode === '' ? null : upMode;
  let peNutV = s.nut_enabled === undefined ? null : (s.nut_enabled ? 1 : 0);
  $('peUpload').querySelectorAll('.seg-opt').forEach(b => b.onclick = () => {
    peUploadV = peUploadV === +b.dataset.v ? null : +b.dataset.v;
    $('peUpload').querySelectorAll('.seg-opt').forEach(x => x.classList.toggle('active', +x.dataset.v === peUploadV));
  });
  $('peNut').querySelectorAll('.seg-opt').forEach(b => b.onclick = () => {
    peNutV = peNutV === +b.dataset.v ? null : +b.dataset.v;
    $('peNut').querySelectorAll('.seg-opt').forEach(x => x.classList.toggle('active', +x.dataset.v === peNutV));
  });
  $('profAdv').onclick = e => { e.preventDefault(); $('peJsonWrap').classList.toggle('hidden'); };
  $('peSave').onclick = async () => {
    let settings;
    if (!$('peJsonWrap').classList.contains('hidden')) {
      try { settings = JSON.parse($('peJson').value || '{}'); }
      catch (e) { return toast('Settings JSON is invalid'); }
    } else {
      settings = { ...s };
      const m = $('peMqtt').value.trim();
      if (m) settings.mqtt_uri = m; else delete settings.mqtt_uri;
      if (peUploadV != null) settings.upload_mode = peUploadV; else delete settings.upload_mode;
      const poll = parseInt($('pePoll').value, 10);
      if (poll) settings.hid_poll_ms = poll; else delete settings.hid_poll_ms;
      if (peNutV != null) settings.nut_enabled = !!peNutV; else delete settings.nut_enabled;
    }
    try {
      await api('profiles', { method: 'POST', body: JSON.stringify({ name: p.name, settings }) });
      toast(`Saved — ${devs.length} device${devs.length === 1 ? '' : 's'} update within a minute`);
      renderProfiles();
    } catch (e) { toast('Save failed: ' + e.message); }
  };
}

/* ================================================================
   Firmware (mockup 2c)
   ================================================================ */

async function renderFirmware() {
  const c = $('content');
  c.innerHTML = `
  <header class="ops-header">
    <h1 class="page-title">Firmware</h1>
    <p class="muted" id="fwSub">Loading rollout status…</p>
  </header>
  <div class="events-grid" id="fwGrid">
    <section class="card">
      <h2 class="card-title" id="roTitle">Rollout</h2>
      <div id="roBody" class="rollout-summary"></div>
      <div class="rollout-form">
        <label for="rolloutSel">Firmware version</label>
        <select class="input" id="rolloutSel"></select>
        <fieldset class="canary-picker" aria-describedby="canaryHelp">
          <legend>Canary monitors</legend>
          <p class="hint" id="canaryHelp">Choose monitors to update before promoting to the fleet.</p>
          <div id="rolloutCanaries"></div>
        </fieldset>
        <div class="chip-row">
          <button class="btn btn-primary" id="rolloutSet" disabled>Start canary rollout</button>
          <button class="btn btn-secondary" id="rolloutPromote" disabled>Promote to fleet</button>
        </div>
      </div>
    </section>
    <div class="panel-stack">
      <section class="card">
        <h2 class="card-title">Firmware library</h2>
        <div id="fwList" class="version-list"><p class="hint">Loading versions…</p></div>
        <details class="version-history" id="fwHistory" hidden>
          <summary>Older versions</summary>
          <div id="fwOlder" class="version-list"></div>
        </details>
      </section>
      <details class="card disclosure">
        <summary>Upload firmware</summary>
        <div class="firmware-upload">
          <label for="fwVersion">Version</label>
          <input class="input" id="fwVersion" placeholder="0.4.2">
          <label for="fwFileName">Image type</label>
          <select class="input" id="fwFileName">
            <option value="ups_monitor.bin">OTA application</option>
            <option value="bootloader.bin">Bootloader</option>
            <option value="partition-table.bin">Partition table</option>
            <option value="ota_data_initial.bin">Initial OTA data</option>
            <option value="merged.bin">Full factory image</option>
          </select>
          <input id="fwFile" type="file" accept=".bin" class="hidden">
          <div class="chip-row">
            <button class="btn btn-secondary" id="fwChoose">Choose binary</button>
            <button class="btn btn-primary" id="fwUpload">Upload</button>
          </div>
          <p class="hint" id="fwChosen" role="status"></p>
        </div>
      </details>
    </div>
  </div>`;

  const page = $('fwGrid');
  let rolloutDirty = false;
  const canaries = () => [...$('rolloutCanaries').querySelectorAll('input:checked')].map(input => input.value);
  const updateStart = () => { $('rolloutSet').disabled = !$('rolloutSel').value || !canaries().length; };
  const onSelection = () => { rolloutDirty = true; updateStart(); };
  $('rolloutSel').onchange = onSelection;
  $('rolloutCanaries').onchange = onSelection;

  $('fwChoose').onclick = () => $('fwFile').click();
  $('fwFile').onchange = () => {
    $('fwChosen').textContent = $('fwFile').files[0] ? $('fwFile').files[0].name : '';
  };
  $('fwUpload').onclick = async () => {
    const version = $('fwVersion').value.trim();
    const file = $('fwFile').files[0];
    if (!version || !file) return toast('Version and file required');
    try {
      const r = await fetch(`/api/v1/admin/firmware?version=${encodeURIComponent(version)}&file=${encodeURIComponent($('fwFileName').value)}`,
        { method: 'POST', body: file });
      if (!r.ok) throw new Error((await r.text()).trim() || `HTTP ${r.status}`);
      toast(`Uploaded ${$('fwFileName').value} as ${version}`);
      loadFw();
    } catch (e) { toast('Upload failed: ' + e.message); }
  };
  $('rolloutSet').onclick = async () => {
    try {
      const selection = canaries();
      await api('rollout', { method: 'POST', body: JSON.stringify({ version: $('rolloutSel').value, canaries: selection }) });
      toast('Rollout saved — monitor canary health before promotion');
      rolloutDirty = false;
      loadFw();
    } catch (e) { toast(`Rollout failed: ${e.message}`); }
  };

  $('rolloutPromote').onclick = async () => { try { await api('rollout/promote', {method:'POST'}); toast('Rollout promoted'); loadFw(); } catch(e) { toast('Promotion blocked: verify all canaries are healthy'); } };

  async function loadFw() {
    await loadDevices();
    const resp = await api('firmware').catch(() => null);
    if (!page.isConnected) return;
    if (!resp) {
      $('fwSub').textContent = 'Could not load firmware. Retrying…';
      return;
    }
    const fws = resp.firmware || [];
    const rollout = await api('rollout').catch(() => ({version:resp.rollout || '',phase:'unknown'}));
    if (!page.isConnected) return;
    const target = rollout.version || '';
    $('rolloutPromote').disabled = rollout.phase !== 'canary';
    const selectedVersion = rolloutDirty ? $('rolloutSel').value : (rollout.version || '');
    const selectedCanaries = new Set(rolloutDirty
      ? canaries()
      : (rollout.canaries || []));
    $('fwSub').textContent = 'Manage images and stage updates before sending them to the fleet.';
    const countOn = v => state.devices.filter(d => d.fw === v).length;
    const versionLine = f => `<div class="version-row">
      <strong>${esc(f.version)}</strong>
      ${f.rollout ? '<span class="tag tag-accent">Rollout target</span>' : ''}
      <span class="hint">${r1(f.size / 1048576)} MB${countOn(f.version) ? ` · ${countOn(f.version)} monitors` : ''}</span>
    </div>`;
    $('fwList').innerHTML = fws.slice(0, 4).map(versionLine).join('') || '<p class="hint">No firmware uploaded yet.</p>';
    $('fwHistory').hidden = fws.length <= 4;
    $('fwOlder').innerHTML = fws.slice(4).map(versionLine).join('');
    const versionSelect = $('rolloutSel');
    if (document.activeElement !== versionSelect) {
      versionSelect.innerHTML = '<option value="">Choose a version</option>' +
        fws.map(f => `<option value="${esc(f.version)}">${esc(f.version)}</option>`).join('');
      if ([...versionSelect.options].some(option => option.value === selectedVersion)) versionSelect.value = selectedVersion;
    }
    const picker = $('rolloutCanaries');
    if (!picker.contains(document.activeElement)) picker.innerHTML = state.devices.map(d =>
      `<label class="canary-option"><input type="checkbox" value="${esc(d.id)}"${selectedCanaries.has(d.id) ? ' checked' : ''}>
        <span>${esc(name(d))}<span class="hint">${d.online ? 'Online' : 'Offline'} · ${esc(d.fw || 'unknown version')}</span></span>
      </label>`).join('') || '<p class="hint">No monitors available.</p>';
    updateStart();

    // rollout progress
    const body = $('roBody');
    if (!target) {
      $('roTitle').textContent = 'Rollout';
      body.innerHTML = '<p class="hint">No active rollout. Select a version and at least one canary monitor to start.</p>';
      return;
    }
    const eligible = state.devices.filter(d => !d.target_fw && (rollout.phase !== 'canary' || (rollout.canaries || []).includes(d.id)));
    const pinned = state.devices.filter(d => d.target_fw && d.target_fw !== target);
    const offline = eligible.filter(d => !d.online && d.fw !== target);
    const done = eligible.filter(d => d.fw === target && (rollout.phase !== 'canary' || d.health?.ota_state === 'valid'));
    const updating = eligible.filter(d => d.online && !done.includes(d));
    const pct = eligible.length ? Math.round(done.length / eligible.length * 100) : 0;
    $('roTitle').textContent = `Rollout · ${target}`;
    const notes = [
      ...pinned.map(d => `${esc(name(d))} pinned to ${esc(d.target_fw)} (skipped)`),
      ...offline.map(d => `${esc(name(d))} offline (will update on return)`),
    ].join(' · ');
    body.innerHTML = `
      <div style="display:flex;font-size:12px;margin-bottom:5px">
        <span style="font-weight:500">${rollout.phase === 'canary' ? 'Canary monitors' : rollout.phase === 'halted' ? 'Rollout halted' : 'Fleet monitors'}</span>
        <span style="margin-left:auto;color:${done.length === eligible.length ? 'var(--ok)' : 'var(--accent-light)'}">
          ${done.length === eligible.length ? `done · ${done.length}/${eligible.length}` : `updating · ${done.length}/${eligible.length}`}</span></div>
      <div class="progress"><div class="${done.length === eligible.length ? 'fill-ok' : ''}" style="width:${pct}%"></div></div>
      ${updating.length ? `<div class="hint-faint" style="margin-top:3px">waiting on ${updating.map(d => esc(name(d))).join(', ')}</div>` : ''}
      ${notes ? `<p class="hint">${notes}</p>` : ''}
      ${rollout.reason ? `<p class="hint">${esc(rollout.reason)}</p>` : ''}`;
  }
  loadFw();
  every(10000, loadFw);
}

/* ================================================================
   Add device (mockup 4a)
   ================================================================ */

async function renderAdd() {
  const usbBlocked = !window.isSecureContext
    ? 'USB setup requires HTTPS or localhost. This address is using HTTP.'
    : !navigator.serial ? 'USB setup requires a desktop browser with Web Serial, such as Chrome or Edge.' : '';
  $('content').innerHTML = `
    <header class="ops-header">
      <h1 class="page-title">Add a device</h1>
      <p class="muted">Install UPS Lantern on an ESP32-S3 with PSRAM and pair it with this fleet.</p>
    </header>
    <div class="events-grid">
      <section class="card">
        <h2 class="card-title">USB setup</h2>
        <ol class="setup-steps">
          <li><strong>Connect the board</strong><p>Plug the UART USB port into this computer using a data cable.</p></li>
          <li><strong>Install and pair</strong><p>Install the firmware, then provision Wi-Fi and pair the board from the USB setup page.</p></li>
          <li><strong>Connect to the UPS</strong><p>Move the cable to the board’s native USB port and connect it to the UPS. Look for the new monitor in Fleet.</p></li>
        </ol>
        <p class="hint" id="addFwVer" role="status">Checking available firmware…</p>
        ${usbBlocked ? `<p class="setup-notice">${usbBlocked}</p>` : ''}
        <a class="btn ${usbBlocked ? 'btn-secondary' : 'btn-primary'}" href="/flash/">${usbBlocked ? 'View USB setup' : 'Open USB installer'}</a>
      </section>
      <div class="panel-stack">
        <details class="card disclosure" id="wifiCard" ${state.openWifi ? 'open' : ''}>
          <summary>Saved Wi-Fi networks <span class="hint" id="wifiCount"></span></summary>
          <p class="hint">Save a 2.4 GHz network to send to the board during USB provisioning.</p>
          <div id="wifiRows"></div>
          <div class="action-row">
            <button class="btn btn-secondary" id="wifiAdd" disabled>Add network</button>
            <button class="btn btn-primary" id="wifiSave" disabled>Save networks</button>
          </div>
        </details>
        <details class="card disclosure" id="manualCard">
          <summary>Pair an already flashed device</summary>
          <p>Open the device’s web interface and select <strong>Settings → Fleet server</strong>. Enter the server URL and join token.</p>
          <label for="pairServerURL">Server URL</label>
          <input class="input" id="pairServerURL" readonly value="${esc(location.origin)}">
          <div class="field-label" id="joinTokenLabel">Join token</div>
          <div class="well pair-token" id="joinToken" role="status" aria-labelledby="joinTokenLabel">Open this section to load the join token.</div>
        </details>
      </div>
    </div>`;

  const generation = pageGeneration;
  const manual = $('manualCard');
  manual.ontoggle = async () => {
    if (!manual.open) return;
    const token = $('joinToken');
    token.textContent = 'Loading…';
    try {
      const info = await api('join-token');
      if (manual.open && manual.isConnected) token.textContent = info.join_token;
    } catch (e) {
      if (manual.open && manual.isConnected) token.textContent = 'Could not load the join token.';
    }
  };
  fetch('/flash/manifest.json').then(response => response.ok ? response.json() : null)
    .then(manifest => {
      if (generation === pageGeneration) $('addFwVer').textContent = manifest
        ? `Firmware for new monitors: ${manifest.version}` : 'No installable firmware found.';
    })
    .catch(() => { if (generation === pageGeneration) $('addFwVer').textContent = 'Firmware availability is unknown.'; });

  let nets;
  try { nets = await api('wifi'); } catch (e) {
    if (generation === pageGeneration) $('wifiRows').textContent = 'Could not load saved networks.';
    return;
  }
  if (generation !== pageGeneration) return;
  $('wifiAdd').disabled = false;
  $('wifiSave').disabled = false;
  if (!nets?.length) nets = [{ ssid: '', password: '' }];
  const paintWifi = () => {
    const count = nets.filter(n => n.ssid).length;
    $('wifiCount').textContent = `· ${count} saved`;
    $('wifiRows').innerHTML = nets.map((n, i) => `
      <div class="wifi-entry">
        <label>Network name<input class="input wifiSsid" data-i="${i}" value="${esc(n.ssid)}" autocomplete="off"></label>
        <label>Password<input class="input wifiPass" data-i="${i}" type="password" value="${esc(n.password)}" autocomplete="new-password"></label>
        <button class="btn btn-secondary" data-del="${i}" aria-label="Remove network ${i + 1}">Remove</button>
      </div>`).join('');
    $('wifiRows').querySelectorAll('[data-del]').forEach(b => b.onclick = () => {
      readWifi(); nets.splice(+b.dataset.del, 1);
      if (!nets.length) nets = [{ ssid: '', password: '' }];
      paintWifi();
    });
  };
  const readWifi = () => {
    document.querySelectorAll('.wifiSsid').forEach(el => nets[+el.dataset.i].ssid = el.value.trim());
    document.querySelectorAll('.wifiPass').forEach(el => nets[+el.dataset.i].password = el.value);
  };
  paintWifi();
  $('wifiAdd').onclick = () => { readWifi(); nets.push({ ssid: '', password: '' }); paintWifi(); };
  $('wifiSave').onclick = async () => {
    readWifi();
    try {
      await api('wifi', { method: 'POST', body: JSON.stringify({ networks: nets.filter(n => n.ssid) }) });
      toast('WiFi networks saved — the flasher will use them automatically');
      paintWifi();
    } catch (e) { toast('Save failed'); }
  };
}

/* ================================================================
   Live (mockup 4b)
   ================================================================ */

const liveState = {
  rows: [],       // newest first, capped
  buffered: [],   // rows received while paused
  paused: false,
  filter: 'all',  // all/power/battery/state
  text: '',
  lastVal: {},    // "dev/field" → {v, ts_us}
  rateWindow: [], // timestamps of received changes (rate calc)
  tickerPrev: {}, // device → previous headline value
};
const FIELD_CAT = f =>
  /^(ac_present|charging|discharging|low_battery|overload|battery_needs_replacement|shutdown_imminent)$/.test(f) ? 'state'
    : /^(battery_|runtime)/.test(f) ? 'battery' : 'power';

async function renderLive() {
  const c = $('content');
  c.innerHTML = `
  <div class="page-head live-header">
    <div><h1 class="page-title">Live</h1>
      <p class="stream-status" id="liveStatus"><span class="dot dot-sm dot-warn"></span>Connecting…</p>
    </div>
    <div class="stream-controls">
      <input class="input" id="liveFilterText" aria-label="Filter by device or metric" placeholder="Device or metric">
      <button class="btn btn-secondary" id="livePause">Pause</button>
    </div>
  </div>
  <div class="ticker-row" id="liveTicker"></div>
  <div class="card">
    <div style="display:flex;align-items:baseline;gap:10px;margin-bottom:10px;flex-wrap:wrap">
      <h2 class="card-title">Change stream</h2>
      <div class="chip-row" style="margin-left:auto" id="liveChips">
        ${['all', 'power', 'battery', 'state'].map(f =>
          `<button class="chip chip-sm${liveState.filter === f ? ' active' : ''}" data-f="${f}">${f[0].toUpperCase() + f.slice(1)}</button>`).join('')}
      </div>
    </div>
    <div class="mono" id="liveRows" style="font-size:11px;line-height:2.05;color:var(--text-2)">
      <span class="hint">Waiting for incoming changes from your monitors.</span>
    </div>
  </div>`;

  $('liveChips').querySelectorAll('.chip').forEach(b => b.onclick = () => {
    liveState.filter = b.dataset.f;
    $('liveChips').querySelectorAll('.chip').forEach(x => x.classList.toggle('active', x === b));
    paintStream();
  });
  $('liveFilterText').oninput = () => { liveState.text = $('liveFilterText').value.toLowerCase(); paintStream(); };
  $('livePause').onclick = () => {
    liveState.paused = !liveState.paused;
    if (!liveState.paused && liveState.buffered.length) {
      liveState.rows = [...liveState.buffered, ...liveState.rows].slice(0, 300);
      liveState.buffered = [];
      paintStream();
    }
    $('livePause').textContent = liveState.paused ? 'Resume' : 'Pause';
    paintStatus();
  };

  $('liveFilterText').value = liveState.text;
  $('livePause').textContent = liveState.paused ? 'Resume' : 'Pause';
  const generation = pageGeneration;
  await loadDevices();
  if (generation !== pageGeneration) return;
  paintTicker();
  if (liveState.rows.length) paintStream();
  every(3000, async () => { await loadDevices(); paintTicker(); paintStatus(); });

  sse = new EventSource('/api/v1/admin/stream');
  sse.onopen = paintStatus;
  sse.onerror = paintStatus;
  sse.onmessage = ev => {
    let m;
    try { m = JSON.parse(ev.data); } catch (e) { return; }
    if (m.type === 'metric') onMetric(m);
    else if (m.type === 'event') {
      pushRow({
        ts_us: new Date(m.ts).getTime() * 1000, device: m.device, field: m.kind,
        text: m.detail || '', isEvent: true, cat: 'state',
      });
    }
  };

  function onMetric(m) {
    const key = m.device + '/' + m.field;
    const prev = liveState.lastVal[key];
    liveState.lastVal[key] = { v: m.value, ts_us: m.ts_us };
    if (prev && prev.v === m.value) return; // no change
    liveState.rateWindow.push(Date.now());
    const row = {
      ts_us: m.ts_us, device: m.device, field: m.field,
      old: prev?.v, val: m.value, cat: FIELD_CAT(m.field),
    };
    if (m.field === 'ac_present' && prev && prev.v !== m.value) {
      row.state = m.value === 0 ? 'power lost' : 'power restored';
    } else if (row.cat === 'state' && prev && prev.v !== m.value) {
      row.state = m.field.replaceAll('_', ' ') + (m.value ? ' set' : ' cleared');
    }
    if (prev && typeof m.value === 'number' && row.cat !== 'state') {
      const dv = m.value - prev.v;
      const dt = (m.ts_us - prev.ts_us) / 1e6;
      row.note = (dv > 0 ? '+' : '−') + r1(Math.abs(dv)) + (dt > 2 ? ` in ${r1(dt)} s` : '');
    }
    pushRow(row);
  }
  function pushRow(row) {
    const target = liveState.paused ? liveState.buffered : liveState.rows;
    target.unshift(row);
    if (target.length > 300) target.length = 300;
    if (!liveFrame) {
      liveFrame = requestAnimationFrame(() => {
        liveFrame = 0;
        if (liveState.paused) paintStatus();
        else paintStream();
      });
    }
  }
}

function paintStatus() {
  const el = $('liveStatus');
  if (!el) return;
  const now = Date.now();
  liveState.rateWindow = liveState.rateWindow.filter(t => now - t < 5000);
  const rate = r1(liveState.rateWindow.length / 5);
  const n = state.devices.filter(d => d.online).length;
  if (liveState.paused) {
    el.innerHTML = `<span class="dot dot-sm dot-idle"></span><span style="color:var(--text-2)">paused${liveState.buffered.length ? ` · <span class="pill-neutral">${liveState.buffered.length} new changes</span>` : ''}</span>`;
  } else if (sse?.readyState === EventSource.CLOSED) {
    el.innerHTML = '<span class="dot dot-sm dot-bad"></span><span class="bad-text">Stream unavailable</span>';
  } else if (sse?.readyState !== EventSource.OPEN) {
    el.innerHTML = '<span class="dot dot-sm dot-warn"></span><span class="warn-text">Connecting to the stream…</span>';
  } else {
    el.innerHTML = `<span class="dot dot-sm dot-ok"></span>streaming · ${rate} changes/s across ${n} device${n === 1 ? '' : 's'}`;
  }
}

function paintTicker() {
  const el = $('liveTicker');
  if (!el) return;
  el.innerHTML = state.devices.filter(d => d.online).map(d => {
    const st = statusOf(d);
    const w = live(d, 'output_watts'), b = live(d, 'battery_percent');
    const vin = live(d, 'input_voltage'), load = live(d, 'load_percent');
    const rt = live(d, 'runtime_seconds');
    if (st === 'onbatt') {
      const rate = state.drain[d.id]?.rate;
      return `<div class="ticker on-batt">
        <div style="display:flex;align-items:baseline"><span style="font-size:11.5px;font-weight:600">${esc(name(d))}</span>
          <span style="margin-left:auto;font-size:9.5px;color:var(--warn-text)">ON BATT</span></div>
        <div style="font-size:16px;font-weight:600;margin-top:2px;color:var(--warn-text)">${b != null ? Math.round(b) + '%' : '–'}
          <span style="font-size:10px;font-weight:400">${rate ? '▼ ' + r1(rate) + '/min' : ''}</span></div>
        <div style="font-size:9.5px;color:var(--dim)">${w != null ? Math.round(w) + ' W' : ''}${rt != null ? ' · ' + fmtMin(rt) + ' left' : ''}</div></div>`;
    }
    const prev = liveState.tickerPrev[d.id];
    liveState.tickerPrev[d.id] = w;
    let delta = '<span style="color:var(--faint)">—</span>';
    if (prev != null && w != null && w !== prev) {
      delta = w > prev
        ? `<span style="color:var(--ok)">▲${Math.round(w - prev)}</span>`
        : `<span style="color:var(--dim)">▼${Math.round(prev - w)}</span>`;
    }
    return `<div class="ticker">
      <div style="font-size:11.5px;font-weight:600">${esc(name(d))}</div>
      <div style="font-size:16px;font-weight:600;margin-top:2px">${w != null ? Math.round(w) + ' W' : '–'}
        <span style="font-size:10px;font-weight:400">${delta}</span></div>
      <div style="font-size:9.5px;color:var(--dim)">${load != null ? 'load ' + Math.round(load) + '%' : ''}${vin != null ? ' · ' + r1(vin) + ' Vin' : ''}</div></div>`;
  }).join('') || '<span class="hint">No online devices.</span>';
}

function paintStream() {
  const el = $('liveRows');
  if (!el) return;
  const devName = id => { const d = state.devices.find(x => x.id === id); return d ? name(d) : id; };
  const rows = liveState.rows.filter(r => {
    if (liveState.filter !== 'all' && r.cat !== liveState.filter) return false;
    if (liveState.text && !(r.device + ' ' + devName(r.device) + ' ' + r.field).toLowerCase().includes(liveState.text)) return false;
    return true;
  }).slice(0, 120);
  if (!rows.length) {
    el.innerHTML = '<span class="hint">Waiting for changes… (devices upload in realtime mode as values change)</span>';
    return;
  }
  el.innerHTML = rows.map(r => {
    const t = new Date(r.ts_us / 1000);
    const us = String(Math.floor(r.ts_us % 1e6)).padStart(6, '0');
    const time = t.toTimeString().slice(0, 8) + '.' + us;
    const isState = !!r.state || r.isEvent;
    const warn = isState && /lost|offline|low|imminent|overload|brown/.test((r.state || r.field));
    const valCol = warn ? 'var(--warn-text)' : 'var(--text)';
    const change = r.isEvent ? esc(r.text)
      : r.old !== undefined ? `${r1(r.old)} → ${r1(r.val)}` : r1(r.val);
    return `<div class="stream-row${isState ? ' state-row' : ''}">
      <span class="stream-time">${time}</span>
      <span class="stream-device">${esc(devName(r.device))}</span>
      <span class="stream-field">${esc(r.field)}</span>
      <span class="stream-value" style="color:${valCol}${isState ? ';font-weight:600' : ''}">${change}</span>
      <span class="stream-note" style="color:${warn ? 'var(--warn-text)' : 'var(--faint)'}">${r.state ? 'STATE · ' + esc(r.state) : esc(r.note || '')}</span>
    </div>`;
  }).join('');
}

/* Fleet reliability workflows. */
let alertRules = [];
async function saveAlertRules() {
  try {
    const rules = JSON.parse($('alertRulesEditor').value);
    if (!Array.isArray(rules)) throw new Error('Enter a JSON array.');
    for (const rule of rules) {
      if (rule.maintenance_until === '') delete rule.maintenance_until;
    }
    const config = await api('alerts');
    await api('alerts', {method:'POST', body:JSON.stringify({...config, rules})});
    alertRules = rules;
    toast('Notification rules saved');
  } catch (e) { toast('Could not save notification rules: ' + e.message); }
}

async function loadDeliveryHistory() {
  const history = $('deliveryHistory');
  try {
    const rows = await api('alerts/history');
    if (!history.isConnected) return;
    history.innerHTML = (rows || []).slice(0, 30).map(row => `<div class="timeline-row">
      <span>${esc(row.device)} · ${esc(row.kind.replaceAll('_', ' '))}</span>
      <strong>${esc(row.status)}</strong>
      <span>${row.attempts || 0} attempts · ${esc(row.error || Object.entries(row.channels || {}).map(([name, status]) => name + ': ' + status).join(', '))}</span>
    </div>`).join('') || '<p class="hint">Delivery attempts appear here after an alert is sent.</p>';
  } catch (e) { history.textContent = 'Delivery history unavailable.'; }
}

async function mountOutages() {
  const area = $('outages');
  area.innerHTML = `
    <h2 class="card-title">Outage reports</h2>
    <label for="incidentSelect">Recorded outage</label>
    <select id="incidentSelect" class="input" disabled><option>Loading outages…</option></select>
    <div id="incidentReport" class="incident-summary"></div>
    <div id="incidentChart"></div>
    <button id="incidentExport" class="btn btn-secondary" disabled>Export report</button>`;
  try{
    const incidents=(await api('incidents')||[]).sort((a,b)=>Date.parse(b.started_at)-Date.parse(a.started_at));if(!area.isConnected)return;
    $('incidentSelect').disabled = !incidents.length;
    $('incidentSelect').innerHTML=incidents.map((x,i)=>`<option value="${i}">${esc(x.device)} · ${esc(new Date(x.started_at).toLocaleString())}${x.ended_at?'':' · ongoing'}</option>`).join('')||'<option>No outages recorded</option>';
    let selected=null, incidentPlot=null, generation=0;
    async function show(){
      const generationAtStart=++generation,x=incidents[+$('incidentSelect').value];if(!x)return;selected=x;
      const prev=incidents.slice(incidents.indexOf(x)+1).find(p=>p.device===x.device && p.ended_at);
      $('incidentExport').disabled=false;
      $('incidentReport').innerHTML=`<p><strong>${x.ended_at?fmtMin(x.duration_s):'Ongoing outage'}</strong> · peak observed load ${x.peak_load_percent ?? 'unknown'}% · minimum observed charge ${x.min_battery_percent ?? 'unknown'}%</p><p class="hint">Telemetry gaps: ${esc(typeof x.telemetry_gaps==='object'?JSON.stringify(x.telemetry_gaps):x.telemetry_gaps ?? 'unknown')}. ${prev?`Previous outage: ${fmtMin(prev.duration_s)}, peak load ${prev.peak_load_percent ?? 'unknown'}%, minimum charge ${prev.min_battery_percent ?? 'unknown'}%. ${x.ended_at?'Duration difference '+Math.round(x.duration_s-prev.duration_s)+' s.':''}`:'No earlier completed outage for comparison.'}</p><div class="hint">${(x.events||[]).map(e=>esc(new Date(e.ts).toLocaleTimeString())+' '+esc(e.kind.replaceAll('_',' '))).join(' · ')}</div>`;
      const start=Date.parse(x.started_at)/1000,end=x.ended_at?Date.parse(x.ended_at)/1000:Date.now()/1000;
      const data=await series(x.device,'battery_percent',Math.max(60,end-start+120),Math.floor(end+60));
      if(!area.isConnected || generationAtStart!==generation)return;
      if(incidentPlot){incidentPlot.destroy();plots=plots.filter(p=>p!==incidentPlot);}
      $('incidentChart').innerHTML='';
      if(!data.xs.length){$('incidentChart').textContent='No battery telemetry available for this incident.';return;}
      const opts=uplotOpts($('incidentChart').clientWidth,180,'#968ae0');opts.series[1].label='Battery (%)';
      // Recorded transitions already include power_lost/restored; add the
      // incident bounds only when those events are missing. Labels step down
      // in rows so neighbouring markers stay readable.
      const marks=[...(x.events||[])];
      if(!marks.some(e=>e.kind==='power_lost'))marks.unshift({ts:x.started_at,kind:'power_lost'});
      if(x.ended_at&&!marks.some(e=>e.kind==='power_restored'))marks.push({ts:x.ended_at,kind:'power_restored'});
      opts.hooks={draw:[u=>{const ctx=u.ctx;marks.forEach((e,i)=>{const pos=u.valToPos(Date.parse(e.ts)/1000,'x',true);if(pos<u.bbox.left||pos>u.bbox.left+u.bbox.width)return;ctx.save();ctx.strokeStyle='#d3b87c';ctx.setLineDash([3,3]);ctx.beginPath();ctx.moveTo(pos,u.bbox.top);ctx.lineTo(pos,u.bbox.top+u.bbox.height);ctx.stroke();ctx.fillStyle='#d3b87c';ctx.font='10px sans-serif';ctx.fillText(e.kind.replaceAll('_',' '),pos+4,u.bbox.top+14+(i%3)*13);ctx.restore();});}]};
      incidentPlot=mountPlot(opts,[data.xs,data.ys],$('incidentChart'));plots.push(incidentPlot);
    }
    $('incidentSelect').onchange=show;$('incidentExport').onclick=()=>downloadJSON({incident:selected,previous:incidents.slice(incidents.indexOf(selected)+1).find(p=>p.device===selected.device&&p.ended_at)||null},'ups-outage-report.json');show();
  } catch (e) {
    if (!area.isConnected) return;
    $('incidentSelect').innerHTML = '<option>Could not load outages</option>';
    $('incidentReport').textContent = 'Outage reports are unavailable.';
  }
}

/* ---------- boot ---------- */

loadServerStatus();
setInterval(loadServerStatus, 60000);
route();
loadTimeline();
setInterval(() => {
  if (state.page !== 'fleet' && state.page !== 'live') loadDevices();
}, 15000); // keep navigation status current on pages without device polling
