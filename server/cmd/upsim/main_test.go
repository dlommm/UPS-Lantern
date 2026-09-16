package main

import (
	"testing"
	"time"

	"upsmond/internal/ingest"
)

func TestScenarioFrameDecodesToOrderedOutage(t *testing.T) {
	points, err := trace("outage")
	if err != nil {
		t.Fatal(err)
	}
	anchor := time.Date(2026, 9, 16, 12, 0, 0, 0, time.UTC)
	recs, err := ingest.Decode(frame(points, anchor), anchor)
	if err != nil {
		t.Fatal(err)
	}
	if len(recs) != len(points) {
		t.Fatalf("decoded %d records, want %d", len(recs), len(points))
	}
	var lost, restored bool
	for i, rec := range recs {
		if i > 0 && rec.TS.Before(recs[i-1].TS) {
			t.Fatalf("out-of-order frame record %d", i)
		}
		if rec.Field == "ac_present" && rec.Value == 0 {
			lost = true
		}
		if lost && rec.Field == "ac_present" && rec.Value == 1 {
			restored = true
		}
	}
	if !lost || !restored {
		t.Fatalf("scenario omitted outage transitions (lost=%t restored=%t)", lost, restored)
	}
}
