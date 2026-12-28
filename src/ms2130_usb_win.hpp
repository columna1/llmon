#pragma once
// Windows USB access for ms2130.hpp. The capture "path" is the Media Foundation symbolic link of
// the video interface; the configuration manager walks from it to the USB device node, its hub
// port (link speed) and its HID collection (Windows' own HID driver, no WinUSB/libusb needed).
#include <cfgmgr32.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <hidclass.h>
#include <usbioctl.h>
#include <cwctype>
#include <cstdio>

namespace ms2130 {
namespace winusb {
static const DEVPROPKEY key_instance_id = {{0x78c34fc8, 0x104a, 0x4aca, {0x9e, 0xa4, 0x52, 0x4d, 0x52, 0x99, 0x6e, 0x57}}, 256};
static const DEVPROPKEY key_bus_reported_desc = {{0x540b947e, 0x8b40, 0x45bc, {0xa8, 0xa2, 0x6a, 0x0b, 0x89, 0x4c, 0xbd, 0xa2}}, 4};
static const DEVPROPKEY key_address = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 30};
static const GUID usb_hub_interface = {0xf18a0e88, 0xc30c, 0x11d0, {0x88, 0x15, 0x00, 0xa0, 0xc9, 0x06, 0xbe, 0xd8}};

static std::wstring upper(std::wstring s) {
    for (auto &c : s) c = wchar_t(std::towupper(c));
    return s;
}
static std::wstring instance_id(DEVINST dn) {
    ULONG len = 0;
    if (CM_Get_Device_ID_Size(&len, dn, 0) != CR_SUCCESS) return {};
    std::wstring id(len + 1, L'\0');
    if (CM_Get_Device_IDW(dn, id.data(), len + 1, 0) != CR_SUCCESS) return {};
    id.resize(wcsnlen(id.c_str(), id.size()));
    return id;
}
static bool node_of_interface(const std::wstring &iface, DEVINST &dn) {
    wchar_t id[MAX_DEVICE_ID_LEN + 1] = {};
    ULONG size = sizeof(id);
    DEVPROPTYPE type = 0;
    if (CM_Get_Device_Interface_PropertyW(iface.c_str(), &key_instance_id, &type, reinterpret_cast<BYTE *>(id), &size, 0) == CR_SUCCESS &&
        CM_Locate_DevNodeW(&dn, id, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS)
        return true;
    // Fallback: \\?\usb#vid_345f&pid_2130&mi_00#7&abc&0&0000#{guid}\global names the instance
    // USB\VID_345F&PID_2130&MI_00\7&ABC&0&0000.
    std::wstring s = iface;
    if (s.rfind(L"\\\\?\\", 0) == 0) s = s.substr(4);
    size_t a = s.find(L'#'), b = a == std::wstring::npos ? a : s.find(L'#', a + 1), c = b == std::wstring::npos ? b : s.find(L'#', b + 1);
    if (c == std::wstring::npos) return false;
    std::wstring inst = s.substr(0, a) + L"\\" + s.substr(a + 1, b - a - 1) + L"\\" + s.substr(b + 1, c - b - 1);
    return CM_Locate_DevNodeW(&dn, inst.data(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS;
}
// The USB device node (USB\VID_xxxx&PID_xxxx\..., not a composite device's MI_xx function)
// at or above dn.
static bool usb_device_node(DEVINST dn, DEVINST &out) {
    for (int depth = 0; depth < 5; ++depth) {
        std::wstring id = upper(instance_id(dn));
        if (id.rfind(L"USB\\VID_", 0) == 0 && id.find(L"&MI_") == std::wstring::npos) { out = dn; return true; }
        DEVINST parent = 0;
        if (CM_Get_Parent(&parent, dn, 0) != CR_SUCCESS) return false;
        dn = parent;
    }
    return false;
}
static bool usb_node_for_capture(const std::string &capture_path, DEVINST &usb) {
    DEVINST dn = 0;
    return node_of_interface(win::wide(capture_path), dn) && usb_device_node(dn, usb);
}
static std::wstring string_property(DEVINST dn, const DEVPROPKEY &key) {
    ULONG size = 0;
    DEVPROPTYPE type = 0;
    if (CM_Get_DevNode_PropertyW(dn, &key, &type, nullptr, &size, 0) != CR_BUFFER_SMALL || type != DEVPROP_TYPE_STRING) return {};
    std::wstring s(size / sizeof(wchar_t) + 1, L'\0');
    if (CM_Get_DevNode_PropertyW(dn, &key, &type, reinterpret_cast<BYTE *>(s.data()), &size, 0) != CR_SUCCESS) return {};
    s.resize(wcsnlen(s.c_str(), s.size()));
    return s;
}
struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle(HANDLE v) : h(v) {}
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    ~Handle() { if (h != INVALID_HANDLE_VALUE && h) CloseHandle(h); }
    bool ok() const { return h != INVALID_HANDLE_VALUE && h; }
};
// Device path of the stick's HID collection, interface 4 if it has several, or "".
static std::wstring hid_path(DEVINST usb) {
    GUID hid_guid;
    HidD_GetHidGuid(&hid_guid);
    HDEVINFO set = SetupDiGetClassDevsW(&hid_guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return {};
    std::wstring best;
    SP_DEVICE_INTERFACE_DATA ifd{};
    ifd.cbSize = sizeof(ifd);
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, nullptr, &hid_guid, i, &ifd); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &need, nullptr);
        if (!need) continue;
        std::vector<uint8_t> buf(need);
        auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(buf.data());
        detail->cbSize = sizeof(*detail);
        SP_DEVINFO_DATA info{};
        info.cbSize = sizeof(info);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, detail, need, nullptr, &info)) continue;
        DEVINST parent = 0;
        if (!usb_device_node(info.DevInst, parent) || parent != usb) continue;
        std::wstring path = detail->DevicePath;
        bool if4 = upper(path).find(L"&MI_04") != std::wstring::npos;
        if (best.empty() || if4) best = path;
        if (if4) break;
    }
    SetupDiDestroyDeviceInfoList(set);
    return best;
}

// Match open-ms2130-ctl's per-session mutex. Hash UTF-16 code units with ASCII case folding.
static HANDLE open_hid_mutex(const std::wstring &path) {
    uint64_t hash = 14695981039346656037ULL;
    for (wchar_t c : path) {
        if (c >= L'A' && c <= L'Z') c += L'a' - L'A';
        hash = (hash ^ c) * 1099511628211ULL;
    }
    char name[64];
    std::snprintf(name, sizeof(name), "Local\\open-ms2130-hid-%016llx", static_cast<unsigned long long>(hash));
    return CreateMutexA(nullptr, FALSE, name);
}
} // namespace winusb

static UsbId find_usb(const std::string &capture_path) {
    UsbId id{};
    DEVINST usb = 0;
    if (!winusb::usb_node_for_capture(capture_path, usb)) return id;
    std::wstring s = winusb::upper(winusb::instance_id(usb));
    unsigned vid = 0, pid = 0;
    if (swscanf(s.c_str(), L"USB\\VID_%4x&PID_%4x", &vid, &pid) != 2) return id;
    id.vid = uint16_t(vid);
    id.pid = uint16_t(pid);
    id.valid = true;
    return id;
}

// USB product string (iProduct) of the capture device ("open-ms2130" on our MS2130 build,
// "MS2131 Capture" on the MS2131 one), or "".
static inline std::string usb_product(const std::string &capture_path) {
    DEVINST usb = 0;
    if (!winusb::usb_node_for_capture(capture_path, usb)) return "";
    return win::utf8(winusb::string_property(usb, winusb::key_bus_reported_desc).c_str());
}

// USB manufacturer string (iManufacturer) of the capture device, or "". Windows keeps no device
// property for it, so the HID driver is asked (opening it without read or write access is enough).
static inline std::string usb_manufacturer(const std::string &capture_path) {
    DEVINST usb = 0;
    if (!winusb::usb_node_for_capture(capture_path, usb)) return "";
    std::wstring path = winusb::hid_path(usb);
    if (path.empty()) return "";
    winusb::Handle h(CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
    wchar_t s[128] = {};
    if (!h.ok() || !HidD_GetManufacturerString(h.h, s, sizeof(s) - sizeof(s[0]))) return "";
    return win::utf8(s);
}

// open-ms2130 firmware: the manufacturer string is "open-ms2130" on every board, the product
// string only on the MS2130.
static inline bool is_open_fw(const std::string &capture_path) {
    return usb_product(capture_path).rfind("open-ms2130", 0) == 0
        || usb_manufacturer(capture_path).rfind("open-ms2130", 0) == 0;
}

// USB link speed of the capture device in Mbps (480 = USB 2.0 High-Speed, 5000+ = USB 3), or -1
// if unknown. Asks the parent hub about the device's port.
static inline int usb_speed_mbps(const std::string &capture_path) {
    DEVINST usb = 0, hub = 0;
    if (!winusb::usb_node_for_capture(capture_path, usb) || CM_Get_Parent(&hub, usb, 0) != CR_SUCCESS) return -1;
    ULONG port = 0, size = sizeof(port);
    DEVPROPTYPE type = 0;
    if (CM_Get_DevNode_PropertyW(usb, &winusb::key_address, &type, reinterpret_cast<BYTE *>(&port), &size, 0) != CR_SUCCESS || !port)
        return -1;
    std::wstring hub_id = winusb::instance_id(hub);
    ULONG len = 0;
    if (CM_Get_Device_Interface_List_SizeW(&len, const_cast<GUID *>(&winusb::usb_hub_interface), hub_id.data(),
                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || len < 2)
        return -1;
    std::wstring list(len, L'\0');
    if (CM_Get_Device_Interface_ListW(const_cast<GUID *>(&winusb::usb_hub_interface), hub_id.data(), list.data(), len,
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || !list[0])
        return -1;
    winusb::Handle h(CreateFileW(list.c_str(), GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!h.ok()) return -1;
    DWORD got = 0;
    USB_NODE_CONNECTION_INFORMATION_EX_V2 v2{};
    v2.ConnectionIndex = port;
    v2.Length = sizeof(v2);
    v2.SupportedUsbProtocols.Usb300 = 1;
    if (DeviceIoControl(h.h, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2, &v2, sizeof(v2), &v2, sizeof(v2), &got, nullptr)) {
        if (v2.Flags.DeviceIsOperatingAtSuperSpeedPlusOrHigher) return 10000;
        if (v2.Flags.DeviceIsOperatingAtSuperSpeedOrHigher) return 5000;
    }
    std::vector<uint8_t> buf(sizeof(USB_NODE_CONNECTION_INFORMATION_EX) + 32 * sizeof(USB_PIPE_INFO));
    auto *info = reinterpret_cast<USB_NODE_CONNECTION_INFORMATION_EX *>(buf.data());
    info->ConnectionIndex = port;
    if (!DeviceIoControl(h.h, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX, info, DWORD(buf.size()), info, DWORD(buf.size()), &got, nullptr))
        return -1;
    switch (info->Speed) {
        case UsbLowSpeed: return 1;
        case UsbFullSpeed: return 12;
        case UsbHighSpeed: return 480;
        case UsbSuperSpeed: return 5000;
        default: return -1;
    }
}

// Hold the lock for the whole command or launcher batch, including SET/GET retries.
// Keep reply checks for clients that don't participate in the mutex protocol.
struct Hid {
    // Other programs can use the interface between our SET_REPORT and GET_REPORT (see hid_xfer).
    static constexpr bool shared = true;
    winusb::Handle dev, mutex;
    bool claimed = false;
    bool is_s = false;
    size_t report_len = 0;
    uint8_t report_id = 0;
    std::string err = "not an MS2130 stick";

    Hid(const std::string &capture_path, bool open_fw_only) {
        if (open_fw_only) err = "not an open-ms2130 stick";
        UsbId id = find_usb(capture_path);
        DEVINST usb = 0;
        if (!id.valid || !is_supported_ms213x(id.vid, id.pid, is_s) || (open_fw_only && !is_open_fw(capture_path)) ||
            !winusb::usb_node_for_capture(capture_path, usb))
            return;
        std::wstring path = winusb::hid_path(usb);
        if (path.empty()) { err = "no HID interface found on the stick"; return; }
        dev.h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (!dev.ok()) { err = "cannot open HID interface: " + win::error_text(GetLastError()); return; }
        PHIDP_PREPARSED_DATA pp = nullptr;
        if (HidD_GetPreparsedData(dev.h, &pp)) {
            HIDP_CAPS caps{};
            if (HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS) {
                report_len = caps.FeatureReportByteLength;
                // The first byte of a feature report is its ID (0 when the descriptor has none).
                HIDP_VALUE_CAPS vc{};
                HIDP_BUTTON_CAPS bc{};
                USHORT n = 1;
                if (caps.NumberFeatureValueCaps && HidP_GetValueCaps(HidP_Feature, &vc, &n, pp) == HIDP_STATUS_SUCCESS && n)
                    report_id = vc.ReportID;
                else if ((n = 1) && caps.NumberFeatureButtonCaps && HidP_GetButtonCaps(HidP_Feature, &bc, &n, pp) == HIDP_STATUS_SUCCESS && n)
                    report_id = bc.ReportID;
                else report_id = (open_fw_only || is_s) ? 0x01 : 0x00;
            }
            HidD_FreePreparsedData(pp);
        } else report_id = (open_fw_only || is_s) ? 0x01 : 0x00;
        // Report ID byte + payload: 8 bytes on open firmware, 64 on a stock MS2130S.
        if (report_len < 2) report_len = (is_s && !open_fw_only) ? 65 : 9;
        mutex.h = winusb::open_hid_mutex(path);
        if (!mutex.ok()) { err = "cannot create HID mutex: " + win::error_text(GetLastError()); return; }
        DWORD result = WaitForSingleObject(mutex.h, 3000);
        if (result == WAIT_OBJECT_0 || result == WAIT_ABANDONED) claimed = true;
        else if (result == WAIT_TIMEOUT) err = "HID interface busy (mutex timeout)";
        else err = "cannot acquire HID mutex: " + win::error_text(GetLastError());
    }
    ~Hid() { if (claimed) ReleaseMutex(mutex.h); }
    bool ready() const { return claimed; }

    // Returns the byte count, or -(Win32 error).
    int ioctl(DWORD code, uint8_t *buf, DWORD len, unsigned timeout_ms) {
        OVERLAPPED ov{};
        winusb::Handle ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!ev.ok()) return -int(GetLastError());
        ov.hEvent = ev.h;
        DWORD got = 0;
        BOOL ok = code == IOCTL_HID_SET_FEATURE ? DeviceIoControl(dev.h, code, buf, len, nullptr, 0, &got, &ov)
                                                 : DeviceIoControl(dev.h, code, buf, len, buf, len, &got, &ov);
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ev.h, timeout_ms) != WAIT_OBJECT_0) {
                CancelIoEx(dev.h, &ov);
                GetOverlappedResult(dev.h, &ov, &got, TRUE);
                return -int(ERROR_TIMEOUT);
            }
            ok = GetOverlappedResult(dev.h, &ov, &got, FALSE);
        }
        if (!ok) return -int(GetLastError());
        return int(code == IOCTL_HID_SET_FEATURE ? len : got);
    }
    int set(const uint8_t *data, size_t len, unsigned timeout_ms = 300) {
        std::vector<uint8_t> buf(report_len, 0);
        buf[0] = report_id;
        std::memcpy(buf.data() + 1, data, std::min(len, report_len - 1));
        return ioctl(IOCTL_HID_SET_FEATURE, buf.data(), DWORD(buf.size()), timeout_ms);
    }
    int get(uint8_t *data, size_t len, unsigned timeout_ms = 300) {
        std::vector<uint8_t> buf(report_len, 0);
        buf[0] = report_id;
        int r = ioctl(IOCTL_HID_GET_FEATURE, buf.data(), DWORD(buf.size()), timeout_ms);
        if (r >= 0) std::memcpy(data, buf.data() + 1, std::min(len, report_len - 1));
        return r;
    }
    static std::string error_text(int r) { return win::error_text(DWORD(-r)); }
    static bool gone(int r) {
        return -r == int(ERROR_DEVICE_NOT_CONNECTED) || -r == int(ERROR_FILE_NOT_FOUND) || -r == int(ERROR_BAD_COMMAND);
    }
};
} // namespace ms2130
