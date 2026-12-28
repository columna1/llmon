#define SDL_MAIN_HANDLED // plain main() on Windows too, so the console build keeps stdout/stderr
#include "platform.hpp"
#include <SDL.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cmath>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <limits>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

static volatile sig_atomic_t stopped = 0;
static void stop(int) { stopped = 1; }
static void require(bool ok, const std::string &what) {
    if (!ok) throw std::runtime_error(what);
}
static std::string syserr(const std::string &s) { return s + ": " + strerror(errno); }
[[maybe_unused]] static void require_sys(bool ok, const std::string &what) {
    if (!ok) throw std::runtime_error(syserr(what));
}
static double now_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static std::string fourcc(uint32_t f) {
    std::string s; for (int i=0; i<4; ++i) s += char((f >> (8*i)) & 255); return s;
}
constexpr uint32_t fcc(char a,char b,char c,char d) {
    return uint32_t(uint8_t(a)) | uint32_t(uint8_t(b))<<8 | uint32_t(uint8_t(c))<<16 | uint32_t(uint8_t(d))<<24;
}
// Pixel formats by V4L2 FourCC (the Windows backend maps Media Foundation subtypes onto these).
constexpr uint32_t PIX_FMT_YUYV=fcc('Y','U','Y','V'), PIX_FMT_UYVY=fcc('U','Y','V','Y'),
                   PIX_FMT_NV12=fcc('N','V','1','2'), PIX_FMT_MJPEG=fcc('M','J','P','G');
struct PixFormat { uint32_t width=0, height=0, bytesperline=0, pixelformat=0; };
static bool supported(uint32_t f) {
    return f == PIX_FMT_YUYV || f == PIX_FMT_UYVY || f == PIX_FMT_MJPEG || f == PIX_FMT_NV12;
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
    uint32_t format, width, height, numerator, denominator; // frame interval numerator/denominator
    double fps() const { return double(denominator) / numerator; }
};
static int best_mode(const std::vector<Mode> &ms, bool open_fw = false) {
    if (open_fw) {
        for (size_t i = 0; i < ms.size(); ++i) {
            if (ms[i].width == 1920 && ms[i].height == 1080 && std::abs(ms[i].fps() - 60.0) < 1.0 && ms[i].format != PIX_FMT_MJPEG)
                return int(i);
        }
    }
    int best=-1; double score=std::numeric_limits<double>::lowest();
    for (size_t i=0; i<ms.size(); ++i) {
        auto m=ms[i];
        // Favor cadence, then 1080p, then uncompressed transfer. Avoid >1080p (e.g. 4K) by default.
        double area=double(m.width)*m.height;
        double s=std::min(120.,m.fps())*1e8 - std::abs(area-2073600.)
            + (m.format!=PIX_FMT_MJPEG ? 200000 : 0) - (area>2073600 ? 1e12 : 0);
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
// Picks devices by path and name before they are opened (empty: all).
using DeviceFilter = std::function<bool(const std::string &path, const std::string &name)>;
// Each backend provides devices(), serial_devices(), Frame and Capture.
#ifdef _WIN32
#include "capture_mf.hpp"
#else
#include "capture_v4l2.hpp"
#endif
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
// --control-stdin: the launcher's volume/mute/quit commands, one per line. A reader thread
// replaces poll() on stdin, which Windows pipes don't support. It reads the raw fd/handle, not
// std::cin: a thread blocked inside stdio holds the stdin lock, and exit() waits for that lock
// while flushing streams, so the viewer would hang on exit until the launcher closed its pipe
// (which it only does once the viewer has exited).
struct ControlInput {
    struct Shared { std::mutex m; std::vector<std::string> lines; bool eof=false; };
    std::shared_ptr<Shared> s=std::make_shared<Shared>();
    void start() {
        std::thread([sh=s] {
            std::string line;
            char buf[256];
            for(;;) {
#ifdef _WIN32
                DWORD n=0;
                if(!ReadFile(GetStdHandle(STD_INPUT_HANDLE),buf,sizeof buf,&n,nullptr) || n==0) break;
#else
                ssize_t n=read(STDIN_FILENO,buf,sizeof buf);
                if(n<0 && errno==EINTR) continue;
                if(n<=0) break;
#endif
                for(size_t i=0;i<size_t(n);++i) {
                    if(buf[i]!='\n') { if(line.size()<=1024) line+=buf[i]; continue; }
                    if(!line.empty() && line.back()=='\r') line.pop_back();
                    if(line.size()<=1024) { std::lock_guard<std::mutex> lock(sh->m); sh->lines.push_back(line); }
                    line.clear();
                }
            }
            std::lock_guard<std::mutex> lock(sh->m); sh->eof=true;
        }).detach();
    }
    // Moves pending lines into out; false once stdin has closed and everything was taken.
    bool take(std::vector<std::string> &out) {
        std::lock_guard<std::mutex> lock(s->m);
        out.swap(s->lines); s->lines.clear();
        return !s->eof || !out.empty();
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
    bool upload(const uint8_t *data,size_t size,const PixFormat &p) {
        if(p.pixelformat!=PIX_FMT_MJPEG) {
            uint32_t f=p.pixelformat==PIX_FMT_YUYV ? SDL_PIXELFORMAT_YUY2 : p.pixelformat==PIX_FMT_UYVY ? SDL_PIXELFORMAT_UYVY : SDL_PIXELFORMAT_NV12;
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
        // Copy into FFmpeg's padded packet storage; capture buffers have no padding guarantee.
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
        "Usage: llmon [--device DEVICE] [--mode INDEX] [--fullscreen] [--vsync]\n"
        "             [--demo] [--frames COUNT] [--probe] [--help]\n"
        "             [--audio-device NAME] [--audio-output NAME] [--volume 0..100] [--no-audio] [--mute]\n"
        "             [--kvm TARGET] [--kvm-abs] [--kvm-grab] [--no-ms2130-tune]\n"
        "             [--ms2130-hid DEVICE]  (open-ms2130 HID passthrough for the launcher)\n"
        "F / double click: fullscreen   V: VSync   P: pillarbox/stretch   Esc / Q: quit\n"
        "Up / Down / mouse wheel: volume   M: mute\n"
        "DEVICE: /dev/videoN on Linux; on Windows the path --probe lists, or the device name\n"
        "KVM: --kvm udp://HOST[:5909] or --kvm serial:///dev/ttyUSB0[@9600] (Windows: serial://COM3[@9600])\n"
        "     Right Ctrl (or Ctrl+Alt+G): grab / release keyboard & mouse\n"
        "Default: two requested capture buffers, latest frame only, VSync off.\n"
        "--probe prints JSON devices, audio inputs and serial ports; --demo needs no capture device.\n";
}
int main(int argc,char **argv) {
    SDL_SetMainReady();
#ifdef _WIN32
    std::vector<std::string> args=win::utf8_args(argc,argv);
#else
    std::vector<std::string> args(argv,argv+argc);
#endif
    try {
        std::string path,audio_source,audio_sink,kvm_target; int index=-1,limit=0,volume=70;
        bool demo=false,full=false,sync=false,no_audio=false,mute=false,control=false,kvm_abs=false,kvm_start_grab=false,ms2130_tune=true;
        for(size_t i=1;i<args.size();++i) {
            std::string a=args[i];
            if(a=="--help") { help(); return 0; }
            else if(a=="--probe") { probe(); return 0; }
            else if(a=="--ms2130-hid" && i+1<args.size()) return ms2130::hid_passthrough(args[i+1]);
            else if(a=="--demo") demo=true;
            else if(a=="--fullscreen") full=true;
            else if(a=="--vsync") sync=true;
            else if(a=="--no-audio") no_audio=true;
            else if(a=="--mute") mute=true;
            else if(a=="--control-stdin") control=true;
            else if(a=="--kvm-abs") kvm_abs=true;
            else if(a=="--kvm-grab") kvm_start_grab=true;
            else if(a=="--no-ms2130-tune") ms2130_tune=false;
            else if((a=="--device" || a=="--mode" || a=="--frames" || a=="--audio-device" || a=="--audio-output" || a=="--volume" || a=="--kvm") && i+1<args.size()) {
                std::string value=args[++i];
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
        signal(SIGINT,stop); signal(SIGTERM,stop);
#ifdef _WIN32
        signal(SIGBREAK,stop);
#else
        signal(SIGPIPE,SIG_IGN);
#endif
        Capture cap;
        std::string card_name;
        Mode target_mode{};
        if(!demo) {
            if(path.empty()) {
                auto ds=devices();
                require(!ds.empty(),"No accessible capture device. Check the USB connection and device permissions; close other capture apps.");
                auto it=std::find_if(ds.begin(),ds.end(),[](const Device &d){
                    std::string s=d.name; std::transform(s.begin(),s.end(),s.begin(),[](unsigned char c){return std::tolower(c);});
                    return !d.ms.empty() && (s.find("hdmi")!=std::string::npos || s.find("capture")!=std::string::npos || s.find("uhd")!=std::string::npos);
                });
                if(it==ds.end()) it=std::find_if(ds.begin(),ds.end(),[](const Device &d){return !d.ms.empty();});
                require(it!=ds.end(),"No supported capture formats on accessible devices."); path=it->path;
            }
            cap.start(path,index);
#ifdef _WIN32
            // --device may have been a friendly name. USB/HID and reconnect need the link.
            path=cap.device_path;
#endif
            card_name=cap.card;
            target_mode=cap.mode;
        }
        Viewer view; view.init(full,sync,demo ? 1280 : int(cap.fmt.width),demo ? 720 : int(cap.fmt.height));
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
        ControlInput control_input;
        if(control) control_input.start();
        std::vector<std::string> commands;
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
        if(!demo) std::cerr << path << "  " << cap.fmt.width << 'x' << cap.fmt.height << ' ' << fourcc(cap.fmt.pixelformat) << ' ' << cap.fps << " fps, " << cap.buffers_text() << '\n';
        while(!stopped && (!limit || total<unsigned(limit))) {
            if(control) {
                if(!control_input.take(commands)) control=false;
                for(auto &line : commands) {
                    if(line=="quit") stopped=1;
                    else audio.command(line);
                }
                commands.clear();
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
                        else std::cerr << "open-ms2130: " << (now==2 ? "extreme: low-latency single-buffer (can tear), every latency option on" : now ? "low-latency single-buffer (can tear)" : "tear-free double-buffer (+1 frame)") << '\n';
                    }
                    if(k==SDLK_p && !demo && !reconnecting && cap.running()) {
                        int v=cap.toggle_aspect();
                        if(v>=0) std::cerr << "open-ms2130: aspect " << (v ? "pillarbox" : "stretch") << '\n';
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
                PixFormat p{640,360,1280,PIX_FMT_YUYV};
                ready=view.upload(pattern.data(),pattern.size(),p);
            } else if(reconnecting) {
                if(before>=next_reconnect) {
                    next_reconnect=before+500;
                    // Open only the lost device (same path, or same name after re-enumeration).
                    auto ds=devices([&](const std::string &p,const std::string &n){
                        return p==path || (!card_name.empty() && n==card_name);
                    });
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
                            std::cerr << "Reconnected: " << path << "  " << cap.fmt.width << 'x' << cap.fmt.height << ' ' << fourcc(cap.fmt.pixelformat) << ' ' << cap.fps << " fps, " << cap.buffers_text() << '\n';
                        } catch(const std::exception &) {
                            cap.stop();
                        }
                    }
                }
                if(reconnecting) { SDL_Delay(10); continue; }
            } else {
                try {
                    Frame f;
                    if(cap.next(kvm ? 1 : 2,f,dropped)) {
                        before=now_ms();
                        age_valid=f.age_valid; age=f.age_ms;
                        try {
                            if(!f.error) ready=view.upload(f.data,f.size,cap.fmt);
                        } catch(...) { cap.release(f); throw; }
                        cap.release(f); if(!ready) ++bad;
                    }
                } catch(const std::exception &e) {
                    begin_reconnect(e.what());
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
