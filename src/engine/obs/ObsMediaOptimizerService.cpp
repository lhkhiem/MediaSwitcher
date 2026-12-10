#include "ObsMediaOptimizerService.h"

#include "ObsYouTubeService.h"
#include "common/logger/Logger.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageIOHandler>
#include <QImageReader>
#include <QMetaObject>
#include <QProcess>
#include <QRegularExpression>
#include <QRunnable>
#include <QSettings>
#include <QStringList>
#include <QThread>

#include <algorithm>
#include <cmath>
#include <memory>

namespace {
constexpr const char* kAutoOptimizeSettingKey = "media/autoOptimizeFullHd";
constexpr const char* kOptimalVideoKeysSettingKey = "media/optimalVideoKeysV1";
constexpr int kMaxCachedOptimalKeys = 512;
constexpr qint64 kMinValidVideoProxyBytes = 1024;
constexpr qint64 kMinValidImageProxyBytes = 512;
constexpr int kMaxLongSide = 1920;
constexpr int kMaxShortSide = 1080;

QString buildCacheKey(const std::filesystem::path& sourcePath) {
    const QFileInfo info(QString::fromStdWString(sourcePath.wstring()));
    const QString canonical = info.canonicalFilePath().isEmpty()
        ? info.absoluteFilePath()
        : info.canonicalFilePath();
    const QString signature = QStringLiteral("%1|%2|%3|fullhd_v2")
        .arg(canonical.toLower())
        .arg(info.size())
        .arg(info.lastModified().toSecsSinceEpoch());
    return QString::fromLatin1(
        QCryptographicHash::hash(signature.toUtf8(), QCryptographicHash::Sha1).toHex());
}

bool isSoftwareOnlyOrHeavyFormat(const QString& codec, const QString& pixFmt) {
    const QString c = codec.toLower();
    const QString p = pixFmt.toLower();
    if (c == QStringLiteral("prores") ||
        c == QStringLiteral("dnxhd") ||
        c == QStringLiteral("mjpeg") ||
        c == QStringLiteral("qtrle") ||
        c == QStringLiteral("cfhd") ||
        c == QStringLiteral("rawvideo") ||
        c == QStringLiteral("v210")) {
        return true;
    }
    // 4:2:2 / 4:4:4 / 12-bit subsampling lacks universal NVDEC hardware decoding.
    if (p.contains(QStringLiteral("12le")) ||
        p.contains(QStringLiteral("12be")) ||
        p.contains(QStringLiteral("yuv422")) ||
        p.contains(QStringLiteral("yuv444"))) {
        return true;
    }
    // H.264 High-10 has no GPU hardware decoder on NVIDIA/Intel/AMD, whereas
    // <=1080p HEVC/AV1/VP9 10-bit 4:2:0 (e.g. iPhone HLG/HDR) is hardware-decoded
    // directly by D3D11VA + GPU tonemapped in 0 ms without needing re-encoding.
    const bool isTenBit = p.contains(QStringLiteral("10le")) ||
        p.contains(QStringLiteral("10be")) ||
        p.contains(QStringLiteral("p010"));
    return isTenBit && c == QStringLiteral("h264");
}

bool isMp4StreamCopyAudioSafe(const QString& audioCodec) {
    const QString a = audioCodec.toLower();
    return a == QStringLiteral("aac") || a == QStringLiteral("mp3");
}

struct ParsedVideoInfo {
    bool valid{false};
    int width{0};
    int height{0};
    double fps{0.0};
    qint64 durationMs{0};
    QString codec;
    QString pixFmt;
    QString audioCodec;
    bool hasAudio{false};
    bool rotated90{false};
};

ParsedVideoInfo parseFfmpegProbeOutput(const QString& text) {
    ParsedVideoInfo info;
    static const QRegularExpression durationRe(
        QStringLiteral("Duration:\\s*(\\d+):(\\d+):(\\d+)(?:\\.(\\d+))?"));
    const auto dm = durationRe.match(text);
    if (dm.hasMatch()) {
        const qint64 hh = dm.captured(1).toLongLong();
        const qint64 mm = dm.captured(2).toLongLong();
        const qint64 ss = dm.captured(3).toLongLong();
        QString frac = dm.captured(4).left(3);
        while (frac.size() < 3) frac.append(QLatin1Char('0'));
        const qint64 ms = frac.isEmpty() ? 0 : frac.toLongLong();
        info.durationMs = ((hh * 3600 + mm * 60 + ss) * 1000) + ms;
    }

    static const QRegularExpression audioStreamRe(
        QStringLiteral("Stream #[^\\r\\n]*Audio:\\s*([A-Za-z0-9_]+)"));
    const auto am = audioStreamRe.match(text);
    if (am.hasMatch()) {
        info.hasAudio = true;
        info.audioCodec = am.captured(1).trimmed();
    }

    static const QRegularExpression videoStreamLineRe(
        QStringLiteral("Stream #[^\\r\\n]*Video:\\s*([^\\r\\n]+)"));
    const auto lineMatch = videoStreamLineRe.match(text);
    if (!lineMatch.hasMatch()) {
        return info;
    }

    const QString line = lineMatch.captured(1);
    static const QRegularExpression codecRe(QStringLiteral("^([A-Za-z0-9_]+)"));
    const auto cm = codecRe.match(line.trimmed());
    if (cm.hasMatch()) {
        info.codec = cm.captured(1).trimmed();
    }

    static const QRegularExpression resRe(QStringLiteral("\\b(\\d{2,5})x(\\d{2,5})\\b"));
    const auto resMatch = resRe.match(line);
    if (!resMatch.hasMatch()) {
        return info;
    }
    info.width = resMatch.captured(1).toInt();
    info.height = resMatch.captured(2).toInt();
    info.valid = info.width > 0 && info.height > 0;

    // Extract the pixel-format portion between codec and resolution to detect 10-bit / 4:2:2 / 4:4:4.
    info.pixFmt = line.left(resMatch.capturedStart()).trimmed();

    static const QRegularExpression fpsRe(QStringLiteral("(\\d+(?:\\.\\d+)?)\\s*(?:fps|tbr)"));
    const auto fm = fpsRe.match(line.mid(resMatch.capturedEnd()));
    if (fm.hasMatch()) {
        info.fps = fm.captured(1).toDouble();
    }

    static const QRegularExpression rotRe(
        QStringLiteral("displaymatrix:\\s*rotation of\\s*(-?\\d+(?:\\.\\d+)?)\\s*degrees"));
    const auto rm = rotRe.match(text);
    if (rm.hasMatch()) {
        const int deg = static_cast<int>(std::llround(std::abs(rm.captured(1).toDouble()))) % 180;
        if (deg >= 45 && deg <= 135) {
            info.rotated90 = true;
        }
    }
    return info;
}

class ImageOptimizeTask final : public QRunnable {
public:
    ImageOptimizeTask(uint64_t sourceId,
                      std::filesystem::path sourcePath,
                      std::filesystem::path cacheDir,
                      bool force,
                      ObsMediaOptimizerService* owner,
                      std::function<bool()> isCancelled)
        : m_sourceId(sourceId)
        , m_sourcePath(std::move(sourcePath))
        , m_cacheDir(std::move(cacheDir))
        , m_force(force)
        , m_owner(owner)
        , m_isCancelled(std::move(isCancelled)) {}

    void run() override {
        if (m_isCancelled && m_isCancelled()) return;

        const QString sourceQPath = QString::fromStdWString(m_sourcePath.wstring());
        QImageReader reader(sourceQPath);
        if (!reader.canRead()) {
            QMetaObject::invokeMethod(m_owner, [owner = m_owner, id = m_sourceId] {
                emit owner->optimizationSkipped(id);
            }, Qt::QueuedConnection);
            return;
        }

        if (reader.supportsAnimation() && reader.imageCount() > 1) {
            QMetaObject::invokeMethod(m_owner, [owner = m_owner, id = m_sourceId] {
                emit owner->optimizationSkipped(id);
            }, Qt::QueuedConnection);
            return;
        }

        const QSize rawSize = reader.size();
        if (!rawSize.isValid() || rawSize.width() <= 0 || rawSize.height() <= 0) {
            QMetaObject::invokeMethod(m_owner, [owner = m_owner, id = m_sourceId] {
                emit owner->optimizationSkipped(id);
            }, Qt::QueuedConnection);
            return;
        }

        const auto transform = reader.transformation();
        const bool swapsDimensions = (transform & QImageIOHandler::TransformationRotate90) != 0;
        const QSize effectiveSize = swapsDimensions ? rawSize.transposed() : rawSize;
        const QSize targetEffective = ObsMediaOptimizerService::computeFullHdTargetSize(
            effectiveSize.width(), effectiveSize.height(), kMaxLongSide, kMaxShortSide);

        if (targetEffective == effectiveSize) {
            QMetaObject::invokeMethod(m_owner, [owner = m_owner, id = m_sourceId] {
                emit owner->optimizationSkipped(id);
            }, Qt::QueuedConnection);
            return;
        }

        const QString key = buildCacheKey(m_sourcePath);
        const QString cacheDirQ = QString::fromStdWString(m_cacheDir.wstring());
        QDir().mkpath(cacheDirQ);
        const QString jpgPath = cacheDirQ + QLatin1Char('/') + key + QStringLiteral("_1080p.jpg");
        const QString pngPath = cacheDirQ + QLatin1Char('/') + key + QStringLiteral("_1080p.png");

        if (!m_force) {
            const QFileInfo pngInfo(pngPath);
            if (pngInfo.isFile() && pngInfo.size() > kMinValidImageProxyBytes) {
                QMetaObject::invokeMethod(m_owner, [owner = m_owner, id = m_sourceId, pngPath] {
                    emit owner->optimizedReady(id, pngPath);
                }, Qt::QueuedConnection);
                return;
            }
            const QFileInfo jpgInfo(jpgPath);
            if (jpgInfo.isFile() && jpgInfo.size() > kMinValidImageProxyBytes) {
                QMetaObject::invokeMethod(m_owner, [owner = m_owner, id = m_sourceId, jpgPath] {
                    emit owner->optimizedReady(id, jpgPath);
                }, Qt::QueuedConnection);
                return;
            }
        }

        QMetaObject::invokeMethod(m_owner, [owner = m_owner, id = m_sourceId] {
            emit owner->progressChanged(id, 10, QStringLiteral("1080p ..."));
        }, Qt::QueuedConnection);

        const QSize preTransformScaled = swapsDimensions ? targetEffective.transposed() : targetEffective;
        reader.setAutoTransform(true);
        reader.setScaledSize(preTransformScaled);
        QImage scaled = reader.read();
        if (m_isCancelled && m_isCancelled()) return;
        if (scaled.isNull()) {
            QMetaObject::invokeMethod(m_owner, [owner = m_owner, id = m_sourceId, err = reader.errorString()] {
                emit owner->optimizationFailed(id, err);
            }, Qt::QueuedConnection);
            return;
        }

        bool keepAlpha = false;
        if (scaled.hasAlphaChannel()) {
            const QImage rgba = scaled.format() == QImage::Format_ARGB32
                ? scaled
                : scaled.convertToFormat(QImage::Format_ARGB32);
            for (int y = 0; y < rgba.height() && !keepAlpha; y += 2) {
                const auto* row = reinterpret_cast<const QRgb*>(rgba.constScanLine(y));
                for (int x = 0; x < rgba.width(); x += 2) {
                    if (qAlpha(row[x]) < 255) {
                        keepAlpha = true;
                        break;
                    }
                }
            }
            if (keepAlpha && scaled.format() != QImage::Format_ARGB32 &&
                scaled.format() != QImage::Format_ARGB32_Premultiplied) {
                scaled = rgba;
            }
        }
        if (!keepAlpha && scaled.format() != QImage::Format_RGB32 &&
            scaled.format() != QImage::Format_RGB888) {
            // Normalize CMYK, grayscale-16, or indexed formats for fast JPEG export and OBS compatibility.
            scaled = scaled.convertToFormat(QImage::Format_RGB32);
        }

        const QString finalPath = keepAlpha ? pngPath : jpgPath;
        const QString partPath = finalPath + QStringLiteral(".part");
        QFile::remove(partPath);
        const bool saved = keepAlpha
            ? scaled.save(partPath, "PNG", 6)
            : scaled.save(partPath, "JPG", 92);
        if (!saved) {
            QFile::remove(partPath);
            QMetaObject::invokeMethod(m_owner, [owner = m_owner, id = m_sourceId] {
                emit owner->optimizationFailed(id, QStringLiteral("Không thể lưu ảnh tối ưu FullHD."));
            }, Qt::QueuedConnection);
            return;
        }

        QFile::remove(finalPath);
        if (!QFile::rename(partPath, finalPath)) {
            QFile::remove(partPath);
            QMetaObject::invokeMethod(m_owner, [owner = m_owner, id = m_sourceId] {
                emit owner->optimizationFailed(id, QStringLiteral("Không thể hoàn tất tệp ảnh tối ưu."));
            }, Qt::QueuedConnection);
            return;
        }

        LOG_INFO("OBS optimizer: image #{} downscaled {}x{} -> {}x{} ('{}').",
                 m_sourceId, effectiveSize.width(), effectiveSize.height(),
                 scaled.width(), scaled.height(), finalPath.toUtf8().constData());
        QMetaObject::invokeMethod(m_owner, [owner = m_owner, id = m_sourceId, finalPath] {
            emit owner->optimizedReady(id, finalPath);
        }, Qt::QueuedConnection);
    }

private:
    uint64_t m_sourceId;
    std::filesystem::path m_sourcePath;
    std::filesystem::path m_cacheDir;
    bool m_force;
    ObsMediaOptimizerService* m_owner;
    std::function<bool()> m_isCancelled;
};

} // namespace

bool ObsMediaOptimizerService::isOptimizationEnabled() {
    return QSettings().value(QString::fromLatin1(kAutoOptimizeSettingKey), true).toBool();
}

void ObsMediaOptimizerService::setOptimizationEnabled(bool enabled) {
    QSettings().setValue(QString::fromLatin1(kAutoOptimizeSettingKey), enabled);
}

QSize ObsMediaOptimizerService::computeFullHdTargetSize(int width, int height,
                                                          int maxLongSide,
                                                          int maxShortSide) {
    if (width <= 0 || height <= 0) return {};
    const bool landscape = width >= height;
    const int limitW = landscape ? maxLongSide : maxShortSide;
    const int limitH = landscape ? maxShortSide : maxLongSide;
    if (width <= limitW && height <= limitH) {
        return QSize(width, height);
    }
    const double scale = std::min(static_cast<double>(limitW) / width,
                                  static_cast<double>(limitH) / height);
    int outW = std::max(2, (static_cast<int>(std::lround(width * scale)) / 2) * 2);
    int outH = std::max(2, (static_cast<int>(std::lround(height * scale)) / 2) * 2);
    if (outW > limitW) outW = (limitW / 2) * 2;
    if (outH > limitH) outH = (limitH / 2) * 2;
    return QSize(std::max(2, outW), std::max(2, outH));
}

ObsMediaOptimizerService::ObsMediaOptimizerService(QObject* parent) : QObject(parent) {
    m_imageWorkers.setMaxThreadCount(std::clamp(QThread::idealThreadCount() / 2, 2, 4));
    const QStringList savedOptimal =
        QSettings().value(QString::fromLatin1(kOptimalVideoKeysSettingKey)).toStringList();
    for (const QString& key : savedOptimal) {
        if (!key.isEmpty()) m_optimalVideoKeys.insert(key);
    }
    connect(this, &ObsMediaOptimizerService::optimizedReady, this, [this](quint64 id) {
        const uint64_t sid = static_cast<uint64_t>(id);
        m_busySourceIds.erase(sid);
        m_imageCancelFlags.erase(sid);
    });
    connect(this, &ObsMediaOptimizerService::optimizationSkipped, this, [this](quint64 id) {
        const uint64_t sid = static_cast<uint64_t>(id);
        m_busySourceIds.erase(sid);
        m_imageCancelFlags.erase(sid);
    });
    connect(this, &ObsMediaOptimizerService::optimizationFailed, this, [this](quint64 id) {
        const uint64_t sid = static_cast<uint64_t>(id);
        m_busySourceIds.erase(sid);
        m_imageCancelFlags.erase(sid);
    });
}

ObsMediaOptimizerService::~ObsMediaOptimizerService() {
    cancelAll();
    m_imageWorkers.waitForDone();
}

void ObsMediaOptimizerService::recordOptimalVideoKey(const QString& key) {
    if (key.isEmpty() || m_optimalVideoKeys.contains(key)) return;
    if (m_optimalVideoKeys.size() >= kMaxCachedOptimalKeys) {
        m_optimalVideoKeys.erase(m_optimalVideoKeys.begin());
    }
    m_optimalVideoKeys.insert(key);
    QSettings().setValue(QString::fromLatin1(kOptimalVideoKeysSettingKey),
                         QStringList(m_optimalVideoKeys.begin(), m_optimalVideoKeys.end()));
}

void ObsMediaOptimizerService::optimizeSource(uint64_t sourceId,
                                              const std::filesystem::path& sourcePath,
                                              ObsCatalogSourceType type,
                                              const std::filesystem::path& cacheDirectory,
                                              bool force,
                                              bool highPriority) {
    if (sourceId == 0 || sourcePath.empty() || !std::filesystem::is_regular_file(sourcePath)) return;
    if (type != ObsCatalogSourceType::ImageFile && type != ObsCatalogSourceType::VideoFile) return;

    cancel(sourceId);
    m_busySourceIds.insert(sourceId);

    if (type == ObsCatalogSourceType::ImageFile) {
        auto cancelFlag = std::make_shared<std::atomic_bool>(false);
        m_imageCancelFlags[sourceId] = cancelFlag;
        auto* task = new ImageOptimizeTask(
            sourceId, sourcePath, cacheDirectory, force, this,
            [cancelFlag] { return cancelFlag->load(); });
        task->setAutoDelete(true);
        m_imageWorkers.start(task);
        return;
    }

    const QString key = buildCacheKey(sourcePath);
    const QString cacheDirQ = QString::fromStdWString(cacheDirectory.wstring());
    const QString targetFilePath = cacheDirQ + QLatin1Char('/') + key + QStringLiteral("_1080p.mp4");

    // Fast path 1: reuse existing validated FullHD proxy immediately without spawning ffmpeg.
    if (!force) {
        const QFileInfo existing(targetFilePath);
        if (existing.isFile() && existing.size() > kMinValidVideoProxyBytes) {
            m_busySourceIds.erase(sourceId);
            emit optimizedReady(sourceId, targetFilePath);
            return;
        }
        // Fast path 2: skip already-probed optimal <=1080p videos in 0 ms across restarts.
        if (m_optimalVideoKeys.contains(key)) {
            m_busySourceIds.erase(sourceId);
            emit optimizationSkipped(sourceId);
            return;
        }
    }

    VideoJob job;
    job.sourceId = sourceId;
    job.sourcePath = sourcePath;
    job.cacheDirectory = cacheDirectory;
    job.cacheKey = key;
    job.force = force;
    if (force) {
        emit progressChanged(sourceId, 0, QStringLiteral("1080p ..."));
    }
    if (highPriority) {
        m_videoQueue.push_front(std::move(job));
    } else {
        m_videoQueue.push_back(std::move(job));
    }
    if (!m_hasActiveVideoJob) {
        startNextVideoJob();
    }
}

void ObsMediaOptimizerService::cancel(uint64_t sourceId) {
    if (const auto it = m_imageCancelFlags.find(sourceId); it != m_imageCancelFlags.end()) {
        it->second->store(true);
        m_imageCancelFlags.erase(it);
    }
    m_busySourceIds.erase(sourceId);
    m_videoQueue.erase(std::remove_if(m_videoQueue.begin(), m_videoQueue.end(),
                                      [sourceId](const VideoJob& j) { return j.sourceId == sourceId; }),
                       m_videoQueue.end());
    if (m_hasActiveVideoJob && m_activeVideoJob.sourceId == sourceId) {
        m_activeVideoJob.cancelled = true;
        if (m_ffmpegProcess) {
            m_ffmpegProcess->kill();
            m_ffmpegProcess->waitForFinished(1000);
        }
        finishActiveVideoJob();
    }
}

void ObsMediaOptimizerService::cancelAll() {
    for (auto& [id, flag] : m_imageCancelFlags) {
        if (flag) flag->store(true);
    }
    m_imageCancelFlags.clear();
    m_busySourceIds.clear();
    m_videoQueue.clear();
    if (m_hasActiveVideoJob) {
        m_activeVideoJob.cancelled = true;
        if (m_ffmpegProcess) {
            m_ffmpegProcess->kill();
            m_ffmpegProcess->waitForFinished(1000);
        }
        finishActiveVideoJob();
    }
}

bool ObsMediaOptimizerService::isBusy(uint64_t sourceId) const {
    return m_busySourceIds.contains(sourceId);
}

void ObsMediaOptimizerService::startNextVideoJob() {
    while (!m_hasActiveVideoJob && !m_videoQueue.empty()) {
        m_activeVideoJob = std::move(m_videoQueue.front());
        m_videoQueue.pop_front();
        m_hasActiveVideoJob = true;

        const QString ffmpegExe = ObsYouTubeService::findFfmpegExecutable();
        if (ffmpegExe.isEmpty()) {
            const uint64_t id = m_activeVideoJob.sourceId;
            finishActiveVideoJob();
            emit optimizationFailed(id, QStringLiteral("Không tìm thấy ffmpeg.exe để tối ưu video."));
            continue;
        }

        const QString cacheDirQ = QString::fromStdWString(m_activeVideoJob.cacheDirectory.wstring());
        QDir().mkpath(cacheDirQ);
        const QString key = m_activeVideoJob.cacheKey.isEmpty()
            ? buildCacheKey(m_activeVideoJob.sourcePath)
            : m_activeVideoJob.cacheKey;
        m_activeVideoJob.cacheKey = key;
        m_activeVideoJob.targetFilePath = cacheDirQ + QLatin1Char('/') + key + QStringLiteral("_1080p.mp4");
        m_activeVideoJob.tempFilePath = cacheDirQ + QLatin1Char('/') + key + QStringLiteral("_1080p.part.mp4");

        if (!m_activeVideoJob.force) {
            const QFileInfo existing(m_activeVideoJob.targetFilePath);
            if (existing.isFile() && existing.size() > kMinValidVideoProxyBytes) {
                const uint64_t id = m_activeVideoJob.sourceId;
                const QString path = m_activeVideoJob.targetFilePath;
                finishActiveVideoJob();
                emit optimizedReady(id, path);
                continue;
            }
        }

        m_activeVideoJob.stage = VideoStage::Probing;
        m_activeVideoJob.stdoutBuffer.clear();
        m_activeVideoJob.stderrBuffer.clear();

        m_ffmpegProcess = new QProcess(this);
        connect(m_ffmpegProcess, &QProcess::readyReadStandardOutput,
                this, &ObsMediaOptimizerService::handleProcessOutput);
        connect(m_ffmpegProcess, &QProcess::readyReadStandardError,
                this, &ObsMediaOptimizerService::handleProcessOutput);
        connect(m_ffmpegProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                this, [this](int exitCode, QProcess::ExitStatus) { handleProcessFinished(exitCode); });

        m_ffmpegProcess->start(ffmpegExe, {
            QStringLiteral("-hide_banner"),
            QStringLiteral("-nostdin"),
            QStringLiteral("-probesize"), QStringLiteral("2M"),
            QStringLiteral("-analyzeduration"), QStringLiteral("1M"),
            QStringLiteral("-i"),
            QString::fromStdWString(m_activeVideoJob.sourcePath.wstring())
        });
        if (!m_ffmpegProcess->waitForStarted(3000)) {
            const uint64_t id = m_activeVideoJob.sourceId;
            finishActiveVideoJob();
            emit optimizationFailed(id, QStringLiteral("Không thể khởi chạy ffmpeg để kiểm tra video."));
            continue;
        }
    }
}

bool ObsMediaOptimizerService::startNextAvailableBackend() {
    while (m_activeVideoJob.backendIndex < static_cast<int>(TranscodeBackend::Count)) {
        if (!m_disabledBackends.contains(m_activeVideoJob.backendIndex)) {
            startVideoTranscode(static_cast<TranscodeBackend>(m_activeVideoJob.backendIndex));
            return true;
        }
        ++m_activeVideoJob.backendIndex;
    }
    return false;
}

void ObsMediaOptimizerService::startVideoTranscode(TranscodeBackend backend) {
    if (!m_hasActiveVideoJob) return;
    if (m_ffmpegProcess) {
        m_ffmpegProcess->disconnect(this);
        m_ffmpegProcess->deleteLater();
        m_ffmpegProcess = nullptr;
    }

    QFile::remove(m_activeVideoJob.tempFilePath);
    m_activeVideoJob.stage = VideoStage::Transcoding;
    m_activeVideoJob.stdoutBuffer.clear();
    m_activeVideoJob.stderrBuffer.clear();
    m_activeVideoJob.lastPercent = -1;
    m_activeVideoJob.startedAt = std::chrono::steady_clock::now();

    const int tw = m_activeVideoJob.targetWidth;
    const int th = m_activeVideoJob.targetHeight;
    const QString inputPath = QString::fromStdWString(m_activeVideoJob.sourcePath.wstring());
    const char* backendLabel = "unknown";

    QStringList args;
    args << QStringLiteral("-y")
         << QStringLiteral("-hide_banner")
         << QStringLiteral("-nostdin");

    switch (backend) {
    case TranscodeBackend::CudaNvenc:
        backendLabel = "cuda+h264_nvenc(p1)";
        args << QStringLiteral("-hwaccel") << QStringLiteral("cuda")
             << QStringLiteral("-hwaccel_output_format") << QStringLiteral("cuda")
             << QStringLiteral("-i") << inputPath
             << QStringLiteral("-map") << QStringLiteral("0:v:0")
             << QStringLiteral("-map") << QStringLiteral("0:a?")
             << QStringLiteral("-vf")
             << QStringLiteral("scale_cuda=%1:%2:interp_algo=bilinear:format=nv12").arg(tw).arg(th);
        if (m_activeVideoJob.capFpsTo60) {
            args << QStringLiteral("-r") << QStringLiteral("60");
        }
        args << QStringLiteral("-c:v") << QStringLiteral("h264_nvenc")
             << QStringLiteral("-preset") << QStringLiteral("p1")
             << QStringLiteral("-tune") << QStringLiteral("hq")
             << QStringLiteral("-rc") << QStringLiteral("vbr")
             << QStringLiteral("-cq") << QStringLiteral("23")
             << QStringLiteral("-bf") << QStringLiteral("0")
             << QStringLiteral("-g") << QStringLiteral("60");
        break;

    case TranscodeBackend::NvencAuto:
        backendLabel = "auto+h264_nvenc(p1)";
        args << QStringLiteral("-hwaccel") << QStringLiteral("auto")
             << QStringLiteral("-threads") << QStringLiteral("0")
             << QStringLiteral("-i") << inputPath
             << QStringLiteral("-map") << QStringLiteral("0:v:0")
             << QStringLiteral("-map") << QStringLiteral("0:a?")
             << QStringLiteral("-vf")
             << QStringLiteral("scale=%1:%2:flags=fast_bilinear,format=nv12").arg(tw).arg(th);
        if (m_activeVideoJob.capFpsTo60) {
            args << QStringLiteral("-r") << QStringLiteral("60");
        }
        args << QStringLiteral("-c:v") << QStringLiteral("h264_nvenc")
             << QStringLiteral("-preset") << QStringLiteral("p1")
             << QStringLiteral("-tune") << QStringLiteral("hq")
             << QStringLiteral("-rc") << QStringLiteral("vbr")
             << QStringLiteral("-cq") << QStringLiteral("23")
             << QStringLiteral("-bf") << QStringLiteral("0")
             << QStringLiteral("-g") << QStringLiteral("60");
        break;

    case TranscodeBackend::QsvZeroCopy:
        backendLabel = "qsv_zerocopy+h264_qsv";
        args << QStringLiteral("-hwaccel") << QStringLiteral("qsv")
             << QStringLiteral("-hwaccel_output_format") << QStringLiteral("qsv")
             << QStringLiteral("-i") << inputPath
             << QStringLiteral("-map") << QStringLiteral("0:v:0")
             << QStringLiteral("-map") << QStringLiteral("0:a?")
             << QStringLiteral("-vf")
             << QStringLiteral("vpp_qsv=w=%1:h=%2:format=nv12").arg(tw).arg(th);
        if (m_activeVideoJob.capFpsTo60) {
            args << QStringLiteral("-r") << QStringLiteral("60");
        }
        args << QStringLiteral("-c:v") << QStringLiteral("h264_qsv")
             << QStringLiteral("-preset") << QStringLiteral("veryfast")
             << QStringLiteral("-global_quality") << QStringLiteral("23")
             << QStringLiteral("-bf") << QStringLiteral("0")
             << QStringLiteral("-g") << QStringLiteral("60")
             << QStringLiteral("-async_depth") << QStringLiteral("4");
        break;

    case TranscodeBackend::QsvAuto:
        backendLabel = "auto+h264_qsv";
        args << QStringLiteral("-hwaccel") << QStringLiteral("auto")
             << QStringLiteral("-threads") << QStringLiteral("0")
             << QStringLiteral("-i") << inputPath
             << QStringLiteral("-map") << QStringLiteral("0:v:0")
             << QStringLiteral("-map") << QStringLiteral("0:a?")
             << QStringLiteral("-vf")
             << QStringLiteral("scale=%1:%2:flags=fast_bilinear,format=nv12").arg(tw).arg(th);
        if (m_activeVideoJob.capFpsTo60) {
            args << QStringLiteral("-r") << QStringLiteral("60");
        }
        args << QStringLiteral("-c:v") << QStringLiteral("h264_qsv")
             << QStringLiteral("-preset") << QStringLiteral("veryfast")
             << QStringLiteral("-global_quality") << QStringLiteral("23")
             << QStringLiteral("-bf") << QStringLiteral("0")
             << QStringLiteral("-g") << QStringLiteral("60")
             << QStringLiteral("-async_depth") << QStringLiteral("4");
        break;

    case TranscodeBackend::AmfAuto:
        backendLabel = "d3d11va+h264_amf";
        args << QStringLiteral("-hwaccel") << QStringLiteral("d3d11va")
             << QStringLiteral("-threads") << QStringLiteral("0")
             << QStringLiteral("-i") << inputPath
             << QStringLiteral("-map") << QStringLiteral("0:v:0")
             << QStringLiteral("-map") << QStringLiteral("0:a?")
             << QStringLiteral("-vf")
             << QStringLiteral("scale=%1:%2:flags=fast_bilinear,format=nv12").arg(tw).arg(th);
        if (m_activeVideoJob.capFpsTo60) {
            args << QStringLiteral("-r") << QStringLiteral("60");
        }
        args << QStringLiteral("-c:v") << QStringLiteral("h264_amf")
             << QStringLiteral("-quality") << QStringLiteral("speed")
             << QStringLiteral("-rc") << QStringLiteral("cqp")
             << QStringLiteral("-qp_i") << QStringLiteral("22")
             << QStringLiteral("-qp_p") << QStringLiteral("22");
        break;

    case TranscodeBackend::MfHardware:
        backendLabel = "d3d11va+h264_mf(hw)";
        args << QStringLiteral("-hwaccel") << QStringLiteral("d3d11va")
             << QStringLiteral("-threads") << QStringLiteral("0")
             << QStringLiteral("-i") << inputPath
             << QStringLiteral("-map") << QStringLiteral("0:v:0")
             << QStringLiteral("-map") << QStringLiteral("0:a?")
             << QStringLiteral("-vf")
             << QStringLiteral("scale=%1:%2:flags=fast_bilinear,format=nv12").arg(tw).arg(th);
        if (m_activeVideoJob.capFpsTo60) {
            args << QStringLiteral("-r") << QStringLiteral("60");
        }
        args << QStringLiteral("-c:v") << QStringLiteral("h264_mf")
             << QStringLiteral("-hw_encoding") << QStringLiteral("1")
             << QStringLiteral("-b:v") << QStringLiteral("10M");
        break;

    case TranscodeBackend::SoftwareFast:
    case TranscodeBackend::Count:
        backendLabel = "libx264(ultrafast)";
        args << QStringLiteral("-hwaccel") << QStringLiteral("auto")
             << QStringLiteral("-threads") << QStringLiteral("0")
             << QStringLiteral("-i") << inputPath
             << QStringLiteral("-map") << QStringLiteral("0:v:0")
             << QStringLiteral("-map") << QStringLiteral("0:a?")
             << QStringLiteral("-vf")
             << QStringLiteral("scale=%1:%2:flags=fast_bilinear").arg(tw).arg(th);
        if (m_activeVideoJob.capFpsTo60) {
            args << QStringLiteral("-r") << QStringLiteral("60");
        }
        args << QStringLiteral("-c:v") << QStringLiteral("libx264")
             << QStringLiteral("-preset") << QStringLiteral("ultrafast")
             << QStringLiteral("-crf") << QStringLiteral("22")
             << QStringLiteral("-pix_fmt") << QStringLiteral("yuv420p")
             << QStringLiteral("-threads") << QStringLiteral("0");
        break;
    }

    if (m_activeVideoJob.canCopyAudio && !m_activeVideoJob.retriedAudioEncode) {
        args << QStringLiteral("-c:a") << QStringLiteral("copy");
    } else {
        args << QStringLiteral("-c:a") << QStringLiteral("aac")
             << QStringLiteral("-b:a") << QStringLiteral("192k");
    }

    // Local disk playback seeks to the MP4 moov atom in <0.1 ms; omitting +faststart
    // avoids reading and rewriting hundreds of megabytes at 99% completion.
    args << QStringLiteral("-progress") << QStringLiteral("pipe:1")
         << QStringLiteral("-nostats")
         << m_activeVideoJob.tempFilePath;

    m_ffmpegProcess = new QProcess(this);
    connect(m_ffmpegProcess, &QProcess::readyReadStandardOutput,
            this, &ObsMediaOptimizerService::handleProcessOutput);
    connect(m_ffmpegProcess, &QProcess::readyReadStandardError,
            this, &ObsMediaOptimizerService::handleProcessOutput);
    connect(m_ffmpegProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this](int exitCode, QProcess::ExitStatus) { handleProcessFinished(exitCode); });

    LOG_INFO("OBS optimizer: transcoding video #{} {}x{} -> {}x{} using {} (audioCopy={})...",
             m_activeVideoJob.sourceId,
             m_activeVideoJob.sourceWidth, m_activeVideoJob.sourceHeight,
             tw, th, backendLabel,
             m_activeVideoJob.canCopyAudio && !m_activeVideoJob.retriedAudioEncode);
    m_ffmpegProcess->start(ObsYouTubeService::findFfmpegExecutable(), args);
}

void ObsMediaOptimizerService::handleProcessOutput() {
    if (!m_hasActiveVideoJob || !m_ffmpegProcess) return;
    m_activeVideoJob.stdoutBuffer += m_ffmpegProcess->readAllStandardOutput();
    m_activeVideoJob.stderrBuffer += m_ffmpegProcess->readAllStandardError();

    if (m_activeVideoJob.stage != VideoStage::Transcoding || m_activeVideoJob.durationMs <= 0) return;

    while (true) {
        const int nl = m_activeVideoJob.stdoutBuffer.indexOf('\n');
        if (nl < 0) break;
        const QString line = QString::fromUtf8(m_activeVideoJob.stdoutBuffer.left(nl)).trimmed();
        m_activeVideoJob.stdoutBuffer.remove(0, nl + 1);
        if (line.startsWith(QStringLiteral("out_time_us="))) {
            const qint64 outUs = line.mid(12).toLongLong();
            if (outUs > 0) {
                const int pct = std::clamp(
                    static_cast<int>((outUs / 1000.0) * 100.0 / static_cast<double>(m_activeVideoJob.durationMs)),
                    1, 99);
                if (pct != m_activeVideoJob.lastPercent) {
                    m_activeVideoJob.lastPercent = pct;
                    emit progressChanged(m_activeVideoJob.sourceId, pct,
                                         QStringLiteral("1080p %1%").arg(pct));
                }
            }
        }
    }
}

void ObsMediaOptimizerService::handleProcessFinished(int exitCode) {
    if (!m_hasActiveVideoJob) return;
    handleProcessOutput();

    if (m_activeVideoJob.cancelled) {
        QFile::remove(m_activeVideoJob.tempFilePath);
        finishActiveVideoJob();
        startNextVideoJob();
        return;
    }

    if (m_activeVideoJob.stage == VideoStage::Probing) {
        const QString probeText = QString::fromUtf8(m_activeVideoJob.stderrBuffer);
        const ParsedVideoInfo info = parseFfmpegProbeOutput(probeText);
        if (!info.valid) {
            const uint64_t id = m_activeVideoJob.sourceId;
            finishActiveVideoJob();
            emit optimizationSkipped(id);
            startNextVideoJob();
            return;
        }

        const int effW = info.rotated90 ? info.height : info.width;
        const int effH = info.rotated90 ? info.width : info.height;
        const QSize targetSize = computeFullHdTargetSize(effW, effH, kMaxLongSide, kMaxShortSide);
        const bool resolutionExceeded = targetSize.width() < effW || targetSize.height() < effH;
        const bool fpsExceeded = info.fps > 61.0;
        const bool heavyCodec = isSoftwareOnlyOrHeavyFormat(info.codec, info.pixFmt);

        if (!resolutionExceeded && !fpsExceeded && !heavyCodec) {
            LOG_INFO("OBS optimizer: video #{} ({}x{} {}@{}fps) already optimal for FullHD; skipped.",
                     m_activeVideoJob.sourceId, effW, effH,
                     info.codec.toUtf8().constData(), info.fps);
            recordOptimalVideoKey(m_activeVideoJob.cacheKey);
            const uint64_t id = m_activeVideoJob.sourceId;
            finishActiveVideoJob();
            emit optimizationSkipped(id);
            startNextVideoJob();
            return;
        }

        m_activeVideoJob.sourceWidth = effW;
        m_activeVideoJob.sourceHeight = effH;
        m_activeVideoJob.targetWidth = targetSize.width();
        m_activeVideoJob.targetHeight = targetSize.height();
        m_activeVideoJob.sourceFps = info.fps;
        m_activeVideoJob.durationMs = info.durationMs;
        m_activeVideoJob.capFpsTo60 = fpsExceeded;
        m_activeVideoJob.canCopyAudio = !info.hasAudio || isMp4StreamCopyAudioSafe(info.audioCodec);
        m_activeVideoJob.retriedAudioEncode = false;
        m_activeVideoJob.backendIndex = 0;

        emit progressChanged(m_activeVideoJob.sourceId, 1, QStringLiteral("1080p 1%"));
        if (!startNextAvailableBackend()) {
            const uint64_t id = m_activeVideoJob.sourceId;
            finishActiveVideoJob();
            emit optimizationFailed(id, QStringLiteral("Không có bộ mã hoá khả dụng để tối ưu video."));
            startNextVideoJob();
        }
        return;
    }

    // VideoStage::Transcoding finished
    const QFileInfo partInfo(m_activeVideoJob.tempFilePath);
    if (exitCode == 0 && partInfo.exists() && partInfo.size() > kMinValidVideoProxyBytes) {
        QFile::remove(m_activeVideoJob.targetFilePath);
        if (QFile::rename(m_activeVideoJob.tempFilePath, m_activeVideoJob.targetFilePath)) {
            const uint64_t id = m_activeVideoJob.sourceId;
            const QString outPath = m_activeVideoJob.targetFilePath;
            const double elapsedSec = std::max(
                0.001,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - m_activeVideoJob.startedAt).count());
            const double speedX = m_activeVideoJob.durationMs > 0
                ? (static_cast<double>(m_activeVideoJob.durationMs) / 1000.0) / elapsedSec
                : 0.0;
            LOG_INFO("OBS optimizer: video #{} ready at '{}' ({} bytes) in {:.2f}s ({:.2f}x realtime).",
                     id, outPath.toUtf8().constData(), partInfo.size(), elapsedSec, speedX);
            finishActiveVideoJob();
            emit optimizedReady(id, outPath);
            startNextVideoJob();
            return;
        }
    }

    QFile::remove(m_activeVideoJob.tempFilePath);
    const QString errText = QString::fromUtf8(m_activeVideoJob.stderrBuffer);
    const auto failedBackend = static_cast<TranscodeBackend>(m_activeVideoJob.backendIndex);

    // If audio stream-copy rejected an unusual bitstream in MP4 muxer, retry the same GPU backend with AAC encode.
    if (m_activeVideoJob.canCopyAudio && !m_activeVideoJob.retriedAudioEncode &&
        (errText.contains(QStringLiteral("Could not write header"), Qt::CaseInsensitive) ||
         errText.contains(QStringLiteral("codec not currently supported in container"), Qt::CaseInsensitive) ||
         errText.contains(QStringLiteral("Malformed AAC bitstream"), Qt::CaseInsensitive))) {
        m_activeVideoJob.retriedAudioEncode = true;
        LOG_WARN("OBS optimizer: audio stream-copy failed for video #{}; retrying same encoder with AAC.",
                 m_activeVideoJob.sourceId);
        startVideoTranscode(failedBackend);
        return;
    }

    // Permanently disable GPU backends whose hardware/driver is absent on this machine so future jobs skip them in 0 ms.
    if (failedBackend == TranscodeBackend::CudaNvenc || failedBackend == TranscodeBackend::NvencAuto) {
        if (errText.contains(QStringLiteral("Driver does not support"), Qt::CaseInsensitive) ||
            errText.contains(QStringLiteral("Cannot load nvEncodeAPI"), Qt::CaseInsensitive) ||
            errText.contains(QStringLiteral("No NVENC capable devices"), Qt::CaseInsensitive) ||
            errText.contains(QStringLiteral("Cannot load nvcuda"), Qt::CaseInsensitive)) {
            m_disabledBackends.insert(static_cast<int>(TranscodeBackend::CudaNvenc));
            m_disabledBackends.insert(static_cast<int>(TranscodeBackend::NvencAuto));
        }
    } else if (failedBackend == TranscodeBackend::QsvZeroCopy || failedBackend == TranscodeBackend::QsvAuto) {
        if (errText.contains(QStringLiteral("Error initializing an MFX session"), Qt::CaseInsensitive) ||
            errText.contains(QStringLiteral("Error creating a MFX session"), Qt::CaseInsensitive) ||
            errText.contains(QStringLiteral("Selected hardware device"), Qt::CaseInsensitive)) {
            m_disabledBackends.insert(static_cast<int>(TranscodeBackend::QsvZeroCopy));
            m_disabledBackends.insert(static_cast<int>(TranscodeBackend::QsvAuto));
        }
    } else if (failedBackend == TranscodeBackend::AmfAuto) {
        m_disabledBackends.insert(static_cast<int>(TranscodeBackend::AmfAuto));
    } else if (failedBackend == TranscodeBackend::MfHardware) {
        m_disabledBackends.insert(static_cast<int>(TranscodeBackend::MfHardware));
    }

    LOG_WARN("OBS optimizer: backend #{} failed for video #{} (exit={}); stepping to next accelerator.",
             m_activeVideoJob.backendIndex, m_activeVideoJob.sourceId, exitCode);
    ++m_activeVideoJob.backendIndex;
    if (startNextAvailableBackend()) {
        return;
    }

    LOG_ERROR("OBS optimizer: transcode failed for video #{} (exit={}, size={}): {}",
              m_activeVideoJob.sourceId, exitCode, partInfo.size(),
              errText.right(400).toStdString());
    const uint64_t id = m_activeVideoJob.sourceId;
    finishActiveVideoJob();
    emit optimizationFailed(id, QStringLiteral("Không thể tạo bản tối ưu FullHD cho video."));
    startNextVideoJob();
}

void ObsMediaOptimizerService::finishActiveVideoJob() {
    if (m_ffmpegProcess) {
        m_ffmpegProcess->disconnect(this);
        m_ffmpegProcess->deleteLater();
        m_ffmpegProcess = nullptr;
    }
    if (m_hasActiveVideoJob) {
        m_busySourceIds.erase(m_activeVideoJob.sourceId);
        m_hasActiveVideoJob = false;
        m_activeVideoJob = {};
    }
}
