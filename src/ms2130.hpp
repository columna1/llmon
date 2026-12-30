#pragma once
// MS2130 / open-ms2130 control over the stick's HID interface (IF 4). The platform files supply
// find_usb(), usb_product(), is_open_fw(), usb_speed_mbps() and a Hid transport (libusb on Linux,
// the Windows HID driver on Windows); the protocol below is shared.

#include <cctype>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>

namespace ms2130 {
struct UsbId {
    uint16_t vid = 0;
    uint16_t pid = 0;
    uint8_t bus = 0;
    uint8_t addr = 0;
    bool valid = false;
};

static inline bool is_supported_ms213x(uint16_t vid, uint16_t pid, bool &is_ms213xs) {
    if (vid != 0x345f) return false;
    if (pid == 0x2130 || pid == 0x2131) { is_ms213xs = false; return true; }
    if (pid == 0x2132 || pid == 0x2133) { is_ms213xs = true;  return true; }
    return false;
}

// open-ms2130 FRC buffer mode (settings key 1): 0 tear-free, 1 low latency, 2 extreme (status
// protocol >= 20: low latency with every latency option on). Extreme is at least as fast as low
// latency, so the viewer never replaces it with 1.
static inline const char *frc_name(int mode) {
    return mode == 2 ? "extreme" : mode ? "low-latency" : "tear-free";
}

// The mode the viewer sets when it starts, or -1 to leave the stick as it is.
static inline int frc_on_start(int prev) { return prev == 0 ? 1 : -1; }

// The mode the L key switches to: tear-free, or back to the fast mode the stick had (1 or 2).
static inline int frc_toggle(int cur, int fast) { return cur ? 0 : fast == 2 ? 2 : 1; }

// Picture layout (UVC Backlight Compensation, settings key 2): 0 stretch, 1 pillarbox / letterbox,
// 2 native, 1:1 in the top-left corner (status protocol >= 22, not on the MS2130S and MS2131S: the
// control's maximum says so).
static inline const char *aspect_name(int v) { return v == 2 ? "native 1:1" : v ? "pillarbox" : "stretch"; }

// The layout the P key switches to: pillarbox, native where the card has it, stretch, and so on.
static inline int aspect_next(int cur, int max) { return cur == 0 ? 1 : cur == 1 && max >= 2 ? 2 : 0; }
} // namespace ms2130

#ifdef _WIN32
#include "ms2130_usb_win.hpp"
#else
#include "ms2130_usb_linux.hpp"
#endif

#if defined(LLMON_NO_LIBUSB) && !defined(_WIN32)
namespace ms2130 {
static inline bool tune_for_v4l2(const std::string &, int * = nullptr, int * = nullptr) { return false; }
static inline int set_low_latency(const std::string &, int, std::string * = nullptr) { return -1; }
static inline int hid_passthrough(const std::string &) {
    std::cout << "ERR built without libusb\n";
    return 1;
}
} // namespace ms2130
#else
namespace ms2130 {

// Whether resp is the reply to cmd, for the requests whose reply echoes them: open-ms2130 status
// 0xA1 / settings 0xA2 (op + page/key), EDID 0xA3 (op + sub, and the offset for 01/02/04), SPI
// debug 0xDA (op), XDATA read 0xB5 (op + address). Other replies can't be told apart from another
// program's, so they always count as ours.
static bool reply_matches(const uint8_t cmd[8], const uint8_t resp[8]) {
    switch (cmd[0]) {
        case 0xa1: case 0xa2: return resp[0] == cmd[0] && resp[1] == cmd[1];
        case 0xa3:
            return resp[0] == cmd[0] && resp[1] == cmd[1] && (cmd[1] == 0x00 || cmd[1] == 0x03 || resp[2] == cmd[2]);
        case 0xda: return resp[0] == cmd[0];
        case 0xb5: return resp[0] == cmd[0] && resp[1] == cmd[1] && resp[2] == cmd[2];
        default: return true;
    }
}

// Requests that change nothing when run twice: reads, and EDID staging (RAM, at a fixed offset).
// Setting writes (0xA2 with set = 1) and EDID apply (A3 03) can erase and program flash.
static bool safe_to_resend(const uint8_t cmd[8]) {
    switch (cmd[0]) {
        case 0xa1: case 0xda: case 0xb5: return true;
        case 0xa2: return cmd[2] == 0;
        case 0xa3: return cmd[1] != 0x03;
        default: return false;
    }
}

// A change ran, but another program took its reply and reading the state back can't confirm it.
static constexpr int HID_UNKNOWN_RESULT = -0x20000000; // below every transport error code
static std::string hid_error_text(int r) {
    if (r == HID_UNKNOWN_RESULT)
        return "another program used the stick at the same moment: the change was made, but its result is unknown";
    return Hid::error_text(r);
}

// One SET_REPORT + GET_REPORT pair. The Windows HID driver lets every program open the interface
// at once, so another program's SET_REPORT can land between ours and our GET_REPORT, which then
// returns its reply (Linux: the libusb claim keeps others out, one attempt as before).
// - Requests that are safe to run twice are sent again, up to 4 times in all.
// - A change has already run when its reply goes missing (the firmware acts on the SET), so it is
//   never sent again. Its outcome is read instead: an EDID apply's result, live source and saved
//   state are on the info page (A3 00); a setting is read back and counts as written if it now
//   has the requested value. Otherwise: HID_UNKNOWN_RESULT.
// A reply that still doesn't match goes to the caller, as before. Returns < 0 on an error.
static int hid_xfer(Hid &hid, const uint8_t cmd[8], uint8_t resp[8], unsigned timeout_ms = 300) {
    int r = 0;
    for (int attempt = 0; attempt < (Hid::shared ? 4 : 1); ++attempt) {
        if ((r = hid.set(cmd, 8, timeout_ms)) < 0) return r;
        std::memset(resp, 0, 8);
        if ((r = hid.get(resp, 8, timeout_ms)) < 0) return r;
        if (reply_matches(cmd, resp)) return r;
        if (!safe_to_resend(cmd)) break;
    }
    if (!Hid::shared || safe_to_resend(cmd)) return r;
    if (cmd[0] == 0xa3) { // A3 03 apply
        uint8_t q[8] = { 0xa3, 0x00 }, info[8] = {};
        if ((r = hid_xfer(hid, q, info)) < 0) return r;
        if (!reply_matches(q, info)) return r;
        const uint8_t out[8] = { 0xa3, 0x03, info[5], info[2], info[3] };
        std::memcpy(resp, out, 8);
        return r;
    }
    // 0xA2 set: read the setting back (0xFE, reset all saved settings, has no value to compare)
    uint8_t q[8] = { 0xa2, cmd[1], 0, 0 }, now[8] = {};
    if ((r = hid_xfer(hid, q, now)) < 0) return r;
    if (!reply_matches(q, now)) return r;
    if (cmd[1] == 0xfe || now[3] != 1 || now[2] != cmd[3]) return HID_UNKNOWN_RESULT;
    std::memcpy(resp, now, 8); // result byte 0: the requested value is in place
    return r;
}

static int read_reg(Hid &hid, uint16_t addr, uint8_t &val) {
    uint8_t cmd[8] = { 0xb5, static_cast<uint8_t>(addr >> 8), static_cast<uint8_t>(addr & 0xff) };
    uint8_t resp[8] = {};
    int r = hid_xfer(hid, cmd, resp);
    if (r < 0) return r;
    val = resp[3];
    return 0;
}

static int write_reg(Hid &hid, uint16_t addr, uint8_t val) {
    uint8_t cmd[8] = { 0xb6, static_cast<uint8_t>(addr >> 8), static_cast<uint8_t>(addr & 0xff), val };
    return hid.set(cmd, sizeof(cmd));
}

static int read_u16le(Hid &hid, uint16_t addr, uint16_t &val) {
    uint8_t lo = 0, hi = 0;
    int r = read_reg(hid, addr, lo);
    if (r < 0) return r;
    r = read_reg(hid, static_cast<uint16_t>(addr + 1), hi);
    if (r < 0) return r;
    val = static_cast<uint16_t>(lo | (hi << 8));
    return 0;
}

static int write_u16le(Hid &hid, uint16_t addr, uint16_t val) {
    int r = write_reg(hid, addr, static_cast<uint8_t>(val & 0xff));
    if (r < 0) return r;
    return write_reg(hid, static_cast<uint16_t>(addr + 1), static_cast<uint8_t>(val >> 8));
}

// open-ms2130 settings op 0xA2: `A2 key set val` -> resp `A2 key value known`.
// Key 1 = FRC buffer mode (1 = low latency, 0 = tear-free, 2 = extreme).
// Returns the value after the call, or -1 if the firmware lacks the op (protocol < 4).
static int open_fw_config(Hid &hid, uint8_t key, bool set, uint8_t val) {
    uint8_t cmd[8] = { 0xa2, key, static_cast<uint8_t>(set ? 1 : 0), val };
    uint8_t resp[8] = {};
    if (hid_xfer(hid, cmd, resp) < 0) return -1;
    if (resp[0] != 0xa2 || resp[1] != key || resp[3] != 1) return -1;
    return resp[2];
}

// Set (on = 0/1/2) or query (on < 0) the open-ms2130 FRC buffer mode. Returns the mode, or -1
// with *why set to the reason. Only send 2 to a stick that reported it.
static int set_low_latency(const std::string &capture_path, int on, std::string *why = nullptr) {
    Hid hid(capture_path, true);
    if (!hid.ready()) { if (why) *why = hid.err; return -1; }
    int v = open_fw_config(hid, 1, on >= 0, static_cast<uint8_t>(on > 0 ? on : 0));
    if (v < 0 && why) *why = "the firmware has no such setting on this card";
    return v;
}

// --ms2130-hid: 8-byte HID request/response passthrough for the launcher's open-ms2130 settings
// window, which implements the protocol (status 0xA1, settings 0xA2, EDID 0xA3, restart 0xA4). One request per
// stdin line, "TIMEOUT_MS HEX" (up to 8 bytes); one answer per line, "OK HEX" (8 bytes) or
// "ERR reason". The interface is held only until stdin closes, so the viewer can use it in between.
static int hid_passthrough(const std::string &capture_path) {
    Hid hid(capture_path, true);
    if (!hid.ready()) { std::cout << "ERR " << hid.err << std::endl; return 1; }
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        unsigned timeout = 300;
        uint8_t cmd[8] = {}, resp[8] = {};
        size_t n = 0, pos = 0;
        try { timeout = static_cast<unsigned>(std::stoul(line, &pos)); } catch (...) { pos = std::string::npos; }
        bool ok = pos != std::string::npos && timeout >= 50 && timeout <= 10000;
        std::string hex;
        for (size_t i = ok ? pos : line.size(); i < line.size(); ++i)
            if (std::isxdigit(static_cast<unsigned char>(line[i]))) hex += line[i];
            else if (line[i] != ' ') ok = false;
        if (!ok || hex.empty() || hex.size() % 2 || hex.size() > 16) {
            std::cout << "ERR bad request" << std::endl;
            continue;
        }
        for (n = 0; n * 2 < hex.size(); ++n) cmd[n] = static_cast<uint8_t>(std::stoul(hex.substr(n * 2, 2), nullptr, 16));
        int r = hid_xfer(hid, cmd, resp, timeout);
        if (r < 0) {
            std::cout << "ERR " << hid_error_text(r) << std::endl;
            if (Hid::gone(r)) return 1;
            continue;
        }
        static const char *hx = "0123456789abcdef";
        std::string out = "OK ";
        for (uint8_t b : resp) { out += hx[b >> 4]; out += hx[b & 15]; }
        std::cout << out << std::endl;
    }
    return 0;
}

// Apply low-latency MS2130 register tweaks over HID IF 4 (non-fatal on error or non-MS2130 devices).
// On open-ms2130 firmware this selects the low-latency FRC mode; *prev_frc receives the mode it
// replaced (or -1) so the caller can restore the firmware's tear-free default on exit.
// *cur_frc receives the mode now active (2 extreme, 1 low-latency, 0 tear-free, -1 unknown/not open-ms2130).
static bool tune_for_v4l2(const std::string &capture_path, int *prev_frc = nullptr, int *cur_frc = nullptr) {
    if (prev_frc) *prev_frc = -1;
    if (cur_frc) *cur_frc = -1;
    UsbId id = find_usb(capture_path);
    bool is_s = false;
    if (!id.valid || !is_supported_ms213x(id.vid, id.pid, is_s)) return false;

    // open-ms2130 firmware has its own low-latency mode with
    // dynamic input frame-rate matching and auto-bypass UVC BCSH; don't overwrite its timing.
    if (is_open_fw(capture_path)) {
        std::string why;
        int prev = set_low_latency(capture_path, -1, &why);
        int target = frc_on_start(prev);
        int now = target >= 0 ? set_low_latency(capture_path, target, &why) : prev;
        if (cur_frc) *cur_frc = now >= 0 ? now : prev;
        if (now >= 1) {
            if (prev_frc) *prev_frc = prev;
            std::cerr << "open-ms2130 firmware detected (low-latency FRC"
                      << (prev == 0 ? " selected, tear-free restored on exit" : now == 2 ? ", extreme" : "")
                      << "; L toggles tear-free)\n";
        } else {
            std::cerr << "open-ms2130 firmware detected (frame-rate lock active; FRC mode toggle unavailable: "
                      << why << ")\n";
        }
        return true;
    }

    Hid hid(capture_path, false);
    if (!hid.ready()) {
        std::cerr << "MS2130 low-latency tune skipped (" << hid.err << ")\n";
        return false;
    }

    // 1. Force single-buffer SDRAM (saves ~1 full frame / ~17 ms at 60 Hz)
    write_reg(hid, 0xf596, 0x00);
    write_reg(hid, 0xf589, 0x0f);

    // 2. Trim unused front porch while preserving full back porch (HDE_START / VDE_START)
    uint16_t hde_end = 0, vde_end = 0, cur_htot = 0, cur_vtot = 0;
    bool timing_ok = false;
    if (read_u16le(hid, 0xf630, hde_end) == 0 &&
        read_u16le(hid, 0xf634, vde_end) == 0 &&
        read_u16le(hid, 0xf622, cur_htot) == 0 &&
        read_u16le(hid, 0xf624, cur_vtot) == 0 &&
        hde_end >= 640 && hde_end <= 4096 &&
        vde_end >= 480 && vde_end <= 2160) {
        uint16_t new_htot = static_cast<uint16_t>(hde_end + 16);
        uint16_t new_vtot = static_cast<uint16_t>(vde_end + 4);
        if (new_htot < cur_htot && new_vtot < cur_vtot) {
            write_u16le(hid, 0xf622, new_htot);
            write_u16le(hid, 0xf624, new_vtot);
            write_reg(hid, 0xf620, 0x01);
            cur_htot = new_htot;
            cur_vtot = new_vtot;
            timing_ok = true;
        }
    }

    // 3. Disable artificial sharpening & luma/chroma range-lift
    write_reg(hid, 0xf6b0, 0x00);
    write_reg(hid, 0xf6be, 0x11);
    write_reg(hid, 0xf6bf, 0x11);

    std::cerr << "MS2130 low-latency tuned (single-buffer SDRAM, bypass post-proc";
    if (timing_ok) std::cerr << ", output tot=" << cur_htot << 'x' << cur_vtot;
    std::cerr << ")\n";
    return true;
}

} // namespace ms2130
#endif
