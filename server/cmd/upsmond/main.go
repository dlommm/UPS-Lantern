// upsmond is the UPS Lantern fleet server.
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
	"context"
	"errors"
	"io"
	"log"
	"net/http"
	"os"
	"os/signal"
	"syscall"
	"time"

	"upsmond/internal/alerts"
	"upsmond/internal/api"
	"upsmond/internal/logbuf"
	"upsmond/internal/mqttwatch"
	"upsmond/internal/store"
	"upsmond/internal/vm"
	"upsmond/web"
)

// version is injected at build time: -ldflags "-X main.version=X.Y.Z"
var version = "dev"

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
	if srv.AdminPass == "" {
		log.Printf("WARNING: UPSMOND_ADMIN_PASS is empty; admin API and join token are unauthenticated")
	}
	srv.LogDump = logRing.Dump
	srv.Version = version

	// Alerting: every timeline event fans out to configured channels.
	notifier := alerts.New(dataDir)
	srv.Alerts = notifier
	st.EventHook = func(e store.Event) {
		notifier.Notify(e.Device, e.Kind, e.Detail)
		srv.Stream.Publish(map[string]any{
			"type": "event", "device": e.Device, "kind": e.Kind,
			"detail": e.Detail, "ts": e.TS,
		})
	}

	// Offline watcher: MQTT-independent up/down detection from check-in liveness.
	go func() {
		online := map[string]bool{}
		for range time.Tick(time.Minute) {
			for _, d := range st.ListDevices() {
				up := time.Since(d.LastSeen) < 3*time.Minute
				was, seen := online[d.ID]
				if seen && was && !up {
					st.AddEvent(d.ID, "device_offline", "no check-in for 3 minutes")
				} else if seen && !was && up {
					st.AddEvent(d.ID, "device_online", "")
				}
				online[d.ID] = up
			}
		}
	}()

	httpSrv := &http.Server{
		Addr:    addr,
		Handler: srv.Mux,
		// No WriteTimeout: the admin SSE stream is long-lived by design.
		ReadHeaderTimeout: 10 * time.Second,
		ReadTimeout:       2 * time.Minute, // firmware uploads over slow links
		IdleTimeout:       2 * time.Minute,
	}
	httpSrv.RegisterOnShutdown(srv.Stream.Close)
	stop := make(chan os.Signal, 1)
	signal.Notify(stop, syscall.SIGINT, syscall.SIGTERM)
	defer signal.Stop(stop)
	shutdownDone := make(chan struct{})
	go func() {
		defer close(shutdownDone)
		<-stop
		log.Printf("shutting down")
		ctx, cancel := context.WithTimeout(context.Background(), 8*time.Second)
		defer cancel()
		// In-flight check-ins and uploads finish; unacknowledged uploads are
		// retried by devices, so nothing is lost if the deadline passes.
		if err := httpSrv.Shutdown(ctx); err != nil {
			log.Printf("graceful shutdown: %v", err)
		}
		notifier.Close()
	}()

	log.Printf("UPS Lantern %s listening on %s (data=%s, vm=%s)", version, addr, dataDir, vmURL)
	if err := httpSrv.ListenAndServe(); !errors.Is(err, http.ErrServerClosed) {
		log.Fatal(err)
	}
	<-shutdownDone
}
