/*
 * ms2130_reg - Live XDATA / hardware register reader & writer for MS2130/MS213xS
 * Uses the HID vendor interface (IF 4) so UVC video streaming stays active.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <dirent.h>
#include <libusb.h>

#define HID_REPORT_GET 0x01
#define HID_REPORT_SET 0x09
#define CTRL_TIMEOUT   300

typedef struct {
    uint16_t vid, pid;
    uint8_t hid_if;
    bool ms213xs;
    const char *name;
} adapter_t;

static const adapter_t known_devices[] = {
    { 0x345f, 0x2130, 4, false, "MS2130" },
    { 0x345f, 0x2131, 4, false, "MS2131" },
    { 0x345f, 0x2132, 4, true,  "MS2130S" },
    { 0x345f, 0x2133, 4, true,  "MS2131S" },
};

static libusb_device_handle *devh = NULL;
static bool is_ms213xs = false;
static uint8_t ms_hid_if = 4;

static int open_ms2130(int target_idx) {
    libusb_device **list = NULL;
    ssize_t cnt = libusb_get_device_list(NULL, &list);
    if (cnt < 0) return -1;

    int found = 0;
    for (ssize_t i = 0; i < cnt; i++) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) != 0) continue;
        for (size_t k = 0; k < sizeof(known_devices)/sizeof(known_devices[0]); k++) {
            if (desc.idVendor == known_devices[k].vid && desc.idProduct == known_devices[k].pid) {
                if (found == target_idx) {
                    int r = libusb_open(list[i], &devh);
                    if (r == 0) {
                        /* open-ms213x takes the same 8-byte requests on every board */
                        unsigned char maker[32] = "";
                        if (desc.iManufacturer)
                            libusb_get_string_descriptor_ascii(devh, desc.iManufacturer, maker, sizeof maker - 1);
                        is_ms213xs = known_devices[k].ms213xs && strncmp((char *)maker, "open-ms2130", 11) != 0;
                        ms_hid_if = known_devices[k].hid_if;
                        fprintf(stderr, "Opened %s (bus %u addr %u, %04x:%04x)\n",
                                known_devices[k].name,
                                libusb_get_bus_number(list[i]),
                                libusb_get_device_address(list[i]),
                                desc.idVendor, desc.idProduct);
                        libusb_free_device_list(list, 1);
                        int cfg = 0;
                        if (libusb_get_configuration(devh, &cfg) == 0 && cfg == 0) {
                            libusb_set_configuration(devh, 1);
                        }
                        if (libusb_kernel_driver_active(devh, ms_hid_if) == 1) {
                            libusb_detach_kernel_driver(devh, ms_hid_if);
                        }
                        r = libusb_claim_interface(devh, ms_hid_if);
                        if (r < 0) {
                            fprintf(stderr, "claim_interface(%u) failed: %s\n", ms_hid_if, libusb_strerror(r));
                            return r;
                        }
                        return 0;
                    } else {
                        fprintf(stderr, "libusb_open failed: %s (try sudo or udev rule)\n", libusb_strerror(r));
                    }
                }
                found++;
            }
        }
    }
    libusb_free_device_list(list, 1);
    fprintf(stderr, "No matching MS2130 device found (index %d, found %d)\n", target_idx, found);
    return -1;
}

static int hid_set(const uint8_t *data, size_t len) {
    uint8_t tmp[65];
    const uint8_t *buf = data;
    size_t tlen = len;
    if (is_ms213xs) {
        tmp[0] = 0x01;
        memcpy(tmp + 1, data, len);
        buf = tmp;
        tlen = len + 1;
    }
    return libusb_control_transfer(devh,
        LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_OUT,
        HID_REPORT_SET, (3 << 8) | 0x01, ms_hid_if, (unsigned char *)buf, (uint16_t)tlen, CTRL_TIMEOUT);
}

static int hid_get(uint8_t *data, size_t len) {
    uint8_t tmp[64];
    uint8_t *buf = is_ms213xs ? tmp : data;
    size_t tlen = is_ms213xs ? 64 : len;
    int r = libusb_control_transfer(devh,
        LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_IN,
        HID_REPORT_GET, (3 << 8) | 0x01, ms_hid_if, buf, (uint16_t)tlen, CTRL_TIMEOUT);
    if (r >= 0 && is_ms213xs) memcpy(data, tmp + 1, len);
    return r;
}

static int ms_read_reg(uint16_t addr, uint8_t *val) {
    uint8_t cmd[8] = { 0xb5, (uint8_t)(addr >> 8), (uint8_t)(addr & 0xff) };
    uint8_t resp[8] = {0};
    int r = hid_set(cmd, sizeof(cmd));
    if (r < 0) { fprintf(stderr, "hid_set err: %s\n", libusb_strerror(r)); return r; }
    r = hid_get(resp, sizeof(resp));
    if (r < 0) { fprintf(stderr, "hid_get err: %s\n", libusb_strerror(r)); return r; }
    *val = resp[3];
    return 0;
}

static int ms_write_reg(uint16_t addr, uint8_t val) {
    uint8_t cmd[8] = { 0xb6, (uint8_t)(addr >> 8), (uint8_t)(addr & 0xff), val };
    return hid_set(cmd, sizeof(cmd));
}

static void dump_range(const char *label, uint16_t start, uint16_t len) {
    printf("\n=== %s (0x%04X..0x%04X) ===\n", label, start, (uint16_t)(start + len - 1));
    for (uint16_t off = 0; off < len; off += 16) {
        printf("  %04X:", (uint16_t)(start + off));
        for (uint16_t j = 0; j < 16 && (off + j) < len; j++) {
            uint8_t v = 0;
            if (ms_read_reg((uint16_t)(start + off + j), &v) < 0) {
                printf(" ??");
            } else {
                printf(" %02x", v);
            }
        }
        printf("\n");
    }
}

/* open-ms2130 debug ops (firmware >= watchdog-v2): 0xD5 = DWC3 core register,
 * 0xD9 = DWC3 SRAM word. Response: [op, hi, lo, b0, b1, b2, b3]. */
static int ms_read_dwc3(uint8_t op, uint16_t addr, uint32_t *val) {
    uint8_t cmd[8] = { op, (uint8_t)(addr >> 8), (uint8_t)(addr & 0xff) };
    uint8_t resp[8] = {0};
    int r = hid_set(cmd, sizeof(cmd));
    if (r < 0) { fprintf(stderr, "hid_set err: %s\n", libusb_strerror(r)); return r; }
    r = hid_get(resp, sizeof(resp));
    if (r < 0) { fprintf(stderr, "hid_get err: %s\n", libusb_strerror(r)); return r; }
    if (resp[0] != op || resp[1] != cmd[1] || resp[2] != cmd[2]) {
        fprintf(stderr, "op 0x%02X not supported by this firmware (needs open-ms2130 debug ops)\n", op);
        return -1;
    }
    *val = (uint32_t)resp[3] | ((uint32_t)resp[4] << 8) | ((uint32_t)resp[5] << 16) | ((uint32_t)resp[6] << 24);
    return 0;
}

static void dump_dwc3(uint8_t op, uint16_t start, uint16_t len) {
    printf("\n=== DWC3 %s (0x%04X..0x%04X) ===\n", op == 0xD5 ? "reg" : "SRAM",
           start, (uint16_t)(start + len - 1));
    for (uint16_t off = 0; off < len; off += 16) {
        printf("  %04X:", (uint16_t)(start + off));
        for (uint16_t j = 0; j < 16 && off + j < len; j += 4) {
            uint32_t v = 0;
            if (ms_read_dwc3(op, (uint16_t)(start + off + j), &v) < 0) { printf(" ????????"); continue; }
            printf(" %08x", v);
        }
        printf("\n");
    }
}

static void print_trb_ring(const char *name, uint16_t base) {
    static const char *ctl_names[] = { "?", "NORMAL", "CTL_SETUP", "CTL_STS2", "CTL_STS3",
                                       "CTL_DATA", "ISOC_FIRST", "ISOC", "LINK" };
    printf("\n=== %s TRB ring @ SRAM 0x%04X ===\n", name, base);
    for (int i = 0; i < 3; i++) {
        uint32_t w[4] = {0};
        for (int k = 0; k < 4; k++) ms_read_dwc3(0xD9, (uint16_t)(base + i * 16 + k * 4), &w[k]);
        unsigned trbctl = (w[3] >> 4) & 0x3f;
        printf("  TRB%d: bp=0x%08x size=%u sts=%u ctl=0x%08x [%s%s%s%s%s %s]\n", i, w[0],
               (unsigned)(w[2] & 0xffffff), (unsigned)(w[2] >> 28), w[3],
               (w[3] & 1) ? "HWO " : "", (w[3] & 2) ? "LST " : "", (w[3] & 4) ? "CHN " : "",
               (w[3] & 8) ? "CSP " : "", (w[3] & 0x800) ? "IOC " : "",
               trbctl < 9 ? ctl_names[trbctl] : "?");
    }
}

static void print_ep_state(unsigned phys) {
    uint32_t cmd = 0, p0 = 0, p1 = 0, p2 = 0;
    uint16_t b = (uint16_t)(0xC800 + phys * 16);
    ms_read_dwc3(0xD5, (uint16_t)(b + 0x0), &p2);
    ms_read_dwc3(0xD5, (uint16_t)(b + 0x4), &p1);
    ms_read_dwc3(0xD5, (uint16_t)(b + 0x8), &p0);
    ms_read_dwc3(0xD5, (uint16_t)(b + 0xC), &cmd);
    printf("  EP%u DEPCMD=0x%08x (CmdAct=%u CmdStatus=%u XferRscIdx/param=%u cmd=%u) PAR0=0x%08x PAR1=0x%08x PAR2=0x%08x\n",
           phys, cmd, (unsigned)((cmd >> 10) & 1), (unsigned)((cmd >> 12) & 0xf),
           (unsigned)((cmd >> 16) & 0x7f), (unsigned)(cmd & 0xf), p0, p1, p2);
}

/* Resolve a firmware XDATA symbol from an open-ms2130 build dir: globals from
 * open_ms2130.map, file-local statics from the per-module .rst listings. */
/* Read CODE memory (0xDC op) and compare with an Intel HEX image. */
static int ms_read_code5(uint16_t addr, uint8_t out[5]) {
    uint8_t cmd[8] = { 0xDC, (uint8_t)(addr >> 8), (uint8_t)(addr & 0xff) };
    uint8_t resp[8] = {0};
    if (hid_set(cmd, sizeof(cmd)) < 0 || hid_get(resp, sizeof(resp)) < 0) return -1;
    if (resp[0] != 0xDC || resp[1] != cmd[1] || resp[2] != cmd[2]) {
        fprintf(stderr, "op 0xDC not supported by this firmware\n");
        return -1;
    }
    memcpy(out, resp + 3, 5);
    return 0;
}

static void code_verify(const char *ihx, uint16_t start, uint16_t end) {
    static int16_t img[0x10000];
    char line[600];
    FILE *f = fopen(ihx, "r");
    if (!f) { perror(ihx); return; }
    for (int i = 0; i < 0x10000; i++) img[i] = -1;
    while (fgets(line, sizeof line, f)) {
        unsigned n, a, t, v;
        if (sscanf(line, ":%2x%4x%2x", &n, &a, &t) != 3 || t != 0) continue;
        for (unsigned i = 0; i < n; i++) {
            sscanf(line + 9 + 2 * i, "%2x", &v);
            img[(a + i) & 0xffff] = (int16_t)v;
        }
    }
    fclose(f);
    unsigned bad = 0, first_bad = 0x10000, last_good = 0, checked = 0;
    for (uint32_t a = start; a < end; a += 5) {
        uint8_t b[5];
        if (ms_read_code5((uint16_t)a, b) < 0) return;
        for (unsigned i = 0; i < 5 && a + i < end; i++) {
            int16_t want = img[a + i];
            if (want < 0) continue;
            checked++;
            if (b[i] != (uint8_t)want) {
                if (bad < 8) printf("  mismatch @%04X: code=%02x image=%02x\n", (unsigned)(a + i), b[i], want);
                if (a + i < first_bad) first_bad = a + i;
                bad++;
            } else {
                last_good = a + i;
            }
        }
    }
    printf("checked %u bytes in 0x%04X..0x%04X: %u mismatches", checked, start, end - 1, bad);
    if (bad) printf(" (first at 0x%04X, last matching byte 0x%04X)", first_bad, last_good);
    printf("\n");
}

static int sym_in_file(const char *dir, const char *file, int is_map, const char *sym, uint16_t *addr) {
    char path[1024], line[512], want[160];
    snprintf(want, sizeof want, "%s:", sym);
    snprintf(path, sizeof path, "%s/%s", dir, file);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    while (fgets(line, sizeof line, f)) {
        char kind[4], name[160];
        unsigned a, ln;
        int hit = is_map ? sscanf(line, " %3[A-Z]: %x %159s", kind, &a, name) == 3 && strcmp(name, sym) == 0
                         : sscanf(line, " %x %u %159s", &a, &ln, name) == 3 && strcmp(name, want) == 0;
        /* Only XDATA can be read over HID: bits and internal RAM have small addresses */
        if (hit && a >= 0x1000 && a < 0x2000) { fclose(f); *addr = (uint16_t)a; return 0; }
    }
    fclose(f);
    return -1;
}

static int sym_lookup(const char *dir, const char *sym, uint16_t *addr) {
    if (sym_in_file(dir, "open_ms2130.map", 1, sym, addr) == 0) return 0;
    DIR *d = opendir(dir);
    if (!d) return -1;
    int r = -1;
    for (struct dirent *e; r != 0 && (e = readdir(d)); ) {
        size_t n = strlen(e->d_name);
        if (n > 4 && strcmp(e->d_name + n - 4, ".rst") == 0) r = sym_in_file(dir, e->d_name, 0, sym, addr);
    }
    closedir(d);
    return r;
}

static void usb_state(void) {
    uint32_t dsts = 0, dalepena = 0, gevcnt = 0, dctl = 0;
    printf("\n=== DWC3 device state ===\n");
    if (ms_read_dwc3(0xD5, 0xC704, &dctl) < 0) return;
    ms_read_dwc3(0xD5, 0xC70C, &dsts);
    ms_read_dwc3(0xD5, 0xC720, &dalepena);
    ms_read_dwc3(0xD5, 0xC40C, &gevcnt);
    printf("  DCTL=0x%08x DSTS=0x%08x (speed=%u uframe=0x%04x) DALEPENA=0x%08x GEVNTCOUNT0=%u\n",
           dctl, dsts, (unsigned)(dsts & 7), (unsigned)((dsts >> 3) & 0x3fff), dalepena,
           (unsigned)(gevcnt & 0xffff));
    print_ep_state(5);
    print_ep_state(7);
    print_trb_ring("EP7 video bulk", 0xF830);
    print_trb_ring("EP5 audio isoch", 0xF860);
}

/* Live status page via open-ms2130 op 0xA1; returns -1 on firmware without it. */
static int ms_read_status_page(uint8_t page, uint8_t d[6]) {
    uint8_t cmd[8] = { 0xA1, page };
    uint8_t resp[8] = {0};
    if (hid_set(cmd, sizeof(cmd)) < 0 || hid_get(resp, sizeof(resp)) < 0) return -1;
    if (resp[0] != 0xA1 || resp[1] != page) return -1;
    memcpy(d, resp + 2, 6);
    return 0;
}

/* Compare the flashed firmware's git build ID (status pages 4 + 11, protocol >= 4) with
 * <dir>/fw_version.h written by open-ms2130's tools/gen_version.py. Returns 1 on a match. */
static int build_check(const char *dir) {
    char path[1024], line[256];
    unsigned long hash = 0;
    unsigned count = 0, dirty = 0, valid = 0, have = 0;
    uint8_t info[6], b[6];
    snprintf(path, sizeof path, "%s/fw_version.h", dir);
    FILE *f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "#define FW_GIT_HASH %lx", &hash) == 1) have |= 1;
            else if (sscanf(line, "#define FW_GIT_COUNT %u", &count) == 1) have |= 2;
            else if (sscanf(line, "#define FW_GIT_DIRTY %u", &dirty) == 1) have |= 4;
            else if (sscanf(line, "#define FW_GIT_VALID %u", &valid) == 1) have |= 8;
        }
        fclose(f);
    }
    if (ms_read_status_page(4, info) < 0 || info[0] < 4 || ms_read_status_page(11, b) < 0) {
        printf("  build ID: flashed firmware predates build IDs (status protocol < 4); cannot verify %s\n", dir);
        return 0;
    }
    uint32_t live_hash = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    unsigned live_count = b[4] | (b[5] << 8), live_dirty = info[4] & 1, live_valid = (info[4] >> 1) & 1;
    printf("  flashed : git %08x #%u%s%s\n", live_hash, live_count, live_dirty ? " dirty" : "",
           live_valid ? "" : " (no git ID)");
    if (have != 15) {
        printf("  build   : %s missing or unreadable\n", path);
        return 0;
    }
    printf("  build   : git %08lx #%u%s%s\n", hash, count, dirty ? " dirty" : "", valid ? "" : " (no git ID)");
    int match = live_valid && valid && live_hash == hash && live_count == count && live_dirty == dirty;
    if (!match)
        printf("  !! build ID MISMATCH: symbol addresses below are probably wrong for the flashed image\n");
    else if (dirty)
        printf("  ID matches, but both are dirty builds; run `codeverify %s/open_ms2130.ihx` to be sure\n", dir);
    return match;
}

static void vid_state(const char *dir) {
    uint8_t r[0x1c];
    for (int i = 0; i < 0x1c; i++) ms_read_reg((uint16_t)(0xF120 + i), &r[i]);
    printf("\n=== 0xF120 video packetizer ===\n");
    printf("  F120 ctrl=0x%02x (%s)  F12A mode=0x%02x  F130 status=0x%02x\n", r[0],
           r[0] == 0x89 ? "RUN" : r[0] == 0x80 ? "STOP" : "?", r[0x0a], r[0x10]);
    printf("  F134 fill=0x%04x  F136=0x%04x  F138 clk=0x%08x\n",
           r[0x14] | (r[0x15] << 8), r[0x16] | (r[0x17] << 8),
           (unsigned)(r[0x18] | (r[0x19] << 8) | (r[0x1a] << 16) | ((uint32_t)r[0x1b] << 24)));
    if (r[0] == 0x89 && r[0x10] == 0 && (r[0x14] | (r[0x15] << 8)) == 0x000c)
        printf("  !! looks like 'no frame start' stall (status=0, fill stuck at UVC header)\n");
    if (dir) {
        static const char *syms[] = { "_wd_dbg_pulse_cnt", "_wd_dbg_rearm_cnt", "_wd_dbg_vsync_cnt",
                                      "_wd_recover_phase", "_usb_dbg_stalls", "_usb_dbg_stall_restarts",
                                      "_usb_dbg_retries", "_dwc3_dbg_cmd_timeouts", "_dwc3_dbg_to_ep",
                                      "_dwc3_dbg_to_cmd", "_dwc3_dbg_max_ep", "_dwc3_dbg_max_cmd",
                                      "_dwc3_dbg_max_polls", "_aud_dbg_end_timeouts", "_aud_dbg_stalls",
                                      "_hdmi_dbg_acquires", "_hdmi_dbg_stalls", "_hdmi_dbg_no_frames",
                                      "_settings_dbg_state", "_settings_dbg_next_slot", "_settings_dbg_erases",
                                      "_settings_dbg_write_errs", "_hdmi_dbg_avi_q", "_hdmi_dbg_avi_vic",
                                      "_vid_dbg_flushes", "_vid_dbg_flush_ms", "_vid_dbg_pwr_save",
                                      "_vid_dbg_pwr_gated", "_vid_dbg_pwr_downs", "_aud_dbg_recovers",
                                      "_hdmi_dbg_hpd_policy", "_hdmi_dbg_hpd_level", "_hdmi_dbg_hpd_idle",
                                      "_hdmi_dbg_hpd_raises", "_hdmi_dbg_hpd_hold" };
        printf("\n=== firmware vars (from %s; must match the flashed build) ===\n", dir);
        build_check(dir);
        for (unsigned i = 0; i < sizeof syms / sizeof syms[0]; i++) {
            uint16_t a; uint8_t v = 0;
            if (sym_lookup(dir, syms[i], &a) < 0) continue;   /* other board or older build */
            ms_read_reg(a, &v);
            if (strcmp(syms[i], "_dwc3_dbg_max_polls") == 0 || strcmp(syms[i], "_settings_dbg_next_slot") == 0) {
                uint8_t hi = 0;
                ms_read_reg((uint16_t)(a + 1), &hi);
                printf("  %-22s @%04X = %u\n", syms[i] + 1, a, v | (hi << 8));
            } else {
                printf("  %-22s @%04X = %u (0x%02x)\n", syms[i] + 1, a, v, v);
            }
        }
        /* SDRAM read-delay calibration (video_sdram_calibrate): chosen tap, window, per-tap map,
         * at each SDRAM clock */
        uint16_t cal;
        if (sym_lookup(dir, "_sdram_dbg_cal", &cal) == 0) {     /* sdram_cal_t: tap, win, pass[4] */
            static const char *mhz[] = { "180", "210", "282", "306", "273" };
            uint8_t live = 0;
            ms_read_reg(0xF5C1, &live);
            printf("  live sdram tap (F5C1[4:0]) = %u\n", live & 0x1F);
            for (int k = 0; k < 5; k++) {
                uint8_t c[6] = {0};
                char map[33];
                for (int i = 0; i < 6; i++) ms_read_reg((uint16_t)(cal + k * 6 + i), &c[i]);
                if (c[1] == 0xFF) { printf("  sdram %sM: not tested\n", mhz[k]); continue; }
                for (int t = 0; t < 32; t++) map[t] = (c[2 + (t >> 3)] >> (t & 7)) & 1 ? '+' : '.';
                map[32] = 0;
                printf("  sdram %sM: tap %u%s, window %u, taps 0..31 = %s\n", mhz[k], c[0],
                       c[0] == 0xFF ? " (none good enough)" : "", c[1], map);
            }
        }
        /* older builds, and the MS2130S and MS2131S */
        for (int k = 0; k < 2; k++) {
            uint16_t at, aw, ap;
            if (sym_lookup(dir, k ? "_sdram_dbg_tap2" : "_sdram_dbg_tap", &at) != 0 ||
                sym_lookup(dir, k ? "_sdram_dbg_win2" : "_sdram_dbg_win", &aw) != 0 ||
                sym_lookup(dir, k ? "_sdram_dbg_pass2" : "_sdram_dbg_pass", &ap) != 0) continue;
            uint8_t tap = 0, win = 0, live = 0, p[4] = {0};
            ms_read_reg(at, &tap);
            ms_read_reg(aw, &win);
            ms_read_reg(0xF5C1, &live);
            for (int i = 0; i < 4; i++) ms_read_reg((uint16_t)(ap + i), &p[i]);
            char map[33];
            for (int t = 0; t < 32; t++) map[t] = (p[t >> 3] >> (t & 7)) & 1 ? '+' : '.';
            map[32] = 0;
            printf("  sdram tap %s        = %u%s (window %u, live F5C1[4:0] = %u)\n", k ? "210M" : "180M", tap,
                   tap == 0xFF ? " (no tap passed)" : "", win, live & 0x1F);
            printf("  sdram taps 0..31       = %s  (+ pass)\n", map);
        }
        /* > 1080p modes: SDRAM clock, one-buffer FRC, genlock (video_genlock_poll) */
        uint16_t a;
        if (sym_lookup(dir, "_gl_dbg_state", &a) == 0) {
            static const char *g8[] = { "_vid_dbg_pll2_fast", "_vid_dbg_pll2_mode", "_vid_dbg_frc_big",
                                        "_gl_dbg_on", "_gl_dbg_state", "_gl_dbg_slips", "_gl_dbg_max",
                                        "_gl_dbg_in_ev", "_gl_dbg_out_ev", "_gl_dbg_jumps", "_gl_dbg_settle",
                                        "_gl_dbg_late", "_gl_dbg_late_in", "_gl_dbg_late_out", "_gl_dbg_gap_max" };
            printf("  ");
            for (unsigned i = 0; i < sizeof g8 / sizeof g8[0]; i++) {
                uint8_t v = 0;
                if (sym_lookup(dir, g8[i], &a) != 0) continue;   /* older builds */
                ms_read_reg(a, &v);
                printf("%s=%u%s", g8[i] + 1, v, (i % 4 == 3) ? "\n  " : "  ");
            }
            uint8_t lo = 0, hi = 0, c = 0, li = 0;
            if (sym_lookup(dir, "_gl_dbg_err", &a) == 0) { ms_read_reg(a, &lo); ms_read_reg((uint16_t)(a + 1), &hi); }
            if (sym_lookup(dir, "_gl_dbg_corr", &a) == 0) ms_read_reg(a, &c);
            int16_t e = (int16_t)(lo | (hi << 8));
            printf("\n  genlock error = %d (%.0f us, + = output late), last vtot correction = %d lines\n",
                   e, e * 125.0 / 64.0, (int8_t)c);
            if (sym_lookup(dir, "_gl_dbg_tgt", &a) == 0) {
                uint8_t sl = 0, sh = 0;
                ms_read_reg(a, &sl); ms_read_reg((uint16_t)(a + 1), &sh);
                printf("  genlock target = %.0f us (output VSYNC after the input VSYNC)\n",
                       (int16_t)(sl | (sh << 8)) * 125.0 / 64.0);
            }
            if (sym_lookup(dir, "_gl_dbg_log_i", &a) == 0) ms_read_reg(a, &li);
            if (sym_lookup(dir, "_gl_dbg_log", &a) == 0) {
                printf("  genlock error log (us, oldest first):");
                for (int i = 0; i < 32; i++) {
                    uint8_t v = 0;
                    ms_read_reg((uint16_t)(a + ((li + i) & 31)), &v);
                    printf("%s%.0f", (i % 16) ? " " : "\n   ", (int8_t)v * 125.0 / 8.0);
                }
                printf("\n");
            }
        }
    }
}

static void decode_timing(const char *name, uint16_t base) {
    uint8_t b[21] = {0};
    for (int i = 0; i < 21; i++) {
        if (ms_read_reg((uint16_t)(base + i), &b[i]) < 0) return;
    }
    uint16_t htot  = (b[1] << 8) | b[2];
    uint16_t vtot  = (b[3] << 8) | b[4];
    uint16_t hact  = (b[5] << 8) | b[6];
    uint16_t vact  = (b[7] << 8) | b[8];
    uint16_t pclk  = (b[9] << 8) | b[10];
    uint16_t vfreq = (b[11] << 8) | b[12];
    printf("  %s @0x%04X: %ux%u (tot %ux%u) pclk=%.2f MHz vfreq=%.2f Hz pol=0x%02x\n",
           name, base, hact, vact, htot, vtot, pclk / 100.0, vfreq / 100.0, b[0]);
}

static void ms_write_u16le(uint16_t addr, uint16_t val) {
    ms_write_reg(addr, (uint8_t)(val & 0xff));
    ms_write_reg((uint16_t)(addr + 1), (uint8_t)(val >> 8));
}

static void set_output_timing(uint16_t htot, uint16_t vtot, uint16_t hstart, uint16_t vstart, uint16_t hsw, uint16_t vsw) {
    uint16_t hend = (uint16_t)(hstart + 1920);
    uint16_t vend = (uint16_t)(vstart + 1080);
    if (hend >= htot || vend >= vtot) {
        fprintf(stderr, "Refusing unsafe timing: HDE_END=%u >= htot=%u or VDE_END=%u >= vtot=%u\n",
                hend, htot, vend, vtot);
        return;
    }
    ms_write_u16le(0xf622, htot);
    ms_write_u16le(0xf624, vtot);
    ms_write_u16le(0xf626, hsw);
    ms_write_u16le(0xf628, vsw);
    const uint16_t bases[3] = { 0xf62e, 0xf63a, 0xf646 };
    for (int i = 0; i < 3; i++) {
        ms_write_u16le(bases[i] + 0, hstart);
        ms_write_u16le(bases[i] + 2, hend);
        ms_write_u16le(bases[i] + 4, vstart);
        ms_write_u16le(bases[i] + 6, vend);
    }
    ms_write_reg(0xf620, 0x01);
    printf("Applied 1080p timing: tot=%ux%u HDE=%u..%u VDE=%u..%u (hsw=%u vsw=%u)\n",
           htot, vtot, hstart, hend, vstart, vend, hsw, vsw);
}

static void usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [-i dev_index] <command> [args...]\n"
        "Commands:\n"
        "  snapshot                       Dump key video/SDRAM/UVC regs & live timings\n"
        "  lowlat                         Apply single-buffer + tight blanking + bypass\n"
        "  restore                        Restore stock 1080p60 double-buffer & timing\n"
        "  timing <htot> <vtot> [hs] [vs] Set 1080p output timing (decimal)\n"
        "  dump <addr_hex> <len_hex>      Dump XDATA register range\n"
        "  read <addr_hex>                Read single XDATA register\n"
        "  write <addr_hex> <val_hex>     Write single XDATA register\n"
        "  mod <addr_hex> <mask> <val>    Read-modify-write register\n"
        "open-ms2130 debug firmware only:\n"
        "  dwc3reg <addr_hex> <len_hex>   Dump DWC3 core registers (32-bit words)\n"
        "  dwc3mem <addr_hex> <len_hex>   Dump DWC3 SRAM (TRBs 0xF830/0xF860, events 0xFA00)\n"
        "  usbstate                       DSTS, EP5/EP7 DEPCMD and TRB rings, decoded\n"
        "  codedump <addr> <len> <out.bin> Save live CODE memory to a file (hex addr/len)\n"
        "  codeverify <ihx> [start] [end] Compare live CODE memory with an .ihx (hex addrs)\n"
        "  vidstat [fw_build_dir]         0xF120 packetizer state (+ watchdog vars, e.g.\n"
        "                                 ~/projects/open-ms2130/build)\n",
        prog);
}

int main(int argc, char **argv) {
    int dev_idx = 0;
    int argi = 1;
    if (argc > 2 && strcmp(argv[1], "-i") == 0) {
        dev_idx = atoi(argv[2]);
        argi = 3;
    }
    if (argi >= argc) {
        usage(argv[0]);
        return 1;
    }

    if (libusb_init(NULL) < 0) return 1;
    if (open_ms2130(dev_idx) < 0) {
        libusb_exit(NULL);
        return 1;
    }

    const char *cmd = argv[argi];
    int ret = 0;

    if (strcmp(cmd, "snapshot") == 0) {
        printf("\n=== Live Timing Structs (25ce_b559 XDATA layout) ===\n");
        decode_timing("out_timing", 0x19e2);
        decode_timing("in_timing ", 0x19f8);
        dump_range("F03x Video Routing", 0xf030, 0x10);
        dump_range("F50x-F51x SDRAM/Clk", 0xf500, 0x20);
        dump_range("F58x-F5Ax SDRAM/FRC", 0xf580, 0x30);
        dump_range("F5Cx-F5Ex Mem/Sync",  0xf5c0, 0x30);
        dump_range("F60x-F62x Video Proc", 0xf600, 0x30);
        dump_range("F65x-F66x Scaler",     0xf650, 0x20);
        dump_range("F6Bx Sharpen/BCSH",    0xf6b0, 0x10);
        dump_range("FC0x-FC3x USB/UVC",    0xfc00, 0x40);
    } else if (strcmp(cmd, "lowlat") == 0) {
        // 1. Single-buffer SDRAM
        ms_write_reg(0xf596, 0x00);
        ms_write_reg(0xf589, 0x0f);
        printf("Enabled single-buffer SDRAM (F596=00, F589=0F)\n");
        // 2. Reduced blanking keeping full H-back-porch (96) for SDRAM line prefetch
        set_output_timing(2032, 1104, 96, 20, 44, 5);
        // 3. Disable sharpening & luma/chroma range-lift
        ms_write_reg(0xf6b0, 0x00);
        ms_write_reg(0xf6be, 0x11);
        ms_write_reg(0xf6bf, 0x11);
        printf("Disabled sharpening & luma/chroma processing (F6B0=00, F6BE=11, F6BF=11)\n");
    } else if (strcmp(cmd, "restore") == 0) {
        ms_write_reg(0xf596, 0x10);
        ms_write_reg(0xf589, 0x1f);
        set_output_timing(2320, 1125, 96, 20, 44, 5);
        ms_write_reg(0xf6b0, 0x01);
        ms_write_reg(0xf6be, 0x00);
        ms_write_reg(0xf6bf, 0x00);
        printf("Restored stock 1080p60 settings\n");
    } else if (strcmp(cmd, "timing") == 0 && argi + 2 < argc) {
        uint16_t htot = (uint16_t)atoi(argv[argi+1]);
        uint16_t vtot = (uint16_t)atoi(argv[argi+2]);
        uint16_t hs = (argi + 3 < argc) ? (uint16_t)atoi(argv[argi+3]) : 16;
        uint16_t vs = (argi + 4 < argc) ? (uint16_t)atoi(argv[argi+4]) : 4;
        set_output_timing(htot, vtot, hs, vs, hs >= 8 ? 8 : 4, vs >= 2 ? 2 : 1);
    } else if (strcmp(cmd, "dump") == 0 && argi + 2 < argc) {
        uint16_t addr = (uint16_t)strtoul(argv[argi+1], NULL, 16);
        uint16_t len  = (uint16_t)strtoul(argv[argi+2], NULL, 16);
        dump_range("Dump", addr, len);
    } else if (strcmp(cmd, "read") == 0 && argi + 1 < argc) {
        uint16_t addr = (uint16_t)strtoul(argv[argi+1], NULL, 16);
        uint8_t v = 0;
        ret = ms_read_reg(addr, &v);
        if (ret == 0) printf("0x%04X = 0x%02X\n", addr, v);
    } else if (strcmp(cmd, "write") == 0 && argi + 2 < argc) {
        uint16_t addr = (uint16_t)strtoul(argv[argi+1], NULL, 16);
        uint8_t val   = (uint8_t)strtoul(argv[argi+2], NULL, 16);
        uint8_t old = 0, cur = 0;
        ms_read_reg(addr, &old);
        ret = ms_write_reg(addr, val);
        ms_read_reg(addr, &cur);
        printf("0x%04X: 0x%02X -> write 0x%02X -> readback 0x%02X\n", addr, old, val, cur);
    } else if (strcmp(cmd, "mod") == 0 && argi + 3 < argc) {
        uint16_t addr = (uint16_t)strtoul(argv[argi+1], NULL, 16);
        uint8_t mask  = (uint8_t)strtoul(argv[argi+2], NULL, 16);
        uint8_t val   = (uint8_t)strtoul(argv[argi+3], NULL, 16);
        uint8_t old = 0, cur = 0;
        ms_read_reg(addr, &old);
        uint8_t nval = (uint8_t)((old & ~mask) | (val & mask));
        ret = ms_write_reg(addr, nval);
        ms_read_reg(addr, &cur);
        printf("0x%04X: 0x%02X -> mod(mask=0x%02X,val=0x%02X)=0x%02X -> readback 0x%02X\n",
               addr, old, mask, val, nval, cur);
    } else if ((strcmp(cmd, "dwc3reg") == 0 || strcmp(cmd, "dwc3mem") == 0) && argi + 2 < argc) {
        uint16_t addr = (uint16_t)(strtoul(argv[argi+1], NULL, 16) & ~3u);
        uint16_t len  = (uint16_t)strtoul(argv[argi+2], NULL, 16);
        dump_dwc3(strcmp(cmd, "dwc3reg") == 0 ? 0xD5 : 0xD9, addr, len);
    } else if (strcmp(cmd, "codeverify") == 0 && argi + 1 < argc) {
        uint16_t st = argi + 2 < argc ? (uint16_t)strtoul(argv[argi+2], NULL, 16) : 0;
        uint32_t en = argi + 3 < argc ? strtoul(argv[argi+3], NULL, 16) : 0x10000;
        code_verify(argv[argi+1], st, en);
    } else if (strcmp(cmd, "codedump") == 0 && argi + 3 < argc) {
        uint32_t a = strtoul(argv[argi+1], NULL, 16);
        uint32_t end = a + strtoul(argv[argi+2], NULL, 16);
        FILE *o = fopen(argv[argi+3], "wb");
        if (!o) { perror(argv[argi+3]); ret = 1; }
        for (; o && a < end && a < 0x10000; a += 5) {
            uint8_t b[5];
            if (ms_read_code5((uint16_t)a, b) < 0) { ret = 1; break; }
            fwrite(b, 1, (end - a < 5) ? end - a : 5, o);
        }
        if (o) fclose(o);
    } else if (strcmp(cmd, "usbstate") == 0) {
        usb_state();
    } else if (strcmp(cmd, "vidstat") == 0) {
        vid_state(argi + 1 < argc ? argv[argi+1] : NULL);
    } else {
        usage(argv[0]);
        ret = 1;
    }

    libusb_release_interface(devh, ms_hid_if);
    libusb_close(devh);
    libusb_exit(NULL);
    return ret < 0 ? 1 : ret;
}
