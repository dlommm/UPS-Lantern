// Package alerts fans fleet events out to notification channels: generic
// webhook, ntfy, Pushover, and Telegram. Config persists in data/alerts.json.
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
	WebhookURL    string `json:"webhook_url"`
	NtfyURL       string `json:"ntfy_url"` // full topic URL, e.g. https://ntfy.sh/my-ups
	PushoverToken string `json:"pushover_token"`
	PushoverUser  string `json:"pushover_user"`
	TelegramToken string `json:"telegram_token"`
	TelegramChat  string `json:"telegram_chat"`
}

// Event kinds that fire notifications.
var alertKinds = map[string]bool{
	"power_lost": true, "power_restored": true, "low_battery": true,
	"shutdown_imminent": true, "overload": true, "brownout": true,
	"device_offline": true, "device_online": true, "coredump_uploaded": true,
}

type Notifier struct {
	mu   sync.Mutex
	cfg  Config
	path string
	http *http.Client
}

func New(dataDir string) *Notifier {
	n := &Notifier{
		path: filepath.Join(dataDir, "alerts.json"),
		http: &http.Client{Timeout: 15 * time.Second},
	}
	if b, err := os.ReadFile(n.path); err == nil {
		json.Unmarshal(b, &n.cfg)
	}
	return n
}

func (n *Notifier) Config() Config {
	n.mu.Lock()
	defer n.mu.Unlock()
	return n.cfg
}

func (n *Notifier) SetConfig(c Config) error {
	n.mu.Lock()
	n.cfg = c
	n.mu.Unlock()
	b, err := json.MarshalIndent(c, "", "  ")
	if err != nil {
		return err
	}
	return os.WriteFile(n.path, b, 0o600)
}

// Notify sends an event to all configured channels (async, best-effort).
func (n *Notifier) Notify(device, kind, detail string) {
	if !alertKinds[kind] {
		return
	}
	go n.send(device, kind, detail)
}

// Test fires a synthetic notification and returns per-channel results.
func (n *Notifier) Test() map[string]string {
	return n.send("test-device", "test", "test notification from upsmond")
}

func (n *Notifier) send(device, kind, detail string) map[string]string {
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

	if cfg.WebhookURL != "" {
		body, _ := json.Marshal(map[string]string{
			"device": device, "kind": kind, "detail": detail,
			"ts": time.Now().UTC().Format(time.RFC3339),
		})
		record("webhook", n.post(cfg.WebhookURL, "application/json", body, nil))
	}
	if cfg.NtfyURL != "" {
		record("ntfy", n.post(cfg.NtfyURL, "text/plain", []byte(msg),
			map[string]string{"Title": title, "Tags": "zap"}))
	}
	if cfg.PushoverToken != "" && cfg.PushoverUser != "" {
		form := url.Values{"token": {cfg.PushoverToken}, "user": {cfg.PushoverUser},
			"title": {title}, "message": {msg}}
		record("pushover", n.post("https://api.pushover.net/1/messages.json",
			"application/x-www-form-urlencoded", []byte(form.Encode()), nil))
	}
	if cfg.TelegramToken != "" && cfg.TelegramChat != "" {
		form := url.Values{"chat_id": {cfg.TelegramChat}, "text": {msg}}
		record("telegram", n.post(
			"https://api.telegram.org/bot"+cfg.TelegramToken+"/sendMessage",
			"application/x-www-form-urlencoded", []byte(form.Encode()), nil))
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
		return err
	}
	defer resp.Body.Close()
	if resp.StatusCode/100 != 2 {
		return fmt.Errorf("HTTP %d", resp.StatusCode)
	}
	return nil
}
