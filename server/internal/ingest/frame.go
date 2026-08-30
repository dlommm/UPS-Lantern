// Package ingest decodes the device upload wire protocol (docs/protocol.md).
package ingest

import (
	"encoding/binary"
	"errors"
	"math"
	"time"
)

const (
	FrameMagic   = 0x4D535055 // "UPSM" little-endian
	FrameVersion = 1
	headerSize   = 16
	recordSize   = 16
)

// Field IDs — must match ups_field_t in firmware ups_core.h (append-only).
var FieldNames = []string{
	"input_voltage", "output_voltage", "input_frequency", "output_frequency",
	"load_percent", "output_watts", "nominal_power_watts", "battery_percent",
	"runtime_seconds", "battery_voltage", "temperature_c",
	"ac_present", "charging", "discharging", "low_battery", "overload",
	"battery_needs_replacement", "shutdown_imminent", "energy_wh",
}

type Record struct {
	Field string
	Value float64
	TS    time.Time
}

// Decode parses a binary frame. Records with device-relative timestamps (no
// SNTP sync yet) are aligned so the newest record lands at `now`.
func Decode(body []byte, now time.Time) ([]Record, error) {
	if len(body) < headerSize {
		return nil, errors.New("frame too short")
	}
	if binary.LittleEndian.Uint32(body[0:4]) != FrameMagic {
		return nil, errors.New("bad magic")
	}
	if body[4] != FrameVersion {
		return nil, errors.New("unsupported frame version")
	}
	flags := body[5]
	count := int(binary.LittleEndian.Uint16(body[6:8]))
	epochOffsetUS := int64(binary.LittleEndian.Uint64(body[8:16]))

	if len(body) < headerSize+count*recordSize {
		return nil, errors.New("truncated frame")
	}

	type raw struct {
		tsUS  int64
		value float64
		field int
	}
	raws := make([]raw, 0, count)
	var newest int64
	for i := 0; i < count; i++ {
		off := headerSize + i*recordSize
		tsUS := int64(binary.LittleEndian.Uint64(body[off : off+8]))
		bits := binary.LittleEndian.Uint32(body[off+8 : off+12])
		field := int(body[off+12])
		if field >= len(FieldNames) {
			continue // newer firmware than server: skip unknown fields
		}
		v := float64(math.Float32frombits(bits))
		if math.IsNaN(v) || math.IsInf(v, 0) {
			continue
		}
		raws = append(raws, raw{tsUS, v, field})
		if tsUS > newest {
			newest = tsUS
		}
	}

	// Timestamp mapping: synced devices send a wall-clock offset; unsynced
	// frames are anchored to arrival time.
	synced := flags&1 != 0
	align := int64(0)
	if !synced {
		align = now.UnixMicro() - newest
	}

	out := make([]Record, 0, len(raws))
	for _, r := range raws {
		var us int64
		if synced {
			us = r.tsUS + epochOffsetUS
		} else {
			us = r.tsUS + align
		}
		out = append(out, Record{
			Field: FieldNames[r.field],
			Value: r.value,
			TS:    time.UnixMicro(us).UTC(),
		})
	}
	return out, nil
}
