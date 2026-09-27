package alerts

import (
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
	"testing"
	"time"
)

func TestConfigPersists(t *testing.T) {
	dir := t.TempDir()
	n := New(dir)
	if err := n.SetConfig(Config{WebhookURL: "http://x/hook"}); err != nil {
		t.Fatal(err)
	}
	n2 := New(dir)
	if n2.Config().WebhookURL != "http://x/hook" {
		t.Fatal("config not persisted")
	}
}

func TestWebhookFiresAndFilters(t *testing.T) {
	got := make(chan map[string]string, 2)
	ts := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		b, _ := io.ReadAll(r.Body)
		var m map[string]string
		json.Unmarshal(b, &m)
		got <- m
	}))
	defer ts.Close()

	n := New(t.TempDir())
	n.SetConfig(Config{WebhookURL: ts.URL})

	n.Notify("ups-1", "power_lost", "on battery")
	select {
	case m := <-got:
		if m["device"] != "ups-1" || m["kind"] != "power_lost" {
			t.Fatalf("payload = %v", m)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("webhook never fired")
	}

	// Non-alert kinds are filtered out.
	n.Notify("ups-1", "config_change", "")
	select {
	case <-got:
		t.Fatal("non-alert kind fired a notification")
	case <-time.After(300 * time.Millisecond):
	}
}

func TestTransientOutageSendsNothing(t *testing.T) {
	n := New(t.TempDir())
	defer n.Close()
	n.SetConfig(Config{WebhookURL: "http://127.0.0.1:1/unused",
		Rules: []Rule{{Kinds: []string{"power_lost"}, DelaySeconds: 60}}})
	n.Notify("ups-1", "power_lost", "on battery")
	n.Notify("ups-1", "power_restored", "")
	for _, d := range n.History() {
		if d.Status != "suppressed" {
			t.Fatalf("%s delivery is %s; a withdrawn outage must not notify its recovery", d.Kind, d.Status)
		}
	}
}

func TestEmailChannelRequiresHostSenderAndRecipient(t *testing.T) {
	if (Config{SMTPHost: "mail", SMTPFrom: "a@x"}).emailEnabled() {
		t.Fatal("email enabled without recipients")
	}
	if !(Config{SMTPHost: "mail", SMTPFrom: "a@x", SMTPTo: "b@x"}).emailEnabled() {
		t.Fatal("complete email config not enabled")
	}
	if err := New(t.TempDir()).SetConfig(Config{SMTPPort: 70000}); err == nil {
		t.Fatal("invalid SMTP port accepted")
	}
}
