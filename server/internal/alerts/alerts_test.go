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
