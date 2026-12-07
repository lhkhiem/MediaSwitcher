#pragma once

#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QString>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <unordered_map>
#include <vector>

class QNetworkAccessManager;
class QProcess;
class QTcpServer;
class QTcpSocket;

class ObsYouTubeService final : public QObject {
    Q_OBJECT

public:
    explicit ObsYouTubeService(QObject* parent = nullptr);
    ~ObsYouTubeService() override;

    static bool isValidYouTubeUrl(const QString& url);
    static QString extractVideoId(const QString& url);
    static QString normalizeYouTubeUrl(const QString& url);
    static QString findYtDlpExecutable();
    static QString findFfmpegExecutable();
    static QString findJsRuntime();
    static QString findPythonWorkerExecutable();
    static QString findWorkerScriptPath();

    // Speculative pre-resolve & pre-buffer while Add/Edit YouTube dialog is open.
    void prewarmUrl(const QString& url, int maxHeight, const std::filesystem::path& cacheDirectory);
    void cancelPrewarm();

    void prepareSource(uint64_t sourceId, const QString& url, int maxHeight,
                       const std::filesystem::path& cacheDirectory);
    void cancel(uint64_t sourceId);
    void cancelAll();
    bool isBusy(uint64_t sourceId) const;
    void updateYtDlp();

signals:
    void progressChanged(quint64 sourceId, int percent, const QString& statusText);
    void thumbnailDownloaded(quint64 sourceId, const QImage& thumbnail);
    void fastStreamReady(quint64 sourceId, const QString& title, const QString& streamUrl, qint64 durationMs);
    void vodReady(quint64 sourceId, const QString& title, const QString& cachedFilePath, qint64 durationMs);
    void liveReady(quint64 sourceId, const QString& title, const QString& hlsStreamUrl);
    void failed(quint64 sourceId, const QString& errorMessage);
    void ytDlpUpdateFinished(bool success, const QString& message);

    void prewarmMetadataReady(const QString& normalizedUrl, const QString& title, qint64 durationMs,
                              bool isLive, bool fromCache);
    void prewarmStreamReady(const QString& normalizedUrl);

private:
    enum class SessionStage {
        Resolving,
        StreamingVod,
        RemuxingCache,
        FallbackYtDlpDownload,
        Completed,
        Failed
    };

    struct StreamSession {
        QString baseKey;
        QString normalizedUrl;
        QString videoId;
        int maxHeight{1080};
        std::filesystem::path cacheDirectory;

        QString title;
        qint64 durationMs{0};
        bool isLive{false};
        QString liveUrl;
        QString thumbnailUrl;
        QImage thumbnailImage;

        QString videoUrl;
        QString videoUserAgent;
        QString videoCodec;
        QString audioUrl;
        QString audioUserAgent;
        QString audioCodec;
        QString muxedUrl;
        QString muxedUserAgent;

        SessionStage stage{SessionStage::Resolving};
        uint64_t workerReqId{0};
        bool prewarmed{false};
        QSet<uint64_t> subscribers;

        QString streamFilePath;
        std::unique_ptr<QFile> streamWriter;
        qint64 bytesWritten{0};
        bool fastStreamEmitted{false};
        bool streamDownloadFinished{false};
        QString localHttpUrl;

        QString finalCachePath;
        QString tempRemuxPath;
        QProcess* process{nullptr};
        QByteArray stdoutBuffer;
        QByteArray stderrBuffer;
        int lastPercent{-1};
        QElapsedTimer timer;
    };

    struct HttpStreamClient {
        QTcpSocket* socket{nullptr};
        QByteArray requestBuffer;
        QString baseKey;
        std::unique_ptr<QFile> reader;
        qint64 offset{0};
        bool headersSent{false};
    };

    void ensureWarmWorker();
    void stopWarmWorker();
    void handleWorkerStdout();
    void handleWorkerMessage(const QByteArray& line);

    bool ensureStreamServer();
    void handleNewStreamClient();
    void handleClientReadyRead(QTcpSocket* socket);
    void pumpClient(QTcpSocket* socket);
    void pumpSessionClients(const QString& baseKey);
    void removeStreamClient(QTcpSocket* socket);
    bool hasActiveStreamClients(const QString& baseKey) const;

    bool tryServeFromDiskCache(uint64_t sourceId, const QString& baseKey, const QString& videoId,
                               int maxHeight, const std::filesystem::path& cacheDirectory,
                               QString* outTitle = nullptr, qint64* outDurationMs = nullptr,
                               QString* outPath = nullptr);
    void saveDiskCacheMetadata(const QString& cacheDir, const QString& baseKey,
                               const QString& title, qint64 durationMs) const;

    StreamSession* getOrCreateSession(const QString& url, int maxHeight,
                                      const std::filesystem::path& cacheDirectory);
    void startSessionResolve(StreamSession& session);
    void startCliSinglePassResolve(StreamSession& session);
    void applyResolvedMetadata(StreamSession& session, const class QJsonObject& obj);
    void startFfmpegFastStream(StreamSession& session);
    void startFallbackYtDlpVodDownload(StreamSession& session);
    void startRemuxStreamToCache(StreamSession& session);
    void fetchThumbnailForSession(const QString& baseKey, const QString& thumbnailUrl);
    void appendCommonYtDlpArgs(QStringList& args) const;

    void handleSessionProcessOutput(const QString& baseKey);
    void handleSessionProcessFinished(const QString& baseKey, int exitCode);
    void failSession(const QString& baseKey, const QString& errorMessage);
    void releaseSessionIfUnused(const QString& baseKey);
    void cleanupStaleTempFiles(const std::filesystem::path& cacheDirectory) const;

    QNetworkAccessManager* m_network{nullptr};
    QTcpServer* m_streamServer{nullptr};
    quint16 m_streamServerPort{0};

    QProcess* m_workerProcess{nullptr};
    bool m_workerReady{false};
    uint64_t m_nextWorkerReqId{1};
    QByteArray m_workerStdoutBuffer;
    QMap<uint64_t, QString> m_pendingWorkerReqs;

    QProcess* m_updateProcess{nullptr};
    QString m_activePrewarmKey;
    std::unordered_map<std::string, std::unique_ptr<StreamSession>> m_sessions;
    std::unordered_map<uint64_t, QString> m_sourceToSessionKey;
    std::unordered_map<QTcpSocket*, std::unique_ptr<HttpStreamClient>> m_streamClients;
};
