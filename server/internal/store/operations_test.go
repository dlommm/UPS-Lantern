package store

import (
	"os"
	"strings"
	"testing"
	"time"
)

func TestEnrollmentPersistsOnlyCredentialHash(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	s.Checkin("ups-a", "", "", "", Health{}, UPSInfo{})
	first, err := s.Enroll("ups-a", s.JoinToken())
	if err != nil || first == "" {
		t.Fatalf("first enrollment: token=%q err=%v", first, err)
	}
	b, err := os.ReadFile(dir + "/registry.json")
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(b), first) || strings.Contains(string(b), "pending_token") {
		t.Fatal("registry persisted a plaintext pending credential")
	}
	second, err := s.Enroll("ups-a", s.JoinToken())
	if err != nil || second == "" || second == first {
		t.Fatalf("lost-response retry did not rotate token: first=%q second=%q err=%v", first, second, err)
	}
	if s.Authenticate("ups-a", first) || !s.Authenticate("ups-a", second) {
		t.Fatal("only the newest pending credential should authenticate")
	}
	if token, err := s.Enroll("ups-a", second); err != nil || token != "" {
		t.Fatalf("confirm enrollment: token=%q err=%v", token, err)
	}
	if s.Authenticate("ups-a", s.JoinToken()) {
		t.Fatal("join token remained valid after confirmation")
	}
}

func TestOpenScrubsLegacyPlaintextCredential(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	s.mu.Lock()
	s.Operations.Credentials["ups-a"] = &credential{
		Hash: tokenHash("device-secret"), LegacyPendingToken: "device-secret",
	}
	err = s.persist()
	s.mu.Unlock()
	if err != nil {
		t.Fatal(err)
	}
	if _, err = Open(dir); err != nil {
		t.Fatal(err)
	}
	b, err := os.ReadFile(dir + "/registry.json")
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(b), "device-secret") || strings.Contains(string(b), "pending_token") {
		t.Fatal("startup migration did not scrub the legacy plaintext credential")
	}
}

func newOperationsStore(t *testing.T) (*Store, string) {
	t.Helper()
	dir := t.TempDir()
	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	s.Checkin("ups-a", "Rack", "1.0.0", "10.0.0.2", Health{}, UPSInfo{})
	return s, dir
}

func TestCredentialEnrollmentBindsIdentityAndRevokes(t *testing.T) {
	s, dir := newOperationsStore(t)
	join := s.JoinToken()
	pending, err := s.Enroll("ups-a", join)
	if err != nil || pending == "" {
		t.Fatalf("enroll: token=%q err=%v", pending, err)
	}
	if !s.Authenticate("ups-a", join) {
		t.Fatal("migration token should work until new token is confirmed")
	}
	if s.Authenticate("ups-b", pending) {
		t.Fatal("credential must not authenticate another device")
	}
	if _, err = s.Enroll("ups-a", pending); err != nil {
		t.Fatal(err)
	}
	if s.Authenticate("ups-a", join) || !s.Authenticate("ups-a", pending) {
		t.Fatal("confirmation must retire shared token for enrolled device")
	}
	reopened, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	if !reopened.Authenticate("ups-a", pending) {
		t.Fatal("credential was not durable")
	}
	if err := reopened.RevokeCredential("ups-a"); err != nil {
		t.Fatal(err)
	}
	if reopened.Authenticate("ups-a", pending) || reopened.Authenticate("ups-a", join) {
		t.Fatal("revoked device credentials must fail closed")
	}
}

func TestCommandExchangeIsDeduplicatedAndDurable(t *testing.T) {
	s, dir := newOperationsStore(t)
	c, err := s.QueueCommand("ups-a", "self_test", map[string]any{"deep": false})
	if err != nil {
		t.Fatal(err)
	}
	first, _, err := s.ExchangeCommands("ups-a", nil)
	if err != nil || len(first) != 1 || first[0].ID != c.ID {
		t.Fatalf("first delivery: %+v %v", first, err)
	}
	second, _, err := s.ExchangeCommands("ups-a", nil)
	if err != nil || len(second) != 1 || second[0].ID != c.ID {
		t.Fatalf("retry must return same command: %+v %v", second, err)
	}
	_, acks, err := s.ExchangeCommands("ups-a", []CommandResult{{ID: c.ID, Status: "succeeded"}})
	if err != nil || len(acks) != 1 || acks[0] != c.ID {
		t.Fatalf("result ack: %v %v", acks, err)
	}
	third, _, err := s.ExchangeCommands("ups-a", nil)
	if err != nil || len(third) != 0 {
		t.Fatalf("completed command was redelivered: %+v %v", third, err)
	}
	reopened, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	rows := reopened.Commands("ups-a")
	if len(rows) != 1 || rows[0].Status != "succeeded" {
		t.Fatalf("completion not durable: %+v", rows)
	}
}

func TestIncidentUsesOutageSamplesAndIgnoresDuplicateReplay(t *testing.T) {
	s, _ := newOperationsStore(t)
	base := time.Date(2026, 9, 1, 12, 0, 0, 0, time.UTC)
	push := func(ts time.Time, ac, battery, load float64) {
		t.Helper()
		if err := s.ProcessSamples("ups-a", map[string][]Sample{
			"ac_present": {{TS: ts, Value: ac}}, "battery_percent": {{TS: ts, Value: battery}}, "load_percent": {{TS: ts, Value: load}},
		}); err != nil {
			t.Fatal(err)
		}
	}
	push(base, 1, 100, 35)
	push(base.Add(time.Minute), 0, 92, 60)
	push(base.Add(9*time.Minute), 1, 95, 25)
	rows := s.Incidents("ups-a")
	if len(rows) != 1 || rows[0].DurationS != 480 {
		t.Fatalf("incident duration: %+v", rows)
	}
	if rows[0].MinBatteryPercent == nil || *rows[0].MinBatteryPercent != 92 || rows[0].PeakLoadPercent == nil || *rows[0].PeakLoadPercent != 60 {
		t.Fatalf("incident summary missed outage samples: %+v", rows[0])
	}
	push(base.Add(time.Minute), 0, 1, 100) // replay must not alter outage summary
	if got := s.Incidents("ups-a")[0].MinBatteryPercent; got == nil || *got != 92 {
		t.Fatalf("replay changed incident: %v", got)
	}
}

func TestCanaryMustReportConfirmedFirmwareBeforePromotion(t *testing.T) {
	s, _ := newOperationsStore(t)
	if err := s.StartRollout("2.0.0", []string{"ups-a"}); err != nil {
		t.Fatal(err)
	}
	if err := s.PromoteRollout(); err == nil {
		t.Fatal("unverified canary was promoted")
	}
	d, _ := s.Device("ups-a")
	h := d.Health
	h.OTAState = "valid"
	s.Checkin("ups-a", d.Name, "2.0.0", d.IP, h, d.UPS)
	if err := s.PromoteRollout(); err != nil {
		t.Fatalf("healthy canary should promote: %v", err)
	}
}

func TestCanaryRolloutStopsOnFailureAndRejectsStaleDevices(t *testing.T) {
	s, _ := newOperationsStore(t)
	d := s.Devices["ups-a"]
	d.LastSeen = time.Now().Add(-4 * time.Minute)
	if err := s.StartRollout("2.0.0", []string{"ups-a"}); err == nil {
		t.Fatal("stale canary was accepted")
	}
	d.LastSeen = time.Now()
	if err := s.StartRollout("2.0.0", []string{"ups-a"}); err != nil {
		t.Fatal(err)
	}
	h := d.Health
	h.OTAState = "failed"
	s.Checkin("ups-a", d.Name, d.FW, d.IP, h, d.UPS)
	if got := s.RolloutStatus(); got.Phase != "halted" || got.Reason == "" {
		t.Fatalf("failed canary did not halt rollout: %+v", got)
	}
}
