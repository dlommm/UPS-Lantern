// upsmond — fleet management server for ESP32 UPS monitors.
//
// Environment:
//
//	UPSMOND_ADDR        listen address           (default ":8080")
//	UPSMOND_DATA        data directory           (default "./data")
//	UPSMOND_VM_URL      VictoriaMetrics base URL (default "http://victoriametrics:8428")
//	UPSMOND_MQTT_URI    MQTT broker, optional    (e.g. "tcp://192.168.1.10:1883")
//	UPSMOND_MQTT_USER   broker username, optional
//	UPSMOND_MQTT_PASS   broker password, optional
//	UPSMOND_ADMIN_PASS  admin UI password, optional (no auth when empty)
package main

import (
	"io"
	"log"
	"net/http"
	"os"

	"upsmond/internal/api"
	"upsmond/internal/logbuf"
	"upsmond/internal/mqttwatch"
	"upsmond/internal/store"
	"upsmond/internal/vm"
	"upsmond/web"
)

func env(key, def string) string {
	if v := os.Getenv(key); v != "" {
		return v
	}
	return def
}

func main() {
	// Mirror all log output into a 256 KB ring served at /api/v1/admin/logs.
	logRing := logbuf.New(256 * 1024)
	log.SetOutput(io.MultiWriter(os.Stderr, logRing))

	addr := env("UPSMOND_ADDR", ":8080")
	dataDir := env("UPSMOND_DATA", "./data")
	vmURL := env("UPSMOND_VM_URL", "http://victoriametrics:8428")

	st, err := store.Open(dataDir)
	if err != nil {
		log.Fatalf("store: %v", err)
	}
	vmc := vm.New(vmURL)

	var live api.LiveProvider
	if uri := os.Getenv("UPSMOND_MQTT_URI"); uri != "" {
		w, err := mqttwatch.Start(uri, os.Getenv("UPSMOND_MQTT_USER"),
			os.Getenv("UPSMOND_MQTT_PASS"), st)
		if err != nil {
			log.Printf("mqtt: %v (continuing without)", err)
		} else {
			live = w
		}
	}

	srv := api.New(st, vmc, live, dataDir, os.Getenv("UPSMOND_ADMIN_PASS"), web.FS())
	srv.LogDump = logRing.Dump

	log.Printf("upsmond listening on %s (data=%s, vm=%s)", addr, dataDir, vmURL)
	log.Printf("device join token: %s", st.JoinToken())
	log.Fatal(http.ListenAndServe(addr, srv.Mux))
}
