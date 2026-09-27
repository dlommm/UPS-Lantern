package api

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"upsmond/internal/store"
)

// fakeAppImage builds the leading bytes of an ESP-IDF app image carrying
// the given embedded version.
func fakeAppImage(version string) []byte {
	img := make([]byte, 256)
	img[0] = espImageMagic
	binary.LittleEndian.PutUint32(img[appDescOffset:], appDescMagic)
	copy(img[appVersionOffset:], version)
	return img
}

func upload(srv *Server, version, file string, body []byte) *httptest.ResponseRecorder {
	req := httptest.NewRequest("POST", "/api/v1/admin/firmware?version="+version+"&file="+file, bytes.NewReader(body))
	w := httptest.NewRecorder()
	srv.Mux.ServeHTTP(w, req)
	return w
}

func TestFirmwareUploadRejectsMislabeledImages(t *testing.T) {
	srv, _, _ := testServer(t)
	if w := upload(srv, "0.4.0", "ups_monitor.bin", fakeAppImage("0.3.1")); w.Code != http.StatusBadRequest ||
		!strings.Contains(w.Body.String(), "0.3.1") {
		t.Fatalf("mislabeled image: %d %s", w.Code, w.Body)
	}
	if w := upload(srv, "0.4.0", "ups_monitor.bin", []byte("not firmware")); w.Code != http.StatusBadRequest {
		t.Fatalf("garbage accepted: %d", w.Code)
	}
	if srv.firmwareExists("0.4.0") {
		t.Fatal("rejected upload left a file behind")
	}
	if w := upload(srv, "0.4.0", "ups_monitor.bin", fakeAppImage("0.4.0")); w.Code != http.StatusOK {
		t.Fatalf("valid image: %d %s", w.Code, w.Body)
	}
	if !srv.firmwareExists("0.4.0") {
		t.Fatal("valid image not published")
	}
	entries, _ := os.ReadDir(filepath.Join(srv.firmwareDir(), "0.4.0"))
	if len(entries) != 1 {
		t.Fatalf("temporary files left behind: %v", entries)
	}
}

func TestCompareVersionsIsNumeric(t *testing.T) {
	cases := []struct {
		a, b string
		want int
	}{
		{"0.10.0", "0.9.9", 1},
		{"0.3.1", "0.3.1", 0},
		{"1.0.0-rc1", "1.0.0", -1},
		{"0.2", "0.2.1", -1},
	}
	for _, c := range cases {
		if got := compareVersions(c.a, c.b); got != c.want {
			t.Errorf("compareVersions(%q,%q) = %d, want %d", c.a, c.b, got, c.want)
		}
	}
}

func TestFlasherAvoidsUnprovenCanary(t *testing.T) {
	srv, st, _ := testServer(t)
	for _, v := range []string{"0.9.0", "0.10.0"} {
		if w := upload(srv, v, "ups_monitor.bin", fakeAppImage(v)); w.Code != http.StatusOK {
			t.Fatalf("upload %s: %d", v, w.Code)
		}
	}
	if got := srv.flashVersion([]string{"0.9.0", "0.10.0"}); got != "0.10.0" {
		t.Fatalf("newest version = %s, want numeric newest 0.10.0", got)
	}
	st.Checkin("canary", "", "0.9.0", "", store.Health{}, store.UPSInfo{})
	if err := st.StartRollout("0.10.0", []string{"canary"}); err != nil {
		t.Fatal(err)
	}
	if got := srv.flashVersion([]string{"0.9.0", "0.10.0"}); got != "0.9.0" {
		t.Fatalf("flasher offered canary build %s during canary phase", got)
	}
}

func TestDeviceConfigValidation(t *testing.T) {
	srv, st, _ := testServer(t)
	st.Checkin("ups-a", "", "0.3.1", "", store.Health{}, store.UPSInfo{})
	post := func(path, body string) *httptest.ResponseRecorder {
		req := httptest.NewRequest("POST", path, strings.NewReader(body))
		w := httptest.NewRecorder()
		srv.Mux.ServeHTTP(w, req)
		return w
	}
	bad := []string{
		`{"overrides":{"mqtt_uri":"dlomm-office-ups"}}`, // autofilled hostname
		`{"overrides":{"hostname":"renamed"}}`,
		`{"overrides":{"server_token":"x"}}`,
		`{"overrides":{"hid_poll_ms":5}}`,
		`{"overrides":{"upload_mode":1.5}}`,
		`{"overrides":{"nut_enabled":"yes"}}`,
		`{"overrides":{"not_a_setting":1}}`,
		`{"overrides":{"wifi_tx_dbm":4}}`,
	}
	for _, b := range bad {
		if w := post("/api/v1/admin/devices/ups-a/config", b); w.Code != http.StatusBadRequest {
			t.Errorf("accepted %s: %d", b, w.Code)
		}
	}
	if w := post("/api/v1/admin/profiles", `{"name":"p","settings":{"server_url":"ftp://x"}}`); w.Code != http.StatusBadRequest {
		t.Errorf("profile with bad server_url accepted: %d", w.Code)
	}
	good := `{"overrides":{"mqtt_uri":"mqtt://10.0.0.2:1883","upload_mode":2,"nut_enabled":true,"wifi_tx_dbm":0}}`
	if w := post("/api/v1/admin/devices/ups-a/config", good); w.Code != http.StatusOK {
		t.Fatalf("valid overrides rejected: %d %s", w.Code, w.Body)
	}
	w := post("/api/v1/admin/devices/ups-a/config/preview", `{"overrides":{"upload_mode":1}}`)
	var preview map[string]any
	json.Unmarshal(w.Body.Bytes(), &preview)
	if preview["reboot_required"] != false {
		t.Fatalf("live-applied setting reported as needing a reboot: %v", preview)
	}
}

func TestDeviceIDsAreRestrictedToHostnames(t *testing.T) {
	srv, st, _ := testServer(t)
	body, _ := json.Marshal(map[string]any{"device": `x');alert(1)//`})
	req := httptest.NewRequest("POST", "/api/v1/checkin", bytes.NewReader(body))
	req.Header.Set("Authorization", "Bearer "+st.JoinToken())
	w := httptest.NewRecorder()
	srv.Mux.ServeHTTP(w, req)
	if w.Code != http.StatusBadRequest {
		t.Fatalf("hostile device id: got %d", w.Code)
	}
	if len(st.ListDevices()) != 0 {
		t.Fatal("hostile device id was registered")
	}
}

func TestOTAOfferRespectsRollbackAndProxyScheme(t *testing.T) {
	srv, st, _ := testServer(t)
	if w := upload(srv, "0.5.0", "ups_monitor.bin", fakeAppImage("0.5.0")); w.Code != http.StatusOK {
		t.Fatal(w.Body)
	}
	st.Checkin("d1", "", "0.4.0", "", store.Health{}, store.UPSInfo{})
	if err := st.SetDeviceTarget("d1", "0.5.0"); err != nil {
		t.Fatal(err)
	}
	checkin := func(rejected string) map[string]any {
		body, _ := json.Marshal(map[string]any{"device": "d1", "fw": "0.4.0", "ota_rejected": rejected})
		req := httptest.NewRequest("POST", "/api/v1/checkin", bytes.NewReader(body))
		req.Header.Set("Authorization", "Bearer "+st.JoinToken())
		req.Header.Set("X-Forwarded-Proto", "https")
		req.Host = "ups.example.com"
		w := httptest.NewRecorder()
		srv.Mux.ServeHTTP(w, req)
		var resp map[string]any
		json.Unmarshal(w.Body.Bytes(), &resp)
		return resp
	}
	ota, _ := checkin("")["ota"].(map[string]any)
	if ota["url"] != "https://ups.example.com/firmware/0.5.0/ups_monitor.bin" {
		t.Fatalf("ota offer = %v", ota)
	}
	if _, offered := checkin("0.5.0")["ota"]; offered {
		t.Fatal("rolled-back version offered again")
	}
}

func TestCanaryRollbackHaltsRollout(t *testing.T) {
	_, st, _ := testServer(t)
	st.Checkin("c1", "", "0.4.0", "", store.Health{}, store.UPSInfo{})
	if err := st.StartRollout("0.5.0", []string{"c1"}); err != nil {
		t.Fatal(err)
	}
	st.Checkin("c1", "", "0.4.0", "", store.Health{OTAState: "valid", OTARejected: "0.5.0"}, store.UPSInfo{})
	if ro := st.RolloutStatus(); ro.Phase != "halted" {
		t.Fatalf("rollout phase = %s after canary rollback", ro.Phase)
	}
}
