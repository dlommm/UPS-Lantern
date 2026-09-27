#pragma once

// Minimal HID report-descriptor parser, scoped to what UPS Power Device class
// reports need: report IDs, usages, logical ranges, unit exponents, and the
// enclosing Power Device collection (Input/Output/Battery/PowerSummary) that
// gives a usage like "Voltage" its context.

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HID_MAX_FIELDS 256 // APC descriptors exceed 128 usages

typedef enum {
    HID_RTYPE_INPUT = 1,
    HID_RTYPE_OUTPUT = 2,
    HID_RTYPE_FEATURE = 3,
} hid_rtype_t;

typedef struct {
    uint16_t usage_page;
    uint16_t usage;
    uint16_t parent_usage; // nearest enclosing PDC collection usage (0x1A/0x1C/0x12/0x10/0x24/0x04) or 0
    uint8_t report_id;     // 0 when the descriptor doesn't use report IDs
    uint8_t rtype;         // hid_rtype_t
    uint16_t bit_offset;   // within the report payload (after the ID byte)
    uint8_t bit_size;
    int32_t log_min;
    int32_t log_max;
    int8_t unit_exp;       // signed decimal exponent
} hid_field_t;

typedef struct {
    hid_field_t fields[HID_MAX_FIELDS];
    size_t nfields;
    bool uses_report_ids;
} hid_rd_t;

// Parse a report descriptor. Returns number of fields extracted (>=0), or -1
// on a malformed descriptor.
int hid_rd_parse(const uint8_t *desc, size_t len, hid_rd_t *out);

// Extract a field's raw value from a report payload (excluding the report ID
// byte). Sign-extends when log_min < 0. Returns false when out of bounds.
bool hid_field_extract(const hid_field_t *f, const uint8_t *payload, size_t len,
                       int32_t *out);

// Total payload size in bytes for a given (report_id, rtype), or 0 if unknown.
size_t hid_rd_report_size(const hid_rd_t *rd, uint8_t report_id, hid_rtype_t rtype);

#ifdef __cplusplus
}
#endif
