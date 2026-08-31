/* upsmond fleet UI — console design (design_handoff_ups_ui).
   Vanilla JS: hash routing, per-page render + poll, uPlot charts, SSE live stream. */

const $ = id => document.getElementById(id);
const api = (p, opt) => fetch('/api/v1/admin/' + p, opt).then(r => {
  if (!r.ok) throw new Error(r.status);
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
const live = (d, f) => d.live && d.live[f] !== undefined ? d.live[f] : null;
// online / onbatt / offline
function statusOf(d) {
  if (!d.online) return 'offline';
  return live(d, 'ac_present') === 0 ? 'onbatt' : 'online';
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
};
let plots = [];             // live uPlot instances (destroyed on nav)
let pageTimers = [];        // per-page intervals
let sse = null;             // Live page EventSource

function clearPage() {
  pageTimers.forEach(clearInterval);
  pageTimers = [];
  plots.forEach(p => p.destroy());
  plots = [];
  if (sse) { sse.close(); sse = null; }
}
const every = (ms, fn) => { pageTimers.push(setInterval(fn, ms)); };

/* ---------- shared data polling ---------- */

async function loadDevices() {
  try {
    const devices = await api('devices');
    // battery drain rate tracking (%/min) for on-battery devices
    const now = Date.now();
    for (const d of devices) {
      const b = live(d, 'battery_percent');
      if (b == null) continue;
      const prev = state.drain[d.id];
      if (prev && b < prev.batt && now - prev.ts > 5000) {
        state.drain[d.id] = { batt: b, ts: now, rate: (prev.batt - b) / ((now - prev.ts) / 60000) };
      } else if (!prev || b !== prev.batt) {
        state.drain[d.id] = { batt: b, ts: now, rate: prev?.rate };
      }
    }
    state.devices = devices;
    state.lastUpdated = now;
    updateChrome();
  } catch (e) { /* server unreachable; keep last data */ }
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
    Uptime ${fmtUptime(s.uptime_s)}` : '';
}

/* ---------- router ---------- */

function navigate(page, deviceId) {
  location.hash = deviceId ? `#/device/${encodeURIComponent(deviceId)}` : `#/${page}`;
}
function route() {
  const h = location.hash.replace(/^#\/?/, '');
  const [p, arg] = h.split('/');
  clearPage();
  state.deviceId = null;
  if (p === 'device' && arg) {
    state.page = 'fleet';
    state.deviceId = decodeURIComponent(arg);
  } else {
    state.page = ['fleet', 'live', 'analytics', 'events', 'profiles', 'firmware', 'alerts', 'add'].includes(p) ? p : 'fleet';
  }
  document.querySelectorAll('#sideNav .nav-item').forEach(el =>
    el.classList.toggle('active', el.dataset.page === (state.page === 'alerts' ? 'alerts' : state.page)));
  document.querySelectorAll('#tabbar button').forEach(el =>
    el.classList.toggle('active', el.dataset.page === state.page));
  const render = {
    fleet: state.deviceId ? renderDevice : renderFleet,
    live: renderLive, analytics: renderAnalytics, events: renderEvents,
    alerts: renderEvents, profiles: renderProfiles, firmware: renderFirmware, add: renderAdd,
  }[state.page];
  render();
}
window.addEventListener('hashchange', route);
document.querySelectorAll('#sideNav .nav-item, #tabbar button').forEach(el =>
  el.onclick = () => navigate(el.dataset.page));

/* ================================================================
   Fleet (mockup 1b)
   ================================================================ */

async function renderFleet() {
  const c = $('content');
  c.innerHTML = `
  <div class="page-head">
    <span class="page-title">Fleet</span>
    <span class="page-sub" id="fleetSub"></span>
    <div style="margin-left:auto;display:flex;gap:8px;align-items:center">
      <button class="live-toggle" id="liveToggle"></button>
      <button class="btn btn-primary" onclick="navigate('add')">+ Add device</button>
    </div>
  </div>
  <div class="grid-4" id="fleetStats" style="margin-bottom:14px"></div>
  <div class="alerts-grid" id="fleetAlerts" style="margin-bottom:16px"></div>
  <div class="card desktop-only" style="padding:6px 16px 10px">
    <table class="table" id="fleetTable">
      <thead><tr><th style="width:26px"></th><th>Device</th><th>UPS</th><th>Status</th>
        <th>Load</th><th>Battery</th><th>Output</th><th style="width:88px">1 h</th>
        <th>FW</th><th>Signal</th><th>Seen</th></tr></thead>
      <tbody id="fleetRows"><tr><td colspan="11" class="muted">Loading…</td></tr></tbody>
    </table>
  </div>
  <div id="fleetList" style="display:none"></div>`;
  if (matchMedia('(max-width: 720px)').matches) {
    $('fleetList').style.display = 'block';
  }
  drawLiveToggle();
  await loadDevices();
  paintFleet();
  refreshSparks();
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

function drawLiveToggle() {
  const b = $('liveToggle');
  if (!b) return;
  b.className = 'live-toggle' + (state.liveSecs ? '' : ' off');
  b.innerHTML = state.liveSecs
    ? `<span class="dot dot-sm dot-ok glow"></span>Live · ${state.liveSecs} s ▾`
    : `<span class="dot dot-sm dot-idle"></span>Paused ▾`;
  b.onclick = () => {
    const cycle = [2, 5, 15, 0];
    state.liveSecs = cycle[(cycle.indexOf(state.liveSecs) + 1) % cycle.length];
    drawLiveToggle();
    schedFleet();
    if (state.liveSecs) { loadDevices().then(paintFleet); }
  };
}

function paintFleetSub() {
  const online = state.devices.filter(d => d.online).length;
  const upd = state.liveSecs ? 'updated ' + ago(new Date(state.lastUpdated).toISOString())
    : `updated ${ago(new Date(state.lastUpdated).toISOString())} · <a href="#" id="manualRefresh">refresh</a>`;
  $('fleetSub').innerHTML = `${online} of ${state.devices.length} online · ${upd}`;
  const mr = $('manualRefresh');
  if (mr) mr.onclick = e => { e.preventDefault(); loadDevices().then(paintFleet); };
}

function paintFleet() {
  if (!$('fleetRows')) return;
  paintFleetSub();

  // stat cards
  const on = state.devices.filter(d => d.online);
  const watts = on.reduce((a, d) => a + (live(d, 'output_watts') || 0), 0);
  const onBatt = state.devices.filter(d => statusOf(d) === 'onbatt');
  const batts = on.map(d => live(d, 'battery_percent')).filter(v => v != null);
  const avgBatt = batts.length ? Math.round(batts.reduce((a, b) => a + b) / batts.length) : null;
  const kwh = Object.values(state.energyToday).reduce((a, e) => a + (e.wh || 0), 0) / 1000;
  $('fleetStats').innerHTML = `
    <div class="card stat"><div class="v-lg">${r1(watts / 1000)} <span class="unit">kW</span></div><div class="k">Fleet output now</div></div>
    <div class="card stat"><div class="v-lg">${kwh ? r1(kwh) : '–'} <span class="unit">kWh</span></div><div class="k">Energy today</div></div>
    <div class="card stat"><div class="v-lg${onBatt.length ? ' warn-text' : ''}" ${onBatt.length ? 'style="color:var(--warn)"' : ''}>${onBatt.length}</div><div class="k">On battery</div></div>
    <div class="card stat"><div class="v-lg">${avgBatt ?? '–'} <span class="unit">%</span></div><div class="k">Avg battery charge</div></div>`;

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
        <div style="display:flex;align-items:center;gap:8px">
          <span style="font-size:13.5px;font-weight:600">${esc(name(d))}</span>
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
        <div style="display:flex;align-items:center;gap:8px">
          <span style="font-size:13.5px;font-weight:600">${esc(name(d))}</span>
          <span class="tag tag-bad">OFFLINE</span></div>
        <div style="font-size:11.5px;color:var(--text-2);margin-top:3px">
          Last seen ${ago(d.last_seen)} ago · fw ${esc(d.fw || '–')} · last RSSI ${d.health?.rssi ? d.health.rssi + ' dBm' : '–'}</div>
      </div>
      <div style="margin-left:auto;flex:none">
        <button class="btn btn-ghost" onclick="navigate('fleet','${esc(d.id)}')">Troubleshoot</button>
      </div></div>`);
  }
  $('fleetAlerts').innerHTML = cards.join('');
  $('fleetAlerts').style.display = cards.length ? '' : 'none';

  // device table
  const rows = state.devices.map(d => {
    const st = statusOf(d);
    const load = live(d, 'load_percent'), batt = live(d, 'battery_percent'), w = live(d, 'output_watts');
    const dot = st === 'online' ? 'dot-ok' : st === 'onbatt' ? 'dot-warn' : 'dot-bad';
    const stTxt = st === 'online' ? '<span style="font-size:11px;color:var(--ok)">online</span>'
      : st === 'onbatt' ? '<span style="font-size:11px;color:var(--warn-text)">on battery</span>'
      : '<span style="font-size:11px;color:var(--bad-text)">offline</span>';
    const spark = state.sparks[d.id]?.ys?.length
      ? sparkSVG(state.sparks[d.id].ys, 76, 18, st === 'onbatt' ? 'oklch(0.78 0.1 80)' : '#968ae0')
      : '';
    const rowCls = st === 'onbatt' ? 'row-warn click' : st === 'offline' ? 'row-offline click' : 'click';
    return `<tr class="${rowCls}" data-id="${esc(d.id)}">
      <td><span class="dot ${dot}"></span></td>
      <td style="font-weight:500">${esc(name(d))}</td>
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
  $('fleetRows').innerHTML = rows.join('') ||
    '<tr><td colspan="11" class="muted">No devices yet — use Add device.</td></tr>';
  document.querySelectorAll('#fleetRows tr.click').forEach(tr =>
    tr.onclick = () => navigate('fleet', tr.dataset.id));

  // mobile list (mockup 2f)
  $('fleetList').innerHTML = state.devices.map(d => {
    const st = statusOf(d);
    const w = live(d, 'output_watts'), load = live(d, 'load_percent'), batt = live(d, 'battery_percent');
    const dot = st === 'online' ? 'dot-ok' : st === 'onbatt' ? 'dot-warn' : 'dot-bad';
    return `<div data-id="${esc(d.id)}" class="m-row" style="display:flex;align-items:center;gap:10px;min-height:44px;
      border-bottom:1px solid var(--line-soft);cursor:pointer${st === 'offline' ? ';opacity:.55' : ''}">
      <span class="dot dot-sm ${dot}"></span>
      <div style="min-width:0"><div style="font-size:12.5px;font-weight:500">${esc(name(d))}</div>
        <div style="font-size:10px;color:var(--dim)">${esc(d.ups?.product || '–')}</div></div>
      <div style="margin-left:auto;text-align:right">
        <div style="font-size:12.5px${st === 'offline' ? ';color:var(--bad-text)' : ''}">${st === 'offline' ? 'offline' : (w != null ? Math.round(w) + ' W' : '–')}</div>
        <div style="font-size:10px;color:var(--dim)">${st === 'offline' ? ago(d.last_seen) + ' ago' :
          `load ${load != null ? Math.round(load) + '%' : '–'} · batt ${batt != null ? Math.round(batt) + '%' : '–'}`}</div>
      </div></div>`;
  }).join('');
  document.querySelectorAll('#fleetList .m-row').forEach(el =>
    el.onclick = () => navigate('fleet', el.dataset.id));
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
      state.energyToday[d.id] = { t: Date.now(), wh: Math.max(0, s.ys[s.ys.length - 1] - s.ys[0]) };
    }
  }
  if (state.page === 'fleet' && !state.deviceId) paintFleet();
}

/* ================================================================
   Device detail (mockup 2a)
   ================================================================ */

async function renderDevice() {
  const id = state.deviceId;
  const c = $('content');
  c.innerHTML = '<div class="page-sub">Loading…</div>';
  let info;
  try { info = await api('devices/' + encodeURIComponent(id)); }
  catch (e) { c.innerHTML = '<div class="page-sub">Device not found.</div>'; return; }
  const d = info.device;

  c.innerHTML = `
  <div style="display:flex;align-items:center;gap:12px;margin-bottom:4px;flex-wrap:wrap">
    <a href="#/fleet" style="font-size:12px;color:var(--dim)">Fleet /</a>
    <span class="page-title">${esc(name(d))}</span>
    <span id="devTag"></span>
    <div style="margin-left:auto;display:flex;gap:8px;flex-wrap:wrap">
      <a class="btn btn-secondary" href="http://${esc(d.ip)}/" target="_blank">Open device UI ↗</a>
      <button class="btn btn-secondary" id="devTest">Run self-test</button>
      <button class="btn btn-secondary" id="devBeeper">Beeper: –</button>
      <button class="btn btn-danger-ghost" id="devDelete">Remove</button>
    </div>
  </div>
  <div style="font-size:11.5px;color:var(--dim);margin-bottom:16px">
    ${esc((d.ups?.vendor ? d.ups.vendor + ' ' : '') + (d.ups?.product || 'no UPS detected'))} ·
    ${esc(d.id)} · ${esc(d.ip)} · joined ${new Date(d.created_at).toISOString().slice(0, 10)}
  </div>
  <div class="card" style="margin-bottom:12px">
    <div style="display:flex;align-items:baseline;gap:10px;margin-bottom:12px">
      <span class="card-title">UPS measurements</span><span class="hint" id="measAge">live</span></div>
    <div class="stat-grid" id="measGrid" style="grid-template-columns:repeat(6,1fr)"></div>
  </div>
  <div class="card" style="margin-bottom:16px">
    <div style="display:flex;align-items:baseline;gap:10px;margin-bottom:12px">
      <span class="card-title">Device health</span><span class="hint">${esc(d.id)}</span></div>
    <div class="stat-grid" id="healthGrid" style="grid-template-columns:repeat(6,1fr)"></div>
  </div>
  <div style="display:flex;gap:4px;margin-bottom:10px;align-items:center" id="detRanges"></div>
  <div class="grid-2" id="detCharts" style="margin-bottom:16px"></div>
  <div class="grid-2" style="margin-bottom:16px">
    <div class="card">
      <div style="display:flex;align-items:baseline;gap:10px;margin-bottom:8px">
        <span class="card-title">Battery health</span>
        <span class="hint">from runtime trend at full charge</span></div>
      <div id="battHealth" class="hint">collecting data…</div>
    </div>
    <div class="card">
      <div style="display:flex;align-items:baseline;gap:10px;margin-bottom:10px">
        <span class="card-title">NUT clients</span><span class="hint">TCP 3493 on the device</span>
        <span class="tag tag-neutral" style="margin-left:auto" id="nutTag"></span></div>
      <div id="nutBox" class="hint">–</div>
    </div>
  </div>
  <div class="card">
    <div class="card-title" style="margin-bottom:10px">Configuration</div>
    <div class="grid-4" style="gap:10px">
      <div class="field"><label>Name</label><input class="input" id="cfName" value="${esc(d.name || '')}"></div>
      <div class="field"><label>Group</label><input class="input" id="cfGroup" value="${esc(d.group || '')}"></div>
      <div class="field"><label>Profile</label><input class="input" id="cfProfile" value="${esc(d.profile || '')}"></div>
      <div class="field"><label>Pin firmware (empty = rollout)</label><input class="input" id="cfTarget" value="${esc(d.target_fw || '')}" placeholder="follows rollout"></div>
    </div>
    <div class="field" style="margin-top:10px"><label>Per-device overrides (JSON)</label>
      <textarea class="input" id="cfOverrides">${esc(JSON.stringify(d.overrides || {}, null, 2))}</textarea></div>
    <div style="display:flex;align-items:center;gap:10px;margin-top:10px;flex-wrap:wrap">
      <button class="btn btn-primary" id="cfPush">Push config</button>
      <span style="font-size:11px;color:var(--dim)">Effective rev ${info.config_rev} · applied on next check-in (≤60 s)
        · <span class="mono" style="font-size:10px">${esc(JSON.stringify(info.effective_config || {}))}</span></span>
    </div>
  </div>`;

  // ---- header controls ----
  const devCtl = async (path, body, label) => {
    try {
      const r = await fetch(`http://${d.ip}/api/v1/ups/${path}`,
        { method: 'POST', body: JSON.stringify(body) });
      toast(r.ok ? label : 'Failed (HTTP ' + r.status + ')');
    } catch (e) { toast('Device unreachable from this browser'); }
  };
  $('devTest').onclick = () => confirm('Run a quick battery self-test?') &&
    devCtl('test', {}, 'Self-test started');
  let beeper = null;
  $('devBeeper').onclick = () => {
    if (beeper == null) return;
    devCtl('beeper', { enable: beeper !== 1 }, 'Beeper ' + (beeper !== 1 ? 'enabled' : 'disabled'));
  };
  $('devDelete').onclick = async () => {
    if (!confirm(`Remove ${name(d)} from the fleet? (It re-registers if it checks in again.)`)) return;
    await api('devices/' + encodeURIComponent(id), { method: 'DELETE' });
    navigate('fleet');
  };
  $('cfPush').onclick = async () => {
    let overrides;
    try { overrides = JSON.parse($('cfOverrides').value || '{}'); }
    catch (e) { return toast('Overrides JSON is invalid'); }
    try {
      await api('devices/' + encodeURIComponent(id) + '/config', {
        method: 'POST',
        body: JSON.stringify({
          name: $('cfName').value, group: $('cfGroup').value,
          profile: $('cfProfile').value, overrides, target_fw: $('cfTarget').value,
        }),
      });
      toast('Config pushed — device applies it within a minute');
    } catch (e) { toast('Save failed'); }
  };

  // ---- measurements: direct device status (rich) with fleet-live fallback ----
  let lastStatusAt = 0;
  async function pollStatus() {
    let s = null;
    try {
      s = await fetch(`http://${d.ip}/api/v1/status`, { signal: AbortSignal.timeout(1800) })
        .then(r => r.ok ? r.json() : null);
    } catch (e) { /* cross-network: fall back to server live values */ }
    if (s) lastStatusAt = Date.now();
    paintMeasurements(s);
    if ($('measAge')) {
      $('measAge').textContent = lastStatusAt
        ? 'live · updated ' + r1((Date.now() - lastStatusAt) / 1000) + ' s ago'
        : 'via server (device not reachable from this browser)';
    }
  }

  function paintMeasurements(s) {
    const dd = state.devices.find(x => x.id === id);
    const v = s?.ups?.values || {};
    const g = f => v[f] !== undefined ? v[f] : (dd ? live(dd, f) : null);
    const ac = g('ac_present');
    const discharging = g('discharging') === 1 || ac === 0;
    const va = g('nominal_power_watts');
    const w = g('output_watts');
    if (s?.ups?.beeper !== undefined) {
      beeper = s.ups.beeper;
      $('devBeeper').textContent = 'Beeper: ' + (beeper === 1 ? 'on' : beeper === 0 ? 'off' : '–');
    }
    const cell = (val, label, warn) =>
      `<div class="stat"><div class="v"${warn ? ' style="color:var(--warn-text)"' : ''}>${val}</div><div class="k">${label}</div></div>`;
    const n = (f, unit, dp) => { const x = g(f); return x == null ? '–' : (dp ? r1(x) : Math.round(x)) + (unit || ''); };
    const eTod = state.energyToday[id]?.wh;
    $('measGrid').innerHTML = [
      cell(n('input_voltage', ' V', 1), 'Input voltage' + (ac === 0 ? ' · utility lost' : ''), ac === 0),
      cell(n('input_frequency', ' Hz', 1), 'Input frequency', ac === 0),
      cell(n('output_voltage', ' V', 1), 'Output voltage'),
      cell(n('output_frequency', ' Hz', 1), 'Output frequency'),
      cell(n('load_percent', ' %'), 'Load'),
      cell(n('output_watts', ' W'), 'Active power'),
      cell(va != null ? Math.round(va) + ' VA' : '–', 'Rated power'),
      cell(va && w != null ? r1(w / va) : '–', 'Load factor vs rated'),
      cell(n('battery_percent', ' %') + (discharging ? ' ↓' : ''), 'Battery charge', discharging),
      cell(g('runtime_seconds') != null ? fmtMin(g('runtime_seconds')) : '–', 'Runtime remaining', discharging),
      cell(n('battery_voltage', ' V', 1), 'Battery voltage'),
      cell(discharging ? 'discharging' : g('charging') === 1 ? 'charging' : g('battery_percent') != null ? 'resting' : '–', 'Battery status', discharging),
      cell(ac == null ? '–' : ac ? 'yes' : 'no', 'AC present', ac === 0),
      cell(beeper == null ? '–' : beeper === 1 ? 'enabled' : 'disabled', 'Beeper'),
      cell(eTod != null ? r1(eTod / 1000) + ' kWh' : '–', 'Energy today'),
      cell(g('energy_wh') != null ? r1(g('energy_wh') / 1000) + ' kWh' : '–', 'Energy since install'),
      cell(n('temperature_c', ' °C'), 'Internal temp'),
      cell(g('low_battery') === 1 ? 'LOW' : g('low_battery') === 0 ? 'ok' : '–', 'Low-battery flag', g('low_battery') === 1),
    ].join('');

    // device health card
    const h = dd?.health || {};
    const hs = s || {};
    const txWarn = (h.tx_auto || hs.wifi?.tx_auto) && (hs.wifi?.tx_dbm ?? h.tx_dbm) < 20;
    $('healthGrid').innerHTML = [
      cell(esc(dd?.fw || '–'), 'Firmware'),
      cell(fmtUptime(hs.uptime_s ?? h.uptime_s), 'Uptime'),
      cell((hs.wifi?.rssi ?? h.rssi) ? (hs.wifi?.rssi ?? h.rssi) + ' dBm' : '–', 'WiFi signal'),
      cell(((hs.wifi?.tx_dbm ?? h.tx_dbm) || '–') + ' dBm' + ((hs.wifi?.tx_auto ?? h.tx_auto) ? ' <span style="font-size:10px;font-weight:400">auto</span>' : ''), 'TX power' + (txWarn ? ' · reduced' : ''), txWarn),
      cell(kb(hs.heap_free ?? h.heap_free), 'Free heap'),
      cell(kb(hs.heap_min), 'Min free heap'),
      cell(mb(hs.psram_free), 'Free PSRAM'),
      cell(hs.server?.buffered_records ?? h.buffered ?? '–', 'Buffered records'),
      cell(hs.server?.dropped_records ?? h.dropped ?? '–', 'Dropped records'),
      cell(dd?.online ? 'ok' : 'missing', 'Server check-ins', dd && !dd.online),
      cell((hs.server?.mqtt_connected ?? h.mqtt_connected) ? 'connected' : 'not connected', 'MQTT / HA'),
      cell(info.effective_config?.hid_poll_ms ? info.effective_config.hid_poll_ms + ' ms' : '–', 'HID poll interval'),
    ].join('');

    // status tag + NUT card bits
    const st = dd ? statusOf(dd) : 'offline';
    $('devTag').innerHTML = st === 'onbatt'
      ? `<span class="tag tag-warn">ON BATTERY${g('runtime_seconds') != null ? ' · ' + fmtMin(g('runtime_seconds')).toUpperCase() + ' LEFT' : ''}</span>`
      : st === 'online' ? '<span class="tag tag-ok">ON LINE</span>' : '<span class="tag tag-bad">OFFLINE</span>';
    const nutOn = info.effective_config?.nut_enabled;
    $('nutTag').textContent = nutOn ? 'NUT SERVER ON' : 'NUT SERVER OFF';
    $('nutBox').innerHTML = nutOn
      ? 'Serving upsd on TCP 3493. Client connection details aren’t reported by the firmware yet — point Unraid / Proxmox / NAS upsmon at <span class="mono">' + esc(d.ip) + ':3493</span>.'
      : 'NUT is disabled on this device. Enable it under the device’s Settings (or via profile) to let Unraid / Proxmox / NAS shut down through it.';
  }
  pollStatus();
  every(2000, pollStatus);
  every(state.liveSecs ? state.liveSecs * 1000 : 15000, loadDevices);
  if (!state.energyToday[id]) refreshEnergyToday();

  // ---- range chips + charts ----
  const RANGES = [['15m', 900], ['1h', 3600], ['6h', 21600], ['24h', 86400], ['7d', 604800]];
  $('detRanges').innerHTML = RANGES.map(([l, s]) =>
    `<button class="chip${s === state.detRange ? ' active' : ''}" data-s="${s}">${l}</button>`).join('') +
    '<span class="hint-faint" style="margin-left:auto">µs-resolution · every value change recorded</span>';
  $('detRanges').querySelectorAll('.chip').forEach(b => b.onclick = () => {
    state.detRange = +b.dataset.s;
    $('detRanges').querySelectorAll('.chip').forEach(x => x.classList.toggle('active', x === b));
    drawDetCharts();
  });
  const CHARTS = [
    ['output_watts', 'Output power (W)'], ['input_voltage', 'Input voltage (V)'],
    ['battery_percent', 'Battery (%)'], ['load_percent', 'Load (%)'],
  ];
  async function drawDetCharts() {
    plots.forEach(p => p.destroy()); plots = [];
    const holder = $('detCharts');
    if (!holder) return;
    holder.innerHTML = CHARTS.map(([m, l], i) =>
      `<div class="chart-card"><div class="ct">${l}</div><div id="ch${i}"></div></div>`).join('');
    const w = (holder.clientWidth - 12) / 2 - 28;
    for (let i = 0; i < CHARTS.length; i++) {
      const [metric] = CHARTS[i];
      const s = await series(id, metric, state.detRange);
      const el = $('ch' + i);
      if (!el) return;
      if (!s.xs.length) { el.innerHTML = '<div class="hint">no data for this range</div>'; continue; }
      plots.push(new uPlot(uplotOpts(w, 110, metric === 'battery_percent' ? 'oklch(0.78 0.1 80)' : '#968ae0'),
        [s.xs, s.ys], el));
    }
  }
  drawDetCharts();

  // ---- battery health (derived client-side from runtime at full charge) ----
  (async () => {
    const s = await series(id, 'runtime_seconds', 30 * 86400);
    const b = await series(id, 'battery_percent', 30 * 86400);
    const el = $('battHealth');
    if (!el) return;
    // daily max runtime while battery ≥ 95% — a stable proxy for capacity
    const battAt = ts => {
      let v = null;
      for (let i = 0; i < b.xs.length && b.xs[i] <= ts; i++) v = b.ys[i];
      return v;
    };
    const byDay = {};
    for (let i = 0; i < s.xs.length; i++) {
      const full = battAt(s.xs[i]);
      if (full != null && full < 95) continue;
      const day = Math.floor(s.xs[i] / 86400);
      byDay[day] = Math.max(byDay[day] || 0, s.ys[i]);
    }
    const days = Object.keys(byDay).sort((a, b2) => a - b2).map(k => byDay[k]);
    if (days.length < 2) {
      el.innerHTML = 'Not enough history yet — the capacity trend appears after a few days of full-charge runtime data.';
      return;
    }
    const best = Math.max(...days);
    const cur = days[days.length - 1];
    const pct = Math.round(cur / best * 100);
    el.className = '';
    el.innerHTML = `
      <div style="display:flex;gap:18px;align-items:flex-end">
        <div><div style="font-size:26px;font-weight:600;letter-spacing:-.02em">${pct}<span style="font-size:14px;color:var(--text-2)">%</span></div>
          <div class="hint">runtime vs best observed</div></div>
        <div style="flex:1;min-width:0">${sparkSVG(days, 220, 54, '#968ae0', 1.5, true)}</div>
      </div>
      <div style="display:flex;gap:16px;font-size:11px;color:var(--text-2);margin-top:10px">
        <span>Full-charge runtime <b style="color:var(--text);font-weight:500">${fmtMin(cur)}</b></span>
        <span>Best <b style="color:var(--text);font-weight:500">${fmtMin(best)}</b></span>
        ${pct < 80 ? '<span class="warn-text">Consider a replacement battery</span>' : ''}
      </div>`;
  })();
}

function uplotOpts(w, h, stroke, fill) {
  return {
    width: Math.max(w, 200), height: h,
    series: [{}, { stroke, width: 1.6, fill, spanGaps: true, points: { show: false } }],
    axes: [
      { stroke: '#75798c', grid: { stroke: 'rgba(233,233,237,.06)', width: 1 }, ticks: { show: false }, font: '10px Inter', size: 28 },
      { stroke: '#75798c', grid: { stroke: 'rgba(233,233,237,.06)', width: 1 }, ticks: { show: false }, font: '10px Inter', size: 44 },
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

async function renderAnalytics() {
  const c = $('content');
  c.innerHTML = `
  <div class="page-head" style="margin-bottom:14px">
    <span class="page-title">Analytics</span>
    <div class="seg" id="anMetric">${AN_METRICS.map(([k, l]) =>
      `<button class="seg-opt${k === state.anMetric ? ' active on-accent-light' : ''}" data-m="${k}">${l}</button>`).join('')}</div>
    <div class="chip-row" id="anRanges">${AN_RANGES.map(([l, s]) =>
      `<button class="chip${s === state.anRange ? ' active' : ''}" data-s="${s}">${l}</button>`).join('')}</div>
    <button class="live-chip${state.anLive ? '' : ' off'}" id="anLive">
      <span class="dot dot-sm ${state.anLive ? 'dot-ok glow' : 'dot-idle'}"></span>Live · charts follow now</button>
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

  await loadDevices();
  await drawAnalytics();
  if (state.anLive) every(10000, drawAnalytics);
}

async function drawAnalytics() {
  if (!$('anOverlay')) return;
  const metric = state.anMetric;
  const label = AN_METRICS.find(m => m[0] === metric)[2];
  $('anTitle').textContent = `${label} — all devices`;
  $('anCount').textContent = `${state.devices.length} devices`;

  const data = [];
  for (const d of state.devices) {
    const s = await series(d.id, metric, state.anRange);
    data.push({ d, s, last: s.ys.length ? s.ys[s.ys.length - 1] : null });
  }
  if (!$('anOverlay')) return; // navigated away mid-fetch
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
    const opts = uplotOpts(holder.clientWidth - 8, 190, '#968ae0');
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
          ctx.font = '9.5px Inter';
          ctx.fillText(`${e.device} → battery ${new Date(e.ts).toLocaleTimeString().slice(0, 5)}`, x + 5, u.bbox.top + 12);
          ctx.restore();
        }
      }],
    };
    const p = new uPlot(opts, cols, holder);
    p._an = true;
    plots.push(p);
  }

  // small multiples
  $('anMinis').innerHTML = data.map(r => {
    const st = statusOf(r.d);
    if (st === 'offline' || !r.s.ys.length) {
      return `<div class="mini-card no-data">
        <div style="display:flex;align-items:baseline"><span style="font-size:11.5px;font-weight:600">${esc(name(r.d))}</span>
          <span style="margin-left:auto;font-size:13px;font-weight:600">—</span></div>
        <div style="height:26px;display:flex;align-items:center;font-size:9.5px;color:var(--faint)">no data${st === 'offline' ? ' · offline ' + ago(r.d.last_seen) : ''}</div>
        <div style="font-size:9.5px;color:var(--faint)">last seen ${ago(r.d.last_seen)} ago</div></div>`;
    }
    const ys = downsample(r.s.ys, 60);
    const avg = r.s.ys.reduce((a, b) => a + b, 0) / r.s.ys.length;
    const sel = state.anSelected === r.d.id;
    return `<div class="mini-card${sel ? (st === 'onbatt' ? ' selected-warn' : ' selected') : ''}" data-id="${esc(r.d.id)}">
      <div style="display:flex;align-items:baseline"><span style="font-size:11.5px;font-weight:600">${esc(name(r.d))}</span>
        <span style="margin-left:auto;font-size:13px;font-weight:600${st === 'onbatt' ? ';color:var(--warn-text)' : ''}">${Math.round(r.last)}${metric === 'output_watts' ? ' W' : metric === 'input_voltage' ? ' V' : metric === 'energy_wh' ? ' Wh' : '%'}</span></div>
      ${sparkSVG(ys, 260, 26, r.color, 1.3, true)}
      <div style="font-size:9.5px;color:${sel && st === 'onbatt' ? 'var(--warn-text)' : 'var(--faint)'}">${sel ? 'selected — drill-down below' :
        `avg ${Math.round(avg)} · min ${Math.round(Math.min(...r.s.ys))} · max ${Math.round(Math.max(...r.s.ys))}`}</div></div>`;
  }).join('');
  $('anMinis').querySelectorAll('.mini-card[data-id]').forEach(el => el.onclick = () => {
    state.anSelected = state.anSelected === el.dataset.id ? null : el.dataset.id;
    drawAnalytics();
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
      <button class="btn btn-ghost" style="margin-left:auto" onclick="navigate('fleet','${esc(d.id)}')">Open device page →</button>
      <button class="btn btn-ghost" style="color:var(--text-2)" id="anClose">✕ Close</button>
    </div>
    <div style="display:flex;gap:16px;flex-wrap:wrap">
      <div id="anDrillChart" style="flex:1;min-width:300px"></div>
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
  const p2 = new uPlot(
    uplotOpts(holder2.clientWidth - 8 || 700, 120,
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

async function renderEvents() {
  const c = $('content');
  c.innerHTML = `
  <div style="display:grid;grid-template-columns:1.4fr 1fr;gap:16px;align-content:start" id="evGrid">
    <div style="grid-column:1/-1" class="page-head">
      <span class="page-title">Events &amp; alerting</span>
      <span class="page-sub" id="evSub"></span>
      <div class="chip-row" style="margin-left:auto" id="evChips">
        ${['all', 'power', 'battery', 'device'].map(f =>
          `<button class="chip${state.evFilter === f ? ' active' : ''}" data-f="${f}">${f[0].toUpperCase() + f.slice(1)}</button>`).join('')}
      </div>
    </div>
    <div>
      <div class="card">
        <div class="card-title" style="margin-bottom:10px">Timeline</div>
        <div id="evList"><span class="hint">Loading…</span></div>
      </div>
      <div class="card">
        <div class="card-title" style="margin-bottom:10px">Crash reports</div>
        <div id="cdList" class="hint">Loading…</div>
      </div>
    </div>
    <div style="display:flex;flex-direction:column;gap:12px">
      <div class="card" style="margin:0">
        <div style="display:flex;align-items:baseline;margin-bottom:10px">
          <span class="card-title">Alert rules</span>
          <span class="hint" style="margin-left:auto">built-in · fire on every matching event</span></div>
        <div style="display:flex;flex-direction:column;gap:8px;font-size:12px">
          ${[['Power lost / restored', 'all devices → all channels'],
             ['Battery low / shutdown imminent', 'all devices → all channels'],
             ['Overload / brownout', 'all devices → all channels'],
             ['Device offline / online', 'all devices → all channels'],
             ['Crash dump uploaded', 'all devices → all channels']].map(([r, s]) =>
            `<div style="display:flex;align-items:center;gap:8px"><span class="dot dot-sm dot-accent"></span>
              <span>${r}</span><span style="margin-left:auto;color:var(--dim);font-size:11px">${s}</span></div>`).join('')}
        </div>
      </div>
      <div class="card" style="margin:0">
        <div style="display:flex;align-items:baseline;margin-bottom:10px">
          <span class="card-title">Channels</span>
          <button class="btn btn-ghost" style="margin-left:auto;font-size:11.5px" id="chCfgToggle">Configure ▾</button></div>
        <div id="chList" style="display:flex;flex-direction:column;gap:8px;font-size:12px"></div>
        <div class="hint-faint" id="chResult" style="margin-top:10px"></div>
        <div id="chCfg" class="hidden" style="margin-top:12px;padding-top:12px;border-top:1px solid rgba(233,233,237,.07)">
          <div class="row">
            <div class="field"><label>Webhook URL (POST JSON)</label><input class="input" id="alWebhook"></div>
            <div class="field"><label>ntfy topic URL</label><input class="input" id="alNtfy" placeholder="https://ntfy.sh/my-ups"></div>
          </div>
          <div class="row" style="margin-top:8px">
            <div class="field"><label>Pushover app token</label><input class="input" id="alPoToken"></div>
            <div class="field"><label>Pushover user key</label><input class="input" id="alPoUser"></div>
          </div>
          <div class="row" style="margin-top:8px">
            <div class="field"><label>Telegram bot token</label><input class="input" id="alTgToken"></div>
            <div class="field"><label>Telegram chat ID</label><input class="input" id="alTgChat"></div>
          </div>
          <div style="display:flex;gap:8px;margin-top:10px">
            <button class="btn btn-primary" id="alSave">Save channels</button>
          </div>
        </div>
      </div>
      <div class="card" style="margin:0">
        <div style="display:flex;align-items:baseline;gap:8px;margin-bottom:8px">
          <span class="card-title">Server log</span>
          <button class="btn btn-ghost" style="margin-left:auto;font-size:11px" id="srvLogRefresh">Refresh</button>
          <button class="btn btn-ghost" style="font-size:11px" id="srvLogDownload">Download</button></div>
        <pre class="well" id="srvLogBox" style="max-height:300px;overflow:auto;white-space:pre-wrap;word-break:break-all">Click Refresh to load.</pre>
      </div>
    </div>
  </div>`;
  document.querySelector('#evGrid').style.gridTemplateColumns =
    matchMedia('(max-width: 720px)').matches ? '1fr' : '1.4fr 1fr';

  $('evChips').querySelectorAll('.chip').forEach(b => b.onclick = () => {
    state.evFilter = b.dataset.f;
    $('evChips').querySelectorAll('.chip').forEach(x => x.classList.toggle('active', x === b));
    paintTimeline();
  });
  $('chCfgToggle').onclick = () => $('chCfg').classList.toggle('hidden');

  loadTimeline();
  loadChannels();
  loadCoredumps();
  every(15000, loadTimeline);

  $('alSave').onclick = async () => {
    try {
      await api('alerts', { method: 'POST', body: JSON.stringify({
        webhook_url: $('alWebhook').value.trim(), ntfy_url: $('alNtfy').value.trim(),
        pushover_token: $('alPoToken').value.trim(), pushover_user: $('alPoUser').value.trim(),
        telegram_token: $('alTgToken').value.trim(), telegram_chat: $('alTgChat').value.trim(),
      })});
      toast('Alert channels saved');
      loadChannels();
    } catch (e) { toast('Save failed'); }
  };
  $('srvLogRefresh').onclick = loadSrvLog;
  $('srvLogDownload').onclick = async () => {
    const t = await loadSrvLog();
    const a = document.createElement('a');
    a.href = URL.createObjectURL(new Blob([t], { type: 'text/plain' }));
    a.download = 'upsmond-log.txt';
    a.click();
  };
}

async function loadTimeline() {
  try { state.events = (await api('events?limit=300')) || []; } catch (e) { return; }
  paintTimeline();
}
function paintTimeline() {
  const el = $('evList');
  if (!el) return;
  const alerts24 = state.events.filter(e =>
    Date.now() - new Date(e.ts).getTime() < 86400000 && kindMeta(e.kind).cls === 'kind-warn').length;
  if ($('evSub')) $('evSub').textContent = `last 24 h · ${alerts24} alert${alerts24 === 1 ? '' : 's'} fired`;
  const list = state.events.filter(e =>
    state.evFilter === 'all' || kindMeta(e.kind).cat === state.evFilter);
  el.innerHTML = list.slice(0, 60).map(e => {
    const m = kindMeta(e.kind);
    const t = new Date(e.ts);
    const time = Date.now() - t.getTime() < 86400000
      ? t.toTimeString().slice(0, 8)
      : Date.now() - t.getTime() < 172800000 ? 'yesterday' : ago(e.ts) + ' ago';
    const dev = state.devices.find(d => d.id === e.device);
    return `<div class="timeline-row">
      <span class="ev-time">${time}</span>
      <span class="ev-dev">${esc(dev ? name(dev) : e.device)}</span>
      <span class="${m.cls}">${esc(e.kind.replaceAll('_', ' '))}</span>
      <span style="color:var(--dim)">${esc(e.detail || '')}</span></div>`;
  }).join('') || '<span class="hint">No events recorded yet.</span>';
}

async function loadChannels() {
  const cfg = await api('alerts').catch(() => null);
  const el = $('chList');
  if (!el) return;
  if (!cfg) { el.innerHTML = '<span class="hint">Alerting unavailable.</span>'; return; }
  $('alWebhook').value = cfg.webhook_url || '';
  $('alNtfy').value = cfg.ntfy_url || '';
  $('alPoToken').value = cfg.pushover_token || '';
  $('alPoUser').value = cfg.pushover_user || '';
  $('alTgToken').value = cfg.telegram_token || '';
  $('alTgChat').value = cfg.telegram_chat || '';
  const chans = [
    ['ntfy', cfg.ntfy_url, cfg.ntfy_url],
    ['Telegram', cfg.telegram_chat, cfg.telegram_token && cfg.telegram_chat],
    ['Webhook', cfg.webhook_url, cfg.webhook_url],
    ['Pushover', cfg.pushover_user, cfg.pushover_token && cfg.pushover_user],
  ];
  el.innerHTML = chans.map(([label, target, on]) => `
    <div style="display:flex;align-items:center;gap:8px">
      <span class="dot dot-sm ${on ? 'dot-ok' : 'dot-idle'}"></span>
      <span style="font-weight:500">${label}</span>
      <span style="color:var(--dim);font-size:11px" class="mono">${on ? esc(String(target).slice(0, 34)) : 'not configured'}</span>
      ${on ? `<button class="btn btn-ghost" style="margin-left:auto;font-size:11px" data-test="${label}">Test</button>` : ''}
    </div>`).join('');
  el.querySelectorAll('[data-test]').forEach(b => b.onclick = async () => {
    $('chResult').textContent = 'sending test to all configured channels…';
    try {
      const res = await api('alerts/test', { method: 'POST' });
      $('chResult').textContent = Object.keys(res).length
        ? Object.entries(res).map(([k, v]) => `${k}: ${v}`).join(' · ')
        : 'no channels configured';
    } catch (e) { $('chResult').textContent = 'test failed'; }
  });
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
  if (s.mqtt_uri) chips.push('MQTT → ' + String(s.mqtt_uri).replace(/^mqtt:\/\//, '').replace(/:1883$/, ''));
  if (s.upload_mode !== undefined) chips.push('upload: ' + (['realtime', 'batched', 'auto'][s.upload_mode] || s.upload_mode));
  if (s.nut_enabled !== undefined) chips.push('NUT: ' + (s.nut_enabled ? 'on' : 'off'));
  if (s.hid_poll_ms) chips.push('poll: ' + s.hid_poll_ms + ' ms');
  if (s.batch_interval_s) chips.push('batch: ' + s.batch_interval_s + ' s');
  if (s.spill_to_flash) chips.push('spill to flash: on');
  if (s.wifi_tx_dbm !== undefined) chips.push('TX: ' + (s.wifi_tx_dbm === 0 ? 'auto' : s.wifi_tx_dbm + ' dBm'));
  for (const k of Object.keys(s)) {
    if (!['mqtt_uri', 'upload_mode', 'nut_enabled', 'hid_poll_ms', 'batch_interval_s', 'spill_to_flash', 'wifi_tx_dbm'].includes(k))
      chips.push(k + ': ' + JSON.stringify(s[k]));
  }
  return chips;
}

let profEditing = null; // profile name being edited (null = closed)

async function renderProfiles() {
  const c = $('content');
  c.innerHTML = `
  <div style="display:flex;align-items:baseline;gap:14px;margin-bottom:6px">
    <span class="page-title">Profiles</span>
    <button class="btn btn-primary" style="margin-left:auto" id="profNew">+ New profile</button>
  </div>
  <div style="font-size:12px;color:var(--text-2);line-height:1.6;max-width:720px;margin-bottom:16px">
    A profile is a settings template shared by a group of devices. Change it once and every
    assigned device applies it on its next check-in — within a minute. A device can still
    override any single setting on its own page; overrides always win.</div>
  <div style="display:flex;gap:14px;align-items:center;background:var(--surface);border-radius:8px;padding:10px 16px;margin-bottom:16px;font-size:11.5px;color:var(--text-2);flex-wrap:wrap">
    <span style="font-size:10px;letter-spacing:.08em;color:var(--dim);flex:none">HOW SETTINGS RESOLVE</span>
    <span class="pill-neutral" style="font-size:11.5px;padding:3px 10px">Profile defaults</span><span style="color:var(--faint)">→</span>
    <span class="pill-neutral" style="font-size:11.5px;padding:3px 10px">Per-device overrides</span><span style="color:var(--faint)">→</span>
    <span style="padding:3px 10px;border-radius:6px;border:1px solid var(--accent);color:var(--accent-light)">What the device runs</span>
    <span style="margin-left:auto;color:var(--faint)">shown as "effective config" on each device page</span>
  </div>
  <div class="grid-3" id="profCards" style="margin-bottom:14px"></div>
  <div id="profEditor"></div>`;

  const profs = await api('profiles').catch(() => []);
  await loadDevices();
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
  cards.push(`<div class="card" style="margin:0;border:1px dashed rgba(233,233,237,.15);display:grid;place-items:center;min-height:110px;cursor:pointer;background:var(--surface)" id="profNewCard">
    <div style="text-align:center;color:var(--dim);font-size:12px">+ New profile<br>
      <span style="font-size:10.5px;color:var(--faint)">start from a copy of "${esc(profs?.[0]?.name || 'default')}"</span></div></div>`);
  $('profCards').innerHTML = cards.join('');

  const openEditor = (nm) => { profEditing = nm; renderProfiles(); };
  document.querySelectorAll('[data-edit]').forEach(b => b.onclick = () =>
    openEditor(profEditing === b.dataset.edit ? null : b.dataset.edit));
  const newProfile = () => {
    const nm = prompt('New profile name:', 'default');
    if (!nm) return;
    const base = profs.find(p => p.name === (profs[0]?.name)) || { settings: {} };
    api('profiles', { method: 'POST', body: JSON.stringify({ name: nm, settings: { ...base.settings } }) })
      .then(() => { profEditing = nm; renderProfiles(); })
      .catch(() => toast('Create failed'));
  };
  $('profNew').onclick = newProfile;
  $('profNewCard').onclick = newProfile;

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
      <span class="hint">plain settings — no JSON needed</span>
      <a href="#" style="margin-left:auto;font-size:11px" id="profAdv">Advanced: edit as JSON</a></div>
    <div class="grid-4" style="gap:10px">
      <div class="field"><label>MQTT broker</label><input class="input" id="peMqtt" value="${esc(s.mqtt_uri || '')}" placeholder="mqtt://10.0.0.5:1883"></div>
      <div class="field"><label>Upload mode</label>
        <div class="seg seg-full" id="peUpload">
          ${['Realtime', 'Batched', 'Auto'].map((l, i) =>
            `<button class="seg-opt${upMode === i ? ' active' : ''}" data-v="${i}">${l}</button>`).join('')}
        </div></div>
      <div class="field"><label>HID poll interval (ms)</label><input class="input" id="pePoll" value="${esc(s.hid_poll_ms ?? '')}" placeholder="250"></div>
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
      <span style="font-size:11px;color:var(--dim)">Saving bumps the revision — assigned devices apply it within 60 s.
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
    } catch (e) { toast('Save failed'); }
  };
}

/* ================================================================
   Firmware (mockup 2c)
   ================================================================ */

async function renderFirmware() {
  const c = $('content');
  c.innerHTML = `
  <div class="page-head" style="margin-bottom:16px">
    <span class="page-title">Firmware</span>
    <span class="page-sub" id="fwSub"></span>
  </div>
  <div style="display:grid;grid-template-columns:1fr 1.3fr;gap:12px" id="fwGrid">
    <div class="card" style="margin:0">
      <div class="card-title" style="margin-bottom:10px">Versions</div>
      <div id="fwList" style="font-size:12.5px"><span class="hint">Loading…</span></div>
      <div class="field" style="margin-top:12px">
        <label>Upload ups_monitor.bin · bootloader · partition-table · ota-data · merged.bin</label>
        <div style="display:flex;gap:8px;flex-wrap:wrap">
          <input class="input" id="fwVersion" placeholder="version, e.g. 0.2.0" style="flex:1;min-width:120px">
          <select class="input" id="fwFileName" style="flex:1;min-width:150px">
            <option value="ups_monitor.bin">ups_monitor.bin (OTA app)</option>
            <option value="bootloader.bin">bootloader.bin</option>
            <option value="partition-table.bin">partition-table.bin</option>
            <option value="ota_data_initial.bin">ota_data_initial.bin</option>
            <option value="merged.bin">merged.bin (full factory image)</option>
          </select>
          <input id="fwFile" type="file" accept=".bin" class="hidden">
          <button class="btn btn-secondary" id="fwChoose" style="flex:none">Choose file</button>
          <button class="btn btn-primary" id="fwUpload" style="flex:none">Upload</button>
        </div>
        <div class="hint" id="fwChosen" style="margin-top:4px"></div>
      </div>
    </div>
    <div class="card" style="margin:0">
      <div style="display:flex;align-items:baseline;gap:10px;margin-bottom:12px">
        <span class="card-title" id="roTitle">Rollout</span>
        <span class="hint" style="margin-left:auto">devices update on next check-in</span></div>
      <div id="roBody"></div>
      <div style="display:flex;align-items:center;gap:10px;margin-top:14px;padding-top:12px;border-top:1px solid rgba(233,233,237,.07);flex-wrap:wrap">
        <span style="font-size:11px;color:var(--text-2);flex:1;min-width:220px">Rollback: a device that fails to boot the new
          image reverts to its previous partition automatically and reports its running version here.</span>
        <select class="input" id="rolloutSel" style="width:auto;flex:none"></select>
        <button class="btn btn-secondary" id="rolloutSet" style="flex:none">Set target</button>
      </div>
    </div>
  </div>`;
  if (matchMedia('(max-width: 720px)').matches) $('fwGrid').style.gridTemplateColumns = '1fr';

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
      if (!r.ok) throw new Error(r.status);
      toast(`Uploaded ${$('fwFileName').value} as ${version}`);
      loadFw();
    } catch (e) { toast('Upload failed'); }
  };
  $('rolloutSet').onclick = async () => {
    try {
      await api('rollout', { method: 'POST', body: JSON.stringify({ version: $('rolloutSel').value }) });
      toast('Rollout target set — devices update on next check-in');
      loadFw();
    } catch (e) { toast('Failed'); }
  };

  async function loadFw() {
    await loadDevices();
    const resp = await api('firmware').catch(() => null);
    if (!resp || !$('fwList')) return;
    const fws = resp.firmware || [];
    const target = resp.rollout || '';
    $('fwSub').textContent = target ? `rollout target ${target}` : 'no rollout target set';
    const countOn = v => state.devices.filter(d => d.fw === v).length;
    $('fwList').innerHTML = fws.map((f, i) => `
      <div style="display:flex;align-items:center;gap:10px;padding:8px 0;${i < fws.length - 1 ? 'border-bottom:1px solid var(--line-soft)' : ''}">
        <span class="mono" style="font-weight:600">${esc(f.version)}</span>
        ${f.rollout ? '<span class="tag tag-accent">ROLLOUT TARGET</span>' : ''}
        <span style="margin-left:auto;color:var(--dim);font-size:11px">${r1(f.size / 1048576)} MB${countOn(f.version) ? ` · ${countOn(f.version)} device${countOn(f.version) === 1 ? '' : 's'}` : ''}</span>
      </div>`).join('') || '<span class="hint">No firmware uploaded yet.</span>';
    $('rolloutSel').innerHTML = '<option value="">— none —</option>' +
      fws.map(f => `<option ${f.rollout ? 'selected' : ''}>${esc(f.version)}</option>`).join('');

    // rollout progress
    const body = $('roBody');
    if (!target) {
      body.innerHTML = '<div class="hint">Set a rollout target below — unpinned devices update to it on their next check-in (≤60 s).</div>';
      return;
    }
    const eligible = state.devices.filter(d => !d.target_fw);
    const pinned = state.devices.filter(d => d.target_fw && d.target_fw !== target);
    const offline = eligible.filter(d => !d.online && d.fw !== target);
    const done = eligible.filter(d => d.fw === target);
    const updating = eligible.filter(d => d.online && d.fw !== target);
    const pct = eligible.length ? Math.round(done.length / eligible.length * 100) : 0;
    $('roTitle').textContent = `Rollout — ${target}`;
    const notes = [
      ...pinned.map(d => `${esc(name(d))} pinned to ${esc(d.target_fw)} (skipped)`),
      ...offline.map(d => `${esc(name(d))} offline (will update on return)`),
    ].join(' · ');
    body.innerHTML = `
      <div style="display:flex;font-size:12px;margin-bottom:5px">
        <span style="font-weight:500">Fleet</span>
        <span style="margin-left:auto;color:${done.length === eligible.length ? 'var(--ok)' : 'var(--accent-light)'}">
          ${done.length === eligible.length ? `done · ${done.length}/${eligible.length}` : `updating · ${done.length}/${eligible.length}`}</span></div>
      <div class="progress"><div class="${done.length === eligible.length ? 'fill-ok' : ''}" style="width:${pct}%"></div></div>
      ${updating.length ? `<div class="hint-faint" style="margin-top:3px">waiting on ${updating.map(d => esc(name(d))).join(', ')}</div>` : ''}
      ${notes ? `<div class="hint-faint" style="margin-top:3px">${notes}</div>` : ''}`;
  }
  loadFw();
  every(10000, loadFw);
}

/* ================================================================
   Add device (mockup 4a)
   ================================================================ */

async function renderAdd() {
  const c = $('content');
  c.innerHTML = `
  <div style="display:flex;gap:0">
  <div style="flex:1;min-width:0;max-width:820px">
    <div class="page-title" style="margin-bottom:4px">Add a device</div>
    <div style="font-size:12px;color:var(--text-2);margin-bottom:20px">Plug in a blank ESP32-S3 — the flasher
      installs the firmware, joins your WiFi and pairs it with this server. About 2 minutes, no typing on the board.</div>
    <div style="display:flex;flex-direction:column;gap:12px">
      <div class="card" style="margin:0;display:flex;gap:14px;align-items:flex-start">
        <div class="step-num">1</div>
        <div style="flex:1"><div style="font-size:13.5px;font-weight:600;margin-bottom:3px">Plug the board into this computer</div>
          <div style="font-size:12px;color:var(--text-2);line-height:1.55">Use the board's
            <b style="color:var(--chip-text);font-weight:500">UART</b> USB port and a data cable.
            Any ESP32-S3 with PSRAM works — e.g. DevKitC-1 N8R8.</div></div>
      </div>
      <div class="card outline-accent" style="margin:0;display:flex;gap:14px;align-items:flex-start">
        <div class="step-num">2</div>
        <div style="flex:1"><div style="font-size:13.5px;font-weight:600;margin-bottom:3px">Install</div>
          <div style="font-size:12px;color:var(--text-2);line-height:1.55;margin-bottom:10px">One click flashes firmware
            <b style="color:var(--chip-text);font-weight:500" id="addFwVer">…</b>, provisions WiFi from your saved
            networks and pairs with this server using the join token — all over the cable, automatically.</div>
          <a class="btn btn-primary" style="font-size:13px;padding:7px 18px" href="/flash/">Install &amp; pair</a>
          <div style="display:flex;gap:14px;margin-top:12px;font-size:11px;color:var(--dim);flex-wrap:wrap">
            <span>WiFi: <b style="color:var(--chip-text);font-weight:500" id="addWifi">…</b>
              <a href="#" id="addWifiChange">change</a></span>
            <span>Join token: <b style="color:var(--chip-text);font-weight:500">applied automatically</b></span>
          </div></div>
      </div>
      <div class="card" style="margin:0;display:flex;gap:14px;align-items:flex-start;opacity:.6">
        <div class="step-num dim">3</div>
        <div style="flex:1"><div style="font-size:13.5px;font-weight:600;margin-bottom:3px">Move it to the UPS</div>
          <div style="font-size:12px;color:var(--text-2);line-height:1.55">Unplug from this computer, connect to the
            UPS's USB port. It appears in Fleet and Home Assistant within a minute — named after the UPS model it finds.</div></div>
      </div>
    </div>
    <div style="display:flex;gap:20px;margin-top:18px;font-size:11.5px;flex-wrap:wrap">
      <span style="color:var(--dim)">Requires Chrome or Edge (WebSerial)</span>
      <a href="#" id="wifiToggle" style="margin-left:auto">Saved WiFi networks (<span id="wifiCount">0</span>)</a>
      <a href="#" id="manualToggle">Pair an already-flashed device instead</a>
    </div>
    <div class="card hidden" id="wifiCard" style="margin-top:12px">
      <div class="card-title" style="margin-bottom:4px">Saved WiFi networks</div>
      <div style="font-size:11px;color:var(--dim);margin-bottom:10px">The flasher provisions new boards with these
        automatically — no retyping per install. The first network that works is used.
        <b>Must be 2.4 GHz</b> — ESP32 radios cannot see 5/6 GHz-only SSIDs.</div>
      <div id="wifiRows" style="display:flex;flex-direction:column;gap:8px"></div>
      <div style="display:flex;gap:8px;margin-top:10px">
        <button class="btn btn-ghost" id="wifiAdd">+ Add network</button>
        <button class="btn btn-primary" id="wifiSave">Save networks</button>
      </div>
    </div>
    <div class="card hidden" id="manualCard" style="margin-top:12px">
      <div class="card-title" style="margin-bottom:4px">Manual pairing</div>
      <div style="font-size:12px;color:var(--text-2);line-height:1.6">On an already-flashed device, open its web UI →
        Settings → Fleet server, set the server URL to <code>${esc(location.origin)}</code> and paste the join token:
        <div class="well" style="margin-top:8px;user-select:all" id="joinToken">…</div></div>
    </div>
  </div>
  <div class="desktop-only" style="flex:none;width:246px;padding-left:26px">
    <div class="card" style="margin:0">
      <div style="font-size:11.5px;font-weight:600;margin-bottom:8px">Why it's this easy</div>
      <div style="font-size:11px;color:var(--text-2);line-height:1.65">The flasher speaks Improv over the serial
        cable — WiFi and the pairing token go in during the flash, so the board never needs its own setup portal.</div>
      <div style="font-size:11px;color:var(--dim);line-height:1.65;margin-top:10px" id="lastAdded"></div>
    </div>
  </div>
  </div>`;

  $('wifiToggle').onclick = e => { e.preventDefault(); $('wifiCard').classList.toggle('hidden'); };
  $('addWifiChange').onclick = e => { e.preventDefault(); $('wifiCard').classList.remove('hidden'); };
  $('manualToggle').onclick = e => { e.preventDefault(); $('manualCard').classList.toggle('hidden'); };

  api('join-token').then(t => { $('joinToken').textContent = t.join_token; }).catch(() => {});
  fetch('/flash/manifest.json').then(r => r.ok ? r.json() : null)
    .then(m => { $('addFwVer').textContent = m ? m.version : 'not uploaded yet'; })
    .catch(() => { $('addFwVer').textContent = '–'; });
  await loadDevices();
  const last = [...state.devices].sort((a, b) => new Date(b.created_at) - new Date(a.created_at))[0];
  $('lastAdded').innerHTML = last
    ? `Last added: <b style="color:var(--chip-text);font-weight:500">${esc(name(last))}</b> · ${ago(last.created_at)} ago`
    : 'No devices added yet — this will be your first.';

  let nets = await api('wifi').catch(() => []);
  if (!nets.length) nets = [{ ssid: '', password: '' }];
  const paintWifi = () => {
    $('wifiCount').textContent = nets.filter(n => n.ssid).length;
    $('addWifi').textContent = nets.find(n => n.ssid)?.ssid
      ? nets.filter(n => n.ssid).map(n => n.ssid).join(', ') + ' (saved, 2.4 GHz)' : 'none saved yet';
    $('wifiRows').innerHTML = nets.map((n, i) => `
      <div style="display:flex;gap:8px">
        <input class="input wifiSsid" data-i="${i}" value="${esc(n.ssid)}" placeholder="MyNetwork">
        <input class="input wifiPass" data-i="${i}" type="password" value="${esc(n.password)}" placeholder="password">
        <button class="btn btn-ghost" data-del="${i}" style="flex:none">✕</button>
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
  <div class="page-head" style="margin-bottom:14px">
    <span class="page-title">Live</span>
    <span style="display:flex;align-items:center;gap:6px;font-size:11px;color:var(--ok)" id="liveStatus">
      <span class="dot dot-sm dot-ok"></span>connecting…</span>
    <div style="margin-left:auto;display:flex;gap:8px;align-items:center">
      <input class="input" id="liveFilterText" placeholder="filter: device or metric…" style="width:210px;min-height:30px;font-size:12px">
      <button class="btn btn-secondary" id="livePause">⏸ Pause</button>
    </div>
  </div>
  <div class="ticker-row" id="liveTicker"></div>
  <div class="card">
    <div style="display:flex;align-items:baseline;gap:10px;margin-bottom:10px;flex-wrap:wrap">
      <span class="card-title">Change stream</span>
      <span class="hint">µs timestamps · newest first · state changes highlighted</span>
      <div class="chip-row" style="margin-left:auto" id="liveChips">
        ${['all', 'power', 'battery', 'state'].map(f =>
          `<button class="chip chip-sm${liveState.filter === f ? ' active' : ''}" data-f="${f}">${f[0].toUpperCase() + f.slice(1)}</button>`).join('')}
      </div>
    </div>
    <div class="mono" id="liveRows" style="font-size:11px;line-height:2.05;color:var(--text-2)">
      <span class="hint">Waiting for changes… (devices upload in realtime mode as values change)</span>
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
    $('livePause').textContent = liveState.paused ? '▶ Resume' : '⏸ Pause';
    paintStatus();
  };

  await loadDevices();
  paintTicker();
  every(3000, async () => { await loadDevices(); paintTicker(); paintStatus(); });

  sse = new EventSource('/api/v1/admin/stream');
  sse.onopen = paintStatus;
  sse.onerror = () => {
    const el = $('liveStatus');
    if (el) el.innerHTML = '<span class="dot dot-sm dot-warn"></span><span class="warn-text">reconnecting…</span>';
  };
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
      row.state = m.value === 0 ? 'power lost · alert fired' : 'power restored';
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
    if (liveState.paused) {
      liveState.buffered.unshift(row);
      paintStatus();
      return;
    }
    liveState.rows.unshift(row);
    if (liveState.rows.length > 300) liveState.rows.length = 300;
    paintStream();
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
      <span style="color:var(--faint);flex:none;width:136px">${time}</span>
      <span style="flex:none;width:110px;color:var(--text);overflow:hidden;text-overflow:ellipsis">${esc(devName(r.device))}</span>
      <span style="flex:1;overflow:hidden;text-overflow:ellipsis">${esc(r.field)}</span>
      <span style="color:${valCol};flex:none;min-width:110px${isState ? ';font-weight:600' : ''}">${change}</span>
      <span style="color:${warn ? 'var(--warn-text)' : 'var(--faint)'}">${r.state ? 'STATE · ' + esc(r.state) : esc(r.note || '')}</span>
    </div>`;
  }).join('');
}

/* ---------- boot ---------- */

loadServerStatus();
setInterval(loadServerStatus, 60000);
loadDevices().then(() => { route(); loadTimeline(); refreshEnergyToday(); });
setInterval(loadDevices, 15000); // background: keeps badge/footer fresh on any page
