#include <SDL.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

static volatile sig_atomic_t stopped = 0;
static void stop(int) { stopped = 1; }
static int ctl(int fd, unsigned long op, void *arg) {
    int r; do { r = ioctl(fd, op, arg); } while (r < 0 && errno == EINTR && !stopped);
    return r;
}
static void require(bool ok, const std::string &what) {
    if (!ok) throw std::runtime_error(what);
}
static std::string syserr(const std::string &s) { return s + ": " + strerror(errno); }
static void require_sys(bool ok, const std::string &what) {
    if (!ok) throw std::runtime_error(syserr(what));
}
static double now_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static std::string fourcc(uint32_t f) {
    std::string s; for (int i=0; i<4; ++i) s += char((f >> (8*i)) & 255); return s;
}
static bool supported(uint32_t f) {
    return f == V4L2_PIX_FMT_YUYV || f == V4L2_PIX_FMT_UYVY || f == V4L2_PIX_FMT_MJPEG || f == V4L2_PIX_FMT_NV12;
}
static std::string json(const std::string &s) {
    std::ostringstream o; o << '"';
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') o << '\\' << c;
        else if (c < 32) o << "\\u" << std::hex << std::setw(4) << std::setfill('0') << int(c) << std::dec;
        else o << c;
    }
    o << '"'; return o.str();
}
#include "audio.hpp"
#include "kvm.hpp"
#include "ms2130.hpp"
struct Mode {
    uint32_t format, width, height, numerator, denominator;
    double fps() const { return double(denominator) / numerator; }
};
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
static int best_mode(const std::vector<Mode> &ms, bool open_fw = false) {
    if (open_fw) {
        for (size_t i = 0; i < ms.size(); ++i) {
            if (ms[i].width == 1920 && ms[i].height == 1080 && std::abs(ms[i].fps() - 60.0) < 1.0 && ms[i].format != V4L2_PIX_FMT_MJPEG)
                return int(i);
        }
    }
    int best=-1; double score=std::numeric_limits<double>::lowest();
    for (size_t i=0; i<ms.size(); ++i) {
        auto m=ms[i];
        // Favor cadence, then 1080p, then uncompressed transfer. Avoid >1080p (e.g. 4K) by default.
        double area=double(m.width)*m.height;
        double s=std::min(120.,m.fps())*1e8 - std::abs(area-2073600.)
            + (m.format!=V4L2_PIX_FMT_MJPEG ? 200000 : 0) - (area>2073600 ? 1e12 : 0);
        if (s>score) { score=s; best=int(i); }
    }
    return best;
}
static int find_matching_mode(const std::vector<Mode> &ms, const Mode &target) {
    int best=-1; double best_diff=std::numeric_limits<double>::max();
    for (size_t i=0; i<ms.size(); ++i) {
        const auto &m=ms[i];
        if (m.format==target.format && m.width==target.width && m.height==target.height) {
            double diff=std::abs(m.fps()-target.fps());
            if (diff<best_diff) { best_diff=diff; best=int(i); }
        }
    }
    if (best>=0) return best;
    for (size_t i=0; i<ms.size(); ++i) {
        const auto &m=ms[i];
        if (m.width==target.width && m.height==target.height) {
            double diff=std::abs(m.fps()-target.fps());
            if (diff<best_diff) { best_diff=diff; best=int(i); }
        }
    }
    return best>=0 ? best : best_mode(ms);
}
struct Device { std::string path, name; std::vector<Mode> ms; };
static std::vector<Device> devices() {
    std::vector<Device> out;
    std::error_code ec;
    for (auto &e : std::filesystem::directory_iterator("/dev",ec)) {
        if (e.path().filename().string().rfind("video",0)!=0) continue;
        int fd=open(e.path().c_str(),O_RDWR|O_NONBLOCK|O_CLOEXEC);
        if (fd<0) continue;
        v4l2_capability c{};
        if (ctl(fd,VIDIOC_QUERYCAP,&c)==0) {
            uint32_t caps=(c.capabilities & V4L2_CAP_DEVICE_CAPS) ? c.device_caps : c.capabilities;
            if ((caps & V4L2_CAP_VIDEO_CAPTURE) && (caps & V4L2_CAP_STREAMING))
                out.push_back({e.path().string(),reinterpret_cast<char*>(c.card),modes(fd)});
        }
        close(fd);
    }
    std::sort(out.begin(),out.end(),[](const Device&a,const Device&b){return a.path<b.path;});
    return out;
}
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
static void probe() {
    std::cout << "{\"devices\":["; bool first=true;
    for (auto &d : devices()) {
        if (!first) std::cout << ',';
        first=false;
        std::string product=ms2130::usb_product(d.path);
        const bool open_fw=ms2130::is_open_fw(d.path);
        std::cout << "{\"path\":" << json(d.path) << ",\"name\":" << json(d.name) << ",\"recommended\":" << best_mode(d.ms, open_fw)
            << ",\"usb_speed_mbps\":" << ms2130::usb_speed_mbps(d.path) << ",\"usb_product\":" << json(product)
            << ",\"open_ms2130\":" << (open_fw ? "true" : "false") << ",\"modes\":[";
        for (size_t i=0; i<d.ms.size(); ++i) {
            auto m=d.ms[i]; if(i) std::cout << ',';
            std::cout << "{\"index\":"<<i<<",\"width\":"<<m.width<<",\"height\":"<<m.height
                <<",\"fps\":"<<m.fps()<<",\"format\":"<<json(fourcc(m.format))<<'}';
        }
        std::cout << "]}";
    }
    std::cout << "],\"audio_devices\":[";
    auto names=audio_devices();
    for(size_t i=0;i<names.size();++i) { if(i) std::cout << ','; std::cout << json(names[i]); }
    std::cout << "],\"audio_output_devices\":[";
    auto outputs=audio_output_devices();
    for(size_t i=0;i<outputs.size();++i) { if(i) std::cout << ','; std::cout << json(outputs[i]); }
    std::cout << "],\"serial_devices\":[";
    auto serials=serial_devices();
    for(size_t i=0;i<serials.size();++i) { if(i) std::cout << ','; std::cout << json(serials[i]); }
    std::cout << "]}\n";
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
}
struct Capture {
    int fd=-1; bool streaming=false;
    struct Buffer { void *data; size_t size; };
    std::vector<Buffer> buffers;
    v4l2_format fmt{};
    std::string card;
    Mode mode{};
    double fps=0;
    ~Capture() { stop(); }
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
            fmt={};
            fmt.type=V4L2_BUF_TYPE_VIDEO_CAPTURE;
            fmt.fmt.pix.width=m.width; fmt.fmt.pix.height=m.height; fmt.fmt.pix.pixelformat=m.format;
            fmt.fmt.pix.field=V4L2_FIELD_ANY;
            require_sys(ctl(fd,VIDIOC_S_FMT,&fmt)==0,"Set capture format");
            require(supported(fmt.fmt.pix.pixelformat),"Device negotiated an unsupported format.");
            require(fmt.fmt.pix.width && fmt.fmt.pix.height && fmt.fmt.pix.width<=16384 && fmt.fmt.pix.height<=16384,"Invalid capture dimensions");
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
};
struct Viewer {
    SDL_Window *window=nullptr; SDL_Renderer *renderer=nullptr; SDL_Texture *texture=nullptr;
    AVCodecContext *codec=nullptr; AVFrame *frame=nullptr,*converted=nullptr; AVPacket *packet=nullptr;
    SwsContext *sws=nullptr;
    int tw=0,th=0; uint32_t tf=0; bool fullscreen=false,vsync=false;
    ~Viewer() {
        sws_freeContext(sws); av_packet_free(&packet); av_frame_free(&frame); av_frame_free(&converted); avcodec_free_context(&codec);
        SDL_DestroyTexture(texture); SDL_DestroyRenderer(renderer); SDL_DestroyWindow(window); SDL_Quit();
    }
    void init(bool full,bool sync,int vw,int vh) {
        require(SDL_Init(SDL_INIT_VIDEO|SDL_INIT_TIMER)==0,std::string("SDL: ")+SDL_GetError());
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY,"0");
        SDL_SetHint(SDL_HINT_RENDER_VSYNC,sync ? "1" : "0");
        SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR,"1");
        if(vw<=0 || vh<=0) { vw=1280; vh=720; }
        window=SDL_CreateWindow("LLMon",SDL_WINDOWPOS_CENTERED,SDL_WINDOWPOS_CENTERED,vw,vh,SDL_WINDOW_RESIZABLE|SDL_WINDOW_ALLOW_HIGHDPI);
        require(window,std::string("Create window: ")+SDL_GetError());
        renderer=SDL_CreateRenderer(window,-1,SDL_RENDERER_ACCELERATED);
        if(!renderer) renderer=SDL_CreateRenderer(window,-1,SDL_RENDERER_SOFTWARE);
        require(renderer,std::string("Create renderer: ")+SDL_GetError());
        fit_window(vw,vh);
        SDL_RendererInfo info{};
        if(SDL_GetRendererInfo(renderer,&info)==0) {
            const char *vdrv=SDL_GetCurrentVideoDriver();
            std::cerr << "SDL video: " << (vdrv ? vdrv : "unknown") << ", renderer: " << (info.name ? info.name : "unknown")
                      << ((info.flags & SDL_RENDERER_ACCELERATED) ? " (accelerated)" : " (software)") << '\n';
        }
        set_vsync(sync);
        if(full) toggle_fullscreen();
        SDL_SetRenderDrawColor(renderer,8,10,14,255); SDL_RenderClear(renderer); SDL_RenderPresent(renderer);
    }
    // Size the window so its drawable area is vw x vh pixels (1:1 with the video mode),
    // scaled down keeping the aspect ratio if that does not fit the display's usable area.
    void fit_window(int vw,int vh) {
        int ww=0,wh=0,dw=0,dh=0; SDL_GetWindowSize(window,&ww,&wh);
        if(SDL_GetRendererOutputSize(renderer,&dw,&dh)!=0 || ww<=0 || wh<=0 || dw<=0 || dh<=0) return;
        double tw=double(vw)*ww/dw, th=double(vh)*wh/dh; // window units per video pixel (HiDPI)
        SDL_Rect usable{};
        int display=SDL_GetWindowDisplayIndex(window);
        if(display>=0 && SDL_GetDisplayUsableBounds(display,&usable)==0 && usable.w>0 && usable.h>0) {
            int top=0,left=0,bottom=0,right=0; SDL_GetWindowBordersSize(window,&top,&left,&bottom,&right);
            double scale=std::min({1.0,double(usable.w-left-right)/tw,double(usable.h-top-bottom)/th});
            if(scale>0) { tw*=scale; th*=scale; }
        }
        int nw=std::max(1,int(std::lround(tw))), nh=std::max(1,int(std::lround(th)));
        if(nw!=ww || nh!=wh) { SDL_SetWindowSize(window,nw,nh); SDL_SetWindowPosition(window,SDL_WINDOWPOS_CENTERED,SDL_WINDOWPOS_CENTERED); }
    }
    void set_grab(bool on,bool abs_mode) {
        SDL_SetWindowGrab(window,on ? SDL_TRUE : SDL_FALSE);
        SDL_SetWindowKeyboardGrab(window,on ? SDL_TRUE : SDL_FALSE);
        SDL_SetRelativeMouseMode((on && !abs_mode) ? SDL_TRUE : SDL_FALSE);
        SDL_ShowCursor((fullscreen || on) ? SDL_DISABLE : SDL_ENABLE);
    }
    bool map_window_to_video(int mx,int my,uint16_t &ax,uint16_t &ay) const {
        if(!window || tw<=0 || th<=0) return false;
        int ww=0,wh=0; SDL_GetWindowSize(window,&ww,&wh);
        if(ww<=0 || wh<=0) return false;
        double scale=std::min(double(ww)/tw,double(wh)/th);
        double vw=tw*scale, vh=th*scale;
        double ox=(ww-vw)/2.0, oy=(wh-vh)/2.0;
        double nx=std::clamp((mx-ox)/vw,0.0,1.0);
        double ny=std::clamp((my-oy)/vh,0.0,1.0);
        ax=uint16_t(std::lround(nx*65535.0));
        ay=uint16_t(std::lround(ny*65535.0));
        return true;
    }
    void set_vsync(bool on) {
        if(SDL_RenderSetVSync(renderer,on ? 1 : 0)==0) vsync=on;
        else if(on) std::cerr << "VSync unavailable: " << SDL_GetError() << '\n';
    }
    void toggle_fullscreen() {
        bool next=!fullscreen;
        if(SDL_SetWindowFullscreen(window,next ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0)==0) fullscreen=next;
        SDL_ShowCursor(fullscreen ? SDL_DISABLE : SDL_ENABLE);
    }
    void ensure_texture(int w,int h,uint32_t f) {
        if(texture && tw==w && th==h && tf==f) return;
        SDL_DestroyTexture(texture); texture=SDL_CreateTexture(renderer,f,SDL_TEXTUREACCESS_STREAMING,w,h);
        require(texture,std::string("Create texture: ")+SDL_GetError()); tw=w; th=h; tf=f;
    }
    bool upload(const uint8_t *data,size_t size,const v4l2_pix_format &p) {
        if(p.pixelformat!=V4L2_PIX_FMT_MJPEG) {
            uint32_t f=p.pixelformat==V4L2_PIX_FMT_YUYV ? SDL_PIXELFORMAT_YUY2 : p.pixelformat==V4L2_PIX_FMT_UYVY ? SDL_PIXELFORMAT_UYVY : SDL_PIXELFORMAT_NV12;
            int pitch=p.bytesperline ? int(p.bytesperline) : int(p.width)*(f==SDL_PIXELFORMAT_NV12 ? 1 : 2);
            size_t need=size_t(pitch)*p.height;
            if(f==SDL_PIXELFORMAT_NV12) need+=size_t(pitch)*((p.height+1)/2);
            if(size<need) return false;
            SDL_SetYUVConversionMode(SDL_YUV_CONVERSION_BT601);
            ensure_texture(p.width,p.height,f);
            int r=f==SDL_PIXELFORMAT_NV12 ? SDL_UpdateNVTexture(texture,nullptr,data,pitch,data+size_t(pitch)*p.height,pitch) : SDL_UpdateTexture(texture,nullptr,data,pitch);
            require(r==0,std::string("Upload video: ")+SDL_GetError()); return true;
        }
        if(!codec) {
            codec=avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_MJPEG));
            require(codec,"MJPEG decoder unavailable"); codec->thread_count=1; codec->flags|=AV_CODEC_FLAG_LOW_DELAY;
            require(avcodec_open2(codec,codec->codec,nullptr)>=0,"Open MJPEG decoder");
            frame=av_frame_alloc(); converted=av_frame_alloc(); packet=av_packet_alloc();
            require(frame && converted && packet,"Allocate decoder frames");
        }
        // Copy into FFmpeg's padded packet storage; V4L2 buffers have no padding guarantee.
        av_packet_unref(packet);
        require(size<=INT32_MAX && av_new_packet(packet,int(size))==0,"Allocate JPEG packet");
        memcpy(packet->data,data,size);
        if(avcodec_send_packet(codec,packet)<0 || avcodec_receive_frame(codec,frame)<0) return false;
        AVFrame *src=frame;
        if(frame->format!=AV_PIX_FMT_YUV420P && frame->format!=AV_PIX_FMT_YUVJ420P) {
            AVPixelFormat dst_fmt=(frame->format==AV_PIX_FMT_YUVJ422P || frame->format==AV_PIX_FMT_YUVJ444P) ? AV_PIX_FMT_YUVJ420P : AV_PIX_FMT_YUV420P;
            if(converted->width!=frame->width || converted->height!=frame->height || converted->format!=dst_fmt) {
                av_frame_unref(converted); converted->format=dst_fmt;
                converted->width=frame->width; converted->height=frame->height;
                require(av_frame_get_buffer(converted,32)==0,"Allocate converted frame");
            }
            sws=sws_getCachedContext(sws,frame->width,frame->height,static_cast<AVPixelFormat>(frame->format),frame->width,frame->height,dst_fmt,SWS_FAST_BILINEAR,nullptr,nullptr,nullptr);
            require(sws,"Create color converter");
            sws_scale(sws,frame->data,frame->linesize,0,frame->height,converted->data,converted->linesize); src=converted;
        }
        SDL_SetYUVConversionMode(SDL_YUV_CONVERSION_BT601);
        ensure_texture(src->width,src->height,SDL_PIXELFORMAT_IYUV);
        require(SDL_UpdateYUVTexture(texture,nullptr,src->data[0],src->linesize[0],src->data[1],src->linesize[1],src->data[2],src->linesize[2])==0,SDL_GetError());
        return true;
    }
    void present() {
        if(!texture || tw<=0 || th<=0) return;
        int w=0,h=0; SDL_GetRendererOutputSize(renderer,&w,&h);
        if(w<=0 || h<=0) return;
        double scale=std::min(double(w)/tw,double(h)/th);
        SDL_Rect dst{int((w-tw*scale)/2),int((h-th*scale)/2),int(tw*scale),int(th*scale)};
        SDL_RenderClear(renderer); SDL_RenderCopy(renderer,texture,nullptr,&dst); SDL_RenderPresent(renderer);
    }
};
static void help() {
    std::cout << "LLMon — direct USB capture viewer & low-latency KVM\n"
        "Usage: llmon [--device /dev/video0] [--mode INDEX] [--fullscreen] [--vsync]\n"
        "             [--demo] [--frames COUNT] [--probe] [--help]\n"
        "             [--audio-device NAME] [--audio-output NAME] [--volume 0..100] [--no-audio] [--mute]\n"
        "             [--kvm TARGET] [--kvm-abs] [--kvm-grab] [--no-ms2130-tune]\n"
        "             [--ms2130-hid /dev/videoN]  (open-ms2130 HID passthrough for the launcher)\n"
        "F / double click: fullscreen   V: VSync   P: pillarbox/native/stretch   Esc / Q: quit\n"
        "Up / Down / mouse wheel: volume   M: mute\n"
        "KVM: --kvm udp://HOST[:5909] or --kvm serial:///dev/ttyUSB0[@9600]\n"
        "     Right Ctrl (or Ctrl+Alt+G): grab / release keyboard & mouse\n"
        "Default: two requested capture buffers, latest frame only, VSync off.\n"
        "--probe prints JSON devices, audio inputs and serial ports; --demo needs no capture device.\n";
}
int main(int argc,char **argv) {
    try {
        std::string path,audio_source,audio_sink,kvm_target; int index=-1,limit=0,volume=70;
        bool demo=false,full=false,sync=false,no_audio=false,mute=false,control=false,kvm_abs=false,kvm_start_grab=false,ms2130_tune=true;
        for(int i=1;i<argc;++i) {
            std::string a=argv[i];
            if(a=="--help") { help(); return 0; }
            else if(a=="--probe") { probe(); return 0; }
            else if(a=="--ms2130-hid" && i+1<argc) return ms2130::hid_passthrough(argv[i+1]);
            else if(a=="--demo") demo=true;
            else if(a=="--fullscreen") full=true;
            else if(a=="--vsync") sync=true;
            else if(a=="--no-audio") no_audio=true;
            else if(a=="--mute") mute=true;
            else if(a=="--control-stdin") control=true;
            else if(a=="--kvm-abs") kvm_abs=true;
            else if(a=="--kvm-grab") kvm_start_grab=true;
            else if(a=="--no-ms2130-tune") ms2130_tune=false;
            else if((a=="--device" || a=="--mode" || a=="--frames" || a=="--audio-device" || a=="--audio-output" || a=="--volume" || a=="--kvm") && i+1<argc) {
                std::string value=argv[++i];
                if(a=="--device") path=value;
                else if(a=="--audio-device") audio_source=value;
                else if(a=="--audio-output") audio_sink=value;
                else if(a=="--kvm") kvm_target=value;
                else {
                    size_t used=0; int n=std::stoi(value,&used);
                    require(used==value.size() && n>=0,"Expected a nonnegative integer for "+a);
                    if(a=="--mode") index=n;
                    else if(a=="--volume") { require(n<=100,"Volume must be between 0 and 100"); volume=n; }
                    else limit=n;
                }
            } else throw std::runtime_error("Unknown or incomplete option: "+a);
        }
        signal(SIGINT,stop); signal(SIGTERM,stop); signal(SIGPIPE,SIG_IGN);
        Capture cap;
        std::string card_name;
        Mode target_mode{};
        if(!demo) {
            if(path.empty()) {
                auto ds=devices();
                require(!ds.empty(),"No accessible V4L2 capture device. Check USB connection and device permissions; close other capture apps.");
                auto it=std::find_if(ds.begin(),ds.end(),[](const Device &d){
                    std::string s=d.name; std::transform(s.begin(),s.end(),s.begin(),[](unsigned char c){return std::tolower(c);});
                    return !d.ms.empty() && (s.find("hdmi")!=std::string::npos || s.find("capture")!=std::string::npos || s.find("uhd")!=std::string::npos);
                });
                if(it==ds.end()) it=std::find_if(ds.begin(),ds.end(),[](const Device &d){return !d.ms.empty();});
                require(it!=ds.end(),"No supported capture formats on accessible devices."); path=it->path;
            }
            cap.start(path,index);
            card_name=cap.card;
            target_mode=cap.mode;
        }
        Viewer view; view.init(full,sync,demo ? 1280 : int(cap.fmt.fmt.pix.width),demo ? 720 : int(cap.fmt.fmt.pix.height));
        std::unique_ptr<KvmBackend> kvm;
        bool kvm_grabbed=false;
        if(!kvm_target.empty()) {
            kvm=create_kvm_backend(kvm_target);
            std::cerr << "KVM: " << kvm->describe() << (kvm_abs ? " (absolute mouse)" : " (relative mouse)") << "; Right Ctrl to grab/release\n";
        }
        auto set_kvm_grab = [&](bool on) {
            if(!kvm || kvm_grabbed==on) return;
            if(!on) kvm->release_all();
            view.set_grab(on,kvm_abs);
            kvm_grabbed=on;
            if(on) SDL_SetWindowTitle(view.window,"LLMon | KVM GRABBED — Right Ctrl to release");
            else SDL_SetWindowTitle(view.window,"LLMon | KVM released — click or Right Ctrl to grab");
        };
        if(kvm && kvm_start_grab) set_kvm_grab(true);
        Audio audio; audio.ring.volume=volume; audio.ring.muted=mute;
        const std::string explicit_audio=audio_source;
        bool audio_want=!no_audio && (!demo || !explicit_audio.empty());
        bool audio_needs_reconnect=false;
        double next_audio_reconnect=0;
        if(audio_want) {
            if(audio_source.empty() && !card_name.empty())
                audio_source=match_audio(audio_devices(),card_name);
            if(audio_source.empty()) audio.error="No matching capture-card audio input. Choose an audio source in the launcher.";
            else audio.start(audio_source,audio_sink);
            if(!audio.error.empty()) std::cerr << "Audio unavailable: " << audio.error << '\n';
        }
        audio.report();
        std::string commands;
        av_log_set_level(AV_LOG_ERROR);
        double start=now_ms(),last_stats=start,last_frame=start,last_demo=0,age=0,work=0,next_reconnect=0;
        unsigned count=0,total=0,dropped=0,bad=0; bool age_valid=false,waiting=false,reconnecting=false,ms2130_tuned=false;
        int frc_restore=-1; // open-ms2130 FRC mode to put back on exit (-1 = nothing changed)
        int frc_mode=-1;    // open-ms2130 FRC mode shown in the title (2 extreme, 1 low-latency, 0 tear-free, -1 unknown)
        int frc_fast=1;     // what L goes back to from tear-free: 2 if the stick was in extreme
        int usb_mbps=-1;    // capture link speed, checked once per (re)connect; < 5000 = USB 2.0
        std::vector<uint8_t> pattern(640*360*2);
        auto begin_reconnect = [&](const std::string &reason) {
            std::cerr << "Capture lost (" << reason << "); reconnecting...\n";
            cap.stop();
            ms2130_tuned=false; frc_mode=-1; usb_mbps=-1;
            if(audio_want && audio.active()) {
                audio.close();
                audio_needs_reconnect=true;
            }
            reconnecting=true;
            waiting=true;
            next_reconnect=now_ms()+300;
            SDL_SetWindowTitle(view.window,"LLMon | Capture device disconnected — reconnecting...");
        };
        if(!demo) std::cerr << path << "  " << cap.fmt.fmt.pix.width << 'x' << cap.fmt.fmt.pix.height << ' ' << fourcc(cap.fmt.fmt.pix.pixelformat) << ' ' << cap.fps << " fps, " << cap.buffers.size() << " driver buffers\n";
        while(!stopped && (!limit || total<unsigned(limit))) {
            if(control) {
                pollfd p{STDIN_FILENO,POLLIN,0};
                if(poll(&p,1,0)>0 && (p.revents & (POLLIN|POLLHUP))) {
                    char buf[256]; ssize_t n=read(STDIN_FILENO,buf,sizeof(buf));
                    if(n<=0) control=false;
                    else {
                        commands.append(buf,size_t(n));
                        size_t newline;
                        while((newline=commands.find('\n'))!=std::string::npos) {
                            audio.command(commands.substr(0,newline)); commands.erase(0,newline+1);
                        }
                        if(commands.size()>1024) commands.clear();
                    }
                }
            }
            SDL_Event e;
            while(SDL_PollEvent(&e)) {
                if(e.type==SDL_QUIT) stopped=1;
                if(e.type==SDL_AUDIODEVICEREMOVED && (e.adevice.which==audio.input || e.adevice.which==audio.output)) {
                    audio.close();
                    if(audio_want) {
                        audio_needs_reconnect=true;
                        next_audio_reconnect=now_ms()+1000;
                        audio.error="Audio device disconnected; reconnecting...";
                    } else {
                        audio.error="Audio device disconnected.";
                    }
                    std::cerr << "Audio unavailable: " << audio.error << '\n';
                }
                if(e.type==SDL_WINDOWEVENT && e.window.event==SDL_WINDOWEVENT_EXPOSED && view.texture) view.present();
                if(e.type==SDL_WINDOWEVENT && e.window.event==SDL_WINDOWEVENT_FOCUS_LOST && kvm_grabbed) set_kvm_grab(false);
                if(kvm && e.type==SDL_KEYDOWN && !e.key.repeat) {
                    bool toggle=(e.key.keysym.scancode==SDL_SCANCODE_RCTRL)
                        || (e.key.keysym.sym==SDLK_g && (e.key.keysym.mod & KMOD_CTRL) && (e.key.keysym.mod & KMOD_ALT));
                    if(toggle) { set_kvm_grab(!kvm_grabbed); continue; }
                }
                if(kvm && kvm_grabbed) {
                    if((e.type==SDL_KEYDOWN || e.type==SDL_KEYUP) && !e.key.repeat)
                        kvm->send_key(uint16_t(e.key.keysym.scancode),e.type==SDL_KEYDOWN);
                    else if(e.type==SDL_MOUSEMOTION) {
                        if(kvm_abs) {
                            uint16_t ax=0,ay=0;
                            if(view.map_window_to_video(e.motion.x,e.motion.y,ax,ay)) kvm->send_mouse_abs(ax,ay);
                        } else {
                            int16_t dx=int16_t(std::clamp(int(e.motion.xrel),-32767,32767));
                            int16_t dy=int16_t(std::clamp(int(e.motion.yrel),-32767,32767));
                            if(dx || dy) kvm->send_mouse_rel(dx,dy,0,0);
                        }
                    } else if(e.type==SDL_MOUSEBUTTONDOWN || e.type==SDL_MOUSEBUTTONUP) {
                        uint8_t btn=sdl_to_kvm_button(e.button.button);
                        if(btn) kvm->send_mouse_btn(btn,e.type==SDL_MOUSEBUTTONDOWN);
                    } else if(e.type==SDL_MOUSEWHEEL) {
                        int8_t wy=int8_t(std::clamp(int(e.wheel.y),-127,127));
                        int8_t wx=int8_t(std::clamp(int(e.wheel.x),-127,127));
                        if(wy || wx) kvm->send_mouse_rel(0,0,wy,wx);
                    }
                    continue;
                }
                if(e.type==SDL_MOUSEWHEEL) audio.set_volume(audio.ring.volume.load()+e.wheel.y*5);
                if(e.type==SDL_KEYDOWN) {
                    auto k=e.key.keysym.sym;
                    if(k==SDLK_UP || k==SDLK_PLUS || k==SDLK_EQUALS || k==SDLK_KP_PLUS) audio.set_volume(audio.ring.volume.load()+5);
                    if(k==SDLK_DOWN || k==SDLK_MINUS || k==SDLK_KP_MINUS) audio.set_volume(audio.ring.volume.load()-5);
                }
                if(e.type==SDL_KEYDOWN && !e.key.repeat) {
                    auto k=e.key.keysym.sym;
                    if(k==SDLK_ESCAPE || k==SDLK_q) stopped=1;
                    if(k==SDLK_f) view.toggle_fullscreen();
                    if(k==SDLK_v) view.set_vsync(!view.vsync);
                    if(k==SDLK_m) audio.set_muted(!audio.ring.muted.load());
                    if(k==SDLK_l && !demo && !reconnecting) {
                        std::string why;
                        int cur=ms2130::set_low_latency(path,-1,&why);
                        if(cur>0) frc_fast=cur;
                        int now=cur>=0 ? ms2130::set_low_latency(path,ms2130::frc_toggle(cur,frc_fast),&why) : -1;
                        if(now>=0) frc_mode=now;
                        if(now<0) std::cerr << "open-ms2130: FRC mode toggle unavailable: " << why << '\n';
                        else std::cerr << "open-ms2130: " << (now==2 ? "extreme: low latency (can tear), every latency option on" : now ? "low latency (can tear)" : "tear-free (up to +1 frame)") << '\n';
                    }
                    if(k==SDLK_p && !demo && !reconnecting && cap.fd>=0) {
                        v4l2_control ctrl{};
                        ctrl.id=V4L2_CID_BACKLIGHT_COMPENSATION;
                        if(ioctl(cap.fd,VIDIOC_G_CTRL,&ctrl)==0) {
                            v4l2_queryctrl range{};
                            range.id=ctrl.id;
                            int max=ms2130::is_open_fw(path) && ioctl(cap.fd,VIDIOC_QUERYCTRL,&range)==0 ? range.maximum : 1;
                            ctrl.value=ms2130::aspect_next(ctrl.value,max);
                            if(ioctl(cap.fd,VIDIOC_S_CTRL,&ctrl)==0) {
                                std::cerr << "open-ms2130: aspect " << ms2130::aspect_name(ctrl.value) << '\n';
                            }
                        }
                    }
                }
                if(e.type==SDL_MOUSEBUTTONDOWN && e.button.clicks==2) view.toggle_fullscreen();
                else if(kvm && e.type==SDL_MOUSEBUTTONDOWN && e.button.button==SDL_BUTTON_LEFT && e.button.clicks==1) set_kvm_grab(true);
            }
            if(stopped) break;
            bool ready=false; double before=now_ms();
            if(demo) {
                if(before-last_demo<1000./60.) { SDL_Delay(1); continue; }
                last_demo=before;
                for(int y=0;y<360;++y) for(int x=0;x<640;x+=2) {
                    size_t j=(y*640+x)*2; bool bar=((x+int(total)*8)%640)<32;
                    pattern[j]=pattern[j+2]=bar ? 235 : uint8_t(16+(x*160/640)); pattern[j+1]=uint8_t(64+y*128/360); pattern[j+3]=128;
                }
                v4l2_pix_format p{}; p.width=640; p.height=360; p.bytesperline=1280; p.pixelformat=V4L2_PIX_FMT_YUYV;
                ready=view.upload(pattern.data(),pattern.size(),p);
            } else if(reconnecting) {
                if(before>=next_reconnect) {
                    next_reconnect=before+500;
                    auto ds=devices();
                    const Device *found=nullptr;
                    for(const auto &d : ds) {
                        if(d.path==path && !d.ms.empty() && (card_name.empty() || d.name==card_name)) { found=&d; break; }
                    }
                    if(!found && !card_name.empty()) {
                        for(const auto &d : ds) {
                            if(d.name==card_name && !d.ms.empty()) { found=&d; break; }
                        }
                    }
                    if(found) {
                        try {
                            int mode_idx=find_matching_mode(found->ms,target_mode);
                            cap.start(found->path,mode_idx);
                            path=found->path;
                            reconnecting=false;
                            waiting=false;
                            last_frame=now_ms();
                            last_stats=last_frame;
                            count=0;
                            if(audio_want && !audio.active()) {
                                audio_needs_reconnect=true;
                                next_audio_reconnect=last_frame+500;
                            }
                            std::cerr << "Reconnected: " << path << "  " << cap.fmt.fmt.pix.width << 'x' << cap.fmt.fmt.pix.height << ' ' << fourcc(cap.fmt.fmt.pix.pixelformat) << ' ' << cap.fps << " fps, " << cap.buffers.size() << " driver buffers\n";
                        } catch(const std::exception &) {
                            cap.stop();
                        }
                    }
                }
                if(reconnecting) { SDL_Delay(10); continue; }
            } else {
                pollfd p{cap.fd,POLLIN,0}; int r=poll(&p,1,kvm ? 1 : 2);
                if(r<0 && errno!=EINTR) begin_reconnect(syserr("Wait for capture"));
                else if(p.revents & (POLLERR|POLLHUP|POLLNVAL)) begin_reconnect("device disconnected or stopped streaming");
                else if(p.revents & POLLIN) {
                    try {
                        v4l2_buffer b{};
                        if(cap.latest(b,dropped)) {
                            before=now_ms();
                            age_valid=(b.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK)==V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
                            double stamp=b.timestamp.tv_sec*1000.+b.timestamp.tv_usec/1000.;
                            age=before-stamp; age_valid=age_valid && stamp>0 && age>=0 && age<60000;
                            if(!(b.flags & V4L2_BUF_FLAG_ERROR)) ready=view.upload(static_cast<uint8_t*>(cap.buffers[b.index].data),b.bytesused,cap.fmt.fmt.pix);
                            cap.queue(b.index); if(!ready) ++bad;
                        }
                    } catch(const std::exception &e) {
                        begin_reconnect(e.what());
                    }
                }
            }
            if(audio_needs_reconnect && !reconnecting && !audio.active()) {
                double t=now_ms();
                if(t>=next_audio_reconnect) {
                    next_audio_reconnect=t+1000;
                    std::string src=explicit_audio.empty() ? match_audio(audio_devices(),card_name) : explicit_audio;
                    if(!src.empty() && audio.start(src,audio_sink)) {
                        audio_needs_reconnect=false;
                        audio.report();
                    }
                }
            }
            if(ready) {
                view.present(); work=now_ms()-before;
                ++count; ++total; last_frame=now_ms(); waiting=false;
                if(!demo && usb_mbps==-1) {
                    usb_mbps=ms2130::usb_speed_mbps(path);
                    if(usb_mbps>0 && usb_mbps<5000)
                        std::cerr << "WARNING: capture device is on a USB 2.0 link (" << usb_mbps << " Mbps). "
                                     "Uncompressed 1080p/720p is not available (MJPEG is used instead); "
                                     "use a USB 3 port, cable and hub for YUY2. (open-ms2130 offers YUY2 "
                                     "640x480 and MJPEG up to 1080p60 at USB 2.0.)\n";
                    if(usb_mbps<=0) usb_mbps=-2; // unknown: don't re-check every frame
                }
                if(!demo && ms2130_tune && !ms2130_tuned) {
                    ms2130_tuned=true;
                    int prev=-1;
                    ms2130::tune_for_v4l2(path,&prev,&frc_mode);
                    // After a reconnect the stick has rebooted to its default; keep the first-seen mode.
                    if(prev>=0 && frc_restore<0) frc_restore=prev;
                    if(frc_mode>0) frc_fast=frc_mode;
                }
            }
            double t=now_ms();
            if(!reconnecting && t-last_frame>2000 && !waiting) {
                SDL_SetWindowTitle(view.window,"LLMon | Waiting for video — check HDMI source / USB connection"); waiting=true;
                std::cerr << "No frames for two seconds. Check source signal and USB connection.\n";
            }
            if(!reconnecting && t-last_stats>=1000 && !waiting) {
                std::ostringstream s;
                s << "LLMon" << (demo ? " DEMO" : "") << " | " << view.tw << 'x' << view.th << " | " << std::fixed << std::setprecision(1) << count*1000./(t-last_stats) << " fps | ";
                if(age_valid) s << "capture age " << age+work << " ms | ";
                s << "app " << work << " ms | skipped " << dropped << " | bad " << bad << " | VSync " << (view.vsync ? "on" : "off");
                if(frc_mode>=0) s << " | " << (frc_mode==2 ? "EXTREME" : frc_mode ? "LOW LATENCY" : "TEAR-FREE");
                if(usb_mbps>0 && usb_mbps<5000) s << " | USB 2.0 LINK (use a USB 3 port)";
                s << " | " << audio.status();
                if(kvm) s << (kvm_grabbed ? " | KVM GRABBED (Right Ctrl)" : " | KVM ready (Right Ctrl)");
                else s << " | Up/Down vol / M mute / P aspect / L latency / F full / Q quit";
                SDL_SetWindowTitle(view.window,s.str().c_str());
                std::cerr << s.str() << '\n'; count=0; last_stats=t;
            }
        }
        if(frc_restore>=0 && !reconnecting && ms2130::set_low_latency(path,frc_restore)==frc_restore)
            std::cerr << "open-ms2130: restored " << ms2130::frc_name(frc_restore) << " FRC mode\n";
        std::cerr << "Presented " << total << " frames; skipped " << dropped << "; bad " << bad << '\n';
        return 0;
    } catch(const std::exception &e) { std::cerr << "LLMon: " << e.what() << '\n'; return 1; }
}
