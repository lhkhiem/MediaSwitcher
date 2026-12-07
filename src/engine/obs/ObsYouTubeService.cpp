#include "ObsYouTubeService.h"

#include "common/config/Config.h"
#include "common/logger/Logger.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <utility>

namespace {
constexpr qint64 kFastStreamReadyBytes = 128 * 1024;
constexpr qint64 kMaxSocketBufferedBytes = 512 * 1024;
constexpr qint64 kSocketChunkBytes = 64 * 1024;
constexpr qint64 kMinValidMediaBytes = 16 * 1024;

void configureBackgroundProcess(QProcess* proc) {
#ifdef _WIN32
    if (!proc) return;
    proc->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
        args->flags |= CREATE_NO_WINDOW;
    });
#else
    Q_UNUSED(proc);
#endif
}

QString findBundledOrPathTool(const QString& relativeOrFileName, const QString& pathCommandName = {}) {
    const QString appDir = QCoreApplication::applicationDirPath();
    const QString workspaceDir = QDir(QString::fromStdString(Config::getInstance().getWorkspacePath())).absolutePath();
    const QStringList candidates{
        QDir(appDir).filePath(QStringLiteral("tools/%1").arg(relativeOrFileName)),
        QDir(appDir).filePath(relativeOrFileName),
        QDir(workspaceDir).filePath(QStringLiteral("tools/%1").arg(relativeOrFileName)),
        QDir(appDir).filePath(QStringLiteral("../../../tools/%1").arg(relativeOrFileName)),
        QStringLiteral("D:/deps/youtube-tools/%1").arg(relativeOrFileName),
    };
    for (const QString& candidate : candidates) {
        const QFileInfo info(candidate);
        if (info.exists() && info.isFile()) return info.absoluteFilePath();
    }
    if (!pathCommandName.isEmpty()) {
        return QStandardPaths::findExecutable(pathCommandName);
    }
    return {};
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

QString extractUserAgent(const QJsonObject& headersObj) {
    for (auto it = headersObj.begin(); it != headersObj.end(); ++it) {
        if (it.key().compare(QStringLiteral("User-Agent"), Qt::CaseInsensitive) == 0) {
            return it.value().toString().trimmed();
        }
    }
    return QStringLiteral("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36");
}
} // namespace

ObsYouTubeService::ObsYouTubeService(QObject* parent)
    : QObject(parent), m_network(new QNetworkAccessManager(this)) {
    ensureStreamServer();
    QTimer::singleShot(0, this, &ObsYouTubeService::ensureWarmWorker);
}

ObsYouTubeService::~ObsYouTubeService() {
    cancelAll();
    cancelPrewarm();
    for (auto& [sock, _] : m_streamClients) {
        if (sock) {
            sock->disconnect(this);
            sock->abort();
        }
    }
    m_streamClients.clear();
    for (auto& [_, session] : m_sessions) {
        if (session && session->process) {
            session->process->disconnect(this);
            session->process->kill();
            session->process->waitForFinished(500);
        }
        if (session && session->streamWriter) {
            session->streamWriter->close();
        }
        if (session && !session->streamFilePath.isEmpty()) {
            QFile::remove(session->streamFilePath);
        }
    }
    m_sessions.clear();

    stopWarmWorker();
    if (m_updateProcess) {
        m_updateProcess->disconnect(this);
        m_updateProcess->kill();
        m_updateProcess->waitForFinished(1000);
        m_updateProcess->deleteLater();
        m_updateProcess = nullptr;
    }
    if (m_streamServer) {
        m_streamServer->close();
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

QString ObsYouTubeService::normalizeYouTubeUrl(const QString& url) {
    const QString trimmed = url.trimmed();
    const QString videoId = extractVideoId(trimmed);
    if (videoId.isEmpty()) return trimmed;
    const QUrl parsed(trimmed);
    if (parsed.path().startsWith(QStringLiteral("/live/"))) {
        return QStringLiteral("https://www.youtube.com/live/%1").arg(videoId);
    }
    return QStringLiteral("https://www.youtube.com/watch?v=%1").arg(videoId);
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

QString ObsYouTubeService::findPythonWorkerExecutable() {
    return findBundledOrPathTool(QStringLiteral("python/python.exe"));
}

QString ObsYouTubeService::findWorkerScriptPath() {
    return findBundledOrPathTool(QStringLiteral("yt_worker.py"));
}

void ObsYouTubeService::ensureWarmWorker() {
    if (m_workerProcess && m_workerProcess->state() != QProcess::NotRunning) {
        return;
    }
    const QString pyExe = findPythonWorkerExecutable();
    const QString scriptPath = findWorkerScriptPath();
    if (pyExe.isEmpty() || scriptPath.isEmpty()) {
        LOG_INFO("OBS YouTube: Portable Python worker not found (py='{}' script='{}'); CLI fallback active.",
                 pyExe.toUtf8().constData(), scriptPath.toUtf8().constData());
        return;
    }

    if (m_workerProcess) {
        m_workerProcess->disconnect(this);
        m_workerProcess->deleteLater();
        m_workerProcess = nullptr;
    }

    m_workerReady = false;
    m_workerStdoutBuffer.clear();
    m_workerProcess = new QProcess(this);
    configureBackgroundProcess(m_workerProcess);

    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    const std::filesystem::path ytCache = std::filesystem::path(Config::getInstance().getWorkspacePath()) /
        "cache" / "youtube" / "yt-dlp-cache";
    std::error_code ec;
    std::filesystem::create_directories(ytCache, ec);
    env.insert(QStringLiteral("MS_YTDLP_CACHE_DIR"), QString::fromStdWString(ytCache.wstring()));

    const QString ffmpegExe = findFfmpegExecutable();
    if (!ffmpegExe.isEmpty()) {
        const QString ffmpegDir = QFileInfo(ffmpegExe).absolutePath();
        env.insert(QStringLiteral("MS_FFMPEG_DIR"), ffmpegDir);
        env.insert(QStringLiteral("PATH"), ffmpegDir + QLatin1Char(';') + env.value(QStringLiteral("PATH")));
    }
    const QString jsRuntime = findJsRuntime();
    if (!jsRuntime.isEmpty()) {
        env.insert(QStringLiteral("MS_JS_RUNTIME"), jsRuntime);
    }
    env.insert(QStringLiteral("PYTHONUTF8"), QStringLiteral("1"));
    env.insert(QStringLiteral("PYTHONIOENCODING"), QStringLiteral("utf-8"));
    m_workerProcess->setProcessEnvironment(env);

    connect(m_workerProcess, &QProcess::readyReadStandardOutput, this, &ObsYouTubeService::handleWorkerStdout);
    connect(m_workerProcess, &QProcess::readyReadStandardError, this, [this] {
        if (m_workerProcess) m_workerProcess->readAllStandardError();
    });
    connect(m_workerProcess, &QProcess::finished, this, [this](int exitCode, QProcess::ExitStatus) {
        LOG_WARN("OBS YouTube: Warm worker exited (code={}). Falling back pending requests to CLI.", exitCode);
        m_workerReady = false;
        const auto pendingCopy = m_pendingWorkerReqs;
        m_pendingWorkerReqs.clear();
        for (auto it = pendingCopy.begin(); it != pendingCopy.end(); ++it) {
            const auto sessIt = m_sessions.find(it.value().toStdString());
            if (sessIt != m_sessions.end() && sessIt->second &&
                sessIt->second->stage == SessionStage::Resolving) {
                startCliSinglePassResolve(*sessIt->second);
            }
        }
    });

    m_workerProcess->start(pyExe, {QStringLiteral("-u"), scriptPath});
    LOG_INFO("OBS YouTube: Started persistent warm yt-dlp worker ('{}').", pyExe.toUtf8().constData());
}

void ObsYouTubeService::stopWarmWorker() {
    if (!m_workerProcess) return;
    m_workerProcess->disconnect(this);
    if (m_workerProcess->state() != QProcess::NotRunning) {
        m_workerProcess->write("{\"cmd\":\"quit\"}\n");
        m_workerProcess->closeWriteChannel();
        if (!m_workerProcess->waitForFinished(500)) {
            m_workerProcess->kill();
            m_workerProcess->waitForFinished(500);
        }
    }
    m_workerProcess->deleteLater();
    m_workerProcess = nullptr;
    m_workerReady = false;
    m_pendingWorkerReqs.clear();
}

void ObsYouTubeService::handleWorkerStdout() {
    if (!m_workerProcess) return;
    m_workerStdoutBuffer.append(m_workerProcess->readAllStandardOutput());
    int newlineIdx = -1;
    while ((newlineIdx = m_workerStdoutBuffer.indexOf('\n')) >= 0) {
        const QByteArray line = m_workerStdoutBuffer.left(newlineIdx).trimmed();
        m_workerStdoutBuffer.remove(0, newlineIdx + 1);
        if (!line.isEmpty()) {
            handleWorkerMessage(line);
        }
    }
}

void ObsYouTubeService::handleWorkerMessage(const QByteArray& line) {
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) return;
    const QJsonObject obj = doc.object();
    const QString type = obj.value(QStringLiteral("type")).toString();

    if (type == QStringLiteral("ready")) {
        m_workerReady = true;
        LOG_INFO("OBS YouTube: Warm yt-dlp daemon ready (version={}).",
                 obj.value(QStringLiteral("version")).toString().toUtf8().constData());
        return;
    }

    if (type == QStringLiteral("result")) {
        const uint64_t reqId = static_cast<uint64_t>(obj.value(QStringLiteral("req_id")).toInteger(0));
        const QString baseKey = m_pendingWorkerReqs.take(reqId);
        if (baseKey.isEmpty()) return;

        const auto sessIt = m_sessions.find(baseKey.toStdString());
        if (sessIt == m_sessions.end() || !sessIt->second) return;
        StreamSession& session = *sessIt->second;
        if (session.stage != SessionStage::Resolving) return;

        if (!obj.value(QStringLiteral("ok")).toBool(false)) {
            const QString errorMsg = obj.value(QStringLiteral("error")).toString();
            LOG_WARN("OBS YouTube: Warm worker failed for '{}': {}",
                     baseKey.toUtf8().constData(), errorMsg.toUtf8().constData());
            failSession(baseKey, errorMsg.isEmpty()
                ? QStringLiteral("Không thể phân tích link YouTube.")
                : errorMsg);
            return;
        }

        LOG_INFO("OBS YouTube: Warm worker resolved '{}' in {} ms (total {} ms).",
                 baseKey.toUtf8().constData(),
                 obj.value(QStringLiteral("elapsed_ms")).toInt(0),
                 session.timer.elapsed());
        applyResolvedMetadata(session, obj);
    }
}

bool ObsYouTubeService::ensureStreamServer() {
    if (m_streamServer && m_streamServer->isListening()) return true;
    if (!m_streamServer) {
        m_streamServer = new QTcpServer(this);
        connect(m_streamServer, &QTcpServer::newConnection, this, &ObsYouTubeService::handleNewStreamClient);
    }
    if (!m_streamServer->listen(QHostAddress::LocalHost, 0)) {
        LOG_ERROR("OBS YouTube: Failed to start localhost stream relay: {}",
                  m_streamServer->errorString().toUtf8().constData());
        return false;
    }
    m_streamServerPort = m_streamServer->serverPort();
    LOG_INFO("OBS YouTube: Localhost fast-stream relay listening on 127.0.0.1:{}.", m_streamServerPort);
    return true;
}

void ObsYouTubeService::handleNewStreamClient() {
    if (!m_streamServer) return;
    while (QTcpSocket* socket = m_streamServer->nextPendingConnection()) {
        socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        auto client = std::make_unique<HttpStreamClient>();
        client->socket = socket;
        m_streamClients[socket] = std::move(client);

        connect(socket, &QTcpSocket::readyRead, this, [this, socket] { handleClientReadyRead(socket); });
        connect(socket, &QTcpSocket::bytesWritten, this, [this, socket](qint64) { pumpClient(socket); });
        connect(socket, &QTcpSocket::disconnected, this, [this, socket] { removeStreamClient(socket); });
    }
}

void ObsYouTubeService::handleClientReadyRead(QTcpSocket* socket) {
    const auto it = m_streamClients.find(socket);
    if (it == m_streamClients.end() || !it->second) return;
    HttpStreamClient& client = *it->second;
    if (client.headersSent) {
        socket->readAll();
        return;
    }

    client.requestBuffer.append(socket->readAll());
    if (!client.requestBuffer.contains("\r\n\r\n") && client.requestBuffer.size() < 8192) {
        return;
    }

    const QByteArray firstLine = client.requestBuffer.split('\n').value(0).trimmed();
    static const QRegularExpression reqRe(QStringLiteral("^(?:GET|HEAD)\\s+/stream/([^\\s/?]+)\\.mkv"));
    const auto match = reqRe.match(QString::fromUtf8(firstLine));
    if (!match.hasMatch()) {
        socket->write("HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
        socket->disconnectFromHost();
        return;
    }

    const QString baseKey = match.captured(1);
    const auto sessIt = m_sessions.find(baseKey.toStdString());
    if (sessIt == m_sessions.end() || !sessIt->second || sessIt->second->streamFilePath.isEmpty()) {
        socket->write("HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
        socket->disconnectFromHost();
        return;
    }

    auto reader = std::make_unique<QFile>(sessIt->second->streamFilePath);
    if (!reader->open(QIODevice::ReadOnly)) {
        socket->write("HTTP/1.1 500 Internal Server Error\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
        socket->disconnectFromHost();
        return;
    }

    client.baseKey = baseKey;
    client.reader = std::move(reader);
    client.offset = 0;
    client.headersSent = true;
    const bool isHead = firstLine.startsWith("HEAD ");

    socket->write("HTTP/1.1 200 OK\r\n"
                  "Content-Type: video/x-matroska\r\n"
                  "Cache-Control: no-store\r\n"
                  "Accept-Ranges: none\r\n"
                  "Connection: close\r\n\r\n");
    if (isHead) {
        socket->disconnectFromHost();
        return;
    }
    pumpClient(socket);
}

void ObsYouTubeService::pumpClient(QTcpSocket* socket) {
    const auto it = m_streamClients.find(socket);
    if (it == m_streamClients.end() || !it->second) return;
    HttpStreamClient& client = *it->second;
    if (!client.headersSent || !client.reader || socket->state() != QAbstractSocket::ConnectedState) return;

    const auto sessIt = m_sessions.find(client.baseKey.toStdString());
    if (sessIt == m_sessions.end() || !sessIt->second) {
        socket->disconnectFromHost();
        return;
    }
    const StreamSession& session = *sessIt->second;

    while (socket->bytesToWrite() < kMaxSocketBufferedBytes && client.offset < session.bytesWritten) {
        if (!client.reader->seek(client.offset)) break;
        const qint64 toRead = std::min(kSocketChunkBytes, session.bytesWritten - client.offset);
        const QByteArray chunk = client.reader->read(toRead);
        if (chunk.isEmpty()) break;
        const qint64 written = socket->write(chunk);
        if (written <= 0) break;
        client.offset += written;
    }

    if (session.streamDownloadFinished && client.offset >= session.bytesWritten && socket->bytesToWrite() == 0) {
        client.reader->close();
        socket->disconnectFromHost();
    }
}

void ObsYouTubeService::pumpSessionClients(const QString& baseKey) {
    std::vector<QTcpSocket*> targets;
    targets.reserve(m_streamClients.size());
    for (const auto& [sock, client] : m_streamClients) {
        if (sock && client && client->headersSent && client->baseKey == baseKey) {
            targets.push_back(sock);
        }
    }
    for (QTcpSocket* sock : targets) {
        pumpClient(sock);
    }
}

void ObsYouTubeService::removeStreamClient(QTcpSocket* socket) {
    const auto it = m_streamClients.find(socket);
    if (it == m_streamClients.end()) return;
    const QString baseKey = it->second ? it->second->baseKey : QString();
    if (it->second && it->second->reader) {
        it->second->reader->close();
    }
    m_streamClients.erase(it);
    if (socket) socket->deleteLater();
    if (!baseKey.isEmpty()) {
        releaseSessionIfUnused(baseKey);
    }
}

bool ObsYouTubeService::hasActiveStreamClients(const QString& baseKey) const {
    for (const auto& [_, client] : m_streamClients) {
        if (client && client->baseKey == baseKey) return true;
    }
    return false;
}

bool ObsYouTubeService::tryServeFromDiskCache(uint64_t sourceId, const QString& baseKey, const QString& videoId,
                                              int /*maxHeight*/, const std::filesystem::path& cacheDirectory,
                                              QString* outTitle, qint64* outDurationMs, QString* outPath) {
    const QString cacheDir = QString::fromStdWString(cacheDirectory.wstring());
    const QString finalMp4 = QDir(cacheDir).filePath(baseKey + QStringLiteral(".mp4"));
    const QString finalMkv = QDir(cacheDir).filePath(baseKey + QStringLiteral(".mkv"));

    QString hitPath;
    for (const QString& candidate : {finalMp4, finalMkv}) {
        const QFileInfo info(candidate);
        if (info.exists() && info.isFile() && info.size() > kMinValidMediaBytes) {
            hitPath = info.absoluteFilePath();
            break;
        }
    }
    if (hitPath.isEmpty()) return false;

    QString cachedTitle;
    qint64 cachedDurationMs = 0;
    QFile metaFile(QDir(cacheDir).filePath(baseKey + QStringLiteral(".meta.json")));
    if (metaFile.open(QIODevice::ReadOnly)) {
        const QJsonObject meta = QJsonDocument::fromJson(metaFile.readAll()).object();
        cachedTitle = meta.value(QStringLiteral("title")).toString().trimmed();
        cachedDurationMs = static_cast<qint64>(meta.value(QStringLiteral("durationMs")).toInteger(0));
    }

    if (outTitle) *outTitle = cachedTitle;
    if (outDurationMs) *outDurationMs = cachedDurationMs;
    if (outPath) *outPath = hitPath;

    if (sourceId != 0) {
        const QString thumbFile = QDir(cacheDir).filePath(videoId + QStringLiteral(".jpg"));
        QImage thumb;
        if (QFileInfo::exists(thumbFile) && thumb.load(thumbFile) && !thumb.isNull()) {
            emit thumbnailDownloaded(sourceId, thumb);
        }
        LOG_INFO("OBS YouTube: Instant disk cache hit for source #{} -> '{}'.",
                 sourceId, hitPath.toUtf8().constData());
        emit vodReady(sourceId, cachedTitle, hitPath, cachedDurationMs);
    }
    return true;
}

void ObsYouTubeService::saveDiskCacheMetadata(const QString& cacheDir, const QString& baseKey,
                                              const QString& title, qint64 durationMs) const {
    QSaveFile metaFile(QDir(cacheDir).filePath(baseKey + QStringLiteral(".meta.json")));
    if (!metaFile.open(QIODevice::WriteOnly)) return;
    QJsonObject obj;
    obj.insert(QStringLiteral("title"), title);
    obj.insert(QStringLiteral("durationMs"), static_cast<qint64>(durationMs));
    metaFile.write(QJsonDocument(obj).toJson(QJsonDocument::Compact));
    metaFile.commit();
}

void ObsYouTubeService::prewarmUrl(const QString& url, int maxHeight,
                                   const std::filesystem::path& cacheDirectory) {
    if (!isValidYouTubeUrl(url)) return;
    const QString normalized = normalizeYouTubeUrl(url);
    const QString videoId = sanitizeFileToken(extractVideoId(normalized));
    const int effHeight = maxHeight > 0 ? maxHeight : 1080;
    const QString baseKey = QStringLiteral("%1_%2p").arg(videoId).arg(effHeight);

    if (m_activePrewarmKey == baseKey) return;
    cancelPrewarm();

    QString cachedTitle;
    qint64 cachedDuration = 0;
    QString cachedPath;
    if (tryServeFromDiskCache(0, baseKey, videoId, effHeight, cacheDirectory,
                              &cachedTitle, &cachedDuration, &cachedPath)) {
        emit prewarmMetadataReady(normalized, cachedTitle, cachedDuration, false, true);
        emit prewarmStreamReady(normalized);
        return;
    }

    StreamSession* session = getOrCreateSession(normalized, effHeight, cacheDirectory);
    if (!session) return;
    session->prewarmed = true;
    m_activePrewarmKey = baseKey;

    if (session->stage != SessionStage::Resolving && !session->title.isEmpty()) {
        emit prewarmMetadataReady(normalized, session->title, session->durationMs, session->isLive, false);
        if (session->fastStreamEmitted || session->isLive) {
            emit prewarmStreamReady(normalized);
        }
    }
}

void ObsYouTubeService::cancelPrewarm() {
    if (m_activePrewarmKey.isEmpty()) return;
    const QString key = std::exchange(m_activePrewarmKey, QString{});
    const auto it = m_sessions.find(key.toStdString());
    if (it != m_sessions.end() && it->second) {
        it->second->prewarmed = false;
        releaseSessionIfUnused(key);
    }
}

void ObsYouTubeService::prepareSource(uint64_t sourceId, const QString& url, int maxHeight,
                                      const std::filesystem::path& cacheDirectory) {
    cancel(sourceId);

    if (!isValidYouTubeUrl(url)) {
        emit failed(sourceId, QStringLiteral("URL YouTube không hợp lệ."));
        return;
    }
    if (findYtDlpExecutable().isEmpty() && findPythonWorkerExecutable().isEmpty()) {
        emit failed(sourceId, QStringLiteral("Không tìm thấy bộ giải mã YouTube trong thư mục tools/."));
        return;
    }

    cleanupStaleTempFiles(cacheDirectory);

    const QString normalized = normalizeYouTubeUrl(url);
    const QString videoId = sanitizeFileToken(extractVideoId(normalized));
    const int effHeight = maxHeight > 0 ? maxHeight : 1080;
    const QString baseKey = QStringLiteral("%1_%2p").arg(videoId).arg(effHeight);

    // 1. Instant 0ms Disk Cache check BEFORE touching network or spawning any process!
    if (tryServeFromDiskCache(sourceId, baseKey, videoId, effHeight, cacheDirectory)) {
        if (m_activePrewarmKey == baseKey) m_activePrewarmKey.clear();
        return;
    }

    // 2. Attach to existing Prewarmed session or start a fresh Warm-Worker + Burst Stream session!
    StreamSession* session = getOrCreateSession(normalized, effHeight, cacheDirectory);
    if (!session) {
        emit failed(sourceId, QStringLiteral("Không thể khởi tạo phiên phát YouTube."));
        return;
    }

    session->subscribers.insert(sourceId);
    m_sourceToSessionKey[sourceId] = baseKey;
    if (m_activePrewarmKey == baseKey) {
        session->prewarmed = false;
        m_activePrewarmKey.clear();
    }

    if (!session->thumbnailImage.isNull()) {
        emit thumbnailDownloaded(sourceId, session->thumbnailImage);
    }

    if (session->isLive && !session->liveUrl.isEmpty()) {
        const QString title = session->title;
        const QString liveUrl = session->liveUrl;
        session->subscribers.remove(sourceId);
        m_sourceToSessionKey.erase(sourceId);
        releaseSessionIfUnused(baseKey);
        emit liveReady(sourceId, title, liveUrl);
        return;
    }

    if (session->stage == SessionStage::Completed && !session->finalCachePath.isEmpty() &&
        QFileInfo::exists(session->finalCachePath)) {
        const QString title = session->title;
        const QString path = session->finalCachePath;
        const qint64 dur = session->durationMs;
        session->subscribers.remove(sourceId);
        m_sourceToSessionKey.erase(sourceId);
        releaseSessionIfUnused(baseKey);
        emit vodReady(sourceId, title, path, dur);
        return;
    }

    if (session->fastStreamEmitted && !session->localHttpUrl.isEmpty()) {
        LOG_INFO("OBS YouTube: Instant prewarmed stream hit for source #{} -> '{}'.",
                 sourceId, session->localHttpUrl.toUtf8().constData());
        emit fastStreamReady(sourceId, session->title, session->localHttpUrl, session->durationMs);
        return;
    }

    emit progressChanged(sourceId, 0, session->stage == SessionStage::Resolving
        ? QStringLiteral("Đang kết nối nhanh...")
        : QStringLiteral("Đang nạp khung hình đầu..."));
}

ObsYouTubeService::StreamSession* ObsYouTubeService::getOrCreateSession(
    const QString& normalizedUrl, int maxHeight, const std::filesystem::path& cacheDirectory) {
    const QString videoId = sanitizeFileToken(extractVideoId(normalizedUrl));
    const int effHeight = maxHeight > 0 ? maxHeight : 1080;
    const QString baseKey = QStringLiteral("%1_%2p").arg(videoId).arg(effHeight);
    const std::string mapKey = baseKey.toStdString();

    const auto existing = m_sessions.find(mapKey);
    if (existing != m_sessions.end() && existing->second &&
        existing->second->stage != SessionStage::Failed) {
        return existing->second.get();
    }

    auto session = std::make_unique<StreamSession>();
    session->baseKey = baseKey;
    session->normalizedUrl = normalizedUrl;
    session->videoId = videoId;
    session->maxHeight = effHeight;
    session->cacheDirectory = cacheDirectory;
    session->timer.start();

    StreamSession* rawPtr = session.get();
    m_sessions[mapKey] = std::move(session);
    startSessionResolve(*rawPtr);
    return rawPtr;
}

void ObsYouTubeService::startSessionResolve(StreamSession& session) {
    session.stage = SessionStage::Resolving;
    ensureWarmWorker();

    if (m_workerProcess && m_workerProcess->state() != QProcess::NotRunning) {
        const uint64_t reqId = m_nextWorkerReqId++;
        session.workerReqId = reqId;
        m_pendingWorkerReqs.insert(reqId, session.baseKey);

        QJsonObject cmd;
        cmd.insert(QStringLiteral("cmd"), QStringLiteral("resolve"));
        cmd.insert(QStringLiteral("req_id"), static_cast<qint64>(reqId));
        cmd.insert(QStringLiteral("url"), session.normalizedUrl);
        cmd.insert(QStringLiteral("max_height"), session.maxHeight);
        const QByteArray payload = QJsonDocument(cmd).toJson(QJsonDocument::Compact) + '\n';
        m_workerProcess->write(payload);
        LOG_INFO("OBS YouTube: Sent warm-worker resolve req #{} for '{}' ({}p).",
                 reqId, session.normalizedUrl.toUtf8().constData(), session.maxHeight);
        return;
    }

    startCliSinglePassResolve(session);
}

void ObsYouTubeService::startCliSinglePassResolve(StreamSession& session) {
    const QString ytDlp = findYtDlpExecutable();
    if (ytDlp.isEmpty()) {
        failSession(session.baseKey, QStringLiteral("Không tìm thấy yt-dlp.exe."));
        return;
    }

    session.stage = SessionStage::Resolving;
    session.stdoutBuffer.clear();
    session.stderrBuffer.clear();

    QStringList args;
    appendCommonYtDlpArgs(args);
    const std::filesystem::path ytCache = session.cacheDirectory / "yt-dlp-cache";
    std::error_code ec;
    std::filesystem::create_directories(ytCache, ec);
    args << QStringLiteral("--cache-dir") << QString::fromStdWString(ytCache.wstring())
         << QStringLiteral("--dump-single-json")
         << session.normalizedUrl;

    auto* proc = new QProcess(this);
    configureBackgroundProcess(proc);
    session.process = proc;
    const QString baseKey = session.baseKey;
    connect(proc, &QProcess::readyReadStandardOutput, this, [this, baseKey] { handleSessionProcessOutput(baseKey); });
    connect(proc, &QProcess::readyReadStandardError, this, [this, baseKey] {
        const auto it = m_sessions.find(baseKey.toStdString());
        if (it != m_sessions.end() && it->second && it->second->process) {
            it->second->stderrBuffer.append(it->second->process->readAllStandardError());
        }
    });
    connect(proc, &QProcess::finished, this,
            [this, baseKey](int exitCode, QProcess::ExitStatus) { handleSessionProcessFinished(baseKey, exitCode); });

    LOG_INFO("OBS YouTube: Running CLI single-pass resolve for '{}'.", baseKey.toUtf8().constData());
    proc->start(ytDlp, args);
}

void ObsYouTubeService::applyResolvedMetadata(StreamSession& session, const QJsonObject& obj) {
    session.title = obj.value(QStringLiteral("title")).toString().trimmed();
    if (obj.contains(QStringLiteral("duration_ms"))) {
        session.durationMs = static_cast<qint64>(obj.value(QStringLiteral("duration_ms")).toInteger(0));
    } else {
        session.durationMs = static_cast<qint64>(
            std::max(0.0, obj.value(QStringLiteral("duration")).toDouble(0.0)) * 1000.0);
    }
    session.isLive = obj.value(QStringLiteral("is_live")).toBool(false);
    session.thumbnailUrl = obj.value(QStringLiteral("thumbnail")).toString();

    if (!session.thumbnailUrl.isEmpty()) {
        fetchThumbnailForSession(session.baseKey, session.thumbnailUrl);
    }

    if (session.isLive) {
        session.liveUrl = obj.value(QStringLiteral("live_url")).toString().trimmed();
        if (session.liveUrl.isEmpty()) {
            session.liveUrl = obj.value(QStringLiteral("url")).toString().trimmed();
        }
        if (session.liveUrl.isEmpty()) {
            session.liveUrl = obj.value(QStringLiteral("manifest_url")).toString().trimmed();
        }
        if (session.liveUrl.isEmpty()) {
            failSession(session.baseKey, QStringLiteral("Không tìm thấy luồng HLS cho YouTube Live."));
            return;
        }
        if (session.prewarmed) {
            emit prewarmMetadataReady(session.normalizedUrl, session.title, 0, true, false);
            emit prewarmStreamReady(session.normalizedUrl);
        }
        const QString baseKey = session.baseKey;
        const QString title = session.title;
        const QString liveUrl = session.liveUrl;
        const QList<uint64_t> subs = session.subscribers.values();
        session.subscribers.clear();
        for (uint64_t subId : subs) {
            m_sourceToSessionKey.erase(subId);
            emit liveReady(subId, title, liveUrl);
        }
        session.stage = SessionStage::Completed;
        releaseSessionIfUnused(baseKey);
        return;
    }

    session.videoUrl = obj.value(QStringLiteral("video_url")).toString().trimmed();
    session.videoUserAgent = extractUserAgent(obj.value(QStringLiteral("video_headers")).toObject());
    session.videoCodec = obj.value(QStringLiteral("video_codec")).toString();
    session.audioUrl = obj.value(QStringLiteral("audio_url")).toString().trimmed();
    session.audioUserAgent = extractUserAgent(obj.value(QStringLiteral("audio_headers")).toObject());
    session.audioCodec = obj.value(QStringLiteral("audio_codec")).toString();
    session.muxedUrl = obj.value(QStringLiteral("muxed_url")).toString().trimmed();
    session.muxedUserAgent = extractUserAgent(obj.value(QStringLiteral("muxed_headers")).toObject());

    // CLI fallback JSON (`--dump-single-json`) stores formats in `requested_formats` or `formats`.
    if (session.videoUrl.isEmpty() && session.muxedUrl.isEmpty()) {
        const QJsonArray reqFormats = obj.value(QStringLiteral("requested_formats")).toArray();
        if (reqFormats.size() >= 2) {
            const QJsonObject vObj = reqFormats.at(0).toObject();
            const QJsonObject aObj = reqFormats.at(1).toObject();
            session.videoUrl = vObj.value(QStringLiteral("url")).toString();
            session.videoUserAgent = extractUserAgent(vObj.value(QStringLiteral("http_headers")).toObject());
            session.videoCodec = vObj.value(QStringLiteral("vcodec")).toString();
            session.audioUrl = aObj.value(QStringLiteral("url")).toString();
            session.audioUserAgent = extractUserAgent(aObj.value(QStringLiteral("http_headers")).toObject());
            session.audioCodec = aObj.value(QStringLiteral("acodec")).toString();
        } else if (obj.contains(QStringLiteral("url"))) {
            session.muxedUrl = obj.value(QStringLiteral("url")).toString();
            session.muxedUserAgent = extractUserAgent(obj.value(QStringLiteral("http_headers")).toObject());
        }
    }

    if (session.prewarmed) {
        emit prewarmMetadataReady(session.normalizedUrl, session.title, session.durationMs, false, false);
    }

    for (uint64_t subId : session.subscribers) {
        emit progressChanged(subId, 10, QStringLiteral("Đang mở luồng phát..."));
    }

    startFfmpegFastStream(session);
}

void ObsYouTubeService::startFfmpegFastStream(StreamSession& session) {
    const QString ffmpegExe = findFfmpegExecutable();
    const bool hasStreamUrls = (!session.videoUrl.isEmpty() && !session.audioUrl.isEmpty()) ||
        !session.muxedUrl.isEmpty();

    if (ffmpegExe.isEmpty() || !hasStreamUrls || !ensureStreamServer()) {
        startFallbackYtDlpVodDownload(session);
        return;
    }

    const QString cacheDir = QString::fromStdWString(session.cacheDirectory.wstring());
    QDir().mkpath(cacheDir);
    session.streamFilePath = QDir(cacheDir).filePath(session.baseKey + QStringLiteral(".stream.mkv"));
    QFile::remove(session.streamFilePath);

    auto writer = std::make_unique<QFile>(session.streamFilePath);
    if (!writer->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        startFallbackYtDlpVodDownload(session);
        return;
    }

    session.streamWriter = std::move(writer);
    session.bytesWritten = 0;
    session.fastStreamEmitted = false;
    session.streamDownloadFinished = false;
    session.localHttpUrl = QStringLiteral("http://127.0.0.1:%1/stream/%2.mkv")
        .arg(m_streamServerPort)
        .arg(session.baseKey);
    session.stage = SessionStage::StreamingVod;
    session.stdoutBuffer.clear();
    session.stderrBuffer.clear();

    QStringList args{
        QStringLiteral("-nostdin"),
        QStringLiteral("-hide_banner"),
        QStringLiteral("-loglevel"), QStringLiteral("error"),
    };

    if (!session.videoUrl.isEmpty() && !session.audioUrl.isEmpty()) {
        const bool localVideo = session.videoUrl.startsWith(QStringLiteral("http://127.0.0.1:"));
        const bool localAudio = session.audioUrl.startsWith(QStringLiteral("http://127.0.0.1:"));
        if (!localVideo) {
            args << QStringLiteral("-reconnect") << QStringLiteral("1")
                 << QStringLiteral("-reconnect_streamed") << QStringLiteral("1")
                 << QStringLiteral("-reconnect_delay_max") << QStringLiteral("3")
                 << QStringLiteral("-user_agent") << session.videoUserAgent
                 << QStringLiteral("-headers") << QStringLiteral("Referer: https://www.youtube.com/\r\n");
        }
        args << QStringLiteral("-fflags") << QStringLiteral("+genpts+discardcorrupt+nobuffer")
             << QStringLiteral("-probesize") << QStringLiteral("262144")
             << QStringLiteral("-analyzeduration") << QStringLiteral("200000")
             << QStringLiteral("-i") << session.videoUrl;

        if (!localAudio) {
            args << QStringLiteral("-reconnect") << QStringLiteral("1")
                 << QStringLiteral("-reconnect_streamed") << QStringLiteral("1")
                 << QStringLiteral("-reconnect_delay_max") << QStringLiteral("3")
                 << QStringLiteral("-user_agent") << session.audioUserAgent
                 << QStringLiteral("-headers") << QStringLiteral("Referer: https://www.youtube.com/\r\n");
        }
        args << QStringLiteral("-probesize") << QStringLiteral("131072")
             << QStringLiteral("-analyzeduration") << QStringLiteral("200000")
             << QStringLiteral("-i") << session.audioUrl
             << QStringLiteral("-map") << QStringLiteral("0:v:0")
             << QStringLiteral("-map") << QStringLiteral("1:a:0");
    } else {
        const bool localMux = session.muxedUrl.startsWith(QStringLiteral("http://127.0.0.1:"));
        if (!localMux) {
            args << QStringLiteral("-reconnect") << QStringLiteral("1")
                 << QStringLiteral("-reconnect_streamed") << QStringLiteral("1")
                 << QStringLiteral("-reconnect_delay_max") << QStringLiteral("3")
                 << QStringLiteral("-user_agent") << session.muxedUserAgent
                 << QStringLiteral("-headers") << QStringLiteral("Referer: https://www.youtube.com/\r\n");
        }
        args << QStringLiteral("-fflags") << QStringLiteral("+genpts+discardcorrupt+nobuffer")
             << QStringLiteral("-probesize") << QStringLiteral("262144")
             << QStringLiteral("-analyzeduration") << QStringLiteral("200000")
             << QStringLiteral("-i") << session.muxedUrl
             << QStringLiteral("-map") << QStringLiteral("0:v:0")
             << QStringLiteral("-map") << QStringLiteral("0:a:0?");
    }

    args << QStringLiteral("-c") << QStringLiteral("copy")
         << QStringLiteral("-muxdelay") << QStringLiteral("0")
         << QStringLiteral("-muxpreload") << QStringLiteral("0")
         << QStringLiteral("-flush_packets") << QStringLiteral("1")
         << QStringLiteral("-f") << QStringLiteral("matroska")
         << QStringLiteral("-live") << QStringLiteral("1")
         << QStringLiteral("pipe:1");

    auto* proc = new QProcess(this);
    configureBackgroundProcess(proc);
    session.process = proc;
    const QString baseKey = session.baseKey;

    connect(proc, &QProcess::readyReadStandardOutput, this, [this, baseKey] { handleSessionProcessOutput(baseKey); });
    connect(proc, &QProcess::readyReadStandardError, this, [this, baseKey] {
        const auto it = m_sessions.find(baseKey.toStdString());
        if (it != m_sessions.end() && it->second && it->second->process) {
            it->second->stderrBuffer.append(it->second->process->readAllStandardError());
        }
    });
    connect(proc, &QProcess::finished, this,
            [this, baseKey](int exitCode, QProcess::ExitStatus) { handleSessionProcessFinished(baseKey, exitCode); });

    LOG_INFO("OBS YouTube: Starting zero-GOP fast stream mux for '{}' -> '{}'.",
             baseKey.toUtf8().constData(), session.localHttpUrl.toUtf8().constData());
    proc->start(ffmpegExe, args);
}

void ObsYouTubeService::startFallbackYtDlpVodDownload(StreamSession& session) {
    const QString cacheDir = QString::fromStdWString(session.cacheDirectory.wstring());
    QDir().mkpath(cacheDir);
    session.stage = SessionStage::FallbackYtDlpDownload;
    session.finalCachePath = QDir(cacheDir).filePath(session.baseKey + QStringLiteral(".mp4"));
    session.tempRemuxPath = QDir(cacheDir).filePath(session.baseKey + QStringLiteral(".part.mp4"));
    QFile::remove(session.tempRemuxPath);
    session.stdoutBuffer.clear();
    session.stderrBuffer.clear();

    const bool hasFfmpeg = !findFfmpegExecutable().isEmpty();
    const QString formatSpec = hasFfmpeg
        ? QStringLiteral("bv*[vcodec^=avc1][height<=%1]+ba[acodec^=mp4a]/bv*[height<=%1]+ba/b[ext=mp4][height<=%1]/b")
              .arg(session.maxHeight)
        : QStringLiteral("b[ext=mp4][height<=%1]/b[ext=mp4]/b").arg(session.maxHeight);

    const QString pyExe = findPythonWorkerExecutable();
    const QString ytDlpExe = findYtDlpExecutable();
    if (pyExe.isEmpty() && ytDlpExe.isEmpty()) {
        failSession(session.baseKey, QStringLiteral("Không tìm thấy công cụ tải YouTube."));
        return;
    }

    QStringList args;
    if (!pyExe.isEmpty()) {
        args << QStringLiteral("-m") << QStringLiteral("yt_dlp");
    }
    appendCommonYtDlpArgs(args);
    const std::filesystem::path ytCache = session.cacheDirectory / "yt-dlp-cache";
    args << QStringLiteral("--cache-dir") << QString::fromStdWString(ytCache.wstring())
         << QStringLiteral("--newline")
         << QStringLiteral("--progress")
         << QStringLiteral("-f") << formatSpec;
    if (hasFfmpeg) {
        args << QStringLiteral("--merge-output-format") << QStringLiteral("mp4");
    }
    args << QStringLiteral("-o") << session.tempRemuxPath
         << session.normalizedUrl;

    auto* proc = new QProcess(this);
    configureBackgroundProcess(proc);
    session.process = proc;
    const QString baseKey = session.baseKey;
    connect(proc, &QProcess::readyReadStandardOutput, this, [this, baseKey] { handleSessionProcessOutput(baseKey); });
    connect(proc, &QProcess::readyReadStandardError, this, [this, baseKey] {
        const auto it = m_sessions.find(baseKey.toStdString());
        if (it != m_sessions.end() && it->second && it->second->process) {
            it->second->stderrBuffer.append(it->second->process->readAllStandardError());
        }
    });
    connect(proc, &QProcess::finished, this,
            [this, baseKey](int exitCode, QProcess::ExitStatus) { handleSessionProcessFinished(baseKey, exitCode); });

    LOG_INFO("OBS YouTube: Running yt-dlp fallback download for '{}'.", baseKey.toUtf8().constData());
    proc->start(!pyExe.isEmpty() ? pyExe : ytDlpExe, args);
}

void ObsYouTubeService::startRemuxStreamToCache(StreamSession& session) {
    const QString ffmpegExe = findFfmpegExecutable();
    const QString cacheDir = QString::fromStdWString(session.cacheDirectory.wstring());
    const bool mp4Compatible =
        (session.videoCodec.isEmpty() || session.videoCodec.startsWith(QStringLiteral("avc1")) ||
         session.videoCodec.startsWith(QStringLiteral("hev1")) || session.videoCodec.startsWith(QStringLiteral("hvc1"))) &&
        (session.audioCodec.isEmpty() || session.audioCodec.startsWith(QStringLiteral("mp4a")) ||
         session.audioCodec.startsWith(QStringLiteral("mp3")));

    const QString ext = mp4Compatible ? QStringLiteral(".mp4") : QStringLiteral(".mkv");
    session.finalCachePath = QDir(cacheDir).filePath(session.baseKey + ext);
    session.tempRemuxPath = QDir(cacheDir).filePath(session.baseKey + QStringLiteral(".remux") + ext);
    QFile::remove(session.tempRemuxPath);
    session.stage = SessionStage::RemuxingCache;
    session.stdoutBuffer.clear();
    session.stderrBuffer.clear();

    QStringList args{
        QStringLiteral("-y"),
        QStringLiteral("-nostdin"),
        QStringLiteral("-hide_banner"),
        QStringLiteral("-loglevel"), QStringLiteral("error"),
        QStringLiteral("-i"), session.streamFilePath,
        QStringLiteral("-c"), QStringLiteral("copy"),
    };
    if (mp4Compatible) {
        args << QStringLiteral("-movflags") << QStringLiteral("+faststart");
    }
    args << session.tempRemuxPath;

    auto* proc = new QProcess(this);
    configureBackgroundProcess(proc);
    session.process = proc;
    const QString baseKey = session.baseKey;
    connect(proc, &QProcess::finished, this,
            [this, baseKey](int exitCode, QProcess::ExitStatus) { handleSessionProcessFinished(baseKey, exitCode); });

    proc->start(ffmpegExe, args);
}

void ObsYouTubeService::handleSessionProcessOutput(const QString& baseKey) {
    const auto it = m_sessions.find(baseKey.toStdString());
    if (it == m_sessions.end() || !it->second || !it->second->process) return;
    StreamSession& session = *it->second;

    const QByteArray chunk = session.process->readAllStandardOutput();
    if (chunk.isEmpty()) return;

    if (session.stage == SessionStage::StreamingVod) {
        if (session.streamWriter && session.streamWriter->isOpen()) {
            const qint64 written = session.streamWriter->write(chunk);
            if (written > 0) {
                session.streamWriter->flush();
                session.bytesWritten += written;
            }
        }
        pumpSessionClients(baseKey);

        if (!session.fastStreamEmitted && session.bytesWritten >= kFastStreamReadyBytes) {
            session.fastStreamEmitted = true;
            LOG_INFO("OBS YouTube: Fast stream READY for '{}' after {} ms ({} bytes buffered) -> '{}'.",
                     baseKey.toUtf8().constData(), session.timer.elapsed(),
                     session.bytesWritten, session.localHttpUrl.toUtf8().constData());
            if (session.prewarmed) {
                emit prewarmStreamReady(session.normalizedUrl);
            }
            const QList<uint64_t> subs = session.subscribers.values();
            for (uint64_t subId : subs) {
                emit fastStreamReady(subId, session.title, session.localHttpUrl, session.durationMs);
            }
        }
        return;
    }

    session.stdoutBuffer.append(chunk);
    if (session.stage == SessionStage::FallbackYtDlpDownload) {
        static const QRegularExpression progressRe(QStringLiteral("\\[download\\]\\s+(\\d+(?:\\.\\d+)?)%"));
        const QString text = QString::fromUtf8(chunk);
        auto matchIt = progressRe.globalMatch(text);
        int latestPercent = session.lastPercent;
        while (matchIt.hasNext()) {
            const auto match = matchIt.next();
            latestPercent = std::clamp(static_cast<int>(match.captured(1).toDouble()), 0, 99);
        }
        if (latestPercent >= 0 && latestPercent != session.lastPercent) {
            session.lastPercent = latestPercent;
            for (uint64_t subId : session.subscribers) {
                emit progressChanged(subId, latestPercent, QStringLiteral("Đang tải %1%").arg(latestPercent));
            }
        }
    }
}

void ObsYouTubeService::handleSessionProcessFinished(const QString& baseKey, int exitCode) {
    const auto it = m_sessions.find(baseKey.toStdString());
    if (it == m_sessions.end() || !it->second) return;
    StreamSession& session = *it->second;

    if (session.process) {
        if (session.stage == SessionStage::StreamingVod) {
            handleSessionProcessOutput(baseKey);
        } else {
            session.stdoutBuffer.append(session.process->readAllStandardOutput());
        }
        session.stderrBuffer.append(session.process->readAllStandardError());
        session.process->disconnect(this);
        session.process->deleteLater();
        session.process = nullptr;
    }

    if (session.stage == SessionStage::Resolving) {
        if (exitCode != 0) {
            const QString err = parseYtDlpError(session.stderrBuffer);
            failSession(baseKey, err.isEmpty() ? QStringLiteral("Không thể phân tích link YouTube.") : err);
            return;
        }
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson(session.stdoutBuffer.trimmed(), &parseError);
        if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
            failSession(baseKey, QStringLiteral("Không đọc được thông tin video YouTube."));
            return;
        }
        applyResolvedMetadata(session, doc.object());
        return;
    }

    if (session.stage == SessionStage::StreamingVod) {
        if (session.streamWriter) {
            session.streamWriter->flush();
            session.streamWriter->close();
        }
        session.streamDownloadFinished = true;
        pumpSessionClients(baseKey);

        if ((exitCode != 0 || session.bytesWritten < kMinValidMediaBytes) && !session.fastStreamEmitted) {
            LOG_WARN("OBS YouTube: Direct FFmpeg stream failed for '{}' (exit={}, bytes={}, err='{}'); falling back to yt-dlp.",
                     baseKey.toUtf8().constData(), exitCode, session.bytesWritten,
                     QString::fromUtf8(session.stderrBuffer).trimmed().toUtf8().constData());
            QFile::remove(session.streamFilePath);
            session.streamFilePath.clear();
            startFallbackYtDlpVodDownload(session);
            return;
        }

        if (!session.fastStreamEmitted && session.bytesWritten >= kMinValidMediaBytes) {
            session.fastStreamEmitted = true;
            if (session.prewarmed) {
                emit prewarmStreamReady(session.normalizedUrl);
            }
            const QList<uint64_t> subs = session.subscribers.values();
            for (uint64_t subId : subs) {
                emit fastStreamReady(subId, session.title, session.localHttpUrl, session.durationMs);
            }
        }

        if (exitCode == 0 && session.bytesWritten >= kMinValidMediaBytes) {
            startRemuxStreamToCache(session);
        } else {
            LOG_WARN("OBS YouTube: Stream ended early for '{}' (exit={}, bytes={}); keeping streamed playback without permanent MP4 cache.",
                     baseKey.toUtf8().constData(), exitCode, session.bytesWritten);
            session.stage = SessionStage::Completed;
            const QList<uint64_t> subs = session.subscribers.values();
            session.subscribers.clear();
            for (uint64_t subId : subs) m_sourceToSessionKey.erase(subId);
            releaseSessionIfUnused(baseKey);
        }
        return;
    }

    if (session.stage == SessionStage::RemuxingCache) {
        const QString cacheDir = QString::fromStdWString(session.cacheDirectory.wstring());
        QString readyPath;
        if (exitCode == 0 && QFileInfo(session.tempRemuxPath).size() > kMinValidMediaBytes) {
            QFile::remove(session.finalCachePath);
            if (QFile::rename(session.tempRemuxPath, session.finalCachePath)) {
                readyPath = session.finalCachePath;
            }
        } else {
            QFile::remove(session.tempRemuxPath);
            // Fallback: copy raw Matroska stream as cached .mkv so nothing is wasted
            const QString fallbackMkv = QDir(cacheDir).filePath(session.baseKey + QStringLiteral(".mkv"));
            QFile::remove(fallbackMkv);
            if (QFile::copy(session.streamFilePath, fallbackMkv)) {
                readyPath = fallbackMkv;
            }
        }

        session.stage = SessionStage::Completed;
        if (!readyPath.isEmpty()) {
            session.finalCachePath = readyPath;
            saveDiskCacheMetadata(cacheDir, session.baseKey, session.title, session.durationMs);
            LOG_INFO("OBS YouTube: Permanent cache ready for '{}' -> '{}' (elapsed {} ms).",
                     baseKey.toUtf8().constData(), readyPath.toUtf8().constData(), session.timer.elapsed());
            const QString title = session.title;
            const qint64 dur = session.durationMs;
            const QList<uint64_t> subs = session.subscribers.values();
            session.subscribers.clear();
            for (uint64_t subId : subs) {
                m_sourceToSessionKey.erase(subId);
                emit vodReady(subId, title, readyPath, dur);
            }
        }
        QTimer::singleShot(3000, this, [this, baseKey] { releaseSessionIfUnused(baseKey); });
        return;
    }

    if (session.stage == SessionStage::FallbackYtDlpDownload) {
        if (exitCode != 0) {
            const QString err = parseYtDlpError(session.stderrBuffer);
            failSession(baseKey, err.isEmpty() ? QStringLiteral("Không thể tải video YouTube.") : err);
            return;
        }
        QString actualTemp = session.tempRemuxPath;
        QString actualFinal = session.finalCachePath;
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
            failSession(baseKey, QStringLiteral("Tệp video YouTube sau khi tải không tồn tại."));
            return;
        }
        QFile::remove(actualFinal);
        if (!QFile::rename(actualTemp, actualFinal)) {
            failSession(baseKey, QStringLiteral("Không thể lưu tệp video YouTube vào thư mục cache."));
            return;
        }
        const QString cacheDir = QString::fromStdWString(session.cacheDirectory.wstring());
        saveDiskCacheMetadata(cacheDir, session.baseKey, session.title, session.durationMs);
        session.finalCachePath = actualFinal;
        session.stage = SessionStage::Completed;
        const QString title = session.title;
        const qint64 dur = session.durationMs;
        const QList<uint64_t> subs = session.subscribers.values();
        session.subscribers.clear();
        for (uint64_t subId : subs) {
            m_sourceToSessionKey.erase(subId);
            emit vodReady(subId, title, actualFinal, dur);
        }
        releaseSessionIfUnused(baseKey);
    }
}

void ObsYouTubeService::fetchThumbnailForSession(const QString& baseKey, const QString& thumbnailUrl) {
    if (!m_network || thumbnailUrl.isEmpty()) return;
    const QUrl url(thumbnailUrl);
    if (!url.isValid()) return;
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    QNetworkReply* reply = m_network->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, baseKey, reply] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) return;
        QImage image;
        if (!image.loadFromData(reply->readAll()) || image.isNull()) return;

        const auto it = m_sessions.find(baseKey.toStdString());
        if (it == m_sessions.end() || !it->second) return;
        StreamSession& session = *it->second;
        session.thumbnailImage = image;
        const QString cacheDir = QString::fromStdWString(session.cacheDirectory.wstring());
        QDir().mkpath(cacheDir);
        image.save(QDir(cacheDir).filePath(session.videoId + QStringLiteral(".jpg")), "JPG", 88);
        for (uint64_t subId : session.subscribers) {
            emit thumbnailDownloaded(subId, image);
        }
    });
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

void ObsYouTubeService::cancel(uint64_t sourceId) {
    const auto keyIt = m_sourceToSessionKey.find(sourceId);
    if (keyIt == m_sourceToSessionKey.end()) return;
    const QString baseKey = keyIt->second;
    m_sourceToSessionKey.erase(keyIt);

    const auto sessIt = m_sessions.find(baseKey.toStdString());
    if (sessIt != m_sessions.end() && sessIt->second) {
        sessIt->second->subscribers.remove(sourceId);
        releaseSessionIfUnused(baseKey);
    }
}

void ObsYouTubeService::cancelAll() {
    std::vector<uint64_t> ids;
    ids.reserve(m_sourceToSessionKey.size());
    for (const auto& [id, _] : m_sourceToSessionKey) ids.push_back(id);
    for (uint64_t id : ids) cancel(id);
}

bool ObsYouTubeService::isBusy(uint64_t sourceId) const {
    const auto keyIt = m_sourceToSessionKey.find(sourceId);
    if (keyIt == m_sourceToSessionKey.end()) return false;
    const auto sessIt = m_sessions.find(keyIt->second.toStdString());
    if (sessIt == m_sessions.end() || !sessIt->second) return false;
    return !sessIt->second->fastStreamEmitted && sessIt->second->stage != SessionStage::Completed;
}

void ObsYouTubeService::failSession(const QString& baseKey, const QString& errorMessage) {
    const auto it = m_sessions.find(baseKey.toStdString());
    if (it == m_sessions.end() || !it->second) return;
    StreamSession& session = *it->second;
    session.stage = SessionStage::Failed;
    session.prewarmed = false;
    if (m_activePrewarmKey == baseKey) m_activePrewarmKey.clear();

    const QList<uint64_t> subs = session.subscribers.values();
    session.subscribers.clear();
    for (uint64_t subId : subs) {
        m_sourceToSessionKey.erase(subId);
        emit failed(subId, errorMessage);
    }
    releaseSessionIfUnused(baseKey);
}

void ObsYouTubeService::releaseSessionIfUnused(const QString& baseKey) {
    const auto it = m_sessions.find(baseKey.toStdString());
    if (it == m_sessions.end() || !it->second) return;
    StreamSession& session = *it->second;

    if (!session.subscribers.isEmpty() || session.prewarmed || hasActiveStreamClients(baseKey)) {
        return;
    }

    // If a background cache remux is nearly done, let it finish only if download already completed;
    // otherwise tear down cleanly.
    if (session.workerReqId != 0) {
        m_pendingWorkerReqs.remove(session.workerReqId);
        session.workerReqId = 0;
    }
    if (session.process) {
        session.process->disconnect(this);
        session.process->kill();
        session.process->waitForFinished(300);
        session.process->deleteLater();
        session.process = nullptr;
    }
    if (session.streamWriter) {
        session.streamWriter->close();
        session.streamWriter.reset();
    }
    if (!session.streamFilePath.isEmpty()) {
        QFile::remove(session.streamFilePath);
    }
    if (!session.tempRemuxPath.isEmpty()) {
        QFile::remove(session.tempRemuxPath);
    }
    m_sessions.erase(it);
}

void ObsYouTubeService::cleanupStaleTempFiles(const std::filesystem::path& cacheDirectory) const {
    const QDir dir(QString::fromStdWString(cacheDirectory.wstring()));
    if (!dir.exists()) return;
    const QStringList tempFilters{
        QStringLiteral("*.stream.mkv"),
        QStringLiteral("*.remux.mp4"),
        QStringLiteral("*.remux.mkv"),
        QStringLiteral("*.part.mp4"),
    };
    for (const QFileInfo& info : dir.entryInfoList(tempFilters, QDir::Files)) {
        const QString baseKey = info.fileName().section(QLatin1Char('.'), 0, 0);
        if (m_sessions.contains(baseKey.toStdString())) continue;
        QFile::remove(info.absoluteFilePath());
    }
}

void ObsYouTubeService::updateYtDlp() {
    if (m_updateProcess) return;
    const QString pyExe = findPythonWorkerExecutable();
    const QString ytDlp = findYtDlpExecutable();
    if (pyExe.isEmpty() && ytDlp.isEmpty()) {
        emit ytDlpUpdateFinished(false, QStringLiteral("Không tìm thấy bộ giải mã YouTube."));
        return;
    }

    stopWarmWorker();
    m_updateProcess = new QProcess(this);
    configureBackgroundProcess(m_updateProcess);
    connect(m_updateProcess, &QProcess::finished, this,
            [this](int exitCode, QProcess::ExitStatus exitStatus) {
        const QString out = QString::fromUtf8(m_updateProcess->readAllStandardOutput()).trimmed();
        const QString err = QString::fromUtf8(m_updateProcess->readAllStandardError()).trimmed();
        const bool ok = exitStatus == QProcess::NormalExit && exitCode == 0;
        const QString msg = ok
            ? (out.isEmpty() ? QStringLiteral("Đã cập nhật bộ giải mã YouTube lên phiên bản mới nhất.") : out)
            : (err.isEmpty() ? out : err);
        m_updateProcess->deleteLater();
        m_updateProcess = nullptr;
        ensureWarmWorker();
        emit ytDlpUpdateFinished(ok, msg);
    });

    if (!pyExe.isEmpty()) {
        m_updateProcess->start(pyExe, {
            QStringLiteral("-m"), QStringLiteral("pip"), QStringLiteral("install"),
            QStringLiteral("--upgrade"), QStringLiteral("--no-warn-script-location"),
            QStringLiteral("yt-dlp[default]")
        });
    } else {
        m_updateProcess->start(ytDlp, {QStringLiteral("-U")});
    }
}
