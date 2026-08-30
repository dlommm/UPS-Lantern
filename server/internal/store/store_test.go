package store

import (
	"testing"
)

func open(t *testing.T) *Store {
	t.Helper()
	s, err := Open(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	return s
}

func TestCheckinRegistersAndPersists(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	s.Checkin("ups-1", "Rack UPS", "0.1.0", "10.0.0.9",
		Health{RSSI: -60}, UPSInfo{Product: "Smart-UPS 1500"})

	s2, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	d, ok := s2.Device("ups-1")
	if !ok || d.Name != "Rack UPS" || d.UPS.Product != "Smart-UPS 1500" {
		t.Fatalf("device not persisted: %+v", d)
	}
	if s.JoinToken() != s2.JoinToken() {
		t.Error("join token not stable across restarts")
	}
}

func TestEffectiveConfigMergesProfileAndOverrides(t *testing.T) {
	s := open(t)
	s.Checkin("ups-1", "", "0.1.0", "", Health{}, UPSInfo{})
	s.SetProfile("default", map[string]any{
		"mqtt_uri": "mqtt://broker:1883", "upload_mode": float64(0),
	})
	prof := "default"
	if err := s.UpdateDeviceConfig("ups-1", nil, nil, &prof,
		map[string]any{"upload_mode": float64(1)}); err != nil {
		t.Fatal(err)
	}
	cfg, rev := s.EffectiveConfig("ups-1")
	if cfg["mqtt_uri"] != "mqtt://broker:1883" {
		t.Errorf("profile setting missing: %v", cfg)
	}
	if cfg["upload_mode"] != float64(1) {
		t.Errorf("override not applied: %v", cfg)
	}
	if rev == 0 {
		t.Error("config rev should have been bumped")
	}
}

func TestProfileSaveBumpsAssignedDevices(t *testing.T) {
	s := open(t)
	s.Checkin("a", "", "", "", Health{}, UPSInfo{})
	prof := "p1"
	s.SetProfile("p1", map[string]any{"x": float64(1)})
	s.UpdateDeviceConfig("a", nil, nil, &prof, nil)
	_, rev1 := s.EffectiveConfig("a")
	s.SetProfile("p1", map[string]any{"x": float64(2)})
	_, rev2 := s.EffectiveConfig("a")
	if rev2 <= rev1 {
		t.Errorf("profile update did not bump device rev (%d -> %d)", rev1, rev2)
	}
}

func TestOTATargetPinBeatsRollout(t *testing.T) {
	s := open(t)
	s.Checkin("a", "", "0.1.0", "", Health{}, UPSInfo{})
	s.SetRollout("0.2.0")
	if got := s.OTATarget("a"); got != "0.2.0" {
		t.Errorf("rollout target = %q", got)
	}
	s.SetDeviceTarget("a", "0.1.5")
	if got := s.OTATarget("a"); got != "0.1.5" {
		t.Errorf("pinned target = %q", got)
	}
	s.SetDeviceTarget("a", "")
	if got := s.OTATarget("a"); got != "0.2.0" {
		t.Errorf("unpinned target = %q", got)
	}
}

func TestWiFiPersists(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	s.SetWiFi([]WiFiNetwork{{SSID: "Lord of the Ping", Password: "secret"}})
	s2, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	got := s2.ListWiFi()
	if len(got) != 1 || got[0].SSID != "Lord of the Ping" || got[0].Password != "secret" {
		t.Fatalf("wifi not persisted: %+v", got)
	}
}

func TestEventsBoundedAndFiltered(t *testing.T) {
	s := open(t)
	s.AddEvent("a", "power_lost", "")
	s.AddEvent("b", "power_lost", "")
	s.AddEvent("a", "power_restored", "")
	if got := len(s.Events("a", 10)); got != 2 {
		t.Errorf("filtered events = %d", got)
	}
	if got := len(s.Events("", 10)); got != 3 {
		t.Errorf("all events = %d", got)
	}
}
