#pragma once

#include <QImage>
#include <QObject>
#include <QString>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <unordered_map>

class QNetworkAccessManager;
class QProcess;

class ObsYouTubeService final : public QObject {
    Q_OBJECT

public:
    explicit ObsYouTubeService(QObject* parent = nullptr);
    ~ObsYouTubeService() override;

    static bool isValidYouTubeUrl(const QString& url);
    static QString extractVideoId(const QString& url);
    static QString findYtDlpExecutable();
    static QString findFfmpegExecutable();
    static QString findJsRuntime();

    void prepareSource(uint64_t sourceId, const QString& url, int maxHeight,
                       const std::filesystem::path& cacheDirectory);
    void cancel(uint64_t sourceId);
    void cancelAll();
    bool isBusy(uint64_t sourceId) const;
    void updateYtDlp();

signals:
    void progressChanged(quint64 sourceId, int percent, const QString& statusText);
    void thumbnailDownloaded(quint64 sourceId, const QImage& thumbnail);
    void vodReady(quint64 sourceId, const QString& title, const QString& cachedFilePath, qint64 durationMs);
    void liveReady(quint64 sourceId, const QString& title, const QString& hlsStreamUrl);
    void failed(quint64 sourceId, const QString& errorMessage);
    void ytDlpUpdateFinished(bool success, const QString& message);

private:
    enum class JobStage { Probing, ResolvingLiveUrl, DownloadingVod };

    struct Job {
        uint64_t sourceId{0};
        QString url;
        int maxHeight{1080};
        std::filesystem::path cacheDirectory;
        QString videoId;
        QString title;
        qint64 durationMs{0};
        bool isLive{false};
        QString targetFilePath;
        QString tempOutputPath;
        JobStage stage{JobStage::Probing};
        QProcess* process{nullptr};
        QByteArray stdoutBuffer;
        QByteArray stderrBuffer;
        int lastPercent{-1};
        bool cancelled{false};
    };

    void startProbe(uint64_t sourceId);
    void startResolveLiveUrl(uint64_t sourceId);
    void startVodDownload(uint64_t sourceId);
    void fetchThumbnail(uint64_t sourceId, const QString& thumbnailUrl);
    void appendCommonYtDlpArgs(QStringList& args) const;
    void handleProcessOutput(uint64_t sourceId);
    void handleProcessFinished(uint64_t sourceId, int exitCode);
    void cleanupJob(uint64_t sourceId);

    QNetworkAccessManager* m_network{nullptr};
    QProcess* m_updateProcess{nullptr};
    std::unordered_map<uint64_t, std::unique_ptr<Job>> m_jobs;
};
