#pragma once
#include <SDL.h>
#ifdef _WIN32
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

// Pluggable low-latency KVM input passthrough backends:
//  1. UDP network backend (udp://host[:port], default port 5909) for kvm_agent.py on Linux/Windows
//  2. CH9329 USB-to-HID serial dongle (serial:///dev/ttyUSB0[@baud] or serial://COM3[@baud], default
//     9600) for BIOS-level KVM

struct KvmBackend {
    virtual ~KvmBackend() = default;
    virtual void send_key(uint16_t hid_scancode, bool down) = 0;
    virtual void send_mouse_rel(int16_t dx, int16_t dy, int8_t wheel_y, int8_t wheel_x) = 0;
    virtual void send_mouse_abs(uint16_t x, uint16_t y) = 0;
    virtual void send_mouse_btn(uint8_t button, bool down) = 0;
    virtual void release_all() = 0;
    virtual std::string describe() const = 0;
};

// Fixed 10-byte big-endian UDP packet format:
//   [0..1] = 'L', 'K'
//   [2]    = protocol version (1)
//   [3]    = packet type (1=key, 2=mouse_rel, 3=mouse_btn, 4=mouse_abs, 5=release_all)
//   [4..9] = payload
enum KvmPacketType : uint8_t {
    KVM_PKT_KEY = 1,
    KVM_PKT_MOUSE_REL = 2,
    KVM_PKT_MOUSE_BTN = 3,
    KVM_PKT_MOUSE_ABS = 4,
    KVM_PKT_RELEASE_ALL = 5,
};

inline std::array<uint8_t, 10> kvm_encode_key(uint16_t hid_scancode, bool down) {
    return {'L', 'K', 1, KVM_PKT_KEY,
            uint8_t((hid_scancode >> 8) & 0xff), uint8_t(hid_scancode & 0xff),
            uint8_t(down ? 1 : 0), 0, 0, 0};
}

inline std::array<uint8_t, 10> kvm_encode_mouse_rel(int16_t dx, int16_t dy, int8_t wheel_y, int8_t wheel_x) {
    uint16_t ux = static_cast<uint16_t>(dx);
    uint16_t uy = static_cast<uint16_t>(dy);
    return {'L', 'K', 1, KVM_PKT_MOUSE_REL,
            uint8_t((ux >> 8) & 0xff), uint8_t(ux & 0xff),
            uint8_t((uy >> 8) & 0xff), uint8_t(uy & 0xff),
            static_cast<uint8_t>(wheel_y), static_cast<uint8_t>(wheel_x)};
}

inline std::array<uint8_t, 10> kvm_encode_mouse_btn(uint8_t button, bool down) {
    return {'L', 'K', 1, KVM_PKT_MOUSE_BTN, button, uint8_t(down ? 1 : 0), 0, 0, 0, 0};
}

inline std::array<uint8_t, 10> kvm_encode_mouse_abs(uint16_t x, uint16_t y) {
    return {'L', 'K', 1, KVM_PKT_MOUSE_ABS,
            uint8_t((x >> 8) & 0xff), uint8_t(x & 0xff),
            uint8_t((y >> 8) & 0xff), uint8_t(y & 0xff), 0, 0};
}

inline std::array<uint8_t, 10> kvm_encode_release_all() {
    return {'L', 'K', 1, KVM_PKT_RELEASE_ALL, 0, 0, 0, 0, 0, 0};
}

#ifdef _WIN32
using kvm_socket = SOCKET;
static const kvm_socket kvm_no_socket = INVALID_SOCKET;
static inline void kvm_close_socket(kvm_socket s) { closesocket(s); }
#else
using kvm_socket = int;
static const kvm_socket kvm_no_socket = -1;
static inline void kvm_close_socket(kvm_socket s) { close(s); }
#endif

struct UdpKvmBackend : KvmBackend {
    kvm_socket sock = kvm_no_socket;
    std::string target;

    UdpKvmBackend(const std::string &host, const std::string &port) : target("udp://" + host + ":" + port) {
#ifdef _WIN32
        static const bool winsock = [] { WSADATA wsa; return WSAStartup(MAKEWORD(2, 2), &wsa) == 0; }();
        if (!winsock) throw std::runtime_error("Winsock initialisation failed");
#endif
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo *res = nullptr;
        int err = getaddrinfo(host.c_str(), port.c_str(), &hints, &res);
        if (err != 0 || !res) {
            throw std::runtime_error("Cannot resolve KVM host " + host + ":" + port + ": " + gai_strerror(err));
        }
        for (addrinfo *p = res; p; p = p->ai_next) {
#ifdef _WIN32
            kvm_socket fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
            if (fd == kvm_no_socket) continue;
            u_long nonblocking = 1;
            ioctlsocket(fd, FIONBIO, &nonblocking);
#else
            kvm_socket fd = socket(p->ai_family, p->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, p->ai_protocol);
            if (fd < 0) continue;
#endif
            if (connect(fd, p->ai_addr, int(p->ai_addrlen)) == 0) {
                sock = fd;
                break;
            }
            kvm_close_socket(fd);
        }
        freeaddrinfo(res);
        if (sock == kvm_no_socket) {
            throw std::runtime_error("Cannot connect KVM UDP socket to " + host + ":" + port);
        }
    }

    ~UdpKvmBackend() override {
        if (sock != kvm_no_socket) {
            release_all();
            kvm_close_socket(sock);
        }
    }

    void emit(const std::array<uint8_t, 10> &pkt) {
        if (sock == kvm_no_socket) return;
#ifdef _WIN32
        (void)::send(sock, reinterpret_cast<const char *>(pkt.data()), int(pkt.size()), 0);
#else
        (void)::send(sock, pkt.data(), pkt.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
#endif
    }

    void send_key(uint16_t hid_scancode, bool down) override { emit(kvm_encode_key(hid_scancode, down)); }
    void send_mouse_rel(int16_t dx, int16_t dy, int8_t wheel_y, int8_t wheel_x) override { emit(kvm_encode_mouse_rel(dx, dy, wheel_y, wheel_x)); }
    void send_mouse_abs(uint16_t x, uint16_t y) override { emit(kvm_encode_mouse_abs(x, y)); }
    void send_mouse_btn(uint8_t button, bool down) override { emit(kvm_encode_mouse_btn(button, down)); }
    void release_all() override { emit(kvm_encode_release_all()); }
    std::string describe() const override { return target; }
};

// CH9329 serial framing helpers (exposed for unit testing).
inline std::vector<uint8_t> ch9329_frame(uint8_t cmd, const std::vector<uint8_t> &data) {
    std::vector<uint8_t> out;
    out.reserve(6 + data.size());
    out.push_back(0x57);
    out.push_back(0xAB);
    out.push_back(0x00); // address
    out.push_back(cmd);
    out.push_back(uint8_t(data.size()));
    out.insert(out.end(), data.begin(), data.end());
    uint8_t sum = 0;
    for (uint8_t b : out) sum = uint8_t(sum + b);
    out.push_back(sum);
    return out;
}

inline uint8_t ch9329_modifier_bit(uint16_t hid_scancode) {
    if (hid_scancode >= 224 && hid_scancode <= 231) return uint8_t(1u << (hid_scancode - 224));
    return 0;
}

struct Ch9329KvmBackend : KvmBackend {
    std::string target;
    uint8_t modifiers = 0;
    std::array<uint8_t, 6> keys{};
    uint8_t mouse_buttons = 0;
#ifdef _WIN32
    // A COM port write lasts until the bytes are on the wire (~1 ms per byte at 9600 baud), so a
    // writer thread sends the frames and the render loop never waits for the UART.
    HANDLE port = INVALID_HANDLE_VALUE;
    std::thread writer;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::vector<uint8_t>> pending;
    bool closing = false;

    Ch9329KvmBackend(const std::string &device, int baud) : target("serial://" + device + "@" + std::to_string(baud)) {
        if (baud != 9600 && baud != 19200 && baud != 38400 && baud != 57600 && baud != 115200)
            throw std::runtime_error("Unsupported CH9329 baud rate: " + std::to_string(baud));
        std::string name = device.rfind("\\\\.\\", 0) == 0 ? device : "\\\\.\\" + device;
        port = CreateFileW(win::wide(name).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (port == INVALID_HANDLE_VALUE)
            throw std::runtime_error("Cannot open KVM serial device " + device + ": " + win::error_text(GetLastError()));
        DCB dcb{};
        dcb.DCBlength = sizeof(dcb);
        bool ok = GetCommState(port, &dcb);
        if (ok) {
            dcb.BaudRate = DWORD(baud);
            dcb.ByteSize = 8;
            dcb.Parity = NOPARITY;
            dcb.StopBits = ONESTOPBIT;
            dcb.fBinary = TRUE;
            dcb.fParity = FALSE;
            dcb.fOutxCtsFlow = dcb.fOutxDsrFlow = FALSE;
            dcb.fDtrControl = DTR_CONTROL_ENABLE;
            dcb.fRtsControl = RTS_CONTROL_ENABLE;
            dcb.fOutX = dcb.fInX = FALSE;
            ok = SetCommState(port, &dcb);
        }
        COMMTIMEOUTS t{};
        t.WriteTotalTimeoutConstant = 200;
        if (!ok || !SetCommTimeouts(port, &t)) {
            DWORD e = GetLastError();
            CloseHandle(port);
            throw std::runtime_error("Cannot configure " + device + ": " + win::error_text(e));
        }
        writer = std::thread([this] {
            std::unique_lock<std::mutex> lock(mutex);
            for (;;) {
                cv.wait(lock, [&] { return closing || !pending.empty(); });
                if (pending.empty()) return;
                auto frame = std::move(pending.front());
                pending.pop_front();
                lock.unlock();
                DWORD written = 0;
                WriteFile(port, frame.data(), DWORD(frame.size()), &written, nullptr);
                lock.lock();
            }
        });
    }

    ~Ch9329KvmBackend() override {
        release_all();
        { std::lock_guard<std::mutex> lock(mutex); closing = true; }
        cv.notify_all();
        if (writer.joinable()) writer.join();
        CloseHandle(port);
    }

    void write_frame(uint8_t cmd, const std::vector<uint8_t> &data) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (pending.size() >= 256) pending.pop_front(); // a stalled port must not grow a backlog
            pending.push_back(ch9329_frame(cmd, data));
        }
        cv.notify_one();
    }
#else
    int fd = -1;

    static speed_t to_baud(int baud) {
        switch (baud) {
            case 9600: return B9600;
            case 19200: return B19200;
            case 38400: return B38400;
            case 57600: return B57600;
            case 115200: return B115200;
            default: throw std::runtime_error("Unsupported CH9329 baud rate: " + std::to_string(baud));
        }
    }

    Ch9329KvmBackend(const std::string &device, int baud) : target("serial://" + device + "@" + std::to_string(baud)) {
        speed_t speed = to_baud(baud);
        fd = open(device.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) throw std::runtime_error("Cannot open KVM serial device " + device + ": " + strerror(errno));
        termios tio{};
        if (tcgetattr(fd, &tio) != 0) {
            int e = errno; close(fd); fd = -1;
            throw std::runtime_error("tcgetattr failed on " + device + ": " + strerror(e));
        }
        cfmakeraw(&tio);
        cfsetispeed(&tio, speed);
        cfsetospeed(&tio, speed);
        tio.c_cflag |= (CLOCAL | CREAD);
        tio.c_cflag &= ~CRTSCTS;
        if (tcsetattr(fd, TCSANOW, &tio) != 0) {
            int e = errno; close(fd); fd = -1;
            throw std::runtime_error("tcsetattr failed on " + device + ": " + strerror(e));
        }
    }

    ~Ch9329KvmBackend() override {
        if (fd >= 0) {
            release_all();
            close(fd);
        }
    }

    void write_frame(uint8_t cmd, const std::vector<uint8_t> &data) {
        if (fd < 0) return;
        auto frame = ch9329_frame(cmd, data);
        (void)::write(fd, frame.data(), frame.size());
    }
#endif

    void flush_keyboard() {
        write_frame(0x02, {modifiers, 0x00, keys[0], keys[1], keys[2], keys[3], keys[4], keys[5]});
    }

    void send_key(uint16_t hid_scancode, bool down) override {
        uint8_t mod = ch9329_modifier_bit(hid_scancode);
        if (mod) {
            if (down) modifiers |= mod;
            else modifiers &= uint8_t(~mod);
            flush_keyboard();
            return;
        }
        if (hid_scancode == 0 || hid_scancode > 231) return;
        uint8_t code = uint8_t(hid_scancode);
        if (down) {
            if (std::find(keys.begin(), keys.end(), code) == keys.end()) {
                auto slot = std::find(keys.begin(), keys.end(), uint8_t(0));
                if (slot != keys.end()) *slot = code;
            }
        } else {
            for (auto &k : keys) if (k == code) k = 0;
        }
        flush_keyboard();
    }

    void send_mouse_rel(int16_t dx, int16_t dy, int8_t wheel_y, int8_t /*wheel_x*/) override {
        int rx = dx, ry = dy;
        int8_t w = wheel_y;
        do {
            int8_t sx = int8_t(std::clamp(rx, -127, 127));
            int8_t sy = int8_t(std::clamp(ry, -127, 127));
            write_frame(0x05, {0x01, mouse_buttons, static_cast<uint8_t>(sx), static_cast<uint8_t>(sy), static_cast<uint8_t>(w)});
            rx -= sx; ry -= sy; w = 0;
        } while (rx != 0 || ry != 0);
    }

    void send_mouse_abs(uint16_t x, uint16_t y) override {
        uint16_t ax = uint16_t((uint32_t(x) * 4095u) / 65535u);
        uint16_t ay = uint16_t((uint32_t(y) * 4095u) / 65535u);
        write_frame(0x04, {0x02, mouse_buttons,
                           uint8_t(ax & 0xff), uint8_t((ax >> 8) & 0xff),
                           uint8_t(ay & 0xff), uint8_t((ay >> 8) & 0xff), 0x00});
    }

    void send_mouse_btn(uint8_t button, bool down) override {
        uint8_t bit = 0;
        if (button == 1) bit = 0x01;      // left
        else if (button == 2) bit = 0x02; // right
        else if (button == 3) bit = 0x04; // middle
        if (!bit) return;
        if (down) mouse_buttons |= bit;
        else mouse_buttons &= uint8_t(~bit);
        write_frame(0x05, {0x01, mouse_buttons, 0, 0, 0});
    }

    void release_all() override {
        modifiers = 0;
        keys.fill(0);
        mouse_buttons = 0;
        flush_keyboard();
        write_frame(0x05, {0x01, 0x00, 0, 0, 0});
    }

    std::string describe() const override { return target; }
};

struct KvmSpec {
    std::string kind;   // "udp" or "serial"
    std::string target; // host or device path
    std::string port;   // UDP port (default "5909")
    int baud = 9600;    // serial baud rate
};

inline KvmSpec parse_kvm_spec(const std::string &spec) {
    if (spec.empty()) throw std::runtime_error("Empty --kvm target");
    KvmSpec out;
    // Bare Windows port names (COM3, COM3@115200) are serial targets too.
    bool com = spec.size() > 3 && (spec[0] == 'C' || spec[0] == 'c') && (spec[1] == 'O' || spec[1] == 'o') &&
               (spec[2] == 'M' || spec[2] == 'm') && std::isdigit(static_cast<unsigned char>(spec[3]));
    if (spec.rfind("serial://", 0) == 0 || spec.rfind("/dev/", 0) == 0 || com) {
        out.kind = "serial";
        std::string rest = spec.rfind("serial://", 0) == 0 ? spec.substr(9) : spec;
        auto at = rest.find('@');
        if (at != std::string::npos) {
            out.target = rest.substr(0, at);
            std::string b = rest.substr(at + 1);
            size_t used = 0;
            out.baud = std::stoi(b, &used);
            if (used != b.size() || out.baud <= 0) throw std::runtime_error("Invalid serial baud rate in --kvm: " + spec);
        } else {
            out.target = rest;
        }
        if (out.target.empty()) throw std::runtime_error("Missing serial device path in --kvm");
        return out;
    }
    out.kind = "udp";
    std::string rest = spec.rfind("udp://", 0) == 0 ? spec.substr(6) : spec;
    if (rest.empty()) throw std::runtime_error("Missing host in --kvm");
    if (rest.front() == '[') {
        auto close = rest.find(']');
        if (close == std::string::npos) throw std::runtime_error("Invalid IPv6 host in --kvm: " + spec);
        out.target = rest.substr(1, close - 1);
        if (close + 1 < rest.size()) {
            if (rest[close + 1] != ':') throw std::runtime_error("Invalid port separator in --kvm: " + spec);
            out.port = rest.substr(close + 2);
        } else {
            out.port = "5909";
        }
    } else {
        auto colon = rest.rfind(':');
        if (colon != std::string::npos) {
            out.target = rest.substr(0, colon);
            out.port = rest.substr(colon + 1);
        } else {
            out.target = rest;
            out.port = "5909";
        }
    }
    if (out.target.empty() || out.port.empty()) throw std::runtime_error("Invalid KVM UDP target: " + spec);
    return out;
}

inline std::unique_ptr<KvmBackend> create_kvm_backend(const std::string &spec) {
    KvmSpec s = parse_kvm_spec(spec);
    if (s.kind == "serial") return std::make_unique<Ch9329KvmBackend>(s.target, s.baud);
    return std::make_unique<UdpKvmBackend>(s.target, s.port);
}

inline uint8_t sdl_to_kvm_button(uint8_t sdl_btn) {
    switch (sdl_btn) {
        case SDL_BUTTON_LEFT: return 1;
        case SDL_BUTTON_RIGHT: return 2;
        case SDL_BUTTON_MIDDLE: return 3;
        case SDL_BUTTON_X1: return 4;
        case SDL_BUTTON_X2: return 5;
        default: return 0;
    }
}
