// upsim sends a small timestamped UPS trace to a UPS Lantern server. It lets
// administrators exercise outages and alert workflows without an ESP32/UPS.
package main

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"flag"
	"fmt"
	"log"
	"math"
	"net/http"
	"strings"
	"time"
)

const magic = 0x4d535055

type point struct {
	at    time.Duration
	field byte
	value float32
}

func p(at time.Duration, field byte, value float32) point { return point{at, field, value} }

func trace(scenario string) ([]point, error) {
	base := []point{p(0, 11, 1), p(0, 4, 25), p(0, 5, 125), p(0, 7, 100), p(0, 8, 3600)}
	switch scenario {
	case "normal":
		return append(base, p(30*time.Second, 5, 140), p(60*time.Second, 4, 28), p(60*time.Second, 5, 150)), nil
	case "outage":
		return append(base, p(10*time.Second, 11, 0), p(10*time.Second, 5, 125), p(40*time.Second, 7, 75), p(40*time.Second, 8, 2400), p(80*time.Second, 7, 35), p(80*time.Second, 8, 900), p(90*time.Second, 14, 1), p(120*time.Second, 11, 1), p(120*time.Second, 14, 0)), nil
	case "low-battery":
		return append(base, p(10*time.Second, 11, 0), p(45*time.Second, 7, 15), p(45*time.Second, 8, 240), p(45*time.Second, 14, 1), p(50*time.Second, 17, 1)), nil
	case "recovery":
		return append(base, p(10*time.Second, 11, 0), p(90*time.Second, 11, 1)), nil
	default:
		return nil, fmt.Errorf("unknown scenario %q (choose normal, outage, low-battery, recovery)", scenario)
	}
}

func frame(points []point, anchor time.Time) []byte {
	b := new(bytes.Buffer)
	_ = binary.Write(b, binary.LittleEndian, uint32(magic))
	b.WriteByte(1)
	b.WriteByte(1)
	_ = binary.Write(b, binary.LittleEndian, uint16(len(points)))
	_ = binary.Write(b, binary.LittleEndian, anchor.UnixMicro())
	for _, x := range points {
		_ = binary.Write(b, binary.LittleEndian, int64(x.at/time.Microsecond))
		_ = binary.Write(b, binary.LittleEndian, math.Float32bits(x.value))
		b.WriteByte(x.field)
		b.Write([]byte{0, 0, 0})
	}
	return b.Bytes()
}

func post(client *http.Client, url, token, device, contentType string, body []byte) ([]byte, error) {
	req, err := http.NewRequest(http.MethodPost, url, bytes.NewReader(body))
	if err != nil {
		return nil, err
	}
	req.Header.Set("Authorization", "Bearer "+token)
	req.Header.Set("X-Device-Id", device)
	req.Header.Set("Content-Type", contentType)
	resp, err := client.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	var out bytes.Buffer
	_, _ = out.ReadFrom(resp.Body)
	if resp.StatusCode/100 != 2 {
		return nil, fmt.Errorf("%s: HTTP %d: %s", url, resp.StatusCode, strings.TrimSpace(out.String()))
	}
	return out.Bytes(), nil
}

func main() {
	server := flag.String("server", "http://127.0.0.1:8080", "UPS Lantern server URL")
	token := flag.String("token", "", "device join or credential token")
	device := flag.String("device", "ups-simulator", "simulated device ID")
	scenario := flag.String("scenario", "outage", "normal, outage, low-battery, or recovery")
	flag.Parse()
	if *token == "" {
		log.Fatal("pass -token from Add device in UPS Lantern")
	}
	points, err := trace(*scenario)
	if err != nil {
		log.Fatal(err)
	}
	client := &http.Client{Timeout: 10 * time.Second}
	base := strings.TrimRight(*server, "/")
	checkin, _ := json.Marshal(map[string]any{"device": *device, "name": "UPS simulator", "fw": "sim-1.0.0", "ip": "127.0.0.1", "uptime_s": 1, "heap_free": 100000, "rssi": -40, "buffered": len(points), "dropped": 0, "config_rev": 0, "mqtt_connected": false, "ota_state": "idle", "ups": map[string]string{"vendor": "Simulator", "product": *scenario, "serial": "SIM-001"}, "ups_attached": true, "ups_stale": false, "last_usb_read_age_s": 0, "upload_healthy": true, "last_upload_age_s": 0})
	if _, err = post(client, base+"/api/v1/checkin", *token, *device, "application/json", checkin); err != nil {
		log.Fatal(err)
	}
	// End the trace at the current time so dashboards querying through now
	// include the whole scenario as soon as the server acknowledges it.
	anchor := time.Now().UTC().Add(-points[len(points)-1].at)
	resp, err := post(client, base+"/api/v1/ingest", *token, *device, "application/x-upsm-v1", frame(points, anchor))
	if err != nil {
		log.Fatal(err)
	}
	fmt.Printf("scenario %q uploaded for %s (%d samples); server ack: %s\n", *scenario, *device, len(points), strings.TrimSpace(string(resp)))
}
