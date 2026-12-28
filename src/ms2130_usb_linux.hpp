#pragma once
// Linux USB access for ms2130.hpp: sysfs lookups behind /dev/videoN and a libusb HID transport.
#include <ctime>
#include <filesystem>
#include <fstream>

namespace ms2130 {
static inline std::filesystem::path sysfs_device(const std::string &dev_path, std::error_code &ec) {
    return std::filesystem::canonical(std::filesystem::path("/sys/class/video4linux")
                                      / std::filesystem::path(dev_path).filename() / "device", ec);
}

// USB link speed of the device behind /dev/videoX in Mbps (480 = USB 2.0 High-Speed,
// 5000+ = USB 3), or -1 if unknown. sysfs only, so it works for stock sticks and any UVC device.
static inline int usb_speed_mbps(const std::string &dev_path) {
    std::error_code ec;
    auto sys = sysfs_device(dev_path, ec);
    if (ec) return -1;
    for (int depth = 0; depth < 4; ++depth) {
        std::ifstream f(sys / "speed");
        int mbps = 0;
        if (f >> mbps && mbps > 0) return mbps;
        if (!sys.has_parent_path() || sys == sys.parent_path()) break;
        sys = sys.parent_path();
    }
    return -1;
}

// A USB string ("product", "manufacturer") of the device behind /dev/videoX, or "".
static inline std::string usb_string(const std::string &dev_path, const char *attr) {
    std::error_code ec;
    auto sys = sysfs_device(dev_path, ec);
    if (ec) return "";
    for (int depth = 0; depth < 4; ++depth) {
        std::ifstream f(sys / attr);
        std::string s;
        if (std::getline(f, s) && !s.empty()) return s;
        if (!sys.has_parent_path() || sys == sys.parent_path()) break;
        sys = sys.parent_path();
    }
    return "";
}

// USB product string ("open-ms2130" on our MS2130 build, "MS2131 Capture" on the MS2131 one), or "".
static inline std::string usb_product(const std::string &dev_path) {
    return usb_string(dev_path, "product");
}

// open-ms2130 firmware: the manufacturer string is "open-ms2130" on every board, the product
// string only on the MS2130.
static inline bool is_open_fw(const std::string &dev_path) {
    return usb_string(dev_path, "manufacturer").rfind("open-ms2130", 0) == 0
        || usb_product(dev_path).rfind("open-ms2130", 0) == 0;
}

[[maybe_unused]] static bool read_sysfs_hex(const std::filesystem::path &p, uint16_t &out) {
    std::ifstream f(p);
    if (!f) return false;
    unsigned int v = 0;
    f >> std::hex >> v;
    if (!f) return false;
    out = static_cast<uint16_t>(v);
    return true;
}

[[maybe_unused]] static bool read_sysfs_dec(const std::filesystem::path &p, uint8_t &out) {
    std::ifstream f(p);
    if (!f) return false;
    unsigned int v = 0;
    f >> std::dec >> v;
    if (!f) return false;
    out = static_cast<uint8_t>(v);
    return true;
}

// Resolve /dev/videoX -> sysfs USB parent (vid, pid, busnum, devnum)
[[maybe_unused]] static UsbId find_usb(const std::string &dev_path) {
    UsbId id{};
    std::error_code ec;
    auto sys = sysfs_device(dev_path, ec);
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
} // namespace ms2130

#ifndef LLMON_NO_LIBUSB
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
#include <libusb.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace ms2130 {
// HID interface 4 of the MS213x stick behind a /dev/videoN node, claimed through libusb.
// Another process (the launcher's settings window, open-ms2130-ctl watch) holds it only for a
// short batch, so a busy interface is waited out instead of failing.
struct Hid {
    libusb_context *ctx = nullptr;
    libusb_device_handle *h = nullptr;
    bool claimed = false;
    // The claim keeps other libusb programs out between our SET_REPORT and GET_REPORT.
    static constexpr bool shared = false;
    bool is_s = false;
    std::string err = "not an MS2130 stick";

    // The open firmware uses the same 8-byte reports on every board, including MS2130S.
    Hid(const std::string &v4l2_path, bool open_fw_only) {
        if (open_fw_only) err = "not an open-ms2130 stick";
        UsbId id = find_usb(v4l2_path);
        if (!id.valid || !is_supported_ms213x(id.vid, id.pid, is_s) || (open_fw_only && !is_open_fw(v4l2_path))) return;
        if (open_fw_only) is_s = false; // only the stock MS2130S uses 64-byte reports
        if (libusb_init(&ctx) < 0) { ctx = nullptr; err = "libusb initialisation failed"; return; }
        libusb_device **list = nullptr;
        ssize_t cnt = libusb_get_device_list(ctx, &list);
        int open_err = LIBUSB_ERROR_NO_DEVICE;
        for (ssize_t i = 0; i < cnt; ++i) {
            if (libusb_get_bus_number(list[i]) == id.bus && libusb_get_device_address(list[i]) == id.addr) {
                open_err = libusb_open(list[i], &h);
                if (open_err != 0) h = nullptr;
                break;
            }
        }
        if (list) libusb_free_device_list(list, 1);
        if (!h) {
            err = std::string("cannot open USB device: ") + libusb_strerror(static_cast<libusb_error>(open_err))
                + " (install a udev rule for 345f:*)";
            return;
        }
        libusb_set_auto_detach_kernel_driver(h, 1);
        int r = libusb_claim_interface(h, 4);
        for (int i = 0; r == LIBUSB_ERROR_BUSY && i < 20; ++i) {
            struct timespec ts = { 0, 50 * 1000000L };
            nanosleep(&ts, nullptr);
            r = libusb_claim_interface(h, 4);
        }
        claimed = r == 0;
        if (r == LIBUSB_ERROR_BUSY) err = "HID interface busy (is open-ms2130-ctl watch or ms2130_reg running?)";
        else if (r < 0) err = std::string("claim HID interface: ") + libusb_strerror(static_cast<libusb_error>(r));
    }
    ~Hid() {
        if (claimed) libusb_release_interface(h, 4);
        if (h) libusb_close(h);
        if (ctx) libusb_exit(ctx);
    }
    Hid(const Hid &) = delete;
    Hid &operator=(const Hid &) = delete;
    bool ready() const { return claimed; }

    // HID SET_REPORT / GET_REPORT (feature, report 1) on interface 4. MS213xS reports carry the
    // report ID byte and are 64 bytes long.
    int set(const uint8_t *data, size_t len, unsigned timeout_ms = 300) {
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
            0x09, (3 << 8) | 0x01, 4, const_cast<unsigned char *>(buf), static_cast<uint16_t>(tlen), timeout_ms);
    }
    int get(uint8_t *data, size_t len, unsigned timeout_ms = 300) {
        uint8_t tmp[64];
        uint8_t *buf = is_s ? tmp : data;
        size_t tlen = is_s ? 64 : len;
        int r = libusb_control_transfer(h,
            LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE | LIBUSB_ENDPOINT_IN,
            0x01, (3 << 8) | 0x01, 4, buf, static_cast<uint16_t>(tlen), timeout_ms);
        if (r >= 0 && is_s) std::memcpy(data, tmp + 1, len);
        return r;
    }
    static std::string error_text(int r) { return libusb_strerror(static_cast<libusb_error>(r)); }
    static bool gone(int r) { return r == LIBUSB_ERROR_NO_DEVICE; }
};
} // namespace ms2130
#endif
