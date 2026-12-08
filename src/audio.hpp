#pragma once
#include <atomic>
#include <mutex>

// Fixed 21 ms bridge at 48 kHz stereo. Overflow discards oldest audio, never
// grows a playback backlog. Audio callbacks never depend on the video loop.
struct AudioRing {
    std::vector<int16_t> samples=std::vector<int16_t>(2048); // interleaved int16 samples
    size_t head=0,count=0;
    std::mutex mutex;
    std::atomic<int> volume{70};
    std::atomic<bool> muted{false};
    void push(const int16_t *input,size_t n) {
        std::lock_guard<std::mutex> lock(mutex);
        size_t capacity=samples.size();
        n-=n%2;
        if(n>capacity) { input+=n-capacity; n=capacity; }
        if(count+n>capacity) { size_t skip=count+n-capacity; head=(head+skip)%capacity; count-=skip; }
        for(size_t i=0;i<n;++i) samples[(head+count+i)%capacity]=input[i];
        count+=n;
    }
    void pop(int16_t *output,size_t n) {
        std::lock_guard<std::mutex> lock(mutex);
        size_t capacity=samples.size();
        int gain=muted.load() ? 0 : volume.load();
        size_t available=std::min(n-n%2,count);
        for(size_t i=0;i<available;++i) output[i]=int16_t(int(samples[(head+i)%capacity])*gain/100);
        std::fill(output+available,output+n,0);
        head=(head+available)%capacity; count-=available;
    }
};

static std::vector<std::string> audio_devices(int iscapture=1) {
    std::vector<std::string> result;
    if(!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO)!=0) return result;
    for(int i=0;i<SDL_GetNumAudioDevices(iscapture);++i) {
        const char *name=SDL_GetAudioDeviceName(i,iscapture);
        if(name) result.emplace_back(name);
    }
    return result;
}
static std::vector<std::string> audio_output_devices() { return audio_devices(0); }
static std::string lower(std::string s) {
    std::transform(s.begin(),s.end(),s.begin(),[](unsigned char c){return std::tolower(c);});
    return s;
}
static std::string match_audio(const std::vector<std::string> &names,std::string card) {
    card=lower(card.substr(0,card.find(':')));
    while(!card.empty() && card.back()==' ') card.pop_back();
    if(card.empty()) return {};
    // Match the actual video card name; never fall back to a default microphone.
    for(auto &name:names) if(lower(name).find(card)!=std::string::npos) return name;
    return {};
}
struct Audio {
    AudioRing ring;
    SDL_AudioDeviceID input=0,output=0;
    std::string error;
    ~Audio() { close(); }
    bool active() const { return input!=0 && output!=0; }
    void close() {
        if(input) SDL_CloseAudioDevice(input);
        if(output) SDL_CloseAudioDevice(output);
        input=output=0;
    }
    bool start(const std::string &source,const std::string &sink={}) {
        close();
        if(!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO)!=0) { error=SDL_GetError(); return false; }
        SDL_AudioSpec want{},got{};
        want.freq=48000; want.format=AUDIO_S16SYS; want.channels=2; want.samples=256; want.userdata=&ring;
        want.callback=[](void *p,Uint8 *data,int len) {
            static_cast<AudioRing*>(p)->push(reinterpret_cast<int16_t*>(data),size_t(len)/2);
        };
        input=SDL_OpenAudioDevice(source.c_str(),1,&want,&got,0);
        if(!input) { error=std::string("Open capture audio: ")+SDL_GetError(); return false; }
        const int capture_samples=got.samples;
        want.callback=[](void *p,Uint8 *data,int len) {
            static_cast<AudioRing*>(p)->pop(reinterpret_cast<int16_t*>(data),size_t(len)/2);
        };
        output=SDL_OpenAudioDevice(sink.empty() ? nullptr : sink.c_str(),0,&want,&got,0);
        if(!output) { error=std::string("Open audio output: ")+SDL_GetError(); close(); return false; }
        // Accommodate a backend that negotiates a larger callback. Resize only
        // while both devices are paused; callback paths never allocate.
        {
            std::lock_guard<std::mutex> lock(ring.mutex);
            ring.head=0; ring.count=0;
            ring.samples.resize(std::max(2048,2*std::max(capture_samples,int(got.samples))));
        }
        error.clear();
        std::cerr << "Audio: " << source << " -> " << (sink.empty() ? "default output" : sink) << ", 48000 Hz stereo; callback frames " << capture_samples << '/' << got.samples << '\n';
        SDL_PauseAudioDevice(output,0); SDL_PauseAudioDevice(input,0);
        return true;
    }
    void report() const {
        std::cerr << "LLMON_AUDIO " << ring.volume.load() << ' ' << ring.muted.load() << '\n';
    }
    void set_volume(int n) { ring.volume=std::clamp(n,0,100); report(); }
    void set_muted(bool m) { ring.muted=m; report(); }
    std::string status() const {
        if(!input || !output) return error.empty() ? "audio off" : "audio unavailable";
        return ring.muted ? "muted" : "vol "+std::to_string(ring.volume.load())+"%";
    }
    void command(const std::string &line) {
        std::istringstream s(line); std::string op,extra; int n;
        if(!(s>>op>>n) || (s>>extra)) return;
        if(op=="volume" && n>=0 && n<=100) set_volume(n);
        else if(op=="mute" && (n==0 || n==1)) set_muted(n!=0);
    }
};
