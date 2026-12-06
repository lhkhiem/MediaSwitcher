#include "ObsYouTubeService.h"

#include "common/config/Config.h"
#include "common/logger/Logger.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <utility>

namespace {
QString findBundledOrPathTool(const QString& fileName, const QString& pathCommandName) {
    const QString appDir = QCoreApplication::applicationDirPath();
    const QString workspaceDir = QDir(QString::fromStdString(Config::getInstance().getWorkspacePath())).absolutePath();
    const QStringList candidates{
        QDir(appDir).filePath(QStringLiteral("tools/%1").arg(fileName)),
        QDir(appDir).filePath(fileName),
        QDir(workspaceDir).filePath(QStringLiteral("tools/%1").arg(fileName)),
        QStringLiteral("D:/deps/youtube-tools/%1").arg(fileName),
    };
    for (const QString& candidate : candidates) {
        const QFileInfo info(candidate);
        if (info.exists() && info.isFile()) return info.absoluteFilePath();
    }
    return QStandardPaths::findExecutable(pathCommandName);
}

QString sanitizeFileToken(const QString& raw) {
    QString clean = raw;
    clean.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_-]")), QStringLiteral("_"));
    if (clean.isEmpty()) clean = QStringLiteral("youtube_video");
    return clean.left(64);
}

QString parseYtDlpError(const QByteArray& stderrBytes) {
    const QString text = QString::fromUtf8(stderrBytes).trimmed();
    const QStringList lines = text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
        const QString line = it->trimmed();
        if (line.contains(QStringLiteral("ERROR:"), Qt::CaseInsensitive)) {
            return line;
        }
    }
    return lines.isEmpty() ? QString() : lines.last().trimmed();
}
} // namespace

ObsYouTubeService::ObsYouTubeService(QObject* parent)
    : QObject(parent), m_network(new QNetworkAccessManager(this)) {}

ObsYouTubeService::~ObsYouTubeService() {
    cancelAll();
    if (m_updateProcess) {
        m_updateProcess->kill();
        m_updateProcess->waitForFinished(1000);
        m_updateProcess->deleteLater();
        m_updateProcess = nullptr;
    }
}

bool ObsYouTubeService::isValidYouTubeUrl(const QString& url) {
    const QUrl parsed(url.trimmed());
    if (!parsed.isValid()) return false;
    const QString scheme = parsed.scheme().toLower();
    if (scheme != QStringLiteral("http") && scheme != QStringLiteral("https")) return false;
    const QString host = parsed.host().toLower();
    const bool isYouTubeHost = host == QStringLiteral("youtu.be") ||
        host == QStringLiteral("youtube.com") ||
        host.endsWith(QStringLiteral(".youtube.com")) ||
        host == QStringLiteral("youtube-nocookie.com") ||
        host.endsWith(QStringLiteral(".youtube-nocookie.com"));
    if (!isYouTubeHost) return false;
    return !extractVideoId(url).isEmpty();
}

QString ObsYouTubeService::extractVideoId(const QString& url) {
    const QUrl parsed(url.trimmed());
    if (!parsed.isValid()) return {};
    const QString host = parsed.host().toLower();
    const QString path = parsed.path();
    if (host == QStringLiteral("youtu.be")) {
        const QString segment = path.section(QLatin1Char('/'), 1, 1);
        return segment.trimmed();
    }
    const QUrlQuery query(parsed);
    if (query.hasQueryItem(QStringLiteral("v"))) {
        return query.queryItemValue(QStringLiteral("v")).trimmed();
    }
    for (const QString& prefix : {QStringLiteral("/shorts/"), QStringLiteral("/live/"), QStringLiteral("/embed/")}) {
        if (path.startsWith(prefix)) {
            return path.mid(prefix.size()).section(QLatin1Char('/'), 0, 0).trimmed();
        }
    }
    return {};
}

QString ObsYouTubeService::findYtDlpExecutable() {
    return findBundledOrPathTool(QStringLiteral("yt-dlp.exe"), QStringLiteral("yt-dlp"));
}

QString ObsYouTubeService::findFfmpegExecutable() {
    return findBundledOrPathTool(QStringLiteral("ffmpeg.exe"), QStringLiteral("ffmpeg"));
}

QString ObsYouTubeService::findJsRuntime() {
    const QString deno = findBundledOrPathTool(QStringLiteral("deno.exe"), QStringLiteral("deno"));
    if (!deno.isEmpty()) return QStringLiteral("deno:%1").arg(deno);
    const QString node = findBundledOrPathTool(QStringLiteral("node.exe"), QStringLiteral("node"));
    if (!node.isEmpty()) return QStringLiteral("node:%1").arg(node);
    return {};
}

void ObsYouTubeService::prepareSource(uint64_t sourceId, const QString& url, int maxHeight,
                                      const std::filesystem::path& cacheDirectory) {
    cancel(sourceId);

    const QString ytDlp = findYtDlpExecutable();
    if (ytDlp.isEmpty()) {
        emit failed(sourceId, QStringLiteral("Không tìm thấy yt-dlp.exe trong thư mục tools/ hoặc PATH."));
        return;
    }
    if (!isValidYouTubeUrl(url)) {
        emit failed(sourceId, QStringLiteral("URL YouTube không hợp lệ."));
        return;
    }

    auto job = std::make_unique<Job>();
    job->sourceId = sourceId;
    job->url = url.trimmed();
    job->maxHeight = maxHeight > 0 ? maxHeight : 1080;
    job->cacheDirectory = cacheDirectory;
    job->videoId = sanitizeFileToken(extractVideoId(job->url));
    m_jobs[sourceId] = std::move(job);

    startProbe(sourceId);
}

void ObsYouTubeService::cancel(uint64_t sourceId) {
    const auto it = m_jobs.find(sourceId);
    if (it == m_jobs.end()) return;
    it->second->cancelled = true;
    if (it->second->process) {
        it->second->process->disconnect(this);
        it->second->process->kill();
        it->second->process->waitForFinished(1000);
        it->second->process->deleteLater();
        it->second->process = nullptr;
    }
    m_jobs.erase(it);
}

void ObsYouTubeService::cancelAll() {
    std::vector<uint64_t> ids;
    ids.reserve(m_jobs.size());
    for (const auto& [id, _] : m_jobs) ids.push_back(id);
    for (const uint64_t id : ids) cancel(id);
}

bool ObsYouTubeService::isBusy(uint64_t sourceId) const {
    return m_jobs.contains(sourceId);
}

void ObsYouTubeService::updateYtDlp() {
    if (m_updateProcess) return;
    const QString ytDlp = findYtDlpExecutable();
    if (ytDlp.isEmpty()) {
        emit ytDlpUpdateFinished(false, QStringLiteral("Không tìm thấy yt-dlp.exe."));
        return;
    }
    m_updateProcess = new QProcess(this);
    connect(m_updateProcess, &QProcess::finished, this,
            [this](int exitCode, QProcess::ExitStatus exitStatus) {
        const QString out = QString::fromUtf8(m_updateProcess->readAllStandardOutput()).trimmed();
        const QString err = QString::fromUtf8(m_updateProcess->readAllStandardError()).trimmed();
        const bool ok = exitStatus == QProcess::NormalExit && exitCode == 0;
        const QString msg = ok ? (out.isEmpty() ? QStringLiteral("yt-dlp đã ở phiên bản mới nhất.") : out)
                               : (err.isEmpty() ? out : err);
        m_updateProcess->deleteLater();
        m_updateProcess = nullptr;
        emit ytDlpUpdateFinished(ok, msg);
    });
    m_updateProcess->start(ytDlp, {QStringLiteral("-U")});
}

void ObsYouTubeService::appendCommonYtDlpArgs(QStringList& args) const {
    args << QStringLiteral("--no-playlist")
         << QStringLiteral("--no-warnings")
         << QStringLiteral("--no-color");
    const QString ffmpeg = findFfmpegExecutable();
    if (!ffmpeg.isEmpty()) {
        args << QStringLiteral("--ffmpeg-location") << QFileInfo(ffmpeg).absolutePath();
    }
    const QString jsRuntime = findJsRuntime();
    if (!jsRuntime.isEmpty()) {
        args << QStringLiteral("--js-runtimes") << jsRuntime;
    }
}

void ObsYouTubeService::startProbe(uint64_t sourceId) {
    const auto it = m_jobs.find(sourceId);
    if (it == m_jobs.end()) return;
    Job& job = *it->second;
    job.stage = JobStage::Probing;
    job.stdoutBuffer.clear();
    job.stderrBuffer.clear();

    QStringList args;
    appendCommonYtDlpArgs(args);
    args << QStringLiteral("--dump-single-json") << job.url;

    auto* proc = new QProcess(this);
    job.process = proc;
    connect(proc, &QProcess::readyReadStandardOutput, this, [this, sourceId] { handleProcessOutput(sourceId); });
    connect(proc, &QProcess::readyReadStandardError, this, [this, sourceId] {
        if (const auto found = m_jobs.find(sourceId); found != m_jobs.end() && found->second->process) {
            found->second->stderrBuffer.append(found->second->process->readAllStandardError());
        }
    });
    connect(proc, &QProcess::finished, this,
            [this, sourceId](int exitCode, QProcess::ExitStatus) { handleProcessFinished(sourceId, exitCode); });
    connect(proc, &QProcess::errorOccurred, this, [this, sourceId](QProcess::ProcessError) {
        if (const auto found = m_jobs.find(sourceId); found != m_jobs.end() && !found->second->cancelled) {
            const QString err = found->second->process ? found->second->process->errorString() : QStringLiteral("Process error");
            cleanupJob(sourceId);
            emit failed(sourceId, err);
        }
    });

    emit progressChanged(sourceId, 0, QStringLiteral("Đang phân tích link YouTube..."));
    LOG_INFO("OBS YouTube: Probing source #{} url='{}' maxHeight={}.", sourceId, job.url.toUtf8().constData(), job.maxHeight);
    proc->start(findYtDlpExecutable(), args);
}

void ObsYouTubeService::startResolveLiveUrl(uint64_t sourceId) {
    const auto it = m_jobs.find(sourceId);
    if (it == m_jobs.end()) return;
    Job& job = *it->second;
    job.stage = JobStage::ResolvingLiveUrl;
    job.stdoutBuffer.clear();
    job.stderrBuffer.clear();

    QStringList args;
    appendCommonYtDlpArgs(args);
    args << QStringLiteral("-g")
         << QStringLiteral("-f")
         << QStringLiteral("b[height<=%1]/b").arg(job.maxHeight)
         << job.url;

    auto* proc = new QProcess(this);
    job.process = proc;
    connect(proc, &QProcess::readyReadStandardOutput, this, [this, sourceId] { handleProcessOutput(sourceId); });
    connect(proc, &QProcess::readyReadStandardError, this, [this, sourceId] {
        if (const auto found = m_jobs.find(sourceId); found != m_jobs.end() && found->second->process) {
            found->second->stderrBuffer.append(found->second->process->readAllStandardError());
        }
    });
    connect(proc, &QProcess::finished, this,
            [this, sourceId](int exitCode, QProcess::ExitStatus) { handleProcessFinished(sourceId, exitCode); });
    proc->start(findYtDlpExecutable(), args);
}

void ObsYouTubeService::startVodDownload(uint64_t sourceId) {
    const auto it = m_jobs.find(sourceId);
    if (it == m_jobs.end()) return;
    Job& job = *it->second;

    const QString cacheDir = QString::fromStdWString(job.cacheDirectory.wstring());
    QDir().mkpath(cacheDir);
    const QString baseName = QStringLiteral("%1_%2p").arg(job.videoId).arg(job.maxHeight);
    const QString finalMp4 = QDir(cacheDir).filePath(baseName + QStringLiteral(".mp4"));
    const QString finalMkv = QDir(cacheDir).filePath(baseName + QStringLiteral(".mkv"));

    for (const QString& existing : {finalMp4, finalMkv}) {
        const QFileInfo info(existing);
        if (info.exists() && info.isFile() && info.size() > 16 * 1024) {
            const QString title = job.title;
            const qint64 durationMs = job.durationMs;
            LOG_INFO("OBS YouTube: Using cached VOD '{}' for source #{}.",
                     existing.toUtf8().constData(), sourceId);
            cleanupJob(sourceId);
            emit vodReady(sourceId, title, existing, durationMs);
            return;
        }
    }

    job.stage = JobStage::DownloadingVod;
    job.targetFilePath = finalMp4;
    job.tempOutputPath = QDir(cacheDir).filePath(baseName + QStringLiteral(".part.mp4"));
    QFile::remove(job.tempOutputPath);
    job.stdoutBuffer.clear();
    job.stderrBuffer.clear();

    const bool hasFfmpeg = !findFfmpegExecutable().isEmpty();
    const QString formatSpec = hasFfmpeg
        ? QStringLiteral("bv*[vcodec^=avc1][height<=%1]+ba[acodec^=mp4a]/bv*[height<=%1]+ba/b[ext=mp4][height<=%1]/b")
              .arg(job.maxHeight)
        : QStringLiteral("b[ext=mp4][height<=%1]/b[ext=mp4]/b").arg(job.maxHeight);

    QStringList args;
    appendCommonYtDlpArgs(args);
    args << QStringLiteral("--newline")
         << QStringLiteral("--progress")
         << QStringLiteral("-f") << formatSpec;
    if (hasFfmpeg) {
        args << QStringLiteral("--merge-output-format") << QStringLiteral("mp4");
    }
    args << QStringLiteral("-o") << job.tempOutputPath
         << job.url;

    auto* proc = new QProcess(this);
    job.process = proc;
    connect(proc, &QProcess::readyReadStandardOutput, this, [this, sourceId] { handleProcessOutput(sourceId); });
    connect(proc, &QProcess::readyReadStandardError, this, [this, sourceId] {
        if (const auto found = m_jobs.find(sourceId); found != m_jobs.end() && found->second->process) {
            found->second->stderrBuffer.append(found->second->process->readAllStandardError());
        }
    });
    connect(proc, &QProcess::finished, this,
            [this, sourceId](int exitCode, QProcess::ExitStatus) { handleProcessFinished(sourceId, exitCode); });

    emit progressChanged(sourceId, 0, QStringLiteral("Đang tải video YouTube..."));
    LOG_INFO("OBS YouTube: Downloading VOD source #{} -> '{}' (ffmpeg={}).",
             sourceId, job.tempOutputPath.toUtf8().constData(), hasFfmpeg);
    proc->start(findYtDlpExecutable(), args);
}

void ObsYouTubeService::fetchThumbnail(uint64_t sourceId, const QString& thumbnailUrl) {
    if (!m_network || thumbnailUrl.isEmpty()) return;
    const QUrl url(thumbnailUrl);
    if (!url.isValid()) return;
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    QNetworkReply* reply = m_network->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, sourceId, reply] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) return;
        QImage image;
        if (image.loadFromData(reply->readAll()) && !image.isNull()) {
            emit thumbnailDownloaded(sourceId, image);
        }
    });
}

void ObsYouTubeService::handleProcessOutput(uint64_t sourceId) {
    const auto it = m_jobs.find(sourceId);
    if (it == m_jobs.end() || !it->second->process) return;
    Job& job = *it->second;
    const QByteArray chunk = job.process->readAllStandardOutput();
    job.stdoutBuffer.append(chunk);

    if (job.stage == JobStage::DownloadingVod) {
        static const QRegularExpression progressRe(QStringLiteral("\\[download\\]\\s+(\\d+(?:\\.\\d+)?)%"));
        const QString text = QString::fromUtf8(chunk);
        auto matchIt = progressRe.globalMatch(text);
        int latestPercent = job.lastPercent;
        while (matchIt.hasNext()) {
            const auto match = matchIt.next();
            latestPercent = std::clamp(static_cast<int>(match.captured(1).toDouble()), 0, 99);
        }
        if (text.contains(QStringLiteral("[Merger]"), Qt::CaseInsensitive) ||
            text.contains(QStringLiteral("Merging formats"), Qt::CaseInsensitive)) {
            job.lastPercent = 99;
            emit progressChanged(sourceId, 99, QStringLiteral("Đang ghép video & âm thanh..."));
        } else if (latestPercent >= 0 && latestPercent != job.lastPercent) {
            job.lastPercent = latestPercent;
            emit progressChanged(sourceId, latestPercent, QStringLiteral("Đang tải %1%").arg(latestPercent));
        }
    }
}

void ObsYouTubeService::handleProcessFinished(uint64_t sourceId, int exitCode) {
    const auto it = m_jobs.find(sourceId);
    if (it == m_jobs.end()) return;
    Job& job = *it->second;
    if (job.cancelled) {
        cleanupJob(sourceId);
        return;
    }

    if (job.process) {
        job.stdoutBuffer.append(job.process->readAllStandardOutput());
        job.stderrBuffer.append(job.process->readAllStandardError());
        job.process->deleteLater();
        job.process = nullptr;
    }

    if (exitCode != 0) {
        const QString err = parseYtDlpError(job.stderrBuffer);
        LOG_WARN("OBS YouTube: Stage {} failed for source #{} (exit={}): {}",
                 static_cast<int>(job.stage), sourceId, exitCode, err.toUtf8().constData());
        cleanupJob(sourceId);
        emit failed(sourceId, err.isEmpty() ? QStringLiteral("Không thể tải hoặc phân tích video YouTube.") : err);
        return;
    }

    if (job.stage == JobStage::Probing) {
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson(job.stdoutBuffer.trimmed(), &parseError);
        if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
            cleanupJob(sourceId);
            emit failed(sourceId, QStringLiteral("Không đọc được thông tin video YouTube."));
            return;
        }
        const QJsonObject root = doc.object();
        const QString rawId = root.value(QStringLiteral("id")).toString();
        if (!rawId.isEmpty()) job.videoId = sanitizeFileToken(rawId);
        job.title = root.value(QStringLiteral("title")).toString().trimmed();
        job.durationMs = static_cast<qint64>(std::max(0.0, root.value(QStringLiteral("duration")).toDouble(0.0)) * 1000.0);
        job.isLive = root.value(QStringLiteral("is_live")).toBool(false);
        const QString thumbUrl = root.value(QStringLiteral("thumbnail")).toString();
        if (!thumbUrl.isEmpty()) fetchThumbnail(sourceId, thumbUrl);

        if (job.isLive) {
            emit progressChanged(sourceId, 50, QStringLiteral("Đang lấy luồng YouTube Live..."));
            startResolveLiveUrl(sourceId);
        } else {
            startVodDownload(sourceId);
        }
        return;
    }

    if (job.stage == JobStage::ResolvingLiveUrl) {
        const QString output = QString::fromUtf8(job.stdoutBuffer).trimmed();
        const QString hlsUrl = output.split(QRegularExpression(QStringLiteral("[\\r\\n]+")), Qt::SkipEmptyParts)
            .value(0).trimmed();
        if (hlsUrl.isEmpty()) {
            cleanupJob(sourceId);
            emit failed(sourceId, QStringLiteral("Không tìm thấy luồng phát trực tiếp (HLS) cho YouTube Live."));
            return;
        }
        const QString title = job.title;
        cleanupJob(sourceId);
        emit liveReady(sourceId, title, hlsUrl);
        return;
    }

    if (job.stage == JobStage::DownloadingVod) {
        QString actualTemp = job.tempOutputPath;
        QString actualFinal = job.targetFilePath;
        if (!QFileInfo::exists(actualTemp)) {
            const QString mkvTemp = actualTemp.left(actualTemp.size() - 4) + QStringLiteral(".mkv");
            const QString webmTemp = actualTemp.left(actualTemp.size() - 4) + QStringLiteral(".webm");
            if (QFileInfo::exists(mkvTemp)) {
                actualTemp = mkvTemp;
                actualFinal = actualFinal.left(actualFinal.size() - 4) + QStringLiteral(".mkv");
            } else if (QFileInfo::exists(webmTemp)) {
                actualTemp = webmTemp;
                actualFinal = actualFinal.left(actualFinal.size() - 4) + QStringLiteral(".webm");
            }
        }
        if (!QFileInfo::exists(actualTemp)) {
            cleanupJob(sourceId);
            emit failed(sourceId, QStringLiteral("Tệp video YouTube sau khi tải không tồn tại."));
            return;
        }
        QFile::remove(actualFinal);
        if (!QFile::rename(actualTemp, actualFinal)) {
            cleanupJob(sourceId);
            emit failed(sourceId, QStringLiteral("Không thể lưu tệp video YouTube vào thư mục cache."));
            return;
        }
        const QString title = job.title;
        const qint64 durationMs = job.durationMs;
        LOG_INFO("OBS YouTube: VOD ready for source #{} -> '{}'.", sourceId, actualFinal.toUtf8().constData());
        cleanupJob(sourceId);
        emit vodReady(sourceId, title, actualFinal, durationMs);
    }
}

void ObsYouTubeService::cleanupJob(uint64_t sourceId) {
    const auto it = m_jobs.find(sourceId);
    if (it == m_jobs.end()) return;
    if (it->second->process) {
        it->second->process->disconnect(this);
        it->second->process->deleteLater();
        it->second->process = nullptr;
    }
    m_jobs.erase(it);
}
