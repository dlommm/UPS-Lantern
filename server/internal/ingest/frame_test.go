package ingest

import (
	"encoding/binary"
	"math"
	"testing"
	"time"
)

func buildFrame(t *testing.T, synced bool, epochOffsetUS int64, recs [][3]any) []byte {
	t.Helper()
	body := make([]byte, 16+len(recs)*16)
	binary.LittleEndian.PutUint32(body[0:], FrameMagic)
	body[4] = FrameVersion
	if synced {
		body[5] = 1
	}
	binary.LittleEndian.PutUint16(body[6:], uint16(len(recs)))
	binary.LittleEndian.PutUint64(body[8:], uint64(epochOffsetUS))
	for i, r := range recs {
		off := 16 + i*16
		binary.LittleEndian.PutUint64(body[off:], uint64(r[0].(int64)))
		binary.LittleEndian.PutUint32(body[off+8:],
			math.Float32bits(float32(r[1].(float64))))
		body[off+12] = byte(r[2].(int))
	}
	return body
}

func TestDecodeSynced(t *testing.T) {
	now := time.Now()
	// Device boot-relative ts 5_000_000 µs; offset maps it to a known epoch.
	wantEpoch := time.Date(2026, 8, 30, 12, 0, 0, 0, time.UTC)
	offset := wantEpoch.UnixMicro() - 5_000_000

	body := buildFrame(t, true, offset, [][3]any{
		{int64(5_000_000), 101.0, 5}, // output_watts
		{int64(5_100_000), 1.0, 11},  // ac_present
	})
	recs, err := Decode(body, now)
	if err != nil {
		t.Fatal(err)
	}
	if len(recs) != 2 {
		t.Fatalf("got %d records", len(recs))
	}
	if recs[0].Field != "output_watts" || recs[0].Value != 101.0 {
		t.Errorf("rec0 = %+v", recs[0])
	}
	if !recs[0].TS.Equal(wantEpoch) {
		t.Errorf("ts = %v, want %v", recs[0].TS, wantEpoch)
	}
	if recs[1].TS.Sub(recs[0].TS) != 100*time.Millisecond {
		t.Errorf("relative spacing lost: %v", recs[1].TS.Sub(recs[0].TS))
	}
}

func TestDecodeUnsyncedAnchorsToNow(t *testing.T) {
	now := time.Date(2026, 8, 30, 15, 0, 0, 0, time.UTC)
	body := buildFrame(t, false, 0, [][3]any{
		{int64(1_000_000), 120.0, 0},
		{int64(2_000_000), 121.0, 0},
	})
	recs, err := Decode(body, now)
	if err != nil {
		t.Fatal(err)
	}
	// Newest record should land at `now`; older 1 s before.
	if !recs[1].TS.Equal(now) {
		t.Errorf("newest ts = %v, want %v", recs[1].TS, now)
	}
	if recs[1].TS.Sub(recs[0].TS) != time.Second {
		t.Errorf("spacing = %v", recs[1].TS.Sub(recs[0].TS))
	}
}

func TestDecodeRejectsGarbage(t *testing.T) {
	if _, err := Decode([]byte("hello"), time.Now()); err == nil {
		t.Error("short frame accepted")
	}
	body := buildFrame(t, true, 0, [][3]any{{int64(1), 1.0, 0}})
	body[0] = 0xFF
	if _, err := Decode(body, time.Now()); err == nil {
		t.Error("bad magic accepted")
	}
}

func TestDecodeSkipsUnknownFields(t *testing.T) {
	body := buildFrame(t, true, 0, [][3]any{
		{int64(1_000_000), 1.0, 200}, // unknown field id from future firmware
		{int64(2_000_000), 55.0, 4},  // load_percent
	})
	recs, err := Decode(body, time.Now())
	if err != nil {
		t.Fatal(err)
	}
	if len(recs) != 1 || recs[0].Field != "load_percent" {
		t.Fatalf("recs = %+v", recs)
	}
}
