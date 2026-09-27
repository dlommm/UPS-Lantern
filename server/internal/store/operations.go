package store

import (
	"cmp"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"sort"
	"time"
)

type credential struct {
	Hash               string `json:"hash"`
	Confirmed          bool   `json:"confirmed"`
	Revoked            bool   `json:"revoked"`
	LegacyPendingToken string `json:"pending_token,omitempty"` // cleared during startup migration
}
type Command struct {
	ID          string         `json:"id"`
	Device      string         `json:"device"`
	Kind        string         `json:"kind"`
	Args        map[string]any `json:"args,omitempty"`
	Status      string         `json:"status"`
	CreatedAt   time.Time      `json:"created_at"`
	ExpiresAt   time.Time      `json:"expires_at"`
	DeliveredAt *time.Time     `json:"delivered_at,omitempty"`
	CompletedAt *time.Time     `json:"completed_at,omitempty"`
	Error       string         `json:"error,omitempty"`
	Result      map[string]any `json:"result,omitempty"`
}
type CommandResult struct {
	ID     string         `json:"id"`
	Status string         `json:"status"`
	Error  string         `json:"error,omitempty"`
	Result map[string]any `json:"result,omitempty"`
}
type RolloutStatus struct {
	Version   string    `json:"version"`
	Phase     string    `json:"phase"`
	Canaries  []string  `json:"canaries"`
	Reason    string    `json:"reason,omitempty"`
	StartedAt time.Time `json:"started_at"`
}
type Sample struct {
	Value float64   `json:"value"`
	TS    time.Time `json:"ts"`
}
type Incident struct {
	ID                string     `json:"id"`
	Device            string     `json:"device"`
	StartedAt         time.Time  `json:"started_at"`
	EndedAt           *time.Time `json:"ended_at,omitempty"`
	DurationS         int64      `json:"duration_s"`
	PeakLoadPercent   *float64   `json:"peak_load_percent,omitempty"`
	MinBatteryPercent *float64   `json:"min_battery_percent,omitempty"`
	TelemetryGaps     int        `json:"telemetry_gaps"`
	Events            []Event    `json:"events"`
}
type operationState struct {
	Credentials map[string]*credential       `json:"credentials"`
	Commands    map[string][]*Command        `json:"commands"`
	Rollout     RolloutStatus                `json:"rollout"`
	Samples     map[string]map[string]Sample `json:"samples"`
	Incidents   []Incident                   `json:"incidents"`
}

func cloneMap(m map[string]any) map[string]any {
	if m == nil {
		return nil
	}
	b, _ := json.Marshal(m)
	var cp map[string]any
	_ = json.Unmarshal(b, &cp)
	return cp
}
func (s *Store) initOperations() bool {
	migrated := false
	if s.Operations.Credentials == nil {
		s.Operations.Credentials = map[string]*credential{}
	}
	if s.Operations.Commands == nil {
		s.Operations.Commands = map[string][]*Command{}
	}
	if s.Operations.Samples == nil {
		s.Operations.Samples = map[string]map[string]Sample{}
	}
	if s.Operations.Incidents == nil {
		s.Operations.Incidents = []Incident{}
	}
	if s.Operations.Rollout.Phase == "" {
		s.Operations.Rollout = RolloutStatus{Version: s.Rollout, Phase: "idle", Canaries: []string{}}
		if s.Rollout != "" {
			s.Operations.Rollout.Phase = "fleet"
		}
	}
	for _, c := range s.Operations.Credentials {
		if c.LegacyPendingToken != "" {
			c.LegacyPendingToken = ""
			migrated = true
		}
	}
	return migrated
}
func randomID() (string, error) {
	b := make([]byte, 24)
	if _, err := rand.Read(b); err != nil {
		return "", err
	}
	return hex.EncodeToString(b), nil
}
func tokenHash(token string) string {
	h := sha256.Sum256([]byte(token))
	return hex.EncodeToString(h[:])
}

// Authenticate binds device credentials to an identity. The join token remains
// valid only until a device proves that it durably saved its unique credential.
func (s *Store) Authenticate(id, token string) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	if id == "" || token == "" {
		return false
	}
	c := s.Operations.Credentials[id]
	if c != nil && c.Revoked {
		return false
	}
	if c != nil && subtle.ConstantTimeCompare([]byte(c.Hash), []byte(tokenHash(token))) == 1 {
		return true
	}
	return (c == nil || !c.Confirmed) && subtle.ConstantTimeCompare([]byte(s.joinToken), []byte(token)) == 1
}
func (s *Store) Enroll(id, token string) (string, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	c := s.Operations.Credentials[id]
	if c != nil && c.Revoked {
		return "", errors.New("credential revoked")
	}
	// Rotate an unconfirmed candidate on each shared-token check-in. This lets a
	// device recover from a lost response without storing plaintext credentials.
	usingJoinToken := subtle.ConstantTimeCompare([]byte(s.joinToken), []byte(token)) == 1
	var issued string
	changed := false
	if c == nil || (!c.Confirmed && usingJoinToken) {
		tok, err := randomID()
		if err != nil {
			return "", err
		}
		c = &credential{Hash: tokenHash(tok)}
		s.Operations.Credentials[id] = c
		issued = tok
		changed = true
	}
	if !c.Confirmed && subtle.ConstantTimeCompare([]byte(c.Hash), []byte(tokenHash(token))) == 1 {
		c.Confirmed = true
		changed = true
	}
	if d := s.Devices[id]; d != nil {
		state := "pending"
		if c.Confirmed {
			state = "enrolled"
		}
		if d.CredentialState != state {
			d.CredentialState = state
			changed = true
		}
	}
	if changed {
		if err := s.persist(); err != nil {
			return "", err
		}
	}
	return issued, nil
}
func (s *Store) RevokeCredential(id string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	d := s.Devices[id]
	if d == nil {
		return errors.New("unknown device")
	}
	s.Operations.Credentials[id] = &credential{Revoked: true}
	d.CredentialState = "revoked"
	return s.persist()
}
func (s *Store) AcknowledgeConfig(id string, rev uint32, errMsg string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	d := s.Devices[id]
	if d == nil {
		return errors.New("unknown device")
	}
	changed := false
	if rev <= d.ConfigRev && d.AppliedConfigRev != rev {
		d.AppliedConfigRev = rev
		changed = true
	}
	if d.ConfigError != errMsg {
		d.ConfigError = errMsg
		changed = true
	}
	if !changed {
		return nil
	}
	return s.persist()
}
func (s *Store) QueueCommand(id, kind string, args map[string]any) (*Command, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.Devices[id] == nil {
		return nil, errors.New("unknown device")
	}
	switch kind {
	case "reboot", "diagnostics":
		if len(args) > 0 {
			return nil, errors.New("command takes no arguments")
		}
	case "self_test":
		for k, v := range args {
			if _, ok := v.(bool); k != "deep" || !ok {
				return nil, errors.New("self_test expects boolean deep")
			}
		}
	case "beeper":
		if len(args) != 1 {
			return nil, errors.New("beeper expects boolean enable")
		}
		if _, ok := args["enable"].(bool); !ok {
			return nil, errors.New("beeper expects boolean enable")
		}
	default:
		return nil, errors.New("unsupported command")
	}
	s.expireCommandsLocked(id)
	pending := 0
	for _, c := range s.Operations.Commands[id] {
		if c.Status == "queued" || c.Status == "delivered" {
			pending++
		}
	}
	if pending >= 16 {
		return nil, errors.New("command queue full")
	}
	key, err := randomID()
	if err != nil {
		return nil, err
	}
	now := time.Now().UTC()
	c := &Command{ID: key, Device: id, Kind: kind, Args: cloneMap(args), Status: "queued", CreatedAt: now, ExpiresAt: now.Add(15 * time.Minute)}
	cmds := append(s.Operations.Commands[id], c)
	if len(cmds) > 100 {
		cmds = cmds[len(cmds)-100:]
	}
	s.Operations.Commands[id] = cmds
	if err := s.persist(); err != nil {
		return nil, err
	}
	cp := *c
	return &cp, nil
}
func (s *Store) expireCommandsLocked(id string) bool {
	now := time.Now().UTC()
	changed := false
	for _, c := range s.Operations.Commands[id] {
		if (c.Status == "queued" || c.Status == "delivered") && now.After(c.ExpiresAt) {
			c.Status = "expired"
			c.Error = "device did not complete command before deadline"
			c.CompletedAt = &now
			changed = true
		}
	}
	return changed
}
func (s *Store) Commands(id string) []Command {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.expireCommandsLocked(id) {
		_ = s.persist()
	}
	out := []Command{}
	for _, c := range s.Operations.Commands[id] {
		cp := *c
		cp.Args = cloneMap(c.Args)
		cp.Result = cloneMap(c.Result)
		out = append(out, cp)
	}
	return out
}
func (s *Store) ExchangeCommands(id string, results []CommandResult) ([]Command, []string, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	changed := s.expireCommandsLocked(id)
	acks := []string{}
	for _, res := range results {
		if res.Status != "succeeded" && res.Status != "failed" {
			continue
		}
		for _, c := range s.Operations.Commands[id] {
			if c.ID != res.ID {
				continue
			}
			if c.Status == "delivered" {
				now := time.Now().UTC()
				c.Status = res.Status
				c.Error = res.Error
				c.Result = cloneMap(res.Result)
				c.CompletedAt = &now
				changed = true
			}
			if c.Status != "queued" {
				acks = append(acks, res.ID)
			}
			break
		}
	}
	out := []Command{}
	for _, c := range s.Operations.Commands[id] {
		if c.Status == "queued" || c.Status == "delivered" {
			now := time.Now().UTC()
			if c.Status != "delivered" {
				c.Status = "delivered"
				changed = true
			}
			if c.DeliveredAt == nil {
				c.DeliveredAt = &now
				changed = true
			}
			cp := *c
			cp.Args = cloneMap(c.Args)
			out = append(out, cp)
			break
		}
	}
	if changed {
		return out, acks, s.persist()
	}
	return out, acks, nil
}
func (s *Store) StartRollout(version string, canaries []string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	seen := map[string]bool{}
	unique := make([]string, 0, len(canaries))
	for _, id := range canaries {
		if seen[id] {
			continue
		}
		d := s.Devices[id]
		if d == nil {
			return fmt.Errorf("unknown canary %s", id)
		}
		seen[id] = true
		unique = append(unique, id)
		if d.TargetFW != "" && d.TargetFW != version {
			return fmt.Errorf("canary %s is pinned to %s", id, d.TargetFW)
		}
		if time.Since(d.LastSeen) > 3*time.Minute {
			return fmt.Errorf("canary %s is not recently reachable", id)
		}
	}
	phase := "canary"
	if version == "" {
		phase = "idle"
	} else if len(unique) == 0 {
		return errors.New("select at least one canary")
	}
	s.Rollout = version
	s.Operations.Rollout = RolloutStatus{Version: version, Phase: phase, Canaries: unique, StartedAt: time.Now().UTC()}
	return s.persist()
}
func (s *Store) rolloutLocked() RolloutStatus {
	ro := &s.Operations.Rollout
	if ro.Phase == "canary" || ro.Phase == "fleet" {
		for _, id := range ro.Canaries {
			d := s.Devices[id]
			if d == nil {
				continue
			}
			reason := ""
			if d.Health.OTAState == "failed" || d.Health.OTAState == "rollback" {
				reason = "canary reported update failure"
			}
			if d.Health.OTARejected != "" && d.Health.OTARejected == ro.Version {
				reason = "canary rolled back the new firmware"
			}
			if time.Since(ro.StartedAt) > 5*time.Minute && time.Since(d.LastSeen) > 3*time.Minute {
				reason = "canary stopped checking in"
			}
			if time.Since(ro.StartedAt) > 15*time.Minute && d.FW != ro.Version {
				reason = "canary update did not complete before deadline"
			}
			if reason != "" {
				ro.Phase = "halted"
				ro.Reason = reason + ": " + id
				_ = s.persist()
				break
			}
		}
	}
	cp := *ro
	cp.Canaries = append([]string{}, ro.Canaries...)
	return cp
}
func (s *Store) RolloutStatus() RolloutStatus {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.rolloutLocked()
}
func (s *Store) PromoteRollout() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	ro := s.rolloutLocked()
	if ro.Phase != "canary" {
		return errors.New("rollout is not in canary phase")
	}
	for _, id := range ro.Canaries {
		d := s.Devices[id]
		if d == nil || d.FW != ro.Version || d.Health.OTAState != "valid" || time.Since(d.LastSeen) > 3*time.Minute {
			return errors.New("all canaries must report healthy confirmed firmware")
		}
	}
	s.Operations.Rollout.Phase = "fleet"
	return s.persist()
}

// ProcessSamples preserves timestamp ordering and emits transitions for HTTP
// uploads too, so MQTT is not required for outage reports or alerting.
func (s *Store) ProcessSamples(id string, samples map[string][]Sample) error {
	type point struct {
		field string
		Sample
	}
	points := []point{}
	for field, ss := range samples {
		for _, v := range ss {
			points = append(points, point{field, v})
		}
	}
	// A stable, explicit ordering makes simultaneous flag/numeric records
	// deterministic. AC loss is processed before associated battery samples.
	priority := func(field string) int {
		if field == "ac_present" {
			return 0
		}
		if field == "battery_percent" || field == "load_percent" || field == "output_watts" {
			return 1
		}
		if field == "low_battery" || field == "overload" || field == "shutdown_imminent" {
			return 2
		}
		return 3
	}
	sort.SliceStable(points, func(i, j int) bool {
		if points[i].TS.Equal(points[j].TS) {
			return cmp.Compare(priority(points[i].field), priority(points[j].field)) < 0
		}
		return points[i].TS.Before(points[j].TS)
	})
	s.mu.Lock()
	if s.Operations.Samples[id] == nil {
		s.Operations.Samples[id] = map[string]Sample{}
	}
	values := s.Operations.Samples[id]
	emitted := []Event{}
	for _, p := range points {
		old, had := values[p.field]
		if had && !p.TS.After(old.TS) {
			continue
		}
		values[p.field] = p.Sample
		var active *Incident
		for i := len(s.Operations.Incidents) - 1; i >= 0; i-- {
			x := &s.Operations.Incidents[i]
			if x.Device == id && x.EndedAt == nil {
				active = x
				break
			}
		}
		kind, detail := "", ""
		if p.field == "ac_present" && ((had && old.Value != p.Value) || (!had && p.Value == 0)) {
			if p.Value == 0 {
				kind = "power_lost"
				detail = "running on battery"
			} else {
				kind = "power_restored"
			}
		}
		if (p.field == "low_battery" || p.field == "overload" || p.field == "shutdown_imminent" ||
			p.field == "battery_needs_replacement") && p.Value != 0 && (!had || old.Value != p.Value) {
			kind = p.field
		}
		if kind == "power_lost" && active == nil {
			x := Incident{ID: fmt.Sprintf("%s-%d", id, p.TS.UnixMicro()), Device: id, StartedAt: p.TS, Events: []Event{}}
			// Change-only telemetry often has no battery/load sample at the exact
			// transition. Seed the incident with the most recently known readings.
			if v, ok := values["load_percent"]; ok && v.TS.Before(p.TS) {
				x.PeakLoadPercent = floatPtr(v.Value)
			}
			if v, ok := values["battery_percent"]; ok && v.TS.Before(p.TS) {
				x.MinBatteryPercent = floatPtr(v.Value)
			}
			s.Operations.Incidents = append(s.Operations.Incidents, x)
			active = &s.Operations.Incidents[len(s.Operations.Incidents)-1]
		}
		if active != nil {
			if p.field == "load_percent" && (active.PeakLoadPercent == nil || p.Value > *active.PeakLoadPercent) {
				v := p.Value
				active.PeakLoadPercent = &v
			}
			if p.field == "battery_percent" && (active.MinBatteryPercent == nil || p.Value < *active.MinBatteryPercent) {
				v := p.Value
				active.MinBatteryPercent = &v
			}
		}
		if kind != "" {
			ev := Event{TS: p.TS, Device: id, Kind: kind, Detail: detail}
			emitted = append(emitted, ev)
			s.events = append(s.events, ev)
			if active != nil {
				active.Events = append(active.Events, ev)
			}
		}
		if kind == "power_restored" && active != nil {
			ts := p.TS
			active.EndedAt = &ts
			active.DurationS = int64(ts.Sub(active.StartedAt).Seconds())
		}
	}
	if len(s.events) > 5000 {
		s.events = s.events[len(s.events)-5000:]
	}
	if len(s.Operations.Incidents) > 1000 {
		s.Operations.Incidents = s.Operations.Incidents[len(s.Operations.Incidents)-1000:]
	}
	var err error
	// Ordinary latest-value changes are persisted by the next 15-second
	// check-in. Transitions are durable immediately because they drive incident
	// history and alerts.
	if len(emitted) > 0 {
		err = s.persist()
		if err == nil {
			err = s.persistEvents()
		}
	}
	hook := s.EventHook
	s.mu.Unlock()
	if err == nil && hook != nil {
		for _, e := range emitted {
			hook(e)
		}
	}
	return err
}

func floatPtr(v float64) *float64 { return &v }

func (s *Store) Incidents(device string) []Incident {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := []Incident{}
	for i := len(s.Operations.Incidents) - 1; i >= 0; i-- {
		x := s.Operations.Incidents[i]
		if device != "" && x.Device != device {
			continue
		}
		if x.EndedAt == nil {
			x.DurationS = int64(time.Since(x.StartedAt).Seconds())
		}
		x.Events = append([]Event{}, x.Events...)
		out = append(out, x)
	}
	return out
}
func (s *Store) LatestSamples(id string) map[string]Sample {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := map[string]Sample{}
	for k, v := range s.Operations.Samples[id] {
		out[k] = v
	}
	return out
}

type BatteryReplacement struct {
	InstalledAt string `json:"installed_at"`
	Note        string `json:"note,omitempty"`
}

func (s *Store) RecordBattery(id, date, note string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	d := s.Devices[id]
	if d == nil {
		return errors.New("unknown device")
	}
	d.BatteryInstalledAt = date
	d.BatteryReplacements = append(d.BatteryReplacements, BatteryReplacement{date, note})
	return s.persist()
}
func (s *Store) ResetCredential(id string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	d := s.Devices[id]
	if d == nil {
		return errors.New("unknown device")
	}
	delete(s.Operations.Credentials, id)
	d.CredentialState = "pending"
	return s.persist()
}
