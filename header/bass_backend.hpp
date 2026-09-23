// bass_backend.hpp — High-Performance BassMIDI Engine for Extreme Black MIDIs
#pragma once
#ifdef _WIN32

#include <string>
#include <vector>
#include <cstdint>
#include <atomic>
#include <thread>
#include <mutex>
#include <functional>
#include <algorithm>

// ── Audio backend mode ────────────────────────────────────────────────────────
enum class AudioMode : uint8_t {
    KDMAPI           = 0,  // KDMAPI / OmniMIDI
    BassMIDI_RT,           // BassMIDI Real-Time
    BassMIDI_PreRender,    // BassMIDI Pre-Render
    SpectatorAudio,        // External audio file (MP3/OGG/FLAC/WAV)
};

// ── Soundfont entry ───────────────────────────────────────────────────────────
struct SoundFontEntry {
    std::string path;
    bool        enabled = true;
    int         bank    = -1;   
    int         preset  = -1;   
    uint32_t    handle  = 0;    
};

// ── Engine configuration ──────────────────────────────────────────────────────
struct BassConfig {
    AudioMode mode               = AudioMode::KDMAPI;

    // Pre-render
    float    preRenderBufferSec  = 60.0f;  
    int      voices              = 512;    
    uint8_t  velocityIgnore      = 2;      
    bool     lowBufferMode       = false;  
    bool     sfxEnabled          = true;   

    // Audio device settings
    uint32_t sampleRate          = 48000;
    int      latencyMs           = 10;

    int      lowBufferMinVoices  = 16;
    float    lowVelScaleMaxSec   = 0.5f;
};

// ── Pre-render status ─────────────────────────────────────────────────────────
struct PreRenderStatus {
    bool        busy     = false;
    float       progress = 0.0f;   
    bool        done     = false;
    bool        error    = false;
    std::string errorMsg;
};

// ── Native SMF Tempo Point ────────────────────────────────────────────────────
struct TempoPoint {
    uint32_t tick        = 0;       
    uint32_t tempoMicros = 500000;  
    uint64_t startMicros = 0;       
    double   startSecs   = 0.0;     // Analytics for perfect double precision tracking
};

// ── Analytical 64-Bit MIDI Clock (Immune to 156,250 BPM spikes) ───────────────
class MidiTempoClock {
public:
    void Init(uint16_t ppq, const std::vector<TempoPoint>& events, double speed = 1.0) {
        m_ppq = (ppq > 0) ? ppq : 480;
        m_tempoMap = events;
        m_speed = std::max(0.01, speed);

        if (m_tempoMap.empty() || m_tempoMap.back().tick != UINT32_MAX) {
            TempoPoint sentinel{};
            sentinel.tick = UINT32_MAX;
            sentinel.tempoMicros = m_tempoMap.empty() ? 500000 : m_tempoMap.back().tempoMicros;
            sentinel.startMicros = UINT64_MAX;
            sentinel.startSecs = 1e100;
            m_tempoMap.push_back(sentinel);
        }

        Reset();
    }

    void Reset() {
        m_elapsedMicros = 0;
        m_tick = 0;
    }

    void SetSpeed(double speed) {
        m_speed = std::max(0.01, speed);
    }

    uint32_t AdvanceMicros(uint64_t deltaMicros) {
        m_elapsedMicros += (uint64_t)((double)deltaMicros * m_speed);
        m_tick = MicrosToTick(m_elapsedMicros);
        return m_tick;
    }

    uint32_t AdvanceSeconds(double deltaSeconds) {
        if (deltaSeconds <= 0.0) return m_tick;
        double clamped = std::min(deltaSeconds, 0.1); 
        return AdvanceMicros((uint64_t)(clamped * 1000000.0));
    }

    void SeekToTick(uint32_t targetTick) {
        m_tick = targetTick;
        m_elapsedMicros = TickToMicros(targetTick);
    }

    uint64_t TickToMicros(uint32_t tick) const {
        if (m_tempoMap.empty()) return 0;
        auto it = std::upper_bound(m_tempoMap.begin(), m_tempoMap.end(), tick,
            [](uint32_t val, const TempoPoint& pt) { return val < pt.tick; });
        if (it == m_tempoMap.begin()) return 0;
        const auto& pt = *(it - 1);
        
        double deltaTick = (tick >= pt.tick) ? (double)(tick - pt.tick) : 0.0;
        double secs = pt.startSecs + (deltaTick * ((double)pt.tempoMicros / 1000000.0)) / (double)m_ppq;
        return (uint64_t)(secs * 1000000.0);
    }

    uint32_t MicrosToTick(uint64_t micros) const {
        if (m_tempoMap.empty()) return 0;
        double targetSecs = (double)micros / 1000000.0;
        auto it = std::upper_bound(m_tempoMap.begin(), m_tempoMap.end(), targetSecs,
            [](double val, const TempoPoint& pt) { return val < pt.startSecs; });
        if (it == m_tempoMap.begin()) return 0;
        const auto& pt = *(it - 1);
        
        double deltaSecs = (targetSecs >= pt.startSecs) ? (targetSecs - pt.startSecs) : 0.0;
        return pt.tick + (uint32_t)((deltaSecs * (double)m_ppq) / ((double)pt.tempoMicros / 1000000.0));
    }

    uint32_t GetTick() const          { return m_tick; }
    uint64_t GetElapsedMicros() const { return m_elapsedMicros; }
    uint16_t GetPPQ() const           { return m_ppq; }

private:
    uint16_t                m_ppq = 480;
    uint32_t                m_tick = 0;
    uint64_t                m_elapsedMicros = 0;
    double                  m_speed = 1.0;
    std::vector<TempoPoint> m_tempoMap;
};

// ── BassPreRenderEngine ───────────────────────────────────────────────────────
class BassPreRenderEngine {
public:
    BassPreRenderEngine();
    ~BassPreRenderEngine();

    bool    Init(void* hwnd);
    void    Shutdown();
    bool    IsInitialized() const;

    void    ApplyConfig(const BassConfig& cfg);
    const   BassConfig& GetConfig() const;

    void    SetMode(AudioMode m);
    void    SetVoices(int v);                   // In-place update (No rebuild)
    void    SetVelocityIgnore(uint8_t v);       // Rebuilds decode stream only
    void    SetPreRenderBufferSec(float sec);   // In-place buffer resize (No rebuild)
    void    SetLowBufferMode(bool on);
    void    SetSfxEnabled(bool on);
    void    SetPlaybackSpeed(float speed);

    AudioMode GetActiveMode() const;

    // Soundfont controls (All updated in-place without stream rebuild)
    bool    AddSoundFont(const std::string& path);      
    void    RemoveSoundFont(size_t index);
    void    MoveSoundFontUp(size_t index);              
    void    MoveSoundFontDown(size_t index);            
    void    SetSoundFontEnabled(size_t index, bool on);
    const   std::vector<SoundFontEntry>& GetSoundFonts() const;
    void    ReloadAllSoundFonts();

    bool    LoadSpectatorAudioFile(const std::string& path);

    // Memory-saver: takes a pointer directly to your loaded events. ZERO duplicate cloning!
    void    StartPreRender(const void* rawEvents, size_t eventCount,
                           int ppq, uint32_t initialTempoBPM,
                           uint64_t totalMicros);
    void    CancelPreRender();
    PreRenderStatus GetPreRenderStatus() const;
    double  GetBufferHealthSeconds() const;

    void    SendMidiData(uint32_t msg);
    void    SendSysEx(const void* data, size_t length);

    void    Play();
    void    Pause();
    void    Stop();

    // Position controls
    void     SeekTo(uint64_t seekMicros);
    uint64_t GetPositionMicros() const;

    // Exact O(log N) integer tick calculations
    uint32_t GetPositionTick() const;
    void     SeekToTick(uint32_t tick);
    uint64_t TickToMicros(uint32_t tick) const;
    uint32_t MicrosToTick(uint64_t micros) const;
    const std::vector<TempoPoint>& GetTempoMap() const;

    bool     IsPlaying()  const;
    bool     IsPaused()   const;

    void     SetVolume(float v);
    float    GetVolume() const;

    struct Impl;
private:
    Impl* impl = nullptr;
};

extern BassPreRenderEngine g_BassEngine;

#ifndef BASS_DISPATCH_DEFINED
#define BASS_DISPATCH_DEFINED
extern "C" void SendDirectData(unsigned long data);

inline void DispatchMidiOut(uint32_t msg) {
    if (g_BassEngine.IsInitialized()) {
        AudioMode mode = g_BassEngine.GetActiveMode();
        if (mode == AudioMode::BassMIDI_RT) {
            g_BassEngine.SendMidiData(msg);
        } else if (mode == AudioMode::KDMAPI) {
            SendDirectData((unsigned long)msg);
        }
    } else {
        SendDirectData((unsigned long)msg);
    }
}

void DispatchSysExOut(const void* data, size_t length);
#endif // BASS_DISPATCH_DEFINED

#endif // _WIN32