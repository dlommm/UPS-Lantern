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
