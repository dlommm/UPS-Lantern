# Handoff: UPS Monitor UI Redesign (fleet server + on-device ESP32 UI)

## Overview
Complete UI redesign for the `esp32-ups-mon` project, covering **both** web UIs:

1. **upsmond fleet server UI** — `server/web/static/` (currently `index.html` + `app.js` + `style.css`)
2. **On-device ESP32 web UI** — `firmware/components/webui/assets/index.html` (single embedded file)

The goal is a 1:1 recreation of these designs. Everything UI-related in both codebases may be modified/replaced. Backend endpoints (`/api/v1/admin/*`, `/api/v1/*`) stay as they are unless a screen requires a new one (noted below).

## About the Design Files
`UPS Mockups.dc.html` is a **design reference created in HTML** — a static mockup document, not production code. Open it in a browser: screens are stacked in "turns", each with an id badge (1b, 2a, 3a…). Recreate these screens **in the existing codebase's environment**: the fleet UI is plain vanilla JS + one stylesheet (keep that approach — no framework needed), the device UI is a single self-contained HTML file embedded in firmware (keep it single-file and small; it must fit in flash).

## Fidelity
**High-fidelity.** Colors, spacing, typography, copy and layout are final. Recreate pixel-perfectly. All values below are exact.

## Design Tokens (both UIs)
Fonts: `Inter` (weights 400/500/600) with `system-ui, sans-serif` fallback; monospace = `ui-monospace, Menlo, monospace`. For the device UI, do NOT embed Inter (flash size) — use the system-ui fallback; the fleet server UI should load Inter (Google Fonts or self-hosted).

Colors:
- Page background: `#161826`
- Card/surface: `#232532` (radius 8px, no border, no shadow)
- Inner wells (log boxes, network rows): `#161826` on a `#232532` card
- Text: `#e9e9ed`; secondary `#9397ab`; dim `#75798c`; faint `#595d6c`
- Accent (blurple): `#9184d9`; chart line `#968ae0`; light accent text `#d2cefd`, `#b5abfc`; accent tint bg `rgba(145,132,217,.12)`; badge bg `#423a6a` w/ text `#f5f4ff` or `#e7e5fe`
- Neutral chip bg `#292b31` w/ text `#b2b6ca`
- Status OK/green: `oklch(0.72 0.09 165)` (dots, "online"); tint bg `oklch(0.28 0.05 165)` w/ text `oklch(0.8 0.09 165)`
- Warning/on-battery amber: line `oklch(0.78 0.1 80)`, text `oklch(0.85 0.09 80)`, tag bg `oklch(0.35 0.06 80)`
- Danger/offline red: `oklch(0.62 0.13 25)` (dot/border), text `oklch(0.8 0.1 25)`, border `oklch(0.42 0.1 25)`
- Dividers: `rgba(233,233,237,.06–.09)` 1px; sidebar border `rgba(233,233,237,.09)`
- Progress track: `#292b31`, fill `#968ae0` (or status color), height 3–4px, radius 2px

Type scale: page title 19px/500/-0.015em; card title 12.5px/600; big stat 22px/600/-0.02em; medium stat 15–17px/600; body 12–13px; helper text 10.5–11px in `#75798c`; labels via small 12px field labels; mono streams 10.5–11px, line-height 1.9–2.05. Buttons: **outlined, never filled** — primary = 1px `#9184d9` border, `#9184d9` text, transparent bg, radius 8px, hover bg `rgba(145,132,217,.12)`; secondary = 1px `rgba(233,233,237,.12)` border, `#e9e9ed` text; ghost = accent text, no border. Inputs: bg `#232532` (or `#161826` on cards), 1px `rgba(233,233,237,.16)` border, radius 8px, focus border `#9184d9`. Focus rings everywhere: `outline: 2px solid #9184d9; offset 2px`.

Spacing: card padding 14–16px; page padding 22px 26px; grid gaps 10–12px; sidebar 198px wide.

## Fleet Server UI — screens

Shell (all pages): fixed left sidebar 198px — brand row (bolt SVG in accent + "upsmond" 14px/600 + "fleet v0.4.2" 10px dim), then nav items 13px with 8px radius: Fleet, Live (green pulse dot), Analytics, Events, Profiles, Firmware, Alerts (badge count pill `#423a6a`), Add device. Active = bg `rgba(145,132,217,.12)` + text `#d2cefd` + weight 500; hover = bg `rgba(233,233,237,.06)`. Sidebar footer (Fleet page): VictoriaMetrics/MQTT/uptime status lines 10.5px.

### Fleet (mockup id 1b)
- Header: "Fleet" + "7 of 8 online · updated just now" + right: **Live toggle** (outlined accent pill: green glowing dot + "Live · 5 s ▾", cycles 2/5/15 s or off) + "+ Add device" primary button.
- 4 stat cards: fleet output kW, energy today kWh, on-battery count (amber when >0), avg battery health %.
- Alert cards row (only when active): 2-col grid. On-battery card: 2px left border amber, device name + `ON BATTERY` tag, "Power lost <time> · draining X %/min at Y W", right-aligned big runtime countdown. Offline card: red left border, last-seen/fw/RSSI line, ghost "Troubleshoot".
- Device table, columns: status dot | Device | UPS | Status | Load | Battery | Output | 1h sparkline (76×18 SVG, accent stroke 1.3px; amber declining for on-battery) | FW | Signal | Seen. Rows separated by 1px `rgba(233,233,237,.08)`-style rules; row hover tint; on-battery row gets 5% amber wash; offline row 55% opacity. Row click → device detail.
- Data source: existing `GET /api/v1/admin/devices` poll (5 s). Sparklines need a small range query per device (existing `query` endpoint, metric `output_watts`, 1 h).

### Device detail (2a)
Breadcrumb "Fleet / <name>" + status tag + actions: Open device UI ↗ (secondary), Run self-test, Beeper toggle, Remove (ghost, red text).
Subline: model · device id · IP · joined date.
- **UPS measurements card** — "live · updated Xs ago", 6-col grid of 18 stats: input V (amber "utility lost" when 0), input Hz, output V, output Hz, load %, active power W, apparent VA, power factor, battery % (amber + ↓ when discharging), runtime, battery V, battery status, AC present, beeper, last self-test, energy today, energy since install, internal temp. Value 15px/600 over 10.5px dim label.
- **Device health card** — 12 stats: fw, uptime, RSSI, TX power (amber + "auto" when reduced), free heap, min heap, PSRAM, buffered, dropped, check-ins, MQTT, HID poll.
- Range chips (15m/1h/6h/24h/7d, active = accent border) + note "µs-resolution · every value change recorded".
- 2×2 chart grid (uPlot in real impl): Output W, Input V (annotate dropout to 0 V with timestamp), Battery %, Load %. Card-embedded, 11px titles, gridlines `rgba(233,233,237,.06)`.
- **Battery health card**: big capacity % + downtrend sparkline + dashed threshold line; "Last self-test passed · Xd ago", "Est. replacement <date>" (amber). Backend: derived metric (new endpoint or computed client-side from history).
- **NUT clients card**: rows of client name/IP/role/connected-duration with status dots + "SHUTDOWN AT 20% BATT" chip. Backend: needs device to report NUT client list in health payload (new field).
- **Configuration card**: Name/Group/Profile/Pin-firmware inputs in 4-col row, overrides JSON textarea (mono), "Push config" primary + "Effective rev N · applied on next check-in (≤60 s)" helper. Existing POST endpoint.

### Analytics (3a) — single pane of glass
- Header: metric segmented control (Output W / Battery % / Load % / Input V / Energy kWh), range chips (1h…30d), **Live chip** (charts follow "now"), group filter, device count.
- Overlay chart card: all devices as lines. Line colors by rank: `#b5abfc`, `#968ae0`, `#796cbf`, amber for on-battery device, `#9397ab`, `#75798c`, `#595d6c`. Inline legend with live values. Event annotation: vertical dashed amber line + label ("rack-b-cyber → battery 04:12").
- Small-multiples grid (4-col): per-device mini cards — name + current value, sparkline, "avg · min · max" 9.5px. Hover = 1px outline; selected = amber outline. Offline card: dimmed, "no data".
- Clicking a card opens **inline drill-down card** (accent outline): device chart at same metric/range with area fill `rgba(150,138,224,.10)`, stat column (now/avg/min/max/batt/runtime/samples), "Open device page →" + close ✕.

### Events & alerting (2b)
Two-column (1.4fr/1fr). Left: Timeline card — rows `[mono time] [device 500] [kind colored] [detail dim]`; kind colors: power lost/alert = amber, restored = green, offline = red, info = `#b2b6ca`. Filter chips All/Power/Battery/Device. Right: **Alert rules** card (rows: accent dot, rule name, "scope → channels" dim; paused = gray) + "+ New rule" ghost; **Channels** card (ntfy/Telegram/Webhook/Email rows with status dot, target in mono/dim, "Test" ghost button each; failing channel = amber dot + error text + "Fix"); delivery-log summary line.

### Profiles (5a) — must self-explain
- Intro copy under title (verbatim): "A profile is a settings template shared by a group of devices. Change it once and every assigned device applies it on its next check-in — within a minute. A device can still override any single setting on its own page; overrides always win."
- "HOW SETTINGS RESOLVE" strip: chips `Profile defaults → Per-device overrides → What the device runs` (last one accent-outlined) + note about "effective config".
- Profile cards grid (3-col): name + `N DEVICES` badge + Edit; description + rev + last-pushed; settings preview as **plain-language chips** ("MQTT → 10.0.0.5", "upload: realtime", "NUT: on", "poll: 250 ms"). Dashed "+ New profile — start from a copy of default" card.
- Editor card: **friendly controls, not JSON** — MQTT broker input, Upload mode segmented (Realtime/Batched/Auto), HID poll input, NUT on/off segmented; "Advanced: edit as JSON" link for power users. Save button reads "Save & push to N devices" + helper about revision bump; assigned-device chips, devices with overrides marked "·1 override".

### Firmware (2c)
Left card: version list (mono version + `ROLLOUT TARGET` badge + size/type/age/device-count) + upload row (version input + Choose file). Right card: **Staged rollout** — three stages (Canary / 25% / Fleet) each with name, status line (green "done · 1/1 · soaked 24 h" or accent "updating · 3/5"), progress bar, device notes ("nas-closet pinned (skipped) · garage-apc offline (will update on return)"). Footer: crash-loop rollback explanation (verbatim from mockup) + "Pause rollout" button. Backend: staged rollout needs new server logic; simple rollout endpoint exists.

### Add device (4a) — simplicity is the point
Max-width 820px content + 220px aside. Title + subhead "…About 2 minutes, no typing on the board."
Three numbered step cards (26px circle numerals, accent tint):
1. "Plug the board into this computer" — UART port note; live "board detected on COM4" green status when WebSerial sees a device.
2. "Install" (accent-outlined card = current step) — one "Install & pair" primary button; progress bar + status line ("Writing firmware… 64% · next: WiFi → pair"); meta row: WiFi network (saved) with "change", "Join token: applied automatically".
3. "Move it to the UPS" (dimmed until done) — auto-appears in Fleet/HA, auto-named.
Footer links: browser requirement, "Saved WiFi networks (2)", "Pair an already-flashed device instead" (collapsed manual flow). Aside card: "Why it's this easy" Improv explanation + last-added stat. Uses existing ESP Web Tools flasher + join-token API.

### Live (4b)
Header: "Live" + green "streaming · N changes/s across M devices" + filter input + Pause button. Ticker strip: one compact card per device — name, headline value 16px/600 with ▲▼ delta glyph (green up / dim down / dim —), context line; on-battery card gets amber top border + amber values. **Change stream card**: filter chips (All/Power/Battery/State); mono rows `[µs timestamp] [device] [metric] [old → new] [note]`; state-change rows highlighted with amber wash + "STATE · power lost · alert fired". Transport: WebSocket or SSE from server ingest (new endpoint), newest-first, capped list.

## On-Device ESP32 UI — screens
Shell: header (status dot green/red, device name 14.5px/600, "IP · chip-id" dim, fw version right) + tab row (Status / WiFi / Settings / Logs / System; active tab = `#232532` bg, top radius 8px, `#d2cefd`). Content max-width ~820px, stacked cards.

### Status (2d)
- UPS card: model + `ON LINE`/`ON BATTERY` tag + Run self-test / Beeper buttons; 6-col stat grid: Load, Battery, Runtime, Output power, Input V, Output V (17px/600 values).
- Device card: 5-col grid — WiFi signal, TX power (+amber "auto" when reduced), Uptime, Server link, MQTT/HA.
- **Raw HID inspector card**: "live · every report, µs timestamps" + Pause ghost; mono rows `[timestamp] [HID usage path] [value] [was X / no change · Δt]`.

### WiFi (5b) — guided
- Connected card: "Connected to <ssid>", IP/channel/band; signal meter (4 bars, filled = accent) + "Good · −61 dBm".
- Switch network card: helper copy (verbatim): "…This page stays reachable until the new connection actually works — you can't lock yourself out. Note: must be 2.4 GHz…". Scan list = rows (`#161826` bg, 1px border, current = accent border + "current · saved") with SSID + dBm + lock/open. SSID + password + Connect row.
- Radio power card: plain-language brownout explanation, segmented Auto(recommended)/20/14/8 dBm, amber status line when auto-reduced ("Currently auto-reduced to 17 dBm after a brownout on Aug 18. Recovering — back to full ~Aug 31.").

### Settings — MQTT/HA guided setup (5c)
- MQTT card intro (verbatim): "Connect once and the UPS shows up in Home Assistant automatically — sensors, on-battery alerts, a self-test button and energy for the Energy dashboard. No YAML."
- Numbered steps: **1** Broker address + hint "Using the Mosquitto add-on? The address is your Home Assistant IP, port 1883." **2** Username/password + hint about HA → Settings → People. **3** "Test & save" primary + live result line (green: "Connected — Home Assistant discovered 14 entities 4 s ago"; failure states must name the cause: wrong password / unreachable host / port blocked). "Advanced: discovery prefix · min publish interval ▾" collapsed.
- Fleet server card: "paired · checking in" green status; copy explains pairing happened during flashing, "Re-pair with a different server ▾" collapsed. Secrets: only send when user typed something (existing behavior — keep).
- Identity fields (device name, mDNS hostname) and UPS/features (poll interval, NUT checkbox with plain-language label, spill-to-flash) as in mockup 2e.
- Backend: needs a `POST /api/v1/mqtt_test` endpoint on the device returning success/entity-count or a typed error.

### Logs (5d)
Level filter chips (All/Warnings+/UPS only), **Follow** live-tail toggle (accent outline + green dot), Download. Log well: `#161826`, mono 10.5px, rows `[time] [level+component colored] message`; warnings get amber wash row. Footer note about RAM retention (verbatim from mockup).

### System (5e)
- Firmware card: version + "up to date, follows fleet rollout" green line; grid: uptime, last reset reason, min heap, PSRAM.
- Restart card: reassurance copy ("Safe anytime — buffered UPS data survives a reboot…") + Reboot button.
- **Factory reset card**: red 1px outline; explains consequences; type-device-name-to-confirm input; "Erase everything" button disabled (50% opacity) until the name matches.

## Interactions & Behavior
- Fleet auto-refresh: Live toggle drives 2/5/15 s polling; when off, show "updated Xs ago" and a manual refresh.
- Tables/rows: pointer cursor, hover tints; all clickable areas ≥ 32px tall (44px on mobile).
- Charts: uPlot (already vendored) styled to tokens — axis/stroke `#9397ab`-family, grid `rgba(233,233,237,.06)`; keep drag-zoom on x.
- Toasts: keep existing bottom-center toast, restyle to surface `#232532`, radius 8px.
- Live stream: pause buffers new rows and shows "N new changes" pill; resume flushes.
- Destructive actions: device Remove and factory reset require typed/confirm step.
- Mobile (mockup 2f, 390px): fleet page collapses to stat chips + alert card + device list rows (44px min height) + bottom tab bar (Fleet/Events/Alerts/More); sidebar hidden.

## State Management
Vanilla JS as today: per-page fetch + render helpers; poll timers governed by the Live toggle; selected device id, chart range and metric kept in URL hash so views are shareable; WebSocket/SSE handle for Live page with auto-reconnect.

## Assets
- Brand mark: lightning bolt SVG `path d="M10 1 4 10h4l-1 7 7-10h-4z"` fill `#9184d9` on 18×18 viewBox.
- Nav/tab-bar icons: simple 14×14 stroke SVGs (grid, bars, gear, download, bell, plus) as inlined in the mockup — copy the exact paths from `UPS Mockups.dc.html`.
- Signal bars, status dots, progress bars: pure CSS/SVG as specified above. No image files.

## Files in this bundle
- `UPS Mockups.dc.html` — the design document (open in a browser; requires the `_ds/` folder and `support.js` beside it). Screen ids: 1b Fleet · 2a Device detail · 2b Events/Alerts · 2c Firmware · 2d Status · 2e Settings · 2f Mobile · 3a Analytics · 4a Add device · 4b Live · 5a Profiles · 5b WiFi · 5c MQTT setup · 5d Logs · 5e System.
- `_ds/…/styles.css` — design-system token sheet (Nocturne) the mockups draw from.
- `support.js`, `_ds/…/_ds_bundle.js` — runtime for viewing the mockup document only; not part of the implementation.

## Target repo map
- Fleet UI: rewrite `server/web/static/index.html`, `app.js`, `style.css` (keep uPlot vendor files). New endpoints needed: live change stream (WS/SSE), battery-health series, NUT client list in device health, staged rollout state, MQTT test (device-side).
- Device UI: rewrite `firmware/components/webui/assets/index.html` (stay single-file, no external fonts, keep total size firmware-friendly; all styles inline/embedded).
