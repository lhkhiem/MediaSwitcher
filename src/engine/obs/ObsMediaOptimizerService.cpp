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

#include <algorithm>
#include <cmath>
#include <memory>

namespace {
constexpr const char* kAutoOptimizeSettingKey = "media/autoOptimizeFullHd";
constexpr qint64 kMinValidVideoProxyBytes = 1024;
constexpr qint64 kMinValidImageProxyBytes = 512;
bool g_tryNvenc{true};
constexpr int kMaxLongSide = 1920;
constexpr int kMaxShortSide = 1080;

QString buildCacheKey(const std::filesystem::path& sourcePath) {
    const QFileInfo info(QString::fromStdWString(sourcePath.wstring()));
    const QString canonical = info.canonicalFilePath().isEmpty()
        ? info.absoluteFilePath()
        : info.canonicalFilePath();
    const QString signature = QStringLiteral("%1|%2|%3|fullhd_v1")
        .arg(canonical.toLower())
        .arg(info.size())
        .arg(info.lastModified().toSecsSinceEpoch());
    return QString::fromLatin1(
        QCryptographicHash::hash(signature.toUtf8(), QCryptographicHash::Sha1).toHex());
}

bool isHeavyOrTenBitFormat(const QString& codec, const QString& pixFmt) {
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
    return p.contains(QStringLiteral("10le")) ||
        p.contains(QStringLiteral("10be")) ||
        p.contains(QStringLiteral("12le")) ||
        p.contains(QStringLiteral("yuv422")) ||
        p.contains(QStringLiteral("yuv444"));
}

struct ParsedVideoInfo {
    bool valid{false};
    int width{0};
    int height{0};
    double fps{0.0};
    qint64 durationMs{0};
    QString codec;
    QString pixFmt;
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
    m_imageWorkers.setMaxThreadCount(2);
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

void ObsMediaOptimizerService::optimizeSource(uint64_t sourceId,
                                              const std::filesystem::path& sourcePath,
                                              ObsCatalogSourceType type,
                                              const std::filesystem::path& cacheDirectory,
                                              bool force) {
    if (sourceId == 0 || sourcePath.empty() || !std::filesystem::is_regular_file(sourcePath)) return;
    if (type != ObsCatalogSourceType::ImageFile && type != ObsCatalogSourceType::VideoFile) return;

    cancel(sourceId);
    m_busySourceIds.insert(sourceId);

    if (type == ObsCatalogSourceType::ImageFile) {
        auto cancelFlag = std::make_shared<std::atomic_bool>(false);
        m_imageCancelFlags[sourceId] = cancelFlag;
        emit progressChanged(sourceId, 0, QStringLiteral("1080p ..."));
        auto* task = new ImageOptimizeTask(
            sourceId, sourcePath, cacheDirectory, force, this,
            [cancelFlag] { return cancelFlag->load(); });
        task->setAutoDelete(true);
        m_imageWorkers.start(task);
        return;
    }

    VideoJob job;
    job.sourceId = sourceId;
    job.sourcePath = sourcePath;
    job.cacheDirectory = cacheDirectory;
    job.force = force;
    m_videoQueue.push_back(std::move(job));
    emit progressChanged(sourceId, 0, QStringLiteral("1080p ..."));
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
        const QString key = buildCacheKey(m_activeVideoJob.sourcePath);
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

void ObsMediaOptimizerService::startVideoTranscode(bool useNvenc) {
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

    QString vf = QStringLiteral("scale=%1:%2:flags=bicubic")
        .arg(m_activeVideoJob.targetWidth)
        .arg(m_activeVideoJob.targetHeight);
    if (m_activeVideoJob.capFpsTo60) {
        vf += QStringLiteral(",fps=60");
    }

    QStringList args;
    args << QStringLiteral("-y")
         << QStringLiteral("-hide_banner")
         << QStringLiteral("-i") << QString::fromStdWString(m_activeVideoJob.sourcePath.wstring())
         << QStringLiteral("-map") << QStringLiteral("0:v:0")
         << QStringLiteral("-map") << QStringLiteral("0:a?")
         << QStringLiteral("-vf") << vf;

    if (useNvenc) {
        args << QStringLiteral("-c:v") << QStringLiteral("h264_nvenc")
             << QStringLiteral("-preset") << QStringLiteral("p4")
             << QStringLiteral("-cq") << QStringLiteral("20")
             << QStringLiteral("-pix_fmt") << QStringLiteral("yuv420p");
    } else {
        args << QStringLiteral("-c:v") << QStringLiteral("libx264")
             << QStringLiteral("-preset") << QStringLiteral("veryfast")
             << QStringLiteral("-crf") << QStringLiteral("19")
             << QStringLiteral("-pix_fmt") << QStringLiteral("yuv420p")
             << QStringLiteral("-threads") << QStringLiteral("4");
    }

    args << QStringLiteral("-c:a") << QStringLiteral("aac")
         << QStringLiteral("-b:a") << QStringLiteral("192k")
         << QStringLiteral("-movflags") << QStringLiteral("+faststart")
         << QStringLiteral("-progress") << QStringLiteral("pipe:1")
         << QStringLiteral("-nostats")
         << m_activeVideoJob.tempFilePath;

    m_ffmpegProcess = new QProcess(this);
    connect(m_ffmpegProcess, &QProcess::readyReadStandardOutput,
            this, &ObsMediaOptimizerService::handleProcessOutput);
    connect(m_ffmpegProcess, &QProcess::readyReadStandardError,
            this, &ObsMediaOptimizerService::handleProcessOutput);
    connect(m_ffmpegProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this](int exitCode, QProcess::ExitStatus) { handleProcessFinished(exitCode); });

    LOG_INFO("OBS optimizer: transcoding video #{} {}x{} -> {}x{} using {}...",
             m_activeVideoJob.sourceId,
             m_activeVideoJob.sourceWidth, m_activeVideoJob.sourceHeight,
             m_activeVideoJob.targetWidth, m_activeVideoJob.targetHeight,
             useNvenc ? "h264_nvenc" : "libx264");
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
        const bool heavyCodec = isHeavyOrTenBitFormat(info.codec, info.pixFmt);

        if (!resolutionExceeded && !fpsExceeded && !heavyCodec) {
            LOG_INFO("OBS optimizer: video #{} ({}x{} {}@{}fps) already optimal for FullHD; skipped.",
                     m_activeVideoJob.sourceId, effW, effH,
                     info.codec.toUtf8().constData(), info.fps);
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

        emit progressChanged(m_activeVideoJob.sourceId, 1, QStringLiteral("1080p 1%"));
        m_activeVideoJob.triedSoftwareFallback = !g_tryNvenc;
        startVideoTranscode(g_tryNvenc);
        return;
    }

    // VideoStage::Transcoding finished
    const QFileInfo partInfo(m_activeVideoJob.tempFilePath);
    if (exitCode == 0 && partInfo.exists() && partInfo.size() > kMinValidVideoProxyBytes) {
        QFile::remove(m_activeVideoJob.targetFilePath);
        if (QFile::rename(m_activeVideoJob.tempFilePath, m_activeVideoJob.targetFilePath)) {
            const uint64_t id = m_activeVideoJob.sourceId;
            const QString outPath = m_activeVideoJob.targetFilePath;
            LOG_INFO("OBS optimizer: video #{} ready at '{}' ({} bytes).",
                     id, outPath.toUtf8().constData(), partInfo.size());
            finishActiveVideoJob();
            emit optimizedReady(id, outPath);
            startNextVideoJob();
            return;
        }
    }

    QFile::remove(m_activeVideoJob.tempFilePath);
    if (!m_activeVideoJob.triedSoftwareFallback) {
        m_activeVideoJob.triedSoftwareFallback = true;
        g_tryNvenc = false;
        LOG_WARN("OBS optimizer: NVENC failed for video #{} (exit={}); falling back to libx264.",
                 m_activeVideoJob.sourceId, exitCode);
        startVideoTranscode(false);
        return;
    }

    LOG_ERROR("OBS optimizer: transcode failed for video #{} (exit={}, size={}): {}",
              m_activeVideoJob.sourceId, exitCode, partInfo.size(),
              QString::fromUtf8(m_activeVideoJob.stderrBuffer).right(400).toStdString());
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
