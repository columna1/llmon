#pragma once

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#ifdef LLMON_NO_LIBUSB
namespace ms2130 {
static inline bool tune_for_v4l2(const std::string &) { return false; }
} // namespace ms2130
#else
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
#include <libusb.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace ms2130 {

struct UsbId {
    uint16_t vid = 0;
    uint16_t pid = 0;
    uint8_t bus = 0;
    uint8_t addr = 0;
    bool valid = false;
};

static bool read_sysfs_hex(const std::filesystem::path &p, uint16_t &out) {
    std::ifstream f(p);
    if (!f) return false;
    unsigned int v = 0;
    f >> std::hex >> v;
    if (!f) return false;
    out = static_cast<uint16_t>(v);
    return true;
}

static bool read_sysfs_dec(const std::filesystem::path &p, uint8_t &out) {
    std::ifstream f(p);
    if (!f) return false;
    unsigned int v = 0;
    f >> std::dec >> v;
    if (!f) return false;
    out = static_cast<uint8_t>(v);
    return true;
}

// Resolve /dev/videoX -> sysfs USB parent (vid, pid, busnum, devnum)
static UsbId find_usb_for_v4l2(const std::string &dev_path) {
    UsbId id{};
    std::string base = std::filesystem::path(dev_path).filename().string();
    std::error_code ec;
    auto sys = std::filesystem::canonical(std::filesystem::path("/sys/class/video4linux") / base / "device", ec);
    if (ec) return id;
    for (int depth = 0; depth < 4; ++depth) {
        uint16_t vid = 0, pid = 0;
        uint8_t bus = 0, addr = 0;
        if (read_sysfs_hex(sys / "idVendor", vid) &&
            read_sysfs_hex(sys / "idProduct", pid) &&
            read_sysfs_dec(sys / "busnum", bus) &&
            read_sysfs_dec(sys / "devnum", addr)) {
            id = { vid, pid, bus, addr, true };
            return id;
        }
        if (!sys.has_parent_path() || sys == sys.parent_path()) break;
        sys = sys.parent_path();
    }
    return id;
}

static bool is_supported_ms213x(uint16_t vid, uint16_t pid, bool &is_ms213xs) {
    if (vid != 0x345f) return false;
    if (pid == 0x2130 || pid == 0x2131) { is_ms213xs = false; return true; }
    if (pid == 0x2132 || pid == 0x2133) { is_ms213xs = true;  return true; }
    return false;
}

static int hid_set(libusb_device_handle *h, uint8_t hid_if, bool is_s, const uint8_t *data, size_t len) {
    uint8_t tmp[65];
    const uint8_t *buf = data;
    size_t tlen = len;
    if (is_s) {
        tmp[0] = 0x01;
        std::memcpy(tmp + 1, data, len);
        buf = tmp;
        tlen = len + 1;
    }
    return libusb_control_transfer(h,
        LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_OUT,
        0x09, (3 << 8) | 0x01, hid_if, const_cast<unsigned char *>(buf), static_cast<uint16_t>(tlen), 300);
}

static int hid_get(libusb_device_handle *h, uint8_t hid_if, bool is_s, uint8_t *data, size_t len) {
    uint8_t tmp[64];
    uint8_t *buf = is_s ? tmp : data;
    size_t tlen = is_s ? 64 : len;
    int r = libusb_control_transfer(h,
        LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_IN,
        0x01, (3 << 8) | 0x01, hid_if, buf, static_cast<uint16_t>(tlen), 300);
    if (r >= 0 && is_s) std::memcpy(data, tmp + 1, len);
    return r;
}

static int read_reg(libusb_device_handle *h, uint8_t hid_if, bool is_s, uint16_t addr, uint8_t &val) {
    uint8_t cmd[8] = { 0xb5, static_cast<uint8_t>(addr >> 8), static_cast<uint8_t>(addr & 0xff) };
    uint8_t resp[8] = {};
    int r = hid_set(h, hid_if, is_s, cmd, sizeof(cmd));
    if (r < 0) return r;
    r = hid_get(h, hid_if, is_s, resp, sizeof(resp));
    if (r < 0) return r;
    val = resp[3];
    return 0;
}

static int write_reg(libusb_device_handle *h, uint8_t hid_if, bool is_s, uint16_t addr, uint8_t val) {
    uint8_t cmd[8] = { 0xb6, static_cast<uint8_t>(addr >> 8), static_cast<uint8_t>(addr & 0xff), val };
    return hid_set(h, hid_if, is_s, cmd, sizeof(cmd));
}

static int read_u16le(libusb_device_handle *h, uint8_t hid_if, bool is_s, uint16_t addr, uint16_t &val) {
    uint8_t lo = 0, hi = 0;
    int r = read_reg(h, hid_if, is_s, addr, lo);
    if (r < 0) return r;
    r = read_reg(h, hid_if, is_s, static_cast<uint16_t>(addr + 1), hi);
    if (r < 0) return r;
    val = static_cast<uint16_t>(lo | (hi << 8));
    return 0;
}

static int write_u16le(libusb_device_handle *h, uint8_t hid_if, bool is_s, uint16_t addr, uint16_t val) {
    int r = write_reg(h, hid_if, is_s, addr, static_cast<uint8_t>(val & 0xff));
    if (r < 0) return r;
    return write_reg(h, hid_if, is_s, static_cast<uint16_t>(addr + 1), static_cast<uint8_t>(val >> 8));
}

// Apply low-latency MS2130 register tweaks over HID IF 4 (non-fatal on error or non-MS2130 devices).
static bool tune_for_v4l2(const std::string &v4l2_path) {
    UsbId id = find_usb_for_v4l2(v4l2_path);
    bool is_s = false;
    if (!id.valid || !is_supported_ms213x(id.vid, id.pid, is_s)) return false;

    libusb_context *ctx = nullptr;
    if (libusb_init(&ctx) < 0) return false;

    libusb_device **list = nullptr;
    ssize_t cnt = libusb_get_device_list(ctx, &list);
    libusb_device_handle *h = nullptr;
    int open_err = 0;

    for (ssize_t i = 0; i < cnt; ++i) {
        if (libusb_get_bus_number(list[i]) == id.bus && libusb_get_device_address(list[i]) == id.addr) {
            open_err = libusb_open(list[i], &h);
            break;
        }
    }
    if (list) libusb_free_device_list(list, 1);

    if (!h) {
        std::cerr << "MS2130 low-latency tune skipped (" << libusb_strerror(open_err)
                  << "; install udev rule for 345f:* to enable)\n";
        libusb_exit(ctx);
        return false;
    }

    // open-ms2130 firmware already runs in native single-buffer low-latency mode with
    // dynamic input frame-rate matching and auto-bypass UVC BCSH; don't overwrite its timing.
    libusb_device_descriptor ddesc{};
    if (libusb_get_device_descriptor(libusb_get_device(h), &ddesc) == 0 && ddesc.iProduct != 0) {
        unsigned char prod[64]{};
        int plen = libusb_get_string_descriptor_ascii(h, ddesc.iProduct, prod, sizeof(prod) - 1);
        if (plen >= 11 && std::memcmp(prod, "open-ms2130", 11) == 0) {
            std::cerr << "open-ms2130 firmware detected (native low-latency & frame-rate lock active)\n";
            libusb_close(h);
            libusb_exit(ctx);
            return true;
        }
    }

    const uint8_t hid_if = 4;
    if (libusb_kernel_driver_active(h, hid_if) == 1) {
        libusb_detach_kernel_driver(h, hid_if);
    }
    int r = libusb_claim_interface(h, hid_if);
    if (r < 0) {
        std::cerr << "MS2130 low-latency tune skipped (claim_interface: " << libusb_strerror(r) << ")\n";
        libusb_close(h);
        libusb_exit(ctx);
        return false;
    }

    // 1. Force single-buffer SDRAM (saves ~1 full frame / ~17 ms at 60 Hz)
    write_reg(h, hid_if, is_s, 0xf596, 0x00);
    write_reg(h, hid_if, is_s, 0xf589, 0x0f);

    // 2. Trim unused front porch while preserving full back porch (HDE_START / VDE_START)
    uint16_t hde_end = 0, vde_end = 0, cur_htot = 0, cur_vtot = 0;
    bool timing_ok = false;
    if (read_u16le(h, hid_if, is_s, 0xf630, hde_end) == 0 &&
        read_u16le(h, hid_if, is_s, 0xf634, vde_end) == 0 &&
        read_u16le(h, hid_if, is_s, 0xf622, cur_htot) == 0 &&
        read_u16le(h, hid_if, is_s, 0xf624, cur_vtot) == 0 &&
        hde_end >= 640 && hde_end <= 4096 &&
        vde_end >= 480 && vde_end <= 2160) {
        uint16_t new_htot = static_cast<uint16_t>(hde_end + 16);
        uint16_t new_vtot = static_cast<uint16_t>(vde_end + 4);
        if (new_htot < cur_htot && new_vtot < cur_vtot) {
            write_u16le(h, hid_if, is_s, 0xf622, new_htot);
            write_u16le(h, hid_if, is_s, 0xf624, new_vtot);
            write_reg(h, hid_if, is_s, 0xf620, 0x01);
            cur_htot = new_htot;
            cur_vtot = new_vtot;
            timing_ok = true;
        }
    }

    // 3. Disable artificial sharpening & luma/chroma range-lift
    write_reg(h, hid_if, is_s, 0xf6b0, 0x00);
    write_reg(h, hid_if, is_s, 0xf6be, 0x11);
    write_reg(h, hid_if, is_s, 0xf6bf, 0x11);

    std::cerr << "MS2130 low-latency tuned (single-buffer SDRAM, bypass post-proc";
    if (timing_ok) std::cerr << ", output tot=" << cur_htot << 'x' << cur_vtot;
    std::cerr << ")\n";

    libusb_release_interface(h, hid_if);
    libusb_close(h);
    libusb_exit(ctx);
    return true;
}

} // namespace ms2130
#endif
