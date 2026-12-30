#pragma once
// Linux capture backend: V4L2 with two memory-mapped buffers, newest finished frame only.
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

static_assert(PIX_FMT_YUYV == V4L2_PIX_FMT_YUYV && PIX_FMT_UYVY == V4L2_PIX_FMT_UYVY &&
              PIX_FMT_NV12 == V4L2_PIX_FMT_NV12 && PIX_FMT_MJPEG == V4L2_PIX_FMT_MJPEG, "FourCC mismatch");

static int ctl(int fd, unsigned long op, void *arg) {
    int r; do { r = ioctl(fd, op, arg); } while (r < 0 && errno == EINTR && !stopped);
    return r;
}
static std::vector<Mode> modes(int fd) {
    std::vector<Mode> out;
    for (v4l2_fmtdesc f{}; ; ++f.index) {
        f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ctl(fd, VIDIOC_ENUM_FMT, &f) < 0) break;
        if (!supported(f.pixelformat)) continue;
        for (v4l2_frmsizeenum sz{}; ; ++sz.index) {
            sz.pixel_format = f.pixelformat;
            if (ctl(fd, VIDIOC_ENUM_FRAMESIZES, &sz) < 0) break;
            std::vector<std::pair<uint32_t,uint32_t>> sizes;
            if (sz.type == V4L2_FRMSIZE_TYPE_DISCRETE) sizes.emplace_back(sz.discrete.width, sz.discrete.height);
            else {
                auto align = [](uint32_t v, uint32_t lo, uint32_t hi, uint32_t step) {
                    v = std::clamp(v, lo, hi); return lo + ((v-lo) / std::max(1u,step)) * std::max(1u,step);
                };
                for (auto [w,h] : {std::pair{1280u,720u}, {1920u,1080u}, {640u,480u}})
                    sizes.emplace_back(align(w,sz.stepwise.min_width,sz.stepwise.max_width,sz.stepwise.step_width),
                                       align(h,sz.stepwise.min_height,sz.stepwise.max_height,sz.stepwise.step_height));
            }
            for (auto [w,h] : sizes) {
                bool found = false;
                for (v4l2_frmivalenum iv{}; ; ++iv.index) {
                    iv.pixel_format=f.pixelformat; iv.width=w; iv.height=h;
                    if (ctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &iv) < 0) break;
                    auto t = iv.type == V4L2_FRMIVAL_TYPE_DISCRETE ? iv.discrete : iv.stepwise.min;
                    if (t.numerator && t.denominator) {
                        out.push_back({f.pixelformat,w,h,t.numerator,t.denominator}); found=true;
                    }
                    if (iv.type != V4L2_FRMIVAL_TYPE_DISCRETE) break;
                }
                // Some drivers do not implement interval enumeration; S_PARM will negotiate.
                if (!found) out.push_back({f.pixelformat,w,h,1,60});
            }
            if (sz.type != V4L2_FRMSIZE_TYPE_DISCRETE) break;
        }
    }
    return out;
}
// want, when given, picks devices by path and name before their modes are queried.
static std::vector<Device> devices(const DeviceFilter &want = {}) {
    std::vector<Device> out;
    std::error_code ec;
    for (auto &e : std::filesystem::directory_iterator("/dev",ec)) {
        if (e.path().filename().string().rfind("video",0)!=0) continue;
        int fd=open(e.path().c_str(),O_RDWR|O_NONBLOCK|O_CLOEXEC);
        if (fd<0) continue;
        v4l2_capability c{};
        if (ctl(fd,VIDIOC_QUERYCAP,&c)==0) {
            uint32_t caps=(c.capabilities & V4L2_CAP_DEVICE_CAPS) ? c.device_caps : c.capabilities;
            if ((caps & V4L2_CAP_VIDEO_CAPTURE) && (caps & V4L2_CAP_STREAMING) &&
                (!want || want(e.path().string(),reinterpret_cast<char*>(c.card))))
                out.push_back({e.path().string(),reinterpret_cast<char*>(c.card),modes(fd)});
        }
        close(fd);
    }
    std::sort(out.begin(),out.end(),[](const Device&a,const Device&b){return a.path<b.path;});
    return out;
}
// A dequeued capture buffer, valid until Capture::release().
struct Frame {
    const uint8_t *data=nullptr; size_t size=0;
    bool error=false, age_valid=false; double age_ms=0;
    uint32_t index=0;
};
struct Capture {
    int fd=-1; bool streaming=false;
    struct Buffer { void *data; size_t size; };
    std::vector<Buffer> buffers;
    PixFormat fmt{};
    std::string card;
    Mode mode{};
    double fps=0;
    ~Capture() { stop(); }
    bool running() const { return fd>=0; }
    std::string buffers_text() const { return std::to_string(buffers.size())+" driver buffers"; }
    void stop() {
        if(streaming && fd>=0) { auto t=V4L2_BUF_TYPE_VIDEO_CAPTURE; ctl(fd,VIDIOC_STREAMOFF,&t); }
        streaming=false;
        for(auto b:buffers) munmap(b.data,b.size);
        buffers.clear();
        if(fd>=0) close(fd);
        fd=-1;
    }
    void start(const std::string &path,int index) {
        stop();
        try {
            fd=open(path.c_str(),O_RDWR|O_NONBLOCK|O_CLOEXEC);
            require_sys(fd>=0,"Cannot open "+path);
            v4l2_capability cap{};
            if(ctl(fd,VIDIOC_QUERYCAP,&cap)==0) card=reinterpret_cast<char*>(cap.card);
            auto ms=modes(fd);
            if(index<0) index=best_mode(ms, ms2130::is_open_fw(path));
            require(index>=0 && size_t(index)<ms.size(),"No supported capture mode. Use --probe to inspect devices.");
            auto m=ms[index];
            mode=m;
            v4l2_format f{};
            f.type=V4L2_BUF_TYPE_VIDEO_CAPTURE;
            f.fmt.pix.width=m.width; f.fmt.pix.height=m.height; f.fmt.pix.pixelformat=m.format;
            f.fmt.pix.field=V4L2_FIELD_ANY;
            require_sys(ctl(fd,VIDIOC_S_FMT,&f)==0,"Set capture format");
            require(supported(f.fmt.pix.pixelformat),"Device negotiated an unsupported format.");
            require(f.fmt.pix.width && f.fmt.pix.height && f.fmt.pix.width<=16384 && f.fmt.pix.height<=16384,"Invalid capture dimensions");
            fmt={f.fmt.pix.width,f.fmt.pix.height,f.fmt.pix.bytesperline,f.fmt.pix.pixelformat};
            v4l2_streamparm p{}; p.type=V4L2_BUF_TYPE_VIDEO_CAPTURE;
            p.parm.capture.timeperframe={m.numerator,m.denominator};
            if (ctl(fd,VIDIOC_S_PARM,&p)==0 && p.parm.capture.timeperframe.numerator)
                fps=double(p.parm.capture.timeperframe.denominator)/p.parm.capture.timeperframe.numerator;
            else fps=m.fps();
            v4l2_requestbuffers req{}; req.count=2; req.type=V4L2_BUF_TYPE_VIDEO_CAPTURE; req.memory=V4L2_MEMORY_MMAP;
            require_sys(ctl(fd,VIDIOC_REQBUFS,&req)==0,"Allocate capture buffers");
            require(req.count>=2,"Driver allocated fewer than 2 capture buffers");
            for(uint32_t i=0;i<req.count;++i) {
                v4l2_buffer b{}; b.type=req.type; b.memory=req.memory; b.index=i;
                require_sys(ctl(fd,VIDIOC_QUERYBUF,&b)==0,"Query buffer");
                void *data=mmap(nullptr,b.length,PROT_READ|PROT_WRITE,MAP_SHARED,fd,b.m.offset);
                require_sys(data!=MAP_FAILED,"Map buffer");
                buffers.push_back({data,b.length});
                queue(i);
            }
            auto t=V4L2_BUF_TYPE_VIDEO_CAPTURE;
            require_sys(ctl(fd,VIDIOC_STREAMON,&t)==0,"Start capture (is the device already in use?)");
            streaming=true;
        } catch(...) {
            stop();
            throw;
        }
    }
    void queue(uint32_t idx) {
        v4l2_buffer b{}; b.type=V4L2_BUF_TYPE_VIDEO_CAPTURE; b.memory=V4L2_MEMORY_MMAP; b.index=idx;
        require_sys(ctl(fd,VIDIOC_QBUF,&b)==0,"Return capture buffer");
    }
    bool latest(v4l2_buffer &latest,unsigned &dropped) {
        bool found=false;
        // Bounded drain: never let a fast device starve rendering or input.
        for(size_t i=0;i<buffers.size();++i) {
            v4l2_buffer b{}; b.type=V4L2_BUF_TYPE_VIDEO_CAPTURE; b.memory=V4L2_MEMORY_MMAP;
            if(ctl(fd,VIDIOC_DQBUF,&b)<0) {
                if(errno==EAGAIN) break;
                throw std::runtime_error(syserr("Read capture (device disconnected?)"));
            }
            require(b.index<buffers.size() && b.bytesused<=buffers[b.index].size,"Invalid capture buffer");
            if(found) { queue(latest.index); ++dropped; }
            latest=b; found=true;
        }
        return found;
    }
    // Wait up to timeout_ms for the newest finished frame; older finished frames count as dropped.
    // Throws when the device is lost.
    bool next(int timeout_ms,Frame &f,unsigned &dropped) {
        pollfd p{fd,POLLIN,0}; int r=poll(&p,1,timeout_ms);
        if(r<0 && errno!=EINTR) throw std::runtime_error(syserr("Wait for capture"));
        if(r<=0) return false;
        if(p.revents & (POLLERR|POLLHUP|POLLNVAL)) throw std::runtime_error("device disconnected or stopped streaming");
        if(!(p.revents & POLLIN)) return false;
        v4l2_buffer b{};
        if(!latest(b,dropped)) return false;
        double stamp=b.timestamp.tv_sec*1000.+b.timestamp.tv_usec/1000.;
        f.age_ms=now_ms()-stamp;
        f.age_valid=(b.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK)==V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC
            && stamp>0 && f.age_ms>=0 && f.age_ms<60000;
        f.error=(b.flags & V4L2_BUF_FLAG_ERROR)!=0;
        f.index=b.index; f.data=static_cast<uint8_t*>(buffers[b.index].data); f.size=b.bytesused;
        return true;
    }
    void release(Frame &f) { queue(f.index); f.data=nullptr; }
    // open-ms2130 maps the picture layout (ms2130::aspect_name) onto the UVC backlight-compensation
    // control, whose maximum says whether the card has the native one. Returns the new value, or -1 if the device has no such control.
    int next_aspect(bool open_fw) {
        v4l2_control ctrl{};
        ctrl.id=V4L2_CID_BACKLIGHT_COMPENSATION;
        if(fd<0 || ioctl(fd,VIDIOC_G_CTRL,&ctrl)!=0) return -1;
        v4l2_queryctrl range{};
        range.id=ctrl.id;
        int max=open_fw && ioctl(fd,VIDIOC_QUERYCTRL,&range)==0 ? range.maximum : 1;
        ctrl.value=ms2130::aspect_next(ctrl.value,max);
        return ioctl(fd,VIDIOC_S_CTRL,&ctrl)==0 ? ctrl.value : -1;
    }
};
static std::vector<std::string> serial_devices() {
    std::vector<std::string> out;
    std::error_code ec;
    for (auto &e : std::filesystem::directory_iterator("/dev", ec)) {
        std::string name = e.path().filename().string();
        if (name.rfind("ttyUSB", 0) == 0 || name.rfind("ttyACM", 0) == 0) {
            out.push_back(e.path().string());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}
