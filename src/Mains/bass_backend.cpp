#ifdef _WIN32

#define NOGDI
#define NOUSER
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define MMNOSOUND

#include <windows.h>

#ifdef PlaySound
#  undef PlaySound
#endif
#ifdef DrawText
#  undef DrawText
#endif
#ifdef CloseWindow
#  undef CloseWindow
#endif
#ifdef ShowCursor
#  undef ShowCursor
#endif

#include <bass.h>
#include <bassmidi.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <iostream>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>
#include <condition_variable>

#include "bass_backend.hpp"
#include "visualizer.hpp"

#ifndef BASS_ATTRIB_MIDI_VOICES
#  define BASS_ATTRIB_MIDI_VOICES    0x12000
#endif
#ifndef BASS_ATTRIB_MIDI_SRC
#  define BASS_ATTRIB_MIDI_SRC       0x12001
#endif
#ifndef BASS_MIDI_EVENTS_RAW
#  define BASS_MIDI_EVENTS_RAW       0x10000
#endif

static constexpr DWORD kDecodeChunk = 1024u;

struct BassPreRenderEngine::Impl {
    bool        initialized  = false;
    BassConfig  cfg;
    void*       hwnd         = nullptr;

    HSTREAM     midiStream   = 0;
    HSTREAM     pushStream   = 0;
    HSTREAM     decStream    = 0; // Live reference for in-place voice/font updates

    std::vector<SoundFontEntry> fonts;
    mutable std::mutex          fontMutex;
    float volume = 1.0f;

    std::thread               prThread;
    std::atomic<bool>         prRunning{false};
    std::atomic<float>        prProgress{0.0f};
    std::atomic<bool>         prDone{false};
    std::atomic<bool>         prError{false};
    std::atomic<bool>         prSeekFlush{false};
    
    // Memory-saver: Pointers to external events. ZERO duplicate array cloning!
    const MidiEvent*          rawEvents = nullptr;
    size_t                    rawEventCount = 0;
    uint16_t                  cachedPpq = 480;
    uint32_t                  cachedInitialTempo = 500000;
    uint64_t                  cachedTotalMicros = 0;
    float                     playbackSpeed = 1.0f;
    float                     lastRenderedSpeed = 1.0f;
    std::atomic<bool>         prNeedsRebuild{false};
    std::atomic<bool>         prNeedsResize{false};

    // Compact analytical tempo map (Occupies only a few KB for 28M notes)
    std::vector<TempoPoint>   tempoMap;
    mutable std::mutex        tempoMutex;

    // Circular Ring Buffer
    std::vector<float>        pcm;
    mutable std::mutex        pcmMutex;
    std::condition_variable   pcmCV;
    uint64_t                  pcmWritePos = 0; 
    uint64_t                  pcmReadPos  = 0; 
    std::atomic<bool>         seekReq{false};
    std::atomic<uint64_t>     seekTargetMicros{0};

    std::string               prErrorMsg;
    mutable std::mutex        prMsgMutex;

    // Spectator Audio Stream
    HSTREAM     spectatorStream = 0;
    std::string spectatorFilePath;

    void BuildTempoMap() {
        std::lock_guard<std::mutex> lk(tempoMutex);
        tempoMap.clear();

        if (!rawEvents || rawEventCount == 0) return;

        for (size_t i = 0; i < rawEventCount; ++i) {
            const auto& ev = rawEvents[i];
            if (static_cast<EventType>(ev.type) == EventType::TEMPO) {
                TempoPoint tp;
                tp.tick = ev.tick;
                tp.tempoMicros = ev.getTempo() & 0x00FFFFFF;
                tempoMap.push_back(tp);
            }
        }

        std::stable_sort(tempoMap.begin(), tempoMap.end(),
            [](const TempoPoint& a, const TempoPoint& b) { return a.tick < b.tick; });

        if (tempoMap.empty() || tempoMap[0].tick != 0) {
            TempoPoint pt0{};
            pt0.tick = 0;
            pt0.tempoMicros = cachedInitialTempo > 0 ? (cachedInitialTempo & 0x00FFFFFF) : 500000;
            tempoMap.insert(tempoMap.begin(), pt0);
        }

        double accumSecs = 0.0;
        double ppqVal = cachedPpq > 0 ? (double)cachedPpq : 480.0;

        for (size_t i = 0; i < tempoMap.size(); ++i) {
            tempoMap[i].startSecs = accumSecs;
            tempoMap[i].startMicros = (uint64_t)(accumSecs * 1000000.0);
            if (i + 1 < tempoMap.size()) {
                double deltaTicks = (tempoMap[i + 1].tick >= tempoMap[i].tick)
                                      ? (double)(tempoMap[i + 1].tick - tempoMap[i].tick) : 0.0;
                accumSecs += (deltaTicks * ((double)tempoMap[i].tempoMicros / 1000000.0)) / ppqVal;
            }
        }

        TempoPoint sentinel{};
        sentinel.tick = UINT32_MAX;
        sentinel.tempoMicros = tempoMap.back().tempoMicros;
        sentinel.startSecs = 1e100;
        sentinel.startMicros = UINT64_MAX;
        tempoMap.push_back(sentinel);
    }
    
    double TickToSeconds(uint32_t tick) const {
        std::lock_guard<std::mutex> lk(tempoMutex);
        if (tempoMap.empty()) return 0.0;
        auto it = std::upper_bound(tempoMap.begin(), tempoMap.end(), tick,
            [](uint32_t val, const TempoPoint& pt) { return val < pt.tick; });
        if (it == tempoMap.begin()) return 0.0;
        const auto& pt = *(it - 1);
        
        double deltaTick = (tick >= pt.tick) ? (double)(tick - pt.tick) : 0.0;
        double ppqVal = cachedPpq > 0 ? (double)cachedPpq : 480.0;
        
        return pt.startSecs + (deltaTick * ((double)pt.tempoMicros / 1000000.0)) / ppqVal;
    }

    bool MakeStream(DWORD flags) {
        if (midiStream) { BASS_StreamFree(midiStream); midiStream = 0; }
        midiStream = BASS_MIDI_StreamCreate(16, flags | BASS_SAMPLE_FLOAT, cfg.sampleRate);
        if (!midiStream) {
            std::cerr << "[BassEngine] BASS_MIDI_StreamCreate failed: " << BASS_ErrorGetCode() << "\n";
            return false;
        }
        BASS_ChannelSetAttribute(midiStream, BASS_ATTRIB_MIDI_VOICES, (float)cfg.voices);
        BASS_ChannelSetAttribute(midiStream, BASS_ATTRIB_VOL, volume);
        
        std::lock_guard<std::mutex> lk(fontMutex);
        ApplyFontsLocked(); 
        return true;
    }

    void ApplyFontsLocked() {
        std::vector<BASS_MIDI_FONT> active;
        for (auto& fe : fonts) {
            if (!fe.enabled || !fe.handle) continue;
            BASS_MIDI_FONT bfont{};
            bfont.font   = (HSOUNDFONT)fe.handle;
            bfont.preset = fe.preset;
            bfont.bank   = (fe.bank < 0) ? 0 : fe.bank;
            active.push_back(bfont);
        }
        if (midiStream) {
            BASS_MIDI_StreamSetFonts(midiStream, active.empty() ? nullptr : active.data(), (DWORD)active.size());
        }
        if (decStream) {
            BASS_MIDI_StreamSetFonts(decStream, active.empty() ? nullptr : active.data(), (DWORD)active.size());
        }
    }

    bool LoadFont(SoundFontEntry& fe) {
        if (fe.handle) { BASS_MIDI_FontFree((HSOUNDFONT)fe.handle); fe.handle = 0; }
        HSOUNDFONT h = BASS_MIDI_FontInit(fe.path.c_str(), 0);
        if (!h) return false;
        fe.handle = (uint32_t)h;
        return true;
    }

    void UnloadFont(SoundFontEntry& fe) {
        if (fe.handle) { BASS_MIDI_FontFree((HSOUNDFONT)fe.handle); fe.handle = 0; }
    }

    uint8_t GetDynamicVelIgnore(double bufHealthSec) const {
        const float scaleMax = cfg.lowVelScaleMaxSec;
        if (scaleMax <= 0.0f) return cfg.velocityIgnore; 
        if (bufHealthSec <= 0.0) return 127; 
        if (bufHealthSec >= (double)scaleMax) return cfg.velocityIgnore; 
        float t = (float)(bufHealthSec / (double)scaleMax); 
        float result = 127.0f + t * ((float)cfg.velocityIgnore - 127.0f);
        return (uint8_t)std::clamp((int)result, (int)cfg.velocityIgnore, 127);
    }

    bool LoadSpectatorFile(const std::string& path) {
        if (spectatorStream) {
            BASS_StreamFree(spectatorStream);
            spectatorStream = 0;
        }
        spectatorStream = BASS_StreamCreateFile(FALSE, path.c_str(), 0, 0, BASS_SAMPLE_FLOAT);
        if (!spectatorStream) {
            std::cerr << "[BassEngine] Failed to load Spectator Audio: " << BASS_ErrorGetCode() << "\n";
            return false;
        }
        spectatorFilePath = path;
        BASS_ChannelSetAttribute(spectatorStream, BASS_ATTRIB_VOL, volume);
        return true;
    }
};

static DWORD CALLBACK PreRenderStreamProc(HSTREAM handle, void *buffer, DWORD length, void *user) {
    auto* impl = static_cast<BassPreRenderEngine::Impl*>(user);
    std::lock_guard<std::mutex> lk(impl->pcmMutex);
    
    uint64_t availableSamples = impl->pcmWritePos - impl->pcmReadPos;
    uint64_t requestedSamples = length / sizeof(float);
    
    if (availableSamples == 0) {
        if (impl->prRunning.load() && !impl->prDone.load()) {
            memset(buffer, 0, length);
            return length;
        } else {
            return BASS_STREAMPROC_END; 
        }
    }
    
    uint64_t samplesToRead = std::min(availableSamples, requestedSamples);
    float* outBuf = static_cast<float*>(buffer);
    
    uint64_t readIdx = impl->pcmReadPos % impl->pcm.size();
    uint64_t firstChunk = std::min(samplesToRead, (uint64_t)impl->pcm.size() - readIdx);
    
    memcpy(outBuf, &impl->pcm[readIdx], firstChunk * sizeof(float));
    if (firstChunk < samplesToRead) {
        memcpy(outBuf + firstChunk, &impl->pcm[0], (samplesToRead - firstChunk) * sizeof(float));
    }
    
    impl->pcmReadPos += samplesToRead;
    impl->pcmCV.notify_all();

    if (samplesToRead < requestedSamples) {
        memset(outBuf + samplesToRead, 0, (requestedSamples - samplesToRead) * sizeof(float));
        if (impl->prDone.load()) {
            return (DWORD)(samplesToRead * sizeof(float)) | BASS_STREAMPROC_END;
        }
    }

    return length;
}

BassPreRenderEngine g_BassEngine;

BassPreRenderEngine::BassPreRenderEngine() {
    impl = new Impl();
}

BassPreRenderEngine::~BassPreRenderEngine() {
    Shutdown(); 
    delete impl; 
    impl = nullptr;
}

bool BassPreRenderEngine::Init(void* hwnd) {
    if (!impl) return false;
    if (impl->initialized) return true;
    impl->hwnd = hwnd;

    int updateMs = std::max(1, impl->cfg.latencyMs);
    BASS_SetConfig(BASS_CONFIG_UPDATEPERIOD, updateMs);
    BASS_SetConfig(BASS_CONFIG_BUFFER, updateMs * 2);

    if (!BASS_Init(-1, impl->cfg.sampleRate, 0, (HWND)hwnd, nullptr)) {
        DWORD err = BASS_ErrorGetCode();
        if (err != BASS_ERROR_ALREADY) {
            std::cerr << "[BassEngine] BASS_Init failed: " << err << "\n";
            return false;
        }
    }
    BASS_PluginLoad("bassflac.dll", 0);
    impl->initialized = true;

    if (impl->cfg.mode == AudioMode::BassMIDI_RT) {
        impl->MakeStream(0);
    }
    return true;
}

void BassPreRenderEngine::Shutdown() {
    if (!impl || !impl->initialized) return;
    CancelPreRender();
    if (impl->pushStream) { BASS_StreamFree(impl->pushStream); impl->pushStream = 0; }
    if (impl->midiStream) { BASS_StreamFree(impl->midiStream); impl->midiStream = 0; }
    if (impl->spectatorStream) { BASS_StreamFree(impl->spectatorStream); impl->spectatorStream = 0; }
    {
        std::lock_guard<std::mutex> lk(impl->fontMutex);
        for (auto& fe : impl->fonts) impl->UnloadFont(fe);
        impl->fonts.clear();
    }
    BASS_Free();
    impl->initialized = false;
}

bool BassPreRenderEngine::IsInitialized() const {
    return impl && impl->initialized;
}

void BassPreRenderEngine::ApplyConfig(const BassConfig& cfg) {
    if (!impl) return;
    bool modeChanged   = (cfg.mode != impl->cfg.mode);
    bool voiceChanged  = (cfg.voices != impl->cfg.voices);
    impl->cfg = cfg;

    if (impl->initialized) {
        if (voiceChanged) {
            SetVoices(cfg.voices); // In-place update
        }
        if (modeChanged && cfg.mode == AudioMode::BassMIDI_RT) {
            impl->MakeStream(0);
        }
    }
}

const BassConfig& BassPreRenderEngine::GetConfig() const {
    static BassConfig dummy{};
    return impl ? impl->cfg : dummy;
}

void BassPreRenderEngine::SetMode(AudioMode m) {
    if (!impl) return;
    impl->cfg.mode = m;
    if (impl->initialized) {
        if (m == AudioMode::BassMIDI_RT) {
            if (!impl->midiStream) impl->MakeStream(0);
        } else if (m == AudioMode::BassMIDI_PreRender) {
            if (impl->midiStream) BASS_ChannelStop(impl->midiStream);
        }
    }
}

// In-place voice update (Zero stream rebuild!)
void BassPreRenderEngine::SetVoices(int v) {
    if (!impl) return;
    impl->cfg.voices = std::clamp(v, 1, 262144);
    if (impl->midiStream) {
        BASS_ChannelSetAttribute(impl->midiStream, BASS_ATTRIB_MIDI_VOICES, (float)impl->cfg.voices);
    }
    if (impl->decStream) {
        BASS_ChannelSetAttribute(impl->decStream, BASS_ATTRIB_MIDI_VOICES, (float)impl->cfg.voices);
    }
}

void BassPreRenderEngine::SetVelocityIgnore(uint8_t v) { 
    if (!impl) return;
    if (impl->cfg.velocityIgnore == v) return;
    impl->cfg.velocityIgnore = v; 
    if (impl->cfg.mode == AudioMode::BassMIDI_PreRender && impl->prRunning.load()) {
        impl->prNeedsRebuild.store(true);
        impl->pcmCV.notify_all();
    }
}

void BassPreRenderEngine::SetSfxEnabled(bool on) { 
    if (!impl) return;
    if (impl->cfg.sfxEnabled == on) return;
    impl->cfg.sfxEnabled = on; 
    if (impl->cfg.mode == AudioMode::BassMIDI_PreRender && impl->prRunning.load()) {
        impl->prNeedsRebuild.store(true);
        impl->pcmCV.notify_all();
    }
}

void BassPreRenderEngine::SetPlaybackSpeed(float speed) {
    if (!impl) return;
    float old = impl->playbackSpeed;
    impl->playbackSpeed = std::max(0.01f, speed);
    if (impl->cfg.mode == AudioMode::BassMIDI_PreRender && impl->prRunning.load() && old != impl->playbackSpeed) {
        impl->prNeedsRebuild.store(true);
        impl->pcmCV.notify_all();
    }
}

// In-place buffer resize (Zero stream rebuild!)
void BassPreRenderEngine::SetPreRenderBufferSec(float sec) { 
    if (!impl) return;
    float old = impl->cfg.preRenderBufferSec;
    impl->cfg.preRenderBufferSec = std::clamp(sec, 1.0f, 1800.0f); 
    if (impl->cfg.mode == AudioMode::BassMIDI_PreRender && impl->prRunning.load() && old != impl->cfg.preRenderBufferSec) {
        impl->prNeedsResize.store(true);
        impl->pcmCV.notify_all();
    }
}

void BassPreRenderEngine::SetLowBufferMode(bool on) { if (impl) impl->cfg.lowBufferMode = on; }

AudioMode BassPreRenderEngine::GetActiveMode() const { return impl ? impl->cfg.mode : AudioMode::KDMAPI; }

// SoundFont updates directly on live streams (Zero stream rebuild!)
bool BassPreRenderEngine::AddSoundFont(const std::string& path) {
    if (!impl) return false;
    SoundFontEntry fe;
    fe.path    = path;
    fe.enabled = true;
    if (!impl->LoadFont(fe)) {
        std::cerr << "[BassEngine] SoundFont load failed: " << path << "\n";
        return false;
    }
    std::lock_guard<std::mutex> lk(impl->fontMutex);
    impl->fonts.push_back(std::move(fe));
    impl->ApplyFontsLocked(); 
    return true;
}

void BassPreRenderEngine::RemoveSoundFont(size_t index) {
    if (!impl) return;
    std::lock_guard<std::mutex> lk(impl->fontMutex);
    if (index >= impl->fonts.size()) return;
    impl->UnloadFont(impl->fonts[index]);
    impl->fonts.erase(impl->fonts.begin() + (ptrdiff_t)index);
    impl->ApplyFontsLocked(); 
}

void BassPreRenderEngine::MoveSoundFontUp(size_t index) {
    if (!impl || index == 0) return;
    std::lock_guard<std::mutex> lk(impl->fontMutex);
    if (index >= impl->fonts.size()) return;
    std::swap(impl->fonts[index], impl->fonts[index - 1]);
    impl->ApplyFontsLocked(); 
}

void BassPreRenderEngine::MoveSoundFontDown(size_t index) {
    if (!impl) return;
    std::lock_guard<std::mutex> lk(impl->fontMutex);
    if (index + 1 >= impl->fonts.size()) return;
    std::swap(impl->fonts[index], impl->fonts[index + 1]);
    impl->ApplyFontsLocked(); 
}

void BassPreRenderEngine::SetSoundFontEnabled(size_t index, bool on) {
    if (!impl) return;
    std::lock_guard<std::mutex> lk(impl->fontMutex);
    if (index >= impl->fonts.size()) return;
    impl->fonts[index].enabled = on;
    impl->ApplyFontsLocked(); 
}

const std::vector<SoundFontEntry>& BassPreRenderEngine::GetSoundFonts() const {
    static const std::vector<SoundFontEntry> empty;
    return impl ? impl->fonts : empty;
}

void BassPreRenderEngine::ReloadAllSoundFonts() {
    if (!impl) return;
    std::lock_guard<std::mutex> lk(impl->fontMutex);
    for (auto& fe : impl->fonts) impl->LoadFont(fe);
    impl->ApplyFontsLocked(); 
}

// Zero-copy start: accepts direct pointer to external events (Saves 1.2+ GB RAM!)
void BassPreRenderEngine::StartPreRender(const void* rawEvents, size_t eventCount, int ppq, uint32_t initialTempo, uint64_t totalMicros) {
    if (!impl || impl->cfg.mode != AudioMode::BassMIDI_PreRender) return;
    CancelPreRender();

    impl->rawEvents = static_cast<const MidiEvent*>(rawEvents);
    impl->rawEventCount = eventCount;
    impl->cachedPpq = (uint16_t)std::clamp(ppq, 1, 65535);
    impl->cachedInitialTempo = initialTempo & 0x00FFFFFF;
    impl->cachedTotalMicros = totalMicros;
    impl->lastRenderedSpeed = impl->playbackSpeed;

    impl->BuildTempoMap();

    const uint32_t sr = impl->cfg.sampleRate;
    DWORD device = BASS_GetDevice(); 

    {
        std::lock_guard<std::mutex> lk(impl->pcmMutex);
        size_t bufferSize = (size_t)(impl->cfg.preRenderBufferSec * sr * 2); 
        if (bufferSize < sr * 2) bufferSize = sr * 2; 
        impl->pcm.assign(bufferSize, 0.0f);
        impl->pcmWritePos = 0;
        impl->pcmReadPos = 0;
        impl->seekReq.store(false);
    }

    if (impl->pushStream) { BASS_StreamFree(impl->pushStream); }
    impl->pushStream = BASS_StreamCreate(sr, 2, BASS_SAMPLE_FLOAT, PreRenderStreamProc, impl);
    
    if (impl->pushStream) {
        BASS_ChannelSetAttribute(impl->pushStream, BASS_ATTRIB_VOL, impl->volume);
    }

    impl->prProgress.store(0.0f);
    impl->prDone.store(false);
    impl->prError.store(false);
    impl->prRunning.store(true);
    impl->prSeekFlush.store(false);
    impl->prNeedsRebuild.store(false);
    impl->prNeedsResize.store(false);

    impl->prThread = std::thread([this, device, sr]() mutable {
        BASS_SetDevice(device);

        auto buildStream = [&]() -> HSTREAM {
            HSTREAM s = BASS_MIDI_StreamCreate(16, BASS_STREAM_DECODE | BASS_SAMPLE_FLOAT, sr);
            if (s) {
                BASS_ChannelSetAttribute(s, BASS_ATTRIB_MIDI_VOICES, static_cast<float>(impl->cfg.voices));
                std::lock_guard<std::mutex> lk(impl->fontMutex);
                impl->decStream = s;
                impl->ApplyFontsLocked();
            }
            return s;
        };

        HSTREAM localDec = buildStream();
        if (!localDec) {
            std::lock_guard<std::mutex> lk(impl->prMsgMutex);
            impl->prErrorMsg = "BASS_MIDI_StreamCreate failed: " + std::to_string(BASS_ErrorGetCode());
            impl->prError.store(true);
            impl->prRunning.store(false);
            return;
        }

        uint64_t totalDecodedFrames = 0;
        size_t currentEventIdx = 0;
        bool trackEnd = false;
        QWORD decodedBytes = 0;
        
        double totalSecs = impl->TickToSeconds((impl->rawEventCount > 0) ? impl->rawEvents[impl->rawEventCount - 1].tick : 0);
        QWORD expectedTotalBytes = (QWORD)((totalSecs / impl->lastRenderedSpeed) * sr * 2 * sizeof(float));
        expectedTotalBytes += (QWORD)(3.0 * sr * 2 * sizeof(float)); // Tail padding
        expectedTotalBytes -= expectedTotalBytes % (2 * sizeof(float));
        QWORD totalBytes = expectedTotalBytes;

        std::vector<float> chunk(kDecodeChunk / sizeof(float));
        
        auto sendEvent = [&](const MidiEvent& ev) {
            auto et = static_cast<EventType>(ev.type);
            bool skip = false;
            if (et == EventType::NOTE_ON) {
                uint8_t vel = ev.getVelocity();
                if (vel > 0 && vel <= impl->cfg.velocityIgnore) skip = true;
            } else if (!impl->cfg.sfxEnabled) {
                if (et == EventType::CC || et == EventType::PITCH_BEND || et == EventType::PROGRAM_CHANGE || et == EventType::CHANNEL_PRESSURE) skip = true;
            }
            if (skip) return;

            if (et == EventType::NOTE_ON) {
                uint32_t msg = (0x90 | ev.channel) | (ev.getNote() << 8) | (ev.getVelocity() << 16);
                BASS_MIDI_StreamEvents(localDec, BASS_MIDI_EVENTS_RAW, &msg, 3);
            } else if (et == EventType::NOTE_OFF) {
                uint32_t msg = (0x80 | ev.channel) | (ev.getNote() << 8) | (ev.getVelocity() << 16);
                BASS_MIDI_StreamEvents(localDec, BASS_MIDI_EVENTS_RAW, &msg, 3);
            } else if (et == EventType::CC) {
                uint32_t msg = (0xB0 | ev.channel) | (ev.getCCController() << 8) | (ev.getCCValue() << 16);
                BASS_MIDI_StreamEvents(localDec, BASS_MIDI_EVENTS_RAW, &msg, 3);
            } else if (et == EventType::PITCH_BEND) {
                uint32_t msg = (0xE0 | ev.channel) | (ev.getPitchBendLSB() << 8) | (ev.getPitchBendMSB() << 16);
                BASS_MIDI_StreamEvents(localDec, BASS_MIDI_EVENTS_RAW, &msg, 3);
            } else if (et == EventType::PROGRAM_CHANGE) {
                uint32_t msg = (0xC0 | ev.channel) | (ev.getValue() << 8);
                BASS_MIDI_StreamEvents(localDec, BASS_MIDI_EVENTS_RAW, &msg, 3);
            } else if (et == EventType::SYSEX) {
                const auto& sdata = GetSysExData(ev.getValue());
                if (sdata.size() > 1 && sdata[0] == 0xF0) {
                    BASS_MIDI_StreamEvents(localDec, BASS_MIDI_EVENTS_RAW, sdata.data(), (DWORD)sdata.size());
                }
            }
        };

        auto flushToTime = [&](double physicalTimeSecs) {
            BASS_ChannelSetPosition(localDec, 0, BASS_POS_BYTE); // Force clears current buffer voices 
            double targetVirtualSecs = physicalTimeSecs * impl->lastRenderedSpeed;
            
            for (currentEventIdx = 0; currentEventIdx < impl->rawEventCount; ++currentEventIdx) {
                const auto& ev = impl->rawEvents[currentEventIdx];
                double evVirtual = impl->TickToSeconds(ev.tick);
                
                // FIX 1: Make strictly less (- 1e-9) to prevent swallowing notes perfectly on the seek line
                if (evVirtual < targetVirtualSecs - 1e-9) {
                    auto et = static_cast<EventType>(ev.type);
                    if (et == EventType::NOTE_ON || et == EventType::NOTE_OFF) {
                        continue; // Protect against volume blasts (do not force queue past notes)
                    }
                    sendEvent(ev);
                } else {
                    break;
                }
            }
            totalDecodedFrames = (uint64_t)(physicalTimeSecs * sr);
            decodedBytes = totalDecodedFrames * 2 * sizeof(float);
        };
        
        while (impl->prRunning.load()) {
            
            if (impl->prNeedsRebuild.exchange(false)) {
                uint64_t currentVirtualMicros = this->GetPositionMicros(); 
                
                if (localDec) { BASS_StreamFree(localDec); localDec = 0; impl->decStream = 0; }
                localDec = buildStream();
                impl->lastRenderedSpeed = impl->playbackSpeed;

                if (!localDec) { impl->prError.store(true); break; }
                
                totalSecs = impl->TickToSeconds((impl->rawEventCount > 0) ? impl->rawEvents[impl->rawEventCount - 1].tick : 0);
                expectedTotalBytes = (QWORD)((totalSecs / impl->lastRenderedSpeed) * sr * 2 * sizeof(float));
                expectedTotalBytes += (QWORD)(3.0 * sr * 2 * sizeof(float));
                expectedTotalBytes -= expectedTotalBytes % (2 * sizeof(float));
                totalBytes = expectedTotalBytes;

                double targetPhysicalSecs = (currentVirtualMicros / 1000000.0) / impl->lastRenderedSpeed;
                flushToTime(targetPhysicalSecs);
                
                std::lock_guard<std::mutex> lk(impl->pcmMutex);
                std::fill(impl->pcm.begin(), impl->pcm.end(), 0.0f);
                
                // FIX 2: Multiply frames by 2! (Stereo uses 2 floats per frame)
                impl->pcmWritePos = totalDecodedFrames * 2; 
                impl->pcmReadPos = impl->pcmWritePos;
                
                impl->prSeekFlush.store(true); 
                impl->prDone.store(false);
                impl->seekReq.store(false);
                if (totalBytes > 0) impl->prProgress.store(std::min(1.0f, (float)decodedBytes / (float)totalBytes));
                continue;
            }
            
            if (impl->prNeedsResize.exchange(false)) {
                size_t desiredCapacity = (size_t)(impl->cfg.preRenderBufferSec * sr * 2);
                if (desiredCapacity < sr * 2) desiredCapacity = sr * 2;
                
                std::lock_guard<std::mutex> lk(impl->pcmMutex);
                if (impl->pcm.size() != desiredCapacity) {
                    std::vector<float> newPcm(desiredCapacity, 0.0f);
                    uint64_t avail = impl->pcmWritePos - impl->pcmReadPos;
                    if (avail > desiredCapacity) {
                        impl->pcmReadPos = impl->pcmWritePos - desiredCapacity;
                        avail = desiredCapacity;
                    }
                    for (uint64_t i = 0; i < avail; ++i) {
                        uint64_t absPos = impl->pcmReadPos + i;
                        newPcm[absPos % desiredCapacity] = impl->pcm[absPos % impl->pcm.size()];
                    }
                    impl->pcm = std::move(newPcm);
                }
            }

            if (impl->seekReq.exchange(false)) {
                uint64_t targetVirtualMicros = impl->seekTargetMicros.load();
                double targetPhysicalSecs = (targetVirtualMicros / 1000000.0) / impl->lastRenderedSpeed;
                
                flushToTime(targetPhysicalSecs);
                
                std::lock_guard<std::mutex> lk(impl->pcmMutex);
                
                // FIX 3: Multiply frames by 2! 
                impl->pcmWritePos = totalDecodedFrames * 2; 
                impl->pcmReadPos = impl->pcmWritePos;
                
                impl->prDone.store(false);
            }

            uint64_t space = 0;
            uint64_t capacity = impl->pcm.size();
            const uint64_t minSpace = kDecodeChunk / sizeof(float);
            {
                std::unique_lock<std::mutex> lk(impl->pcmMutex);
                impl->pcmCV.wait(lk, [&]{ 
                    return !impl->prRunning.load() || impl->seekReq.load() || impl->prNeedsRebuild.load() || impl->prNeedsResize.load() || (capacity - (impl->pcmWritePos - impl->pcmReadPos) >= minSpace); 
                });
                
                if (!impl->prRunning.load()) break;
                if (impl->seekReq.load() || impl->prNeedsRebuild.load() || impl->prNeedsResize.load()) continue; 
                space = capacity - (impl->pcmWritePos - impl->pcmReadPos);
            }

            if (space == 0) continue;

            uint64_t maxAskFloats = std::min((uint64_t)(kDecodeChunk / sizeof(float)), space);
            uint64_t maxAskFrames = maxAskFloats / 2; 
            if (maxAskFrames == 0) continue;

                        uint64_t framesToRender = maxAskFrames;
            double currentPhysicalTime = (double)totalDecodedFrames / sr;
            
            if (currentEventIdx < impl->rawEventCount) {
                // 1. Send all events that fall on or before the current physical time
                while (currentEventIdx < impl->rawEventCount) {
                    const auto& ev = impl->rawEvents[currentEventIdx];
                    double evVirt = impl->TickToSeconds(ev.tick);
                    double evPhys = evVirt / impl->lastRenderedSpeed;
                    
                    // Added +1e-9 epsilon for floating point safety
                    if (evPhys <= currentPhysicalTime + 1e-9) {
                        sendEvent(ev);
                        currentEventIdx++;
                    } else {
                        break;
                    }
                }
                
                // 2. Safely calculate frames until the next event without getting stuck
                if (currentEventIdx < impl->rawEventCount) {
                    double nextEvVirt = impl->TickToSeconds(impl->rawEvents[currentEventIdx].tick);
                    double nextEvPhys = nextEvVirt / impl->lastRenderedSpeed;
                    
                    double deltaSecs = nextEvPhys - currentPhysicalTime;
                    if (deltaSecs <= 0.0) deltaSecs = 0.0;
                    
                    // Use std::ceil to ensure we cover the remaining fractional frame
                    uint64_t diffFrames = (uint64_t)std::ceil(deltaSecs * sr);
                    
                    // CRITICAL FIX: We must NEVER render 0 frames, otherwise the thread stalls!
                    if (diffFrames == 0) diffFrames = 1;
                    
                    if (diffFrames < framesToRender) {
                        framesToRender = diffFrames;
                    }
                }
            } else if (!trackEnd) {
                trackEnd = true;
                for (uint8_t ch = 0; ch < 16; ++ch) {
                    uint32_t msg1 = (0xB0 | ch) | (123 << 8) | (0 << 16);
                    BASS_MIDI_StreamEvents(localDec, BASS_MIDI_EVENTS_RAW, &msg1, 3);
                    uint32_t msg2 = (0xB0 | ch) | (64 << 8) | (0 << 16);
                    BASS_MIDI_StreamEvents(localDec, BASS_MIDI_EVENTS_RAW, &msg2, 3);
                }
            }

            // Track Finish condition: Safely wait when the track is completely rendered
            if (currentEventIdx >= impl->rawEventCount && (totalDecodedFrames * 2 * sizeof(float)) >= totalBytes) {
                impl->prDone.store(true);
                impl->prProgress.store(1.0f);
                std::unique_lock<std::mutex> lk(impl->pcmMutex);
                impl->pcmCV.wait(lk, [&]{ return !impl->prRunning.load() || impl->seekReq.load() || impl->prNeedsRebuild.load() || impl->prNeedsResize.load(); });
                continue;
            }

            // Fallback safety
            if (framesToRender == 0) framesToRender = 1;

            DWORD askBytes = (DWORD)(framesToRender * 2 * sizeof(float));
            DWORD got = 0;
            if (askBytes > 0) {
                got = BASS_ChannelGetData(localDec, chunk.data(), askBytes | BASS_DATA_FLOAT);
                if (got == (DWORD)-1) got = 0;
            }
            
            if (got == 0 && currentEventIdx >= impl->rawEventCount && totalDecodedFrames * 2 * sizeof(float) >= totalBytes) {
                impl->prDone.store(true);
                impl->prProgress.store(1.0f);
                std::unique_lock<std::mutex> lk(impl->pcmMutex);
                impl->pcmCV.wait(lk, [&]{ return !impl->prRunning.load() || impl->seekReq.load() || impl->prNeedsRebuild.load() || impl->prNeedsResize.load(); });
                continue;
            }
            
            uint64_t gotFloats = got / sizeof(float);
            uint64_t gotFrames = gotFloats / 2;

            if (gotFloats > 0) {
                std::lock_guard<std::mutex> lk(impl->pcmMutex);
                uint64_t writeIdx = impl->pcmWritePos % capacity;
                uint64_t firstPart = std::min(gotFloats, capacity - writeIdx);
                
                memcpy(&impl->pcm[writeIdx], chunk.data(), firstPart * sizeof(float));
                if (firstPart < gotFloats) {
                    memcpy(&impl->pcm[0], chunk.data() + firstPart, (gotFloats - firstPart) * sizeof(float));
                }
                impl->pcmWritePos += gotFloats;
            }
            
            totalDecodedFrames += gotFrames;
            decodedBytes = totalDecodedFrames * 2 * sizeof(float);
            if (totalBytes > 0) impl->prProgress.store(std::min(1.0f, (float)decodedBytes / (float)totalBytes));

            {
                uint64_t ringCapacity = impl->pcm.size();
                uint64_t used         = 0;
                { std::lock_guard<std::mutex> lk(impl->pcmMutex); used = impl->pcmWritePos - impl->pcmReadPos; }

                if (used > ringCapacity * 8 / 10) std::this_thread::yield(); 

                if (localDec) {
                    double health = (double)used / 2.0 / impl->cfg.sampleRate;
                    double virtualHealth = health * (double)impl->lastRenderedSpeed;
                    const double fullSec = 2.0;
                    int minV = impl->cfg.lowBufferMinVoices;
                    int maxV = impl->cfg.voices;
                    int targetVoices;
                    if (virtualHealth >= fullSec) {
                        targetVoices = maxV;
                    } else {
                        float t = (float)(virtualHealth / fullSec);
                        targetVoices = (int)(minV + t * (maxV - minV));
                        targetVoices = std::clamp(targetVoices, minV, maxV);
                    }
                    static int s_lastVoices = -1;
                    if (targetVoices != s_lastVoices) {
                        BASS_ChannelSetAttribute(localDec, BASS_ATTRIB_MIDI_VOICES, (float)targetVoices);
                        s_lastVoices = targetVoices;
                    }
                }
            }
        }
        if (localDec) {
            BASS_StreamFree(localDec);
            impl->decStream = 0;
        }

        if (!impl->prRunning.load()) return;
        impl->prRunning.store(false);
    });
}

void BassPreRenderEngine::CancelPreRender() {
    if (!impl) return;
    impl->prRunning.store(false);
    impl->pcmCV.notify_all(); 
    if (impl->prThread.joinable()) impl->prThread.join();
}

PreRenderStatus BassPreRenderEngine::GetPreRenderStatus() const {
    PreRenderStatus s{};
    if (!impl) return s;
    s.busy     = impl->prRunning.load();
    s.progress = impl->prProgress.load();
    s.done     = impl->prDone.load();
    s.error    = impl->prError.load();
    if (s.error) {
        std::lock_guard<std::mutex> lk(impl->prMsgMutex);
        s.errorMsg = impl->prErrorMsg;
    }
    return s;
}

double BassPreRenderEngine::GetBufferHealthSeconds() const {
    if (!impl || impl->cfg.mode != AudioMode::BassMIDI_PreRender) return 0.0;
    std::lock_guard<std::mutex> lk(impl->pcmMutex);
    if (impl->pcmWritePos >= impl->pcmReadPos) {
        return (double)(impl->pcmWritePos - impl->pcmReadPos) / 2.0 / impl->cfg.sampleRate;
    }
    return 0.0;
}

void BassPreRenderEngine::SendMidiData(uint32_t msg) {
    if (!impl || !impl->midiStream) return;
    const uint8_t status  = msg & 0xFF;
    const uint8_t data2   = (msg >> 16) & 0xFF;
    double bufHealth = GetBufferHealthSeconds();
    uint8_t velIgnore = impl->GetDynamicVelIgnore(bufHealth);
    if ((status & 0xF0) == 0x90 && data2 <= velIgnore && data2 > 0) return;
    if (!impl->cfg.sfxEnabled) {
        uint8_t type = status & 0xF0;
        if (type == 0xB0 || type == 0xE0 || type == 0xC0 || type == 0xD0) return;
    }
    BASS_MIDI_StreamEvents(impl->midiStream, BASS_MIDI_EVENTS_RAW, &msg, 3);
}

void BassPreRenderEngine::SendSysEx(const void* data, size_t length) {
    if (!impl || !impl->midiStream || !data || length == 0) return;
    BASS_MIDI_StreamEvents(impl->midiStream, BASS_MIDI_EVENTS_RAW, data, (DWORD)length);
}

void DispatchSysExOut(const void* data, size_t length) {
    if (!data || length == 0) return;
    if (g_BassEngine.IsInitialized()) {
        AudioMode mode = g_BassEngine.GetActiveMode();
        if (mode == AudioMode::BassMIDI_RT) {
            g_BassEngine.SendSysEx(data, length);
            return;
        } else if (mode == AudioMode::BassMIDI_PreRender || mode == AudioMode::SpectatorAudio) {
            return;
        }
    }

    struct LocalMIDIHDR {
        char*         lpData;
        DWORD         dwBufferLength;
        DWORD         dwBytesRecorded;
        DWORD_PTR     dwUser;
        DWORD         dwFlags;
        LocalMIDIHDR* lpNext;
        DWORD_PTR     reserved;
        DWORD         dwOffset;
        DWORD_PTR     dwReserved[8];
    };

    typedef unsigned long (__stdcall *SendDirectLongDataFunc)(LocalMIDIHDR*);
    static SendDirectLongDataFunc pSendDirectLongData = nullptr;
    static bool resolved = false;
    if (!resolved) {
        HMODULE hMod = GetModuleHandleA("OmniMIDI");
        if (!hMod) hMod = GetModuleHandleA("KDMAPI");
        if (hMod) pSendDirectLongData = (SendDirectLongDataFunc)GetProcAddress(hMod, "SendDirectLongData");
        resolved = true;
    }

    if (pSendDirectLongData) {
        LocalMIDIHDR hdr{};
        hdr.lpData = const_cast<char*>(static_cast<const char*>(data));
        hdr.dwBufferLength = (DWORD)length;
        hdr.dwBytesRecorded = (DWORD)length;
        pSendDirectLongData(&hdr);
    }
}

void BassPreRenderEngine::Play() {
    if (!impl) return;
    if (impl->cfg.mode == AudioMode::SpectatorAudio && impl->spectatorStream) {
        BASS_ChannelPlay(impl->spectatorStream, FALSE);
    } else if (impl->cfg.mode == AudioMode::BassMIDI_PreRender) {
        if (!impl->pushStream) return;
        bool restart = impl->prSeekFlush.exchange(false);
        BASS_ChannelPlay(impl->pushStream, restart ? TRUE : FALSE);
    } else if (impl->midiStream) {
        BASS_ChannelPlay(impl->midiStream, FALSE);
    }
}

void BassPreRenderEngine::Pause() {
    if (!impl) return;
    HSTREAM s = (impl->cfg.mode == AudioMode::SpectatorAudio) ? impl->spectatorStream : 
                (impl->cfg.mode == AudioMode::BassMIDI_PreRender) ? impl->pushStream : impl->midiStream;
    if (s) BASS_ChannelPause(s);
}

void BassPreRenderEngine::Stop() {
    if (!impl) return;
    HSTREAM s = (impl->cfg.mode == AudioMode::SpectatorAudio) ? impl->spectatorStream : 
                (impl->cfg.mode == AudioMode::BassMIDI_PreRender) ? impl->pushStream : impl->midiStream;
    if (s) { 
        BASS_ChannelStop(s); 
        if (impl->cfg.mode == AudioMode::BassMIDI_PreRender) {
            impl->seekTargetMicros.store(0);
            impl->seekReq.store(true);
            impl->pcmCV.notify_all();
            impl->prSeekFlush.store(true);
        } else {
            BASS_ChannelSetPosition(s, 0, BASS_POS_BYTE); 
        }
    }
}

void BassPreRenderEngine::SeekTo(uint64_t seekVirtualMicros) {
    if (!impl) return;
    if (impl->cfg.mode == AudioMode::SpectatorAudio && impl->spectatorStream) {
        QWORD bytePos = BASS_ChannelSeconds2Bytes(impl->spectatorStream, (double)seekVirtualMicros / 1'000'000.0);
        BASS_ChannelSetPosition(impl->spectatorStream, bytePos, BASS_POS_BYTE);
    } else if (impl->cfg.mode == AudioMode::BassMIDI_PreRender) {
        if (impl->pushStream) {
            BASS_ChannelStop(impl->pushStream);

            uint64_t targetPhysicalMicros = (uint64_t)(seekVirtualMicros / impl->lastRenderedSpeed);
            uint64_t targetSamples = (uint64_t)((targetPhysicalMicros / 1000000.0) * impl->cfg.sampleRate * 2);
            targetSamples &= ~1ULL;

            {
                std::lock_guard<std::mutex> lk(impl->pcmMutex);
                impl->pcmWritePos = targetSamples;
                impl->pcmReadPos  = targetSamples;
            }

            impl->seekTargetMicros.store(seekVirtualMicros);
            impl->seekReq.store(true);
            impl->pcmCV.notify_all(); 
            impl->prSeekFlush.store(true);
        }
    } else if (impl->midiStream) {
        QWORD bytePos = BASS_ChannelSeconds2Bytes(impl->midiStream, (double)seekVirtualMicros / 1'000'000.0);
        BASS_ChannelSetPosition(impl->midiStream, bytePos, BASS_POS_BYTE);
    }
}

uint64_t BassPreRenderEngine::TickToMicros(uint32_t tick) const {
    if (!impl) return 0;
    std::lock_guard<std::mutex> lk(impl->tempoMutex);
    if (impl->tempoMap.empty()) return 0;

    auto it = std::upper_bound(impl->tempoMap.begin(), impl->tempoMap.end(), tick,
        [](uint32_t val, const TempoPoint& pt) { return val < pt.tick; });

    if (it == impl->tempoMap.begin()) return 0;
    const auto& pt = *(it - 1);

    double deltaTick = (tick >= pt.tick) ? (double)(tick - pt.tick) : 0.0;
    double ppqVal = impl->cachedPpq > 0 ? (double)impl->cachedPpq : 480.0;

    double secs = pt.startSecs + (deltaTick * ((double)pt.tempoMicros / 1000000.0)) / ppqVal;
    return (uint64_t)(secs * 1000000.0);
}

uint32_t BassPreRenderEngine::MicrosToTick(uint64_t micros) const {
    if (!impl) return 0;
    std::lock_guard<std::mutex> lk(impl->tempoMutex);
    if (impl->tempoMap.empty()) return 0;

    double targetSecs = (double)micros / 1000000.0;
    auto it = std::upper_bound(impl->tempoMap.begin(), impl->tempoMap.end(), targetSecs,
        [](double val, const TempoPoint& pt) { return val < pt.startSecs; });

    if (it == impl->tempoMap.begin()) return 0;
    const auto& pt = *(it - 1);

    double deltaSecs = (targetSecs >= pt.startSecs) ? (targetSecs - pt.startSecs) : 0.0;
    double ppqVal = impl->cachedPpq > 0 ? (double)impl->cachedPpq : 480.0;

    return pt.tick + (uint32_t)((deltaSecs * ppqVal) / ((double)pt.tempoMicros / 1000000.0));
}

uint32_t BassPreRenderEngine::GetPositionTick() const {
    return MicrosToTick(GetPositionMicros());
}

void BassPreRenderEngine::SeekToTick(uint32_t tick) {
    SeekTo(TickToMicros(tick));
}

const std::vector<TempoPoint>& BassPreRenderEngine::GetTempoMap() const {
    static const std::vector<TempoPoint> empty;
    return impl ? impl->tempoMap : empty;
}

bool BassPreRenderEngine::IsPlaying() const {
    if (!impl) return false;
    HSTREAM s = (impl->cfg.mode == AudioMode::SpectatorAudio) ? impl->spectatorStream :
                (impl->cfg.mode == AudioMode::BassMIDI_PreRender) ? impl->pushStream : impl->midiStream;
    return s && (BASS_ChannelIsActive(s) == BASS_ACTIVE_PLAYING);
}

bool BassPreRenderEngine::IsPaused() const {
    if (!impl) return false;
    HSTREAM s = (impl->cfg.mode == AudioMode::SpectatorAudio) ? impl->spectatorStream :
                (impl->cfg.mode == AudioMode::BassMIDI_PreRender) ? impl->pushStream : impl->midiStream;
    return s && (BASS_ChannelIsActive(s) == BASS_ACTIVE_PAUSED);
}

uint64_t BassPreRenderEngine::GetPositionMicros() const {
    if (!impl) return 0;
    if (impl->cfg.mode == AudioMode::SpectatorAudio && impl->spectatorStream) {
        QWORD pos = BASS_ChannelGetPosition(impl->spectatorStream, BASS_POS_BYTE);
        if (pos == (QWORD)-1) return 0;
        return (uint64_t)(BASS_ChannelBytes2Seconds(impl->spectatorStream, pos) * 1'000'000.0);
    } else if (impl->cfg.mode == AudioMode::BassMIDI_PreRender && impl->pushStream) {
        DWORD queuedBytes = BASS_ChannelGetData(impl->pushStream, NULL, BASS_DATA_AVAILABLE);
        if (queuedBytes == (DWORD)-1) queuedBytes = 0;
        
        int64_t floatPos = 0;
        {
            std::lock_guard<std::mutex> lk(impl->pcmMutex);
            floatPos = (int64_t)impl->pcmReadPos - (queuedBytes / sizeof(float));
        }
        if (floatPos < 0) floatPos = 0;
        uint64_t physicalMicros = (uint64_t)((double)floatPos / 2.0 / impl->cfg.sampleRate * 1'000'000.0);
        return (uint64_t)(physicalMicros * impl->lastRenderedSpeed);
    } else if (impl->midiStream) {
        QWORD pos = BASS_ChannelGetPosition(impl->midiStream, BASS_POS_BYTE);
        if (pos == (QWORD)-1) return 0;
        return (uint64_t)(BASS_ChannelBytes2Seconds(impl->midiStream, pos) * 1'000'000.0);
    }
    return 0;
}

bool BassPreRenderEngine::LoadSpectatorAudioFile(const std::string& path) {
    return impl ? impl->LoadSpectatorFile(path) : false;
}

void BassPreRenderEngine::SetVolume(float v) {
    if (!impl) return;
    impl->volume = std::clamp(v, 0.0f, 1.0f);
    if (impl->midiStream) BASS_ChannelSetAttribute(impl->midiStream, BASS_ATTRIB_VOL, impl->volume);
    if (impl->pushStream) BASS_ChannelSetAttribute(impl->pushStream, BASS_ATTRIB_VOL, impl->volume);
    if (impl->spectatorStream) BASS_ChannelSetAttribute(impl->spectatorStream, BASS_ATTRIB_VOL, impl->volume);
}

float BassPreRenderEngine::GetVolume() const {
    return impl ? impl->volume : 1.0f;
}

#endif // _WIN32