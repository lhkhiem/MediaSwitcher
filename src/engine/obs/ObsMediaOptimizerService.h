#pragma once

#include "engine/obs/ObsSourceCatalog.h"

#include <QObject>
#include <QSize>
#include <QString>
#include <QThreadPool>

#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <unordered_map>
#include <unordered_set>

class QProcess;

/**
 * Optimizes oversized local images and 4K+/heavy-codec videos (.mp4/.mov/etc.)
 * in the background down to FullHD (1920x1080 / 1080x1920) cached proxy files
 * so LED P4 playback stays smooth without touching the operator's original files.
 */
class ObsMediaOptimizerService final : public QObject {
    Q_OBJECT

public:
    explicit ObsMediaOptimizerService(QObject* parent = nullptr);
    ~ObsMediaOptimizerService() override;

    static bool isOptimizationEnabled();
    static void setOptimizationEnabled(bool enabled);
    static QSize computeFullHdTargetSize(int width, int height,
                                         int maxLongSide = 1920,
                                         int maxShortSide = 1080);

    void optimizeSource(uint64_t sourceId,
                        const std::filesystem::path& sourcePath,
                        ObsCatalogSourceType type,
                        const std::filesystem::path& cacheDirectory,
                        bool force = false);
    void cancel(uint64_t sourceId);
    void cancelAll();
    bool isBusy(uint64_t sourceId) const;

signals:
    void progressChanged(quint64 sourceId, int percent, const QString& statusText);
    void optimizedReady(quint64 sourceId, const QString& optimizedFilePath);
    void optimizationSkipped(quint64 sourceId);
    void optimizationFailed(quint64 sourceId, const QString& errorMessage);

private:
    enum class VideoStage { Probing, Transcoding };

    struct VideoJob {
        uint64_t sourceId{0};
        std::filesystem::path sourcePath;
        std::filesystem::path cacheDirectory;
        bool force{false};
        VideoStage stage{VideoStage::Probing};
        QString targetFilePath;
        QString tempFilePath;
        int sourceWidth{0};
        int sourceHeight{0};
        int targetWidth{0};
        int targetHeight{0};
        double sourceFps{0.0};
        qint64 durationMs{0};
        bool capFpsTo60{false};
        bool triedSoftwareFallback{false};
        int lastPercent{-1};
        QByteArray stdoutBuffer;
        QByteArray stderrBuffer;
        bool cancelled{false};
    };

    void startNextVideoJob();
    void startVideoTranscode(bool useNvenc);
    void handleProcessOutput();
    void handleProcessFinished(int exitCode);
    void finishActiveVideoJob();

    QThreadPool m_imageWorkers;
    std::deque<VideoJob> m_videoQueue;
    std::unordered_set<uint64_t> m_busySourceIds;
    std::unordered_map<uint64_t, std::shared_ptr<std::atomic_bool>> m_imageCancelFlags;
    bool m_hasActiveVideoJob{false};
    VideoJob m_activeVideoJob;
    QProcess* m_ffmpegProcess{nullptr};
};
