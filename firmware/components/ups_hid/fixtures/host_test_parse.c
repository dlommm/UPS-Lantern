// Host-side test: run the firmware's HID parser against the real CP1500
// descriptor captured from the device.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hid_rd_parse.h"

static const char *ctx_name(uint16_t c) {
    switch (c) {
    case 0x1A: return "Input"; case 0x1C: return "Output";
    case 0x12: return "Battery"; case 0x10: return "BattSys";
    case 0x24: return "Summary"; case 0x04: return "UPS";
    default: return "?";
    }
}

int main(int argc, char **argv) {
    FILE *f = fopen(argv[1], "r");
    char hex[4096];
    fscanf(f, "%s", hex);
    fclose(f);
    size_t n = strlen(hex) / 2;
    uint8_t *desc = malloc(n);
    for (size_t i = 0; i < n; i++) sscanf(hex + i * 2, "%2hhx", &desc[i]);

    hid_rd_t rd;
    int r = hid_rd_parse(desc, n, &rd);
    printf("parse result: %d fields (uses_report_ids=%d)\n", r, rd.uses_report_ids);

    // Print only usages our mapper cares about
    for (size_t i = 0; i < rd.nfields; i++) {
        hid_field_t *fl = &rd.fields[i];
        int interesting = 0;
        if (fl->usage_page == 0x84) {
            switch (fl->usage) { case 0x30: case 0x32: case 0x34: case 0x35:
                case 0x36: case 0x44: case 0x65: case 0x69: interesting = 1; }
        } else if (fl->usage_page == 0x85) {
            switch (fl->usage) { case 0x42: case 0x44: case 0x45: case 0x4B:
                case 0x66: case 0x68: case 0xD0: interesting = 1; }
        }
        if (!interesting) continue;
        printf("  rid=0x%02x %s page=%02x usage=%02x ctx=%-7s off=%3u bits=%2u exp=%+d logmax=%d\n",
               fl->report_id, fl->rtype == HID_RTYPE_INPUT ? "IN " : "FEA",
               fl->usage_page, fl->usage, ctx_name(fl->parent_usage),
               fl->bit_offset, fl->bit_size, fl->unit_exp, fl->log_max);
    }
    return 0;
}
