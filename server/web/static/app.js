/* UPS Fleet dashboard */
const $ = id => document.getElementById(id);
const api = (p, opt) => fetch('/api/v1/admin/' + p, opt).then(r => {
  if (!r.ok) throw new Error(r.status);
  const ct = r.headers.get('content-type') || '';
  return ct.includes('json') ? r.json() : r.text();
});

let toastTimer;
function toast(msg) {
  const t = $('toast');
  t.textContent = msg;
  t.style.display = 'block';
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => t.style.display = 'none', 3500);
}

document.querySelectorAll('nav button').forEach(b => b.onclick = () => {
  document.querySelectorAll('nav button').forEach(x => x.classList.remove('active'));
  b.classList.add('active');
  document.querySelectorAll('main > section').forEach(s => s.classList.add('hidden'));
  $('tab-' + b.dataset.tab).classList.remove('hidden');
  if (b.dataset.tab === 'events') loadEvents();
  if (b.dataset.tab === 'profiles') loadProfiles();
  if (b.dataset.tab === 'firmware') loadFirmware();
  if (b.dataset.tab === 'setup') loadSetup();
});

function ago(iso) {
  const s = (Date.now() - new Date(iso).getTime()) / 1000;
  if (s < 0 || isNaN(s)) return '–';
  if (s < 90) return Math.round(s) + 's ago';
  if (s < 5400) return Math.round(s / 60) + 'm ago';
  if (s < 172800) return Math.round(s / 3600) + 'h ago';
  return Math.round(s / 86400) + 'd ago';
}
const esc = s => String(s ?? '').replace(/[&<>"]/g,
  c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]));

/* ---------- devices ---------- */

let selectedDevice = null;

function liveVal(d, field) {
  return d.live && d.live[field] !== undefined ? d.live[field] : null;
}

async function loadDevices() {
  let devices;
  try { devices = await api('devices'); } catch (e) { return; }
  const online = devices.filter(d => d.online).length;
  $('summary').textContent = `${online}/${devices.length} online`;

  const rows = devices.map(d => {
    const load = liveVal(d, 'load_percent');
    const batt = liveVal(d, 'battery_percent');
    const watts = liveVal(d, 'output_watts');
    const ac = liveVal(d, 'ac_present');
    let status = d.online ? 'online' : 'offline';
    let pill = d.online ? 'ok' : 'bad';
    if (d.online && ac === 0) { status = 'ON BATTERY'; pill = 'bad'; }
    return `<tr class="click" data-id="${esc(d.id)}">
      <td><span class="dot ${d.online ? 'on' : ''}"></span></td>
      <td>${esc(d.name || d.id)}</td>
      <td>${esc(d.ups?.product || '–')}</td>
      <td><span class="pill ${pill}">${status}</span></td>
      <td>${load !== null ? load + '%' : '–'}</td>
      <td>${batt !== null ? batt + '%' : '–'}</td>
      <td>${watts !== null ? watts + ' W' : '–'}</td>
      <td>${esc(d.fw)}</td>
      <td>${d.health?.rssi ? d.health.rssi + ' dBm' : '–'}</td>
      <td>${ago(d.last_seen)}</td>
    </tr>`;
  });
  $('deviceRows').innerHTML = rows.join('') ||
    '<tr><td colspan="10" class="muted">No devices yet — use the Add Device tab.</td></tr>';
  document.querySelectorAll('#deviceRows tr.click').forEach(tr =>
    tr.onclick = () => showDevice(tr.dataset.id));
}
setInterval(loadDevices, 5000);
loadDevices();

/* ---------- device detail ---------- */

const CHARTS = [
  { metric: 'output_watts', label: 'Output power (W)', color: '#4da3ff' },
  { metric: 'input_voltage', label: 'Input voltage (V)', color: '#3ecf8e' },
  { metric: 'battery_percent', label: 'Battery (%)', color: '#f5b83d' },
  { metric: 'load_percent', label: 'Load (%)', color: '#c084fc' },
  { metric: 'runtime_seconds', label: 'Runtime (s) — battery health trend', color: '#f56b6b' },
  { metric: 'energy_wh', label: 'Energy (Wh)', color: '#5eead4' },
];
const RANGES = [['15m', 900], ['1h', 3600], ['6h', 21600], ['24h', 86400], ['7d', 604800]];
let chartRange = 3600;
let plots = [];

async function showDevice(id) {
  selectedDevice = id;
  let info;
  try { info = await api('devices/' + encodeURIComponent(id)); } catch (e) { return; }
  const d = info.device;
  const box = $('deviceDetail');
  box.classList.remove('hidden');
  box.innerHTML = `
  <div class="card">
    <h2>${esc(d.name || d.id)} <span class="muted">(${esc(d.id)})</span></h2>
    <div class="grid">
      <div class="stat"><div class="v">${esc(d.ups?.product || '–')}</div><div class="k">UPS model</div></div>
      <div class="stat"><div class="v">${esc(d.fw)}</div><div class="k">Firmware</div></div>
      <div class="stat"><div class="v"><a href="http://${esc(d.ip)}/" target="_blank">${esc(d.ip)}</a>
        <a href="http://${esc(d.ip)}/api/v1/logs" target="_blank" class="muted" style="font-size:.75rem">(logs)</a></div><div class="k">Device UI</div></div>
      <div class="stat"><div class="v">${d.health?.buffered ?? 0}</div><div class="k">Buffered records</div></div>
      <div class="stat"><div class="v">${d.health?.dropped ?? 0}</div><div class="k">Dropped records</div></div>
      <div class="stat"><div class="v">${d.health ? Math.round(d.health.heap_free / 1024) + ' KB' : '–'}</div><div class="k">Free heap</div></div>
      <div class="stat"><div class="v"${d.health?.tx_auto && d.health.tx_dbm < 20 ? ' style="color:var(--warn)"' : ''}>${d.health?.tx_dbm ? d.health.tx_dbm + ' dBm' + (d.health.tx_auto ? ' (auto)' : '') : '–'}</div><div class="k">WiFi TX power</div></div>
    </div>
    ${d.health?.tx_auto && d.health.tx_dbm && d.health.tx_dbm < 20 ?
      '<p class="muted" style="color:var(--warn);margin-top:.7rem">⚠ TX power was auto-reduced after brownout resets — this board’s power supply is marginal. Full power returns automatically once it runs stable (2 dBm per 24 h).</p>' : ''}
    <div class="range" id="rangeBtns" style="margin-top:1rem">
      ${RANGES.map(([l, s]) =>
        `<button data-s="${s}" class="${s === chartRange ? 'active' : ''}">${l}</button>`).join('')}
    </div>
    <div id="charts"></div>
  </div>
  <div class="card"><h2>Configuration</h2>
    <div class="row">
      <div><label>Name</label><input id="devName" value="${esc(d.name)}"></div>
      <div><label>Group</label><input id="devGroup" value="${esc(d.group || '')}"></div>
      <div><label>Profile</label><input id="devProfile" value="${esc(d.profile || '')}"></div>
      <div><label>Pin firmware (empty = rollout)</label><input id="devTargetFw" value="${esc(d.target_fw || '')}"></div>
    </div>
    <label>Per-device overrides (JSON)</label>
    <textarea id="devOverrides">${esc(JSON.stringify(d.overrides || {}, null, 2))}</textarea>
    <p class="muted">Effective config now: <code>${esc(JSON.stringify(info.effective_config))}</code>
      · rev ${info.config_rev} · applied on the device's next check-in (≤60 s).</p>
    <button class="btn" id="devSave">Push config</button>
    <button class="btn danger" id="devDelete">Remove device</button>
  </div>
  <div class="card"><h2>UPS controls</h2>
    <p class="muted">Sent straight from this browser to the device at ${esc(d.ip)}.</p>
    <button class="btn ghost" id="devTest">Run self-test</button>
    <button class="btn ghost" id="devBeepOn">Beeper on</button>
    <button class="btn ghost" id="devBeepOff">Beeper off</button>
    <span id="devCtlResult" class="muted"></span>
  </div>`;

  $('rangeBtns').querySelectorAll('button').forEach(b => b.onclick = () => {
    chartRange = +b.dataset.s;
    showDevice(id);
  });
  $('devSave').onclick = async () => {
    let overrides;
    try { overrides = JSON.parse($('devOverrides').value || '{}'); }
    catch (e) { return toast('Overrides JSON is invalid'); }
    try {
      await api('devices/' + encodeURIComponent(id) + '/config', {
        method: 'POST',
        body: JSON.stringify({
          name: $('devName').value, group: $('devGroup').value,
          profile: $('devProfile').value, overrides,
          target_fw: $('devTargetFw').value,
        }),
      });
      toast('Config pushed — device applies it within a minute');
    } catch (e) { toast('Save failed'); }
  };
  const devCtl = async (path, body, label) => {
    $('devCtlResult').textContent = '…';
    try {
      const r = await fetch(`http://${d.ip}/api/v1/ups/${path}`,
        { method: 'POST', body: JSON.stringify(body) });
      $('devCtlResult').textContent = r.ok ? label + ' ✓' : 'failed (HTTP ' + r.status + ')';
    } catch (e) { $('devCtlResult').textContent = 'device unreachable from this browser'; }
  };
  $('devTest').onclick = () => confirm('Run a quick battery self-test?') &&
    devCtl('test', {}, 'self-test started');
  $('devBeepOn').onclick = () => devCtl('beeper', { enable: true }, 'beeper on');
  $('devBeepOff').onclick = () => devCtl('beeper', { enable: false }, 'beeper off');

  $('devDelete').onclick = async () => {
    if (!confirm('Remove this device from the fleet? (It will re-register if it checks in again.)')) return;
    await api('devices/' + encodeURIComponent(id), { method: 'DELETE' });
    box.classList.add('hidden');
    loadDevices();
  };

  renderCharts(id);
}

async function renderCharts(id) {
  plots.forEach(p => p.destroy());
  plots = [];
  const holder = $('charts');
  holder.innerHTML = '';
  const end = Math.floor(Date.now() / 1000);
  const start = end - chartRange;

  for (const c of CHARTS) {
    let resp;
    try {
      resp = await api(`query?device=${encodeURIComponent(id)}&metric=${c.metric}&start=${start}&end=${end}`);
    } catch (e) { continue; }
    const series = resp?.data?.result?.[0];
    if (!series || !series.values?.length) continue;

    const xs = series.values.map(v => +v[0]);
    const ys = series.values.map(v => +v[1]);
    const div = document.createElement('div');
    div.className = 'chartbox';
    holder.appendChild(div);

    const plot = new uPlot({
      width: Math.min(1100, holder.clientWidth || 900),
      height: 180,
      title: c.label,
      series: [{}, { stroke: c.color, width: 2, label: c.label, spanGaps: true }],
      axes: [
        { stroke: '#8b98b3', grid: { stroke: '#2a3550' } },
        { stroke: '#8b98b3', grid: { stroke: '#2a3550' } },
      ],
      cursor: { drag: { x: true, y: false } },
    }, [xs, ys], div);
    plots.push(plot);
  }
  if (!holder.children.length) {
    holder.innerHTML = '<p class="muted">No data yet for this range.</p>';
  }
}

/* ---------- events ---------- */

async function loadAlerts() {
  const c = await api('alerts').catch(() => null);
  if (!c) return;
  $('alWebhook').value = c.webhook_url || '';
  $('alNtfy').value = c.ntfy_url || '';
  $('alPoToken').value = c.pushover_token || '';
  $('alPoUser').value = c.pushover_user || '';
  $('alTgToken').value = c.telegram_token || '';
  $('alTgChat').value = c.telegram_chat || '';
}

$('alSave').onclick = async () => {
  try {
    await api('alerts', { method: 'POST', body: JSON.stringify({
      webhook_url: $('alWebhook').value.trim(), ntfy_url: $('alNtfy').value.trim(),
      pushover_token: $('alPoToken').value.trim(), pushover_user: $('alPoUser').value.trim(),
      telegram_token: $('alTgToken').value.trim(), telegram_chat: $('alTgChat').value.trim(),
    })});
    toast('Alert settings saved');
  } catch (e) { toast('Save failed'); }
};
$('alTest').onclick = async () => {
  $('alResult').textContent = 'sending…';
  try {
    const res = await api('alerts/test', { method: 'POST' });
    $('alResult').textContent = Object.keys(res).length
      ? Object.entries(res).map(([k, v]) => `${k}: ${v}`).join(' · ')
      : 'no channels configured';
  } catch (e) { $('alResult').textContent = 'test failed'; }
};

async function loadCoredumps() {
  const cds = await api('coredumps').catch(() => []);
  $('cdList').innerHTML = (cds || []).map(c =>
    `<div style="padding:.3rem 0">
      <a href="/api/v1/admin/coredumps/${encodeURIComponent(c.name)}">${esc(c.name)}</a>
      <span class="muted">${Math.round(c.size / 1024)} KB · ${new Date(c.time).toLocaleString()}</span>
    </div>`).join('') || '<p class="muted">No crash reports — that\'s a good thing.</p>';
}

async function loadEvents() {
  loadAlerts();
  loadCoredumps();
  const evs = await api('events?limit=300').catch(() => []);
  $('eventList').innerHTML = evs.map(e =>
    `<li><span class="ts">${new Date(e.ts).toLocaleString()}</span>
     <b>${esc(e.device)}</b>
     <span class="kind-${esc(e.kind)}">${esc(e.kind.replaceAll('_', ' '))}</span>
     <span class="muted">${esc(e.detail || '')}</span></li>`).join('') ||
    '<li class="muted">No events recorded yet.</li>';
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
$('srvLogRefresh').onclick = loadSrvLog;
$('srvLogDownload').onclick = async () => {
  const t = await loadSrvLog();
  const a = document.createElement('a');
  a.href = URL.createObjectURL(new Blob([t], { type: 'text/plain' }));
  a.download = 'upsmond-log.txt';
  a.click();
};

/* ---------- profiles ---------- */

async function loadProfiles() {
  const profs = await api('profiles').catch(() => []);
  $('profList').innerHTML = (profs || []).map(p =>
    `<div style="padding:.4rem 0;border-top:1px solid var(--line)">
      <b>${esc(p.name)}</b> <code>${esc(JSON.stringify(p.settings))}</code>
      <a href="#" data-name="${esc(p.name)}" class="editProf">edit</a></div>`).join('') ||
    '<p class="muted">No profiles yet.</p>';
  document.querySelectorAll('.editProf').forEach(a => a.onclick = ev => {
    ev.preventDefault();
    const p = profs.find(x => x.name === a.dataset.name);
    $('profName').value = p.name;
    $('profSettings').value = JSON.stringify(p.settings, null, 2);
  });
}

$('profSave').onclick = async () => {
  let settings;
  try { settings = JSON.parse($('profSettings').value || '{}'); }
  catch (e) { return toast('Settings JSON is invalid'); }
  const name = $('profName').value.trim();
  if (!name) return toast('Profile needs a name');
  try {
    await api('profiles', { method: 'POST', body: JSON.stringify({ name, settings }) });
    toast('Profile saved — assigned devices update within a minute');
    loadProfiles();
  } catch (e) { toast('Save failed'); }
};

/* ---------- firmware ---------- */

async function loadFirmware() {
  const resp = await api('firmware').catch(() => null);
  if (!resp) return;
  const fws = resp.firmware || [];
  $('fwList').innerHTML = fws.map(f =>
    `<div style="padding:.3rem 0"><code>${esc(f.version)}</code>
     ${Math.round(f.size / 1024)} KB
     ${f.rollout ? '<span class="pill ok">rollout target</span>' : ''}</div>`).join('') ||
    '<p class="muted">No firmware uploaded yet.</p>';
  $('rolloutSel').innerHTML = '<option value="">— none —</option>' +
    fws.map(f => `<option ${f.rollout ? 'selected' : ''}>${esc(f.version)}</option>`).join('');
}

$('fwUpload').onclick = async () => {
  const version = $('fwVersion').value.trim();
  const file = $('fwFile').files[0];
  if (!version || !file) return toast('Version and file required');
  const name = $('fwFileName').value;
  try {
    const r = await fetch(`/api/v1/admin/firmware?version=${encodeURIComponent(version)}&file=${encodeURIComponent(name)}`,
      { method: 'POST', body: file });
    if (!r.ok) throw new Error(r.status);
    toast(`Uploaded ${name} as ${version}`);
    loadFirmware();
  } catch (e) { toast('Upload failed'); }
};

$('rolloutSet').onclick = async () => {
  try {
    await api('rollout', {
      method: 'POST',
      body: JSON.stringify({ version: $('rolloutSel').value }),
    });
    toast('Rollout target set — devices update on next check-in');
    loadFirmware();
  } catch (e) { toast('Failed'); }
};

/* ---------- setup ---------- */

async function loadSetup() {
  $('srvUrl').textContent = location.origin;
  const t = await api('join-token').catch(() => null);
  if (t) $('joinToken').textContent = t.join_token;
  const nets = await api('wifi').catch(() => []);
  renderWifiRows(nets.length ? nets : [{ ssid: '', password: '' }]);
}

function renderWifiRows(nets) {
  $('wifiRows').innerHTML = nets.map((n, i) => `<tr>
    <td><input class="wifiSsid" value="${esc(n.ssid)}" placeholder="MyNetwork"></td>
    <td><input class="wifiPass" type="password" value="${esc(n.password)}"></td>
    <td><button class="btn ghost wifiDel" data-i="${i}" style="margin:0">✕</button></td>
  </tr>`).join('');
  document.querySelectorAll('.wifiDel').forEach(b => b.onclick = () => {
    const nets = readWifiRows();
    nets.splice(+b.dataset.i, 1);
    renderWifiRows(nets.length ? nets : [{ ssid: '', password: '' }]);
  });
}

function readWifiRows() {
  const ssids = [...document.querySelectorAll('.wifiSsid')];
  const passes = [...document.querySelectorAll('.wifiPass')];
  return ssids.map((s, i) => ({ ssid: s.value.trim(), password: passes[i].value }));
}

$('wifiAdd').onclick = () => renderWifiRows([...readWifiRows(), { ssid: '', password: '' }]);
$('wifiSave').onclick = async () => {
  try {
    await api('wifi', {
      method: 'POST',
      body: JSON.stringify({ networks: readWifiRows().filter(n => n.ssid) }),
    });
    toast('WiFi networks saved — the flasher will use them automatically');
  } catch (e) { toast('Save failed'); }
};
