// Package alerts fans fleet events out to notification channels: generic
// webhook, ntfy, Pushover, Telegram, and email (SMTP). Config persists in
// data/alerts.json.
package alerts

import (
	"bytes"
	"encoding/json"
	"fmt"
	"log"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"
)

type Config struct {
	Rules         []Rule `json:"rules,omitempty"`
	WebhookURL    string `json:"webhook_url"`
	NtfyURL       string `json:"ntfy_url"` // full topic URL, e.g. https://ntfy.sh/my-ups
	PushoverToken string `json:"pushover_token"`
	PushoverUser  string `json:"pushover_user"`
	TelegramToken string `json:"telegram_token"`
	TelegramChat  string `json:"telegram_chat"`
	SMTPHost      string `json:"smtp_host"`
	SMTPPort      int    `json:"smtp_port"` // 587 STARTTLS (default), 465 implicit TLS, 25
	SMTPUser      string `json:"smtp_user"`
	SMTPPass      string `json:"smtp_pass"`
	SMTPFrom      string `json:"smtp_from"`
	SMTPTo        string `json:"smtp_to"` // comma-separated recipients
}

func (c Config) emailEnabled() bool {
	return c.SMTPHost != "" && c.SMTPFrom != "" && c.SMTPTo != ""
}

// Event kinds that fire notifications.
var alertKinds = map[string]bool{
	"power_lost": true, "power_restored": true, "low_battery": true,
	"shutdown_imminent": true, "overload": true, "brownout": true,
	"device_offline": true, "device_online": true, "coredump_uploaded": true,
	"battery_needs_replacement": true,
}

type Notifier struct {
	mu        sync.Mutex
	cfg       Config
	path      string
	http      *http.Client
	history   []Delivery
	queuePath string
	dispatch  sync.Mutex
	wake      chan struct{}
	stop      chan struct{}
	closeOnce sync.Once
}

func New(dataDir string) *Notifier {
	n := &Notifier{
		path:      filepath.Join(dataDir, "alerts.json"),
		queuePath: filepath.Join(dataDir, "alert-deliveries.json"),
		wake:      make(chan struct{}, 1), stop: make(chan struct{}), history: []Delivery{},
		http: &http.Client{Timeout: 15 * time.Second},
	}
	if b, err := os.ReadFile(n.path); err == nil {
		json.Unmarshal(b, &n.cfg)
	}
	if b, err := os.ReadFile(n.queuePath); err == nil {
		_ = json.Unmarshal(b, &n.history)
	}
	go n.run()
	return n
}

func (n *Notifier) Config() Config {
	n.mu.Lock()
	defer n.mu.Unlock()
	return n.cfg
}

func (n *Notifier) SetConfig(c Config) error {
	if c.SMTPPort < 0 || c.SMTPPort > 65535 {
		return fmt.Errorf("SMTP port must be 1–65535")
	}
	for _, r := range c.Rules {
		if r.DelaySeconds < 0 || r.DelaySeconds > 86400 || r.DedupSeconds < 0 || r.DedupSeconds > 604800 {
			return fmt.Errorf("alert delay must be 0–86400 seconds and deduplication 0–604800 seconds")
		}
	}
	b, err := json.MarshalIndent(c, "", "  ")
	if err != nil {
		return err
	}
	n.mu.Lock()
	defer n.mu.Unlock()
	if err := atomicWrite(n.path, b); err != nil {
		return err
	}
	n.cfg = c
	return nil
}

// Test fires a synthetic notification and returns per-channel results.
func (n *Notifier) Test() map[string]string {
	return n.send("test-device", "test", "test notification from UPS Lantern")
}

func (n *Notifier) send(device, kind, detail string) map[string]string {
	return n.sendChannels(device, kind, detail, nil)
}

func (n *Notifier) sendChannels(device, kind, detail string, only map[string]bool) map[string]string {
	cfg := n.Config()
	title := fmt.Sprintf("UPS %s: %s", device, strings.ReplaceAll(kind, "_", " "))
	msg := title
	if detail != "" {
		msg += " — " + detail
	}
	results := map[string]string{}
	record := func(ch string, err error) {
		if err != nil {
			results[ch] = err.Error()
			log.Printf("alerts: %s failed: %v", ch, err)
		} else {
			results[ch] = "ok"
		}
	}

	if cfg.WebhookURL != "" && (only == nil || only["webhook"]) {
		body, _ := json.Marshal(map[string]string{
			"device": device, "kind": kind, "detail": detail,
			"ts": time.Now().UTC().Format(time.RFC3339),
		})
		record("webhook", n.post(cfg.WebhookURL, "application/json", body, nil))
	}
	if cfg.NtfyURL != "" && (only == nil || only["ntfy"]) {
		record("ntfy", n.post(cfg.NtfyURL, "text/plain", []byte(msg),
			map[string]string{"Title": title, "Tags": "zap"}))
	}
	if cfg.PushoverToken != "" && cfg.PushoverUser != "" && (only == nil || only["pushover"]) {
		form := url.Values{"token": {cfg.PushoverToken}, "user": {cfg.PushoverUser},
			"title": {title}, "message": {msg}}
		record("pushover", n.post("https://api.pushover.net/1/messages.json",
			"application/x-www-form-urlencoded", []byte(form.Encode()), nil))
	}
	if cfg.TelegramToken != "" && cfg.TelegramChat != "" && (only == nil || only["telegram"]) {
		form := url.Values{"chat_id": {cfg.TelegramChat}, "text": {msg}}
		record("telegram", n.post(
			"https://api.telegram.org/bot"+cfg.TelegramToken+"/sendMessage",
			"application/x-www-form-urlencoded", []byte(form.Encode()), nil))
	}
	if cfg.emailEnabled() && (only == nil || only["email"]) {
		record("email", sendEmail(cfg, title, msg))
	}
	return results
}

func (n *Notifier) post(u, ctype string, body []byte, headers map[string]string) error {
	req, err := http.NewRequest("POST", u, bytes.NewReader(body))
	if err != nil {
		return err
	}
	req.Header.Set("Content-Type", ctype)
	for k, v := range headers {
		req.Header.Set(k, v)
	}
	resp, err := n.http.Do(req)
	if err != nil {
		return fmt.Errorf("notification request failed")
	}
	defer resp.Body.Close()
	if resp.StatusCode/100 != 2 {
		return fmt.Errorf("HTTP %d", resp.StatusCode)
	}
	return nil
}
