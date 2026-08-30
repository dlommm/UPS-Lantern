/* Provision & pair: speak Improv-serial to the freshly flashed board — push a
 * saved WiFi network (no retyping), learn the board's IP, then hand it this
 * server's URL + join token over its HTTP API.
 * Improv spec: https://www.improv-wifi.com/serial/ */

const status = msg => { document.getElementById('pairStatus').textContent = msg; };

const MAGIC = [0x49, 0x4D, 0x50, 0x52, 0x4F, 0x56]; // "IMPROV"
const T_CURRENT_STATE = 0x01, T_ERROR_STATE = 0x02, T_RPC_COMMAND = 0x03,
      T_RPC_RESULT = 0x04;
const CMD_WIFI_SETTINGS = 0x01, CMD_GET_CURRENT_STATE = 0x02;
const STATE_PROVISIONED = 0x04;
const ERR_UNABLE_CONNECT = 0x03;

// Warn up front when the server has no firmware published yet.
(async () => {
  try {
    const r = await fetch('/flash/manifest.json');
    if (r.status === 404) {
      document.getElementById('pubOrigin').textContent = location.origin;
      document.getElementById('fwWarning').style.display = 'block';
    }
  } catch (e) { /* install button will surface it */ }
})();

function buildPacket(type, data) {
  const pkt = [...MAGIC, 1, type, data.length, ...data];
  let sum = 0;
  for (const b of pkt) sum = (sum + b) & 0xFF;
  pkt.push(sum);
  return new Uint8Array(pkt);
}

// Improv session over an open SerialPort: background read loop feeds a frame
// queue; waitFrame() consumes it.
class Improv {
  constructor(port) {
    this.port = port;
    this.queue = [];
    this.waiter = null;
    this.buf = [];
  }
  start() {
    this.reader = this.port.readable.getReader();
    this.writer = this.port.writable.getWriter();
    this.running = true;
    (async () => {
      try {
        while (this.running) {
          const { value, done } = await this.reader.read();
          if (done) break;
          if (value) this.feed(value);
        }
      } catch (e) { /* port closed */ }
    })();
  }
  feed(chunk) {
    for (const b of chunk) {
      this.buf.push(b);
      while (this.buf.length && this.buf.length <= MAGIC.length &&
             this.buf[this.buf.length - 1] !== MAGIC[this.buf.length - 1]) {
        this.buf.shift();
        while (this.buf.length && this.buf[0] !== MAGIC[0]) this.buf.shift();
      }
      if (this.buf.length < 10) continue;
      const dlen = this.buf[8];
      if (this.buf.length < 10 + dlen) continue;
      const frame = this.buf.slice(0, 10 + dlen);
      this.buf = this.buf.slice(10 + dlen);
      let sum = 0;
      for (let i = 0; i < 9 + dlen; i++) sum = (sum + frame[i]) & 0xFF;
      if (sum !== frame[9 + dlen]) continue;
      const f = { type: frame[7], data: frame.slice(9, 9 + dlen) };
      if (this.waiter) { const w = this.waiter; this.waiter = null; w(f); }
      else this.queue.push(f);
    }
  }
  waitFrame(timeoutMs) {
    if (this.queue.length) return Promise.resolve(this.queue.shift());
    return new Promise((res, rej) => {
      const t = setTimeout(() => { this.waiter = null; rej(new Error('timeout')); },
        timeoutMs);
      this.waiter = f => { clearTimeout(t); res(f); };
    });
  }
  async send(type, data) { await this.writer.write(buildPacket(type, data)); }
  async close() {
    this.running = false;
    try { await this.reader.cancel(); } catch (e) {}
    try { this.reader.releaseLock(); this.writer.releaseLock(); } catch (e) {}
    try { await this.port.close(); } catch (e) {}
  }
}

const urlFromResult = data => {
  // RPC result payload: [cmd, total, len, url...]
  if (data.length < 4) return null;
  const len = data[2];
  return new TextDecoder().decode(new Uint8Array(data.slice(3, 3 + len)));
};

// Poll device state; returns {state, url?}. Retries — the board may be booting.
async function getState(imp) {
  for (let attempt = 0; attempt < 6; attempt++) {
    await imp.send(T_RPC_COMMAND, [CMD_GET_CURRENT_STATE, 0]);
    const deadline = Date.now() + 2500;
    try {
      while (Date.now() < deadline) {
        const f = await imp.waitFrame(deadline - Date.now());
        if (f.type === T_CURRENT_STATE) {
          if (f.data[0] !== STATE_PROVISIONED) return { state: f.data[0] };
          // Provisioned: the URL result should follow.
          try {
            while (true) {
              const g = await imp.waitFrame(2000);
              if (g.type === T_RPC_RESULT && g.data[0] === CMD_GET_CURRENT_STATE) {
                return { state: STATE_PROVISIONED, url: urlFromResult(g.data) };
              }
            }
          } catch (e) { return { state: STATE_PROVISIONED }; }
        }
      }
    } catch (e) { /* timeout — retry */ }
  }
  throw new Error('no-improv');
}

// Send credentials; resolve {ok, url?} when the board connects (or fails).
async function sendWifi(imp, ssid, password) {
  const enc = new TextEncoder();
  const s = enc.encode(ssid), p = enc.encode(password);
  await imp.send(T_RPC_COMMAND,
    [CMD_WIFI_SETTINGS, s.length + p.length + 2, s.length, ...s, p.length, ...p]);
  const deadline = Date.now() + 45000; // board tries for up to ~30 s
  while (Date.now() < deadline) {
    let f;
    try { f = await imp.waitFrame(deadline - Date.now()); }
    catch (e) { return { ok: false }; }
    if (f.type === T_RPC_RESULT && f.data[0] === CMD_WIFI_SETTINGS) {
      return { ok: true, url: urlFromResult(f.data) };
    }
    if (f.type === T_ERROR_STATE && f.data[0] === ERR_UNABLE_CONNECT) {
      return { ok: false };
    }
  }
  return { ok: false };
}

async function pairWithServer(deviceURL) {
  status(`Board is at ${deviceURL} — fetching join token…`);
  const token = (await (await fetch('/api/v1/admin/join-token')).json()).join_token;
  status('Sending server pairing to the board…');
  const r = await fetch(new URL('/api/v1/config', deviceURL), {
    method: 'POST',
    body: JSON.stringify({ server_url: location.origin, server_token: token }),
  });
  if (!r.ok) throw new Error('pair-http-' + r.status);
}

document.getElementById('pairBtn').onclick = async () => {
  if (!navigator.serial) return status('Web Serial unsupported — use Chrome/Edge.');

  let nets = [];
  try { nets = await (await fetch('/api/v1/admin/wifi')).json(); } catch (e) {}

  let port;
  try {
    status('Pick the board’s serial port (USB Single Serial)…');
    port = await navigator.serial.requestPort();
    await port.open({ baudRate: 115200 });
  } catch (e) { return status('No port selected, or the port is in use by another app.'); }

  const imp = new Improv(port);
  imp.start();
  try {
    status('Contacting the board…');
    let st;
    try { st = await getState(imp); }
    catch (e) {
      return status('No Improv response over serial. Make sure this is the ' +
        '"USB Single Serial" port and the board has finished booting. If its log ' +
        'shows "Brownout detector was triggered", the board needs a better power ' +
        'source (rear USB port / wall charger, short cable).');
    }

    let deviceURL = st.url;
    if (st.state !== STATE_PROVISIONED) {
      if (!nets.length) {
        return status('The board has no WiFi and no networks are saved on the ' +
          'server. Add your WiFi under Fleet → Add Device → Saved WiFi networks, ' +
          'then click Pair again.');
      }
      for (const n of nets) {
        status(`Provisioning WiFi "${n.ssid}"… (up to 45 s)`);
        const res = await sendWifi(imp, n.ssid, n.password);
        if (res.ok) { deviceURL = res.url; break; }
      }
      if (!deviceURL) {
        // Maybe it connected but the URL result got lost in log noise.
        try {
          const again = await getState(imp);
          if (again.state === STATE_PROVISIONED) deviceURL = again.url;
        } catch (e) {}
      }
      if (!deviceURL) {
        return status('The board couldn’t join any saved network. Check the ' +
          'password, confirm the SSID is 2.4 GHz (ESP32 can’t see 5 GHz-only ' +
          'networks), and check the board’s power (brownout resets kill WiFi — ' +
          'see the log for "BOD").');
      }
    }

    await imp.close();
    try {
      await pairWithServer(deviceURL);
      status('✅ WiFi provisioned and paired! The device appears on the fleet ' +
        'dashboard within a minute. You can unplug it and connect it to the UPS.');
    } catch (e) {
      status(`WiFi is up (board at ${deviceURL}) but this browser couldn’t reach ` +
        'it to pair — same network? You can also pair manually in the board’s web UI.');
    }
  } finally {
    await imp.close();
  }
};
