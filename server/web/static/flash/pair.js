/* Post-install pairing: speak Improv-serial to the freshly flashed board to
 * learn its IP, then hand it this server's URL + join token over its HTTP API.
 * Protocol: https://www.improv-wifi.com/serial/ */

const status = msg => { document.getElementById('pairStatus').textContent = msg; };

// Warn up front when the server has no firmware published yet — ESP Web Tools
// only says "Failed to download manifest", which explains nothing.
(async () => {
  try {
    const r = await fetch('/flash/manifest.json');
    if (r.status === 404) {
      document.getElementById('pubOrigin').textContent = location.origin;
      document.getElementById('fwWarning').style.display = 'block';
    }
  } catch (e) { /* server unreachable; the install button will surface it */ }
})();

const MAGIC = [0x49, 0x4D, 0x50, 0x52, 0x4F, 0x56]; // "IMPROV"
const T_CURRENT_STATE = 0x01, T_RPC_RESULT = 0x04, T_RPC_COMMAND = 0x03;
const CMD_GET_CURRENT_STATE = 0x02;
const STATE_PROVISIONED = 0x04;

function buildPacket(type, data) {
  const pkt = [...MAGIC, 1, type, data.length, ...data];
  let sum = 0;
  for (const b of pkt) sum = (sum + b) & 0xFF;
  pkt.push(sum);
  return new Uint8Array(pkt);
}

// Scan a byte stream for Improv frames; call cb(type, payload) per frame.
function frameScanner(cb) {
  let buf = [];
  return chunk => {
    for (const b of chunk) {
      buf.push(b);
      // Resync: keep the buffer anchored at a magic prefix.
      while (buf.length && buf.length <= MAGIC.length &&
             buf[buf.length - 1] !== MAGIC[buf.length - 1]) {
        buf.shift();
        while (buf.length && buf[0] !== MAGIC[0]) buf.shift();
      }
      if (buf.length < 10) continue;
      const dlen = buf[8];
      if (buf.length < 10 + dlen) continue;
      const frame = buf.slice(0, 10 + dlen);
      buf = buf.slice(10 + dlen);
      let sum = 0;
      for (let i = 0; i < 9 + dlen; i++) sum = (sum + frame[i]) & 0xFF;
      if (sum === frame[9 + dlen]) cb(frame[7], frame.slice(9, 9 + dlen));
    }
  };
}

// Ask the device for its state; resolve with the redirect URL when provisioned.
async function improvGetDeviceURL(port) {
  const reader = port.readable.getReader();
  const writer = port.writable.getWriter();
  let done = false;

  const result = new Promise((resolve, reject) => {
    const timeout = setTimeout(() => { done = true; reject(new Error('timeout')); }, 15000);
    const scan = frameScanner((type, data) => {
      if (type === T_CURRENT_STATE && data[0] !== STATE_PROVISIONED) {
        clearTimeout(timeout);
        done = true;
        reject(new Error('not-provisioned'));
      }
      if (type === T_RPC_RESULT && data[0] === CMD_GET_CURRENT_STATE && data.length > 3) {
        // data: [cmd, total, len, url...]
        const len = data[2];
        const url = new TextDecoder().decode(new Uint8Array(data.slice(3, 3 + len)));
        clearTimeout(timeout);
        done = true;
        resolve(url);
      }
    });
    (async () => {
      try {
        while (!done) {
          const { value, done: rdone } = await reader.read();
          if (rdone) break;
          if (value) scan(value);
        }
      } catch (e) { /* port closed */ }
    })();
  });

  await writer.write(buildPacket(T_RPC_COMMAND, [CMD_GET_CURRENT_STATE, 0]));
  try {
    return await result;
  } finally {
    try { reader.releaseLock(); writer.releaseLock(); } catch (e) {}
  }
}

document.getElementById('pairBtn').onclick = async () => {
  if (!navigator.serial) return status('Web Serial unsupported — use Chrome/Edge.');
  let port;
  try {
    status('Pick the board’s serial port…');
    port = await navigator.serial.requestPort();
    await port.open({ baudRate: 115200 });
  } catch (e) { return status('No port selected.'); }

  let deviceURL;
  try {
    status('Asking the board for its address…');
    deviceURL = await improvGetDeviceURL(port);
  } catch (e) {
    await port.close().catch(() => {});
    if (e.message === 'not-provisioned')
      return status('The board has no WiFi yet — run Step 1 (it asks for WiFi at the end).');
    return status('No response over serial. Is the board plugged in and done booting?');
  }
  await port.close().catch(() => {});

  status(`Board is at ${deviceURL} — fetching join token…`);
  let token;
  try {
    const r = await fetch('/api/v1/admin/join-token');
    token = (await r.json()).join_token;
  } catch (e) { return status('Could not fetch the join token from the server.'); }

  status('Sending server pairing to the board…');
  try {
    const r = await fetch(new URL('/api/v1/config', deviceURL), {
      method: 'POST',
      body: JSON.stringify({ server_url: location.origin, server_token: token }),
    });
    if (!r.ok) throw new Error(r.status);
  } catch (e) {
    return status(`Could not reach the board at ${deviceURL} from this browser — ` +
      'make sure this computer is on the same network, or pair manually in the board’s web UI.');
  }
  status('✅ Paired! The device will appear on the fleet dashboard within a minute.');
};
