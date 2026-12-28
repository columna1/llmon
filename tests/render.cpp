// Exercise real texture uploads and MJPEG decoding without capture hardware.
#define LLMON_NO_LIBUSB
#define main llmon_program_main
#include "../src/main.cpp"
#undef main
#include <fstream>
#include <iterator>

int main(int argc, char **argv) {
    try {
        require(argc==2,"Expected JPEG fixture path");
        Viewer v; v.init(false,false,1280,720);
        constexpr int w=64,h=48;
        auto verify = [&]() {
            v.present();
            std::vector<uint8_t> pixels(1280*720*4);
            require(SDL_RenderReadPixels(v.renderer,nullptr,SDL_PIXELFORMAT_RGBA32,pixels.data(),1280*4)==0,SDL_GetError());
            size_t center=(360*1280+640)*4;
            require(pixels[center]>180 && pixels[center+1]<90 && pixels[center+2]<90,"Expected red center pixel");
        };
        for(auto format : {V4L2_PIX_FMT_YUYV,V4L2_PIX_FMT_UYVY,V4L2_PIX_FMT_NV12}) {
            v4l2_pix_format p{}; p.width=w; p.height=h; p.pixelformat=format;
            p.bytesperline=format==V4L2_PIX_FMT_NV12 ? w+16 : w*2+16;
            std::vector<uint8_t> bytes(p.bytesperline*h*2,0);
            if(format==V4L2_PIX_FMT_NV12) {
                for(int y=0;y<h;++y) memset(bytes.data()+y*p.bytesperline,81,w);
                for(int y=0;y<h/2;++y) for(int x=0;x<w;x+=2) {
                    size_t i=p.bytesperline*h+y*p.bytesperline+x; bytes[i]=90; bytes[i+1]=240;
                }
            } else {
                for(int y=0;y<h;++y) for(int x=0;x<w;x+=2) {
                    size_t i=y*p.bytesperline+x*2;
                    uint8_t yuyv[]={81,90,81,240},uyvy[]={90,81,240,81};
                    memcpy(bytes.data()+i,format==V4L2_PIX_FMT_YUYV ? yuyv : uyvy,4);
                }
            }
            require(!v.upload(bytes.data(),1,p),"Truncated raw frame must be rejected");
            require(v.upload(bytes.data(),bytes.size(),p),"Raw upload failed"); verify();
        }
        std::ifstream file(argv[1],std::ios::binary);
        std::vector<uint8_t> jpeg((std::istreambuf_iterator<char>(file)),{});
        require(!jpeg.empty(),"Empty JPEG fixture");
        v4l2_pix_format p{}; p.width=w; p.height=h; p.pixelformat=V4L2_PIX_FMT_MJPEG;
        require(v.upload(jpeg.data(),jpeg.size(),p),"MJPEG decode failed"); verify();
        // A corrupt packet must not prevent the following valid frame from decoding.
        std::vector<uint8_t> corrupt(128,0);
        require(!v.upload(corrupt.data(),corrupt.size(),p),"Corrupt JPEG should be rejected");
        require(v.upload(jpeg.data(),jpeg.size(),p),"MJPEG did not recover after corrupt frame"); verify();
        require(json("a\n\"\\")=="\"a\\u000a\\\"\\\\\"","JSON escaping");
        std::vector<Mode> modes={{V4L2_PIX_FMT_MJPEG,1920,1080,1,30},{V4L2_PIX_FMT_YUYV,1280,720,1,60}};
        require(best_mode(modes)==1,"60 fps should beat 30 fps");
        modes={{V4L2_PIX_FMT_YUYV,1280,720,1,60},{V4L2_PIX_FMT_YUYV,1920,1080,1,60},{V4L2_PIX_FMT_MJPEG,1920,1080,1,60}};
        require(best_mode(modes)==1,"1080p 60 fps uncompressed should beat 720p 60 fps and 1080p MJPEG");
        modes={{V4L2_PIX_FMT_YUYV,3840,2160,1,60},{V4L2_PIX_FMT_MJPEG,1280,720,1,60}};
        require(best_mode(modes)==1,"Prefer <=1080p over 4K by default");
        require(best_mode({modes[0]})==0,"A 4K-only device should still be usable");
        require(best_mode({})==-1,"Empty mode list");
        std::vector<Mode> reconnect_modes={{V4L2_PIX_FMT_YUYV,1280,720,1,60},{V4L2_PIX_FMT_YUYV,1920,1080,1,30},{V4L2_PIX_FMT_YUYV,1920,1080,1,60}};
        require(find_matching_mode(reconnect_modes,{V4L2_PIX_FMT_YUYV,1920,1080,1,60})==2,"Reconnect should match exact mode");
        require(find_matching_mode(reconnect_modes,{V4L2_PIX_FMT_MJPEG,1920,1080,1,60})==2,"Reconnect should fall back to same resolution/fps");
        AudioRing audio;
        const int16_t input[]={2000,-2000,32000,-32000};
        int16_t out[6];
        audio.volume=50; audio.push(input,4); audio.pop(out,6);
        require(out[0]==1000 && out[1]==-1000 && out[2]==16000 && out[3]==-16000 && out[4]==0 && out[5]==0,"Audio gain and silence on underrun");
        audio.muted=true; audio.push(input,4); audio.pop(out,4);
        require(out[0]==0 && out[3]==0 && audio.count==0,"Mute must consume samples without a backlog");
        audio.muted=false; audio.volume=100;
        std::vector<int16_t> excess(audio.samples.size()+4,12); excess[excess.size()-1]=42;
        audio.push(excess.data(),excess.size());
        require(audio.count==audio.samples.size(),"Audio queue must stay bounded");
        std::vector<int16_t> drained(audio.samples.size()); audio.pop(drained.data(),drained.size());
        require(drained.back()==42,"Overflow must retain newest audio");
        // Overflow while old samples are already buffered, including ring wrap.
        audio.push(input,4); audio.push(excess.data(),excess.size()-2);
        audio.pop(drained.data(),drained.size());
        require(drained.front()==12 && audio.count==0,"Discard stale queued audio on overflow");
        require(match_audio({"Microphone", "USB3.0 UHD Analog Stereo"},"USB3.0 UHD: USB3.0 UHD")=="USB3.0 UHD Analog Stereo","Match capture-card audio");
        require(match_audio({"Microphone"},"USB3.0 UHD").empty(),"Do not select an unrelated microphone");
        Audio controls;
        controls.command("volume 25"); controls.command("mute 1");
        require(controls.ring.volume==25 && controls.ring.muted,"Live volume/mute commands");
        controls.command("volume 200"); controls.command("volume 10 junk"); controls.command("mute 3");
        require(controls.ring.volume==25 && controls.ring.muted,"Reject malformed audio commands");
        // KVM spec parsing, UDP packet encoding, and CH9329 framing/checksums.
        auto s1=parse_kvm_spec("192.168.1.10");
        require(s1.kind=="udp" && s1.target=="192.168.1.10" && s1.port=="5909","Default UDP KVM port");
        auto s2=parse_kvm_spec("udp://[::1]:6000");
        require(s2.kind=="udp" && s2.target=="::1" && s2.port=="6000","IPv6 UDP KVM target");
        auto s3=parse_kvm_spec("serial:///dev/ttyUSB0@115200");
        require(s3.kind=="serial" && s3.target=="/dev/ttyUSB0" && s3.baud==115200,"Serial CH9329 target");
        auto kp=kvm_encode_key(SDL_SCANCODE_A,true);
        require(kp[0]=='L' && kp[1]=='K' && kp[2]==1 && kp[3]==KVM_PKT_KEY && kp[5]==SDL_SCANCODE_A && kp[6]==1,"UDP key packet");
        auto mp=kvm_encode_mouse_rel(-10,25,-1,2);
        require(mp[3]==KVM_PKT_MOUSE_REL && static_cast<int8_t>(mp[8])==-1 && static_cast<int8_t>(mp[9])==2,"UDP mouse rel packet");
        auto frame=ch9329_frame(0x02,{0x01,0x00,0x04,0,0,0,0,0});
        require(frame.size()==14 && frame[0]==0x57 && frame[1]==0xAB && frame[3]==0x02 && frame[4]==8,"CH9329 keyboard frame");
        uint8_t sum=0; for(size_t i=0;i+1<frame.size();++i) sum=uint8_t(sum+frame[i]);
        require(frame.back()==sum,"CH9329 checksum");
        std::cout << "Raw YUYV/UYVY/NV12, padded strides, MJPEG decode/recovery, color, mode selection and KVM passed\n";
        return 0;
    } catch(const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
}
