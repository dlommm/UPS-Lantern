package api

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"io"
	"math"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"testing/fstest"

	"upsmond/internal/ingest"
	"upsmond/internal/store"
	"upsmond/internal/vm"
)

func testServer(t *testing.T) (*Server, *store.Store, *[]string) {
	t.Helper()
	var imports []string
	fakeVM := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		b, _ := io.ReadAll(r.Body)
		imports = append(imports, string(b))
		w.WriteHeader(http.StatusNoContent)
	}))
	t.Cleanup(fakeVM.Close)

	st, err := store.Open(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	webFS := fstest.MapFS{"index.html": &fstest.MapFile{Data: []byte("ok")}}
	srv := New(st, vm.New(fakeVM.URL), nil, t.TempDir(), "", webFS)
	return srv, st, &imports
}

func makeFrame(count int) []byte {
	body := make([]byte, 16+count*16)
	binary.LittleEndian.PutUint32(body[0:], ingest.FrameMagic)
	body[4] = ingest.FrameVersion
	body[5] = 1
	binary.LittleEndian.PutUint16(body[6:], uint16(count))
	for i := 0; i < count; i++ {
		off := 16 + i*16
		binary.LittleEndian.PutUint64(body[off:], uint64(1_000_000*(i+1)))
		binary.LittleEndian.PutUint32(body[off+8:], math.Float32bits(100+float32(i)))
		body[off+12] = 5 // output_watts
	}
	return body
}

func TestIngestRequiresToken(t *testing.T) {
	srv, _, _ := testServer(t)
	req := httptest.NewRequest("POST", "/api/v1/ingest", bytes.NewReader(makeFrame(1)))
	req.Header.Set("X-Device-Id", "d1")
	w := httptest.NewRecorder()
	srv.Mux.ServeHTTP(w, req)
	if w.Code != http.StatusUnauthorized {
		t.Fatalf("no token: got %d", w.Code)
	}
}

func TestIngestAcksAndWritesVM(t *testing.T) {
	srv, st, imports := testServer(t)
	req := httptest.NewRequest("POST", "/api/v1/ingest", bytes.NewReader(makeFrame(3)))
	req.Header.Set("X-Device-Id", "d1")
	req.Header.Set("Authorization", "Bearer "+st.JoinToken())
	w := httptest.NewRecorder()
	srv.Mux.ServeHTTP(w, req)
	if w.Code != http.StatusOK {
		t.Fatalf("ingest: got %d: %s", w.Code, w.Body)
	}
	var resp map[string]int
	json.NewDecoder(w.Body).Decode(&resp)
	if resp["acked"] != 3 {
		t.Errorf("acked = %d, want 3", resp["acked"])
	}
	if len(*imports) != 1 || !strings.Contains((*imports)[0], "ups_output_watts") {
		t.Errorf("vm import missing: %v", *imports)
	}
}

func TestCheckinRegistersAndPushesConfig(t *testing.T) {
	srv, st, _ := testServer(t)

	checkin := func(rev uint32) map[string]any {
		body, _ := json.Marshal(map[string]any{
			"device": "d1", "name": "Test", "fw": "0.1.0", "ip": "10.0.0.5",
			"config_rev": rev,
		})
		req := httptest.NewRequest("POST", "/api/v1/checkin", bytes.NewReader(body))
		req.Header.Set("Authorization", "Bearer "+st.JoinToken())
		w := httptest.NewRecorder()
		srv.Mux.ServeHTTP(w, req)
		if w.Code != http.StatusOK {
			t.Fatalf("checkin: got %d: %s", w.Code, w.Body)
		}
		var resp map[string]any
		json.NewDecoder(w.Body).Decode(&resp)
		return resp
	}

	resp := checkin(0)
	if _, ok := resp["config"]; ok {
		t.Error("config pushed with nothing configured")
	}
	if _, ok := st.Device("d1"); !ok {
		t.Fatal("device not registered")
	}

	// Assign overrides → next checkin should carry them.
	if err := st.UpdateDeviceConfig("d1", nil, nil, nil,
		map[string]any{"upload_mode": 1}); err != nil {
		t.Fatal(err)
	}
	resp = checkin(0)
	cfg, ok := resp["config"].(map[string]any)
	if !ok || cfg["upload_mode"] != float64(1) {
		t.Fatalf("config not pushed: %v", resp)
	}
	rev := uint32(resp["config_rev"].(float64))

	// Device now reports the applied rev → no more config in response.
	resp = checkin(rev)
	if _, ok := resp["config"]; ok {
		t.Error("config re-pushed after device applied it")
	}
}

func TestCheckinRotatesSharedCredentialToDeviceCredential(t *testing.T) {
	srv, st, _ := testServer(t)
	post := func(token string) *httptest.ResponseRecorder {
		body, _ := json.Marshal(map[string]any{"device": "ups-a", "name": "Rack", "fw": "1.0.0", "reset_reason": 3})
		req := httptest.NewRequest("POST", "/api/v1/checkin", bytes.NewReader(body))
		req.Header.Set("Authorization", "Bearer "+token)
		w := httptest.NewRecorder()
		srv.Mux.ServeHTTP(w, req)
		return w
	}
	first := post(st.JoinToken())
	if first.Code != http.StatusOK {
		t.Fatalf("first checkin: %d %s", first.Code, first.Body)
	}
	var initial map[string]any
	if err := json.Unmarshal(first.Body.Bytes(), &initial); err != nil {
		t.Fatal(err)
	}
	enrollment, ok := initial["enrollment"].(map[string]any)
	if !ok {
		t.Fatalf("missing enrollment token: %v", initial)
	}
	token, ok := enrollment["device_token"].(string)
	if !ok || token == "" {
		t.Fatalf("bad device token: %v", enrollment)
	}
	if got := post(token); got.Code != http.StatusOK {
		t.Fatalf("confirm token: %d %s", got.Code, got.Body)
	}
	if got := post(st.JoinToken()); got.Code != http.StatusUnauthorized {
		t.Fatalf("shared token still authorized after confirmation: %d", got.Code)
	}
	if !st.Authenticate("ups-a", token) || st.Authenticate("other-id", token) {
		t.Fatal("device credential not bound to identity")
	}
}

func TestCommandsAreAcknowledgedThroughCheckin(t *testing.T) {
	srv, st, _ := testServer(t)
	checkin := func(result []store.CommandResult) map[string]any {
		body, _ := json.Marshal(map[string]any{"device": "ups-cmd", "fw": "1.0.0", "command_results": result})
		req := httptest.NewRequest("POST", "/api/v1/checkin", bytes.NewReader(body))
		req.Header.Set("Authorization", "Bearer "+st.JoinToken())
		w := httptest.NewRecorder()
		srv.Mux.ServeHTTP(w, req)
		if w.Code != http.StatusOK {
			t.Fatalf("checkin: %d %s", w.Code, w.Body)
		}
		var out map[string]any
		if err := json.Unmarshal(w.Body.Bytes(), &out); err != nil {
			t.Fatal(err)
		}
		return out
	}
	checkin(nil)
	command, err := st.QueueCommand("ups-cmd", "self_test", map[string]any{"deep": false})
	if err != nil {
		t.Fatal(err)
	}
	response := checkin(nil)
	commands, ok := response["commands"].([]any)
	if !ok || len(commands) != 1 || commands[0].(map[string]any)["id"] != command.ID {
		t.Fatalf("command not delivered: %v", response)
	}
	response = checkin([]store.CommandResult{{ID: command.ID, Status: "succeeded"}})
	acks, ok := response["command_acks"].([]any)
	if !ok || len(acks) != 1 || acks[0] != command.ID {
		t.Fatalf("result not acknowledged: %v", response)
	}
}

func TestSupportBundleRedactsSecretsAndConfigPreviewIncludesPins(t *testing.T) {
	srv, st, _ := testServer(t)
	st.Checkin("ups-a", "Rack", "1.0.0", "10.0.0.2", store.Health{}, store.UPSInfo{})
	if err := st.UpdateDeviceConfig("ups-a", nil, nil, nil, map[string]any{"mqtt_pass": "private-value"}); err != nil {
		t.Fatal(err)
	}
	previewBody := []byte(`{"name":"Rack West","target_fw":"2.0.0","overrides":{"mqtt_pass":"new-private"}}`)
	req := httptest.NewRequest("POST", "/api/v1/admin/devices/ups-a/config/preview", bytes.NewReader(previewBody))
	w := httptest.NewRecorder()
	srv.Mux.ServeHTTP(w, req)
	if w.Code != http.StatusOK {
		t.Fatalf("preview: %d %s", w.Code, w.Body)
	}
	if strings.Contains(w.Body.String(), "new-private") {
		t.Fatal("preview leaked a secret value")
	}
	var preview map[string]any
	if err := json.Unmarshal(w.Body.Bytes(), &preview); err != nil {
		t.Fatal(err)
	}
	rows := preview["changes"].([]any)
	keys := map[string]bool{}
	for _, v := range rows {
		keys[v.(map[string]any)["key"].(string)] = true
	}
	if !keys["name"] || !keys["firmware target"] || !keys["mqtt_pass"] {
		t.Fatalf("preview omitted metadata/secret change: %v", keys)
	}
	if err := st.UpdateDeviceConfig("ups-a", nil, nil, nil, map[string]any{"mqtt_pass": "private-value"}); err != nil {
		t.Fatal(err)
	}
	req = httptest.NewRequest("GET", "/api/v1/admin/devices/ups-a/support", nil)
	w = httptest.NewRecorder()
	srv.Mux.ServeHTTP(w, req)
	if w.Code != http.StatusOK {
		t.Fatalf("support: %d %s", w.Code, w.Body)
	}
	if strings.Contains(w.Body.String(), "private-value") {
		t.Fatal("support bundle leaked a secret")
	}
}

func TestCheckinSnapshotPopulatesCurrentValues(t *testing.T) {
	srv, st, _ := testServer(t)
	body := []byte(`{"device":"ups-snapshot","fw":"0.3.0","state":{"ac_present":1,"output_watts":187}}`)
	req := httptest.NewRequest("POST", "/api/v1/checkin", bytes.NewReader(body))
	req.Header.Set("Authorization", "Bearer "+st.JoinToken())
	w := httptest.NewRecorder()
	srv.Mux.ServeHTTP(w, req)
	if w.Code != http.StatusOK {
		t.Fatalf("checkin: %d %s", w.Code, w.Body)
	}
	req = httptest.NewRequest("GET", "/api/v1/admin/devices", nil)
	w = httptest.NewRecorder()
	srv.Mux.ServeHTTP(w, req)
	var devices []struct {
		ID   string             `json:"id"`
		Live map[string]float64 `json:"live"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &devices); err != nil {
		t.Fatal(err)
	}
	if len(devices) != 1 || devices[0].ID != "ups-snapshot" || devices[0].Live["output_watts"] != 187 {
		t.Fatalf("snapshot missing from device response: %+v", devices)
	}
}

func TestStatusReportsAdminAuthentication(t *testing.T) {
	srv, _, _ := testServer(t)
	req := httptest.NewRequest("GET", "/api/v1/admin/status", nil)
	w := httptest.NewRecorder()
	srv.Mux.ServeHTTP(w, req)
	var status map[string]any
	if err := json.Unmarshal(w.Body.Bytes(), &status); err != nil {
		t.Fatal(err)
	}
	if status["admin_auth"] != false {
		t.Fatalf("unexpected admin auth status: %v", status)
	}
}
