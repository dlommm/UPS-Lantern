// Package mqttwatch mirrors the devices' MQTT state topics for the fleet UI's
// live view and records power events (on-battery, restored, low battery) into
// the timeline. Optional — the server works without a broker.
package mqttwatch

import (
	"log"
	"strconv"
	"strings"
	"sync"
	"time"

	mqtt "github.com/eclipse/paho.mqtt.golang"

	"upsmond/internal/store"
)

type Watcher struct {
	mu    sync.Mutex
	live  map[string]map[string]float64 // device -> field -> value
	store *store.Store
}

func Start(uri, user, pass string, st *store.Store) (*Watcher, error) {
	w := &Watcher{live: map[string]map[string]float64{}, store: st}

	opts := mqtt.NewClientOptions().
		AddBroker(uri).
		SetClientID("upsmond-" + strconv.FormatInt(time.Now().Unix()%100000, 10)).
		SetAutoReconnect(true).
		SetConnectRetry(true).
		SetConnectRetryInterval(10 * time.Second)
	if user != "" {
		opts.SetUsername(user)
		opts.SetPassword(pass)
	}
	opts.OnConnect = func(c mqtt.Client) {
		log.Printf("mqtt: connected to %s", uri)
		c.Subscribe("upsmon/+/state/#", 0, w.onState)
		c.Subscribe("upsmon/+/availability", 0, w.onAvailability)
	}

	client := mqtt.NewClient(opts)
	if tok := client.Connect(); tok.Wait() && tok.Error() != nil {
		// AutoReconnect keeps retrying in the background; not fatal.
		log.Printf("mqtt: initial connect failed (will retry): %v", tok.Error())
	}
	return w, nil
}

func (w *Watcher) onState(_ mqtt.Client, msg mqtt.Message) {
	// upsmon/<device>/state/<field>
	parts := strings.Split(msg.Topic(), "/")
	if len(parts) != 4 {
		return
	}
	device, field := parts[1], parts[3]
	v, err := strconv.ParseFloat(string(msg.Payload()), 64)
	if err != nil {
		return
	}

	w.mu.Lock()
	m := w.live[device]
	if m == nil {
		m = map[string]float64{}
		w.live[device] = m
	}
	prev, had := m[field]
	m[field] = v
	w.mu.Unlock()

	// Timeline events on meaningful transitions.
	if had && prev != v {
		switch field {
		case "ac_present":
			if v == 0 {
				w.store.AddEvent(device, "power_lost", "running on battery")
			} else {
				w.store.AddEvent(device, "power_restored", "")
			}
		case "low_battery":
			if v != 0 {
				w.store.AddEvent(device, "low_battery", "")
			}
		case "overload":
			if v != 0 {
				w.store.AddEvent(device, "overload", "")
			}
		case "shutdown_imminent":
			if v != 0 {
				w.store.AddEvent(device, "shutdown_imminent", "")
			}
		}
	}
}

func (w *Watcher) onAvailability(_ mqtt.Client, msg mqtt.Message) {
	parts := strings.Split(msg.Topic(), "/")
	if len(parts) != 3 {
		return
	}
	device := parts[1]
	if string(msg.Payload()) == "offline" {
		w.store.AddEvent(device, "device_offline", "MQTT last will")
	}
}

// Live returns the latest MQTT-mirrored values for a device (nil if none).
func (w *Watcher) Live(device string) map[string]float64 {
	w.mu.Lock()
	defer w.mu.Unlock()
	src := w.live[device]
	if src == nil {
		return nil
	}
	out := make(map[string]float64, len(src))
	for k, v := range src {
		out[k] = v
	}
	return out
}
