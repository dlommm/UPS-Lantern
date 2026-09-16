package api

import (
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"strings"
	"time"
)

func (s *Server) registerReliabilityRoutes() {
	routes := map[string]http.HandlerFunc{
		"GET /api/v1/admin/devices/{id}/commands":            s.handleCommands,
		"POST /api/v1/admin/devices/{id}/commands":           s.handleCommands,
		"POST /api/v1/admin/devices/{id}/credentials/revoke": s.handleCredentialRevoke,
		"POST /api/v1/admin/devices/{id}/credentials/reset":  s.handleCredentialReset,
		"POST /api/v1/admin/devices/{id}/config/preview":     s.handleConfigPreview,
		"GET /api/v1/admin/devices/{id}/support":             s.handleSupport,
		"POST /api/v1/admin/devices/{id}/battery":            s.handleBattery,
		"GET /api/v1/admin/incidents":                        s.handleIncidents,
		"GET /api/v1/admin/rollout":                          func(w http.ResponseWriter, r *http.Request) { writeJSON(w, s.Store.RolloutStatus()) },
		"POST /api/v1/admin/rollout/promote":                 s.handlePromote,
		"GET /api/v1/admin/alerts/history":                   s.handleAlertHistory,
	}
	for path, fn := range routes {
		s.Mux.HandleFunc(path, s.adminAuth(fn))
	}
}
func (s *Server) handleCommands(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	if _, ok := s.Store.Device(id); !ok {
		http.Error(w, "unknown device", 404)
		return
	}
	if r.Method == "GET" {
		writeJSON(w, s.Store.Commands(id))
		return
	}
	var req struct {
		Kind string         `json:"kind"`
		Args map[string]any `json:"args"`
	}
	if json.NewDecoder(io.LimitReader(r.Body, 8192)).Decode(&req) != nil {
		http.Error(w, "bad json", 400)
		return
	}
	c, err := s.Store.QueueCommand(id, req.Kind, req.Args)
	if err != nil {
		http.Error(w, err.Error(), 400)
		return
	}
	w.WriteHeader(http.StatusAccepted)
	writeJSON(w, c)
}
func (s *Server) handleCredentialRevoke(w http.ResponseWriter, r *http.Request) {
	if err := s.Store.RevokeCredential(r.PathValue("id")); err != nil {
		http.Error(w, err.Error(), 404)
		return
	}
	writeJSON(w, map[string]bool{"ok": true})
}
func (s *Server) handleCredentialReset(w http.ResponseWriter, r *http.Request) {
	if err := s.Store.ResetCredential(r.PathValue("id")); err != nil {
		http.Error(w, err.Error(), 404)
		return
	}
	writeJSON(w, map[string]bool{"ok": true})
}
func secretKey(key string) bool {
	k := strings.ToLower(key)
	return strings.Contains(k, "password") || strings.Contains(k, "token") || strings.Contains(k, "secret") || k == "wifi_pass" || k == "mqtt_pass" || k == "nut_pass"
}
func redact(v any) any {
	switch x := v.(type) {
	case map[string]any:
		m := map[string]any{}
		for k, v := range x {
			if secretKey(k) {
				m[k] = "[redacted]"
			} else {
				m[k] = redact(v)
			}
		}
		return m
	case []any:
		a := make([]any, len(x))
		for i, v := range x {
			a[i] = redact(v)
		}
		return a
	default:
		return v
	}
}
func (s *Server) handleConfigPreview(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	d, ok := s.Store.Device(id)
	if !ok {
		http.Error(w, "unknown device", 404)
		return
	}
	var req struct {
		Name      *string        `json:"name"`
		Group     *string        `json:"group"`
		Profile   *string        `json:"profile"`
		TargetFW  *string        `json:"target_fw"`
		Overrides map[string]any `json:"overrides"`
	}
	if json.NewDecoder(io.LimitReader(r.Body, 64<<10)).Decode(&req) != nil {
		http.Error(w, "bad json", 400)
		return
	}
	before, _ := s.Store.EffectiveConfig(id)
	profile := d.Profile
	if req.Profile != nil {
		profile = *req.Profile
	}
	after := map[string]any{}
	found := profile == ""
	for _, p := range s.Store.ListProfiles() {
		if p.Name == profile {
			found = true
			for k, v := range p.Settings {
				after[k] = v
			}
		}
	}
	if !found {
		http.Error(w, "unknown profile", 400)
		return
	}
	overrides := d.Overrides
	if req.Overrides != nil {
		overrides = req.Overrides
	}
	for k, v := range overrides {
		after[k] = v
	}
	changes := []map[string]any{}
	addMetaChange := func(key string, old string, next *string) {
		if next == nil || old == *next {
			return
		}
		changes = append(changes, map[string]any{"key": key, "before": old, "after": *next, "reboot_required": false})
	}
	addMetaChange("name", d.Name, req.Name)
	addMetaChange("group", d.Group, req.Group)
	addMetaChange("profile", d.Profile, req.Profile)
	addMetaChange("firmware target", d.TargetFW, req.TargetFW)
	keys := map[string]bool{}
	for k := range before {
		keys[k] = true
	}
	for k := range after {
		keys[k] = true
	}
	reboot := false
	for k := range keys {
		a, _ := json.Marshal(before[k])
		b, _ := json.Marshal(after[k])
		if string(a) == string(b) {
			continue
		}
		needs := configNeedsReboot(k)
		reboot = reboot || needs
		old, new := before[k], after[k]
		if secretKey(k) {
			old = "[redacted]"
			new = "[redacted]"
		}
		changes = append(changes, map[string]any{"key": k, "before": old, "after": new, "reboot_required": needs})
	}
	writeJSON(w, map[string]any{"effective_config": redact(after), "changes": changes, "reboot_required": reboot})
}
func configNeedsReboot(k string) bool {
	switch k {
	case "poll_interval_ms", "upload_mode", "upload_interval_s":
		return false
	default:
		return true
	}
}
func (s *Server) handleSupport(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	d, ok := s.Store.Device(id)
	if !ok {
		http.Error(w, "unknown device", 404)
		return
	}
	cfg, rev := s.Store.EffectiveConfig(id)
	// Deliberately exclude arbitrary server logs and credential-bearing diagnostic
	// log strings. Firmware supplies structured redacted diagnostic results.
	diagnostics := []map[string]any{}
	for _, c := range s.Store.Commands(id) {
		if c.Kind == "diagnostics" && c.Status == "succeeded" {
			diagnostics = append(diagnostics, map[string]any{"id": c.ID, "completed_at": c.CompletedAt, "result": redact(c.Result)})
		}
	}
	b, _ := json.Marshal(d)
	var device map[string]any
	_ = json.Unmarshal(b, &device)
	w.Header().Set("Content-Disposition", `attachment; filename="ups-support.json"`)
	writeJSON(w, map[string]any{"generated_at": time.Now().UTC(), "server_version": s.Version, "device": redact(device), "effective_config": redact(cfg), "config_rev": rev, "events": s.Store.Events(id, 200), "incidents": s.Store.Incidents(id), "diagnostics": diagnostics})
}
func (s *Server) handleIncidents(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, s.Store.Incidents(r.URL.Query().Get("device")))
}
func (s *Server) handlePromote(w http.ResponseWriter, r *http.Request) {
	if err := s.Store.PromoteRollout(); err != nil {
		http.Error(w, err.Error(), 409)
		return
	}
	writeJSON(w, s.Store.RolloutStatus())
}
func (s *Server) handleAlertHistory(w http.ResponseWriter, r *http.Request) {
	if s.Alerts == nil {
		http.Error(w, "alerts unavailable", 503)
		return
	}
	writeJSON(w, s.Alerts.History())
}
func (s *Server) handleBattery(w http.ResponseWriter, r *http.Request) {
	var req struct {
		InstalledAt string `json:"installed_at"`
		Note        string `json:"note"`
	}
	if json.NewDecoder(io.LimitReader(r.Body, 8192)).Decode(&req) != nil {
		http.Error(w, "bad json", 400)
		return
	}
	if _, err := time.Parse("2006-01-02", req.InstalledAt); err != nil {
		http.Error(w, "installed_at must be YYYY-MM-DD", 400)
		return
	}
	if len(req.Note) > 1000 {
		http.Error(w, "note too long", 400)
		return
	}
	if err := s.Store.RecordBattery(r.PathValue("id"), req.InstalledAt, req.Note); err != nil {
		http.Error(w, fmt.Sprint(err), 400)
		return
	}
	writeJSON(w, map[string]bool{"ok": true})
}
