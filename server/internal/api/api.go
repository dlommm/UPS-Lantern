// Package api wires all HTTP routes: device-facing (ingest, checkin,
// firmware download) and the admin fleet API + embedded web UI.
package api

import (
	"bytes"
	"crypto/subtle"
	"encoding/json"
	"fmt"
	"io"
	"io/fs"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"upsmond/internal/alerts"
	"upsmond/internal/ingest"
	"upsmond/internal/store"
	"upsmond/internal/vm"
)

type LiveProvider interface {
	// Live returns retained MQTT values for legacy consumers. The fleet UI does
	// not use this for freshness because MQTT retained samples have no age.
	Live(device string) map[string]float64
}

type Server struct {
	Store     *store.Store
	VM        *vm.Client
	Live      LiveProvider // may be nil (no MQTT configured)
	DataDir   string
	AdminPass string
	Mux       *http.ServeMux
	LogDump   func() []byte // recent server log (may be nil)
	Alerts    *alerts.Notifier
	Stream    *Broker   // live change stream fan-out
	Version   string    // server version (ldflags-injected)
	StartedAt time.Time // for the sidebar uptime line

	// Last ingested value per device/field — the dashboard's "live" numbers
	// when no MQTT watcher is configured (ingest is realtime anyway).
	lastMu   sync.Mutex
	lastVals map[string]map[string]float64
}

func New(s *store.Store, vmc *vm.Client, live LiveProvider, dataDir, adminPass string,
	webFS fs.FS) *Server {
	srv := &Server{
		Store: s, VM: vmc, Live: live, DataDir: dataDir, AdminPass: adminPass,
		Mux: http.NewServeMux(), Stream: NewBroker(),
		Version: "dev", StartedAt: time.Now(),
		lastVals: map[string]map[string]float64{},
	}

	srv.registerReliabilityRoutes()

	// Device-facing endpoints (device-bound credentials with join-token migration).
	srv.Mux.HandleFunc("POST /api/v1/ingest", srv.deviceAuth(srv.handleIngest))
	srv.Mux.HandleFunc("POST /api/v1/checkin", srv.deviceAuth(srv.handleCheckin))
	srv.Mux.HandleFunc("POST /api/v1/coredump", srv.deviceAuth(srv.handleCoredumpUpload))
	srv.Mux.Handle("GET /firmware/", http.StripPrefix("/firmware/",
		http.FileServer(http.Dir(filepath.Join(dataDir, "firmware")))))

	// Admin API.
	srv.Mux.HandleFunc("GET /api/v1/admin/devices", srv.adminAuth(srv.handleDevices))
	srv.Mux.HandleFunc("GET /api/v1/admin/devices/{id}", srv.adminAuth(srv.handleDevice))
	srv.Mux.HandleFunc("POST /api/v1/admin/devices/{id}/config", srv.adminAuth(srv.handleDeviceConfig))
	srv.Mux.HandleFunc("DELETE /api/v1/admin/devices/{id}", srv.adminAuth(srv.handleDeviceDelete))
	srv.Mux.HandleFunc("GET /api/v1/admin/profiles", srv.adminAuth(srv.handleProfiles))
	srv.Mux.HandleFunc("POST /api/v1/admin/profiles", srv.adminAuth(srv.handleProfileSet))
	srv.Mux.HandleFunc("GET /api/v1/admin/events", srv.adminAuth(srv.handleEvents))
	srv.Mux.HandleFunc("GET /api/v1/admin/query", srv.adminAuth(srv.handleQuery))
	srv.Mux.HandleFunc("GET /api/v1/admin/export", srv.adminAuth(srv.handleExport))
	srv.Mux.HandleFunc("GET /api/v1/admin/join-token", srv.adminAuth(srv.handleJoinToken))
	srv.Mux.HandleFunc("GET /api/v1/admin/logs", srv.adminAuth(srv.handleLogs))
	srv.Mux.HandleFunc("GET /api/v1/admin/coredumps", srv.adminAuth(srv.handleCoredumpList))
	srv.Mux.HandleFunc("GET /api/v1/admin/coredumps/{name}", srv.adminAuth(srv.handleCoredumpGet))
	srv.Mux.HandleFunc("GET /api/v1/admin/alerts", srv.adminAuth(srv.handleAlertsGet))
	srv.Mux.HandleFunc("POST /api/v1/admin/alerts", srv.adminAuth(srv.handleAlertsSet))
	srv.Mux.HandleFunc("POST /api/v1/admin/alerts/test", srv.adminAuth(srv.handleAlertsTest))
	srv.Mux.HandleFunc("GET /api/v1/admin/wifi", srv.adminAuth(srv.handleWiFiList))
	srv.Mux.HandleFunc("POST /api/v1/admin/wifi", srv.adminAuth(srv.handleWiFiSet))
	srv.Mux.HandleFunc("GET /api/v1/admin/firmware", srv.adminAuth(srv.handleFirmwareList))
	srv.Mux.HandleFunc("POST /api/v1/admin/firmware", srv.adminAuth(srv.handleFirmwareUpload))
	srv.Mux.HandleFunc("POST /api/v1/admin/rollout", srv.adminAuth(srv.handleRollout))
	srv.Mux.HandleFunc("GET /api/v1/admin/stream", srv.adminAuth(srv.handleStream))
	srv.Mux.HandleFunc("GET /api/v1/admin/status", srv.adminAuth(srv.handleServerStatus))

	// Flasher manifest for ESP Web Tools.
	srv.Mux.HandleFunc("GET /flash/manifest.json", srv.handleFlashManifest)

	// Embedded web UI (fleet dashboard + flasher page).
	srv.Mux.Handle("/", http.FileServerFS(webFS))

	return srv
}

// ---------- middleware ----------

func (s *Server) deviceAuth(next http.HandlerFunc) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		auth := r.Header.Get("Authorization")
		if !strings.HasPrefix(auth, "Bearer ") {
			http.Error(w, "unauthorized", http.StatusUnauthorized)
			return
		}
		tok := strings.TrimPrefix(auth, "Bearer ")
		id := r.Header.Get("X-Device-Id")
		if id != "" && !deviceIDRe.MatchString(id) {
			http.Error(w, "invalid device id", http.StatusBadRequest)
			return
		}
		if r.URL.Path == "/api/v1/checkin" {
			body, err := io.ReadAll(io.LimitReader(r.Body, (64<<10)+1))
			if err != nil || len(body) > 64<<10 {
				http.Error(w, "request too large", http.StatusBadRequest)
				return
			}
			var v struct {
				Device string `json:"device"`
			}
			if json.Unmarshal(body, &v) != nil {
				http.Error(w, "bad json", http.StatusBadRequest)
				return
			}
			if id != "" && id != v.Device {
				http.Error(w, "identity mismatch", http.StatusUnauthorized)
				return
			}
			if !deviceIDRe.MatchString(v.Device) {
				http.Error(w, "invalid device id", http.StatusBadRequest)
				return
			}
			id = v.Device
			r.Body = io.NopCloser(bytes.NewReader(body))
		}
		if !s.Store.Authenticate(id, tok) {
			http.Error(w, "unauthorized", http.StatusUnauthorized)
			return
		}
		next(w, r)
	}
}

// Device IDs are firmware hostnames. They end up in URLs, file names and UI
// markup, so anything outside the hostname alphabet is refused.
var deviceIDRe = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$`)

func (s *Server) adminAuth(next http.HandlerFunc) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if s.AdminPass != "" {
			_, pass, ok := r.BasicAuth()
			if !ok || subtle.ConstantTimeCompare([]byte(pass), []byte(s.AdminPass)) != 1 {
				w.Header().Set("WWW-Authenticate", `Basic realm="upsmond"`)
				http.Error(w, "unauthorized", http.StatusUnauthorized)
				return
			}
		}
		next(w, r)
	}
}

func writeJSON(w http.ResponseWriter, v any) {
	w.Header().Set("Content-Type", "application/json")
	json.NewEncoder(w).Encode(v)
}

// ---------- device-facing ----------

func (s *Server) handleIngest(w http.ResponseWriter, r *http.Request) {
	device := r.Header.Get("X-Device-Id")
	if device == "" {
		http.Error(w, "missing X-Device-Id", http.StatusBadRequest)
		return
	}
	body, err := io.ReadAll(io.LimitReader(r.Body, 1<<20))
	if err != nil {
		http.Error(w, "read error", http.StatusBadRequest)
		return
	}
	recs, err := ingest.Decode(body, time.Now())
	if err != nil {
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	}
	if err := s.VM.Write(device, recs); err != nil {
		// Storage down: don't ack, the device keeps the records.
		http.Error(w, "storage unavailable", http.StatusServiceUnavailable)
		return
	}
	samples := map[string][]store.Sample{}
	for _, rec := range recs {
		samples[rec.Field] = append(samples[rec.Field], store.Sample{TS: rec.TS, Value: rec.Value})
	}
	if err := s.Store.ProcessSamples(device, samples); err != nil {
		http.Error(w, "registry unavailable", http.StatusServiceUnavailable)
		return
	}
	s.Store.Touch(device)
	s.lastMu.Lock()
	lv := s.lastVals[device]
	if lv == nil {
		lv = map[string]float64{}
		s.lastVals[device] = lv
	}
	for _, rec := range recs {
		lv[rec.Field] = rec.Value
	}
	s.lastMu.Unlock()
	if s.Stream != nil {
		for _, rec := range recs {
			s.Stream.Publish(map[string]any{
				"type": "metric", "device": device, "field": rec.Field,
				"value": rec.Value, "ts_us": rec.TS.UnixMicro(),
			})
		}
	}
	writeJSON(w, map[string]int{"acked": frameCount(body)})
}

// frameCount returns the record count claimed by the frame header (what the
// device expects acked — including records we skipped as unknown fields).
func frameCount(body []byte) int {
	if len(body) < 8 {
		return 0
	}
	return int(body[6]) | int(body[7])<<8
}

type checkinReq struct {
	Device string `json:"device"`
	Name   string `json:"name"`
	FW     string `json:"fw"`
	IP     string `json:"ip"`
	store.Health
	ConfigRev      uint32                `json:"config_rev"`
	UPS            *store.UPSInfo        `json:"ups"`
	OTAState       string                `json:"ota_state"`
	CommandResults []store.CommandResult `json:"command_results"`
	ConfigError    string                `json:"config_error"`
	Brownout       bool                  `json:"brownout"` // sent once per brownout-caused boot
}

func (s *Server) handleCheckin(w http.ResponseWriter, r *http.Request) {
	var req checkinReq
	if err := json.NewDecoder(io.LimitReader(r.Body, 64<<10)).Decode(&req); err != nil {
		http.Error(w, "bad json", http.StatusBadRequest)
		return
	}
	if req.Device == "" {
		http.Error(w, "missing device", http.StatusBadRequest)
		return
	}
	h := req.Health
	h.OTAState = req.OTAState
	var ups store.UPSInfo
	if req.UPS != nil {
		ups = *req.UPS
	}
	s.Store.Checkin(req.Device, req.Name, req.FW, req.IP, h, ups)
	if req.Brownout {
		s.Store.AddEvent(req.Device, "brownout",
			fmt.Sprintf("brownout reset detected — check power supply; WiFi TX now %d dBm", h.TXDbm))
	}

	resp := map[string]any{}
	token, err := s.Store.Enroll(req.Device, strings.TrimPrefix(r.Header.Get("Authorization"), "Bearer "))
	if err != nil {
		http.Error(w, "enrollment unavailable", http.StatusServiceUnavailable)
		return
	}
	if token != "" {
		resp["enrollment"] = map[string]string{"device_token": token}
	}
	if err := s.Store.AcknowledgeConfig(req.Device, req.ConfigRev, req.ConfigError); err != nil {
		http.Error(w, "registry unavailable", http.StatusServiceUnavailable)
		return
	}
	commands, acks, err := s.Store.ExchangeCommands(req.Device, req.CommandResults)
	if err != nil {
		http.Error(w, "command store unavailable", http.StatusServiceUnavailable)
		return
	}
	resp["commands"] = commands
	resp["command_acks"] = acks
	cfg, rev := s.Store.EffectiveConfig(req.Device)
	if rev != req.ConfigRev {
		resp["config"] = cfg
		resp["config_rev"] = rev
	}
	if target := s.Store.OTATarget(req.Device); target != "" && target != req.FW &&
		req.OTAState != "updating" && target != h.OTARejected {
		if s.firmwareExists(target) {
			// Behind a TLS reverse proxy, hand out an https URL directly
			// instead of relying on the proxy's http→https redirect.
			scheme := "http"
			if r.TLS != nil || strings.EqualFold(r.Header.Get("X-Forwarded-Proto"), "https") {
				scheme = "https"
			}
			resp["ota"] = map[string]string{
				"version": target,
				"url": fmt.Sprintf("%s://%s/firmware/%s/ups_monitor.bin",
					scheme, r.Host, target),
			}
		}
	}
	writeJSON(w, resp)
}

// ---------- admin ----------

func (s *Server) handleDevices(w http.ResponseWriter, r *http.Request) {
	devices := s.Store.ListDevices()
	type row struct {
		*store.Device
		Online bool                 `json:"online"`
		Live   map[string]float64   `json:"live,omitempty"`
		LiveTS map[string]time.Time `json:"live_ts,omitempty"`
	}
	out := make([]row, 0, len(devices))
	for _, d := range devices {
		lr := row{Device: d, Online: time.Since(d.LastSeen) < 3*time.Minute}
		lr.Live = map[string]float64{}
		lr.LiveTS = map[string]time.Time{}
		for field, sample := range s.Store.LatestSamples(d.ID) {
			lr.Live[field] = sample.Value
			lr.LiveTS[field] = sample.TS
		}
		// Check-ins carry a current snapshot so a server restart does not leave
		// quiet, change-only devices blank until their next value transition.
		for field, value := range d.Health.Readings {
			if ts, ok := lr.LiveTS[field]; !ok || d.HealthReportedAt.After(ts) {
				lr.Live[field] = value
				lr.LiveTS[field] = d.HealthReportedAt
			}
		}
		out = append(out, lr)
	}
	writeJSON(w, out)
}

func (s *Server) handleDevice(w http.ResponseWriter, r *http.Request) {
	d, ok := s.Store.Device(r.PathValue("id"))
	if !ok {
		http.Error(w, "not found", http.StatusNotFound)
		return
	}
	cfg, rev := s.Store.EffectiveConfig(d.ID)
	writeJSON(w, map[string]any{
		"device": d, "effective_config": cfg, "config_rev": rev,
		"ota_target": s.Store.OTATarget(d.ID),
	})
}

func (s *Server) handleDeviceConfig(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Name      *string        `json:"name"`
		Group     *string        `json:"group"`
		Profile   *string        `json:"profile"`
		Overrides map[string]any `json:"overrides"`
		TargetFW  *string        `json:"target_fw"`
	}
	if err := json.NewDecoder(io.LimitReader(r.Body, 64<<10)).Decode(&req); err != nil {
		http.Error(w, "bad json", http.StatusBadRequest)
		return
	}
	if err := validateDeviceConfig(req.Overrides); err != nil {
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	}
	if req.TargetFW != nil && *req.TargetFW != "" && !s.firmwareExists(*req.TargetFW) {
		http.Error(w, "unknown firmware version for pin", http.StatusBadRequest)
		return
	}
	id := r.PathValue("id")
	if err := s.Store.UpdateDeviceConfig(id, req.Name, req.Group, req.Profile,
		req.Overrides); err != nil {
		http.Error(w, err.Error(), http.StatusNotFound)
		return
	}
	if req.TargetFW != nil {
		if err := s.Store.SetDeviceTarget(id, *req.TargetFW); err != nil {
			http.Error(w, err.Error(), http.StatusInternalServerError)
			return
		}
	}
	writeJSON(w, map[string]bool{"ok": true})
}

func (s *Server) handleDeviceDelete(w http.ResponseWriter, r *http.Request) {
	if err := s.Store.DeleteDevice(r.PathValue("id")); err != nil {
		http.Error(w, "registry unavailable", http.StatusInternalServerError)
		return
	}
	writeJSON(w, map[string]bool{"ok": true})
}

func (s *Server) handleProfiles(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, s.Store.ListProfiles())
}

func (s *Server) handleProfileSet(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Name     string         `json:"name"`
		Settings map[string]any `json:"settings"`
	}
	if err := json.NewDecoder(io.LimitReader(r.Body, 64<<10)).Decode(&req); err != nil || req.Name == "" {
		http.Error(w, "bad json", http.StatusBadRequest)
		return
	}
	if err := validateDeviceConfig(req.Settings); err != nil {
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	}
	if err := s.Store.SetProfile(req.Name, req.Settings); err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	writeJSON(w, map[string]bool{"ok": true})
}

func (s *Server) handleEvents(w http.ResponseWriter, r *http.Request) {
	limit := 200
	if n, err := strconv.Atoi(r.URL.Query().Get("limit")); err == nil && n > 0 {
		limit = n
	}
	writeJSON(w, s.Store.Events(r.URL.Query().Get("device"), limit))
}

var metricRe = regexp.MustCompile(`^[a-z_]+$`)

func (s *Server) handleQuery(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	metric, device := q.Get("metric"), q.Get("device")
	if !metricRe.MatchString(metric) || device == "" {
		http.Error(w, "bad metric/device", http.StatusBadRequest)
		return
	}
	end := time.Now()
	start := end.Add(-time.Hour)
	if v, err := strconv.ParseInt(q.Get("start"), 10, 64); err == nil {
		start = time.Unix(v, 0)
	}
	if v, err := strconv.ParseInt(q.Get("end"), 10, 64); err == nil {
		end = time.Unix(v, 0)
	}
	step := end.Sub(start).Seconds() / 500
	if step < 0.2 {
		step = 0.2
	}
	promql := fmt.Sprintf(`ups_%s{device=%q}`, metric, device)
	b, err := s.VM.QueryRange(promql, start, end, step)
	if err != nil {
		http.Error(w, err.Error(), http.StatusBadGateway)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	w.Write(b)
}

func (s *Server) handleExport(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	metric, device := q.Get("metric"), q.Get("device")
	if !metricRe.MatchString(metric) || device == "" {
		http.Error(w, "bad metric/device", http.StatusBadRequest)
		return
	}
	end := time.Now()
	start := end.Add(-10 * time.Minute)
	if v, err := strconv.ParseInt(q.Get("start"), 10, 64); err == nil {
		start = time.Unix(v, 0)
	}
	if v, err := strconv.ParseInt(q.Get("end"), 10, 64); err == nil {
		end = time.Unix(v, 0)
	}
	b, err := s.VM.Export("ups_"+metric, device, start, end)
	if err != nil {
		http.Error(w, err.Error(), http.StatusBadGateway)
		return
	}
	w.Header().Set("Content-Type", "application/x-jsonlines")
	w.Write(b)
}

func (s *Server) handleServerStatus(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, map[string]any{
		"version":    s.Version,
		"uptime_s":   int64(time.Since(s.StartedAt).Seconds()),
		"vm_ok":      s.VM.Healthy(),
		"mqtt_watch": s.Live != nil,
		"admin_auth": s.AdminPass != "",
	})
}

func (s *Server) handleJoinToken(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, map[string]string{"join_token": s.Store.JoinToken()})
}

// ---------- coredumps ----------

var coredumpNameRe = regexp.MustCompile(`^[A-Za-z0-9._-]{1,80}\.elf$`)

func (s *Server) coredumpDir() string { return filepath.Join(s.DataDir, "coredumps") }

func (s *Server) handleCoredumpUpload(w http.ResponseWriter, r *http.Request) {
	device := r.Header.Get("X-Device-Id")
	if device == "" {
		http.Error(w, "missing X-Device-Id", http.StatusBadRequest)
		return
	}
	data, err := io.ReadAll(io.LimitReader(r.Body, 512<<10))
	if err != nil || len(data) == 0 {
		http.Error(w, "read error", http.StatusBadRequest)
		return
	}
	if err := os.MkdirAll(s.coredumpDir(), 0o755); err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	fw := r.Header.Get("X-Firmware-Version")
	name := fmt.Sprintf("%s-%s-%d.elf", device, fw, time.Now().Unix())
	if !coredumpNameRe.MatchString(name) {
		name = fmt.Sprintf("device-%d.elf", time.Now().Unix())
	}
	if err := os.WriteFile(filepath.Join(s.coredumpDir(), name), data, 0o644); err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	s.Store.AddEvent(device, "coredump_uploaded",
		fmt.Sprintf("%d KB crash dump (fw %s)", len(data)/1024, fw))
	writeJSON(w, map[string]bool{"ok": true})
}

func (s *Server) handleCoredumpList(w http.ResponseWriter, r *http.Request) {
	entries, _ := os.ReadDir(s.coredumpDir())
	type cd struct {
		Name string    `json:"name"`
		Size int64     `json:"size"`
		Time time.Time `json:"time"`
	}
	out := []cd{}
	for _, e := range entries {
		info, err := e.Info()
		if err != nil {
			continue
		}
		out = append(out, cd{Name: e.Name(), Size: info.Size(), Time: info.ModTime()})
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Time.After(out[j].Time) })
	writeJSON(w, out)
}

func (s *Server) handleCoredumpGet(w http.ResponseWriter, r *http.Request) {
	name := r.PathValue("name")
	if !coredumpNameRe.MatchString(name) {
		http.Error(w, "bad name", http.StatusBadRequest)
		return
	}
	w.Header().Set("Content-Disposition", "attachment; filename="+name)
	http.ServeFile(w, r, filepath.Join(s.coredumpDir(), name))
}

// ---------- alerts ----------

func (s *Server) handleAlertsGet(w http.ResponseWriter, r *http.Request) {
	if s.Alerts == nil {
		http.Error(w, "alerts unavailable", http.StatusServiceUnavailable)
		return
	}
	writeJSON(w, s.Alerts.Config())
}

func (s *Server) handleAlertsSet(w http.ResponseWriter, r *http.Request) {
	if s.Alerts == nil {
		http.Error(w, "alerts unavailable", http.StatusServiceUnavailable)
		return
	}
	var cfg alerts.Config
	if err := json.NewDecoder(io.LimitReader(r.Body, 16<<10)).Decode(&cfg); err != nil {
		http.Error(w, "bad json", http.StatusBadRequest)
		return
	}
	if err := s.Alerts.SetConfig(cfg); err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	writeJSON(w, map[string]bool{"ok": true})
}

func (s *Server) handleAlertsTest(w http.ResponseWriter, r *http.Request) {
	if s.Alerts == nil {
		http.Error(w, "alerts unavailable", http.StatusServiceUnavailable)
		return
	}
	writeJSON(w, s.Alerts.Test())
}

func (s *Server) handleLogs(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "text/plain; charset=utf-8")
	if s.LogDump != nil {
		w.Write(s.LogDump())
	}
}

// Saved WiFi networks: used by the flasher to provision boards without
// retyping credentials on every install.
func (s *Server) handleWiFiList(w http.ResponseWriter, r *http.Request) {
	list := s.Store.ListWiFi()
	if list == nil {
		list = []store.WiFiNetwork{}
	}
	writeJSON(w, list)
}

func (s *Server) handleWiFiSet(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Networks []store.WiFiNetwork `json:"networks"`
	}
	if err := json.NewDecoder(io.LimitReader(r.Body, 64<<10)).Decode(&req); err != nil {
		http.Error(w, "bad json", http.StatusBadRequest)
		return
	}
	var clean []store.WiFiNetwork
	for _, n := range req.Networks {
		if n.SSID != "" {
			clean = append(clean, n)
		}
	}
	if err := s.Store.SetWiFi(clean); err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	writeJSON(w, map[string]bool{"ok": true})
}

// ---------- firmware / OTA ----------

var versionRe = regexp.MustCompile(`^[0-9A-Za-z._-]{1,40}$`)

func (s *Server) firmwareDir() string { return filepath.Join(s.DataDir, "firmware") }

func (s *Server) firmwareExists(version string) bool {
	if !versionRe.MatchString(version) {
		return false
	}
	_, err := os.Stat(filepath.Join(s.firmwareDir(), version, "ups_monitor.bin"))
	return err == nil
}

func (s *Server) handleFirmwareList(w http.ResponseWriter, r *http.Request) {
	entries, _ := os.ReadDir(s.firmwareDir())
	type fw struct {
		Version string `json:"version"`
		Size    int64  `json:"size"`
		Rollout bool   `json:"rollout"`
	}
	var out []fw
	for _, e := range entries {
		if !e.IsDir() {
			continue
		}
		st, err := os.Stat(filepath.Join(s.firmwareDir(), e.Name(), "ups_monitor.bin"))
		if err != nil {
			continue
		}
		out = append(out, fw{Version: e.Name(), Size: st.Size()})
	}
	sort.Slice(out, func(i, j int) bool { return compareVersions(out[i].Version, out[j].Version) > 0 })
	rollout := s.Store.RolloutVersion()
	for i := range out {
		out[i].Rollout = out[i].Version == rollout
	}
	writeJSON(w, map[string]any{"firmware": out, "rollout": rollout})
}

func (s *Server) handleFirmwareUpload(w http.ResponseWriter, r *http.Request) {
	version := r.URL.Query().Get("version")
	if !versionRe.MatchString(version) {
		http.Error(w, "bad version", http.StatusBadRequest)
		return
	}
	name := r.URL.Query().Get("file")
	if name == "" {
		name = "ups_monitor.bin"
	}
	allowed := map[string]bool{
		"ups_monitor.bin": true, "bootloader.bin": true,
		"partition-table.bin": true, "ota_data_initial.bin": true,
		"merged.bin": true,
	}
	if !allowed[name] {
		http.Error(w, "bad file name", http.StatusBadRequest)
		return
	}
	const maxImage = 8 << 20 // flash size
	data, err := io.ReadAll(io.LimitReader(r.Body, maxImage+1))
	if err != nil {
		http.Error(w, "read error", http.StatusBadRequest)
		return
	}
	if len(data) > maxImage {
		http.Error(w, "image larger than 8 MB flash", http.StatusRequestEntityTooLarge)
		return
	}
	if err := validateFirmwareFile(name, version, data); err != nil {
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	}
	dir := filepath.Join(s.firmwareDir(), version)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	// Devices may be downloading the previous file right now: publish atomically.
	tmp, err := os.CreateTemp(dir, "."+name+".*")
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	_, err = tmp.Write(data)
	if err == nil {
		err = tmp.Sync()
	}
	if cerr := tmp.Close(); err == nil {
		err = cerr
	}
	if err == nil {
		err = os.Chmod(tmp.Name(), 0o644)
	}
	if err == nil {
		err = os.Rename(tmp.Name(), filepath.Join(dir, name))
	}
	if err != nil {
		os.Remove(tmp.Name())
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	writeJSON(w, map[string]bool{"ok": true})
}

func (s *Server) handleRollout(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Version  string   `json:"version"`
		Canaries []string `json:"canaries"`
	}
	if json.NewDecoder(io.LimitReader(r.Body, 64<<10)).Decode(&req) != nil {
		http.Error(w, "bad json", 400)
		return
	}
	if req.Version != "" && !s.firmwareExists(req.Version) {
		http.Error(w, "unknown firmware version", 400)
		return
	}
	if err := s.Store.StartRollout(req.Version, req.Canaries); err != nil {
		http.Error(w, err.Error(), 400)
		return
	}
	writeJSON(w, s.Store.RolloutStatus())
}

// ESP Web Tools manifest: latest firmware, full factory image if parts exist.
func (s *Server) handleFlashManifest(w http.ResponseWriter, r *http.Request) {
	entries, _ := os.ReadDir(s.firmwareDir())
	var versions []string
	for _, e := range entries {
		if e.IsDir() && s.firmwareExists(e.Name()) {
			versions = append(versions, e.Name())
		}
	}
	if len(versions) == 0 {
		http.Error(w, "no firmware uploaded yet", http.StatusNotFound)
		return
	}
	latest := s.flashVersion(versions)
	dir := filepath.Join(s.firmwareDir(), latest)

	var parts []map[string]any
	if _, err := os.Stat(filepath.Join(dir, "merged.bin")); err == nil {
		parts = []map[string]any{
			{"path": "/firmware/" + latest + "/merged.bin", "offset": 0},
		}
	} else {
		// ESP32-S3 standard offsets.
		add := func(name string, offset int) {
			if _, err := os.Stat(filepath.Join(dir, name)); err == nil {
				parts = append(parts, map[string]any{
					"path": "/firmware/" + latest + "/" + name, "offset": offset,
				})
			}
		}
		add("bootloader.bin", 0x0)
		add("partition-table.bin", 0x8000)
		add("ota_data_initial.bin", 0xf000)
		add("ups_monitor.bin", 0x20000)
	}

	writeJSON(w, map[string]any{
		"name":                     "ESP32 UPS Monitor",
		"version":                  latest,
		"new_install_prompt_erase": true,
		"builds": []map[string]any{
			{"chipFamily": "ESP32-S3", "parts": parts},
		},
	})
}

// flashVersion picks the image new boards are flashed with: the fleet-wide
// rollout target once promoted, otherwise the newest version that is not an
// unproven canary or a halted rollout.
func (s *Server) flashVersion(versions []string) string {
	sort.Slice(versions, func(i, j int) bool { return compareVersions(versions[i], versions[j]) < 0 })
	ro := s.Store.RolloutStatus()
	if ro.Phase == "fleet" && s.firmwareExists(ro.Version) {
		return ro.Version
	}
	for i := len(versions) - 1; i >= 0; i-- {
		if (ro.Phase == "canary" || ro.Phase == "halted") && versions[i] == ro.Version && i > 0 {
			continue
		}
		return versions[i]
	}
	return versions[len(versions)-1]
}
