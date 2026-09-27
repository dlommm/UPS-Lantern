package alerts

import (
	"encoding/json"
	"fmt"
	"log"
	"os"
	"strings"
	"time"
)

type Rule struct {
	Device           string     `json:"device"`
	Kinds            []string   `json:"kinds"`
	Enabled          *bool      `json:"enabled,omitempty"`
	DelaySeconds     int        `json:"delay_seconds"`
	DedupSeconds     int        `json:"dedup_seconds"`
	MaintenanceUntil *time.Time `json:"maintenance_until,omitempty"`
}
type Delivery struct {
	ID            string            `json:"id"`
	Device        string            `json:"device"`
	Kind          string            `json:"kind"`
	Detail        string            `json:"detail"`
	Status        string            `json:"status"`
	CreatedAt     time.Time         `json:"created_at"`
	NextAttemptAt time.Time         `json:"next_attempt_at"`
	Attempts      int               `json:"attempts"`
	Channels      map[string]string `json:"channels"`
	Error         string            `json:"error,omitempty"`
}

func atomicWrite(path string, b []byte) error {
	f, err := os.OpenFile(path+".tmp", os.O_CREATE|os.O_TRUNC|os.O_WRONLY, 0600)
	if err != nil {
		return err
	}
	if _, err = f.Write(b); err != nil {
		f.Close()
		return err
	}
	if err = f.Sync(); err != nil {
		f.Close()
		return err
	}
	if err = f.Close(); err != nil {
		return err
	}
	return os.Rename(path+".tmp", path)
}
func (n *Notifier) persistLocked() error {
	b, err := json.Marshal(n.history)
	if err != nil {
		return err
	}
	return atomicWrite(n.queuePath, b)
}
func (n *Notifier) Close() { n.closeOnce.Do(func() { close(n.stop) }) }
func (n *Notifier) run() {
	t := time.NewTicker(time.Second)
	defer t.Stop()
	for {
		select {
		case <-n.stop:
			return
		case <-t.C:
			n.process()
		case <-n.wake:
			n.process()
		}
	}
}
func ruleMatches(r Rule, device, kind string) bool {
	if r.Device != "" && r.Device != "*" && r.Device != device {
		return false
	}
	if len(r.Kinds) == 0 {
		return true
	}
	for _, k := range r.Kinds {
		if k == kind {
			return true
		}
	}
	return false
}
func (n *Notifier) Notify(device, kind, detail string) {
	if !alertKinds[kind] {
		return
	}
	n.mu.Lock()
	now := time.Now().UTC()
	delay, dedup := 0, 60
	reason := ""
	for _, r := range n.cfg.Rules {
		if !ruleMatches(r, device, kind) {
			continue
		}
		if r.Enabled != nil && !*r.Enabled {
			reason = "disabled by rule"
		}
		if r.MaintenanceUntil != nil && now.Before(*r.MaintenanceUntil) {
			reason = "maintenance window"
		}
		if r.DelaySeconds > delay {
			delay = r.DelaySeconds
		}
		if r.DedupSeconds > 0 {
			dedup = r.DedupSeconds
		}
	}
	// Recovery before delayed delivery cancels a transient disconnect/outage,
	// and the recovery itself is then noise: nobody was told about the cause.
	recovered := map[string]string{"device_online": "device_offline", "power_restored": "power_lost"}[kind]
	for i := range n.history {
		d := &n.history[i]
		if recovered != "" && d.Device == device && d.Kind == recovered && d.Status == "pending" && d.Attempts == 0 {
			d.Status = "suppressed"
			d.Error = "recovered before delay elapsed"
			reason = "transient: its " + strings.ReplaceAll(recovered, "_", " ") + " alert was withdrawn"
		}
		if d.Device == device && d.Kind == kind && now.Sub(d.CreatedAt) < time.Duration(dedup)*time.Second && d.Status != "suppressed" {
			reason = "duplicate within rule window"
		}
	}
	channels := map[string]string{}
	c := n.cfg
	if c.WebhookURL != "" {
		channels["webhook"] = "pending"
	}
	if c.NtfyURL != "" {
		channels["ntfy"] = "pending"
	}
	if c.PushoverToken != "" && c.PushoverUser != "" {
		channels["pushover"] = "pending"
	}
	if c.TelegramToken != "" && c.TelegramChat != "" {
		channels["telegram"] = "pending"
	}
	if c.emailEnabled() {
		channels["email"] = "pending"
	}
	status := "pending"
	if len(channels) == 0 {
		reason = "no notification channels configured"
	}
	if reason != "" {
		status = "suppressed"
	}
	d := Delivery{ID: fmt.Sprintf("%d-%d", now.UnixNano(), len(n.history)), Device: device, Kind: kind, Detail: detail, Status: status, CreatedAt: now, NextAttemptAt: now.Add(time.Duration(delay) * time.Second), Channels: channels, Error: reason}
	n.history = append(n.history, d)
	// Retain pending entries, plus the newest 500 completed attempts.
	if len(n.history) > 1000 {
		for i, x := range n.history {
			if x.Status != "pending" {
				n.history = append(n.history[:i], n.history[i+1:]...)
				break
			}
		}
	}
	err := n.persistLocked()
	n.mu.Unlock()
	if err != nil {
		log.Printf("alerts: cannot persist delivery: %v", err)
		return
	}
	select {
	case n.wake <- struct{}{}:
	default:
	}
}
func (n *Notifier) History() []Delivery {
	n.mu.Lock()
	defer n.mu.Unlock()
	out := make([]Delivery, 0, len(n.history))
	for i := len(n.history) - 1; i >= 0; i-- {
		d := n.history[i]
		d.Channels = cloneChannels(d.Channels)
		out = append(out, d)
	}
	return out
}
func cloneChannels(c map[string]string) map[string]string {
	o := map[string]string{}
	for k, v := range c {
		o[k] = v
	}
	return o
}
func (n *Notifier) process() {
	n.dispatch.Lock()
	defer n.dispatch.Unlock()
	n.mu.Lock()
	ids := []string{}
	for _, d := range n.history {
		if d.Status == "pending" && !time.Now().Before(d.NextAttemptAt) {
			ids = append(ids, d.ID)
		}
	}
	n.mu.Unlock()
	for _, id := range ids {
		n.mu.Lock()
		idx := -1
		for i := range n.history {
			if n.history[i].ID == id {
				idx = i
				break
			}
		}
		if idx < 0 || n.history[idx].Status != "pending" {
			n.mu.Unlock()
			continue
		}
		d := n.history[idx]
		only := map[string]bool{}
		for channel, status := range d.Channels {
			if status != "ok" {
				only[channel] = true
			}
		}
		n.history[idx].Attempts++
		n.history[idx].NextAttemptAt = time.Now().UTC().Add(time.Minute)
		if err := n.persistLocked(); err != nil {
			n.mu.Unlock()
			continue
		}
		n.mu.Unlock()
		results := n.sendChannels(d.Device, d.Kind, d.Detail, only)
		n.mu.Lock()
		idx = -1
		for i := range n.history {
			if n.history[i].ID == id {
				idx = i
				break
			}
		}
		if idx < 0 {
			n.mu.Unlock()
			continue
		}
		entry := &n.history[idx]
		failures := []string{}
		for channel := range only {
			result, ok := results[channel]
			if !ok {
				result = "channel no longer configured"
			}
			entry.Channels[channel] = result
			if result != "ok" {
				failures = append(failures, channel+": "+result)
			}
		}
		if len(failures) == 0 {
			entry.Status = "delivered"
			entry.Error = ""
		} else {
			entry.Error = strings.Join(failures, "; ")
			if entry.Attempts >= 6 {
				entry.Status = "failed"
			} else {
				entry.NextAttemptAt = time.Now().UTC().Add(time.Duration(1<<entry.Attempts) * time.Second)
			}
		}
		if err := n.persistLocked(); err != nil {
			log.Printf("alerts: cannot persist delivery result: %v", err)
		}
		n.mu.Unlock()
	}
}
