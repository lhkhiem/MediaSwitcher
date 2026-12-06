#pragma once

#include <cstdint>
#include <atomic>
#include <filesystem>
#include <string>

class ObsContext;
struct ObsCatalogSource;
struct obs_source;
struct obs_view;
struct calldata;
typedef struct obs_source obs_source_t;
typedef struct obs_view obs_view_t;
typedef struct calldata calldata_t;

enum class ObsPlaybackState {
    None, Opening, Buffering, Playing, Paused, Stopped, Ended, Error,
};

enum class ObsRenderMode {
    AspectFit,
    FitToScreen,
    AspectFill,
};

class ObsPlaybackBackend final {
public:
    explicit ObsPlaybackBackend(ObsContext& context);
    ~ObsPlaybackBackend();
    ObsPlaybackBackend(const ObsPlaybackBackend&) = delete;
    ObsPlaybackBackend& operator=(const ObsPlaybackBackend&) = delete;

    bool open(const std::filesystem::path& path, bool startPaused = false);
    bool open(const ObsCatalogSource& source, bool startPaused = false);
    void close();
    void play();
    void restart();
    void pause();
    void enforcePendingPause();
    void stop();
    bool seekMs(int64_t milliseconds);
    int64_t positionMs() const;
    int64_t durationMs() const;
    ObsPlaybackState state() const;
    bool isAvailable() const;
    bool isOpen() const;
    bool supportsTransport() const { return m_supportsTransport; }
    bool supportsAudio() const { return m_supportsAudio; }
    bool isLiveInput() const { return m_liveInput; }
    bool hasVideoFrame() const;
    const std::filesystem::path& mediaPath() const { return m_path; }
    void setLooping(bool enabled);
    bool isLooping() const { return m_looping; }
    bool hasEnded() const {
        if (m_mediaEnded.load()) return true;
        if (m_source && m_supportsTransport) {
            const ObsPlaybackState st = state();
            if (st == ObsPlaybackState::Ended) return true;
            const int64_t dur = durationMs();
            if (dur > 0 && positionMs() >= dur - 100) return true;
        }
        return false;
    }
    void setAudioOutputEnabled(bool enabled);
    bool isAudioOutputEnabled() const { return m_audioOutputEnabled; }
    void setVolume(float volume);
    float volume() const;
    float takeLeftAudioPeak();
    float takeRightAudioPeak();
    obs_source_t* nativeSource() const { return m_source; }
    void setRenderSource(obs_source_t* source);
    void resetRenderSource();
    void setRenderMode(ObsRenderMode mode) { m_renderMode.store(mode); }
    ObsRenderMode renderMode() const { return m_renderMode.load(); }
    void render(uint32_t width, uint32_t height) const;
    void renderAspectFit(uint32_t width, uint32_t height) const;
    void renderRect(int x, int y, uint32_t width, uint32_t height) const;
    void logDiagnostics() const;

private:
    static ObsPlaybackState mapState(int obsState);
    static void onMediaStarted(void* data, calldata_t* calldata);
    static void onMediaEnded(void* data, calldata_t* calldata);
    static void onAudioCaptured(void* data, obs_source_t* source, const struct audio_data* audioData, bool muted);
    bool setAudioMonitoring(bool enabled);
    bool openConfiguredSource(const char* sourceType, struct obs_data* settings, const std::filesystem::path& reference, bool startPaused,
                              bool supportsTransport, bool supportsAudio, bool liveInput);
    void connectMediaSignals();
    void disconnectMediaSignals();
    void connectAudioCapture();
    void disconnectAudioCapture();
    void renderRectWithMode(int x, int y, uint32_t width, uint32_t height, ObsRenderMode mode) const;
    void enforcePendingSeek();

    ObsContext& m_context;
    obs_source_t* m_source{nullptr};
    obs_view_t* m_view{nullptr};
    std::filesystem::path m_path;
    bool m_looping{false};
    bool m_audioOutputEnabled{true};
    bool m_audioMonitoringEnabled{false};
    bool m_sourceActive{false};
    bool m_mediaSignalsConnected{false};
    bool m_audioCaptureConnected{false};
    bool m_supportsTransport{true};
    bool m_supportsAudio{true};
    bool m_liveInput{false};
    float m_volume{1.0f};
    std::atomic_bool m_pauseRequested{false};
    std::atomic_bool m_mediaEnded{false};
    std::atomic_int64_t m_pendingSeekMs{-1};
    std::atomic_int m_pendingSeekAttempts{0};
    std::atomic<float> m_leftAudioPeak{0.0f};
    std::atomic<float> m_rightAudioPeak{0.0f};
    std::atomic<ObsRenderMode> m_renderMode{ObsRenderMode::AspectFit};
};
