#include "hid_rd_parse.h"

#include <string.h>

#define MAX_LOCAL_USAGES 32
#define MAX_COLLECTION_DEPTH 8
#define MAX_REPORT_IDS 64 // CyberPower descriptors use 37+ report IDs

// Running bit position per (report_id, rtype) while walking the descriptor.
typedef struct {
    uint8_t report_id;
    uint16_t bits[4]; // indexed by hid_rtype_t (1..3); [0] unused
    bool used;
} report_pos_t;

typedef struct {
    uint16_t usage_page;
    int32_t log_min, log_max;
    uint8_t report_size;
    uint8_t report_count;
    int8_t unit_exp;
    uint32_t unit;
} hid_globals_t;

// HID SI units carry an implicit base exponent (Power Device class usage):
// volts are defined as 1e-7 V, amps 1e-2 A, watts 1e-7 W. The declared
// Unit Exponent is relative to that base — without this offset CyberPower
// voltages parse as billions.
static int8_t unit_base_exp(uint32_t unit)
{
    switch (unit) {
    case 0x00F0D121: return -7; // volt
    case 0x00100001: return -2; // ampere
    case 0x0000D121: return -7; // watt
    default: return 0;          // Hz, seconds, Kelvin, %, unitless
    }
}

static int8_t nibble_exp(uint32_t raw)
{
    int8_t e = (int8_t)(raw & 0x0F);
    return e > 7 ? (int8_t)(e - 16) : e;
}

static int32_t item_signed(const uint8_t *d, int size)
{
    switch (size) {
    case 1: return (int8_t)d[0];
    case 2: return (int16_t)(d[0] | (d[1] << 8));
    case 4: return (int32_t)(d[0] | (d[1] << 8) | (d[2] << 16) | ((uint32_t)d[3] << 24));
    default: return 0;
    }
}

static uint32_t item_unsigned(const uint8_t *d, int size)
{
    switch (size) {
    case 1: return d[0];
    case 2: return d[0] | (d[1] << 8);
    case 4: return d[0] | (d[1] << 8) | (d[2] << 16) | ((uint32_t)d[3] << 24);
    default: return 0;
    }
}

static report_pos_t *get_pos(report_pos_t *tab, size_t cap, uint8_t report_id)
{
    for (size_t i = 0; i < cap; i++) {
        if (tab[i].used && tab[i].report_id == report_id) return &tab[i];
    }
    for (size_t i = 0; i < cap; i++) {
        if (!tab[i].used) {
            tab[i].used = true;
            tab[i].report_id = report_id;
            memset(tab[i].bits, 0, sizeof(tab[i].bits));
            return &tab[i];
        }
    }
    return NULL;
}

// Is this collection usage one of the Power Device context collections?
static bool is_pdc_context(uint16_t page, uint16_t usage)
{
    if (page != 0x84 && page != 0x85) return false;
    switch (usage) {
    case 0x04: // UPS
    case 0x10: // BatterySystem
    case 0x12: // Battery
    case 0x1A: // Input
    case 0x1C: // Output
    case 0x1E: // Flow
    case 0x24: // PowerSummary
        return true;
    default:
        return false;
    }
}

int hid_rd_parse(const uint8_t *desc, size_t len, hid_rd_t *out)
{
    memset(out, 0, sizeof(*out));

    hid_globals_t g = {0};
    hid_globals_t g_stack[4];
    int g_sp = 0;

    uint32_t local_usages[MAX_LOCAL_USAGES];
    size_t n_local = 0;
    uint32_t usage_min = 0, usage_max = 0;
    bool have_usage_range = false;

    uint16_t coll_ctx[MAX_COLLECTION_DEPTH]; // PDC context usage per depth (0 = none)
    int coll_depth = 0;

    uint8_t report_id = 0;
    report_pos_t pos_tab[MAX_REPORT_IDS] = {0};

    size_t i = 0;
    while (i < len) {
        uint8_t prefix = desc[i++];
        if (prefix == 0xFE) { // long item: skip
            if (i + 1 >= len) return -1;
            uint8_t data_len = desc[i];
            i += 2 + data_len;
            continue;
        }
        int size = prefix & 0x03;
        if (size == 3) size = 4;
        uint8_t type = (prefix >> 2) & 0x03; // 0 main, 1 global, 2 local
        uint8_t tag = (prefix >> 4) & 0x0F;
        if (i + size > len) return -1;
        const uint8_t *data = &desc[i];
        i += size;

        if (type == 1) { // global
            switch (tag) {
            case 0x0: g.usage_page = (uint16_t)item_unsigned(data, size); break;
            case 0x1: g.log_min = item_signed(data, size); break;
            case 0x2: g.log_max = item_signed(data, size); break;
            case 0x5: g.unit_exp = nibble_exp(item_unsigned(data, size)); break;
            case 0x6: g.unit = item_unsigned(data, size); break;
            case 0x7: g.report_size = (uint8_t)item_unsigned(data, size); break;
            case 0x8:
                report_id = (uint8_t)item_unsigned(data, size);
                out->uses_report_ids = true;
                break;
            case 0x9: g.report_count = (uint8_t)item_unsigned(data, size); break;
            case 0xA: if (g_sp < 4) g_stack[g_sp++] = g; break; // push
            case 0xB: if (g_sp > 0) g = g_stack[--g_sp]; break; // pop
            default: break;
            }
        } else if (type == 2) { // local
            switch (tag) {
            case 0x0: { // usage
                uint32_t u = item_unsigned(data, size);
                // 4-byte usages carry an explicit page in the high word.
                if (size == 4) u &= 0xFFFFFFFF; else u |= ((uint32_t)g.usage_page << 16);
                if (n_local < MAX_LOCAL_USAGES) local_usages[n_local++] = u;
                break;
            }
            case 0x1: // usage minimum
                usage_min = item_unsigned(data, size);
                if (size != 4) usage_min |= ((uint32_t)g.usage_page << 16);
                have_usage_range = true;
                break;
            case 0x2: // usage maximum
                usage_max = item_unsigned(data, size);
                if (size != 4) usage_max |= ((uint32_t)g.usage_page << 16);
                break;
            default: break;
            }
        } else if (type == 0) { // main
            switch (tag) {
            case 0x8:   // Input
            case 0xB: { // Feature
                hid_rtype_t rt = (tag == 0x8) ? HID_RTYPE_INPUT : HID_RTYPE_FEATURE;
                (void)item_unsigned(data, size);
                // NOTE: the Constant flag is deliberately ignored — CyberPower
                // marks real data fields Constant. Padding is filtered by
                // having no usage instead (matches NUT's behavior).

                report_pos_t *pos = get_pos(pos_tab, MAX_REPORT_IDS, report_id);
                if (!pos) break; // out of table slots: skip, don't abort

                uint16_t ctx = 0;
                for (int d = coll_depth - 1; d >= 0; d--) {
                    if (coll_ctx[d]) { ctx = coll_ctx[d]; break; }
                }

                for (int n = 0; n < g.report_count; n++) {
                    uint32_t u = 0;
                    if (n < (int)n_local) u = local_usages[n];
                    else if (have_usage_range && usage_min + n <= usage_max)
                        u = usage_min + n;
                    else if (n_local > 0) u = local_usages[n_local - 1];

                    if (u != 0 && out->nfields < HID_MAX_FIELDS) {
                        hid_field_t *f = &out->fields[out->nfields++];
                        f->usage_page = (uint16_t)(u >> 16);
                        f->usage = (uint16_t)(u & 0xFFFF);
                        f->parent_usage = ctx;
                        f->report_id = report_id;
                        f->rtype = rt;
                        f->bit_offset = pos->bits[rt];
                        f->bit_size = g.report_size;
                        f->log_min = g.log_min;
                        f->log_max = g.log_max;
                        f->unit_exp = g.unit_exp + unit_base_exp(g.unit);
                    }
                    pos->bits[rt] += g.report_size;
                }
                break;
            }
            case 0x9: { // Output report: advance position only
                report_pos_t *pos = get_pos(pos_tab, MAX_REPORT_IDS, report_id);
                if (pos) pos->bits[HID_RTYPE_OUTPUT] += g.report_size * g.report_count;
                break;
            }
            case 0xA: // Collection: named by the local usage preceding it
                if (coll_depth < MAX_COLLECTION_DEPTH) {
                    uint32_t cu = n_local > 0 ? local_usages[0] : 0;
                    uint16_t cpage = (uint16_t)(cu >> 16);
                    uint16_t cusage = (uint16_t)(cu & 0xFFFF);
                    coll_ctx[coll_depth] =
                        is_pdc_context(cpage, cusage) ? cusage : 0;
                    coll_depth++;
                }
                break;
            case 0xC: // End collection
                if (coll_depth > 0) coll_depth--;
                break;
            default: break;
            }
            // Main items reset locals.
            n_local = 0;
            have_usage_range = false;
            usage_min = usage_max = 0;
        }
    }
    return (int)out->nfields;
}

bool hid_field_extract(const hid_field_t *f, const uint8_t *payload, size_t len,
                       int32_t *out)
{
    if (f->bit_size == 0 || f->bit_size > 32) return false;
    size_t end_bit = (size_t)f->bit_offset + f->bit_size;
    if (end_bit > len * 8) return false;

    uint32_t v = 0;
    for (uint8_t b = 0; b < f->bit_size; b++) {
        size_t bit = f->bit_offset + b;
        if (payload[bit / 8] & (1u << (bit % 8))) v |= (1u << b);
    }
    if (f->log_min < 0 && (v & (1u << (f->bit_size - 1))) && f->bit_size < 32) {
        v |= ~((1u << f->bit_size) - 1); // sign extend
    }
    *out = (int32_t)v;
    return true;
}

size_t hid_rd_report_size(const hid_rd_t *rd, uint8_t report_id, hid_rtype_t rtype)
{
    size_t max_end = 0;
    for (size_t i = 0; i < rd->nfields; i++) {
        const hid_field_t *f = &rd->fields[i];
        if (f->report_id == report_id && f->rtype == rtype) {
            size_t end = f->bit_offset + f->bit_size;
            if (end > max_end) max_end = end;
        }
    }
    return (max_end + 7) / 8;
}
