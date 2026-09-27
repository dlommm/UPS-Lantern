// Package store is the fleet registry: devices, config profiles, and the join
// token, persisted as JSON files under the data directory. Fleet sizes are
// small (tens of devices), so a mutex-guarded file store beats dragging in a
// database.
package store

import (
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"time"
)

// Device is one ESP32 board.
type Device struct {
	ID                  string               `json:"id"`
	Name                string               `json:"name"`
	FW                  string               `json:"fw"`
	IP                  string               `json:"ip"`
	Group               string               `json:"group,omitempty"`
	Profile             string               `json:"profile,omitempty"`
	Overrides           map[string]any       `json:"overrides,omitempty"` // per-device config on top of profile
	ConfigRev           uint32               `json:"config_rev"`
	AppliedConfigRev    uint32               `json:"applied_config_rev"`
	ConfigError         string               `json:"config_error,omitempty"`
	CredentialState     string               `json:"credential_state"`
	BatteryInstalledAt  string               `json:"battery_installed_at,omitempty"`
	BatteryReplacements []BatteryReplacement `json:"battery_replacements,omitempty"`
	TargetFW            string               `json:"target_fw,omitempty"` // OTA pin; empty = follow rollout
	CreatedAt           time.Time            `json:"created_at"`
	LastSeen            time.Time            `json:"last_seen"`
	HealthReportedAt    time.Time            `json:"health_reported_at"`
	Health              Health               `json:"health"`
	UPS                 UPSInfo              `json:"ups"`
}

type Health struct {
	UptimeS         int64              `json:"uptime_s"`
	HeapFree        int64              `json:"heap_free"`
	RSSI            int                `json:"rssi"`
	TXDbm           int                `json:"tx_dbm,omitempty"`
	TXAuto          bool               `json:"tx_auto,omitempty"`
	Buffered        int64              `json:"buffered"`
	Dropped         int64              `json:"dropped"`
	MQTT            bool               `json:"mqtt_connected"`
	OTAState        string             `json:"ota_state,omitempty"`
	OTARejected     string             `json:"ota_rejected,omitempty"` // version the bootloader rolled back
	UPSAttached     *bool              `json:"ups_attached,omitempty"`
	UPSStale        *bool              `json:"ups_stale,omitempty"`
	LastUSBReadAgeS *int64             `json:"last_usb_read_age_s,omitempty"`
	ResetReason     int64              `json:"reset_reason,omitempty"`
	BufferCapacity  int64              `json:"buffer_capacity"`
	CriticalDropped int64              `json:"critical_dropped"`
	USBReconnects   int64              `json:"usb_reconnects"`
	WiFiReconnects  int64              `json:"wifi_reconnects"`
	StackMinBytes   int64              `json:"stack_min_bytes"`
	StackMinTask    string             `json:"stack_min_task,omitempty"`
	UploadHealthy   *bool              `json:"upload_healthy,omitempty"`
	LastUploadAgeS  *int64             `json:"last_upload_age_s,omitempty"`
	Readings        map[string]float64 `json:"state,omitempty"`
}

type UPSInfo struct {
	Vendor  string `json:"vendor,omitempty"`
	Product string `json:"product,omitempty"`
	Serial  string `json:"serial,omitempty"`
}

// Profile is a named config template applied to a group of devices.
type Profile struct {
	Name     string         `json:"name"`
	Settings map[string]any `json:"settings"`
}

// Event is one entry in a device's timeline (power loss, restore, etc.).
type Event struct {
	TS     time.Time `json:"ts"`
	Device string    `json:"device"`
	Kind   string    `json:"kind"`
	Detail string    `json:"detail,omitempty"`
}

// WiFiNetwork is a saved credential set used by the flasher to provision new
// boards without retyping. Stored plaintext in registry.json — the server is
// trusted LAN infrastructure.
type WiFiNetwork struct {
	SSID     string `json:"ssid"`
	Password string `json:"password"`
}

type Store struct {
	mu  sync.Mutex
	dir string
	// EventHook, when set, is called (outside the lock) for every AddEvent.
	EventHook  func(Event)         `json:"-"`
	Devices    map[string]*Device  `json:"devices"`
	Profiles   map[string]*Profile `json:"profiles"`
	Rollout    string              `json:"rollout_fw"` // fleet-wide target firmware version
	WiFi       []WiFiNetwork       `json:"wifi,omitempty"`
	joinToken  string
	Operations operationState `json:"operations"`
	events     []Event
}

func Open(dir string) (*Store, error) {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, err
	}
	s := &Store{
		dir:      dir,
		Devices:  map[string]*Device{},
		Profiles: map[string]*Profile{},
	}
	if b, err := os.ReadFile(filepath.Join(dir, "registry.json")); err == nil {
		if err := json.Unmarshal(b, s); err != nil {
			return nil, err
		}
	}
	if b, err := os.ReadFile(filepath.Join(dir, "events.json")); err == nil {
		_ = json.Unmarshal(b, &s.events)
	}

	// Join token: the shared secret new devices pair with. Generated once.
	tokenPath := filepath.Join(dir, "join_token")
	if b, err := os.ReadFile(tokenPath); err == nil && len(b) > 0 {
		s.joinToken = string(b)
	} else {
		raw := make([]byte, 24)
		if _, err := rand.Read(raw); err != nil {
			return nil, err
		}
		s.joinToken = hex.EncodeToString(raw)
		if err := os.WriteFile(tokenPath, []byte(s.joinToken), 0o600); err != nil {
			return nil, err
		}
	}
	if s.initOperations() {
		// Older builds persisted the unconfirmed enrollment token. The hash is
		// sufficient; remove the plaintext value during the first upgraded start.
		s.mu.Lock()
		err := s.persist()
		s.mu.Unlock()
		if err != nil {
			return nil, err
		}
	}
	return s, nil
}

func (s *Store) JoinToken() string { return s.joinToken }

// persist must be called with mu held.
func (s *Store) persist() error {
	b, err := json.MarshalIndent(s, "", "  ")
	if err != nil {
		return err
	}
	tmp := filepath.Join(s.dir, "registry.json.tmp")
	if err := os.WriteFile(tmp, b, 0o600); err != nil {
		return err
	}
	return os.Rename(tmp, filepath.Join(s.dir, "registry.json"))
}

func (s *Store) persistEvents() error {
	b, err := json.Marshal(s.events)
	if err != nil {
		return err
	}
	tmp := filepath.Join(s.dir, "events.json.tmp")
	if err := os.WriteFile(tmp, b, 0o600); err != nil {
		return err
	}
	return os.Rename(tmp, filepath.Join(s.dir, "events.json"))
}

// Checkin registers/updates a device from its periodic report.
func (s *Store) Checkin(id, name, fw, ip string, h Health, ups UPSInfo) *Device {
	s.mu.Lock()
	defer s.mu.Unlock()
	d, ok := s.Devices[id]
	if !ok {
		d = &Device{ID: id, CreatedAt: time.Now().UTC()}
		s.Devices[id] = d
	}
	lostRecords := h.Dropped > d.Health.Dropped || h.CriticalDropped > d.Health.CriticalDropped
	if lostRecords {
		for i := len(s.Operations.Incidents) - 1; i >= 0; i-- {
			incident := &s.Operations.Incidents[i]
			if incident.Device == id && incident.EndedAt == nil {
				incident.TelemetryGaps++
				break
			}
		}
	}
	if name != "" {
		d.Name = name
	}
	d.FW = fw
	d.IP = ip
	d.Health = h
	d.HealthReportedAt = time.Now().UTC()
	if ups.Product != "" {
		d.UPS = ups
	}
	d.LastSeen = time.Now().UTC()
	_ = s.persist()
	return s.copyDevice(d)
}

// Touch updates last-seen (called on ingest so streaming counts as liveness).
func (s *Store) Touch(id string) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if d, ok := s.Devices[id]; ok {
		d.LastSeen = time.Now().UTC()
	}
}

func (s *Store) copyDevice(d *Device) *Device {
	cp := *d
	cp.Overrides = cloneMap(d.Overrides)
	cp.BatteryReplacements = append([]BatteryReplacement(nil), d.BatteryReplacements...)
	if d.Health.Readings != nil {
		cp.Health.Readings = make(map[string]float64, len(d.Health.Readings))
		for key, value := range d.Health.Readings {
			cp.Health.Readings[key] = value
		}
	}
	return &cp
}

func (s *Store) Device(id string) (*Device, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	d, ok := s.Devices[id]
	if !ok {
		return nil, false
	}
	return s.copyDevice(d), true
}

func (s *Store) ListDevices() []*Device {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := make([]*Device, 0, len(s.Devices))
	for _, d := range s.Devices {
		out = append(out, s.copyDevice(d))
	}
	sort.Slice(out, func(i, j int) bool { return out[i].ID < out[j].ID })
	return out
}

// EffectiveConfig merges profile settings with per-device overrides.
func (s *Store) EffectiveConfig(id string) (map[string]any, uint32) {
	s.mu.Lock()
	defer s.mu.Unlock()
	d, ok := s.Devices[id]
	if !ok {
		return nil, 0
	}
	cfg := map[string]any{}
	if d.Profile != "" {
		if p, ok := s.Profiles[d.Profile]; ok {
			for k, v := range p.Settings {
				cfg[k] = v
			}
		}
	}
	for k, v := range d.Overrides {
		cfg[k] = v
	}
	return cfg, d.ConfigRev
}

// UpdateDeviceConfig sets overrides (and/or profile/group/name) and bumps the
// config revision so the device picks it up on next check-in.
func (s *Store) UpdateDeviceConfig(id string, name, group, profile *string,
	overrides map[string]any) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	d, ok := s.Devices[id]
	if !ok {
		return errors.New("unknown device")
	}
	if name != nil {
		d.Name = *name
	}
	if group != nil {
		d.Group = *group
	}
	if profile != nil {
		d.Profile = *profile
	}
	if overrides != nil {
		d.Overrides = overrides
	}
	d.ConfigRev++
	return s.persist()
}

// SetProfile creates/updates a profile and bumps the revision of every device
// using it (bulk config push).
func (s *Store) SetProfile(name string, settings map[string]any) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.Profiles[name] = &Profile{Name: name, Settings: settings}
	for _, d := range s.Devices {
		if d.Profile == name {
			d.ConfigRev++
		}
	}
	return s.persist()
}

func (s *Store) ListProfiles() []*Profile {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := make([]*Profile, 0, len(s.Profiles))
	for _, p := range s.Profiles {
		cp := *p
		out = append(out, &cp)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Name < out[j].Name })
	return out
}

func (s *Store) DeleteDevice(id string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	delete(s.Devices, id)
	return s.persist()
}

// SetRollout sets the fleet-wide OTA target version.
func (s *Store) SetRollout(version string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.Rollout = version
	s.Operations.Rollout = RolloutStatus{Version: version, Phase: "fleet", Canaries: []string{}}
	if version == "" {
		s.Operations.Rollout.Phase = "idle"
	}
	return s.persist()
}

// RolloutVersion returns the current fleet-wide OTA target ("" = none).
func (s *Store) RolloutVersion() string {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.Rollout
}

// SetDeviceTarget pins one device to a firmware version ("" = follow rollout).
func (s *Store) SetDeviceTarget(id, version string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	d, ok := s.Devices[id]
	if !ok {
		return errors.New("unknown device")
	}
	d.TargetFW = version
	return s.persist()
}

// OTATarget returns the firmware version a device should run ("" = none).
func (s *Store) OTATarget(id string) string {
	s.mu.Lock()
	defer s.mu.Unlock()
	d, ok := s.Devices[id]
	if !ok {
		return ""
	}
	if d.TargetFW != "" {
		return d.TargetFW
	}
	ro := s.rolloutLocked()
	if ro.Phase == "halted" || ro.Phase == "idle" {
		return ""
	}
	if ro.Phase == "canary" {
		for _, cid := range ro.Canaries {
			if cid == id {
				return ro.Version
			}
		}
		return ""
	}
	return s.Rollout
}

// ListWiFi returns the saved provisioning networks.
func (s *Store) ListWiFi() []WiFiNetwork {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := make([]WiFiNetwork, len(s.WiFi))
	copy(out, s.WiFi)
	return out
}

// SetWiFi replaces the saved provisioning networks.
func (s *Store) SetWiFi(list []WiFiNetwork) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.WiFi = list
	return s.persist()
}

// AddEvent appends to the timeline (bounded at 5000 entries).
func (s *Store) AddEvent(device, kind, detail string) {
	ev := Event{TS: time.Now().UTC(), Device: device, Kind: kind, Detail: detail}
	s.mu.Lock()
	s.events = append(s.events, ev)
	if len(s.events) > 5000 {
		s.events = s.events[len(s.events)-5000:]
	}
	_ = s.persistEvents()
	hook := s.EventHook
	s.mu.Unlock()
	if hook != nil {
		hook(ev)
	}
}

func (s *Store) Events(device string, limit int) []Event {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := []Event{}
	for i := len(s.events) - 1; i >= 0 && len(out) < limit; i-- {
		if device == "" || s.events[i].Device == device {
			out = append(out, s.events[i])
		}
	}
	return out
}
