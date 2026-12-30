#pragma once
// Windows capture backend: Media Foundation source reader in asynchronous low-latency mode,
// native formats only (no converters). The reader callback keeps only the newest sample; an
// unconsumed older sample is released and counted as dropped, like the V4L2 drain.
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mfreadwrite.h>
#include <strmif.h>
#include <condition_variable>
#include <mutex>

namespace mf {
// MFSampleExtension_DeviceTimestamp (Windows 10 1803+): QPC capture time in 100 ns units.
static const GUID DeviceTimestamp = {0x8f3e35e7, 0x2dcd, 0x4887, {0x86, 0x22, 0x2a, 0x58, 0xba, 0xa6, 0x52, 0xb0}};

template <class T> struct Com {
    T *p = nullptr;
    Com() = default;
    Com(const Com &) = delete;
    Com &operator=(const Com &) = delete;
    ~Com() { reset(); }
    void reset() { if (p) { p->Release(); p = nullptr; } }
    T **put() { reset(); return &p; }
    T *operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

static std::string hr_text(const std::string &what, HRESULT hr) {
    std::ostringstream s;
    s << what << ": " << win::error_text(DWORD(hr)) << " (0x" << std::hex << std::setw(8) << std::setfill('0') << uint32_t(hr) << ')';
    return s.str();
}
static void check(HRESULT hr, const std::string &what) {
    if (FAILED(hr)) throw std::runtime_error(hr_text(what, hr));
}
static void startup() {
    static bool done = [] {
        // MTA on the main thread, before SDL, so reader callbacks never need a message pump.
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) throw std::runtime_error(hr_text("COM initialisation", hr));
        check(MFStartup(MF_VERSION, MFSTARTUP_FULL), "Media Foundation startup");
        return true;
    }();
    (void)done;
}
static std::string attr_string(IMFAttributes *a, const GUID &key) {
    wchar_t *w = nullptr; UINT32 n = 0;
    if (FAILED(a->GetAllocatedString(key, &w, &n))) return {};
    std::string s = win::utf8(w, int(n));
    CoTaskMemFree(w);
    return s;
}
// FOURCC-based video subtypes are {FOURCC-0000-0010-8000-00AA00389B71}.
static uint32_t pixel_format(const GUID &sub) {
    static const GUID base = {0, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
    if (sub.Data2 != base.Data2 || sub.Data3 != base.Data3 || std::memcmp(sub.Data4, base.Data4, 8) != 0) return 0;
    switch (sub.Data1) {
        case fcc('Y', 'U', 'Y', '2'): return PIX_FMT_YUYV;
        case fcc('U', 'Y', 'V', 'Y'): return PIX_FMT_UYVY;
        case fcc('N', 'V', '1', '2'): return PIX_FMT_NV12;
        case fcc('M', 'J', 'P', 'G'): return PIX_FMT_MJPEG;
        default: return 0;
    }
}
struct DeviceList {
    IMFActivate **items = nullptr;
    UINT32 count = 0;
    DeviceList() {
        startup();
        Com<IMFAttributes> a;
        check(MFCreateAttributes(a.put(), 1), "Create attributes");
        check(a->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID), "Select video capture devices");
        if (FAILED(MFEnumDeviceSources(a.p, &items, &count))) { items = nullptr; count = 0; }
    }
    ~DeviceList() {
        for (UINT32 i = 0; i < count; ++i) items[i]->Release();
        CoTaskMemFree(items);
    }
    DeviceList(const DeviceList &) = delete;
    DeviceList &operator=(const DeviceList &) = delete;
    std::string name(UINT32 i) const { return attr_string(items[i], MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME); }
    std::string link(UINT32 i) const { return attr_string(items[i], MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK); }
};
struct NativeMode { Mode mode; DWORD type_index; };
// Native media types of the source's first stream, supported formats only, duplicates removed.
static std::vector<NativeMode> native_modes(IMFMediaSource *src) {
    std::vector<NativeMode> out;
    Com<IMFPresentationDescriptor> pd;
    if (FAILED(src->CreatePresentationDescriptor(pd.put()))) return out;
    BOOL selected = FALSE;
    Com<IMFStreamDescriptor> sd;
    if (FAILED(pd->GetStreamDescriptorByIndex(0, &selected, sd.put()))) return out;
    Com<IMFMediaTypeHandler> handler;
    DWORD n = 0;
    if (FAILED(sd->GetMediaTypeHandler(handler.put())) || FAILED(handler->GetMediaTypeCount(&n))) return out;
    for (DWORD i = 0; i < n; ++i) {
        Com<IMFMediaType> t;
        GUID sub{};
        if (FAILED(handler->GetMediaTypeByIndex(i, t.put())) || FAILED(t->GetGUID(MF_MT_SUBTYPE, &sub))) continue;
        uint32_t f = pixel_format(sub);
        UINT32 w = 0, h = 0, num = 0, den = 0;
        if (!f || FAILED(MFGetAttributeSize(t.p, MF_MT_FRAME_SIZE, &w, &h)) || !w || !h) continue;
        if (FAILED(MFGetAttributeRatio(t.p, MF_MT_FRAME_RATE, &num, &den)) || !num || !den) { num = 60; den = 1; }
        Mode m{f, w, h, den, num}; // Mode keeps the frame interval (V4L2 style); MF gives the rate
        bool dup = std::any_of(out.begin(), out.end(), [&](const NativeMode &o) {
            return o.mode.format == m.format && o.mode.width == m.width && o.mode.height == m.height &&
                   uint64_t(o.mode.numerator) * m.denominator == uint64_t(m.numerator) * o.mode.denominator;
        });
        if (!dup) out.push_back({m, i});
    }
    return out;
}
// Camera activation fails with ERROR_NOT_FOUND when the program runs from a network share.
static bool exe_on_network_drive() {
    wchar_t p[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, p, MAX_PATH);
    if (n < 3) return false;
    if (p[0] == L'\\' && p[1] == L'\\') return true;
    const wchar_t root[4] = {p[0], L':', L'\\', 0};
    return p[1] == L':' && GetDriveTypeW(root) == DRIVE_REMOTE;
}
// Why a source yielded no usable modes: every native media type and the reason it was skipped.
static void explain_no_modes(IMFMediaSource *src, const std::string &name) {
    std::fprintf(stderr, "%s: no usable native media types\n", name.c_str());
    Com<IMFPresentationDescriptor> pd;
    HRESULT hr = src->CreatePresentationDescriptor(pd.put());
    if (FAILED(hr)) { std::fprintf(stderr, "  %s\n", hr_text("CreatePresentationDescriptor", hr).c_str()); return; }
    DWORD streams = 0;
    pd->GetStreamDescriptorCount(&streams);
    for (DWORD s = 0; s < streams; ++s) {
        BOOL selected = FALSE;
        Com<IMFStreamDescriptor> sd;
        Com<IMFMediaTypeHandler> handler;
        DWORD n = 0;
        if (FAILED(pd->GetStreamDescriptorByIndex(s, &selected, sd.put())) || FAILED(sd->GetMediaTypeHandler(handler.put())) ||
            FAILED(handler->GetMediaTypeCount(&n))) { std::fprintf(stderr, "  stream %lu: unreadable\n", (unsigned long)s); continue; }
        std::fprintf(stderr, "  stream %lu%s: %lu media types\n", (unsigned long)s, selected ? " (selected)" : "", (unsigned long)n);
        for (DWORD i = 0; i < n; ++i) {
            Com<IMFMediaType> t;
            GUID sub{}, major{};
            if (FAILED(handler->GetMediaTypeByIndex(i, t.put())) || FAILED(t->GetGUID(MF_MT_SUBTYPE, &sub))) {
                std::fprintf(stderr, "    #%lu: no subtype\n", (unsigned long)i); continue;
            }
            t->GetGUID(MF_MT_MAJOR_TYPE, &major);
            UINT32 w = 0, h = 0, num = 0, den = 0;
            MFGetAttributeSize(t.p, MF_MT_FRAME_SIZE, &w, &h);
            MFGetAttributeRatio(t.p, MF_MT_FRAME_RATE, &num, &den);
            char fcc[5] = {char(sub.Data1), char(sub.Data1 >> 8), char(sub.Data1 >> 16), char(sub.Data1 >> 24), 0};
            for (char &c : fcc) if (c && (c < 32 || c > 126)) c = '?';
            std::fprintf(stderr, "    #%lu: major %08lx subtype {%08lx-%04x-%04x-%02x%02x...} '%s' %ux%u %u/%u%s\n", (unsigned long)i,
                         (unsigned long)major.Data1, (unsigned long)sub.Data1, sub.Data2, sub.Data3, sub.Data4[0], sub.Data4[1], fcc,
                         w, h, num, den, pixel_format(sub) ? "" : "  (unsupported subtype)");
        }
    }
}
static std::vector<Mode> plain(const std::vector<NativeMode> &ns) {
    std::vector<Mode> out;
    for (auto &n : ns) out.push_back(n.mode);
    return out;
}

static double qpc_now_100ns() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return double(c.QuadPart / freq.QuadPart) * 1e7 + double(c.QuadPart % freq.QuadPart) * 1e7 / double(freq.QuadPart);
}

struct ReaderCallback final : IMFSourceReaderCallback {
    std::atomic<ULONG> refs{1};
    std::mutex m;
    std::condition_variable cv;
    IMFSourceReader *reader = nullptr; // not owned; the reader owns this callback
    IMFSample *latest = nullptr;
    unsigned dropped = 0;
    HRESULT error = S_OK;
    bool stopping = false, flushed = false;
    int requesting = 0; // callbacks between deciding to ReadSample and returning from it

    STDMETHODIMP QueryInterface(REFIID iid, void **out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFSourceReaderCallback)) {
            *out = static_cast<IMFSourceReaderCallback *>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs; }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG n = --refs;
        if (!n) delete this;
        return n;
    }
    ~ReaderCallback() { if (latest) latest->Release(); }
    void request() {
        {
            std::lock_guard<std::mutex> lock(m);
            if (stopping || !reader || FAILED(error)) return;
            ++requesting;
        }
        HRESULT hr = reader->ReadSample(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, nullptr, nullptr, nullptr);
        std::lock_guard<std::mutex> lock(m);
        if (FAILED(hr) && !stopping) error = hr;
        --requesting;
        cv.notify_all();
    }
    STDMETHODIMP OnReadSample(HRESULT hr, DWORD, DWORD flags, LONGLONG, IMFSample *sample) override {
        {
            std::lock_guard<std::mutex> lock(m);
            if (stopping) return S_OK;
            if (FAILED(hr)) error = hr;
            else if (flags & MF_SOURCE_READERF_ERROR) error = E_FAIL;
            else if (flags & MF_SOURCE_READERF_ENDOFSTREAM) error = MF_E_END_OF_STREAM;
            else if (sample) {
                sample->AddRef();
                if (latest) { latest->Release(); ++dropped; }
                latest = sample;
            }
            cv.notify_all();
        }
        request();
        return S_OK;
    }
    STDMETHODIMP OnFlush(DWORD) override {
        std::lock_guard<std::mutex> lock(m);
        flushed = true;
        cv.notify_all();
        return S_OK;
    }
    STDMETHODIMP OnEvent(DWORD, IMFMediaEvent *event) override {
        MediaEventType type = MEUnknown;
        HRESULT status = S_OK;
        if (!event || FAILED(event->GetType(&type))) return S_OK;
        event->GetStatus(&status);
        if (type == MEVideoCaptureDeviceRemoved || type == MEError || type == MESourceStopped) {
            std::lock_guard<std::mutex> lock(m);
            if (!stopping && SUCCEEDED(error)) error = FAILED(status) ? status : MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED;
            cv.notify_all();
        }
        return S_OK;
    }
};
} // namespace mf

// want, when given, picks devices by path and name before they are opened: activating a camera
// is slow (and turns its light on), so the reconnect loop opens only the one it lost.
static std::vector<Device> devices(const DeviceFilter &want = {}) {
    std::vector<Device> out;
    try {
        mf::DeviceList list;
        for (UINT32 i = 0; i < list.count; ++i) {
            Device d{list.link(i), list.name(i), {}};
            if (want && !want(d.path, d.name)) continue;
            mf::Com<IMFMediaSource> src;
            HRESULT hr = list.items[i]->ActivateObject(IID_PPV_ARGS(src.put()));
            if (SUCCEEDED(hr)) {
                d.ms = mf::plain(mf::native_modes(src.p));
                if (d.ms.empty()) mf::explain_no_modes(src.p, d.name);
                list.items[i]->ShutdownObject();
            } else {
                const char *hint = hr == E_ACCESSDENIED ? " (camera access for desktop apps is off in Windows privacy settings?)"
                                   : mf::exe_on_network_drive() ? " (Windows won't open cameras for a program on a network drive: copy LLMon to a local disk)"
                                   : "";
                std::fprintf(stderr, "%s: %s%s\n", d.name.c_str(), mf::hr_text("cannot open the device", hr).c_str(), hint);
            }
            if (!d.path.empty()) out.push_back(d);
        }
    } catch (const std::exception &) {}
    return out;
}

// A locked capture sample, valid until Capture::release().
struct Frame {
    const uint8_t *data = nullptr; size_t size = 0;
    bool error = false, age_valid = false; double age_ms = 0;
    IMFSample *sample = nullptr;
    IMFMediaBuffer *buffer = nullptr;
    IMF2DBuffer *buffer2d = nullptr;
};

struct Capture {
    mf::Com<IMFActivate> activate;
    mf::Com<IMFMediaSource> source;
    mf::Com<IMFSourceReader> reader;
    mf::ReaderCallback *cb = nullptr;
    PixFormat fmt{};
    std::string card, device_path;
    Mode mode{};
    double fps = 0;
    ~Capture() { stop(); }
    bool running() const { return reader.p != nullptr; }
    std::string buffers_text() const { return "Media Foundation low-latency reader"; }
    void stop() {
        if (cb) {
            {
                std::unique_lock<std::mutex> lock(cb->m);
                cb->stopping = true;
                cb->cv.wait_for(lock, std::chrono::seconds(1), [&] { return cb->requesting == 0; });
            }
            if (reader) {
                { std::lock_guard<std::mutex> lock(cb->m); cb->flushed = false; }
                if (SUCCEEDED(reader->Flush(DWORD(MF_SOURCE_READER_ALL_STREAMS)))) {
                    std::unique_lock<std::mutex> lock(cb->m);
                    cb->cv.wait_for(lock, std::chrono::seconds(1), [&] { return cb->flushed; });
                }
            }
            {
                std::lock_guard<std::mutex> lock(cb->m);
                cb->reader = nullptr;
                if (cb->latest) { cb->latest->Release(); cb->latest = nullptr; }
            }
        }
        reader.reset();
        if (source) source->Shutdown();
        source.reset();
        if (activate) activate->ShutdownObject();
        activate.reset();
        if (cb) { cb->Release(); cb = nullptr; }
    }
    // path is the device's symbolic link (as --probe lists it) or its friendly name.
    void start(const std::string &path, int index) {
        stop();
        try {
            mf::DeviceList list;
            auto lower_eq = [](std::string a, std::string b) { return lower(std::move(a)) == lower(std::move(b)); };
            UINT32 i = 0;
            for (; i < list.count; ++i) if (lower_eq(list.link(i), path)) break;
            if (i == list.count) for (i = 0; i < list.count; ++i) if (list.name(i) == path) break;
            require(i < list.count, "Cannot open " + path + ": no such video capture device");
            card = list.name(i);
            device_path = list.link(i);
            activate.p = list.items[i];
            activate->AddRef();
            HRESULT hr = activate->ActivateObject(IID_PPV_ARGS(source.put()));
            if (FAILED(hr)) throw std::runtime_error(mf::hr_text("Cannot open " + path, hr));
            auto native = mf::native_modes(source.p);
            auto ms = mf::plain(native);
            if (index < 0) index = best_mode(ms, ms2130::is_open_fw(device_path));
            require(index >= 0 && size_t(index) < ms.size(), "No supported capture mode. Use --probe to inspect devices.");
            mode = ms[index];

            cb = new mf::ReaderCallback();
            mf::Com<IMFAttributes> attrs;
            mf::check(MFCreateAttributes(attrs.put(), 4), "Create reader attributes");
            attrs->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, cb);
            attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            attrs->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, TRUE);
            mf::check(MFCreateSourceReaderFromMediaSource(source.p, attrs.p, reader.put()), "Create capture reader");
            reader->SetStreamSelection(DWORD(MF_SOURCE_READER_ALL_STREAMS), FALSE);
            mf::check(reader->SetStreamSelection(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE), "Select video stream");
            mf::Com<IMFMediaType> type;
            mf::check(reader->GetNativeMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), native[size_t(index)].type_index, type.put()),
                      "Read capture format");
            hr = reader->SetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, type.p);
            if (FAILED(hr)) throw std::runtime_error(mf::hr_text("Set capture format (is the device already in use?)", hr));
            mf::Com<IMFMediaType> cur;
            mf::check(reader->GetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), cur.put()), "Read capture format");
            GUID sub{};
            UINT32 w = 0, h = 0, num = 0, den = 0, stride = 0;
            cur->GetGUID(MF_MT_SUBTYPE, &sub);
            MFGetAttributeSize(cur.p, MF_MT_FRAME_SIZE, &w, &h);
            fmt = {w, h, 0, mf::pixel_format(sub)};
            require(supported(fmt.pixelformat), "Device negotiated an unsupported format.");
            require(w && h && w <= 16384 && h <= 16384, "Invalid capture dimensions");
            if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) && int32_t(stride) > 0) fmt.bytesperline = stride;
            fps = SUCCEEDED(MFGetAttributeRatio(cur.p, MF_MT_FRAME_RATE, &num, &den)) && num && den ? double(num) / den : mode.fps();
            cb->reader = reader.p;
            cb->request();
            std::lock_guard<std::mutex> lock(cb->m);
            if (FAILED(cb->error)) throw std::runtime_error(mf::hr_text("Start capture (is the device already in use?)", cb->error));
        } catch (...) {
            stop();
            throw;
        }
    }
    // Wait up to timeout_ms for the newest sample; samples replaced before we took them count as
    // dropped. Throws when the device is lost.
    bool next(int timeout_ms, Frame &f, unsigned &dropped) {
        IMFSample *s = nullptr;
        {
            std::unique_lock<std::mutex> lock(cb->m);
            cb->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return cb->latest || FAILED(cb->error); });
            if (FAILED(cb->error)) throw std::runtime_error(mf::hr_text("Read capture (device disconnected?)", cb->error));
            dropped += cb->dropped; cb->dropped = 0;
            s = cb->latest; cb->latest = nullptr;
        }
        if (!s) return false;
        f = Frame{};
        f.sample = s;
        UINT64 stamp = 0;
        if (SUCCEEDED(s->GetUINT64(mf::DeviceTimestamp, &stamp)) && stamp) {
            f.age_ms = (mf::qpc_now_100ns() - double(stamp)) / 1e4;
            f.age_valid = f.age_ms >= 0 && f.age_ms < 60000;
        }
        DWORD n = 0;
        HRESULT hr = s->GetBufferCount(&n);
        if (SUCCEEDED(hr)) hr = n == 1 ? s->GetBufferByIndex(0, &f.buffer) : s->ConvertToContiguousBuffer(&f.buffer);
        if (FAILED(hr) || !f.buffer) { f.error = true; return true; }
        if (fmt.pixelformat != PIX_FMT_MJPEG && SUCCEEDED(f.buffer->QueryInterface(IID_PPV_ARGS(&f.buffer2d)))) {
            BYTE *scan0 = nullptr; LONG pitch = 0;
            if (SUCCEEDED(f.buffer2d->Lock2D(&scan0, &pitch))) {
                if (pitch > 0) {
                    fmt.bytesperline = uint32_t(pitch);
                    f.data = scan0;
                    f.size = size_t(pitch) * fmt.height + (fmt.pixelformat == PIX_FMT_NV12 ? size_t(pitch) * ((fmt.height + 1) / 2) : 0);
                    return true;
                }
                f.buffer2d->Unlock2D();
            }
            f.buffer2d->Release(); f.buffer2d = nullptr;
        }
        BYTE *p = nullptr; DWORD len = 0;
        if (FAILED(f.buffer->Lock(&p, nullptr, &len))) { f.buffer->Release(); f.buffer = nullptr; f.error = true; return true; }
        if (fmt.pixelformat != PIX_FMT_MJPEG && !fmt.bytesperline)
            fmt.bytesperline = fmt.width * (fmt.pixelformat == PIX_FMT_NV12 ? 1 : 2);
        f.data = p; f.size = len;
        return true;
    }
    void release(Frame &f) {
        if (f.buffer2d) { if (f.data) f.buffer2d->Unlock2D(); f.buffer2d->Release(); }
        else if (f.buffer && f.data) f.buffer->Unlock();
        if (f.buffer) f.buffer->Release();
        if (f.sample) f.sample->Release();
        f = Frame{};
    }
    // open-ms2130 maps the picture layout (ms2130::aspect_name) onto the UVC backlight-compensation
    // control, whose maximum says whether the card has the native one. Returns the new value, or -1 if the device has no such control.
    int next_aspect(bool open_fw) {
        if (!source) return -1;
        mf::Com<IAMVideoProcAmp> amp;
        if (FAILED(source->QueryInterface(IID_PPV_ARGS(amp.put())))) return -1;
        long value = 0, flags = 0;
        if (FAILED(amp->Get(VideoProcAmp_BacklightCompensation, &value, &flags))) return -1;
        long lo = 0, hi = 1, step = 0, def = 0, caps = 0;
        if (!open_fw || FAILED(amp->GetRange(VideoProcAmp_BacklightCompensation, &lo, &hi, &step, &def, &caps))) hi = 1;
        value = ms2130::aspect_next(int(value), int(hi));
        return SUCCEEDED(amp->Set(VideoProcAmp_BacklightCompensation, value, VideoProcAmp_Flags_Manual)) ? int(value) : -1;
    }
};

static std::vector<std::string> serial_devices() {
    std::vector<std::string> out;
    HKEY key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DEVICEMAP\\SERIALCOMM", 0, KEY_READ, &key) != ERROR_SUCCESS) return out;
    for (DWORD i = 0; ; ++i) {
        wchar_t name[256], data[64];
        DWORD nlen = 256, dlen = sizeof(data), type = 0;
        LONG r = RegEnumValueW(key, i, name, &nlen, nullptr, &type, reinterpret_cast<BYTE *>(data), &dlen);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r == ERROR_SUCCESS && type == REG_SZ) out.push_back(win::utf8(data, int(wcsnlen(data, dlen / sizeof(wchar_t)))));
    }
    RegCloseKey(key);
    std::sort(out.begin(), out.end(), [](const std::string &a, const std::string &b) {
        return a.size() != b.size() ? a.size() < b.size() : a < b; // COM9 before COM10
    });
    return out;
}
