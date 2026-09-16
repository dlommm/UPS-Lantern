/* Pure reliability calculations shared by the UI and host tests. */
(function(root) {
  function freshness(d, now = Date.now()) {
    const healthAt = Date.parse(d.health_reported_at || d.last_seen);
    const seen = Date.parse(d.last_seen);
    if (!Number.isFinite(seen) || now - seen > 180000 || !d.online) return 'offline';
    const h = d.health || {};
    if (!Number.isFinite(healthAt) || now - healthAt > 180000) return 'unknown';
    const modern = Object.prototype.hasOwnProperty.call(h, 'ups_attached') ||
      Object.prototype.hasOwnProperty.call(h, 'last_usb_read_age_s');
    // Firmware before health-schema v2 can still provide valid change
    // telemetry. Keep it visible while labelling its diagnostic confidence.
    if (!modern) return d.live && Object.keys(d.live).length ? 'legacy' : 'unknown';
    if (h.ups_attached === false) return 'disconnected';
    if (h.ups_stale === true || (h.last_usb_read_age_s >= 0 && h.last_usb_read_age_s + Math.max(0, now - seen) / 1000 > 180)) return 'stale';
    if (h.ups_attached !== true || h.last_usb_read_age_s == null || h.last_usb_read_age_s < 0) return 'unknown';
    return 'fresh';
  }
  function sampleAt(s, ts, maxAge = 300) {
    let lo = 0, hi = s.xs.length;
    while (lo < hi) { const mid = (lo + hi) >>> 1; if (s.xs[mid] <= ts) lo = mid + 1; else hi = mid; }
    const i = lo - 1;
    return i >= 0 && ts - s.xs[i] <= maxAge && Number.isFinite(s.ys[i]) ? s.ys[i] : null;
  }
  function batteryTrend(runtime, charge, load, installed = '') {
    const since = Date.parse(installed) / 1000 || 0;
    const bins = new Map();
    for (let i = 0; i < runtime.xs.length; i++) {
      const ts = runtime.xs[i], c = sampleAt(charge, ts), w = sampleAt(load, ts), r = runtime.ys[i];
      if (ts < since || c == null || c < 95 || w == null || w < 10 || !Number.isFinite(r) || r <= 0) continue;
      const bucket = Math.floor(w / 10) * 10;
      if (!bins.has(bucket)) bins.set(bucket, []);
      bins.get(bucket).push({ts, runtime:r});
    }
    const ranked = [...bins.entries()].sort((a,b) => b[1].length - a[1].length || b[1][b[1].length-1].ts - a[1][a[1].length-1].ts || a[0] - b[0]);
    if (!ranked.length) return null;
    const [watts, samples] = ranked[0], days = new Map();
    for (const s of samples) { const day = Math.floor(s.ts / 86400); if (!days.has(day)) days.set(day, []); days.get(day).push(s.runtime); }
    const daily = [...days.entries()].sort((a,b) => a[0]-b[0]).map(([day, values]) => { values.sort((a,b)=>a-b); return {day, runtime:values[Math.floor(values.length/2)]}; });
    const best = Math.max(...daily.map(x=>x.runtime)), current = daily.at(-1).runtime;
    return {watts, samples:samples.length, days:daily.length, daily, best, current, percent:Math.round(current/best*100), confidence:daily.length >= 7 && samples.length >= 30 ? 'moderate' : 'low'};
  }
  const helpers = {freshness, sampleAt, batteryTrend};
  if (typeof module !== 'undefined') module.exports = helpers;
  else root.Reliability = helpers;
})(globalThis);
