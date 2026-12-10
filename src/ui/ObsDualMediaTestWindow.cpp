#include "ObsDualMediaTestWindow.h"
#include "ObsProgramOutputWindow.h"
#include "AudioMeterWidget.h"
#include "AboutDialog.h"

#include "app/WorkspaceStateStore.h"
#include "common/config/AppInfo.h"
#include "common/config/Config.h"
#include "common/config/CopyrightSettings.h"
#include "common/logger/Logger.h"
#include "engine/diagnostics/MediaDiagnostics.h"
#include "engine/obs/ObsContext.h"
#include "engine/obs/ObsPlaybackBackend.h"
#include "engine/obs/ObsPlaylist.h"
#include "engine/obs/ObsSourceCatalog.h"
#include "engine/obs/ObsThumbnailService.h"
#include "engine/obs/ObsMediaOptimizerService.h"
#include "engine/obs/ObsYouTubeService.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

extern "C" {
#include <callback/signal.h>
#include <graphics/graphics.h>
#include <graphics/vec4.h>
#include <obs.h>
}

#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QCheckBox>
#include <QColor>
#include <QComboBox>
#include <QDir>
#include <QDirIterator>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QProcess>
#include <QEvent>
#include <QEventLoop>
#include <QFileIconProvider>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QIcon>
#include <QImageReader>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMetaObject>
#include <QInputDialog>
#include <QMessageBox>
#include <QMenu>
#include <QMenuBar>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollBar>
#include <QSlider>
#include <QSpinBox>
#include <QSizePolicy>
#include <QStackedLayout>
#include <QScreen>
#include <QSettings>
#include <QSignalBlocker>
#include <QStyle>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWindow>
#include <QUrl>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <unordered_map>
#include <vector>

namespace {
QString formatMilliseconds(int64_t value) {
    const int64_t totalSeconds = std::max<int64_t>(0, value / 1000);
    if (totalSeconds < 3600) {
        return QStringLiteral("%1:%2")
            .arg(totalSeconds / 60, 2, 10, QChar('0'))
            .arg(totalSeconds % 60, 2, 10, QChar('0'));
    }
    return QStringLiteral("%1:%2:%3")
        .arg(totalSeconds / 3600, 2, 10, QChar('0'))
        .arg((totalSeconds / 60) % 60, 2, 10, QChar('0'))
        .arg(totalSeconds % 60, 2, 10, QChar('0'));
}

QString formatTimeline(int64_t positionMs, int64_t durationMs) {
    if (durationMs <= 0) return QStringLiteral("%1 / --:--").arg(formatMilliseconds(positionMs));
    return QStringLiteral("%1 / %2").arg(formatMilliseconds(positionMs), formatMilliseconds(durationMs));
}

QString catalogSourceName(const ObsCatalogSource& source, bool vietnamese) {
    if (source.systemSource && source.type == ObsCatalogSourceType::ColorBlank) {
        const QString original = QString::fromUtf8(source.displayName.c_str());
        const QString suffix = original.section(QLatin1Char(' '), -1);
        return vietnamese ? QStringLiteral("Nền trống %1").arg(suffix) : original;
    }
    if (!source.displayName.empty()) return QString::fromUtf8(source.displayName.c_str());
    if (source.type == ObsCatalogSourceType::YouTubeVideo) {
        return QString::fromUtf8(source.endpoint.c_str());
    }
    return QFileInfo(QString::fromStdWString(source.path.wstring())).fileName();
}

QString catalogSourceBadge(const ObsCatalogSource& source, bool vietnamese) {
    if (source.type == ObsCatalogSourceType::YouTubeVideo) {
        return source.isLiveStream ? QStringLiteral("YT LIVE") : QStringLiteral("YOUTUBE");
    }
    if (!vietnamese) return QString::fromLatin1(obsCatalogSourceTypeName(source.type));
    switch (source.type) {
    case ObsCatalogSourceType::VideoFile:
        return source.optimizedPath.empty() ? QStringLiteral("VIDEO") : QStringLiteral("VIDEO·1080p");
    case ObsCatalogSourceType::AudioFile: return QStringLiteral("ÂM THANH");
    case ObsCatalogSourceType::ImageFile:
        return source.optimizedPath.empty() ? QStringLiteral("HÌNH ẢNH") : QStringLiteral("ẢNH·1080p");
    case ObsCatalogSourceType::RtspCamera: return QStringLiteral("RTSP");
    case ObsCatalogSourceType::YouTubeVideo: return QStringLiteral("YOUTUBE");
    case ObsCatalogSourceType::ColorBlank: return QStringLiteral("NỀN");
    }
    return {};
}

bool isVideoOrYouTubeVod(const ObsCatalogSource& source) {
    return source.type == ObsCatalogSourceType::VideoFile ||
        (source.type == ObsCatalogSourceType::YouTubeVideo && !source.isLiveStream);
}

bool isLiveStreamSource(const ObsCatalogSource& source) {
    return source.type == ObsCatalogSourceType::RtspCamera ||
        (source.type == ObsCatalogSourceType::YouTubeVideo && source.isLiveStream);
}

bool isYouTubeStreamingOnly(const ObsCatalogSource& source) {
    return source.type == ObsCatalogSourceType::YouTubeVideo &&
        !source.isLiveStream &&
        !source.fastStreamUrl.empty() &&
        (source.path.empty() || !std::filesystem::is_regular_file(source.path));
}

bool isYouTubeSourceReady(const ObsCatalogSource& source) {
    if (source.type != ObsCatalogSourceType::YouTubeVideo) return true;
    if (source.isLiveStream) return !source.liveStreamUrl.empty();
    if (!source.fastStreamUrl.empty()) return true;
    return !source.path.empty() && std::filesystem::is_regular_file(source.path);
}

class CatalogTileWidget final : public QWidget {
public:
    explicit CatalogTileWidget(std::function<void()> activate, std::function<void()> directCut = nullptr, QWidget* parent = nullptr)
        : QWidget(parent), m_activate(std::move(activate)), m_directCut(std::move(directCut)) {}

protected:
    void mouseReleaseEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton && m_activate) m_activate();
        QWidget::mouseReleaseEvent(event);
    }
    void mouseDoubleClickEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton && m_directCut) m_directCut();
        QWidget::mouseDoubleClickEvent(event);
    }

private:
    std::function<void()> m_activate;
    std::function<void()> m_directCut;
};

QPixmap fitCatalogThumbnail(const QPixmap& source, int width) {
    const QSize canvasSize(width, width * 9 / 16);
    QPixmap canvas(canvasSize);
    canvas.fill(QColor(QStringLiteral("#0e1216")));
    if (source.isNull()) return canvas;

    QPainter painter(&canvas);
    const QPixmap fitted = source.scaled(canvasSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    painter.drawPixmap((canvasSize.width() - fitted.width()) / 2, (canvasSize.height() - fitted.height()) / 2, fitted);
    return canvas;
}

void onFadeVideoStopped(void* data, calldata_t*) {
    static_cast<std::atomic_bool*>(data)->store(true);
    LOG_INFO("OBS dual media: FADE video-stop signal received from libobs.");
}
}

ObsDualMediaTestWindow::ObsDualMediaTestWindow(ObsContext& context, QWidget* parent)
    : ObsDualMediaTestWindow(context, std::filesystem::path{}, parent) {}

ObsDualMediaTestWindow::ObsDualMediaTestWindow(ObsContext& context, const std::filesystem::path& mediaPath, QWidget* parent)
    : QWidget(parent), m_context(context), m_selectedProgramRenderMode(ObsRenderMode::FitToScreen) {
    m_tripleZones[0] = {0, 0, 0, 640, 1080, ObsRenderMode::FitToScreen, 0, 0, 0, false, false, 1.0f, true, false, false};
    m_tripleZones[1] = {1, 640, 0, 1920, 1080, ObsRenderMode::FitToScreen, 0, 0, 0, true, true, 1.0f, false, false, false};
    m_tripleZones[2] = {2, 2560, 0, 640, 1080, ObsRenderMode::FitToScreen, 0, 0, 0, false, false, 1.0f, true, false, false};
    const QSettings settings;
    m_language = settings.value(QStringLiteral("ui/language"), QStringLiteral("vi")).toString() == QStringLiteral("en")
        ? UiLanguage::English : UiLanguage::Vietnamese;
    setWindowTitle(AppInfo::NAME);
    resize(1280, 720);
    setMinimumSize(580, 380);
    setFocusPolicy(Qt::StrongFocus);
    setStyleSheet(QStringLiteral(
        "ObsDualMediaTestWindow { background: #161b20; color: #e8edf2; }"
        "QPushButton { background: #35424e; color: #f3f6f8; border: 1px solid #52616e; border-radius: 2px; min-height: 27px; padding: 2px 8px; }"
        "QPushButton:hover { background: #465967; }"
        "QPushButton:pressed { background: #28343d; }"
        "QPushButton:disabled { color: #b8c0c7; background: #303940; border-color: #4c565d; }"
        "QPushButton[loopActive=\"true\"] { background: #1f6b84; border-color: #53a9c6; }"
        "QMenuBar { background: #20272e; color: #eef3f6; border-bottom: 1px solid #3c4953; padding: 2px; }"
        "QMenuBar::item { padding: 5px 12px; background: transparent; }"
        "QMenuBar::item:selected { background: #35424e; }"
        "QMenu { background: #20272e; color: #eef3f6; border: 1px solid #52616e; }"
        "QMenu::item { padding: 7px 30px 7px 22px; }"
        "QMenu::item:selected { background: #1f6b84; }"
        "QComboBox { background: #27313a; color: #eff3f6; border: 1px solid #52616e; border-radius: 2px; min-height: 27px; padding-left: 7px; }"
        "QSlider::groove:horizontal { height: 4px; background: #0e1216; border: 1px solid #4d5962; }"
        "QSlider::sub-page:horizontal { background: #2389b8; }"
        "QSlider::handle:horizontal { width: 9px; margin: -5px 0; background: #d6e0e6; border: 1px solid #8b9aa5; }"
        "QSlider::groove:vertical { width: 4px; background: #10161b; border: 0; border-radius: 2px; }"
        "QSlider::sub-page:vertical { background: #10161b; border-radius: 2px; }"
        "QSlider::add-page:vertical { background: #18b9d7; border-radius: 2px; }"
        "QSlider::handle:vertical { height: 7px; margin: 0 -5px; background: #74e8ef; border: 1px solid #c5f7f9; border-radius: 3px; }"));

    auto* rootLayout = new QVBoxLayout(this);
    rootLayout->setContentsMargins(8, 8, 8, 8);
    rootLayout->setSpacing(8);
    auto* menuBar = new QMenuBar(this);
    menuBar->setNativeMenuBar(false);

    // 1. FILE MENU
    m_fileMenu = menuBar->addMenu(localized("Tệp", "File"));
    m_fileMenu->menuAction()->setText(localized("Tệp", "File"));
    bindLocalizedProperty(m_fileMenu, "title", "Tệp", "File");
    bindLocalizedProperty(m_fileMenu->menuAction(), "text", "Tệp", "File");
    QAction* openWorkspaceAction = m_fileMenu->addAction(localized("Mở workspace...", "Open Workspace..."));
    openWorkspaceAction->setShortcut(QKeySequence::Open);
    bindLocalizedProperty(openWorkspaceAction, "text", "Mở workspace...", "Open Workspace...");
    connect(openWorkspaceAction, &QAction::triggered, this, &ObsDualMediaTestWindow::openWorkspaceDocument);

    m_fileMenu->addSeparator();
    QAction* saveWorkspaceAction = m_fileMenu->addAction(localized("Lưu workspace", "Save Workspace"));
    saveWorkspaceAction->setShortcut(QKeySequence::Save);
    bindLocalizedProperty(saveWorkspaceAction, "text", "Lưu workspace", "Save Workspace");
    connect(saveWorkspaceAction, &QAction::triggered, this, [this] { saveWorkspaceDocument(false); });

    QAction* saveWorkspaceAsAction = m_fileMenu->addAction(localized("Lưu workspace thành...", "Save Workspace As..."));
    saveWorkspaceAsAction->setShortcut(QKeySequence::SaveAs);
    bindLocalizedProperty(saveWorkspaceAsAction, "text", "Lưu workspace thành...", "Save Workspace As...");
    connect(saveWorkspaceAsAction, &QAction::triggered, this, [this] { saveWorkspaceDocument(true); });

    // 2. INPUT MENU (Chức năng thêm nguồn chuyển từ toolbar lên menu)
    m_inputMenu = menuBar->addMenu(localized("Nguồn", "Input"));
    m_inputMenu->menuAction()->setText(localized("Nguồn", "Input"));
    bindLocalizedProperty(m_inputMenu, "title", "Nguồn", "Input");
    bindLocalizedProperty(m_inputMenu->menuAction(), "text", "Nguồn", "Input");
    QAction* addVideoAction = m_inputMenu->addAction(localized("Tệp video...", "Video Files..."));
    addVideoAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+I")));
    bindLocalizedProperty(addVideoAction, "text", "Tệp video...", "Video Files...");
    connect(addVideoAction, &QAction::triggered, this, [this] {
        addCatalogFiles(static_cast<int>(ObsCatalogSourceType::VideoFile));
    });

    QAction* addAudioAction = m_inputMenu->addAction(localized("Tệp âm thanh...", "Audio Files..."));
    addAudioAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+A")));
    bindLocalizedProperty(addAudioAction, "text", "Tệp âm thanh...", "Audio Files...");
    connect(addAudioAction, &QAction::triggered, this, [this] {
        addCatalogFiles(static_cast<int>(ObsCatalogSourceType::AudioFile));
    });

    QAction* addImageAction = m_inputMenu->addAction(localized("Tệp hình ảnh...", "Image Files..."));
    addImageAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+I")));
    bindLocalizedProperty(addImageAction, "text", "Tệp hình ảnh...", "Image Files...");
    connect(addImageAction, &QAction::triggered, this, [this] {
        addCatalogFiles(static_cast<int>(ObsCatalogSourceType::ImageFile));
    });

    m_inputMenu->addSeparator();
    QAction* addRtspAction = m_inputMenu->addAction(localized("Luồng mạng (RTSP)...", "Network Stream (RTSP)..."));
    bindLocalizedProperty(addRtspAction, "text", "Luồng mạng (RTSP)...", "Network Stream (RTSP)...");
    connect(addRtspAction, &QAction::triggered, this, &ObsDualMediaTestWindow::addRtspSource);

    QAction* addYouTubeAction = m_inputMenu->addAction(localized("Video YouTube...", "YouTube Video..."));
    addYouTubeAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Y")));
    bindLocalizedProperty(addYouTubeAction, "text", "Video YouTube...", "YouTube Video...");
    connect(addYouTubeAction, &QAction::triggered, this, &ObsDualMediaTestWindow::addYouTubeSource);

    QAction* clearYouTubeCacheAction = m_inputMenu->addAction(localized("Dọn bộ nhớ đệm YouTube...", "Clear YouTube Cache..."));
    bindLocalizedProperty(clearYouTubeCacheAction, "text", "Dọn bộ nhớ đệm YouTube...", "Clear YouTube Cache...");
    connect(clearYouTubeCacheAction, &QAction::triggered, this, &ObsDualMediaTestWindow::clearYouTubeCache);

    QAction* updateYtDlpAction = m_inputMenu->addAction(localized("Cập nhật bộ giải mã YouTube (yt-dlp)", "Update YouTube Resolver (yt-dlp)"));
    bindLocalizedProperty(updateYtDlpAction, "text", "Cập nhật bộ giải mã YouTube (yt-dlp)", "Update YouTube Resolver (yt-dlp)");
    connect(updateYtDlpAction, &QAction::triggered, this, &ObsDualMediaTestWindow::updateYouTubeTool);

    m_inputMenu->addSeparator();
    QAction* autoOptimizeAction = m_inputMenu->addAction(
        localized("Tự động tối ưu ảnh lớn > FullHD (1080p)", "Auto-optimize large images > FullHD (1080p)"));
    autoOptimizeAction->setCheckable(true);
    autoOptimizeAction->setChecked(ObsMediaOptimizerService::isOptimizationEnabled());
    bindLocalizedProperty(autoOptimizeAction, "text",
                          "Tự động tối ưu ảnh lớn > FullHD (1080p)",
                          "Auto-optimize large images > FullHD (1080p)");
    connect(autoOptimizeAction, &QAction::toggled, this, [this](bool enabled) {
        ObsMediaOptimizerService::setOptimizationEnabled(enabled);
        if (enabled && m_sourceCatalog) {
            for (const auto& src : m_sourceCatalog->sources()) {
                if (src.type == ObsCatalogSourceType::ImageFile &&
                    src.optimizedPath.empty() && !src.systemSource) {
                    scheduleMediaOptimization(src.id, false, false);
                }
            }
        }
    });

    QAction* clearMediaOptCacheAction = m_inputMenu->addAction(
        localized("Dọn bộ nhớ đệm tối ưu 1080p...", "Clear FullHD Proxy Cache..."));
    bindLocalizedProperty(clearMediaOptCacheAction, "text",
                          "Dọn bộ nhớ đệm tối ưu 1080p...",
                          "Clear FullHD Proxy Cache...");
    connect(clearMediaOptCacheAction, &QAction::triggered, this, &ObsDualMediaTestWindow::clearMediaOptimizeCache);

    m_inputMenu->addSeparator();
    QAction* playlistAction = m_inputMenu->addAction(localized("Quản lý danh sách phát (Playlist)...", "Playlist Manager..."));
    playlistAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+P")));
    bindLocalizedProperty(playlistAction, "text", "Quản lý danh sách phát (Playlist)...", "Playlist Manager...");
    connect(playlistAction, &QAction::triggered, this, &ObsDualMediaTestWindow::showPlaylistManager);

    QAction* playlistLoopAction = m_inputMenu->addAction(localized("Lặp danh sách (Loop Playlist)", "Loop Playlist"));
    playlistLoopAction->setCheckable(true);
    playlistLoopAction->setChecked(m_playlist ? m_playlist->isLooping() : true);
    bindLocalizedProperty(playlistLoopAction, "text", "Lặp danh sách (Loop Playlist)", "Loop Playlist");
    connect(playlistLoopAction, &QAction::toggled, this, [this](bool checked) {
        if (m_playlist) m_playlist->setLoop(checked);
        if (m_playlistLoop) {
            const QSignalBlocker blocker(m_playlistLoop);
            m_playlistLoop->setChecked(checked);
        }
        refreshPlaylistUi();
        saveWorkspace();
    });

    QAction* playlistAutoNextAction = m_inputMenu->addAction(localized("Tự động tiếp (Auto Next)", "Auto Next"));
    playlistAutoNextAction->setCheckable(true);
    playlistAutoNextAction->setChecked(m_playlist ? m_playlist->isAutoNext() : true);
    bindLocalizedProperty(playlistAutoNextAction, "text", "Tự động tiếp (Auto Next)", "Auto Next");
    connect(playlistAutoNextAction, &QAction::toggled, this, [this](bool checked) {
        if (m_playlist) m_playlist->setAutoNext(checked);
        if (m_autoNext) {
            const QSignalBlocker blocker(m_autoNext);
            m_autoNext->setChecked(checked);
        }
        refreshPlaylistUi();
        saveWorkspace();
    });

    connect(m_inputMenu, &QMenu::aboutToShow, this, [this, playlistLoopAction, playlistAutoNextAction] {
        if (m_playlist) {
            playlistLoopAction->setChecked(m_playlist->isLooping());
            playlistAutoNextAction->setChecked(m_playlist->isAutoNext());
        }
    });

    // 3. LAYOUT MENU (Chức năng chọn chế độ 1 vùng/3 vùng chuyển từ toolbar lên menu)
    m_layoutMenu = menuBar->addMenu(localized("Bố cục", "Layout"));
    m_layoutMenu->menuAction()->setText(localized("Bố cục", "Layout"));
    bindLocalizedProperty(m_layoutMenu, "title", "Bố cục", "Layout");
    bindLocalizedProperty(m_layoutMenu->menuAction(), "text", "Bố cục", "Layout");
    auto* layoutGroup = new QActionGroup(this);
    layoutGroup->setExclusive(true);

    m_layoutSingleAction = m_layoutMenu->addAction(localized("1 vùng (Single)", "1 Zone (Single)"));
    m_layoutSingleAction->setCheckable(true);
    m_layoutSingleAction->setChecked(m_layoutMode == LayoutMode::Single);
    m_layoutSingleAction->setActionGroup(layoutGroup);
    m_layoutSingleAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+1")));
    bindLocalizedProperty(m_layoutSingleAction, "text", "1 vùng (Single)", "1 Zone (Single)");
    connect(m_layoutSingleAction, &QAction::triggered, this, [this] { setLayoutMode(LayoutMode::Single); });

    m_layoutTripleAction = m_layoutMenu->addAction(localized("3 vùng (Triple)", "3 Zones (Triple)"));
    m_layoutTripleAction->setCheckable(true);
    m_layoutTripleAction->setChecked(m_layoutMode == LayoutMode::Triple);
    m_layoutTripleAction->setActionGroup(layoutGroup);
    m_layoutTripleAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+3")));
    bindLocalizedProperty(m_layoutTripleAction, "text", "3 vùng (Triple)", "3 Zones (Triple)");
    connect(m_layoutTripleAction, &QAction::triggered, this, [this] { setLayoutMode(LayoutMode::Triple); });

    m_layoutMenu->addSeparator();
    QAction* tripleSettingsAction = m_layoutMenu->addAction(localized("Cấu hình Canvas 3 vùng...", "3-Zone Canvas Setup..."));
    bindLocalizedProperty(tripleSettingsAction, "text", "Cấu hình Canvas 3 vùng...", "3-Zone Canvas Setup...");
    connect(tripleSettingsAction, &QAction::triggered, this, &ObsDualMediaTestWindow::showTripleLayoutSettingsDialog);

    m_testPatternMenuAction = m_layoutMenu->addAction(localized("Bật/tắt lưới Test Pattern LED", "Toggle LED Test Pattern"));
    m_testPatternMenuAction->setCheckable(true);
    m_testPatternMenuAction->setChecked(m_testPatternActive.load());
    bindLocalizedProperty(m_testPatternMenuAction, "text", "Bật/tắt lưới Test Pattern LED", "Toggle LED Test Pattern");
    connect(m_testPatternMenuAction, &QAction::triggered, this, &ObsDualMediaTestWindow::toggleTestPattern);

    m_layoutMenu->addSeparator();
    m_compactModeAction = m_layoutMenu->addAction(localized("Chế độ Thu gọn (Mini View)", "Compact Event Mode (Mini View)"));
    m_compactModeAction->setCheckable(true);
    m_compactModeAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+M")));
    bindLocalizedProperty(m_compactModeAction, "text", "Chế độ Thu gọn (Mini View)", "Compact Event Mode (Mini View)");
    connect(m_compactModeAction, &QAction::toggled, this, &ObsDualMediaTestWindow::toggleCompactMode);

    m_alwaysOnTopAction = m_layoutMenu->addAction(localized("Ghim cửa sổ trên cùng (Always on Top)", "Always on Top (Pin Window)"));
    m_alwaysOnTopAction->setCheckable(true);
    m_alwaysOnTopAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+T")));
    bindLocalizedProperty(m_alwaysOnTopAction, "text", "Ghim cửa sổ trên cùng (Always on Top)", "Always on Top (Pin Window)");
    connect(m_alwaysOnTopAction, &QAction::toggled, this, &ObsDualMediaTestWindow::toggleAlwaysOnTop);

    // 4. OUTPUT MENU
    m_outputMenu = menuBar->addMenu(localized("Đầu ra", "Output"));
    m_outputMenu->menuAction()->setText(localized("Đầu ra", "Output"));
    bindLocalizedProperty(m_outputMenu, "title", "Đầu ra", "Output");
    bindLocalizedProperty(m_outputMenu->menuAction(), "text", "Đầu ra", "Output");
    QAction* selectOutputScreenAction = m_outputMenu->addAction(localized("Chọn màn hình output...", "Select Output Screen..."));
    QAction* toggleOutputAction = m_outputMenu->addAction(localized("Bật/tắt output toàn màn hình", "Toggle Fullscreen Output"));
    bindLocalizedProperty(selectOutputScreenAction, "text", "Chọn màn hình output...", "Select Output Screen...");
    bindLocalizedProperty(toggleOutputAction, "text", "Bật/tắt output toàn màn hình", "Toggle Fullscreen Output");
    toggleOutputAction->setShortcut(QKeySequence(QStringLiteral("F11")));
    connect(selectOutputScreenAction, &QAction::triggered, this, &ObsDualMediaTestWindow::selectOutputScreen);
    connect(toggleOutputAction, &QAction::triggered, this, &ObsDualMediaTestWindow::toggleProgramOutputFullscreen);
    toggleOutputAction->setShortcut(QKeySequence(QStringLiteral("F11")));
    connect(selectOutputScreenAction, &QAction::triggered, this, &ObsDualMediaTestWindow::selectOutputScreen);
    connect(toggleOutputAction, &QAction::triggered, this, &ObsDualMediaTestWindow::toggleProgramOutputFullscreen);

    rootLayout->setMenuBar(menuBar);
    m_switcherArea = new QWidget(this);
    m_switcherArea->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    auto* switcherLayout = new QHBoxLayout(m_switcherArea);
    switcherLayout->setContentsMargins(0, 0, 0, 0);
    switcherLayout->setSpacing(8);
    m_previewPanel = createPanel(m_preview, QStringLiteral("PREVIEW (PVW) - PAUSED"), QStringLiteral("#185434"));
    m_programPanel = createPanel(m_program, QStringLiteral("PROGRAM (PGM) - LIVE AUDIO"), QStringLiteral("#482a32"));
    switcherLayout->addWidget(m_previewPanel, 1);
    auto* transitionWidget = new QWidget(this);
    m_transitionWidget = transitionWidget;
    transitionWidget->setFixedWidth(118);
    transitionWidget->setObjectName(QStringLiteral("transitionRail"));
    transitionWidget->setStyleSheet(QStringLiteral(
        "#transitionRail { background: #20272e; border-left: 1px solid #3c4953; border-right: 1px solid #3c4953; }"
        "QPushButton { min-height: 25px; font-weight: bold; }"));
    auto* transitionControls = new QVBoxLayout(transitionWidget);
    // Hai monitor có margin trên 5 px trước thanh title. Dùng cùng offset
    // để cụm chuyển cảnh bắt đầu đúng một hàng với title PVW/PGM.
    transitionControls->setContentsMargins(5, 4, 5, 6);
    transitionControls->setSpacing(4);
    transitionControls->setAlignment(Qt::AlignTop);
    m_quickPlayButton = new QPushButton(QStringLiteral("Quick Play"), transitionWidget);
    m_cutButton = new QPushButton(QStringLiteral("CUT"), transitionWidget);
    m_fadeButton = new QPushButton(QStringLiteral("FADE"), transitionWidget);
    m_fadeDuration = new QComboBox(transitionWidget);
    m_fadeDuration->addItem(QStringLiteral("300 ms"), 300);
    m_fadeDuration->addItem(QStringLiteral("700 ms"), 700);
    m_fadeDuration->addItem(QStringLiteral("1000 ms"), 1000);
    m_fadeDuration->addItem(QStringLiteral("1500 ms"), 1500);
    m_fadeDuration->setCurrentIndex(1);
    m_fadeDuration->setFixedHeight(24);
    m_quickPlayButton->setText(QStringLiteral("QUICK PLAY"));
    m_cutButton->setText(QStringLiteral("CUT"));
    m_fadeButton->setText(QStringLiteral("FADE"));
    m_quickPlayButton->setFixedHeight(25);
    m_cutButton->setFixedHeight(25);
    m_fadeButton->setFixedHeight(25);
    bindLocalizedProperty(m_quickPlayButton, "text", "PHÁT NHANH", "QUICK PLAY");
    bindLocalizedProperty(m_quickPlayButton, "toolTip",
                          "Phát nhanh nguồn PVW lên PGM/Vùng và tự động phát",
                          "Quick play Preview to Program/Zone and play immediately");
    bindLocalizedProperty(m_cutButton, "text", "CẮT", "CUT");
    bindLocalizedProperty(m_cutButton, "toolTip",
                          "Chuyển cắt nguồn PVW sang PGM/Vùng đích",
                          "Direct CUT transition from Preview to Program/Target zone");
    bindLocalizedProperty(m_fadeButton, "text", "MỜ DẦN", "FADE");
    bindLocalizedProperty(m_fadeButton, "toolTip",
                          "Chuyển cảnh mờ dần (FADE) từ PVW sang PGM",
                          "FADE transition from Preview to Program");
    bindLocalizedProperty(m_fadeDuration, "toolTip",
                          "Thời gian chuyển cảnh FADE (mili-giây)",
                          "FADE transition duration (milliseconds)");
    m_fullscreenButton = new QPushButton(QStringLiteral("FULL SCREEN"), transitionWidget);
    m_fullscreenButton->setFixedHeight(25);
    m_fullscreenButton->setCheckable(true);
    m_fullscreenButton->setCursor(Qt::PointingHandCursor);
    bindLocalizedProperty(m_fullscreenButton, "text", "FULL MÀN", "FULL SCREEN");
    bindLocalizedProperty(m_fullscreenButton, "toolTip",
                          "Mở output PGM toàn màn hình trên màn hình thứ hai (F11)",
                          "Open the PGM output fullscreen on the second display (F11)");
    transitionControls->addWidget(m_fullscreenButton);
    transitionControls->addSpacing(2);
    m_zoneSelectorContainer = new QWidget(transitionWidget);
    auto* zoneSelectorLayout = new QHBoxLayout(m_zoneSelectorContainer);
    zoneSelectorLayout->setContentsMargins(0, 0, 0, 0);
    zoneSelectorLayout->setSpacing(2);
    const char* zoneShortVi[3] = {"TRÁI", "CHÍNH", "PHẢI"};
    const char* zoneShortEn[3] = {"LEFT", "MAIN", "RIGHT"};
    const char* zoneTipVi[3] = {
        "Chọn Vùng 1 (Trái) làm đích TAKE",
        "Chọn Vùng 2 (Chính) làm đích TAKE",
        "Chọn Vùng 3 (Phải) làm đích TAKE"
    };
    const char* zoneTipEn[3] = {
        "Select Zone 1 (Left) as TAKE target",
        "Select Zone 2 (Main) as TAKE target",
        "Select Zone 3 (Right) as TAKE target"
    };
    const char* railZoneStyles[3] = {
        "QPushButton { font-size: 9px; font-weight: bold; padding: 1px 2px; background: #132833; color: #6be6ff; border: 1px solid #24586e; border-radius: 2px; }"
        "QPushButton:hover { background: #193847; border-color: #3888a8; color: #ffffff; }"
        "QPushButton:checked { background: #00b8e6; border: 1.5px solid #9ef6ff; color: #041014; }",
        "QPushButton { font-size: 9px; font-weight: bold; padding: 1px 2px; background: #2e220d; color: #ffd166; border: 1px solid #6e5018; border-radius: 2px; }"
        "QPushButton:hover { background: #3d2e12; border-color: #9e7322; color: #ffffff; }"
        "QPushButton:checked { background: #f5a623; border: 1.5px solid #ffe885; color: #140d00; }",
        "QPushButton { font-size: 9px; font-weight: bold; padding: 1px 2px; background: #261536; color: #d8a6ff; border: 1px solid #59327d; border-radius: 2px; }"
        "QPushButton:hover { background: #341d4a; border-color: #7d46b0; color: #ffffff; }"
        "QPushButton:checked { background: #b55fe6; border: 1.5px solid #eccaff; color: #12051c; }"
    };
    for (int z = 0; z < 3; ++z) {
        auto* btn = new QPushButton(QString::fromUtf8(zoneShortVi[z]), m_zoneSelectorContainer);
        btn->setCheckable(true);
        btn->setChecked(z == m_activeZoneIndex);
        btn->setFixedHeight(22);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setStyleSheet(QString::fromUtf8(railZoneStyles[z]));
        bindLocalizedProperty(btn, "text", zoneShortVi[z], zoneShortEn[z]);
        bindLocalizedProperty(btn, "toolTip", zoneTipVi[z], zoneTipEn[z]);
        connect(btn, &QPushButton::clicked, this, [this, z] { selectActiveZone(z); });
        zoneSelectorLayout->addWidget(btn, 1);
        m_railZoneButtons[static_cast<size_t>(z)] = btn;
    }
    m_zoneSelectorContainer->hide();
    transitionControls->addWidget(m_zoneSelectorContainer);
    transitionControls->addWidget(m_quickPlayButton);
    transitionControls->addWidget(m_cutButton);
    transitionControls->addWidget(m_fadeButton);
    transitionControls->addWidget(m_fadeDuration);

    auto* audioControls = new QHBoxLayout();
    audioControls->setContentsMargins(2, 4, 2, 0);
    audioControls->setSpacing(4);
    const auto addAudioStrip = [transitionWidget, audioControls](Panel& panel, const QString& role) {
        auto* strip = new QWidget(transitionWidget);
        strip->setObjectName(QStringLiteral("audioStrip"));
        strip->setStyleSheet(QStringLiteral(
            "#audioStrip { background: transparent; border: 0; }"));
        auto* stripLayout = new QVBoxLayout(strip);
        stripLayout->setContentsMargins(0, 0, 0, 0);
        stripLayout->setSpacing(2);

        auto* roleLabel = new QLabel(role, strip);
        roleLabel->setAlignment(Qt::AlignCenter);
        roleLabel->setStyleSheet(QStringLiteral(
            "color: #b7c5ce; border: 0; font-size: 9px; font-weight: bold;"));
        stripLayout->addWidget(roleLabel);

        auto* channels = new QHBoxLayout();
        channels->setContentsMargins(0, 0, 0, 0);
        channels->setSpacing(3);
        auto* faderColumn = new QVBoxLayout();
        faderColumn->setContentsMargins(0, 0, 0, 0);
        faderColumn->setSpacing(2);
        auto* meterColumn = new QVBoxLayout();
        meterColumn->setContentsMargins(0, 0, 0, 0);
        meterColumn->setSpacing(2);
        panel.volumeSlider->setParent(strip);
        panel.volumeSlider->setOrientation(Qt::Vertical);
        panel.volumeSlider->setFixedWidth(18);
        panel.volumeSlider->setMinimumHeight(45);
        panel.volumeSlider->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
        panel.audioMeter->setParent(strip);
        panel.audioMeter->setCompactMode(true);
        panel.audioMeter->setMinimumHeight(45);
        panel.audioMeter->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
        faderColumn->addWidget(panel.volumeSlider, 1, Qt::AlignHCenter);
        panel.volumeValueLabel->setParent(strip);
        panel.volumeValueLabel->setAlignment(Qt::AlignCenter);
        faderColumn->addWidget(panel.volumeValueLabel, 0, Qt::AlignHCenter);
        panel.muteButton->setParent(strip);
        faderColumn->addWidget(panel.muteButton, 0, Qt::AlignHCenter);
        channels->addLayout(faderColumn);
        meterColumn->addWidget(panel.audioMeter, 1, Qt::AlignHCenter);
        meterColumn->addSpacing(panel.volumeValueLabel->sizeHint().height() + panel.muteButton->height() + 4);
        channels->addLayout(meterColumn);
        stripLayout->addLayout(channels, 1);
        audioControls->addWidget(strip, 1);
    };
    addAudioStrip(m_preview, QStringLiteral("PVW"));
    addAudioStrip(m_program, QStringLiteral("PGM"));
    transitionControls->addLayout(audioControls, 1);
    switcherLayout->addWidget(transitionWidget);
    switcherLayout->addWidget(m_programPanel, 1);
    rootLayout->addWidget(m_switcherArea);
    m_tripleDeckWidget = createTripleDeck(this);
    m_tripleDeckWidget->hide();
    rootLayout->addWidget(m_tripleDeckWidget);

    auto* inputBank = new QWidget(this);
    m_inputBank = inputBank;
    inputBank->setObjectName(QStringLiteral("inputBank"));
    inputBank->setMinimumHeight(100);
    inputBank->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    inputBank->setStyleSheet(QStringLiteral("#inputBank { background: #1d242b; border: 1px solid #3b4852; }"));
    auto* inputBankLayout = new QVBoxLayout(inputBank);
    inputBankLayout->setContentsMargins(8, 6, 8, 8);
    inputBankLayout->setSpacing(6);
    m_inputToolbarWidget = new QWidget(inputBank);
    m_inputToolbarWidget->setObjectName(QStringLiteral("inputToolbar"));
    auto* inputToolbar = new QHBoxLayout(m_inputToolbarWidget);
    inputToolbar->setContentsMargins(0, 0, 0, 0);
    inputToolbar->setSpacing(6);
    auto* inputTitle = new QLabel(QStringLiteral("INPUTS"), m_inputToolbarWidget);
    bindLocalizedProperty(inputTitle, "text", "NGUỒN VÀO", "INPUTS");
    inputTitle->setStyleSheet(QStringLiteral("color: #dce7ee; font-weight: bold; letter-spacing: 0px; border: 0;"));
    inputToolbar->addWidget(inputTitle);

    m_addSourceButton = new QPushButton(localized("+ Thêm", "+ Add"), m_inputToolbarWidget);
    bindLocalizedProperty(m_addSourceButton, "text", "+ Thêm", "+ Add");
    bindLocalizedProperty(m_addSourceButton, "toolTip",
                          "Thêm nguồn mới tách riêng theo từng loại (Video, Âm thanh, Hình ảnh, RTSP, YouTube)",
                          "Add a new input by source type (Video, Audio, Image, RTSP, YouTube)");
    m_addSourceButton->setStyleSheet(QStringLiteral(
        "QPushButton { background: #1c5873; color: #f2f8fb; border: 1px solid #3f8dae; border-radius: 3px; font-weight: bold; padding: 0 8px; }"
        "QPushButton:hover { background: #247193; border-color: #6bc4e8; }"
        "QPushButton::menu-indicator { subcontrol-position: right center; }"));
    auto* addSourceMenu = new QMenu(m_addSourceButton);
    auto* quickAddVideo = addSourceMenu->addAction(localized("🎬 Tệp video...", "🎬 Video Files..."));
    bindLocalizedProperty(quickAddVideo, "text", "🎬 Tệp video...", "🎬 Video Files...");
    connect(quickAddVideo, &QAction::triggered, this, [this] {
        addCatalogFiles(static_cast<int>(ObsCatalogSourceType::VideoFile));
    });
    auto* quickAddAudio = addSourceMenu->addAction(localized("🔊 Tệp âm thanh...", "🔊 Audio Files..."));
    bindLocalizedProperty(quickAddAudio, "text", "🔊 Tệp âm thanh...", "🔊 Audio Files...");
    connect(quickAddAudio, &QAction::triggered, this, [this] {
        addCatalogFiles(static_cast<int>(ObsCatalogSourceType::AudioFile));
    });
    auto* quickAddImage = addSourceMenu->addAction(localized("🖼 Tệp hình ảnh...", "🖼 Image Files..."));
    bindLocalizedProperty(quickAddImage, "text", "🖼 Tệp hình ảnh...", "🖼 Image Files...");
    connect(quickAddImage, &QAction::triggered, this, [this] {
        addCatalogFiles(static_cast<int>(ObsCatalogSourceType::ImageFile));
    });
    addSourceMenu->addSeparator();
    auto* quickAddRtsp = addSourceMenu->addAction(localized("📡 Luồng mạng (RTSP)...", "📡 Network Stream (RTSP)..."));
    bindLocalizedProperty(quickAddRtsp, "text", "📡 Luồng mạng (RTSP)...", "📡 Network Stream (RTSP)...");
    connect(quickAddRtsp, &QAction::triggered, this, &ObsDualMediaTestWindow::addRtspSource);
    auto* quickAddYouTube = addSourceMenu->addAction(localized("▶ Video YouTube...", "▶ YouTube Video..."));
    bindLocalizedProperty(quickAddYouTube, "text", "▶ Video YouTube...", "▶ YouTube Video...");
    connect(quickAddYouTube, &QAction::triggered, this, &ObsDualMediaTestWindow::addYouTubeSource);
    m_addSourceButton->setMenu(addSourceMenu);
    inputToolbar->addWidget(m_addSourceButton);
    inputToolbar->addStretch();
    m_openPlaylistButton = new QPushButton(QStringLiteral("Playlist"), m_inputToolbarWidget);
    bindLocalizedProperty(m_openPlaylistButton, "text", "Danh sách", "Playlist");
    m_playlistPreviousButton = new QPushButton(m_inputToolbarWidget);
    m_playlistPreviousButton->setIcon(style()->standardIcon(QStyle::SP_MediaSkipBackward));
    m_playlistPreviousButton->setFixedSize(30, 30);
    m_playlistPreviousButton->setToolTip(QStringLiteral("Previous Playlist"));
    m_playlistPreviousButton->setAccessibleName(QStringLiteral("Previous Playlist"));
    bindLocalizedProperty(m_playlistPreviousButton, "toolTip", "Mục Playlist trước", "Previous Playlist item");
    bindLocalizedProperty(m_playlistPreviousButton, "accessibleName", "Mục Playlist trước", "Previous Playlist item");
    m_playlistPreviousButton->setEnabled(false);
    m_playlistNextButton = new QPushButton(m_inputToolbarWidget);
    m_playlistNextButton->setIcon(style()->standardIcon(QStyle::SP_MediaSkipForward));
    m_playlistNextButton->setFixedSize(30, 30);
    m_playlistNextButton->setToolTip(QStringLiteral("Next Playlist"));
    m_playlistNextButton->setAccessibleName(QStringLiteral("Next Playlist"));
    bindLocalizedProperty(m_playlistNextButton, "toolTip", "Mục Playlist tiếp theo", "Next Playlist item");
    bindLocalizedProperty(m_playlistNextButton, "accessibleName", "Mục Playlist tiếp theo", "Next Playlist item");
    m_playlistNextButton->setEnabled(false);
    m_playlistJumpButton = new QPushButton(QStringLiteral("▾"), m_inputToolbarWidget);
    m_playlistJumpButton->setFixedSize(28, 30);
    m_playlistJumpButton->setToolTip(QStringLiteral("Quick Jump Playlist"));
    m_playlistJumpButton->setAccessibleName(QStringLiteral("Quick Jump Playlist"));
    bindLocalizedProperty(m_playlistJumpButton, "toolTip",
                          "Chọn nhanh mục cần phát trong danh sách",
                          "Quick jump to a playlist item");
    bindLocalizedProperty(m_playlistJumpButton, "accessibleName",
                          "Chọn nhanh mục cần phát trong danh sách",
                          "Quick jump to a playlist item");
    m_playlistJumpButton->setEnabled(false);
    auto* playlistTransport = new QWidget(m_inputToolbarWidget);
    playlistTransport->setObjectName(QStringLiteral("playlistTransport"));
    playlistTransport->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    auto* playlistTransportLayout = new QHBoxLayout(playlistTransport);
    playlistTransportLayout->setContentsMargins(0, 0, 0, 0);
    playlistTransportLayout->setSpacing(4);
    playlistTransportLayout->addWidget(m_playlistPreviousButton);
    playlistTransportLayout->addWidget(m_openPlaylistButton);
    playlistTransportLayout->addWidget(m_playlistNextButton);
    playlistTransportLayout->addWidget(m_playlistJumpButton);
    m_typeLabel = new QLabel(QStringLiteral("Type"), m_inputToolbarWidget);
    bindLocalizedProperty(m_typeLabel, "text", "Loại", "Type");
    m_typeLabel->setStyleSheet(QStringLiteral("color: #b8c5ce; border: 0;"));
    m_sizeLabel = new QLabel(QStringLiteral("Size"), m_inputToolbarWidget);
    bindLocalizedProperty(m_sizeLabel, "text", "Cỡ", "Size");
    m_sizeLabel->setStyleSheet(QStringLiteral("color: #b8c5ce; border: 0;"));
    m_fpsLabel = new QLabel(QStringLiteral("FPS"), m_inputToolbarWidget);
    m_fpsLabel->setStyleSheet(QStringLiteral("color: #b8c5ce; border: 0;"));
    m_programViewLabel = new QLabel(QStringLiteral("VIEW"), m_inputToolbarWidget);
    m_programViewLabel->setStyleSheet(QStringLiteral("color: #b8c5ce; border: 0;"));
    m_catalogThumbnailSize = new QComboBox(m_inputToolbarWidget);
    m_catalogThumbnailSize->addItem(localized("Nhỏ", "Small"), 110);
    m_catalogThumbnailSize->addItem(localized("Vừa", "Normal"), 192);
    m_catalogThumbnailSize->addItem(localized("Lớn", "Large"), 220);
    m_catalogThumbnailSize->setCurrentIndex(1);
    m_sourceTypeFilter = new QComboBox(m_inputToolbarWidget);
    m_sourceTypeFilter->addItem(localized("Tất cả", "All types"), -1);
    m_sourceTypeFilter->addItem(QStringLiteral("Video"), static_cast<int>(ObsCatalogSourceType::VideoFile));
    m_sourceTypeFilter->addItem(localized("Âm thanh", "Audio"), static_cast<int>(ObsCatalogSourceType::AudioFile));
    m_sourceTypeFilter->addItem(localized("Hình ảnh", "Images"), static_cast<int>(ObsCatalogSourceType::ImageFile));
    m_sourceTypeFilter->addItem(localized("Camera RTSP", "RTSP cameras"), static_cast<int>(ObsCatalogSourceType::RtspCamera));
    m_sourceTypeFilter->addItem(QStringLiteral("YouTube"), static_cast<int>(ObsCatalogSourceType::YouTubeVideo));
    m_sourceTypeFilter->addItem(localized("Nền trống", "Blank"), static_cast<int>(ObsCatalogSourceType::ColorBlank));
    m_projectFrameRate = new QComboBox(m_inputToolbarWidget);
    m_projectFrameRate->setFixedWidth(88);
    const QStringList frameRateLabels{
        QStringLiteral("23.976"), QStringLiteral("24"), QStringLiteral("25"), QStringLiteral("29.97"),
        QStringLiteral("30"), QStringLiteral("50"), QStringLiteral("59.94"), QStringLiteral("60"),
    };
    const auto& frameRates = ObsContext::supportedVideoFrameRates();
    const ObsVideoFrameRate currentFrameRate = m_context.videoFrameRate();
    for (size_t index = 0; index < frameRates.size(); ++index) {
        m_projectFrameRate->addItem(frameRateLabels.at(static_cast<int>(index)), frameRates[index].numerator);
        m_projectFrameRate->setItemData(static_cast<int>(index), frameRates[index].denominator, Qt::UserRole + 1);
        if (frameRates[index] == currentFrameRate) m_projectFrameRate->setCurrentIndex(static_cast<int>(index));
    }
    bindLocalizedProperty(m_projectFrameRate, "toolTip",
                          "FPS dự án cho toàn bộ PVW, PGM và output",
                          "Project FPS for PVW, PGM and output");
    m_programRenderMode = new QComboBox(m_inputToolbarWidget);
    m_programRenderMode->setFixedWidth(88);
    m_programRenderMode->addItem(localized("Giữ tỉ lệ", "Aspect"), static_cast<int>(ObsRenderMode::AspectFit));
    m_programRenderMode->addItem(localized("Kéo giãn", "Stretch"), static_cast<int>(ObsRenderMode::FitToScreen));
    m_programRenderMode->setCurrentIndex(1);
    m_programRenderMode->setToolTip(QStringLiteral(
        "Aspect: giữ tỷ lệ hiển thị nguyên bản. Stretch: kéo giãn phủ toàn bộ màn hình live."));
    bindLocalizedProperty(m_programRenderMode, "toolTip",
                          "Giữ tỉ lệ (Aspect): giữ khung hình gốc. Kéo giãn (Stretch): phủ toàn bộ màn hình live.",
                          "Aspect Fit: preserve original aspect ratio. Stretch: fill the entire live screen.");
    connect(m_programRenderMode, &QComboBox::currentIndexChanged,
            this, &ObsDualMediaTestWindow::setProgramRenderMode);
    m_languageLabel = new QLabel(QStringLiteral("LANGUAGE"), this);
    bindLocalizedProperty(m_languageLabel, "text", "NGÔN NGỮ", "LANGUAGE");
    m_languageLabel->setStyleSheet(QStringLiteral("color: #b8c5ce; border: 0;"));
    m_languageSelector = new QComboBox(this);
    m_languageSelector->setFixedWidth(58);
    m_languageSelector->addItem(QStringLiteral("VN"), QStringLiteral("vi"));
    m_languageSelector->addItem(QStringLiteral("EN"), QStringLiteral("en"));
    m_languageSelector->setCurrentIndex(m_language == UiLanguage::Vietnamese ? 0 : 1);
    bindLocalizedProperty(m_languageSelector, "toolTip", "Chọn ngôn ngữ giao diện", "Select interface language");
    connect(m_languageSelector, &QComboBox::currentIndexChanged, this, &ObsDualMediaTestWindow::setLanguage);
    inputToolbar->addWidget(m_typeLabel);
    inputToolbar->addWidget(m_sourceTypeFilter);
    inputToolbar->addWidget(m_sizeLabel);
    inputToolbar->addWidget(m_catalogThumbnailSize);
    inputToolbar->addWidget(m_fpsLabel);
    inputToolbar->addWidget(m_projectFrameRate);
    inputToolbar->addWidget(m_programViewLabel);
    inputToolbar->addWidget(m_programRenderMode);
    auto* playlistSeparator = new QWidget(m_inputToolbarWidget);
    playlistSeparator->setObjectName(QStringLiteral("playlistSeparator"));
    playlistSeparator->setFixedWidth(1);
    playlistSeparator->setMinimumHeight(22);
    playlistSeparator->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
    playlistSeparator->setStyleSheet(QStringLiteral("background: #465661; border: 0;"));
    inputToolbar->addWidget(playlistSeparator);
    inputToolbar->addWidget(playlistTransport);
    inputBankLayout->addWidget(m_inputToolbarWidget);
    m_sourceCatalogList = new QListWidget(inputBank);
    m_sourceCatalogList->setViewMode(QListView::IconMode);
    m_sourceCatalogList->setFlow(QListView::LeftToRight);
    m_sourceCatalogList->setWrapping(true);
    m_sourceCatalogList->setResizeMode(QListView::Adjust);
    m_sourceCatalogList->setUniformItemSizes(true);
    m_sourceCatalogList->setIconSize(QSize(160, 90));
    m_sourceCatalogList->setGridSize(QSize(174, 100));
    m_sourceCatalogList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_sourceCatalogList->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_sourceCatalogList->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_sourceCatalogList->setAutoScroll(false);
    m_sourceCatalogList->setStyleSheet(QStringLiteral(
        "QListWidget { background: #15181F; border: 0; }"
        "QListWidget::item { border: 0; padding: 0; margin: 0; background: transparent; }"
        "QListWidget::item:selected { background: transparent; }"));
    inputBankLayout->addWidget(m_sourceCatalogList, 1);
    rootLayout->addWidget(inputBank, 1);

    m_processMetricsLabel = new QLabel(this);
    m_processMetricsLabel->setMinimumHeight(26);
    m_processMetricsLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_processMetricsLabel->setStyleSheet(QStringLiteral(
        "QLabel { background: #11171c; color: #76d7ea; border: 1px solid #34434d; "
        "padding: 4px 8px; font-family: 'Consolas', 'Courier New', monospace; font-weight: bold; }"));

    m_copyrightButton = new QPushButton(this);
    m_copyrightButton->setFlat(true);
    m_copyrightButton->setMinimumHeight(26);
    m_copyrightButton->setMaximumWidth(360);
    m_copyrightButton->setCursor(Qt::PointingHandCursor);
    m_copyrightButton->setStyleSheet(QStringLiteral(
        "QPushButton { background: #11171c; color: #8bd49c; border: 1px solid #34434d; "
        "padding: 4px 10px; font-size: 11px; font-weight: bold; text-align: right; }"
        "QPushButton:hover { color: #74e8ef; border-color: #53a9c6; text-decoration: underline; }"
        "QPushButton:pressed { background: #1d2a31; }"));
    connect(m_copyrightButton, &QPushButton::clicked, this, &ObsDualMediaTestWindow::showAboutDialog);
    updateCopyrightDisplay();

    auto* footerLayout = new QHBoxLayout();
    footerLayout->setContentsMargins(0, 0, 0, 0);
    footerLayout->setSpacing(6);
    footerLayout->addWidget(m_processMetricsLabel, 1);
    auto* languageFooter = new QWidget(this);
    languageFooter->setObjectName(QStringLiteral("languageFooter"));
    languageFooter->setStyleSheet(QStringLiteral(
        "#languageFooter { background: #11171c; border: 1px solid #34434d; }"
        "#languageFooter QLabel { color: #9fb0ba; border: 0; font-size: 10px; font-weight: bold; }"));
    auto* languageFooterLayout = new QHBoxLayout(languageFooter);
    languageFooterLayout->setContentsMargins(8, 0, 2, 0);
    languageFooterLayout->setSpacing(6);
    languageFooterLayout->addWidget(m_languageLabel);
    languageFooterLayout->addWidget(m_languageSelector);
    footerLayout->addWidget(languageFooter, 0);
    footerLayout->addWidget(m_copyrightButton, 0);
    rootLayout->addLayout(footerLayout);

    connect(m_quickPlayButton, &QPushButton::clicked, this, [this] {
        if (m_layoutMode == LayoutMode::Triple) promotePreviewToZone(m_activeZoneIndex, "Quick Play");
        else promotePreviewToProgram("Quick Play");
    });
    connect(m_cutButton, &QPushButton::clicked, this, [this] {
        if (m_layoutMode == LayoutMode::Triple) promotePreviewToZone(m_activeZoneIndex, "CUT");
        else promotePreviewToProgram("CUT");
    });
    connect(m_fadeButton, &QPushButton::clicked, this, [this] {
        if (m_layoutMode == LayoutMode::Triple) promotePreviewToZone(m_activeZoneIndex, "CUT");
        else fadePreviewToProgram();
    });
    connect(m_fullscreenButton, &QPushButton::clicked, this, &ObsDualMediaTestWindow::toggleProgramOutputFullscreen);
    connect(m_openPlaylistButton, &QPushButton::clicked, this, [this] {
        if (m_playlistMode) {
            stopPlaylist();
        } else if (!m_playlist->empty()) {
            startPlaylist();
        } else {
            showPlaylistManager();
        }
    });
    m_openPlaylistButton->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_openPlaylistButton, &QPushButton::customContextMenuRequested, this, [this](const QPoint& pos) {
        QMenu menu(this);
        if (!m_playlist->empty()) {
            QMenu* jumpMenu = menu.addMenu(localized("Nhảy tới mục...", "Jump to Item..."));
            jumpMenu->setStyleSheet(QStringLiteral(
                "QMenu { background: #20272e; color: #eef3f6; border: 1px solid #52616e; menu-scrollable: 1; }"
                "QMenu::item { padding: 7px 26px 7px 14px; }"
                "QMenu::item:selected { background: #1f6b84; }"
                "QMenu::item:disabled { color: #7f919e; }"));
            populatePlaylistJumpMenu(*jumpMenu, false);
            menu.addSeparator();
        }
        QAction* editAction = menu.addAction(localized("Quản lý danh sách phát (Playlist)...", "Manage Playlist..."));
        connect(editAction, &QAction::triggered, this, &ObsDualMediaTestWindow::showPlaylistManager);

        menu.addSeparator();
        QAction* loopAction = menu.addAction(localized("Lặp danh sách (Loop Playlist)", "Loop Playlist"));
        loopAction->setCheckable(true);
        loopAction->setChecked(m_playlist->isLooping());
        connect(loopAction, &QAction::toggled, this, [this](bool checked) {
            m_playlist->setLoop(checked);
            if (m_playlistLoop) {
                const QSignalBlocker blocker(m_playlistLoop);
                m_playlistLoop->setChecked(checked);
            }
            refreshPlaylistUi();
            saveWorkspace();
        });

        QAction* autoNextAction = menu.addAction(localized("Tự động tiếp (Auto Next)", "Auto Next"));
        autoNextAction->setCheckable(true);
        autoNextAction->setChecked(m_playlist->isAutoNext());
        connect(autoNextAction, &QAction::toggled, this, [this](bool checked) {
            m_playlist->setAutoNext(checked);
            if (m_autoNext) {
                const QSignalBlocker blocker(m_autoNext);
                m_autoNext->setChecked(checked);
            }
            refreshPlaylistUi();
            saveWorkspace();
        });

        if (!m_playlist->empty()) {
            menu.addSeparator();
            QAction* clearAction = menu.addAction(localized("Xoá sạch danh sách", "Clear Playlist"));
            connect(clearAction, &QAction::triggered, this, [this] {
                if (m_playlistMode) stopPlaylist();
                m_playlist->clear();
                refreshPlaylistUi();
                saveWorkspace();
            });
        }
        menu.exec(m_openPlaylistButton->mapToGlobal(pos));
    });
    connect(m_playlistPreviousButton, &QPushButton::clicked, this, [this] {
        navigatePlaylist(false, "Previous");
    });
    connect(m_playlistNextButton, &QPushButton::clicked, this, [this] {
        navigatePlaylist(true, "Next");
    });
    connect(m_playlistJumpButton, &QPushButton::clicked, this, &ObsDualMediaTestWindow::showPlaylistQuickJumpMenu);
    connect(m_catalogThumbnailSize, &QComboBox::currentIndexChanged, this, [this](int) {
        setCatalogThumbnailSize(m_catalogThumbnailSize->currentData().toInt());
    });
    connect(m_sourceTypeFilter, &QComboBox::currentIndexChanged, this, [this](int) { refreshCatalogUi(); });
    connect(m_projectFrameRate, &QComboBox::currentIndexChanged, this, &ObsDualMediaTestWindow::setProjectFrameRate);
    m_sourceCatalogList->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_sourceCatalogList, &QListWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        auto* item = m_sourceCatalogList->itemAt(pos);
        if (!item) {
            QMenu emptyMenu(this);
            connect(emptyMenu.addAction(localized("🎬 Thêm tệp video...", "🎬 Add Video Files...")),
                    &QAction::triggered, this, [this] {
                addCatalogFiles(static_cast<int>(ObsCatalogSourceType::VideoFile));
            });
            connect(emptyMenu.addAction(localized("🔊 Thêm tệp âm thanh...", "🔊 Add Audio Files...")),
                    &QAction::triggered, this, [this] {
                addCatalogFiles(static_cast<int>(ObsCatalogSourceType::AudioFile));
            });
            connect(emptyMenu.addAction(localized("🖼 Thêm tệp hình ảnh...", "🖼 Add Image Files...")),
                    &QAction::triggered, this, [this] {
                addCatalogFiles(static_cast<int>(ObsCatalogSourceType::ImageFile));
            });
            emptyMenu.addSeparator();
            connect(emptyMenu.addAction(localized("📡 Thêm luồng mạng (RTSP)...", "📡 Add Network Stream (RTSP)...")),
                    &QAction::triggered, this, &ObsDualMediaTestWindow::addRtspSource);
            connect(emptyMenu.addAction(localized("▶ Thêm video YouTube...", "▶ Add YouTube Video...")),
                    &QAction::triggered, this, &ObsDualMediaTestWindow::addYouTubeSource);
            emptyMenu.exec(m_sourceCatalogList->mapToGlobal(pos));
            return;
        }
        m_sourceCatalogList->setCurrentItem(item);
        const uint64_t sourceId = item->data(Qt::UserRole).toULongLong();
        const auto source = m_sourceCatalog ? m_sourceCatalog->find(sourceId) : std::nullopt;
        if (!source) return;

        QMenu menu(this);
        if (obsCatalogSourceHasTimeline(*source)) {
            QAction* addAction = menu.addAction(localized("Thêm vào Danh sách (Playlist)", "Add to Playlist"));
            connect(addAction, &QAction::triggered, this, &ObsDualMediaTestWindow::addSelectedCatalogSourceToPlaylist);
        }
        if (source->type == ObsCatalogSourceType::YouTubeVideo && isYouTubeSourceReady(*source)) {
            QAction* playMainAction = menu.addAction(localized("Phát lên màn chính (Main)", "Play on Main Screen"));
            connect(playMainAction, &QAction::triggered, this, [this, sourceId] {
                promoteSourceDirectlyToMain(sourceId, "CUT");
            });
        }
        if (source->type == ObsCatalogSourceType::RtspCamera) {
            QAction* retryAction = menu.addAction(localized("Kết nối lại camera RTSP", "Reconnect RTSP Camera"));
            connect(retryAction, &QAction::triggered, this, [this, sourceId] { retryCatalogSource(sourceId); });
            QAction* editAction = menu.addAction(localized("Chỉnh sửa camera RTSP...", "Edit RTSP Camera..."));
            connect(editAction, &QAction::triggered, this, [this, sourceId] { editRtspSource(sourceId); });
        } else if (source->type == ObsCatalogSourceType::YouTubeVideo) {
            QAction* retryAction = menu.addAction(localized("Tải lại / Kết nối lại YouTube", "Reload / Reconnect YouTube"));
            connect(retryAction, &QAction::triggered, this, [this, sourceId] { retryCatalogSource(sourceId); });
            QAction* editAction = menu.addAction(localized("Chỉnh sửa link / chất lượng YouTube...", "Edit YouTube URL / Quality..."));
            connect(editAction, &QAction::triggered, this, [this, sourceId] { editYouTubeSource(sourceId); });
        } else if (source->type == ObsCatalogSourceType::VideoFile || source->type == ObsCatalogSourceType::ImageFile) {
            if (source->optimizedPath.empty()) {
                QAction* optAction = menu.addAction(localized("Tối ưu về FullHD (1080p)", "Optimize to FullHD (1080p)"));
                connect(optAction, &QAction::triggered, this, [this, sourceId] { scheduleMediaOptimization(sourceId, true); });
            } else {
                QAction* reoptAction = menu.addAction(localized("Tạo lại bản tối ưu 1080p", "Rebuild FullHD Proxy"));
                connect(reoptAction, &QAction::triggered, this, [this, sourceId] { scheduleMediaOptimization(sourceId, true); });
                QAction* origAction = menu.addAction(localized("Khôi phục dùng file gốc", "Use Original Resolution"));
                connect(origAction, &QAction::triggered, this, [this, sourceId] {
                    if (!m_sourceCatalog) return;
                    if (m_mediaOptimizerService) m_mediaOptimizerService->cancel(sourceId);
                    m_mediaOptimizeProgressText.erase(sourceId);
                    m_sourceCatalog->updateOptimizedPath(sourceId, {});
                    removePausedRuntime(sourceId);
                    saveWorkspace();
                    refreshCatalogUi();
                    if (m_previewSourceId == sourceId && !m_previewTransportStarted) {
                        if (const auto s = m_sourceCatalog->find(sourceId)) stagePreviewSource(*s);
                    }
                });
            }
        }
        if (!source->systemSource) {
            if (source->type == ObsCatalogSourceType::VideoFile ||
                source->type == ObsCatalogSourceType::AudioFile ||
                source->type == ObsCatalogSourceType::ImageFile) {
                QAction* replaceAction = menu.addAction(localized("Đổi file nguồn...", "Replace Source File..."));
                connect(replaceAction, &QAction::triggered, this, [this, sourceId] { replaceCatalogSourceFile(sourceId); });
            }
            menu.addSeparator();
            QAction* removeAction = menu.addAction(localized("Xoá nguồn này", "Remove Source"));
            connect(removeAction, &QAction::triggered, this, [this, sourceId] { removeCatalogSource(sourceId); });
        }
        menu.exec(m_sourceCatalogList->mapToGlobal(pos));
    });
    connect(m_sourceCatalogList, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        const auto source = m_sourceCatalog->find(item->data(Qt::UserRole).toULongLong());
        if (!source || m_fadeActive) return;
        if (source->type == ObsCatalogSourceType::YouTubeVideo && !isYouTubeSourceReady(*source)) {
            if (!m_youtubeService || !m_youtubeService->isBusy(source->id)) {
                retryCatalogSource(source->id);
            }
            return;
        }
        stagePreviewSource(*source);
    });
    connect(m_sourceCatalogList, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
        const auto source = m_sourceCatalog->find(item->data(Qt::UserRole).toULongLong());
        if (!source || m_fadeActive) return;
        if (source->type == ObsCatalogSourceType::YouTubeVideo && !isYouTubeSourceReady(*source)) {
            m_youtubeAutoPlayMainIds.insert(source->id);
            if (!m_youtubeService || !m_youtubeService->isBusy(source->id)) {
                retryCatalogSource(source->id);
            }
            return;
        }
        stagePreviewSource(*source);
        if (m_layoutMode == LayoutMode::Triple) promotePreviewToZone(m_activeZoneIndex, "CUT");
        else promotePreviewToProgram("CUT");
    });

    m_preview.backend = std::make_unique<ObsPlaybackBackend>(context);
    m_program.backend = std::make_unique<ObsPlaybackBackend>(context);
    m_program.backend->setRenderMode(m_selectedProgramRenderMode);
    m_program.backend->setLooping(true);
    m_playlist = std::make_unique<ObsPlaylist>();
    m_sourceCatalog = std::make_unique<ObsSourceCatalog>();
    m_workspaceStateStore = std::make_unique<WorkspaceStateStore>(
        std::filesystem::path(Config::getInstance().getWorkspacePath()) / "data" / "mediaswitcher-workspace.json");
    m_youtubeService = new ObsYouTubeService(this);
    connect(m_youtubeService, &ObsYouTubeService::progressChanged, this,
            [this](quint64 sourceId, int, const QString& statusText) {
        const uint64_t id = static_cast<uint64_t>(sourceId);
        m_youtubeErrorText.erase(id);
        m_youtubeProgressText[id] = statusText;
        if (const auto lblIt = m_catalogTitleLabels.find(id);
            lblIt != m_catalogTitleLabels.end() && lblIt->second) {
            if (const auto src = m_sourceCatalog ? m_sourceCatalog->find(id) : std::nullopt) {
                const QString name = catalogSourceName(*src, m_language == UiLanguage::Vietnamese);
                lblIt->second->setText(lblIt->second->fontMetrics().elidedText(
                    QStringLiteral("[⬇ %1] %2").arg(statusText, name),
                    Qt::ElideRight, m_catalogThumbnailWidth));
            }
        }
    });
    connect(m_youtubeService, &ObsYouTubeService::thumbnailDownloaded, this,
            [this](quint64 sourceId, const QImage& image) {
        const uint64_t id = static_cast<uint64_t>(sourceId);
        PlaybackSnapshot snapshot;
        snapshot.sourceId = id;
        snapshot.valid = true;
        if (const auto src = m_sourceCatalog ? m_sourceCatalog->find(id) : std::nullopt) {
            snapshot.looping = isVideoOrYouTubeVod(*src);
        }
        showSourceThumbnail(id, image, snapshot, false);
    });
    connect(m_youtubeService, &ObsYouTubeService::fastStreamReady, this,
            [this](quint64 sourceId, const QString& title, const QString& streamUrl, qint64) {
        const uint64_t id = static_cast<uint64_t>(sourceId);
        m_youtubeErrorText.erase(id);
        m_youtubeProgressText[id] = localized("Đang lưu đệm...", "Caching...");
        const auto existing = m_sourceCatalog ? m_sourceCatalog->find(id) : std::nullopt;
        if (!existing) return;
        const std::string resolvedName = existing->displayName.empty() && !title.isEmpty()
            ? title.toUtf8().toStdString()
            : existing->displayName;
        m_sourceCatalog->updateYouTube(id, existing->endpoint, resolvedName, existing->maxHeight,
                                       existing->path, false, {}, streamUrl.toUtf8().toStdString());
        refreshCatalogUi();
        if (m_youtubeAutoPlayMainIds.erase(id) > 0) {
            promoteSourceDirectlyToMain(id, "YouTube Fast Main");
        } else if (m_previewSourceId == id || m_previewSourceId == 0) {
            if (const auto updated = m_sourceCatalog->find(id)) stagePreviewSource(*updated);
        }
    });
    connect(m_youtubeService, &ObsYouTubeService::vodReady, this,
            [this](quint64 sourceId, const QString& title, const QString& cachedFilePath, qint64) {
        const uint64_t id = static_cast<uint64_t>(sourceId);
        m_youtubeProgressText.erase(id);
        m_youtubeErrorText.erase(id);
        const auto existing = m_sourceCatalog ? m_sourceCatalog->find(id) : std::nullopt;
        if (!existing) return;
        const std::string resolvedName = existing->displayName.empty() && !title.isEmpty()
            ? title.toUtf8().toStdString()
            : existing->displayName;
        const std::filesystem::path localPath(cachedFilePath.toStdWString());
        m_sourceCatalog->updateYouTube(id, existing->endpoint, resolvedName, existing->maxHeight,
                                       localPath, false, {}, {});
        removePausedRuntime(id);
        if (!m_sourceThumbnails.contains(id)) {
            ObsThumbnailService::instance().request(id, localPath, ObsCatalogSourceType::YouTubeVideo);
        }
        saveWorkspace();
        refreshCatalogUi();
        if (m_youtubeAutoPlayMainIds.erase(id) > 0) {
            promoteSourceDirectlyToMain(id, "YouTube Main");
        } else if (!isSourceLiveOnOutput(id) && (m_previewSourceId == id || m_previewSourceId == 0)) {
            if (const auto updated = m_sourceCatalog->find(id)) stagePreviewSource(*updated);
        }
    });
    connect(m_youtubeService, &ObsYouTubeService::liveReady, this,
            [this](quint64 sourceId, const QString& title, const QString& hlsStreamUrl) {
        const uint64_t id = static_cast<uint64_t>(sourceId);
        m_youtubeProgressText.erase(id);
        m_youtubeErrorText.erase(id);
        const auto existing = m_sourceCatalog ? m_sourceCatalog->find(id) : std::nullopt;
        if (!existing) return;
        const std::string resolvedName = existing->displayName.empty() && !title.isEmpty()
            ? title.toUtf8().toStdString()
            : existing->displayName;
        m_sourceCatalog->updateYouTube(id, existing->endpoint, resolvedName, existing->maxHeight,
                                       {}, true, hlsStreamUrl.toUtf8().toStdString());
        saveWorkspace();
        refreshCatalogUi();
        if (m_youtubeAutoPlayMainIds.erase(id) > 0) {
            promoteSourceDirectlyToMain(id, "YouTube Live Main");
        } else if (m_previewSourceId == id || m_previewSourceId == 0) {
            if (const auto updated = m_sourceCatalog->find(id)) stagePreviewSource(*updated);
        }
    });
    connect(m_youtubeService, &ObsYouTubeService::failed, this,
            [this](quint64 sourceId, const QString& errorMessage) {
        const uint64_t id = static_cast<uint64_t>(sourceId);
        m_youtubeProgressText.erase(id);
        const bool userExpectedAutoPlay = m_youtubeAutoPlayMainIds.erase(id) > 0;
        m_youtubeErrorText[id] = errorMessage;
        refreshCatalogUi();
        if (userExpectedAutoPlay && !m_closing) {
            QMessageBox::warning(this, localized("Lỗi tải video YouTube", "YouTube Error"), errorMessage);
        }
    });
    connect(m_youtubeService, &ObsYouTubeService::ytDlpUpdateFinished, this,
            [this](bool success, const QString& message) {
        if (m_closing) return;
        if (success) {
            QMessageBox::information(this, localized("Cập nhật yt-dlp", "Update yt-dlp"), message);
        } else {
            QMessageBox::warning(this, localized("Cập nhật yt-dlp thất bại", "yt-dlp Update Failed"), message);
        }
    });
    m_mediaOptimizerService = new ObsMediaOptimizerService(this);
    connect(m_mediaOptimizerService, &ObsMediaOptimizerService::progressChanged, this,
            [this](quint64 sourceId, int, const QString& statusText) {
        const uint64_t id = static_cast<uint64_t>(sourceId);
        m_mediaOptimizeProgressText[id] = statusText;
        if (const auto lblIt = m_catalogTitleLabels.find(id);
            lblIt != m_catalogTitleLabels.end() && lblIt->second) {
            if (const auto src = m_sourceCatalog ? m_sourceCatalog->find(id) : std::nullopt) {
                const QString name = catalogSourceName(*src, m_language == UiLanguage::Vietnamese);
                lblIt->second->setText(lblIt->second->fontMetrics().elidedText(
                    QStringLiteral("[⚡ %1] %2").arg(statusText, name),
                    Qt::ElideRight, m_catalogThumbnailWidth));
            }
        }
    });
    connect(m_mediaOptimizerService, &ObsMediaOptimizerService::optimizedReady, this,
            [this](quint64 sourceId, const QString& optimizedFilePath) {
        const uint64_t id = static_cast<uint64_t>(sourceId);
        m_mediaOptimizeProgressText.erase(id);
        const auto existing = m_sourceCatalog ? m_sourceCatalog->find(id) : std::nullopt;
        if (!existing) return;
        const std::filesystem::path optFs(optimizedFilePath.toStdWString());
        if (!std::filesystem::is_regular_file(optFs)) {
            refreshCatalogUi();
            return;
        }
        m_sourceCatalog->updateOptimizedPath(id, optFs);
        removePausedRuntime(id);
        ObsThumbnailService::instance().request(id, optFs, existing->type);
        saveWorkspace();
        refreshCatalogUi();
        if (!isSourceLiveOnOutput(id) && m_previewSourceId == id && !m_previewTransportStarted) {
            if (const auto updated = m_sourceCatalog->find(id)) {
                stagePreviewSource(*updated);
            }
        }
    });
    connect(m_mediaOptimizerService, &ObsMediaOptimizerService::optimizationSkipped, this,
            [this](quint64 sourceId) {
        m_mediaOptimizeProgressText.erase(static_cast<uint64_t>(sourceId));
        refreshCatalogUi();
    });
    connect(m_mediaOptimizerService, &ObsMediaOptimizerService::optimizationFailed, this,
            [this](quint64 sourceId, const QString&) {
        m_mediaOptimizeProgressText.erase(static_cast<uint64_t>(sourceId));
        refreshCatalogUi();
    });
    connect(&ObsThumbnailService::instance(), &ObsThumbnailService::thumbnailReady, this,
            [this](quint64 sourceId, const QImage& image, qint64 positionMs) {
        PlaybackSnapshot snapshot;
        snapshot.sourceId = static_cast<uint64_t>(sourceId);
        snapshot.positionMs = static_cast<int64_t>(positionMs);
        if (const auto source = m_sourceCatalog->find(snapshot.sourceId)) {
            snapshot.valid = true;
            if (const auto thumbIt = m_sourceThumbnailSnapshots.find(snapshot.sourceId);
                thumbIt != m_sourceThumbnailSnapshots.end() && thumbIt->second.valid) {
                snapshot.looping = thumbIt->second.looping;
            } else if (const auto progIt = m_lastProgramSnapshots.find(snapshot.sourceId);
                       progIt != m_lastProgramSnapshots.end() && progIt->second.valid) {
                snapshot.looping = progIt->second.looping;
            } else {
                snapshot.looping = isVideoOrYouTubeVod(*source);
            }
        }
        showSourceThumbnail(snapshot.sourceId, image, snapshot, false);
    });
    const uint64_t previewBlankId = m_sourceCatalog->addSystemBlank("Blank 1");
    const uint64_t programBlankId = m_sourceCatalog->addSystemBlank("Blank 2");
    refreshCatalogUi();
    m_preview.statusLabel->setText(localized("PVW trống", "PVW empty"));
    m_program.statusLabel->setText(localized("PGM trống", "PGM empty"));
    if (const auto blank = m_sourceCatalog->find(previewBlankId)) stagePreviewSource(*blank);
    if (const auto blank = m_sourceCatalog->find(programBlankId)) {
        m_program.backend->setAudioOutputEnabled(true);
        if (m_program.backend->open(*blank)) {
            setProgramSourceId(programBlankId);
            initializeDisplay(m_program);
        } else {
            LOG_ERROR("OBS app: Failed to open the initial Program Blank source.");
        }
    }
    const uint64_t restoredPreviewId = restoreWorkspace();
    if (const auto restoredPreview = m_sourceCatalog->find(restoredPreviewId)) {
        stagePreviewSource(*restoredPreview);
    } else {
        refreshCatalogUi();
    }
    refreshPlaylistButtonUi();

    if (!mediaPath.empty()) {
        if (!openPanel(m_preview, mediaPath, false) || !openPanel(m_program, mediaPath, true)) {
            closePanels();
            return;
        }
    }

    m_timer = new QTimer(this);
    connect(m_timer, &QTimer::timeout, this, [this] {
        updatePanel(m_preview, QStringLiteral("PVW"));
        if (m_layoutMode == LayoutMode::Triple) {
            commitPendingZoneSwaps();
            for (int z = 0; z < 3; ++z) {
                const auto& zone = m_tripleZones[static_cast<size_t>(z)];
                if (zone.sourceId != 0 && zone.activeBackend && zone.activeBackend->isOpen() &&
                    (zone.activeBackend->isLiveInput() || !zone.activeBackend->supportsTransport()) &&
                    zone.activeBackend->hasVideoFrame() &&
                    !m_sourceThumbnails.contains(zone.sourceId)) {
                    const QImage frame = captureBackendStill(*zone.activeBackend);
                    if (!frame.isNull()) {
                        showSourceThumbnail(zone.sourceId, frame, {zone.sourceId, 0, 0, zone.looping, true}, true);
                    }
                }
                if (zone.sourceId != 0 && zone.activeBackend && !zone.activeBackend->supportsTransport() &&
                    zone.activeBackend->hasEnded() && zone.looping && !(m_playlistMode && z == 1)) {
                    const auto src = m_sourceCatalog ? m_sourceCatalog->find(zone.sourceId) : std::nullopt;
                    if (src && isVideoOrYouTubeVod(*src) && isYouTubeSourceReady(*src)) {
                        reopenCatalogSourceInOutputs(zone.sourceId, true);
                    }
                }
            }
            updateTripleZonesUi();
            const bool autoAdvance = m_playlist->isAutoNext() || m_playlist->isLooping();
            if (m_playlistMode && !m_playlist->empty() && autoAdvance &&
                m_tripleZones[1].activeBackend && m_tripleZones[1].activeBackend->hasEnded()) {
                navigatePlaylist(true, "Auto Next");
            }
        } else {
            updatePanel(m_program, QStringLiteral("PGM"));
            rememberProgramSnapshot(captureProgramSnapshot());
            finishFadeIfComplete();
            if (!m_playlistMode && !m_fadeActive && m_programSourceId != 0 && m_program.backend &&
                !m_program.backend->supportsTransport() && m_program.backend->hasEnded() &&
                m_program.backend->isLooping()) {
                const auto src = m_sourceCatalog ? m_sourceCatalog->find(m_programSourceId) : std::nullopt;
                if (src && isVideoOrYouTubeVod(*src) && isYouTubeSourceReady(*src)) {
                    reopenCatalogSourceInOutputs(m_programSourceId, true);
                }
            }
            const bool autoAdvance = m_playlist->isAutoNext() || m_playlist->isLooping();
            if (m_playlistMode && !m_fadeActive && !m_playlist->empty() && autoAdvance && m_program.backend &&
                m_program.backend->hasEnded()) {
                navigatePlaylist(true, "Auto Next");
            }
        }
    });
    m_timer->start(100);
    m_previewSeekTimer = new QTimer(this);
    m_previewSeekTimer->setSingleShot(true);
    m_previewSeekTimer->setInterval(55);
    connect(m_previewSeekTimer, &QTimer::timeout, this, &ObsDualMediaTestWindow::applyStagedPreviewSeek);
    m_audioMeterTimer = new QTimer(this);
    m_audioMeterTimer->setTimerType(Qt::PreciseTimer);
    connect(m_audioMeterTimer, &QTimer::timeout, this, &ObsDualMediaTestWindow::updateAudioMeters);
    m_audioMeterTimer->start(16);
    m_processMetricsTimer = new QTimer(this);
    connect(m_processMetricsTimer, &QTimer::timeout, this, &ObsDualMediaTestWindow::updateProcessMetrics);
    m_processMetricsTimer->start(2000);
    applyLanguage();
    updateProcessMetrics();
    QTimer::singleShot(0, this, [this] {
        updateMonitorLayout();
        initializeDisplay(m_preview);
        initializeDisplay(m_program);
    });
}

ObsDualMediaTestWindow::~ObsDualMediaTestWindow() {
    if (m_youtubeService) {
        m_youtubeService->cancelAll();
    }
    if (m_mediaOptimizerService) {
        m_mediaOptimizerService->cancelAll();
    }
    // Thumbnail workers own short-lived libobs sources, so they must finish
    // before the window's ObsContext is allowed to shut libobs down.
    ObsThumbnailService::instance().cancelPendingAndWait();
    clearPausedRuntimes();
    closePanels();
}

bool ObsDualMediaTestWindow::runCueOnlySmokeTest(const std::filesystem::path& mediaPath) {
    if (!std::filesystem::is_regular_file(mediaPath) || !m_sourceCatalog || !m_preview.backend) return false;

    const uint64_t firstId = m_sourceCatalog->add(mediaPath);
    const uint64_t secondId = m_sourceCatalog->add(mediaPath);
    const auto first = m_sourceCatalog->find(firstId);
    const auto second = m_sourceCatalog->find(secondId);
    if (!first || !second) return false;

    const auto waitForFrames = [](int milliseconds) {
        QEventLoop loop;
        QTimer::singleShot(milliseconds, &loop, &QEventLoop::quit);
        loop.exec();
    };
    const auto waitForPaused = [&waitForFrames](ObsPlaybackBackend& backend) {
        for (int attempt = 0; attempt < 60; ++attempt) {
            backend.enforcePendingPause();
            obs_source_t* source = backend.nativeSource();
            const uint32_t sw = source ? std::max(obs_source_get_width(source), obs_source_get_base_width(source)) : 0;
            const uint32_t sh = source ? std::max(obs_source_get_height(source), obs_source_get_base_height(source)) : 0;
            if (backend.state() == ObsPlaybackState::Paused && sw > 0 && sh > 0) return true;
            waitForFrames(25);
        }
        return false;
    };
    const auto waitForPlaying = [&waitForFrames](ObsPlaybackBackend& backend) {
        for (int attempt = 0; attempt < 40; ++attempt) {
            if (backend.state() == ObsPlaybackState::Playing) return true;
            waitForFrames(25);
        }
        return false;
    };

    stagePreviewSource(*first);
    const bool firstPreloadWasCovered = m_preview.videoStack &&
        m_preview.videoStack->currentWidget() == m_preview.stagedFrameLabel;
    const bool firstReachedPause = waitForPaused(*m_preview.backend);
    waitForFrames(120);
    const PlaybackSnapshot firstCueSnapshot = capturePreviewSnapshot();
    const bool firstCueOnly = m_previewSourceId == firstId && m_stagedPreviewSnapshot.valid &&
        m_stagedPreviewSnapshot.sourceId == firstId && m_preview.backend->isOpen() &&
        firstPreloadWasCovered && firstReachedPause && !m_previewTransportStarted &&
        m_preview.videoStack->currentWidget() == m_preview.stagedFrameLabel &&
        firstCueSnapshot.positionMs == 0;

    stagePreviewSource(*second);
    const bool secondPreloadWasCovered = m_preview.videoStack &&
        m_preview.videoStack->currentWidget() == m_preview.stagedFrameLabel;
    const bool secondReachedPause = waitForPaused(*m_preview.backend);
    waitForFrames(120);
    const PlaybackSnapshot secondCueSnapshot = capturePreviewSnapshot();
    obs_source_t* secondPausedRuntime = m_preview.backend->nativeSource();
    const uint32_t pausedSourceWidth = secondPausedRuntime ? std::max(obs_source_get_width(secondPausedRuntime), obs_source_get_base_width(secondPausedRuntime)) : 0;
    const uint32_t pausedSourceHeight = secondPausedRuntime ? std::max(obs_source_get_height(secondPausedRuntime), obs_source_get_base_height(secondPausedRuntime)) : 0;
    const bool pausedNativeFrameReady = pausedSourceWidth > 0 && pausedSourceHeight > 0;
    const bool secondCueOnly = m_previewSourceId == secondId && m_stagedPreviewSnapshot.valid &&
        m_stagedPreviewSnapshot.sourceId == secondId && secondPausedRuntime &&
        secondPreloadWasCovered && secondReachedPause && !m_previewTransportStarted &&
        m_preview.videoStack->currentWidget() == m_preview.stagedFrameLabel &&
        secondCueSnapshot.positionMs == 0 &&
        pausedNativeFrameReady;

    // Regression test for the input-bank bug: a visible tile and its playhead
    // must be selected atomically, and a late add-time poster must not replace
    // that newer timeline snapshot.
    QImage timelineTile(640, 360, QImage::Format_ARGB32);
    timelineTile.fill(QColor(197, 39, 73));
    PlaybackSnapshot tileSnapshot;
    tileSnapshot.sourceId = secondId;
    tileSnapshot.positionMs = 12345;
    tileSnapshot.durationMs = 60000;
    tileSnapshot.valid = true;
    showSourceThumbnail(secondId, timelineTile, tileSnapshot, true);
    QImage latePoster(1280, 720, QImage::Format_ARGB32);
    latePoster.fill(QColor(17, 42, 68));
    PlaybackSnapshot latePosterSnapshot = tileSnapshot;
    latePosterSnapshot.positionMs = 500;
    showSourceThumbnail(secondId, latePoster, latePosterSnapshot, false);
    stagePreviewSource(*second);
    const QColor stagedCenter = m_stagedPreviewFrame.isNull() ? QColor() :
        m_stagedPreviewFrame.toImage().pixelColor(m_stagedPreviewFrame.width() / 2,
                                                   m_stagedPreviewFrame.height() / 2);
    const bool thumbnailSnapshotAtomic = m_stagedPreviewSnapshot.sourceId == secondId &&
        m_stagedPreviewSnapshot.positionMs == tileSnapshot.positionMs &&
        m_stagedPreviewFrameSourceId == secondId && stagedCenter == QColor(197, 39, 73) &&
        !m_previewTransportStarted && m_preview.videoStack->currentWidget() == m_preview.stagedFrameLabel;
    secondPausedRuntime = m_preview.backend->nativeSource();
    LOG_INFO("OBS cue-only smoke: static cue details first covered={} ready={} cue={} ms; second covered={} ready={} cue={} ms.",
             firstPreloadWasCovered, firstReachedPause, firstCueSnapshot.positionMs,
             secondPreloadWasCovered, secondReachedPause, secondCueSnapshot.positionMs);
    LOG_INFO("OBS cue-only smoke: thumbnail frame/time atomic={} cue={} ms color=({}, {}, {}).",
             thumbnailSnapshotAtomic, m_stagedPreviewSnapshot.positionMs,
             stagedCenter.red(), stagedCenter.green(), stagedCenter.blue());
    const bool transitionOpenedProgram = promotePreviewToProgram("Quick Play") &&
        m_programSourceId == secondId && m_program.backend && m_program.backend->isOpen() &&
        m_program.backend->nativeSource() == secondPausedRuntime;
    stagePreviewSource(*first);
    togglePanelPlayback(m_preview);
    const bool explicitPlayOpenedDecoder = waitForPlaying(*m_preview.backend) &&
        m_previewTransportStarted && m_preview.videoStack->currentWidget() == m_preview.videoSurface;
    obs_source_t* previewRuntime = m_preview.backend->nativeSource();
    const bool runtimeTransferredWithoutRecreate = previewRuntime && promotePreviewToProgram("Quick Play") &&
        m_program.backend->nativeSource() == previewRuntime;
    int64_t programDuration = 0;
    for (int attempt = 0; attempt < 40 && programDuration <= 20000; ++attempt) {
        programDuration = m_program.backend->durationMs();
        if (programDuration <= 20000) waitForFrames(25);
    }
    bool nonZeroProgramCueReached = false;
    if (programDuration > 20000 && m_program.backend->supportsTransport()) {
        const int64_t requestedCue = std::min<int64_t>(506000, programDuration / 2);
        m_program.backend->seekMs(requestedCue);
        waitForFrames(300);
        for (int attempt = 0; attempt < 40; ++attempt) {
            // OBS seeks a local H.264 file to its previous keyframe. The test
            // only needs a realistically deep running position here; CUT must
            // preserve the actual decoder position without issuing another
            // keyframe seek.
            if (m_program.backend->positionMs() >= requestedCue - 5000) {
                nonZeroProgramCueReached = true;
                break;
            }
            waitForFrames(25);
        }
    }
    stagePreviewSource(*second);
    const bool secondPreviewStarted = waitForPaused(*m_preview.backend);
    obs_source_t* programBeforeCut = m_program.backend->nativeSource();
    obs_source_t* previewBeforeCut = m_preview.backend->nativeSource();
    const int64_t programPositionBeforeCut = m_program.backend->positionMs();
    const int64_t previewPositionBeforeCut = capturePreviewSnapshot().positionMs;
    const bool cutCompleted = secondPreviewStarted && promotePreviewToProgram("CUT");
    const int64_t programCutDelta = m_program.backend->positionMs() - previewPositionBeforeCut;
    const int64_t previewCutDelta = m_preview.backend->positionMs() - programPositionBeforeCut;
    const bool cutPreservedBothRuntimes = cutCompleted &&
        m_program.backend->nativeSource() == previewBeforeCut && m_preview.backend->nativeSource() == programBeforeCut &&
        std::abs(programCutDelta) <= 250 && std::abs(previewCutDelta) <= 250;
    const bool cutFrozenFrameMatchesClock = cutCompleted && !m_previewTransportStarted &&
        m_stagedPreviewSnapshot.sourceId == m_previewSourceId &&
        m_stagedPreviewFrameSourceId == m_previewSourceId && !m_stagedPreviewFrame.isNull() &&
        m_preview.videoStack->currentWidget() == m_preview.stagedFrameLabel;
    LOG_INFO("OBS cue-only smoke: CUT clock deltas PGM={} ms PVW={} ms.", programCutDelta, previewCutDelta);
    obs_source_t* previewBeforeFade = m_preview.backend->nativeSource();
    obs_source_t* programBeforeFade = m_program.backend->nativeSource();
    const bool fadePreservedRuntime = previewBeforeFade && fadePreviewToProgram() &&
        m_program.backend->nativeSource() == previewBeforeFade;
    waitForFrames(1100);
    const bool fadeFrozenFrameMatchesClock = !m_fadeActive && programBeforeFade &&
        m_preview.backend->nativeSource() == programBeforeFade && !m_previewTransportStarted &&
        m_stagedPreviewSnapshot.sourceId == m_previewSourceId &&
        m_stagedPreviewFrameSourceId == m_previewSourceId && !m_stagedPreviewFrame.isNull() &&
        m_preview.videoStack->currentWidget() == m_preview.stagedFrameLabel;

    auto cachedRuntime = std::make_unique<ObsPlaybackBackend>(m_context);
    cachedRuntime->setAudioOutputEnabled(false);
    bool cachedRuntimeRestoredWithoutSeek = false;
    if (cachedRuntime->open(*first, true) && waitForPaused(*cachedRuntime)) {
        cachedRuntime->seekMs(12345);
        waitForFrames(150);
        cachedRuntime->enforcePendingPause();
        PlaybackSnapshot cachedSnapshot;
        cachedSnapshot.sourceId = firstId;
        cachedSnapshot.positionMs = cachedRuntime->positionMs();
        cachedSnapshot.durationMs = cachedRuntime->durationMs();
        cachedSnapshot.looping = cachedRuntime->isLooping();
        cachedSnapshot.valid = true;
        const QImage cachedFrame = captureBackendStill(*cachedRuntime);
        if (!cachedFrame.isNull()) showSourceThumbnail(firstId, cachedFrame, cachedSnapshot, true);
        obs_source_t* cachedNativeSource = cachedRuntime->nativeSource();
        cachePausedRuntime(firstId, std::move(cachedRuntime));
        stagePreviewSnapshot(cachedSnapshot);
        cachedRuntimeRestoredWithoutSeek = m_preview.backend->nativeSource() == cachedNativeSource &&
            m_previewRuntimeMatchesStagedFrame && !m_previewTransportStarted &&
            std::abs(m_preview.backend->positionMs() - cachedSnapshot.positionMs) <= 100;
    }
    bool pausedSeekRenderedWithoutAutoplay = false;
    if (cachedRuntimeRestoredWithoutSeek && m_stagedPreviewSnapshot.durationMs > 10000) {
        const int64_t seekTarget = std::min<int64_t>(
            m_stagedPreviewSnapshot.durationMs - 1000, m_stagedPreviewSnapshot.positionMs + 7000);
        requestStagedPreviewSeek(seekTarget);
        waitForFrames(350);
        pausedSeekRenderedWithoutAutoplay = m_stagedPreviewSnapshot.positionMs == seekTarget &&
            m_stagedPreviewFrameSourceId == firstId && !m_stagedPreviewFrame.isNull() &&
            m_previewRuntimeMatchesStagedFrame && !m_previewTransportStarted &&
            m_preview.backend->state() == ObsPlaybackState::Paused &&
            m_preview.videoStack->currentWidget() == m_preview.stagedFrameLabel;
    }
    bool replayAfterEndedWithoutRestage = false;
    if (pausedSeekRenderedWithoutAutoplay && m_preview.backend->durationMs() > 1000) {
        const int64_t duration = m_preview.backend->durationMs();
        m_preview.backend->seekMs(duration - 100);
        m_preview.backend->play();
        bool reachedEnd = false;
        for (int attempt = 0; attempt < 480; ++attempt) {
            if (m_preview.backend->hasEnded() || m_preview.backend->state() == ObsPlaybackState::Ended) {
                reachedEnd = true;
                break;
            }
            waitForFrames(25);
        }
        if (reachedEnd) {
            m_preview.backend->play();
            const bool restarted = waitForPlaying(*m_preview.backend);
            waitForFrames(120);
            replayAfterEndedWithoutRestage = restarted && m_preview.backend->positionMs() < 3000;
        }
    }
    updateMonitorLayout();
    waitForFrames(50);
    const QSize previewVideoSize = m_preview.videoContainer->size();
    const QSize programVideoSize = m_program.videoContainer->size();
    const auto isSixteenByNine = [](const QSize& size) {
        return size.height() > 0 &&
            std::abs(static_cast<double>(size.width()) / size.height() - 16.0 / 9.0) <= 0.03;
    };
    const bool balancedMonitorLayout =
        std::abs(previewVideoSize.width() - programVideoSize.width()) <= 2 &&
        previewVideoSize.height() == programVideoSize.height() &&
        isSixteenByNine(previewVideoSize) && isSixteenByNine(programVideoSize);
    LOG_INFO("OBS cue-only smoke: monitor layout PVW={}x{} PGM={}x{} balanced={}.",
             previewVideoSize.width(), previewVideoSize.height(),
             programVideoSize.width(), programVideoSize.height(), balancedMonitorLayout);
    LOG_INFO("OBS cue-only smoke: paused source runtime restored without seek={}.",
             cachedRuntimeRestoredWithoutSeek);
    LOG_INFO("OBS cue-only smoke: paused PVW seek rendered without autoplay={}.",
             pausedSeekRenderedWithoutAutoplay);
    LOG_INFO("OBS cue-only smoke: replay after ENDED without thumbnail restage={}.",
             replayAfterEndedWithoutRestage);
    LOG_INFO("OBS cue-only smoke: firstStaticCue={} secondStaticCue={} transition={} explicitPlay={} runtimeIdentity={} nonZeroCue={} cutIdentity={} cutFrame={} fadeIdentity={} fadeFrame={}.",
             firstCueOnly, secondCueOnly, transitionOpenedProgram, explicitPlayOpenedDecoder,
             runtimeTransferredWithoutRecreate, nonZeroProgramCueReached,
             cutPreservedBothRuntimes, cutFrozenFrameMatchesClock,
             fadePreservedRuntime, fadeFrozenFrameMatchesClock);
    LOG_INFO("OBS cue-only smoke: hidden preload native frame={}x{}.", pausedSourceWidth, pausedSourceHeight);
    return firstCueOnly && secondCueOnly && thumbnailSnapshotAtomic &&
        transitionOpenedProgram && explicitPlayOpenedDecoder &&
        runtimeTransferredWithoutRecreate && nonZeroProgramCueReached &&
        cutPreservedBothRuntimes && cutFrozenFrameMatchesClock &&
        fadePreservedRuntime && fadeFrozenFrameMatchesClock && cachedRuntimeRestoredWithoutSeek &&
        pausedSeekRenderedWithoutAutoplay && replayAfterEndedWithoutRestage &&
        balancedMonitorLayout;
}

bool ObsDualMediaTestWindow::runRtspSmokeTest() {
    if (!m_sourceCatalog || !m_preview.backend || !m_program.backend) return false;

    setLayoutMode(LayoutMode::Single);
    QApplication::processEvents();

    const uint64_t rtspId = m_sourceCatalog->addRtsp("rtsp://127.0.0.1:8554/smoke-test", "RTSP Smoke");
    const auto source = m_sourceCatalog->find(rtspId);
    if (!source) return false;

    stagePreviewSource(*source);
    QApplication::processEvents();
    const bool previewLiveOk = m_previewSourceId == rtspId &&
        m_preview.backend && m_preview.backend->isOpen() &&
        m_preview.backend->isLiveInput() &&
        m_previewTransportStarted &&
        m_preview.videoStack && m_preview.videoStack->currentWidget() == m_preview.videoSurface &&
        m_preview.thumbnailCaptureEnabled.load() &&
        m_preview.thumbnailCaptureContinuous.load();

    obs_source_t* singleNative = m_preview.backend ? m_preview.backend->nativeSource() : nullptr;
    const bool singlePromoted = singleNative && promotePreviewToProgram("CUT") &&
        m_programSourceId == rtspId &&
        m_program.backend && m_program.backend->isOpen() &&
        m_program.backend->nativeSource() == singleNative &&
        m_program.backend->isAudioOutputEnabled();

    setLayoutMode(LayoutMode::Triple);
    updateMonitorLayout();
    {
        QEventLoop loop;
        QTimer::singleShot(50, &loop, &QEventLoop::quit);
        loop.exec();
    }
    QApplication::processEvents();
    const QRect pvwRect = m_preview.videoContainer ? m_preview.videoContainer->geometry() : QRect();
    const QRect pgmRect = m_program.videoContainer ? m_program.videoContainer->geometry() : QRect();
    const QSize pvwPanelSize = m_previewPanel ? m_previewPanel->size() : QSize();
    const QSize pgmPanelSize = m_programPanel ? m_programPanel->size() : QSize();
    const auto isSixteenByNine = [](const QSize& size) {
        return size.height() > 0 &&
            std::abs(static_cast<double>(size.width()) / size.height() - 16.0 / 9.0) <= 0.03;
    };
    const int pgmBottomGap = pgmPanelSize.height() - (pgmRect.y() + pgmRect.height());
    const bool tripleLayoutOk =
        pgmRect.y() == pvwRect.y() &&
        pgmRect.height() == pvwRect.height() + 41 &&
        pgmBottomGap == 5 &&
        isSixteenByNine(pvwRect.size()) &&
        isSixteenByNine(pgmRect.size());
    LOG_INFO("OBS RTSP smoke: triple layout PVW={}x{}@y={} (panel {}x{}) PGM={}x{}@y={} (panel {}x{}, bottomGap={}) ok={}.",
             pvwRect.width(), pvwRect.height(), pvwRect.y(), pvwPanelSize.width(), pvwPanelSize.height(),
             pgmRect.width(), pgmRect.height(), pgmRect.y(), pgmPanelSize.width(), pgmPanelSize.height(),
             pgmBottomGap, tripleLayoutOk);

    const auto tripleSource = m_sourceCatalog->find(rtspId);
    if (!tripleSource) return false;
    stagePreviewSource(*tripleSource);
    QApplication::processEvents();
    obs_source_t* triplePreviewNative = m_preview.backend ? m_preview.backend->nativeSource() : nullptr;
    const bool triplePromoted = triplePreviewNative && promotePreviewToZone(1, "CUT") &&
        m_tripleZones[1].sourceId == rtspId &&
        m_tripleZones[1].activeBackend && m_tripleZones[1].activeBackend->isOpen() &&
        m_tripleZones[1].activeBackend->nativeSource() == triplePreviewNative &&
        m_tripleZones[1].pendingBackend == nullptr;

    const bool updated = m_sourceCatalog->updateRtsp(rtspId, "rtsps://127.0.0.1:8555/smoke-test-2", "RTSP Smoke Updated");
    retryCatalogSource(rtspId);
    QApplication::processEvents();
    const bool retriedInTriple = updated &&
        m_tripleZones[1].sourceId == rtspId &&
        m_tripleZones[1].activeBackend && m_tripleZones[1].activeBackend->isOpen() &&
        m_tripleZones[1].activeBackend->nativeSource() != triplePreviewNative &&
        m_tripleZones[1].activeBackend->mediaPath() == std::filesystem::path("rtsps://127.0.0.1:8555/smoke-test-2");

    LOG_INFO("OBS RTSP smoke: previewLive={} singlePromoted={} tripleLayout={} triplePromoted={} retriedInTriple={}.",
             previewLiveOk, singlePromoted, tripleLayoutOk, triplePromoted, retriedInTriple);
    return previewLiveOk && singlePromoted && tripleLayoutOk && triplePromoted && retriedInTriple;
}

bool ObsDualMediaTestWindow::runYouTubeSmokeTest() {
    if (!m_sourceCatalog || !m_preview.backend || !m_program.backend) return false;
    m_workspaceStateStore.reset();
    if (m_mediaOptimizerService) m_mediaOptimizerService->cancelAll();
    ObsThumbnailService::instance().cancelPendingAndWait();

    const QString ytDlpExe = ObsYouTubeService::findYtDlpExecutable();
    const QString ffmpegExe = ObsYouTubeService::findFfmpegExecutable();
    const QString pyExe = ObsYouTubeService::findPythonWorkerExecutable();
    const QString workerPy = ObsYouTubeService::findWorkerScriptPath();
    const bool toolsFound = (!ytDlpExe.isEmpty() || (!pyExe.isEmpty() && !workerPy.isEmpty())) &&
        !ffmpegExe.isEmpty() && QFileInfo::exists(ffmpegExe);
    const bool urlCheck = ObsYouTubeService::isValidYouTubeUrl(QStringLiteral("https://www.youtube.com/watch?v=dQw4w9WgXcQ")) &&
        ObsYouTubeService::extractVideoId(QStringLiteral("https://youtu.be/dQw4w9WgXcQ")) == QStringLiteral("dQw4w9WgXcQ") &&
        ObsYouTubeService::extractVideoId(QStringLiteral("https://www.youtube.com/live/abcDEF12345")) == QStringLiteral("abcDEF12345") &&
        ObsYouTubeService::normalizeYouTubeUrl(QStringLiteral("https://www.youtube.com/watch?v=9reHHKjehtI&list=RD9reHHKjehtI&start_radio=1")) ==
            QStringLiteral("https://www.youtube.com/watch?v=9reHHKjehtI") &&
        !ObsYouTubeService::isValidYouTubeUrl(QStringLiteral("https://example.com/video.mp4"));
    if (!toolsFound || !urlCheck) {
        LOG_ERROR("OBS YouTube smoke: toolsFound={} urlCheck={} ytDlp='{}' ffmpeg='{}'.",
                  toolsFound, urlCheck, ytDlpExe.toUtf8().constData(), ffmpegExe.toUtf8().constData());
        return false;
    }

    const std::filesystem::path cacheDir = youtubeCacheDir();
    std::error_code ec;
    std::filesystem::create_directories(cacheDir, ec);
    const std::filesystem::path sampleMp4 = cacheDir / "smoke_test_yt_1080p.mp4";
    std::filesystem::remove(sampleMp4, ec);

    QProcess genProc;
    genProc.start(ffmpegExe, {
        QStringLiteral("-y"),
        QStringLiteral("-f"), QStringLiteral("lavfi"),
        QStringLiteral("-i"), QStringLiteral("color=c=blue:s=320x180:d=1:r=30"),
        QStringLiteral("-f"), QStringLiteral("lavfi"),
        QStringLiteral("-i"), QStringLiteral("sine=frequency=440:duration=1"),
        QStringLiteral("-c:v"), QStringLiteral("libx264"),
        QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"),
        QStringLiteral("-c:a"), QStringLiteral("aac"),
        QString::fromStdWString(sampleMp4.wstring())
    });
    const bool generatedOk = genProc.waitForStarted(5000) && genProc.waitForFinished(15000) &&
        genProc.exitCode() == 0 && std::filesystem::is_regular_file(sampleMp4);
    if (!generatedOk) {
        LOG_ERROR("OBS YouTube smoke: failed to generate cached MP4 via ffmpeg: {}",
                  genProc.readAllStandardError().toStdString());
        return false;
    }

    setLayoutMode(LayoutMode::Single);
    QApplication::processEvents();

    const uint64_t vodId = m_sourceCatalog->addYouTube(
        "https://www.youtube.com/watch?v=smokeTestVod",
        "YouTube VOD Smoke", 1080, sampleMp4, false, {});
    const auto vodSource = m_sourceCatalog->find(vodId);
    if (!vodSource || !obsCatalogSourceHasTimeline(*vodSource) || !isYouTubeSourceReady(*vodSource)) {
        std::filesystem::remove(sampleMp4, ec);
        return false;
    }

    stagePreviewSource(*vodSource);
    QApplication::processEvents();
    const bool singlePromoted = promoteSourceDirectlyToMain(vodId, "YouTube Smoke Main") &&
        m_programSourceId == vodId &&
        m_program.backend && m_program.backend->isOpen() &&
        m_program.backend->isLooping() &&
        m_program.backend->isAudioOutputEnabled();

    setLayoutMode(LayoutMode::Triple);
    QApplication::processEvents();
    const bool queuedTriple = promoteSourceDirectlyToMain(vodId, "YouTube Smoke Main");
    const auto tripleDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (queuedTriple && m_tripleZones[1].sourceId != vodId &&
           std::chrono::steady_clock::now() < tripleDeadline) {
        QApplication::processEvents();
        commitPendingZoneSwaps();
        QThread::msleep(15);
    }
    const bool tripleMainPromoted = queuedTriple &&
        m_tripleZones[1].sourceId == vodId &&
        m_tripleZones[1].looping &&
        m_tripleZones[1].activeBackend && m_tripleZones[1].activeBackend->isOpen() &&
        m_tripleZones[1].activeBackend->isLooping();

    const uint64_t liveId = m_sourceCatalog->addYouTube(
        "https://www.youtube.com/live/smokeTestLive",
        "YouTube Live Smoke", 1080, {}, true, "rtsp://127.0.0.1:8554/yt-live-smoke");
    const auto liveSource = m_sourceCatalog->find(liveId);
    const bool liveMetaOk = liveSource && !obsCatalogSourceHasTimeline(*liveSource) && isYouTubeSourceReady(*liveSource);
    bool tripleLivePromoted = false;
    if (liveMetaOk) {
        stagePreviewSource(*liveSource);
        QApplication::processEvents();
        tripleLivePromoted = m_previewSourceId == liveId &&
            m_preview.backend && m_preview.backend->isLiveInput() &&
            promoteSourceDirectlyToMain(liveId, "YouTube Live Smoke") &&
            m_tripleZones[1].sourceId == liveId &&
            !m_tripleZones[1].looping &&
            m_tripleZones[1].activeBackend && m_tripleZones[1].activeBackend->isOpen() &&
            m_tripleZones[1].activeBackend->isLiveInput();
    }

    const uint64_t fastStreamId = m_sourceCatalog->addYouTube(
        "https://www.youtube.com/watch?v=smokeFastStream",
        "YouTube Fast Stream Smoke", 1080, {}, false, {},
        "http://127.0.0.1:9/stream/smokeFastStream_1080p.mkv");
    const auto fastStreamSrc = m_sourceCatalog->find(fastStreamId);
    const bool fastStreamMetaOk = fastStreamSrc &&
        isYouTubeSourceReady(*fastStreamSrc) &&
        isYouTubeStreamingOnly(*fastStreamSrc) &&
        !obsCatalogSourceHasTimeline(*fastStreamSrc);

    // Release OBS decoders before deleting temp file.
    if (m_program.backend) m_program.backend->close();
    if (m_preview.backend) m_preview.backend->close();
    for (auto& zone : m_tripleZones) {
        if (zone.activeBackend) zone.activeBackend->close();
    }
    std::filesystem::remove(sampleMp4, ec);

    LOG_INFO("OBS YouTube smoke: toolsFound={} urlCheck={} singlePromoted={} tripleMainPromoted={} liveMetaOk={} tripleLivePromoted={} fastStreamMetaOk={}.",
             toolsFound, urlCheck, singlePromoted, tripleMainPromoted, liveMetaOk, tripleLivePromoted, fastStreamMetaOk);
    return toolsFound && urlCheck && singlePromoted && tripleMainPromoted && liveMetaOk && tripleLivePromoted && fastStreamMetaOk;
}

bool ObsDualMediaTestWindow::runOptimizeSmokeTest() {
    if (!m_sourceCatalog || !m_mediaOptimizerService) return false;
    m_workspaceStateStore.reset();
    m_mediaOptimizerService->cancelAll();
    ObsThumbnailService::instance().cancelPendingAndWait();

    const bool sizeMathOk =
        ObsMediaOptimizerService::computeFullHdTargetSize(3840, 2160) == QSize(1920, 1080) &&
        ObsMediaOptimizerService::computeFullHdTargetSize(2160, 3840) == QSize(1080, 1920) &&
        ObsMediaOptimizerService::computeFullHdTargetSize(4000, 3000) == QSize(1440, 1080) &&
        ObsMediaOptimizerService::computeFullHdTargetSize(1920, 1080) == QSize(1920, 1080);

    const QString ffmpegExe = ObsYouTubeService::findFfmpegExecutable();
    if (!sizeMathOk || ffmpegExe.isEmpty()) {
        LOG_ERROR("OBS optimize smoke: sizeMathOk={} ffmpegExe='{}'.", sizeMathOk, ffmpegExe.toUtf8().constData());
        return false;
    }

    const std::filesystem::path cacheDir = mediaOptimizeCacheDir();
    std::error_code ec;
    std::filesystem::create_directories(cacheDir, ec);

    const std::filesystem::path largeImgPath = cacheDir / "smoke_4k_image.png";
    const std::filesystem::path largeMovPath = cacheDir / "smoke_4k_video.mov";
    std::filesystem::remove(largeImgPath, ec);
    std::filesystem::remove(largeMovPath, ec);

    QImage bigImg(3840, 2160, QImage::Format_RGB32);
    bigImg.fill(QColor(25, 110, 200));
    const bool imgSaved = bigImg.save(QString::fromStdWString(largeImgPath.wstring()), "PNG");

    QProcess genProc;
    genProc.start(ffmpegExe, {
        QStringLiteral("-y"),
        QStringLiteral("-f"), QStringLiteral("lavfi"),
        QStringLiteral("-i"), QStringLiteral("color=c=green:s=3840x2160:d=1:r=30"),
        QStringLiteral("-c:v"), QStringLiteral("libx264"),
        QStringLiteral("-preset"), QStringLiteral("ultrafast"),
        QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"),
        QString::fromStdWString(largeMovPath.wstring())
    });
    const bool movSaved = genProc.waitForStarted(5000) && genProc.waitForFinished(25000) &&
        genProc.exitCode() == 0 && std::filesystem::is_regular_file(largeMovPath);
    if (!imgSaved || !movSaved) {
        std::filesystem::remove(largeImgPath, ec);
        std::filesystem::remove(largeMovPath, ec);
        LOG_ERROR("OBS optimize smoke: fixture generation failed img={} mov={}.", imgSaved, movSaved);
        return false;
    }

    const uint64_t imgId = m_sourceCatalog->add(largeImgPath);
    const uint64_t movId = m_sourceCatalog->add(largeMovPath);
    m_mediaOptimizerService->optimizeSource(imgId, largeImgPath, ObsCatalogSourceType::ImageFile, cacheDir, true);
    m_mediaOptimizerService->optimizeSource(movId, largeMovPath, ObsCatalogSourceType::VideoFile, cacheDir, true);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < deadline) {
        QApplication::processEvents();
        if (!m_mediaOptimizerService->isBusy(imgId) && !m_mediaOptimizerService->isBusy(movId)) {
            break;
        }
        QThread::msleep(20);
    }

    const auto imgSource = m_sourceCatalog->find(imgId);
    const auto movSource = m_sourceCatalog->find(movId);
    const bool imgOptimized = imgSource && !imgSource->optimizedPath.empty() &&
        std::filesystem::is_regular_file(imgSource->optimizedPath);
    const bool movOptimized = movSource && !movSource->optimizedPath.empty() &&
        std::filesystem::is_regular_file(movSource->optimizedPath);

    bool imgDimOk = false;
    if (imgOptimized) {
        const QImageReader checkReader(QString::fromStdWString(imgSource->optimizedPath.wstring()));
        const QSize sz = checkReader.size();
        imgDimOk = sz.isValid() && sz.width() == 1920 && sz.height() == 1080;
    }

    bool playbackOk = false;
    if (movOptimized) {
        setLayoutMode(LayoutMode::Single);
        QApplication::processEvents();
        stagePreviewSource(*movSource);
        QApplication::processEvents();
        playbackOk = promoteSourceDirectlyToMain(movId, "Optimize Smoke Main") &&
            m_programSourceId == movId &&
            m_program.backend && m_program.backend->isOpen() &&
            m_program.backend->mediaPath() == std::filesystem::absolute(movSource->optimizedPath);
    }

    if (m_program.backend) m_program.backend->close();
    if (m_preview.backend) m_preview.backend->close();
    clearPausedRuntimes();
    if (imgOptimized) std::filesystem::remove(imgSource->optimizedPath, ec);
    if (movOptimized) std::filesystem::remove(movSource->optimizedPath, ec);
    std::filesystem::remove(largeImgPath, ec);
    std::filesystem::remove(largeMovPath, ec);

    LOG_INFO("OBS optimize smoke: sizeMathOk={} imgOptimized={} imgDimOk={} movOptimized={} playbackOk={}.",
             sizeMathOk, imgOptimized, imgDimOk, movOptimized, playbackOk);
    return sizeMathOk && imgOptimized && imgDimOk && movOptimized && playbackOk;
}

QString ObsDualMediaTestWindow::localized(const char* vietnamese, const char* english) const {
    return QString::fromUtf8(m_language == UiLanguage::Vietnamese ? vietnamese : english);
}

QString ObsDualMediaTestWindow::localized(const QString& vietnamese, const QString& english) const {
    return m_language == UiLanguage::Vietnamese ? vietnamese : english;
}

void ObsDualMediaTestWindow::bindLocalizedProperty(QObject* object, const char* propertyName,
                                                   const char* vietnamese, const char* english) {
    if (!object || !propertyName) return;
    const QByteArray property(propertyName);
    object->setProperty(QByteArray("i18n_" + property + "_vi").constData(), QString::fromUtf8(vietnamese));
    object->setProperty(QByteArray("i18n_" + property + "_en").constData(), QString::fromUtf8(english));
    const QString value = localized(vietnamese, english);
    object->setProperty(propertyName, value);
    if (auto* menu = qobject_cast<QMenu*>(object)) {
        if (property == "title") {
            menu->setTitle(value);
            if (menu->menuAction()) menu->menuAction()->setText(value);
        }
    }
}

void ObsDualMediaTestWindow::applyLanguage() {
    const auto applyObject = [this](QObject* object) {
        if (!object) return;
        for (const QByteArray property : {QByteArray("text"), QByteArray("toolTip"),
                                          QByteArray("accessibleName"), QByteArray("windowTitle"),
                                          QByteArray("title")}) {
            const QByteArray key = "i18n_" + property +
                (m_language == UiLanguage::Vietnamese ? "_vi" : "_en");
            const QVariant value = object->property(key.constData());
            if (value.isValid()) {
                object->setProperty(property.constData(), value);
                if (auto* menu = qobject_cast<QMenu*>(object)) {
                    if (property == "title") {
                        menu->setTitle(value.toString());
                        if (menu->menuAction()) menu->menuAction()->setText(value.toString());
                    }
                }
            }
        }
    };

    applyObject(this);
    for (QObject* object : findChildren<QObject*>()) applyObject(object);

    if (m_fileMenu) {
        m_fileMenu->setTitle(localized("Tệp", "File"));
        m_fileMenu->menuAction()->setText(localized("Tệp", "File"));
    }
    if (m_inputMenu) {
        m_inputMenu->setTitle(localized("Nguồn", "Input"));
        m_inputMenu->menuAction()->setText(localized("Nguồn", "Input"));
    }
    if (m_layoutMenu) {
        m_layoutMenu->setTitle(localized("Bố cục", "Layout"));
        m_layoutMenu->menuAction()->setText(localized("Bố cục", "Layout"));
    }
    if (m_outputMenu) {
        m_outputMenu->setTitle(localized("Đầu ra", "Output"));
        m_outputMenu->menuAction()->setText(localized("Đầu ra", "Output"));
    }

    if (m_catalogThumbnailSize && m_catalogThumbnailSize->count() >= 3) {
        m_catalogThumbnailSize->setItemText(0, localized("Nhỏ", "Small"));
        m_catalogThumbnailSize->setItemText(1, localized("Vừa", "Normal"));
        m_catalogThumbnailSize->setItemText(2, localized("Lớn", "Large"));
    }
    updateSourceTypeFilterCounts();
    if (m_programRenderMode && m_programRenderMode->count() >= 2) {
        m_programRenderMode->setItemText(0, localized("Giữ tỉ lệ", "Aspect"));
        m_programRenderMode->setItemText(1, localized("Kéo giãn", "Stretch"));
    }
    if (m_layoutSingleAction) {
        m_layoutSingleAction->setText(localized("1 vùng (Single)", "1 Zone (Single)"));
    }
    if (m_layoutTripleAction) {
        m_layoutTripleAction->setText(localized("3 vùng (Triple)", "3 Zones (Triple)"));
    }
    for (auto& zone : m_tripleZones) {
        if (zone.fitCombo && zone.fitCombo->count() >= 3) {
            zone.fitCombo->setItemText(0, localized("Vừa", "Fit"));
            zone.fitCombo->setItemText(1, localized("Đầy", "Fill"));
            zone.fitCombo->setItemText(2, localized("Giãn", "Str"));
            zone.fitCombo->setToolTip(localized("Chế độ hiển thị: Vừa (Fit) / Lấp đầy (Fill) / Kéo giãn (Stretch)",
                                                "Aspect Mode: Fit / Fill / Stretch"));
        }
        if (zone.muteButton) {
            zone.muteButton->setToolTip(zone.audioMuted
                ? localized("Bật tiếng Vùng này", "Unmute Zone audio")
                : localized("Tắt tiếng Vùng này", "Mute Zone audio"));
        }
        if (zone.blackoutButton) {
            zone.blackoutButton->setToolTip(localized(
                QStringLiteral("Tắt hình (Blackout) Vùng %1").arg(zone.index + 1),
                QStringLiteral("Toggle Blackout Zone %1").arg(zone.index + 1)));
        }
        if (zone.takeButton) {
            zone.takeButton->setToolTip(localized(
                QStringLiteral("Chuyển nguồn PVW vào Vùng %1 (Phím C hoặc Click)").arg(zone.index + 1),
                QStringLiteral("Take Preview into Zone %1 (Key C or Click)").arg(zone.index + 1)));
        }
        if (zone.playPauseButton) {
            zone.playPauseButton->setToolTip(localized("Phát / Tạm dừng (Phím Enter)", "Play / Pause (Enter key)"));
        }
        if (zone.resetButton) {
            zone.resetButton->setToolTip(localized("Tua về đầu clip", "Reset to beginning"));
        }
        if (zone.loopButton) {
            zone.loopButton->setToolTip(localized("Bật/Tắt lặp lại clip (Loop)", "Toggle Loop"));
        }
    }
    updateInputToolbarPresentation();
    updateTripleDeckPresentation();

    if (m_sourceCatalog) refreshCatalogUi();
    refreshPlaylistButtonUi();
    if (m_playlistDialog) refreshPlaylistUi();
    if (m_programOutput) {
        m_programOutput->setWindowTitle(localized("MediaSwitcher - Output chương trình",
                                                  "MediaSwitcher Program Output"));
    }
    updatePanel(m_preview, QStringLiteral("PVW"));
    if (m_layoutMode == LayoutMode::Triple) updateTripleZonesUi();
    else updatePanel(m_program, QStringLiteral("PGM"));
    updateCopyrightDisplay();
    updateFullscreenUi();
    updateProcessMetrics();
}

void ObsDualMediaTestWindow::setLanguage(int index) {
    if (!m_languageSelector || index < 0) return;
    const UiLanguage requested = m_languageSelector->itemData(index).toString() == QStringLiteral("en")
        ? UiLanguage::English : UiLanguage::Vietnamese;
    if (requested == m_language) return;
    m_language = requested;
    QSettings().setValue(QStringLiteral("ui/language"),
                         m_language == UiLanguage::Vietnamese ? QStringLiteral("vi") : QStringLiteral("en"));
    applyLanguage();
    LOG_INFO("OBS UI language changed to {}.", m_language == UiLanguage::Vietnamese ? "VI" : "EN");
}

void ObsDualMediaTestWindow::closeEvent(QCloseEvent* event) {
    m_closing = true;
    if (m_timer) m_timer->stop();
    saveWorkspace();
    closePanels();
    event->accept();
}

void ObsDualMediaTestWindow::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    QTimer::singleShot(0, this, [this] {
        updateMonitorLayout();
        updateTripleDeckPresentation();
        initializeDisplay(m_preview);
        initializeDisplay(m_program);
    });
}

void ObsDualMediaTestWindow::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    updateMonitorLayout();
    updateTripleDeckPresentation();
    updateCopyrightDisplay();
    if (m_layoutRefreshQueued) return;
    m_layoutRefreshQueued = true;
    QTimer::singleShot(0, this, [this] {
        m_layoutRefreshQueued = false;
        if (m_closing) return;
        updateTripleDeckPresentation();
        resizeDisplay(m_preview);
        resizeDisplay(m_program);
        updateStagedPreviewFrame();
    });
}

void ObsDualMediaTestWindow::changeEvent(QEvent* event) {
    QWidget::changeEvent(event);
    if (event->type() != QEvent::WindowStateChange || m_closing) return;
    QTimer::singleShot(0, this, [this] {
        updateMonitorLayout();
        updateTripleDeckPresentation();
        resizeDisplay(m_preview);
        resizeDisplay(m_program);
        updateStagedPreviewFrame();
    });
}

void ObsDualMediaTestWindow::keyPressEvent(QKeyEvent* event) {
    switch (event->key()) {
    case Qt::Key_F9: toggleAlwaysOnTop(!m_alwaysOnTop); break;
    case Qt::Key_F10: toggleCompactMode(!m_compactMode); break;
    case Qt::Key_F11: toggleProgramOutputFullscreen(); break;
    case Qt::Key_Space: togglePanelPlayback(m_preview); break;
    case Qt::Key_Return:
        if (m_layoutMode == LayoutMode::Triple) toggleZonePlayback(m_activeZoneIndex);
        else togglePanelPlayback(m_program);
        break;
    case Qt::Key_C:
        if (m_layoutMode == LayoutMode::Triple) promotePreviewToZone(m_activeZoneIndex, "CUT");
        else promotePreviewToProgram("CUT");
        break;
    case Qt::Key_F:
        if (m_layoutMode == LayoutMode::Triple) promotePreviewToZone(m_activeZoneIndex, "CUT");
        else fadePreviewToProgram();
        break;
    case Qt::Key_1:
        if (m_layoutMode == LayoutMode::Triple) selectActiveZone(0);
        break;
    case Qt::Key_2:
        if (m_layoutMode == LayoutMode::Triple) selectActiveZone(1);
        break;
    case Qt::Key_3:
        if (m_layoutMode == LayoutMode::Triple) selectActiveZone(2);
        break;
    case Qt::Key_PageDown:
        if (m_playlistMode) navigatePlaylist(true, "Next");
        break;
    case Qt::Key_PageUp:
        if (m_playlistMode) navigatePlaylist(false, "Previous");
        break;
    default: QWidget::keyPressEvent(event); return;
    }
    event->accept();
}

bool ObsDualMediaTestWindow::eventFilter(QObject* watched, QEvent* event) {
    if (m_programOutput && watched == m_programOutput.get()) {
        if (event->type() == QEvent::Hide || event->type() == QEvent::Show) {
            updateFullscreenUi();
        }
    }
    for (int z = 0; z < 3; ++z) {
        auto& zone = m_tripleZones[static_cast<size_t>(z)];
        if (watched == zone.seekSlider && zone.seekSlider && zone.seekSlider->isEnabled()) {
            if (event->type() == QEvent::MouseButtonPress) {
                auto* me = static_cast<QMouseEvent*>(event);
                if (me->button() == Qt::LeftButton) {
                    selectActiveZone(z);
                    const int sliderW = std::max(1, zone.seekSlider->width());
                    const double ratio = std::clamp(static_cast<double>(me->pos().x()) / sliderW, 0.0, 1.0);
                    const int targetVal = static_cast<int>(ratio * 1000.0);
                    zone.sliderDragging = true;
                    zone.seekSlider->setValue(targetVal);
                    if (zone.activeBackend && zone.activeBackend->isOpen() && zone.activeBackend->supportsTransport()) {
                        const int64_t dur = zone.activeBackend->durationMs();
                        if (dur > 0 && zone.timeLabel) {
                            zone.timeLabel->setText(formatTimeline(static_cast<int64_t>(dur * ratio), dur));
                        }
                    }
                    return true;
                }
            } else if (event->type() == QEvent::MouseMove) {
                auto* me = static_cast<QMouseEvent*>(event);
                if ((me->buttons() & Qt::LeftButton) && zone.sliderDragging) {
                    const int sliderW = std::max(1, zone.seekSlider->width());
                    const double ratio = std::clamp(static_cast<double>(me->pos().x()) / sliderW, 0.0, 1.0);
                    const int targetVal = static_cast<int>(ratio * 1000.0);
                    zone.seekSlider->setValue(targetVal);
                    if (zone.activeBackend && zone.activeBackend->isOpen() && zone.activeBackend->supportsTransport()) {
                        const int64_t dur = zone.activeBackend->durationMs();
                        if (dur > 0 && zone.timeLabel) {
                            zone.timeLabel->setText(formatTimeline(static_cast<int64_t>(dur * ratio), dur));
                        }
                    }
                    return true;
                }
            } else if (event->type() == QEvent::MouseButtonRelease) {
                auto* me = static_cast<QMouseEvent*>(event);
                if (me->button() == Qt::LeftButton && zone.sliderDragging) {
                    zone.sliderDragging = false;
                    if (zone.activeBackend && zone.activeBackend->isOpen() && zone.activeBackend->supportsTransport()) {
                        const int64_t dur = zone.activeBackend->durationMs();
                        if (dur > 0) {
                            zone.activeBackend->seekMs(dur * zone.seekSlider->value() / 1000);
                        }
                    }
                    return true;
                }
            }
        }
    }
    if (event->type() == QEvent::MouseButtonPress) {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() == Qt::LeftButton) {
            for (int z = 0; z < 3; ++z) {
                const auto& zone = m_tripleZones[static_cast<size_t>(z)];
                if (watched == zone.cardWidget ||
                    watched == zone.sourceSlotWidget ||
                    watched == zone.zoneTagBadge ||
                    watched == zone.infoLabel ||
                    watched == zone.resolutionBadge ||
                    watched == zone.sourceTypeIcon ||
                    watched == zone.timeLabel) {
                    selectActiveZone(z);
                    return true;
                }
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

void ObsDualMediaTestWindow::draw(void* parameter, uint32_t width, uint32_t height) {
    auto* panel = static_cast<Panel*>(parameter);
    if (!panel || !panel->owner) return;
    if (panel == &panel->owner->m_program && panel->owner->m_layoutMode == LayoutMode::Triple) {
        panel->owner->renderProgramCanvas(width, height, true);
        return;
    }
    if (!panel->backend) return;
    panel->backend->render(width, height);
    captureSourceThumbnail(*panel);
}

void ObsDualMediaTestWindow::captureSourceThumbnail(Panel& panel) {
    constexpr uint32_t thumbnailWidth = 320;
    constexpr uint32_t thumbnailHeight = 180;
    // Capture first 3 frames immediately to fill the async GPU staging ring, then
    // throttle continuous live tile readbacks to ~5-6 FPS to avoid saturating Qt GUI.
    constexpr uint32_t continuousStrideFrames = 10;

    if (!panel.owner || !panel.thumbnailCaptureEnabled.load() || panel.thumbnailUpdatePending.load() ||
        !panel.backend || !panel.backend->isOpen() || !panel.backend->hasVideoFrame()) return;
    const uint32_t frameNum = panel.thumbnailFrameCounter.fetch_add(1) + 1U;
    const uint32_t activeStride = (panel.thumbnailStagedFrameCount.load() >= 3U && panel.thumbnailCaptureContinuous.load())
        ? continuousStrideFrames
        : 1U;
    if (frameNum % activeStride != 0) return;

    if (!panel.thumbnailTexrender) {
        panel.thumbnailTexrender = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
        panel.thumbnailStages[0] = gs_stagesurface_create(thumbnailWidth, thumbnailHeight, GS_BGRA);
        panel.thumbnailStages[1] = gs_stagesurface_create(thumbnailWidth, thumbnailHeight, GS_BGRA);
        panel.thumbnailStages[2] = gs_stagesurface_create(thumbnailWidth, thumbnailHeight, GS_BGRA);
        if (!panel.thumbnailTexrender || !panel.thumbnailStages[0] || !panel.thumbnailStages[1] || !panel.thumbnailStages[2]) {
            LOG_ERROR("OBS thumbnail: Failed to allocate frame capture textures.");
            return;
        }
        LOG_INFO("OBS thumbnail: GPU frame tap initialized at {}x{}.", thumbnailWidth, thumbnailHeight);
    }

    // gs_texrender is single-use until reset.  Without this call only the
    // first capture can begin and every later live thumbnail frame is dropped.
    gs_texrender_reset(panel.thumbnailTexrender);
    if (!gs_texrender_begin(panel.thumbnailTexrender, thumbnailWidth, thumbnailHeight)) return;
    const vec4 black{};
    gs_clear(GS_CLEAR_COLOR, &black, 0.0f, 0);
    panel.backend->renderAspectFit(thumbnailWidth, thumbnailHeight);
    gs_texrender_end(panel.thumbnailTexrender);

    gs_texture_t* texture = gs_texrender_get_texture(panel.thumbnailTexrender);
    if (!texture) return;
    const uint32_t writeStage = panel.thumbnailWriteStage;
    gs_stage_texture(panel.thumbnailStages[writeStage], texture);
    // Timestamp the same GPU-ring slot as the pixels. Reading position later
    // on the UI thread pairs a newer playhead with an older staged frame.
    panel.thumbnailStagePositionMs[writeStage] = panel.backend->positionMs();
    panel.thumbnailStageDurationMs[writeStage] = panel.backend->durationMs();
    panel.thumbnailStageLooping[writeStage] = panel.backend->isLooping();
    const uint32_t stagedFrameCount = panel.thumbnailStagedFrameCount.fetch_add(1) + 1U;

    // Do not map a staging surface until every slot in the asynchronous ring
    // has received a frame.  Mapping an untouched slot can produce a black
    // first thumbnail, especially for still images captured only once.
    if (stagedFrameCount < 3U) {
        panel.thumbnailWriteStage = (panel.thumbnailWriteStage + 1U) % 3U;
        return;
    }

    // D3D11 staging reads are asynchronous.  Keep two full render intervals
    // between stage and map so the UI never blocks waiting for the GPU.
    const uint32_t readyStage = (panel.thumbnailWriteStage + 1U) % 3U;
    uint8_t* data = nullptr;
    uint32_t lineSize = 0;
    if (gs_stagesurface_map(panel.thumbnailStages[readyStage], &data, &lineSize)) {
        QImage frame(static_cast<int>(thumbnailWidth), static_cast<int>(thumbnailHeight), QImage::Format_ARGB32);
        for (uint32_t row = 0; row < thumbnailHeight; ++row) {
            std::memcpy(frame.scanLine(static_cast<int>(row)), data + static_cast<size_t>(row) * lineSize,
                        static_cast<size_t>(thumbnailWidth) * 4U);
        }
        gs_stagesurface_unmap(panel.thumbnailStages[readyStage]);
        const uint64_t sourceId = panel.thumbnailSourceId.load();
        const uint64_t generation = panel.thumbnailGeneration.load();
        const int64_t positionMs = panel.thumbnailStagePositionMs[readyStage];
        const int64_t durationMs = panel.thumbnailStageDurationMs[readyStage];
        const bool looping = panel.thumbnailStageLooping[readyStage];
        if (!panel.thumbnailUpdatePending.exchange(true)) {
            QMetaObject::invokeMethod(panel.owner,
                [owner = panel.owner, panelPtr = &panel, sourceId, generation, positionMs, durationMs, looping,
                 frame = std::move(frame)]() mutable {
                    if (panelPtr->thumbnailGeneration.load() != generation ||
                        panelPtr->thumbnailSourceId.load() != sourceId) {
                        panelPtr->thumbnailUpdatePending.store(false);
                        return;
                    }
                    if (!owner->m_closing) {
                        PlaybackSnapshot snapshot;
                        snapshot.sourceId = sourceId;
                        snapshot.positionMs = positionMs;
                        snapshot.durationMs = durationMs;
                        snapshot.looping = looping;
                        snapshot.valid = sourceId != 0 && owner->isCatalogSourceAvailable(sourceId);
                        owner->showSourceThumbnail(sourceId, frame, snapshot, true);
                    }
                    panelPtr->thumbnailUpdatePending.store(false);
                    if (!panelPtr->thumbnailCaptureContinuous.load()) {
                        panelPtr->thumbnailCaptureEnabled.store(false);
                    }
                }, Qt::QueuedConnection);
        }
    }
    panel.thumbnailWriteStage = (panel.thumbnailWriteStage + 1U) % 3U;
}

QImage ObsDualMediaTestWindow::captureBackendStill(const ObsPlaybackBackend& backend) const {
    constexpr uint32_t captureWidth = 1280;
    constexpr uint32_t captureHeight = 720;
    if (!backend.isOpen() || !backend.nativeSource()) return {};

    QImage image;
    obs_enter_graphics();
    gs_texrender_t* texrender = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
    gs_stagesurf_t* stage = gs_stagesurface_create(captureWidth, captureHeight, GS_BGRA);
    if (texrender && stage && gs_texrender_begin(texrender, captureWidth, captureHeight)) {
        const vec4 black{};
        gs_clear(GS_CLEAR_COLOR, &black, 0.0f, 0);
        backend.renderAspectFit(captureWidth, captureHeight);
        gs_texrender_end(texrender);
        if (gs_texture_t* texture = gs_texrender_get_texture(texrender)) {
            // This readback intentionally synchronizes once at the transition
            // boundary. Unlike the live thumbnail ring, PVW must receive the
            // exact frame that was visible on PGM with the captured timestamp.
            gs_stage_texture(stage, texture);
            gs_flush();
            uint8_t* mappedData = nullptr;
            uint32_t lineSize = 0;
            if (gs_stagesurface_map(stage, &mappedData, &lineSize)) {
                image = QImage(static_cast<int>(captureWidth), static_cast<int>(captureHeight),
                               QImage::Format_ARGB32);
                for (uint32_t row = 0; row < captureHeight; ++row) {
                    std::memcpy(image.scanLine(static_cast<int>(row)),
                                mappedData + static_cast<size_t>(row) * lineSize,
                                static_cast<size_t>(captureWidth) * 4U);
                }
                gs_stagesurface_unmap(stage);
            }
        }
    }
    if (stage) gs_stagesurface_destroy(stage);
    if (texrender) gs_texrender_destroy(texrender);
    obs_leave_graphics();
    return image;
}

QWidget* ObsDualMediaTestWindow::createPanel(Panel& panel, const QString& title, const QString& color) {
    panel.owner = this;
    auto* group = new QWidget(this);
    group->setObjectName(QStringLiteral("monitorPanel"));
    group->setStyleSheet(QStringLiteral("#monitorPanel { background: #11161b; border: 0; }"));
    auto* layout = new QVBoxLayout(group);
    layout->setContentsMargins(5, 5, 5, 5);
    layout->setSpacing(5);

    auto* header = new QWidget(group);
    header->setObjectName(QStringLiteral("monitorHeader"));
    header->setFixedHeight(26);
    header->setStyleSheet(QStringLiteral("#monitorHeader { background: %1; border: 0; }").arg(color));
    auto* headerLayout = new QHBoxLayout(header);
    headerLayout->setContentsMargins(7, 0, 6, 0);
    panel.sourceLabel = new QLabel(title, header);
    bindLocalizedProperty(panel.sourceLabel, "text",
                          &panel == &m_preview ? "XEM TRƯỚC (PVW) - TẠM DỪNG" : "CHƯƠNG TRÌNH (PGM) - ÂM THANH TRỰC TIẾP",
                          &panel == &m_preview ? "PREVIEW (PVW) - PAUSED" : "PROGRAM (PGM) - LIVE AUDIO");
    panel.sourceLabel->setStyleSheet(QStringLiteral("color: #f1f6f8; font-weight: bold; border: 0;"));
    panel.sourceLabel->setMinimumWidth(0);
    panel.sourceLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    headerLayout->addWidget(panel.sourceLabel, 1);
    layout->addWidget(header);

    panel.videoContainer = new QWidget(group);
    panel.videoStack = new QStackedLayout(panel.videoContainer);
    panel.videoStack->setContentsMargins(0, 0, 0, 0);
    panel.videoSurface = new QWidget(panel.videoContainer);
    panel.videoSurface->setAttribute(Qt::WA_NativeWindow);
    panel.videoSurface->setStyleSheet(QStringLiteral("background: black;"));
    panel.stagedFrameLabel = new QLabel(panel.videoContainer);
    panel.stagedFrameLabel->setAlignment(Qt::AlignCenter);
    panel.stagedFrameLabel->setStyleSheet(QStringLiteral("background: black; color: #9AA4B2;"));
    panel.stagedFrameLabel->clear();
    // QLabel normally contributes its pixmap size to sizeHint(). A 1280x720
    // PVW still could therefore steal width from PGM and squeeze the live
    // monitor. Ignore that intrinsic size; the switcher layout owns geometry.
    panel.stagedFrameLabel->setMinimumSize(0, 0);
    panel.videoStack->addWidget(panel.stagedFrameLabel);
    panel.videoStack->addWidget(panel.videoSurface);
    panel.videoContainer->setMinimumSize(0, 0);
    panel.videoContainer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    panel.videoSurface->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    panel.stagedFrameLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    layout->addWidget(panel.videoContainer, 1);

    auto* controlsWidget = new QWidget(group);
    panel.controlsWidget = controlsWidget;
    controlsWidget->setObjectName(QStringLiteral("monitorControls"));
    controlsWidget->setAttribute(Qt::WA_NativeWindow);
    controlsWidget->setAttribute(Qt::WA_AlwaysStackOnTop);
    controlsWidget->setFixedHeight(36);
    controlsWidget->setStyleSheet(QStringLiteral("#monitorControls { background: #11161b; border: 0; }"));
    auto* controls = new QHBoxLayout(controlsWidget);
    controls->setContentsMargins(0, 3, 0, 3);
    controls->setSpacing(4);
    panel.playPauseButton = new QPushButton(group);
    panel.playPauseButton->setFixedSize(28, 26);
    panel.playPauseButton->setIcon(group->style()->standardIcon(QStyle::SP_MediaPlay));
    panel.playPauseButton->setToolTip(QStringLiteral("Phát PVW/PGM"));
    bindLocalizedProperty(panel.playPauseButton, "toolTip", "Phát/Tạm dừng", "Play/Pause");
    panel.loopButton = new QPushButton(group);
    panel.loopButton->setFixedSize(28, 26);
    panel.loopButton->setIcon(group->style()->standardIcon(QStyle::SP_BrowserReload));
    panel.loopButton->setToolTip(QStringLiteral("Bật/tắt lặp lại"));
    bindLocalizedProperty(panel.loopButton, "toolTip", "Bật/tắt lặp lại", "Toggle loop");
    panel.loopButton->setProperty("loopActive", false);
    panel.resetButton = new QPushButton(group);
    panel.resetButton->setFixedSize(28, 26);
    panel.resetButton->setIcon(group->style()->standardIcon(QStyle::SP_MediaSkipBackward));
    panel.resetButton->setToolTip(QStringLiteral("Reset về đầu"));
    bindLocalizedProperty(panel.resetButton, "toolTip", "Đặt lại về đầu", "Reset to start");
    panel.seekBackButton = new QPushButton(group);
    panel.seekBackButton->setFixedSize(28, 26);
    panel.seekBackButton->setIcon(group->style()->standardIcon(QStyle::SP_MediaSeekBackward));
    panel.seekBackButton->setToolTip(QStringLiteral("Lùi 10 giây"));
    bindLocalizedProperty(panel.seekBackButton, "toolTip", "Lùi 10 giây", "Seek back 10 seconds");
    panel.seekForwardButton = new QPushButton(group);
    panel.seekForwardButton->setFixedSize(28, 26);
    panel.seekForwardButton->setIcon(group->style()->standardIcon(QStyle::SP_MediaSeekForward));
    panel.seekForwardButton->setToolTip(QStringLiteral("Tới 10 giây"));
    bindLocalizedProperty(panel.seekForwardButton, "toolTip", "Tiến 10 giây", "Seek forward 10 seconds");
    panel.seekSlider = new QSlider(Qt::Horizontal, group);
    panel.seekSlider->setRange(0, 1000);
    panel.timeLabel = new QLabel(QStringLiteral("00:00 / --:--"), group);
    panel.timeLabel->setStyleSheet(QStringLiteral(
        "color: #a9e9f7; border: 0; font-family: Consolas; font-size: 11px; font-weight: bold; padding: 0 2px;"));
    panel.timeLabel->setFixedWidth(106);
    panel.timeLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    panel.statusLabel = new QLabel(group);
    panel.volumeSlider = new QSlider(Qt::Horizontal, group);
    panel.volumeSlider->setRange(0, 100);
    panel.volumeSlider->setValue(100);
    panel.volumeSlider->setFixedWidth(58);
    panel.volumeSlider->setToolTip(QStringLiteral("Âm lượng"));
    bindLocalizedProperty(panel.volumeSlider, "toolTip", "Âm lượng", "Volume");
    panel.muteButton = new QPushButton(group);
    panel.muteButton->setCheckable(true);
    panel.muteButton->setFixedSize(26, 24);
    panel.muteButton->setIconSize(QSize(14, 14));
    panel.muteButton->setIcon(group->style()->standardIcon(QStyle::SP_MediaVolume));
    panel.muteButton->setToolTip(QStringLiteral("Tắt tiếng"));
    bindLocalizedProperty(panel.muteButton, "toolTip", "Tắt tiếng", "Mute");
    panel.muteButton->setStyleSheet(QStringLiteral(
        "QPushButton { background: #202b33; border: 0; border-radius: 3px; padding: 1px; }"
        "QPushButton:hover { background: #29414c; }"
        "QPushButton:checked { background: #642d3a; }"));
    panel.volumeValueLabel = new QLabel(QStringLiteral("100%"), group);
    panel.volumeValueLabel->setFixedWidth(26);
    panel.volumeValueLabel->setStyleSheet(QStringLiteral(
        "color: #79dce9; border: 0; font-size: 9px; font-weight: bold;"));
    panel.audioMeter = new AudioMeterWidget(group);
    panel.audioMeter->setToolTip(QStringLiteral("Mức âm thanh stereo L/R"));
    bindLocalizedProperty(panel.audioMeter, "toolTip", "Mức âm thanh stereo L/R", "Stereo L/R audio level");
    controls->addWidget(panel.seekSlider, 1);
    controls->addWidget(panel.timeLabel);
    controls->addWidget(panel.seekBackButton);
    controls->addWidget(panel.seekForwardButton);
    controls->addWidget(panel.loopButton);
    controls->addWidget(panel.resetButton);
    controls->addWidget(panel.playPauseButton);
    panel.statusLabel->hide();
    layout->addWidget(controlsWidget);

    connect(panel.playPauseButton, &QPushButton::clicked, this, [this, &panel] { togglePanelPlayback(panel); });
    connect(panel.loopButton, &QPushButton::clicked, this, [this, &panel] { togglePanelLoop(panel); });
    connect(panel.resetButton, &QPushButton::clicked, this, [this, &panel] { resetPanel(panel); });
    connect(panel.seekBackButton, &QPushButton::clicked, this, [this, &panel] { seekPanel(panel, -10000); });
    connect(panel.seekForwardButton, &QPushButton::clicked, this, [this, &panel] { seekPanel(panel, 10000); });
    connect(panel.volumeSlider, &QSlider::valueChanged, this, [this, &panel](int value) {
        panel.volume = static_cast<float>(value) / 100.0f;
        panel.volumeValueLabel->setText(QStringLiteral("%1%").arg(value));
        if (panel.backend) panel.backend->setVolume(panel.audioMuted ? 0.0f : panel.volume);
        if (&panel == &m_program && m_layoutMode == LayoutMode::Triple) {
            for (auto& z : m_tripleZones) {
                z.volume = panel.volume;
                if (z.activeBackend) z.activeBackend->setVolume((panel.audioMuted || z.audioMuted) ? 0.0f : z.volume);
            }
        }
    });
    connect(panel.muteButton, &QPushButton::toggled, this, [this, &panel](bool muted) {
        panel.audioMuted = muted;
        panel.muteButton->setIcon(style()->standardIcon(muted ? QStyle::SP_MediaVolumeMuted : QStyle::SP_MediaVolume));
        panel.muteButton->setToolTip(muted ? localized("Bật tiếng", "Unmute") : localized("Tắt tiếng", "Mute"));
        if (panel.backend) panel.backend->setVolume(muted ? 0.0f : panel.volume);
        if (&panel == &m_program && m_layoutMode == LayoutMode::Triple) {
            for (auto& z : m_tripleZones) {
                if (z.activeBackend) z.activeBackend->setVolume((muted || z.audioMuted) ? 0.0f : z.volume);
            }
        }
    });
    connect(panel.seekSlider, &QSlider::sliderPressed, this, [&panel] { panel.sliderDragging = true; });
    connect(panel.seekSlider, &QSlider::sliderMoved, this, [this, &panel](int value) {
        if (&panel != &m_preview || m_previewTransportStarted ||
            !m_stagedPreviewSnapshot.valid || m_stagedPreviewSnapshot.durationMs <= 0) return;
        requestStagedPreviewSeek(m_stagedPreviewSnapshot.durationMs * value / 1000);
    });
    connect(panel.seekSlider, &QSlider::sliderReleased, this, [this, &panel] {
        panel.sliderDragging = false;
        if (&panel == &m_preview &&
            (!panel.backend || !panel.backend->isOpen() || !m_previewTransportStarted)) {
            if (m_stagedPreviewSnapshot.valid && m_stagedPreviewSnapshot.durationMs > 0) {
                requestStagedPreviewSeek(
                    m_stagedPreviewSnapshot.durationMs * panel.seekSlider->value() / 1000);
            }
            return;
        }
        if (!panel.backend) return;
        const int64_t duration = panel.backend->durationMs();
        if (duration > 0) panel.backend->seekMs(duration * panel.seekSlider->value() / 1000);
    });
    return group;
}

bool ObsDualMediaTestWindow::openPanel(Panel& panel, const std::filesystem::path& mediaPath, bool audioOutput) {
    panel.backend->setAudioOutputEnabled(audioOutput);
    if (&panel == &m_program) panel.backend->setLooping(true);
    if (panel.backend->open(mediaPath, !audioOutput)) return true;
    panel.statusLabel->setText(localized("Không thể tạo nguồn media OBS.", "Could not create the OBS media source."));
    return false;
}

void ObsDualMediaTestWindow::initializeDisplay(Panel& panel) {
    if (panel.display) {
        if (&panel == &m_program && m_layoutMode == LayoutMode::Triple) {
            if (panel.videoStack) panel.videoStack->setCurrentWidget(panel.videoSurface);
        } else if (panel.videoStack && panel.backend && panel.backend->isOpen()) {
            if (&panel != &m_preview || m_previewTransportStarted) {
                panel.videoStack->setCurrentWidget(panel.videoSurface);
            }
        }
        return;
    }
    const bool isTripleProgram = (&panel == &m_program && m_layoutMode == LayoutMode::Triple);
    if (!panel.videoSurface) return;
    if (!isTripleProgram && (!panel.backend || !panel.backend->isOpen())) return;
    gs_init_data graphicsData{};
    graphicsData.window.hwnd = reinterpret_cast<void*>(panel.videoSurface->winId());
    graphicsData.cx = static_cast<uint32_t>(std::max(1, panel.videoSurface->width()));
    graphicsData.cy = static_cast<uint32_t>(std::max(1, panel.videoSurface->height()));
    graphicsData.format = GS_BGRA;
    graphicsData.zsformat = GS_ZS_NONE;
    graphicsData.num_backbuffers = 2;
    panel.display = obs_display_create(&graphicsData, 0xFF000000);
    if (!panel.display) {
        LOG_ERROR("OBS dual media: obs_display_create failed.");
        panel.statusLabel->setText(localized("Không thể tạo màn hình OBS.", "Could not create the OBS display."));
        return;
    }
    obs_display_add_draw_callback(panel.display, draw, &panel);
    if (panel.videoStack && (isTripleProgram || &panel != &m_preview || m_previewTransportStarted)) {
        panel.videoStack->setCurrentWidget(panel.videoSurface);
    }
    LOG_INFO("OBS dual media: Display created.");
}

void ObsDualMediaTestWindow::destroyDisplay(Panel& panel) {
    if (panel.thumbnailTexrender || panel.thumbnailStages[0] || panel.thumbnailStages[1] || panel.thumbnailStages[2]) {
        obs_enter_graphics();
        if (panel.thumbnailStages[0]) gs_stagesurface_destroy(panel.thumbnailStages[0]);
        if (panel.thumbnailStages[1]) gs_stagesurface_destroy(panel.thumbnailStages[1]);
        if (panel.thumbnailStages[2]) gs_stagesurface_destroy(panel.thumbnailStages[2]);
        if (panel.thumbnailTexrender) gs_texrender_destroy(panel.thumbnailTexrender);
        obs_leave_graphics();
        panel.thumbnailStages[0] = nullptr;
        panel.thumbnailStages[1] = nullptr;
        panel.thumbnailStages[2] = nullptr;
        panel.thumbnailTexrender = nullptr;
        panel.thumbnailWriteStage = 0;
        panel.thumbnailFrameCounter = 0;
        panel.thumbnailStagedFrameCount = 0;
        panel.thumbnailUpdatePending.store(false);
    }
    if (!panel.display) return;
    obs_display_remove_draw_callback(panel.display, draw, &panel);
    obs_display_destroy(panel.display);
    panel.display = nullptr;
}

void ObsDualMediaTestWindow::resizeDisplay(Panel& panel) {
    if (!panel.display || !panel.videoSurface) return;
    const int width = panel.videoSurface->width();
    const int height = panel.videoSurface->height();
    if (width > 0 && height > 0) obs_display_resize(panel.display, static_cast<uint32_t>(width), static_cast<uint32_t>(height));
}

void ObsDualMediaTestWindow::updateMonitorLayout() {
    if (!m_switcherArea || !m_preview.videoContainer || !m_program.videoContainer) return;

    updateInputToolbarPresentation();
    updateTripleDeckPresentation();

    constexpr int kPanelHorizontalMargins = 10; // createPanel() 5 px margin per side
    constexpr int kPanelChromeWithFooter = 82;  // 5 + 26 + 5 + 5 + 36 + 5
    constexpr int kPanelChromeNoFooter = 41;    // 5 + 26 + 5 + 5
    constexpr int kFooterHeightDelta = kPanelChromeWithFooter - kPanelChromeNoFooter;

    const bool tripleMode = (m_layoutMode == LayoutMode::Triple);
    if (m_program.controlsWidget) {
        m_program.controlsWidget->setVisible(!tripleMode);
    }

    const int transitionRailWidth = (m_transitionWidget && m_transitionWidget->isVisible()) ? 118 : 0;
    const int horizontalSpacing = 8;

    const int totalWindowH = height();
    constexpr int menuH = 26;
    const int footerH = (m_processMetricsLabel && m_processMetricsLabel->isVisible()) ? 30 : 25;
    const int deckH = (tripleMode && m_tripleDeckWidget && m_tripleDeckWidget->isVisible())
        ? m_tripleDeckWidget->height()
        : 0;
    const int inputMinH = m_compactMode ? 120 : 110;
    const int layoutGaps = 20;

    const int maxSwitcherH = std::max(60, totalWindowH - menuH - footerH - deckH - inputMinH - layoutGaps);

    const int usableWidth = std::max(0, m_switcherArea->width() - transitionRailWidth - (m_compactMode ? 0 : horizontalSpacing * 2));
    if (usableWidth <= 0) return;

    int previewVideoHeight = 0;
    int programVideoHeight = 0;
    int switcherHeight = 0;
    int previewStretch = 1;
    int programStretch = 1;

    if (m_compactMode) {
        const int pgmChromeH = tripleMode ? kPanelChromeNoFooter : kPanelChromeWithFooter;
        const int videoContentWidth = std::max(1, usableWidth - kPanelHorizontalMargins);
        const int idealVideoH = std::max(1, videoContentWidth * 9 / 16);
        const int maxVideoH = std::max(40, maxSwitcherH - pgmChromeH);
        programVideoHeight = std::min(idealVideoH, maxVideoH);
        switcherHeight = programVideoHeight + pgmChromeH;
    } else if (!tripleMode) {
        const int panelWidth = usableWidth / 2;
        if (panelWidth <= 0) return;
        const int videoContentWidth = std::max(1, panelWidth - kPanelHorizontalMargins);
        const int idealVideoH = std::max(1, videoContentWidth * 9 / 16);
        const int maxVideoH = std::max(40, maxSwitcherH - kPanelChromeWithFooter);
        const int videoHeight = std::min(idealVideoH, maxVideoH);
        previewVideoHeight = videoHeight;
        programVideoHeight = videoHeight;
        switcherHeight = videoHeight + kPanelChromeWithFooter;
    } else {
        // In 3-zone mode PVW keeps its 36 px transport footer while PGM hides it.
        // Give PGM proportionally wider horizontal stretch so both monitors stay flush
        // at top/bottom (H_pgm = H_pvw + 41) while maintaining exact 16:9 aspect ratio.
        const int totalVideoW = std::max(2, usableWidth - 2 * kPanelHorizontalMargins);
        const int idealPvwVideoH = std::max(40, (totalVideoW * 9 / 16 - kFooterHeightDelta) / 2);
        const int maxPvwVideoH = std::max(40, maxSwitcherH - kPanelChromeWithFooter);
        previewVideoHeight = std::min(idealPvwVideoH, maxPvwVideoH);
        switcherHeight = previewVideoHeight + kPanelChromeWithFooter;
        programVideoHeight = switcherHeight - kPanelChromeNoFooter;

        const int idealPvwPanelW = kPanelHorizontalMargins + std::max(1, previewVideoHeight * 16 / 9);
        const int idealPgmPanelW = kPanelHorizontalMargins + std::max(1, programVideoHeight * 16 / 9);
        const int totalIdealW = std::max(1, idealPvwPanelW + idealPgmPanelW);
        int targetPgmPanelW = usableWidth * idealPgmPanelW / totalIdealW;
        int targetPvwPanelW = usableWidth - targetPgmPanelW;

        const int minPvwPanelW = std::min(usableWidth / 2, 290);
        if (targetPvwPanelW < minPvwPanelW) {
            targetPvwPanelW = minPvwPanelW;
            targetPgmPanelW = std::max(1, usableWidth - targetPvwPanelW);
            const int clampedPvwVideoH = std::max(40, std::max(1, targetPvwPanelW - kPanelHorizontalMargins) * 9 / 16);
            previewVideoHeight = std::min(clampedPvwVideoH, maxPvwVideoH);
            switcherHeight = previewVideoHeight + kPanelChromeWithFooter;
            programVideoHeight = switcherHeight - kPanelChromeNoFooter;
        }
        previewStretch = std::max(1, targetPvwPanelW);
        programStretch = std::max(1, targetPgmPanelW);
    }

    bool layoutChanged = false;
    if (auto* switcherLayout = qobject_cast<QHBoxLayout*>(m_switcherArea->layout())) {
        const int pvwIdx = m_previewPanel ? switcherLayout->indexOf(m_previewPanel) : -1;
        const int pgmIdx = m_programPanel ? switcherLayout->indexOf(m_programPanel) : -1;
        if (pvwIdx >= 0 && switcherLayout->stretch(pvwIdx) != previewStretch) {
            switcherLayout->setStretch(pvwIdx, previewStretch);
            layoutChanged = true;
        }
        if (pgmIdx >= 0 && switcherLayout->stretch(pgmIdx) != programStretch) {
            switcherLayout->setStretch(pgmIdx, programStretch);
            layoutChanged = true;
        }
    }

    const auto applyFixedHeight = [&layoutChanged](QWidget* widget, int targetHeight) {
        if (!widget) return;
        if (widget->minimumHeight() != targetHeight || widget->maximumHeight() != targetHeight) {
            widget->setFixedHeight(targetHeight);
            layoutChanged = true;
        }
    };

    if (!m_compactMode) {
        applyFixedHeight(m_preview.videoContainer, previewVideoHeight);
    }
    applyFixedHeight(m_program.videoContainer, programVideoHeight);
    applyFixedHeight(m_switcherArea, switcherHeight);

    if (layoutChanged && !m_layoutRefreshQueued) {
        m_layoutRefreshQueued = true;
        QTimer::singleShot(0, this, [this] {
            m_layoutRefreshQueued = false;
            if (m_closing) return;
            updateTripleDeckPresentation();
            resizeDisplay(m_preview);
            resizeDisplay(m_program);
            updateStagedPreviewFrame();
        });
    }
}

void ObsDualMediaTestWindow::updateInputToolbarPresentation() {
    if (!m_inputToolbarWidget || !m_openPlaylistButton ||
        !m_sourceTypeFilter || !m_catalogThumbnailSize || !m_projectFrameRate ||
        !m_programRenderMode || !m_typeLabel || !m_sizeLabel ||
        !m_fpsLabel || !m_programViewLabel) {
        return;
    }

    const int w = width();
    const bool compactToolbar = w < 1500;
    const bool narrowToolbar = w < 760;

    for (QLabel* label : {m_typeLabel, m_sizeLabel, m_fpsLabel}) {
        if (!label) continue;
        label->setVisible(!narrowToolbar);
        label->setStyleSheet(compactToolbar
            ? QStringLiteral("color: #82939e; border: 0; font-size: 9px; font-weight: 600; letter-spacing: 0.5px;")
            : QStringLiteral("color: #b8c5ce; border: 0;"));
    }
    if (m_programViewLabel) {
        m_programViewLabel->setVisible(m_layoutMode == LayoutMode::Single && !narrowToolbar);
        m_programViewLabel->setStyleSheet(compactToolbar
            ? QStringLiteral("color: #82939e; border: 0; font-size: 9px; font-weight: 600; letter-spacing: 0.5px;")
            : QStringLiteral("color: #b8c5ce; border: 0;"));
    }
    if (m_programRenderMode) {
        m_programRenderMode->setVisible(m_layoutMode == LayoutMode::Single);
    }
    m_typeLabel->setText(localized("LOẠI", "TYPE"));
    m_sizeLabel->setText(localized("CỠ", "SIZE"));
    m_fpsLabel->setText(QStringLiteral("FPS"));
    m_programViewLabel->setText(localized("HIỂN THỊ", "VIEW"));

    const auto setWidth = [](QWidget* widget, int compactWidth, int standardWidth = 0) {
        if (!widget) return;
        if (compactWidth > 0) {
            widget->setFixedWidth(compactWidth);
        } else if (standardWidth > 0) {
            widget->setFixedWidth(standardWidth);
        } else {
            widget->setMinimumWidth(0);
            widget->setMaximumWidth(QWIDGETSIZE_MAX);
        }
    };

    if (m_playlistPreviousButton) {
        m_playlistPreviousButton->setFixedSize(narrowToolbar ? 26 : 30, narrowToolbar ? 28 : 30);
    }
    if (m_playlistNextButton) {
        m_playlistNextButton->setFixedSize(narrowToolbar ? 26 : 30, narrowToolbar ? 28 : 30);
    }
    if (m_playlistJumpButton) {
        m_playlistJumpButton->setFixedSize(narrowToolbar ? 24 : 28, narrowToolbar ? 28 : 30);
    }

    if (compactToolbar) {
        m_inputToolbarWidget->setStyleSheet(QStringLiteral(R"(
            QWidget#inputToolbar { background: transparent; border: 0; }
            QWidget#inputToolbar QPushButton {
                min-height: 28px;
                max-height: 28px;
                background: #26333d;
                color: #eef5f8;
                border: 1px solid #405563;
                border-radius: 4px;
                padding: 0 4px;
                font-size: 10.5px;
            }
            QWidget#inputToolbar QComboBox {
                min-height: 28px;
                max-height: 28px;
                background: #26333d;
                color: #eef5f8;
                border: 1px solid #405563;
                border-radius: 4px;
                padding: 0 6px;
                font-size: 10.5px;
            }
            QWidget#inputToolbar QPushButton:hover,
            QWidget#inputToolbar QComboBox:hover {
                background: #304451;
                border-color: #4f91a8;
            }
            QWidget#inputToolbar QPushButton:pressed,
            QWidget#inputToolbar QComboBox:focus {
                background: #1d2a32;
                border-color: #55c7df;
            }
            QWidget#inputToolbar QComboBox::drop-down {
                width: 16px;
                border: 0;
            }
        )"));
        updateSourceTypeFilterCounts();
        if (m_catalogThumbnailSize->count() >= 3) {
            m_catalogThumbnailSize->setItemText(0, localized("Nhỏ", "Small"));
            m_catalogThumbnailSize->setItemText(1, localized("Vừa", "Normal"));
            m_catalogThumbnailSize->setItemText(2, localized("Lớn", "Large"));
        }
        const QStringList compactFrameRateLabels{
            QStringLiteral("23.976"), QStringLiteral("24"), QStringLiteral("25"), QStringLiteral("29.97"),
            QStringLiteral("30"), QStringLiteral("50"), QStringLiteral("59.94"), QStringLiteral("60"),
        };
        for (int index = 0; index < std::min(m_projectFrameRate->count(), static_cast<int>(compactFrameRateLabels.size())); ++index) {
            m_projectFrameRate->setItemText(index, compactFrameRateLabels.at(index));
        }
        m_programRenderMode->setItemText(0, localized("Giữ tỉ lệ", "Aspect"));
        m_programRenderMode->setItemText(1, localized("Kéo giãn", "Stretch"));
        setWidth(m_openPlaylistButton, narrowToolbar ? 72 : 94);
        setWidth(m_sourceTypeFilter, narrowToolbar ? 98 : 124);
        setWidth(m_catalogThumbnailSize, narrowToolbar ? 62 : 86);
        setWidth(m_projectFrameRate, narrowToolbar ? 68 : 84);
        setWidth(m_programRenderMode, narrowToolbar ? 76 : 96);
    } else {
        m_inputToolbarWidget->setStyleSheet(QString());
        updateSourceTypeFilterCounts();
        if (m_catalogThumbnailSize->count() >= 3) {
            m_catalogThumbnailSize->setItemText(0, localized("Nhỏ", "Small"));
            m_catalogThumbnailSize->setItemText(1, localized("Vừa", "Normal"));
            m_catalogThumbnailSize->setItemText(2, localized("Lớn", "Large"));
        }
        const QStringList standardFrameRateLabels{
            QStringLiteral("23.976"), QStringLiteral("24"), QStringLiteral("25"), QStringLiteral("29.97"),
            QStringLiteral("30"), QStringLiteral("50"), QStringLiteral("59.94"), QStringLiteral("60"),
        };
        for (int index = 0; index < std::min(m_projectFrameRate->count(), static_cast<int>(standardFrameRateLabels.size())); ++index) {
            m_projectFrameRate->setItemText(index, standardFrameRateLabels.at(index));
        }
        m_programRenderMode->setItemText(0, localized("Giữ tỉ lệ", "Aspect"));
        m_programRenderMode->setItemText(1, localized("Kéo giãn", "Stretch"));
        setWidth(m_openPlaylistButton, 108);
        setWidth(m_sourceTypeFilter, 0);
        setWidth(m_catalogThumbnailSize, 0);
        setWidth(m_projectFrameRate, 88);
        setWidth(m_programRenderMode, 88);
    }

    refreshPlaylistButtonUi();
    m_sourceTypeFilter->setToolTip(localized("Lọc theo loại nguồn", "Filter by source type"));
    m_catalogThumbnailSize->setToolTip(localized("Kích thước hình thu nhỏ", "Thumbnail size"));
    m_programRenderMode->setToolTip(localized(
        "Chế độ hiển thị của Program", "Program display mode"));
}

void ObsDualMediaTestWindow::updatePanel(Panel& panel, const QString& role) {
    if (!panel.backend || !panel.backend->isOpen()) return;
    panel.backend->enforcePendingPause();
    const ObsPlaybackState playbackState = panel.backend->state();
    const bool supportsTransport = panel.backend->supportsTransport();
    const bool supportsAudio = panel.backend->supportsAudio();
    const bool stagedCue = &panel == &m_preview && !m_previewTransportStarted &&
        m_stagedPreviewSnapshot.valid;
    const int64_t backendDuration = panel.backend->durationMs();
    if (stagedCue && backendDuration > 0) m_stagedPreviewSnapshot.durationMs = backendDuration;
    const int64_t position = stagedCue ? m_stagedPreviewSnapshot.positionMs : panel.backend->positionMs();
    const int64_t duration = stagedCue ? m_stagedPreviewSnapshot.durationMs : backendDuration;
    panel.seekSlider->setEnabled(supportsTransport && duration > 0);
    panel.playPauseButton->setEnabled(supportsTransport);
    panel.loopButton->setEnabled(supportsTransport);
    panel.resetButton->setEnabled(supportsTransport || panel.backend->isLiveInput());
    panel.resetButton->setToolTip(panel.backend->isLiveInput()
        ? localized("Kết nối lại camera RTSP", "Reconnect RTSP camera")
        : localized("Đặt lại về đầu", "Reset to start"));
    panel.seekBackButton->setEnabled(supportsTransport);
    panel.seekForwardButton->setEnabled(supportsTransport);
    panel.volumeSlider->setEnabled(supportsAudio);
    panel.muteButton->setEnabled(supportsAudio);
    if (!supportsAudio) panel.audioMeter->reset();
    if (!panel.sliderDragging && supportsTransport && duration > 0) panel.seekSlider->setValue(static_cast<int>(position * 1000 / duration));
    const bool isPlaying = !stagedCue && playbackState == ObsPlaybackState::Playing;
    panel.playPauseButton->setIcon(style()->standardIcon(isPlaying ? QStyle::SP_MediaPause : QStyle::SP_MediaPlay));
    panel.playPauseButton->setToolTip(isPlaying ? localized("Tạm dừng", "Pause") : localized("Phát", "Play"));
    panel.loopButton->setIcon(style()->standardIcon(QStyle::SP_BrowserReload));
    const bool looping = stagedCue ? m_stagedPreviewSnapshot.looping : panel.backend->isLooping();
    panel.loopButton->setProperty("loopActive", looping);
    panel.loopButton->style()->unpolish(panel.loopButton);
    panel.loopButton->style()->polish(panel.loopButton);
    panel.loopButton->setToolTip(looping
        ? localized("Tắt lặp lại", "Disable loop") : localized("Bật lặp lại", "Enable loop"));
    const bool sourceError = playbackState == ObsPlaybackState::Error ||
        (panel.backend->isLiveInput() &&
         (playbackState == ObsPlaybackState::Ended || playbackState == ObsPlaybackState::Stopped));
    const bool sourceConnecting = panel.backend->isLiveInput() && !sourceError &&
        (playbackState == ObsPlaybackState::Opening || playbackState == ObsPlaybackState::Buffering ||
         playbackState == ObsPlaybackState::None || !panel.backend->hasVideoFrame());
    panel.timeLabel->setText(sourceError ? localized("MẤT KẾT NỐI", "OFFLINE")
        : (sourceConnecting ? localized("ĐANG KẾT NỐI", "CONNECTING")
        : (panel.backend->isLiveInput() ? QStringLiteral("LIVE")
        : (supportsTransport ? formatTimeline(position, duration) : QStringLiteral("STILL")))));
    panel.timeLabel->setStyleSheet(sourceError
        ? QStringLiteral("color: #ff7084; border: 0; font-family: Consolas; font-size: 11px; font-weight: bold; padding: 0 2px;")
        : (sourceConnecting
            ? QStringLiteral("color: #ffd36a; border: 0; font-family: Consolas; font-size: 11px; font-weight: bold; padding: 0 2px;")
            : QStringLiteral("color: #a9e9f7; border: 0; font-family: Consolas; font-size: 11px; font-weight: bold; padding: 0 2px;")));
    const uint64_t sourceId = &panel == &m_preview ? m_previewSourceId : m_programSourceId;
    const auto catalogSource = m_sourceCatalog ? m_sourceCatalog->find(sourceId) : std::nullopt;
    const QString sourceName = catalogSource ? catalogSourceName(*catalogSource, m_language == UiLanguage::Vietnamese)
        : QFileInfo(QString::fromStdWString(panel.backend->mediaPath().filename().wstring())).fileName();
    const QString sourceText = QStringLiteral("%1  %2").arg(role, sourceName);
    panel.sourceLabel->setText(panel.sourceLabel->fontMetrics().elidedText(
        sourceText, Qt::ElideRight, panel.sourceLabel->width()));
}

void ObsDualMediaTestWindow::updateAudioMeters() {
    const auto updateMeter = [this](Panel& panel) {
        if (&panel == &m_preview && !m_previewTransportStarted) {
            if (panel.audioMeter) panel.audioMeter->reset();
            return;
        }
        if (&panel == &m_program && m_layoutMode == LayoutMode::Triple) {
            if (!panel.audioMeter) return;
            for (auto& zone : m_tripleZones) {
                if (!zone.audioMuted && zone.activeBackend && zone.activeBackend->isOpen() && zone.activeBackend->supportsAudio()) {
                    panel.audioMeter->setLevels(zone.activeBackend->takeLeftAudioPeak(), zone.activeBackend->takeRightAudioPeak());
                    return;
                }
            }
            panel.audioMeter->reset();
            return;
        }
        if (!panel.audioMeter || !panel.backend || !panel.backend->isOpen() || !panel.backend->supportsAudio()) {
            if (panel.audioMeter) panel.audioMeter->reset();
            return;
        }
        panel.audioMeter->setLevels(panel.backend->takeLeftAudioPeak(), panel.backend->takeRightAudioPeak());
    };
    updateMeter(m_preview);
    updateMeter(m_program);
}

void ObsDualMediaTestWindow::updateProcessMetrics() {
    if (!m_processMetricsLabel) return;

    const ProcessMetricsSnapshot metrics = MediaDiagnostics::instance().processMetricsSnapshot();
    const auto toMiB = [](uint64_t bytes) { return bytes / (1024ULL * 1024ULL); };
    const QString uptime = formatMilliseconds(static_cast<int64_t>(metrics.uptimeSeconds) * 1000);
    const auto frameRate = m_context.videoFrameRate();
    const double fps = frameRate.denominator > 0
        ? static_cast<double>(frameRate.numerator) / static_cast<double>(frameRate.denominator)
        : 0.0;
    const size_t sourceCount = m_sourceCatalog ? m_sourceCatalog->sources().size() : 0;
    int activeDecoders =
        (m_preview.backend && m_preview.backend->isOpen() ? 1 : 0) +
        (m_program.backend && m_program.backend->isOpen() ? 1 : 0) +
        (m_program.fadeOutgoing && m_program.fadeOutgoing->isOpen() ? 1 : 0);
    if (m_layoutMode == LayoutMode::Triple) {
        activeDecoders = (m_preview.backend && m_preview.backend->isOpen() ? 1 : 0);
        for (const auto& z : m_tripleZones) {
            if (z.activeBackend && z.activeBackend->isOpen()) ++activeDecoders;
            if (z.pendingBackend && z.pendingBackend->isOpen()) ++activeDecoders;
        }
    }
    const bool veryNarrowLayout = width() < 680;
    const bool compactLayout = width() < 990 || height() >= width();

    if (m_languageLabel) {
        m_languageLabel->setVisible(!veryNarrowLayout);
    }

    if (veryNarrowLayout) {
        m_processMetricsLabel->setText(
            QStringLiteral("📊 CPU %1% | RAM %2 MB | %3 FPS | ⏱ %4")
                .arg(metrics.cpuPercent, 0, 'f', 1)
                .arg(toMiB(metrics.workingSetBytes))
                .arg(fps, 0, 'f', 1)
                .arg(uptime));
    } else if (compactLayout) {
        m_processMetricsLabel->setText(
            localized("📊 CPU %1% | RAM %2 MB | %3 luồng | FPS %4 | ⏱ %5",
                      "📊 CPU %1% | RAM %2 MB | %3 threads | FPS %4 | ⏱ %5")
                .arg(metrics.cpuPercent, 0, 'f', 1)
                .arg(toMiB(metrics.workingSetBytes))
                .arg(metrics.threadCount)
                .arg(fps, 0, 'f', 2)
                .arg(uptime));
    } else {
        m_processMetricsLabel->setText(
            localized("📊 TIẾN TRÌNH | PID %1 | CPU %2% | RAM %3/%4 MB | %5 luồng | %6 handle | FPS %7 | Nguồn %8 | Decoder %9/3 | ⏱ %10",
                      "📊 PROCESS | PID %1 | CPU %2% | RAM %3/%4 MB | %5 threads | %6 handles | FPS %7 | Inputs %8 | Decoders %9/3 | ⏱ %10")
                .arg(metrics.processId)
                .arg(metrics.cpuPercent, 0, 'f', 1)
                .arg(toMiB(metrics.workingSetBytes))
                .arg(toMiB(metrics.privateBytes))
                .arg(metrics.threadCount)
                .arg(metrics.handleCount)
                .arg(fps, 0, 'f', 2)
                .arg(sourceCount)
                .arg(activeDecoders)
                .arg(uptime));
    }

    m_processMetricsLabel->setToolTip(
        localized("THÔNG SỐ TIẾN TRÌNH MEDIASWITCHER\n"
                  "PID: %1\nCPU: %2% (%3 bộ xử lý logic)\n"
                  "RAM working set: %4 MB\nRAM private: %5 MB\n"
                  "Số luồng: %6\nSố handle: %7\n"
                  "I/O đã đọc: %8 MB\nI/O đã ghi: %9 MB\n"
                  "FPS dự án: %10\nNguồn: %11\nDecoder đang hoạt động: %12/3\n"
                  "Thời gian chạy: %13",
                  "MEDIASWITCHER PROCESS METRICS\n"
                  "PID: %1\nCPU: %2% (%3 logical processors)\n"
                  "RAM working set: %4 MB\nRAM private: %5 MB\n"
                  "Threads: %6\nHandles: %7\n"
                  "I/O read: %8 MB\nI/O written: %9 MB\n"
                  "Project FPS: %10\nInputs: %11\nActive decoders: %12/3\n"
                  "Uptime: %13")
            .arg(metrics.processId)
            .arg(metrics.cpuPercent, 0, 'f', 1)
            .arg(metrics.logicalProcessorCount)
            .arg(toMiB(metrics.workingSetBytes))
            .arg(toMiB(metrics.privateBytes))
            .arg(metrics.threadCount)
            .arg(metrics.handleCount)
            .arg(toMiB(metrics.ioReadBytes))
            .arg(toMiB(metrics.ioWriteBytes))
            .arg(fps, 0, 'f', 2)
            .arg(sourceCount)
            .arg(activeDecoders)
            .arg(uptime));
}

void ObsDualMediaTestWindow::updateCopyrightDisplay() {
    if (!m_copyrightButton) return;

    const CopyrightInfo info = CopyrightSettings::load();
    const QString fullText = info.footerText.isEmpty()
        ? localized("Thông tin bản quyền", "Copyright information")
        : info.footerText;
    if (width() < 680) {
        m_copyrightButton->setText(localized("© Bản quyền", "© About"));
    } else {
        m_copyrightButton->setText(
            m_copyrightButton->fontMetrics().elidedText(fullText, Qt::ElideRight, 330));
    }
    m_copyrightButton->setToolTip(
        QStringLiteral("%1\n%2")
            .arg(fullText,
                 localized("Nhấn để xem thông tin bản quyền.",
                           "Click to view copyright information.")));
    m_copyrightButton->setAccessibleName(
        localized("Thông tin bản quyền", "Copyright information"));
}

void ObsDualMediaTestWindow::showAboutDialog() {
    AboutDialog dialog(this, m_language == UiLanguage::Vietnamese);
    dialog.exec();
    updateCopyrightDisplay();
}

bool ObsDualMediaTestWindow::isSourceLiveOnOutput(uint64_t sourceId) const {
    if (sourceId == 0) return false;
    if (m_layoutMode == LayoutMode::Single) {
        return sourceId == m_programSourceId && m_program.backend && m_program.backend->isOpen();
    }
    for (const auto& zone : m_tripleZones) {
        if ((zone.sourceId == sourceId && zone.activeBackend && zone.activeBackend->isOpen()) ||
            (zone.pendingSourceId == sourceId && zone.pendingBackend && zone.pendingBackend->isOpen())) {
            return true;
        }
    }
    return false;
}

void ObsDualMediaTestWindow::stagePreviewSource(const ObsCatalogSource& source) {
    // A live PGM click gets a full-resolution frame and its adjacent playhead
    // before staging. Other inputs use their last frame/playhead pair.
    if (m_layoutMode == LayoutMode::Single &&
        source.id == m_programSourceId && m_program.backend && m_program.backend->isOpen()) {
        PlaybackSnapshot snapshot = captureProgramSnapshot();
        if (source.type != ObsCatalogSourceType::ImageFile) {
            const QImage frame = captureBackendStill(*m_program.backend);
            if (!frame.isNull() && snapshot.valid) showSourceThumbnail(source.id, frame, snapshot, true);
        }
        stagePreviewSnapshot(snapshot.valid ? snapshot : previewSnapshotForSource(source));
        return;
    }
    if (m_layoutMode == LayoutMode::Triple) {
        for (const auto& zone : m_tripleZones) {
            if (zone.sourceId == source.id && zone.activeBackend && zone.activeBackend->isOpen()) {
                PlaybackSnapshot snapshot;
                snapshot.sourceId = source.id;
                snapshot.positionMs = zone.activeBackend->positionMs();
                snapshot.durationMs = zone.activeBackend->durationMs();
                snapshot.looping = zone.activeBackend->isLooping();
                snapshot.valid = isCatalogSourceAvailable(source.id);
                if (source.type != ObsCatalogSourceType::ImageFile) {
                    const QImage frame = captureBackendStill(*zone.activeBackend);
                    if (!frame.isNull() && snapshot.valid) showSourceThumbnail(source.id, frame, snapshot, true);
                }
                stagePreviewSnapshot(snapshot.valid ? snapshot : previewSnapshotForSource(source));
                return;
            }
        }
    }
    stagePreviewSnapshot(previewSnapshotForSource(source));
}

void ObsDualMediaTestWindow::stagePreviewSnapshot(const PlaybackSnapshot& snapshot) {
    ++m_previewSeekGeneration;
    if (m_previewSeekTimer) m_previewSeekTimer->stop();
    if (!snapshot.valid) {
        clearPreviewSource();
        return;
    }
    const auto source = m_sourceCatalog->find(snapshot.sourceId);
    if (!source) {
        clearPreviewSource();
        return;
    }

    // Selecting an input preloads one native OBS runtime behind a static 720p
    // poster. The preloader is never exposed until explicit Play/CUT/FADE, so
    // ffmpeg preroll cannot look like auto-play on PVW. The saved cue position,
    // rather than the internal preroll clock, remains the operator truth.
    m_preview.backend->close();
    bool restoredRuntime = false;
    if (isLiveStreamSource(*source)) {
        removePausedRuntime(source->id);
    } else if (auto cached = takePausedRuntime(source->id)) {
        m_preview.backend = std::move(cached);
        restoredRuntime = true;
    }
    m_preview.backend->setRenderMode(ObsRenderMode::AspectFit);
    m_preview.backend->setAudioOutputEnabled(false);
    m_previewTransportStarted = false;
    m_previewRuntimeMatchesStagedFrame = false;
    m_stagedPreviewFrame = {};
    m_stagedPreviewFrameSourceId = 0;
    m_stagedPreviewSnapshot = snapshot;
    // The selected tile is the operator-visible snapshot. Freeze precisely
    // that bitmap on PVW; never replace it with an unrelated add-time poster.
    if (source->type == ObsCatalogSourceType::ImageFile) {
        if (const auto posterIt = m_sourcePosters.find(snapshot.sourceId);
            posterIt != m_sourcePosters.end() && !posterIt->second.isNull()) {
            m_stagedPreviewFrame = posterIt->second;
            m_stagedPreviewFrameSourceId = snapshot.sourceId;
        } else if (const auto thumbIt = m_sourceThumbnails.find(snapshot.sourceId);
                   thumbIt != m_sourceThumbnails.end() && !thumbIt->second.isNull()) {
            m_stagedPreviewFrame = thumbIt->second;
            m_stagedPreviewFrameSourceId = snapshot.sourceId;
        }
    } else if (const auto tileSnapshot = m_sourceThumbnailSnapshots.find(snapshot.sourceId);
        tileSnapshot != m_sourceThumbnailSnapshots.end() && tileSnapshot->second.valid &&
        std::llabs(tileSnapshot->second.positionMs - snapshot.positionMs) <= 50) {
        if (const auto timelineFrame = m_sourceTimelineFrames.find(snapshot.sourceId);
            timelineFrame != m_sourceTimelineFrames.end()) {
            const auto timelineSnapshot = m_sourceTimelineFrameSnapshots.find(snapshot.sourceId);
            if (timelineSnapshot != m_sourceTimelineFrameSnapshots.end() &&
                std::llabs(timelineSnapshot->second.positionMs - snapshot.positionMs) <= 50) {
                m_stagedPreviewFrame = timelineFrame->second;
            }
        }
        if (m_stagedPreviewFrame.isNull()) {
            if (const auto thumbnail = m_sourceThumbnails.find(snapshot.sourceId);
                thumbnail != m_sourceThumbnails.end()) m_stagedPreviewFrame = thumbnail->second;
        }
        if (!m_stagedPreviewFrame.isNull()) m_stagedPreviewFrameSourceId = snapshot.sourceId;
    }
    m_previewSourceId = source->id;
    m_preview.thumbnailGeneration.fetch_add(1);
    m_preview.thumbnailSourceId.store(source->id);
    m_preview.thumbnailCaptureContinuous.store(false);
    m_preview.thumbnailCaptureEnabled.store(false);
    m_preview.thumbnailUpdatePending.store(false);
    m_preview.thumbnailFrameCounter = 0;
    m_preview.thumbnailStagedFrameCount = 0;

    const bool hasTimeline = obsCatalogSourceHasTimeline(*source);
    const bool readyToPlay = isYouTubeSourceReady(*source);
    const bool canOpenPreview = readyToPlay && (hasTimeline || source->type == ObsCatalogSourceType::ImageFile ||
        isLiveStreamSource(*source));
    m_preview.seekSlider->setEnabled(hasTimeline && readyToPlay && snapshot.durationMs > 0);
    m_preview.seekSlider->setValue(snapshot.durationMs > 0
        ? static_cast<int>(snapshot.positionMs * 1000 / snapshot.durationMs) : 0);
    m_preview.playPauseButton->setEnabled(canOpenPreview);
    m_preview.playPauseButton->setIcon(style()->standardIcon(QStyle::SP_MediaPlay));
    m_preview.playPauseButton->setToolTip(localized("Phát nguồn trên PVW", "Play source on PVW"));
    m_preview.loopButton->setEnabled(hasTimeline && readyToPlay);
    m_preview.loopButton->setProperty("loopActive", snapshot.looping);
    m_preview.loopButton->style()->unpolish(m_preview.loopButton);
    m_preview.loopButton->style()->polish(m_preview.loopButton);
    m_preview.resetButton->setEnabled(hasTimeline && readyToPlay);
    m_preview.seekBackButton->setEnabled(hasTimeline && readyToPlay);
    m_preview.seekForwardButton->setEnabled(hasTimeline && readyToPlay);
    m_preview.timeLabel->setText(hasTimeline
        ? formatTimeline(snapshot.positionMs, snapshot.durationMs)
        : (isLiveStreamSource(*source) ? QStringLiteral("LIVE") : QStringLiteral("STILL")));
    m_preview.sourceLabel->setText(m_preview.sourceLabel->fontMetrics().elidedText(
        QStringLiteral("PVW  %1").arg(catalogSourceName(*source, m_language == UiLanguage::Vietnamese)),
        Qt::ElideRight, m_preview.sourceLabel->width()));
    updateStagedPreviewFrame();
    bool preloaded = false;
    if (!readyToPlay) {
        if (m_preview.videoStack) m_preview.videoStack->setCurrentWidget(m_preview.stagedFrameLabel);
    } else if (restoredRuntime) {
        m_preview.backend->setAudioOutputEnabled(false);
        m_preview.backend->setRenderMode(ObsRenderMode::AspectFit);
        m_preview.backend->setVolume(m_preview.audioMuted ? 0.0f : m_preview.volume);
        m_preview.backend->setLooping(snapshot.looping);
        m_previewRuntimeMatchesStagedFrame = true;
        initializeDisplay(m_preview);
        resizeDisplay(m_preview);
        if (m_preview.videoStack) m_preview.videoStack->setCurrentWidget(m_preview.stagedFrameLabel);
        preloaded = true;
        LOG_INFO("OBS app: Restored paused runtime for PVW source #{} at {} ms without seeking.",
                 source->id, snapshot.positionMs);
    } else if ((isLiveStreamSource(*source) || isYouTubeStreamingOnly(*source)) && isSourceLiveOnOutput(source->id)) {
        if (m_preview.videoStack) m_preview.videoStack->setCurrentWidget(m_preview.stagedFrameLabel);
        LOG_INFO("OBS app: Live/streaming source #{} is already live on output; showing captured frame on PVW without duplicate connection.",
                 source->id);
    } else {
        preloaded = openStagedPreview(false);
    }
    refreshCatalogUi();
    LOG_INFO("OBS app: {} source #{} staged on PVW at {} ms; preloadPaused={} autoPlay={}.",
             obsCatalogSourceTypeName(source->type), source->id, snapshot.positionMs, preloaded,
             m_previewTransportStarted);
}

void ObsDualMediaTestWindow::updateStagedPreviewFrame() {
    if (!m_preview.stagedFrameLabel || !m_stagedPreviewSnapshot.valid) return;

    QPixmap poster;
    if (m_stagedPreviewFrameSourceId == m_stagedPreviewSnapshot.sourceId &&
        !m_stagedPreviewFrame.isNull()) {
        poster = m_stagedPreviewFrame;
    } else if (const auto highResolutionPoster = m_sourcePosters.find(m_stagedPreviewSnapshot.sourceId);
        highResolutionPoster != m_sourcePosters.end()) {
        poster = highResolutionPoster->second;
    } else if (const auto thumbnail = m_sourceThumbnails.find(m_stagedPreviewSnapshot.sourceId);
               thumbnail != m_sourceThumbnails.end()) {
        poster = thumbnail->second;
    } else if (const auto source = m_sourceCatalog->find(m_stagedPreviewSnapshot.sourceId)) {
        if (source->type == ObsCatalogSourceType::ColorBlank) {
            poster = QPixmap(320, 180);
            poster.fill(Qt::black);
        } else if (isLiveStreamSource(*source) || source->type == ObsCatalogSourceType::YouTubeVideo) {
            poster = style()->standardIcon(QStyle::SP_ComputerIcon).pixmap(128, 128);
        } else {
            const QFileInfo info(QString::fromStdWString(source->path.wstring()));
            poster = QFileIconProvider().icon(info).pixmap(128, 128);
        }
    }

    const QSize target = m_preview.stagedFrameLabel->size().isValid()
        ? m_preview.stagedFrameLabel->size() : QSize(320, 180);
    QPixmap canvas(target);
    canvas.fill(Qt::black);
    if (!poster.isNull()) {
        QPainter painter(&canvas);
        const QPixmap fitted = poster.scaled(target, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        painter.drawPixmap((target.width() - fitted.width()) / 2, (target.height() - fitted.height()) / 2, fitted);
    }
    m_preview.stagedFrameLabel->setPixmap(canvas);
    m_preview.stagedFrameLabel->setText({});
    if (m_preview.videoStack && !m_previewTransportStarted &&
        ((!m_preview.backend || !m_preview.backend->isOpen()) ||
         m_preview.videoStack->currentWidget() == m_preview.stagedFrameLabel)) {
        m_preview.videoStack->setCurrentWidget(m_preview.stagedFrameLabel);
    }
}

bool ObsDualMediaTestWindow::openStagedPreview(bool play) {
    if (!m_stagedPreviewSnapshot.valid || !m_preview.backend) return false;
    const auto source = m_sourceCatalog->find(m_stagedPreviewSnapshot.sourceId);
    if (!source || !isYouTubeSourceReady(*source)) return false;

    const bool isLive = isLiveStreamSource(*source) || isYouTubeStreamingOnly(*source);
    const bool activePreview = play || isLive;
    m_preview.backend->setRenderMode(ObsRenderMode::AspectFit);
    m_preview.backend->setAudioOutputEnabled(false);
    m_preview.backend->setVolume(m_preview.audioMuted ? 0.0f : m_preview.volume);
    m_preview.backend->setLooping(m_stagedPreviewSnapshot.looping);
    if (!m_preview.backend->open(*source, !activePreview)) return false;
    if (m_preview.backend->supportsTransport()) {
        m_preview.backend->seekMs(m_stagedPreviewSnapshot.positionMs);
    }
    if (activePreview && m_preview.backend->supportsTransport()) m_preview.backend->play();
    const bool captureVisual = isVideoOrYouTubeVod(*source) ||
        source->type == ObsCatalogSourceType::ImageFile || isLive;
    const bool captureContinuous = activePreview && (isVideoOrYouTubeVod(*source) || isLive);
    m_preview.thumbnailGeneration.fetch_add(1);
    m_preview.thumbnailSourceId.store(source->id);
    m_preview.thumbnailCaptureContinuous.store(captureContinuous);
    // A cue-only preload remains covered by its high-resolution poster. Do not
    // let the 320x180 live tap overwrite that poster before explicit Play.
    m_preview.thumbnailCaptureEnabled.store(activePreview && captureVisual);
    m_preview.thumbnailUpdatePending.store(false);
    m_preview.thumbnailFrameCounter = 0;
    m_preview.thumbnailStagedFrameCount = 0;
    m_previewTransportStarted = activePreview;
    if (activePreview) m_previewRuntimeMatchesStagedFrame = false;
    initializeDisplay(m_preview);
    resizeDisplay(m_preview);
    if (activePreview) {
        if (m_preview.videoStack) m_preview.videoStack->setCurrentWidget(m_preview.videoSurface);
    } else {
        if (m_preview.videoStack) m_preview.videoStack->setCurrentWidget(m_preview.stagedFrameLabel);
    }
    LOG_INFO("OBS app: PVW {} opened source #{} at {} ms.",
             activePreview ? (isLive ? "live" : "Play") : "paused preload",
             source->id, m_stagedPreviewSnapshot.positionMs);
    return true;
}

void ObsDualMediaTestWindow::showSourceThumbnail(uint64_t sourceId, const QImage& frame,
                                                  const PlaybackSnapshot& snapshot,
                                                  bool timelineFrame) {
    if (sourceId == 0 || !m_sourceCatalog->find(sourceId)) return;
    QPixmap pixmap = QPixmap::fromImage(frame);
    const bool highResolution = frame.width() > 320 || frame.height() > 180;
    if (highResolution && !timelineFrame) m_sourcePosters[sourceId] = pixmap;
    // A slow add-time poster must never overwrite a newer live frame/time pair.
    if (!timelineFrame && m_sourcesWithTimelineThumbnail.contains(sourceId)) return;
    if (timelineFrame) m_sourcesWithTimelineThumbnail.insert(sourceId);
    m_sourceThumbnails[sourceId] = std::move(pixmap);
    if (snapshot.valid && snapshot.sourceId == sourceId) {
        m_sourceThumbnailSnapshots[sourceId] = snapshot;
        if (timelineFrame && highResolution) {
            m_sourceTimelineFrames[sourceId] = m_sourceThumbnails[sourceId];
            m_sourceTimelineFrameSnapshots[sourceId] = snapshot;
        }
    }
    if (const auto label = m_catalogThumbnailLabels.find(sourceId);
        label != m_catalogThumbnailLabels.end() && label->second) {
        label->second->setPixmap(fitCatalogThumbnail(m_sourceThumbnails[sourceId], m_catalogThumbnailWidth));
    }
    if (sourceId == m_previewSourceId) {
        updateStagedPreviewFrame();
    }
}

ObsDualMediaTestWindow::PlaybackSnapshot ObsDualMediaTestWindow::capturePreviewSnapshot() const {
    PlaybackSnapshot snapshot;
    snapshot.sourceId = m_previewSourceId;
    if (!snapshot.sourceId) return snapshot;

    if (!m_preview.backend || !m_preview.backend->isOpen() || !m_previewTransportStarted) {
        if (m_stagedPreviewSnapshot.sourceId == snapshot.sourceId) return m_stagedPreviewSnapshot;
        return snapshot;
    }
    snapshot.positionMs = m_preview.backend->positionMs();
    snapshot.durationMs = m_preview.backend->durationMs();
    snapshot.looping = m_preview.backend->isLooping();
    snapshot.valid = isCatalogSourceAvailable(snapshot.sourceId);
    return snapshot;
}

ObsDualMediaTestWindow::PlaybackSnapshot ObsDualMediaTestWindow::captureProgramSnapshot() const {
    PlaybackSnapshot snapshot;
    snapshot.sourceId = m_programSourceId;
    if (!snapshot.sourceId || !m_program.backend || !m_program.backend->isOpen()) return snapshot;

    snapshot.positionMs = m_program.backend->positionMs();
    snapshot.durationMs = m_program.backend->durationMs();
    snapshot.looping = m_program.backend->isLooping();
    snapshot.valid = isCatalogSourceAvailable(snapshot.sourceId);
    return snapshot;
}

ObsDualMediaTestWindow::PlaybackSnapshot ObsDualMediaTestWindow::previewSnapshotForSource(const ObsCatalogSource& source) const {
    if (source.id == m_programSourceId) {
        const PlaybackSnapshot liveProgram = captureProgramSnapshot();
        if (liveProgram.valid) return liveProgram;
    }
    // Prefer the timestamp captured with the pixels currently visible in the
    // input tile. The periodic history timer is deliberately lower priority.
    if (const auto it = m_sourceThumbnailSnapshots.find(source.id);
        it != m_sourceThumbnailSnapshots.end() && it->second.valid) return it->second;
    if (const auto it = m_lastProgramSnapshots.find(source.id); it != m_lastProgramSnapshots.end()) return it->second;

    PlaybackSnapshot snapshot;
    snapshot.sourceId = source.id;
    snapshot.looping = isVideoOrYouTubeVod(source);
    snapshot.valid = true;
    return snapshot;
}

void ObsDualMediaTestWindow::rememberProgramSnapshot(const PlaybackSnapshot& snapshot) {
    if (!snapshot.valid || snapshot.sourceId == 0) return;
    m_lastProgramSnapshots[snapshot.sourceId] = snapshot;
}

bool ObsDualMediaTestWindow::openCatalogSource(ObsPlaybackBackend& backend, uint64_t sourceId, bool startPaused) {
    auto source = m_sourceCatalog->find(sourceId);
    if (!source) {
        LOG_ERROR("OBS app: Catalog source #{} is unavailable.", sourceId);
        return false;
    }
    return backend.open(*source, startPaused);
}

bool ObsDualMediaTestWindow::isCatalogSourceAvailable(uint64_t sourceId) const {
    return sourceId != 0 && m_sourceCatalog && m_sourceCatalog->find(sourceId).has_value();
}

void ObsDualMediaTestWindow::clearPreviewSource() {
    destroyDisplay(m_preview);
    if (m_preview.backend) {
        m_preview.backend->close();
        m_preview.backend->setAudioOutputEnabled(false);
    }
    m_preview.thumbnailGeneration.fetch_add(1);
    m_preview.thumbnailSourceId.store(0);
    m_preview.thumbnailCaptureContinuous.store(false);
    m_preview.thumbnailCaptureEnabled.store(false);
    m_preview.thumbnailUpdatePending.store(false);
    m_stagedPreviewSnapshot = {};
    m_stagedPreviewFrame = {};
    m_stagedPreviewFrameSourceId = 0;
    m_previewSourceId = 0;
    m_previewTransportStarted = false;
    m_previewRuntimeMatchesStagedFrame = false;
    m_preview.seekSlider->setValue(0);
    m_preview.seekSlider->setEnabled(false);
    m_preview.loopButton->setEnabled(true);
    m_preview.resetButton->setEnabled(false);
    m_preview.playPauseButton->setEnabled(true);
    m_preview.stagedFrameLabel->setPixmap({});
    m_preview.stagedFrameLabel->clear();
    if (m_preview.videoStack) m_preview.videoStack->setCurrentWidget(m_preview.stagedFrameLabel);
}

void ObsDualMediaTestWindow::clearProgramSource() {
    rememberProgramSnapshot(captureProgramSnapshot());
    destroyDisplay(m_program);
    if (m_program.backend) {
        m_program.backend->resetRenderSource();
        m_program.backend->close();
    }
    setProgramSourceId(0);
}

void ObsDualMediaTestWindow::togglePanelPlayback(Panel& panel) {
    if (&panel == &m_preview && (!panel.backend || !panel.backend->isOpen())) {
        openStagedPreview(true);
        return;
    }
    if (&panel == &m_preview && panel.backend) {
        panel.backend->setRenderMode(ObsRenderMode::AspectFit);
    }
    if (!panel.backend || !panel.backend->supportsTransport()) return;
    const bool pauseRequested = !(&panel == &m_preview && !m_previewTransportStarted) &&
        panel.backend->state() == ObsPlaybackState::Playing;
    if (&panel == &m_preview && !pauseRequested && !m_previewTransportStarted &&
        m_stagedPreviewSnapshot.valid && !m_previewRuntimeMatchesStagedFrame) {
        panel.backend->seekMs(m_stagedPreviewSnapshot.positionMs);
    }
    if (pauseRequested) panel.backend->pause();
    else panel.backend->play();

    if (&panel == &m_preview) {
        if (!pauseRequested && panel.videoStack) {
            panel.videoStack->setCurrentWidget(panel.videoSurface);
            resizeDisplay(panel);
            m_previewTransportStarted = true;
            m_previewRuntimeMatchesStagedFrame = false;
        }
        const auto source = m_sourceCatalog->find(m_previewSourceId);
        const bool captureVisual = source && (isVideoOrYouTubeVod(*source) ||
            source->type == ObsCatalogSourceType::ImageFile || isLiveStreamSource(*source));
        const bool captureContinuous = !pauseRequested && source &&
            (isVideoOrYouTubeVod(*source) || isLiveStreamSource(*source));
        panel.thumbnailGeneration.fetch_add(1);
        panel.thumbnailSourceId.store(m_previewSourceId);
        panel.thumbnailCaptureContinuous.store(captureContinuous);
        panel.thumbnailCaptureEnabled.store(captureVisual);
        panel.thumbnailUpdatePending.store(false);
        panel.thumbnailFrameCounter = 0;
        panel.thumbnailStagedFrameCount = 0;
    }
}

void ObsDualMediaTestWindow::togglePanelLoop(Panel& panel) {
    if (&panel == &m_preview && (!panel.backend || !panel.backend->isOpen() || !m_previewTransportStarted)) {
        if (!m_stagedPreviewSnapshot.valid) return;
        m_stagedPreviewSnapshot.looping = !m_stagedPreviewSnapshot.looping;
        if (panel.backend && panel.backend->isOpen() && panel.backend->supportsTransport()) {
            panel.backend->setLooping(m_stagedPreviewSnapshot.looping);
        }
        panel.loopButton->setProperty("loopActive", m_stagedPreviewSnapshot.looping);
        panel.loopButton->style()->unpolish(panel.loopButton);
        panel.loopButton->style()->polish(panel.loopButton);
        return;
    }
    if (panel.backend && panel.backend->supportsTransport()) panel.backend->setLooping(!panel.backend->isLooping());
}

void ObsDualMediaTestWindow::seekPanel(Panel& panel, int64_t deltaMs) {
    if (&panel == &m_preview && (!panel.backend || !panel.backend->isOpen() || !m_previewTransportStarted)) {
        if (!m_stagedPreviewSnapshot.valid || m_stagedPreviewSnapshot.durationMs <= 0) return;
        requestStagedPreviewSeek(m_stagedPreviewSnapshot.positionMs + deltaMs);
        return;
    }
    if (panel.backend && panel.backend->supportsTransport()) panel.backend->seekMs(panel.backend->positionMs() + deltaMs);
}

void ObsDualMediaTestWindow::requestStagedPreviewSeek(int64_t positionMs) {
    if (!m_stagedPreviewSnapshot.valid || m_stagedPreviewSnapshot.durationMs <= 0) return;
    const int64_t target = std::clamp(positionMs, int64_t{0}, m_stagedPreviewSnapshot.durationMs);
    m_stagedPreviewSnapshot.positionMs = target;
    m_previewRuntimeMatchesStagedFrame = false;
    ++m_previewSeekGeneration;

    if (m_preview.seekSlider && !m_preview.sliderDragging) {
        m_preview.seekSlider->setValue(static_cast<int>(
            target * 1000 / m_stagedPreviewSnapshot.durationMs));
    }
    if (m_preview.timeLabel) {
        m_preview.timeLabel->setText(formatTimeline(target, m_stagedPreviewSnapshot.durationMs));
    }
    // Debounce GPU readback while the operator scrubs rapidly. The playhead
    // and time text remain immediate; the high-resolution paused frame follows
    // after the pointer rests briefly.
    if (m_previewSeekTimer) m_previewSeekTimer->start();
}

void ObsDualMediaTestWindow::applyStagedPreviewSeek() {
    if (m_closing || m_previewTransportStarted || !m_stagedPreviewSnapshot.valid ||
        !m_preview.backend || !m_preview.backend->isOpen() || !m_preview.backend->supportsTransport()) return;

    const uint64_t generation = m_previewSeekGeneration;
    const uint64_t sourceId = m_stagedPreviewSnapshot.sourceId;
    const int64_t target = m_stagedPreviewSnapshot.positionMs;
    m_preview.backend->setAudioOutputEnabled(false);
    m_preview.backend->pause();
    if (!m_preview.backend->seekMs(target)) return;
    m_preview.backend->enforcePendingPause();

    QTimer::singleShot(90, this, [this, generation, sourceId, target] {
        if (m_closing || generation != m_previewSeekGeneration || m_previewTransportStarted ||
            m_stagedPreviewSnapshot.sourceId != sourceId || m_stagedPreviewSnapshot.positionMs != target ||
            !m_preview.backend || !m_preview.backend->isOpen()) return;
        m_preview.backend->enforcePendingPause();
        const QImage frame = captureBackendStill(*m_preview.backend);
        if (frame.isNull()) {
            if (m_previewSeekTimer) m_previewSeekTimer->start(70);
            return;
        }

        PlaybackSnapshot snapshot = m_stagedPreviewSnapshot;
        const int64_t backendDuration = m_preview.backend->durationMs();
        if (backendDuration > 0) snapshot.durationMs = backendDuration;
        snapshot.positionMs = target;
        snapshot.looping = m_preview.backend->isLooping();
        snapshot.valid = true;
        m_stagedPreviewSnapshot = snapshot;
        showSourceThumbnail(sourceId, frame, snapshot, true);
        m_stagedPreviewFrame = QPixmap::fromImage(frame);
        m_stagedPreviewFrameSourceId = sourceId;
        m_previewRuntimeMatchesStagedFrame = true;
        updateStagedPreviewFrame();
        if (m_preview.videoStack) m_preview.videoStack->setCurrentWidget(m_preview.stagedFrameLabel);
        LOG_INFO("OBS app: PVW paused seek rendered source #{} at {} ms without autoplay.", sourceId, target);
    });
}

void ObsDualMediaTestWindow::resetPanel(Panel& panel) {
    if (&panel == &m_preview && (!panel.backend || !panel.backend->isOpen() || !m_previewTransportStarted)) {
        if (!m_stagedPreviewSnapshot.valid) return;
        requestStagedPreviewSeek(0);
        return;
    }
    if (panel.backend && panel.backend->isLiveInput()) {
        panel.backend->restart();
        return;
    }
    if (panel.backend && panel.backend->supportsTransport()) panel.backend->seekMs(0);
}

bool ObsDualMediaTestWindow::promotePreviewToProgram(const char* operation) {
    if (m_fadeActive) {
        LOG_ERROR("OBS dual media: {} rejected while FADE is active.", operation);
        return false;
    }
    if (!m_program.backend || !m_preview.backend) {
        LOG_ERROR("OBS dual media: {} rejected because preview is unavailable.", operation);
        return false;
    }

    const bool incomingTransportStarted = m_previewTransportStarted;
    const PlaybackSnapshot incoming = capturePreviewSnapshot();
    PlaybackSnapshot outgoing = captureProgramSnapshot();
    QImage outgoingFrame;
    if (!incoming.valid) {
        LOG_ERROR("OBS dual media: {} rejected because the PVW cue is unavailable.", operation);
        return false;
    }

    if (m_playlistMode) stopPlaylist();

    const auto incomingSource = m_sourceCatalog ? m_sourceCatalog->find(incoming.sourceId) : std::nullopt;
    const bool isVideo = incomingSource && isVideoOrYouTubeVod(*incomingSource);
    const bool targetLooping = isVideo ? true : incoming.looping;

    const bool shouldSwap = std::string_view(operation) == "CUT";
    rememberProgramSnapshot(outgoing);

    // If PVW already owns a live decoder, transfer that exact runtime/view to
    // PGM. No close/open/seek cycle means the OBS media clock and decoded frame
    // queue continue uninterrupted across the switch boundary.
    if (m_preview.backend->isOpen()) {
        if (!incomingTransportStarted && m_preview.backend->supportsTransport()) {
            // The hidden preloader may preroll internally even while libobs
            // reports Paused. Reset it to the operator's saved cue immediately
            // before transferring the runtime; do not capture the preroll clock.
            m_preview.backend->pause();
            if (!m_previewRuntimeMatchesStagedFrame) m_preview.backend->seekMs(incoming.positionMs);
        }
        if (shouldSwap && outgoing.valid) {
            if (m_program.backend->supportsTransport()) {
                m_program.backend->pause();
                outgoing = captureProgramSnapshot();
                rememberProgramSnapshot(outgoing);
            }
            outgoingFrame = captureBackendStill(*m_program.backend);
            if (!outgoingFrame.isNull()) showSourceThumbnail(outgoing.sourceId, outgoingFrame, outgoing, true);
            // Keep both swapchains alive. Removing callbacks forms a short
            // render-thread synchronization point; the pointer swap then takes
            // effect on the very next OBS display frame.
            if (m_preview.display) obs_display_remove_draw_callback(m_preview.display, draw, &m_preview);
            if (m_program.display) obs_display_remove_draw_callback(m_program.display, draw, &m_program);
            m_program.backend->setAudioOutputEnabled(false);
            m_preview.backend->setAudioOutputEnabled(true);
            std::swap(m_preview.backend, m_program.backend);

            m_program.backend->setRenderMode(m_selectedProgramRenderMode);
            m_program.backend->setLooping(targetLooping);
            m_program.backend->setVolume(m_program.audioMuted ? 0.0f : m_program.volume);
            setProgramSourceId(incoming.sourceId, false);

            m_preview.backend->setRenderMode(ObsRenderMode::AspectFit);
            m_preview.backend->setVolume(m_preview.audioMuted ? 0.0f : m_preview.volume);
            m_previewSourceId = outgoing.sourceId;
            // PVW is a frozen representation of the old PGM at the CUT
            // boundary, except for live RTSP cameras which remain live on PVW.
            const auto outgoingCatalogSource = m_sourceCatalog ? m_sourceCatalog->find(outgoing.sourceId) : std::nullopt;
            const bool outgoingIsLive = outgoingCatalogSource &&
                isLiveStreamSource(*outgoingCatalogSource);
            m_previewTransportStarted = outgoingIsLive;
            m_previewRuntimeMatchesStagedFrame = !outgoingIsLive;
            m_stagedPreviewSnapshot = outgoing;
            m_stagedPreviewFrame = QPixmap::fromImage(outgoingFrame);
            m_stagedPreviewFrameSourceId = outgoing.sourceId;
            if (outgoingCatalogSource) {
                m_preview.thumbnailGeneration.fetch_add(1);
                m_preview.thumbnailSourceId.store(outgoing.sourceId);
                m_preview.thumbnailCaptureEnabled.store(outgoingIsLive);
                m_preview.thumbnailCaptureContinuous.store(outgoingIsLive);
                m_preview.thumbnailUpdatePending.store(false);
                m_preview.thumbnailFrameCounter = 0;
                m_preview.thumbnailStagedFrameCount = 0;
            }
            if (m_preview.display) obs_display_add_draw_callback(m_preview.display, draw, &m_preview);
            else initializeDisplay(m_preview);
            if (m_program.display) obs_display_add_draw_callback(m_program.display, draw, &m_program);
            else initializeDisplay(m_program);
            if (outgoingIsLive && m_preview.videoStack) {
                m_preview.videoStack->setCurrentWidget(m_preview.videoSurface);
            } else {
                updateStagedPreviewFrame();
            }
            // Publish the exact paused PVW frame to PGM first, then advance its
            // clock. Starting playback while both draw callbacks were detached
            // let the decoder move ahead before the switch became visible.
            if (m_program.backend->supportsTransport()) m_program.backend->play();
            refreshCatalogUi();
            LOG_INFO("OBS dual media: CUT transferred native runtimes without recreating decoders; PGM={} ms PVW={} ms.",
                     incoming.positionMs, outgoing.positionMs);
        } else {
            destroyDisplay(m_preview);
            if (m_program.display) obs_display_remove_draw_callback(m_program.display, draw, &m_program);
            auto incomingRuntime = std::move(m_preview.backend);
            m_preview.backend = std::make_unique<ObsPlaybackBackend>(m_context);
            m_preview.backend->setAudioOutputEnabled(false);
            m_preview.backend->setVolume(m_preview.audioMuted ? 0.0f : m_preview.volume);

            // QUICK PLAY replaces PGM but still preserves its exact paused
            // runtime for a later input-tile recall. Closing it here forced a
            // new keyframe seek (commonly about three seconds backwards).
            if (outgoing.valid && m_program.backend->isOpen()) {
                if (m_program.backend->supportsTransport()) m_program.backend->pause();
                outgoing = captureProgramSnapshot();
                outgoingFrame = captureBackendStill(*m_program.backend);
                rememberProgramSnapshot(outgoing);
                if (!outgoingFrame.isNull()) {
                    showSourceThumbnail(outgoing.sourceId, outgoingFrame, outgoing, true);
                }
                m_program.backend->resetRenderSource();
                m_program.backend->setAudioOutputEnabled(false);
                if (m_program.backend->supportsTransport()) {
                    cachePausedRuntime(outgoing.sourceId, std::move(m_program.backend));
                } else {
                    m_program.backend->close();
                }
            } else {
                m_program.backend->setAudioOutputEnabled(false);
                m_program.backend->close();
            }
            m_program.backend = std::move(incomingRuntime);
            m_program.backend->setRenderMode(m_selectedProgramRenderMode);
            m_program.backend->setLooping(targetLooping);
            m_program.backend->setVolume(m_program.audioMuted ? 0.0f : m_program.volume);
            m_program.backend->setAudioOutputEnabled(true);
            setProgramSourceId(incoming.sourceId, false);
            if (m_program.display) obs_display_add_draw_callback(m_program.display, draw, &m_program);
            else initializeDisplay(m_program);
            if (m_program.backend->supportsTransport()) m_program.backend->play();
            stagePreviewSnapshot(incoming);
            LOG_INFO("OBS dual media: {} transferred the native PVW runtime to PGM at {} ms.",
                     operation, incoming.positionMs);
        }

        QTimer::singleShot(1000, this, [this, operation] {
            if (m_closing) return;
            const PlaybackSnapshot preview = capturePreviewSnapshot();
            const PlaybackSnapshot program = captureProgramSnapshot();
            LOG_INFO("OBS dual media: {} runtime-transfer result PVW #{} position={} ms | PGM #{} position={} ms.",
                     operation, preview.sourceId, preview.positionMs, program.sourceId, program.positionMs);
        });
        return true;
    }

    // Cue-only PVW has no runtime to transfer, so create PGM from its saved
    // snapshot. This path is used only before the operator starts PVW playback.
    m_program.backend->close();
    m_program.backend->setAudioOutputEnabled(true);
    m_program.backend->setLooping(targetLooping);
    if (!openCatalogSource(*m_program.backend, incoming.sourceId, true)) {
        LOG_ERROR("OBS dual media: {} failed to create Program runtime from Preview asset.", operation);
        m_program.statusLabel->setText(localized("Không thể chuyển nguồn lên Program.", "Program promotion failed."));
        return false;
    }

    if (m_program.backend->supportsTransport()) m_program.backend->seekMs(incoming.positionMs);
    initializeDisplay(m_program);
    resizeDisplay(m_program);
    m_program.backend->play();
    setProgramSourceId(incoming.sourceId);
    if (shouldSwap && outgoing.valid) stagePreviewSnapshot(outgoing);
    if (shouldSwap) {
        LOG_INFO("OBS dual media: CUT swapped PVW -> PGM at {} ms and PGM -> PVW at {} ms.",
                 incoming.positionMs, outgoing.positionMs);
    } else {
        LOG_INFO("OBS dual media: {} promoted PVW -> PGM at {} ms; PVW was kept unchanged.",
                 operation, incoming.positionMs);
    }

    QTimer::singleShot(1000, this, [this, operation] {
        if (m_closing) return;
        const PlaybackSnapshot preview = capturePreviewSnapshot();
        const PlaybackSnapshot program = captureProgramSnapshot();
        LOG_INFO("OBS dual media: {} result PVW #{} position={} ms | PGM #{} position={} ms.",
                 operation, preview.sourceId, preview.positionMs, program.sourceId, program.positionMs);
    });
    return true;
}

bool ObsDualMediaTestWindow::fadePreviewToProgram() {
    if (m_fadeActive || !m_program.backend || !m_preview.backend) {
        LOG_ERROR("OBS dual media: FADE rejected because a transition is active or Preview is unavailable.");
        return false;
    }

    const bool incomingTransportStarted = m_previewTransportStarted;
    const PlaybackSnapshot incomingSnapshot = capturePreviewSnapshot();
    const PlaybackSnapshot outgoingSnapshot = captureProgramSnapshot();
    if (!incomingSnapshot.valid) {
        LOG_ERROR("OBS dual media: FADE rejected because the PVW cue is unavailable.");
        return false;
    }
    if (m_playlistMode) stopPlaylist();
    const uint32_t duration = static_cast<uint32_t>(m_fadeDuration->currentData().toUInt());
    rememberProgramSnapshot(outgoingSnapshot);

    const bool transferPreviewRuntime = m_preview.backend->isOpen();
    std::unique_ptr<ObsPlaybackBackend> incoming;
    if (transferPreviewRuntime) {
        if (!incomingTransportStarted && m_preview.backend->supportsTransport()) {
            m_preview.backend->pause();
            if (!m_previewRuntimeMatchesStagedFrame) m_preview.backend->seekMs(incomingSnapshot.positionMs);
        }
        destroyDisplay(m_preview);
        incoming = std::move(m_preview.backend);
        m_preview.backend = std::make_unique<ObsPlaybackBackend>(m_context);
        m_previewTransportStarted = false;
        m_previewRuntimeMatchesStagedFrame = false;
        m_preview.backend->setAudioOutputEnabled(false);
        m_preview.backend->setVolume(m_preview.audioMuted ? 0.0f : m_preview.volume);
    } else {
        incoming = std::make_unique<ObsPlaybackBackend>(m_context);
    }
    const auto incomingSource = m_sourceCatalog ? m_sourceCatalog->find(incomingSnapshot.sourceId) : std::nullopt;
    const bool isVideo = incomingSource && isVideoOrYouTubeVod(*incomingSource);
    incoming->setRenderMode(m_selectedProgramRenderMode);
    incoming->setVolume(m_program.audioMuted ? 0.0f : m_program.volume);
    // Prepare incoming media silently, then transfer the single WASAPI monitor atomically at FADE start.
    incoming->setAudioOutputEnabled(false);
    incoming->setLooping(isVideo ? true : incomingSnapshot.looping);
    if (!transferPreviewRuntime && !openCatalogSource(*incoming, incomingSnapshot.sourceId, true)) {
        LOG_ERROR("OBS dual media: FADE failed to create incoming Program runtime.");
        return false;
    }
    if (!transferPreviewRuntime && incoming->supportsTransport()) incoming->seekMs(incomingSnapshot.positionMs);

    const auto restoreTransferredPreview = [this, &incoming, transferPreviewRuntime] {
        if (!transferPreviewRuntime || !incoming) return;
        incoming->setAudioOutputEnabled(false);
        incoming->setRenderMode(ObsRenderMode::AspectFit);
        incoming->setVolume(m_preview.audioMuted ? 0.0f : m_preview.volume);
        m_preview.backend = std::move(incoming);
        initializeDisplay(m_preview);
        resizeDisplay(m_preview);
    };

    obs_source_t* transition = obs_source_create("fade_transition", "MediaSwitcher Fade", nullptr, nullptr);
    if (!transition) {
        LOG_ERROR("OBS dual media: FADE could not create OBS fade_transition source.");
        if (transferPreviewRuntime) restoreTransferredPreview();
        else incoming->close();
        return false;
    }

    // libobs owns the visual interpolation; the outgoing Program is staged back into PVW at completion.
    if (m_preview.backend->isOpen() && m_preview.backend->supportsTransport()) m_preview.backend->pause();
    m_program.backend->setAudioOutputEnabled(false);
    incoming->setAudioOutputEnabled(true);
    // The incoming source must own the WASAPI monitor before its first play.
    // Starting it silently and attaching the monitor afterward can leave the
    // new Program video live without an audio output after a FADE.
    incoming->play();
    obs_transition_set(transition, m_program.backend->nativeSource());
    incoming->setRenderSource(transition);
    m_program.fadeVideoCompleted.store(false);
    signal_handler_connect(obs_source_get_signal_handler(transition), "source_transition_video_stop", onFadeVideoStopped,
                           &m_program.fadeVideoCompleted);
    if (!obs_transition_start(transition, OBS_TRANSITION_MODE_AUTO, duration, incoming->nativeSource())) {
        LOG_ERROR("OBS dual media: FADE failed to start OBS transition.");
        signal_handler_disconnect(obs_source_get_signal_handler(transition), "source_transition_video_stop", onFadeVideoStopped,
                                  &m_program.fadeVideoCompleted);
        incoming->resetRenderSource();
        obs_transition_clear(transition);
        obs_source_release(transition);
        if (transferPreviewRuntime) restoreTransferredPreview();
        else incoming->close();
        return false;
    }

    m_program.fadeOutgoing = std::move(m_program.backend);
    m_fadeOutgoingSourceId = outgoingSnapshot.sourceId;
    m_fadeOutgoingSnapshot = outgoingSnapshot;
    m_program.backend = std::move(incoming);
    m_program.fadeTransition = transition;
    m_fadeActive = true;
    m_quickPlayButton->setEnabled(false);
    m_cutButton->setEnabled(false);
    m_fadeButton->setEnabled(false);
    m_fadeDuration->setEnabled(false);
    setProgramSourceId(incomingSnapshot.sourceId);
    LOG_INFO("OBS dual media: FADE started for {} ms. PVW paused at {} ms; incoming PGM started with audio monitoring at the same position.",
             duration, incomingSnapshot.positionMs);
    if (transferPreviewRuntime) {
        LOG_INFO("OBS dual media: FADE preserved the native PVW runtime and media clock without decoder recreation.");
    }
    return true;
}

void ObsDualMediaTestWindow::finishFadeIfComplete() {
    if (!m_fadeActive || !m_program.fadeTransition || m_fadeCleanupQueued) return;

    const bool videoStopSignalReceived = m_program.fadeVideoCompleted.load();
    const float transitionTime = obs_transition_get_time(m_program.fadeTransition);
    if (!videoStopSignalReceived && transitionTime < 1.0f) return;

    if (!videoStopSignalReceived) {
        LOG_WARN("OBS dual media: FADE reached libobs transition time {} without video-stop signal; finalizing PGM UI.",
                 transitionTime);
    }

    // The incoming source has been playing since the FADE began.  Detach the
    // transition from the visible view first, then release transition and old
    // decoder on the next GUI turn.  Calling play() again or freeing all three
    // objects in this render-adjacent callback caused the visible end-of-fade
    // hitch reported by operators.
    m_program.backend->resetRenderSource();
    m_fadeCleanupQueued = true;
    QTimer::singleShot(0, this, [this] {
        if (m_closing) return;
        releaseFadeTransition();
        if (m_program.fadeOutgoing) {
            // The old PGM keeps running for the duration of the dissolve. Its
            // PVW cue therefore belongs to the fade-end boundary, not the
            // timestamp captured when FADE started.
            if (m_program.fadeOutgoing->supportsTransport()) m_program.fadeOutgoing->pause();
            PlaybackSnapshot frozen = m_fadeOutgoingSnapshot;
            frozen.sourceId = m_fadeOutgoingSourceId;
            frozen.positionMs = m_program.fadeOutgoing->positionMs();
            frozen.durationMs = m_program.fadeOutgoing->durationMs();
            frozen.looping = m_program.fadeOutgoing->isLooping();
            frozen.valid = isCatalogSourceAvailable(frozen.sourceId);
            const QImage frozenFrame = captureBackendStill(*m_program.fadeOutgoing);
            rememberProgramSnapshot(frozen);
            if (!frozenFrame.isNull()) showSourceThumbnail(frozen.sourceId, frozenFrame, frozen, true);

            if (frozen.valid) {
                if (m_preview.backend) m_preview.backend->close();
                m_preview.backend = std::move(m_program.fadeOutgoing);
                m_preview.backend->setAudioOutputEnabled(false);
                m_preview.backend->setRenderMode(ObsRenderMode::AspectFit);
                m_preview.backend->setVolume(m_preview.audioMuted ? 0.0f : m_preview.volume);
                const auto frozenSource = m_sourceCatalog ? m_sourceCatalog->find(frozen.sourceId) : std::nullopt;
                const bool frozenIsLive = frozenSource && isLiveStreamSource(*frozenSource);
                m_previewSourceId = frozen.sourceId;
                m_previewTransportStarted = frozenIsLive;
                m_previewRuntimeMatchesStagedFrame = !frozenIsLive;
                m_stagedPreviewSnapshot = frozen;
                m_stagedPreviewFrame = QPixmap::fromImage(frozenFrame);
                m_stagedPreviewFrameSourceId = frozen.sourceId;
                m_preview.thumbnailGeneration.fetch_add(1);
                m_preview.thumbnailSourceId.store(frozen.sourceId);
                m_preview.thumbnailCaptureEnabled.store(frozenIsLive);
                m_preview.thumbnailCaptureContinuous.store(frozenIsLive);
                m_preview.thumbnailUpdatePending.store(false);
                m_preview.thumbnailFrameCounter = 0;
                m_preview.thumbnailStagedFrameCount = 0;
                initializeDisplay(m_preview);
                resizeDisplay(m_preview);
                if (frozenIsLive && m_preview.videoStack) {
                    m_preview.videoStack->setCurrentWidget(m_preview.videoSurface);
                } else {
                    updateStagedPreviewFrame();
                }
                refreshCatalogUi();
            } else {
                m_program.fadeOutgoing->close();
                m_program.fadeOutgoing.reset();
            }
            m_fadeOutgoingSnapshot = {};
            m_fadeOutgoingSourceId = 0;
        }
        m_fadeActive = false;
        m_fadeCleanupQueued = false;
        m_quickPlayButton->setEnabled(true);
        m_cutButton->setEnabled(true);
        m_fadeButton->setEnabled(true);
        m_fadeDuration->setEnabled(true);
        LOG_INFO("OBS dual media: FADE completed without restarting the active Program source.");
    });
}

void ObsDualMediaTestWindow::releaseFadeTransition() {
    if (!m_program.fadeTransition) return;
    signal_handler_disconnect(obs_source_get_signal_handler(m_program.fadeTransition), "source_transition_video_stop",
                              onFadeVideoStopped, &m_program.fadeVideoCompleted);
    obs_transition_clear(m_program.fadeTransition);
    obs_source_release(m_program.fadeTransition);
    m_program.fadeTransition = nullptr;
}


void ObsDualMediaTestWindow::addCatalogSource() {
    addCatalogFiles(-1);
}

void ObsDualMediaTestWindow::addCatalogFiles(int sourceTypeFilter) {
    QString dialogTitle = localized("Thêm nguồn media", "Add media inputs");
    QString nameFilter = localized(
        "Tệp media (*.mp4 *.mkv *.mov *.avi *.m4v *.webm *.mp3 *.wav *.flac *.aac *.m4a *.ogg *.opus);;"
        "Video (*.mp4 *.mkv *.mov *.avi *.m4v *.webm);;"
        "Âm thanh (*.mp3 *.wav *.flac *.aac *.m4a *.ogg *.opus)",
        "Media files (*.mp4 *.mkv *.mov *.avi *.m4v *.webm *.mp3 *.wav *.flac *.aac *.m4a *.ogg *.opus);;"
        "Video (*.mp4 *.mkv *.mov *.avi *.m4v *.webm);;"
        "Audio (*.mp3 *.wav *.flac *.aac *.m4a *.ogg *.opus)");

    if (sourceTypeFilter == static_cast<int>(ObsCatalogSourceType::VideoFile)) {
        dialogTitle = localized("Thêm nguồn video", "Add video files");
        nameFilter = localized("Tệp video (*.mp4 *.mkv *.mov *.avi *.m4v *.webm)",
                               "Video files (*.mp4 *.mkv *.mov *.avi *.m4v *.webm)");
    } else if (sourceTypeFilter == static_cast<int>(ObsCatalogSourceType::AudioFile)) {
        dialogTitle = localized("Thêm nguồn âm thanh", "Add audio files");
        nameFilter = localized("Tệp âm thanh (*.mp3 *.wav *.flac *.aac *.m4a *.ogg *.opus)",
                               "Audio files (*.mp3 *.wav *.flac *.aac *.m4a *.ogg *.opus)");
    } else if (sourceTypeFilter == static_cast<int>(ObsCatalogSourceType::ImageFile)) {
        dialogTitle = localized("Thêm nguồn hình ảnh", "Add image files");
        nameFilter = localized("Tệp hình ảnh (*.jpg *.jpeg *.png *.bmp *.webp *.gif *.tiff)",
                               "Image files (*.jpg *.jpeg *.png *.bmp *.webp *.gif *.tiff)");
    }

    QFileDialog dialog(this, dialogTitle);
    dialog.setFileMode(QFileDialog::ExistingFiles);
    dialog.setNameFilter(nameFilter);
    if (dialog.exec() != QDialog::Accepted) return;

    const QStringList paths = dialog.selectedFiles();
    if (paths.isEmpty()) return;
    uint64_t firstAddedSourceId = 0;
    std::vector<uint64_t> addedSourceIds;
    addedSourceIds.reserve(static_cast<size_t>(paths.size()));
    for (const QString& path : paths) {
        const uint64_t id = m_sourceCatalog->add(std::filesystem::path(path.toStdWString()));
        if (firstAddedSourceId == 0) firstAddedSourceId = id;
        addedSourceIds.push_back(id);
        const auto source = m_sourceCatalog->find(id);
        LOG_INFO("OBS source catalog: added {} source #{}.", source ? obsCatalogSourceTypeName(source->type) : "UNKNOWN", id);
    }
    if (m_sourceTypeFilter && sourceTypeFilter >= 0) {
        const int activeFilter = m_sourceTypeFilter->currentData().toInt();
        if (activeFilter >= 0 && activeFilter != sourceTypeFilter) {
            const int targetIndex = m_sourceTypeFilter->findData(sourceTypeFilter);
            if (targetIndex >= 0) {
                const QSignalBlocker blocker(m_sourceTypeFilter);
                m_sourceTypeFilter->setCurrentIndex(targetIndex);
            }
        }
    }
    if (const auto firstAddedSource = m_sourceCatalog->find(firstAddedSourceId)) {
        stagePreviewSource(*firstAddedSource);
        LOG_INFO("OBS source catalog: opened first added source #{} as a paused OBS PVW source.", firstAddedSourceId);
    } else {
        refreshCatalogUi();
    }
    // Every catalog item gets an independent background poster. The PVW frame
    // tap remains an upgrade path, but it must never be the only producer: a
    // paused/covered native surface may not deliver the three GPU frames needed
    // by the asynchronous readback ring.
    for (const uint64_t id : addedSourceIds) {
        if (const auto source = m_sourceCatalog->find(id)) {
            ObsThumbnailService::instance().request(source->id, source->path, source->type);
        }
    }
    if (ObsMediaOptimizerService::isOptimizationEnabled()) {
        // Push in reverse order so the first selected source (staged on PVW) stays at the head of the priority queue.
        for (auto it = addedSourceIds.rbegin(); it != addedSourceIds.rend(); ++it) {
            scheduleMediaOptimization(*it, false, true);
        }
    }
    saveWorkspace();
}

void ObsDualMediaTestWindow::addRtspSource() {
    bool accepted = false;
    const QString endpoint = QInputDialog::getText(this, localized("Thêm camera RTSP", "Add RTSP camera"), QStringLiteral("RTSP URL:"),
                                                    QLineEdit::Normal, QStringLiteral("rtsp://"), &accepted).trimmed();
    if (!accepted || endpoint.isEmpty()) return;

    const QUrl url(endpoint);
    const bool validScheme = url.scheme().compare(QStringLiteral("rtsp"), Qt::CaseInsensitive) == 0 ||
        url.scheme().compare(QStringLiteral("rtsps"), Qt::CaseInsensitive) == 0;
    if (!url.isValid() || !validScheme || url.host().isEmpty()) {
        QMessageBox::warning(this, localized("URL RTSP không hợp lệ", "Invalid RTSP URL"),
                             localized("Hãy nhập URL RTSP đầy đủ, ví dụ rtsp://camera-host:554/stream.",
                                       "Enter a complete RTSP URL, for example rtsp://camera-host:554/stream."));
        return;
    }
    const QString suggestedName = url.host() + (url.port() > 0 ? QStringLiteral(":%1").arg(url.port()) : QString{});
    const QString displayName = QInputDialog::getText(this, localized("Đặt tên camera RTSP", "Name RTSP camera"),
                                                       localized("Tên nguồn:", "Input name:"),
                                                       QLineEdit::Normal, suggestedName, &accepted).trimmed();
    if (!accepted) return;
    const uint64_t id = m_sourceCatalog->addRtsp(endpoint.toUtf8().toStdString(),
                                                   (displayName.isEmpty() ? suggestedName : displayName).toUtf8().toStdString());
    LOG_INFO("OBS source catalog: added RTSP source #{} endpoint='{}'.", id, endpoint.toUtf8().constData());
    refreshCatalogUi();
    if (const auto source = m_sourceCatalog->find(id)) stagePreviewSource(*source);
    saveWorkspace();
}

void ObsDualMediaTestWindow::editRtspSource(uint64_t sourceId) {
    if (m_fadeActive || !m_sourceCatalog) return;
    const auto source = m_sourceCatalog->find(sourceId);
    if (!source || source->systemSource || source->type != ObsCatalogSourceType::RtspCamera) return;

    bool accepted = false;
    const QString currentEndpoint = QString::fromUtf8(source->endpoint.c_str());
    const QString endpoint = QInputDialog::getText(
        this, localized("Chỉnh sửa camera RTSP", "Edit RTSP camera"), QStringLiteral("RTSP URL:"),
        QLineEdit::Normal, currentEndpoint, &accepted).trimmed();
    if (!accepted || endpoint.isEmpty()) return;

    const QUrl url(endpoint);
    const bool validScheme = url.scheme().compare(QStringLiteral("rtsp"), Qt::CaseInsensitive) == 0 ||
        url.scheme().compare(QStringLiteral("rtsps"), Qt::CaseInsensitive) == 0;
    if (!url.isValid() || !validScheme || url.host().isEmpty()) {
        QMessageBox::warning(this, localized("URL RTSP không hợp lệ", "Invalid RTSP URL"),
                             localized("Hãy nhập URL RTSP đầy đủ, ví dụ rtsp://camera-host:554/stream.",
                                       "Enter a complete RTSP URL, for example rtsp://camera-host:554/stream."));
        return;
    }
    const QString currentName = QString::fromUtf8(source->displayName.c_str());
    const QString suggestedName = url.host() + (url.port() > 0 ? QStringLiteral(":%1").arg(url.port()) : QString{});
    const QString displayName = QInputDialog::getText(
        this, localized("Đặt tên camera RTSP", "Name RTSP camera"),
        localized("Tên nguồn:", "Input name:"),
        QLineEdit::Normal, currentName.isEmpty() ? suggestedName : currentName, &accepted).trimmed();
    if (!accepted) return;

    if (!m_sourceCatalog->updateRtsp(sourceId, endpoint.toUtf8().toStdString(),
                                     (displayName.isEmpty() ? suggestedName : displayName).toUtf8().toStdString())) {
        return;
    }
    m_sourceThumbnails.erase(sourceId);
    m_sourcePosters.erase(sourceId);
    m_sourceTimelineFrames.erase(sourceId);
    m_sourceThumbnailSnapshots.erase(sourceId);
    m_sourceTimelineFrameSnapshots.erase(sourceId);
    m_sourcesWithTimelineThumbnail.erase(sourceId);
    saveWorkspace();
    LOG_INFO("OBS source catalog: updated RTSP source #{} endpoint='{}'.", sourceId, endpoint.toUtf8().constData());
    retryCatalogSource(sourceId);
}

std::filesystem::path ObsDualMediaTestWindow::youtubeCacheDir() const {
    return std::filesystem::path(Config::getInstance().getWorkspacePath()) / "cache" / "youtube";
}

bool ObsDualMediaTestWindow::promoteSourceDirectlyToMain(uint64_t sourceId, const char* operation) {
    if (m_fadeActive || !m_sourceCatalog) return false;
    const auto source = m_sourceCatalog->find(sourceId);
    if (!source || !isYouTubeSourceReady(*source)) return false;

    if (m_layoutMode == LayoutMode::Triple) {
        if (m_previewSourceId != sourceId || !m_preview.backend || !m_preview.backend->isOpen()) {
            // Stage cue metadata without opening a duplicate decoder on PVW; promotePreviewToZone
            // opens a single background pendingBackend directly for Zone 1 (Main).
            if (m_preview.backend && m_preview.backend->isOpen() && m_previewSourceId != sourceId) {
                if (m_preview.backend->supportsTransport()) {
                    m_preview.backend->pause();
                    cachePausedRuntime(m_previewSourceId, std::move(m_preview.backend));
                    m_preview.backend = std::make_unique<ObsPlaybackBackend>(m_context);
                    m_preview.backend->setAudioOutputEnabled(false);
                    m_preview.backend->setVolume(m_preview.audioMuted ? 0.0f : m_preview.volume);
                } else {
                    m_preview.backend->close();
                }
            }
            m_previewSourceId = sourceId;
            m_previewTransportStarted = false;
            m_previewRuntimeMatchesStagedFrame = false;
            m_stagedPreviewSnapshot = {sourceId, 0, 0, isVideoOrYouTubeVod(*source), true};
            updateStagedPreviewFrame();
            refreshCatalogUi();
            return promotePreviewToZone(1, operation);
        }
    }

    stagePreviewSource(*source);
    if (m_layoutMode == LayoutMode::Triple) {
        return promotePreviewToZone(1, operation);
    }
    return promotePreviewToProgram(operation);
}

void ObsDualMediaTestWindow::addYouTubeSource() {
    if (m_fadeActive || !m_sourceCatalog || !m_youtubeService) return;

    QDialog dialog(this);
    dialog.setWindowTitle(localized("Thêm video YouTube", "Add YouTube Video"));
    dialog.setMinimumWidth(480);

    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout();
    auto* urlEdit = new QLineEdit(&dialog);
    urlEdit->setPlaceholderText(QStringLiteral("https://www.youtube.com/watch?v=..."));
    auto* nameEdit = new QLineEdit(&dialog);
    nameEdit->setPlaceholderText(localized("Để trống để tự lấy tiêu đề video trên YouTube",
                                           "Leave empty to use the YouTube video title"));
    auto* qualityCombo = new QComboBox(&dialog);
    qualityCombo->addItem(QStringLiteral("1080p Full HD (H.264 / MP4)"), 1080);
    qualityCombo->addItem(QStringLiteral("720p HD (H.264 / MP4)"), 720);
    qualityCombo->addItem(QStringLiteral("480p SD (H.264 / MP4)"), 480);

    auto* autoPlayMainCheck = new QCheckBox(
        localized("Tự động phát lên màn Chính (Main) ngay khi sẵn sàng (~1–2s)",
                  "Automatically play on Main screen once ready (~1–2s)"),
        &dialog);
    autoPlayMainCheck->setChecked(true);

    form->addRow(localized("Link YouTube:", "YouTube URL:"), urlEdit);
    form->addRow(localized("Tên hiển thị:", "Display name:"), nameEdit);
    form->addRow(localized("Chất lượng tối đa:", "Max quality:"), qualityCombo);
    layout->addLayout(form);
    layout->addWidget(autoPlayMainCheck);

    auto* prewarmLabel = new QLabel(&dialog);
    prewarmLabel->setWordWrap(true);
    prewarmLabel->setStyleSheet(QStringLiteral("color: #6bc4ff; font-size: 11px; font-weight: 600;"));
    prewarmLabel->hide();
    layout->addWidget(prewarmLabel);

    auto* noteLabel = new QLabel(
        localized("Hệ thống tự động nạp trước luồng 1080p ngay khi dán link để phát tức thì, đồng thời lưu bộ đệm MP4 dưới nền cho Auto-Loop.",
                  "Streams are pre-buffered as soon as you paste a URL for near-instant playback while caching local MP4 in the background for Auto-Loop."),
        &dialog);
    noteLabel->setWordWrap(true);
    noteLabel->setStyleSheet(QStringLiteral("color: #9fb1c4; font-size: 11px;"));
    layout->addWidget(noteLabel);

    auto* prewarmTimer = new QTimer(&dialog);
    prewarmTimer->setSingleShot(true);
    prewarmTimer->setInterval(120);
    const auto triggerPrewarm = [this, urlEdit, qualityCombo, prewarmLabel]() {
        const QString raw = urlEdit->text().trimmed();
        if (!ObsYouTubeService::isValidYouTubeUrl(raw)) {
            m_youtubeService->cancelPrewarm();
            prewarmLabel->hide();
            return;
        }
        prewarmLabel->setStyleSheet(QStringLiteral("color: #6bc4ff; font-size: 11px; font-weight: 600;"));
        prewarmLabel->setText(localized("⚡ Đang phân tích & nạp trước luồng phát...",
                                        "⚡ Resolving & pre-buffering stream..."));
        prewarmLabel->show();
        m_youtubeService->prewarmUrl(raw, qualityCombo->currentData().toInt(), youtubeCacheDir());
    };
    connect(prewarmTimer, &QTimer::timeout, &dialog, triggerPrewarm);
    connect(urlEdit, &QLineEdit::textChanged, &dialog, [prewarmTimer] { prewarmTimer->start(); });
    connect(qualityCombo, &QComboBox::currentIndexChanged, &dialog, [prewarmTimer] { prewarmTimer->start(); });

    connect(m_youtubeService, &ObsYouTubeService::prewarmMetadataReady, &dialog,
            [this, urlEdit, nameEdit, prewarmLabel](const QString& normUrl, const QString& title,
                                                    qint64, bool isLive, bool fromCache) {
        if (ObsYouTubeService::normalizeYouTubeUrl(urlEdit->text()) != normUrl) return;
        if (!title.isEmpty() && nameEdit->text().trimmed().isEmpty()) {
            nameEdit->setPlaceholderText(title);
        }
        if (fromCache) {
            prewarmLabel->setStyleSheet(QStringLiteral("color: #4cd97b; font-size: 11px; font-weight: 600;"));
            prewarmLabel->setText(localized("✓ Đã có sẵn trong bộ đệm — bấm OK để phát tức thì!",
                                            "✓ Ready in local cache — click OK for instant playback!"));
        } else if (isLive) {
            prewarmLabel->setStyleSheet(QStringLiteral("color: #4cd97b; font-size: 11px; font-weight: 600;"));
            prewarmLabel->setText(localized("✓ Đã lấy xong luồng YouTube Live — bấm OK để phát ngay!",
                                            "✓ YouTube Live stream ready — click OK to play immediately!"));
        } else {
            prewarmLabel->setStyleSheet(QStringLiteral("color: #6bc4ff; font-size: 11px; font-weight: 600;"));
            prewarmLabel->setText(localized(
                QStringLiteral("⚡ Đang nạp khung hình đầu: %1").arg(title.isEmpty() ? normUrl : title),
                QStringLiteral("⚡ Buffering first frame: %1").arg(title.isEmpty() ? normUrl : title)));
        }
        prewarmLabel->show();
    });
    connect(m_youtubeService, &ObsYouTubeService::prewarmStreamReady, &dialog,
            [this, urlEdit, prewarmLabel](const QString& normUrl) {
        if (ObsYouTubeService::normalizeYouTubeUrl(urlEdit->text()) != normUrl) return;
        prewarmLabel->setStyleSheet(QStringLiteral("color: #4cd97b; font-size: 11px; font-weight: 600;"));
        prewarmLabel->setText(localized("✓ Đã nạp sẵn khung hình đầu — bấm OK để phát ngay lập tức!",
                                        "✓ First frame buffered — click OK for instant playback!"));
        prewarmLabel->show();
    });

    // Auto-fill from system clipboard if operator already copied a YouTube URL before pressing Ctrl+Y.
    if (const QClipboard* clip = QApplication::clipboard()) {
        const QString clipText = clip->text().trimmed();
        if (ObsYouTubeService::isValidYouTubeUrl(clipText)) {
            urlEdit->setText(clipText);
            urlEdit->selectAll();
            triggerPrewarm();
        }
    }

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted) {
        m_youtubeService->cancelPrewarm();
        return;
    }

    const QString rawUrl = urlEdit->text().trimmed();
    if (!ObsYouTubeService::isValidYouTubeUrl(rawUrl)) {
        m_youtubeService->cancelPrewarm();
        QMessageBox::warning(this, localized("Link YouTube không hợp lệ", "Invalid YouTube URL"),
                             localized("Hãy nhập link YouTube hợp lệ (youtube.com/watch?v=..., youtu.be/..., youtube.com/live/..., hoặc shorts/...).",
                                       "Please enter a valid YouTube URL (youtube.com/watch?v=..., youtu.be/..., youtube.com/live/..., or shorts/...)."));
        return;
    }

    if (ObsYouTubeService::findYtDlpExecutable().isEmpty() &&
        ObsYouTubeService::findPythonWorkerExecutable().isEmpty()) {
        m_youtubeService->cancelPrewarm();
        QMessageBox::warning(this, localized("Thiếu công cụ YouTube", "Missing YouTube Resolver"),
                             localized("Không tìm thấy bộ giải mã YouTube trong thư mục tools của ứng dụng.",
                                       "YouTube resolver tools were not found in the application's tools directory."));
        return;
    }

    const QString url = ObsYouTubeService::normalizeYouTubeUrl(rawUrl);
    const int maxHeight = qualityCombo->currentData().toInt();
    const QString displayName = nameEdit->text().trimmed();
    const uint64_t id = m_sourceCatalog->addYouTube(
        url.toUtf8().toStdString(),
        displayName.toUtf8().toStdString(),
        maxHeight);
    if (id == 0) {
        m_youtubeService->cancelPrewarm();
        return;
    }

    if (autoPlayMainCheck->isChecked()) {
        m_youtubeAutoPlayMainIds.insert(id);
    }
    m_youtubeProgressText[id] = localized("Đang kết nối nhanh...", "Connecting...");
    m_youtubeErrorText.erase(id);
    refreshCatalogUi();
    saveWorkspace();

    LOG_INFO("OBS source catalog: added YouTube source #{} url='{}' maxHeight={}p.",
             id, url.toUtf8().constData(), maxHeight);
    m_youtubeService->prepareSource(id, url, maxHeight, youtubeCacheDir());
}

void ObsDualMediaTestWindow::editYouTubeSource(uint64_t sourceId) {
    if (m_fadeActive || !m_sourceCatalog || !m_youtubeService) return;
    const auto source = m_sourceCatalog->find(sourceId);
    if (!source || source->systemSource || source->type != ObsCatalogSourceType::YouTubeVideo) return;

    QDialog dialog(this);
    dialog.setWindowTitle(localized("Chỉnh sửa nguồn YouTube", "Edit YouTube Source"));
    dialog.setMinimumWidth(460);

    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout();
    auto* urlEdit = new QLineEdit(QString::fromUtf8(source->endpoint.c_str()), &dialog);
    auto* nameEdit = new QLineEdit(QString::fromUtf8(source->displayName.c_str()), &dialog);
    auto* qualityCombo = new QComboBox(&dialog);
    qualityCombo->addItem(QStringLiteral("1080p Full HD (H.264 / MP4)"), 1080);
    qualityCombo->addItem(QStringLiteral("720p HD (H.264 / MP4)"), 720);
    qualityCombo->addItem(QStringLiteral("480p SD (H.264 / MP4)"), 480);
    const int qIdx = qualityCombo->findData(source->maxHeight);
    if (qIdx >= 0) qualityCombo->setCurrentIndex(qIdx);

    auto* autoPlayMainCheck = new QCheckBox(
        localized("Tự động phát lên màn Chính (Main) sau khi cập nhật",
                  "Automatically play on Main screen after updating"),
        &dialog);
    autoPlayMainCheck->setChecked(false);

    form->addRow(localized("Link YouTube:", "YouTube URL:"), urlEdit);
    form->addRow(localized("Tên hiển thị:", "Display name:"), nameEdit);
    form->addRow(localized("Chất lượng tối đa:", "Max quality:"), qualityCombo);
    layout->addLayout(form);
    layout->addWidget(autoPlayMainCheck);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted) return;

    const QString rawUrl = urlEdit->text().trimmed();
    if (!ObsYouTubeService::isValidYouTubeUrl(rawUrl)) {
        QMessageBox::warning(this, localized("Link YouTube không hợp lệ", "Invalid YouTube URL"),
                             localized("Hãy nhập link YouTube hợp lệ.", "Please enter a valid YouTube URL."));
        return;
    }

    const QString url = ObsYouTubeService::normalizeYouTubeUrl(rawUrl);
    const int maxHeight = qualityCombo->currentData().toInt();
    const QString displayName = nameEdit->text().trimmed();
    const bool urlOrQualityChanged = url.toUtf8().toStdString() != source->endpoint || maxHeight != source->maxHeight;
    const std::filesystem::path keptPath = urlOrQualityChanged ? std::filesystem::path{} : source->path;
    const bool keptLive = urlOrQualityChanged ? false : source->isLiveStream;
    const std::string keptLiveUrl = urlOrQualityChanged ? std::string{} : source->liveStreamUrl;

    if (!m_sourceCatalog->updateYouTube(sourceId, url.toUtf8().toStdString(),
                                         displayName.toUtf8().toStdString(),
                                         maxHeight, keptPath, keptLive, keptLiveUrl)) {
        return;
    }

    m_sourceThumbnails.erase(sourceId);
    m_sourcePosters.erase(sourceId);
    m_sourceTimelineFrames.erase(sourceId);
    m_sourceThumbnailSnapshots.erase(sourceId);
    m_sourceTimelineFrameSnapshots.erase(sourceId);
    m_sourcesWithTimelineThumbnail.erase(sourceId);
    removePausedRuntime(sourceId);
    m_youtubeErrorText.erase(sourceId);
    if (autoPlayMainCheck->isChecked()) {
        m_youtubeAutoPlayMainIds.insert(sourceId);
    }

    saveWorkspace();
    refreshCatalogUi();
    m_youtubeService->prepareSource(sourceId, url, maxHeight, youtubeCacheDir());
}

void ObsDualMediaTestWindow::clearYouTubeCache() {
    const std::filesystem::path cacheDir = youtubeCacheDir();
    const QString cacheDirQ = QString::fromStdWString(cacheDir.wstring());
    if (!QDir(cacheDirQ).exists()) {
        QMessageBox::information(this, localized("Bộ nhớ đệm YouTube", "YouTube Cache"),
                                 localized("Thư mục bộ nhớ đệm YouTube hiện đang trống.",
                                           "The YouTube cache folder is currently empty."));
        return;
    }

    std::unordered_set<std::wstring> protectedPaths;
    if (m_sourceCatalog) {
        for (const auto& src : m_sourceCatalog->sources()) {
            if (src.type == ObsCatalogSourceType::YouTubeVideo && !src.path.empty() &&
                (isSourceLiveOnOutput(src.id) || src.id == m_previewSourceId)) {
                protectedPaths.insert(src.path.lexically_normal().wstring());
            }
        }
    }

    qint64 reclaimBytes = 0;
    int fileCount = 0;
    QStringList filesToDelete;
    QDirIterator it(cacheDirQ, QDir::Files);
    while (it.hasNext()) {
        const QString filePath = it.next();
        const QString fileName = it.fileName();
        if (fileName.endsWith(QStringLiteral(".stream.mkv")) ||
            fileName.contains(QStringLiteral(".remux.")) ||
            fileName.endsWith(QStringLiteral(".part.mp4"))) {
            continue;
        }
        const std::wstring norm = std::filesystem::path(filePath.toStdWString()).lexically_normal().wstring();
        if (protectedPaths.contains(norm)) continue;
        reclaimBytes += it.fileInfo().size();
        filesToDelete.push_back(filePath);
        ++fileCount;
    }

    if (fileCount == 0) {
        QMessageBox::information(this, localized("Bộ nhớ đệm YouTube", "YouTube Cache"),
                                 localized("Không có tệp đệm YouTube nào có thể xoá (các tệp đang phát/nạp sẽ được giữ lại).",
                                           "No unused YouTube cache files can be removed (active/staged files are kept)."));
        return;
    }

    const double mb = static_cast<double>(reclaimBytes) / (1024.0 * 1024.0);
    const QMessageBox::StandardButton choice = QMessageBox::question(
        this,
        localized("Dọn bộ nhớ đệm YouTube", "Clear YouTube Cache"),
        localized(QStringLiteral("Sẽ xoá %1 tệp video đệm chưa phát (giải phóng ~%2 MB).\n"
                                 "Các video đang phát trên PGM/PVW được giữ an toàn.\nBạn có muốn tiếp tục?")
                      .arg(fileCount).arg(mb, 0, 'f', 1),
                  QStringLiteral("This will delete %1 unused cached video file(s) (~%2 MB).\n"
                                 "Videos currently live on PGM/PVW are kept safe.\nContinue?")
                      .arg(fileCount).arg(mb, 0, 'f', 1)));
    if (choice != QMessageBox::Yes) return;

    int deleted = 0;
    for (const QString& filePath : filesToDelete) {
        if (QFile::remove(filePath)) ++deleted;
    }
    if (m_sourceCatalog) {
        for (const auto& src : m_sourceCatalog->sources()) {
            if (src.type == ObsCatalogSourceType::YouTubeVideo && !src.isLiveStream &&
                !src.path.empty() && !std::filesystem::is_regular_file(src.path)) {
                m_sourceCatalog->updateYouTube(src.id, src.endpoint, src.displayName, src.maxHeight, {}, false, {});
                removePausedRuntime(src.id);
            }
        }
    }
    saveWorkspace();
    refreshCatalogUi();
    QMessageBox::information(
        this,
        localized("Dọn bộ nhớ đệm YouTube", "YouTube Cache"),
        localized(QStringLiteral("Đã xoá %1 tệp đệm YouTube.").arg(deleted),
                  QStringLiteral("Removed %1 cached YouTube file(s).").arg(deleted)));
}

void ObsDualMediaTestWindow::updateYouTubeTool() {
    if (!m_youtubeService) return;
    if (ObsYouTubeService::findYtDlpExecutable().isEmpty() &&
        ObsYouTubeService::findPythonWorkerExecutable().isEmpty()) {
        QMessageBox::warning(this, localized("Thiếu công cụ yt-dlp", "Missing yt-dlp"),
                             localized("Không tìm thấy bộ giải mã YouTube trong thư mục tools của ứng dụng.",
                                       "YouTube resolver tools were not found in the application's tools directory."));
        return;
    }
    m_youtubeService->updateYtDlp();
    QMessageBox::information(this, localized("Cập nhật yt-dlp", "Update yt-dlp"),
                             localized("Đang kiểm tra và cập nhật yt-dlp ở chế độ nền. Thông báo sẽ hiện khi hoàn tất.",
                                       "Checking for yt-dlp updates in the background. You will be notified when finished."));
}

std::filesystem::path ObsDualMediaTestWindow::mediaOptimizeCacheDir() const {
    return std::filesystem::path(Config::getInstance().getWorkspacePath()) / "cache" / "media";
}

void ObsDualMediaTestWindow::scheduleMediaOptimization(uint64_t sourceId, bool force, bool highPriority) {
    if (!m_mediaOptimizerService || !m_sourceCatalog) return;
    const auto source = m_sourceCatalog->find(sourceId);
    if (!source || source->systemSource) return;
    if (source->type != ObsCatalogSourceType::VideoFile && source->type != ObsCatalogSourceType::ImageFile) return;
    // Zero-transcode default: videos decode natively on GPU via D3D11VA and scale on render.
    // Only auto-optimize oversized still images; keep manual right-click transcode when force=true.
    if (!force && source->type == ObsCatalogSourceType::VideoFile) return;
    if (!force && !source->optimizedPath.empty() && std::filesystem::is_regular_file(source->optimizedPath)) return;
    m_mediaOptimizerService->optimizeSource(source->id, source->path, source->type, mediaOptimizeCacheDir(), force, highPriority);
}

void ObsDualMediaTestWindow::clearMediaOptimizeCache() {
    const std::filesystem::path cacheDir = mediaOptimizeCacheDir();
    const QString cacheDirQ = QString::fromStdWString(cacheDir.wstring());
    if (!QDir(cacheDirQ).exists()) {
        QMessageBox::information(this, localized("Bộ nhớ đệm tối ưu 1080p", "FullHD Proxy Cache"),
                                 localized("Thư mục bộ nhớ đệm tối ưu 1080p hiện đang trống.",
                                           "The FullHD proxy cache folder is currently empty."));
        return;
    }

    std::unordered_set<std::wstring> protectedPaths;
    if (m_sourceCatalog) {
        for (const auto& src : m_sourceCatalog->sources()) {
            if (!src.optimizedPath.empty() && (isSourceLiveOnOutput(src.id) || src.id == m_previewSourceId)) {
                protectedPaths.insert(src.optimizedPath.lexically_normal().wstring());
            }
        }
    }

    qint64 reclaimBytes = 0;
    int fileCount = 0;
    QStringList filesToDelete;
    QDirIterator it(cacheDirQ, QDir::Files);
    while (it.hasNext()) {
        const QString filePath = it.next();
        const QString fileName = it.fileName();
        if (fileName.endsWith(QStringLiteral(".stream.mkv")) ||
            fileName.contains(QStringLiteral(".remux.")) ||
            fileName.endsWith(QStringLiteral(".part.mp4"))) {
            continue;
        }
        const std::wstring norm = std::filesystem::path(filePath.toStdWString()).lexically_normal().wstring();
        if (protectedPaths.contains(norm)) continue;
        reclaimBytes += it.fileInfo().size();
        filesToDelete.push_back(filePath);
        ++fileCount;
    }

    if (fileCount == 0) {
        QMessageBox::information(this, localized("Bộ nhớ đệm tối ưu 1080p", "FullHD Proxy Cache"),
                                 localized("Không có tệp proxy 1080p nào có thể xoá (các nguồn đang phát/nạp được giữ lại).",
                                           "No unused FullHD proxy files can be deleted (active/staged files are kept)."));
        return;
    }

    const double mb = static_cast<double>(reclaimBytes) / (1024.0 * 1024.0);
    const QMessageBox::StandardButton choice = QMessageBox::question(
        this,
        localized("Dọn bộ nhớ đệm tối ưu 1080p", "Clear FullHD Proxy Cache"),
        localized(QStringLiteral("Sẽ xoá %1 tệp tối ưu 1080p chưa phát (giải phóng ~%2 MB).\nBạn có muốn tiếp tục?")
                      .arg(fileCount).arg(mb, 0, 'f', 1),
                  QStringLiteral("Delete %1 unused FullHD proxy file(s) (~%2 MB).\nContinue?")
                      .arg(fileCount).arg(mb, 0, 'f', 1)));
    if (choice != QMessageBox::Yes) return;

    int deleted = 0;
    for (const QString& filePath : filesToDelete) {
        if (QFile::remove(filePath)) ++deleted;
    }
    if (m_sourceCatalog) {
        for (const auto& src : m_sourceCatalog->sources()) {
            if (!src.optimizedPath.empty() && !std::filesystem::is_regular_file(src.optimizedPath)) {
                m_sourceCatalog->updateOptimizedPath(src.id, {});
                removePausedRuntime(src.id);
            }
        }
    }
    saveWorkspace();
    refreshCatalogUi();
    QMessageBox::information(
        this,
        localized("Dọn bộ nhớ đệm tối ưu 1080p", "FullHD Proxy Cache"),
        localized(QStringLiteral("Đã xoá %1 tệp đệm tối ưu 1080p.").arg(deleted),
                  QStringLiteral("Removed %1 FullHD proxy file(s).").arg(deleted)));
}

void ObsDualMediaTestWindow::cachePausedRuntime(uint64_t sourceId, std::unique_ptr<ObsPlaybackBackend> runtime) {
    constexpr size_t kMaxPausedSourceRuntimes = 1;
    if (sourceId == 0 || !runtime) return;
    if (!runtime->isOpen() || !runtime->supportsTransport()) {
        runtime->close();
        return;
    }
    if (obs_source_t* native = runtime->nativeSource()) {
        const uint32_t w = std::max(obs_source_get_width(native), obs_source_get_base_width(native));
        const uint32_t h = std::max(obs_source_get_height(native), obs_source_get_base_height(native));
        if (std::max(w, h) > 1920 || std::min(w, h) > 1080) {
            runtime->close();
            return;
        }
    }
    removePausedRuntime(sourceId);
    while (m_pausedRuntimeOrder.size() >= kMaxPausedSourceRuntimes) {
        const uint64_t oldestId = m_pausedRuntimeOrder.front();
        m_pausedRuntimeOrder.erase(m_pausedRuntimeOrder.begin());
        if (const auto it = m_pausedSourceRuntimes.find(oldestId); it != m_pausedSourceRuntimes.end()) {
            if (it->second) it->second->close();
            m_pausedSourceRuntimes.erase(it);
        }
    }
    m_pausedRuntimeOrder.push_back(sourceId);
    m_pausedSourceRuntimes[sourceId] = std::move(runtime);
}

std::unique_ptr<ObsPlaybackBackend> ObsDualMediaTestWindow::takePausedRuntime(uint64_t sourceId) {
    m_pausedRuntimeOrder.erase(
        std::remove(m_pausedRuntimeOrder.begin(), m_pausedRuntimeOrder.end(), sourceId),
        m_pausedRuntimeOrder.end());
    const auto it = m_pausedSourceRuntimes.find(sourceId);
    if (it == m_pausedSourceRuntimes.end()) return nullptr;
    auto runtime = std::move(it->second);
    m_pausedSourceRuntimes.erase(it);
    if (!runtime || !runtime->isOpen()) return nullptr;
    return runtime;
}

void ObsDualMediaTestWindow::removePausedRuntime(uint64_t sourceId) {
    m_pausedRuntimeOrder.erase(
        std::remove(m_pausedRuntimeOrder.begin(), m_pausedRuntimeOrder.end(), sourceId),
        m_pausedRuntimeOrder.end());
    if (const auto it = m_pausedSourceRuntimes.find(sourceId); it != m_pausedSourceRuntimes.end()) {
        if (it->second) it->second->close();
        m_pausedSourceRuntimes.erase(it);
    }
}

void ObsDualMediaTestWindow::clearPausedRuntimes() {
    for (auto& [id, runtime] : m_pausedSourceRuntimes) {
        if (runtime) runtime->close();
    }
    m_pausedSourceRuntimes.clear();
    m_pausedRuntimeOrder.clear();
}

void ObsDualMediaTestWindow::removeCatalogSource() {
    const auto* item = m_sourceCatalogList->currentItem();
    if (!item) return;
    removeCatalogSource(item->data(Qt::UserRole).toULongLong());
}

void ObsDualMediaTestWindow::retryCatalogSource(uint64_t sourceId) {
    if (m_fadeActive || !m_sourceCatalog) return;
    auto source = m_sourceCatalog->find(sourceId);
    if (!source || source->systemSource) return;

    if (source->type == ObsCatalogSourceType::YouTubeVideo) {
        if (m_youtubeService) {
            if (m_youtubeService->isBusy(sourceId)) {
                m_youtubeService->cancel(sourceId);
            }
            m_youtubeErrorText.erase(sourceId);
            m_youtubeProgressText[sourceId] = localized("Đang kết nối lại...", "Retrying...");
            refreshCatalogUi();
            m_youtubeService->prepareSource(sourceId, QString::fromUtf8(source->endpoint.c_str()),
                                            source->maxHeight, youtubeCacheDir());
        }
        return;
    }

    if (source->type != ObsCatalogSourceType::RtspCamera &&
        !std::filesystem::is_regular_file(source->path)) {
        const QString oldPath = QString::fromStdWString(source->path.wstring());
        const QString replacement = QFileDialog::getOpenFileName(
            this, localized("Tìm lại file nguồn", "Relink Source File"),
            QFileInfo(oldPath).absolutePath(),
            fileFilterForSourceType(source->type));
        if (replacement.isEmpty()) {
            refreshCatalogUi();
            return;
        }
        if (!m_sourceCatalog->relinkLocalFile(sourceId, std::filesystem::path(replacement.toStdWString()))) {
            QMessageBox::warning(this, localized("Không thể liên kết file", "Relink failed"),
                                 localized("File được chọn không hợp lệ hoặc không thể truy cập.",
                                           "The selected file is invalid or inaccessible."));
            return;
        }
        source = m_sourceCatalog->find(sourceId);
        if (!source) return;
        saveWorkspace();
        LOG_INFO("OBS source catalog: source #{} relinked to '{}'.", sourceId, replacement.toUtf8().constData());
        if (ObsMediaOptimizerService::isOptimizationEnabled()) {
            scheduleMediaOptimization(sourceId, false);
        }
    }

    removePausedRuntime(sourceId);
    if (!reopenCatalogSourceInOutputs(sourceId, false)) {
        return;
    }

    if (!isLiveStreamSource(*source) && source->type != ObsCatalogSourceType::YouTubeVideo) {
        ObsThumbnailService::instance().request(source->id, source->path, source->type);
    }
    refreshCatalogUi();
    LOG_INFO("OBS source catalog: retry requested for source #{}.", sourceId);
}

QString ObsDualMediaTestWindow::fileFilterForSourceType(ObsCatalogSourceType type) const {
    const QString videoFilter = localized(
        "Video (*.mp4 *.mkv *.mov *.avi *.m4v *.webm)",
        "Video (*.mp4 *.mkv *.mov *.avi *.m4v *.webm)");
    const QString audioFilter = localized(
        "Âm thanh (*.mp3 *.wav *.flac *.aac *.m4a *.ogg *.opus)",
        "Audio (*.mp3 *.wav *.flac *.aac *.m4a *.ogg *.opus)");
    const QString imageFilter = localized(
        "Hình ảnh (*.jpg *.jpeg *.png *.bmp *.webp *.gif *.tiff)",
        "Images (*.jpg *.jpeg *.png *.bmp *.webp *.gif *.tiff)");
    const QString allMediaFilter = localized(
        "Tất cả tệp nguồn (*.mp4 *.mkv *.mov *.avi *.m4v *.webm *.mp3 *.wav *.flac *.aac *.m4a *.ogg *.opus *.jpg *.jpeg *.png *.bmp *.webp *.gif *.tiff)",
        "All Media Files (*.mp4 *.mkv *.mov *.avi *.m4v *.webm *.mp3 *.wav *.flac *.aac *.m4a *.ogg *.opus *.jpg *.jpeg *.png *.bmp *.webp *.gif *.tiff)");
    const QString allFilesFilter = localized("Tất cả file (*)", "All files (*)");

    switch (type) {
    case ObsCatalogSourceType::VideoFile:
        return videoFilter + ";;" + allMediaFilter + ";;" + allFilesFilter;
    case ObsCatalogSourceType::AudioFile:
        return audioFilter + ";;" + allMediaFilter + ";;" + allFilesFilter;
    case ObsCatalogSourceType::ImageFile:
        return imageFilter + ";;" + allMediaFilter + ";;" + allFilesFilter;
    default:
        return allMediaFilter + ";;" + allFilesFilter;
    }
}

bool ObsDualMediaTestWindow::reopenCatalogSourceInOutputs(uint64_t sourceId, bool resetProgramPosition) {
    const auto source = m_sourceCatalog ? m_sourceCatalog->find(sourceId) : std::nullopt;
    if (!source) return false;

    if (m_layoutMode == LayoutMode::Triple) {
        bool activeInAnyZone = false;
        for (int z = 0; z < 3; ++z) {
            auto& zone = m_tripleZones[static_cast<size_t>(z)];
            if (zone.sourceId == sourceId || zone.pendingSourceId == sourceId) {
                activeInAnyZone = true;
                const bool zoneLoop = (z == 1 && isVideoOrYouTubeVod(*source))
                    ? true
                    : (resetProgramPosition && !obsCatalogSourceHasTimeline(*source) ? false : zone.looping);
                auto reopened = std::make_unique<ObsPlaybackBackend>(m_context);
                reopened->setRenderMode(zone.renderMode);
                reopened->setVolume((m_program.audioMuted || zone.audioMuted) ? 0.0f : m_program.volume);
                reopened->setAudioOutputEnabled(!zone.audioMuted);
                reopened->setLooping(zoneLoop);
                if (reopened->open(*source, false)) {
                    if (reopened->supportsTransport()) reopened->play();
                    std::unique_ptr<ObsPlaybackBackend> oldActive;
                    std::unique_ptr<ObsPlaybackBackend> oldPending;
                    {
                        std::lock_guard<std::mutex> lock(m_tripleRenderMutex);
                        oldActive = std::move(zone.activeBackend);
                        oldPending = std::move(zone.pendingBackend);
                        zone.activeBackend = std::move(reopened);
                        zone.sourceId = sourceId;
                        zone.looping = zoneLoop;
                        zone.pendingSourceId = 0;
                        zone.pendingSwapPreview = false;
                    }
                    if (oldActive) oldActive->close();
                    if (oldPending) oldPending->close();
                } else {
                    LOG_WARN("OBS source catalog: failed to reopen source #{} for Zone #{}.", sourceId, z + 1);
                }
            }
        }
        updateTripleZonesUi();
        if (sourceId == m_previewSourceId || !activeInAnyZone) {
            stagePreviewSource(*source);
        }
        return true;
    }

    if (sourceId == m_programSourceId && m_program.backend) {
        const PlaybackSnapshot snapshot = captureProgramSnapshot();
        const bool targetLoop = resetProgramPosition ? isVideoOrYouTubeVod(*source) : snapshot.looping;
        m_program.backend->close();
        m_program.backend->setAudioOutputEnabled(true);
        m_program.backend->setVolume(m_program.audioMuted ? 0.0f : m_program.volume);
        m_program.backend->setLooping(targetLoop);
        if (!m_program.backend->open(*source)) {
            QMessageBox::warning(this, localized("Không thể mở lại nguồn", "Retry failed"),
                                 localized("Nguồn chưa thể kết nối hoặc mở lại. Hãy kiểm tra file, mạng và RTSP URL.",
                                           "The source could not be reopened. Check the file, network and RTSP URL."));
            refreshCatalogUi();
            return false;
        }
        if (!resetProgramPosition && obsCatalogSourceHasTimeline(*source) && snapshot.positionMs > 0) {
            m_program.backend->seekMs(snapshot.positionMs);
        }
        if (m_program.backend->supportsTransport()) m_program.backend->play();
        setProgramSourceId(sourceId, false);
        initializeDisplay(m_program);
        resizeDisplay(m_program);
    }
    if (sourceId == m_previewSourceId || sourceId != m_programSourceId) {
        stagePreviewSource(*source);
    }
    return true;
}

void ObsDualMediaTestWindow::replaceCatalogSourceFile(uint64_t sourceId) {
    if (!m_sourceCatalog || m_fadeActive) return;

    const auto existing = m_sourceCatalog->find(sourceId);
    if (!existing || existing->systemSource ||
        existing->type == ObsCatalogSourceType::RtspCamera ||
        existing->type == ObsCatalogSourceType::YouTubeVideo) {
        return;
    }

    const QString oldPath = QString::fromStdWString(existing->path.wstring());
    QString initialDir = QFileInfo(oldPath).absolutePath();
    if (initialDir.isEmpty()) initialDir = QDir::homePath();

    const QString replacement = QFileDialog::getOpenFileName(
        this, localized("Đổi file nguồn", "Replace Source File"),
        initialDir,
        fileFilterForSourceType(existing->type));
    if (replacement.isEmpty()) return;

    const std::filesystem::path newPath(replacement.toStdWString());
    if (m_mediaOptimizerService) m_mediaOptimizerService->cancel(sourceId);
    m_mediaOptimizeProgressText.erase(sourceId);

    if (!m_sourceCatalog->relinkLocalFile(sourceId, newPath)) {
        QMessageBox::warning(this, localized("Không thể đổi file nguồn", "Replace failed"),
                             localized("File được chọn không hợp lệ hoặc không thể truy cập.",
                                       "The selected file is invalid or inaccessible."));
        return;
    }

    m_sourceThumbnails.erase(sourceId);
    m_sourcePosters.erase(sourceId);
    m_sourceTimelineFrames.erase(sourceId);
    m_sourceThumbnailSnapshots.erase(sourceId);
    m_sourceTimelineFrameSnapshots.erase(sourceId);
    m_sourcesWithTimelineThumbnail.erase(sourceId);
    m_lastProgramSnapshots.erase(sourceId);
    removePausedRuntime(sourceId);

    const auto updated = m_sourceCatalog->find(sourceId);
    if (!updated) return;

    if (!obsCatalogSourceHasTimeline(*updated) && m_playlist) {
        for (size_t index = m_playlist->size(); index > 0; --index) {
            if (m_playlist->sourceIdAt(index - 1) == sourceId) {
                m_playlist->removeAt(index - 1);
            }
        }
    }

    reopenCatalogSourceInOutputs(sourceId, true);
    ObsThumbnailService::instance().request(updated->id, updated->path, updated->type);
    if (ObsMediaOptimizerService::isOptimizationEnabled()) {
        scheduleMediaOptimization(updated->id, false);
    }

    refreshCatalogUi();
    refreshPlaylistUi();
    saveWorkspace();
    LOG_INFO("OBS source catalog: replaced source #{} file with '{}'.", sourceId, replacement.toUtf8().constData());
}

void ObsDualMediaTestWindow::removeCatalogSource(uint64_t sourceId) {
    if (m_fadeActive) {
        LOG_WARN("OBS source catalog: source #{} removal rejected while FADE is active.", sourceId);
        return;
    }
    const auto source = m_sourceCatalog->find(sourceId);
    if (source && source->systemSource) {
        QMessageBox::information(this, localized("Nguồn hệ thống", "System source"),
                                 localized("Nguồn nền trống là nguồn an toàn của hệ thống và không thể xoá.",
                                           "The Blank source is a protected system source and cannot be removed."));
        return;
    }

    const bool clearsPreview = sourceId == m_previewSourceId;
    const bool inTripleZone = m_layoutMode == LayoutMode::Triple &&
        (sourceId == m_tripleZones[0].sourceId || sourceId == m_tripleZones[1].sourceId || sourceId == m_tripleZones[2].sourceId);
    if ((m_layoutMode == LayoutMode::Single && sourceId == m_programSourceId) || inTripleZone) {
        QMessageBox::information(this, localized("PGM đang phát", "PGM is live"),
                                 localized("Không thể xoá nguồn đang phát trên PGM/Vùng. Hãy chuyển nguồn khác lên trước.",
                                           "The source currently live on PGM/Zone cannot be removed. Switch another source first."));
        LOG_WARN("OBS source catalog: removal of live Program source #{} rejected.", sourceId);
        return;
    }

    const auto& sources = m_sourceCatalog->sources();
    const auto removedIt = std::find_if(sources.begin(), sources.end(), [sourceId](const ObsCatalogSource& candidate) {
        return candidate.id == sourceId;
    });
    const size_t removedIndex = removedIt == sources.end() ? sources.size()
        : static_cast<size_t>(std::distance(sources.begin(), removedIt));
    uint64_t replacementPreviewId = 0;
    if (clearsPreview) {
        for (size_t index = removedIndex + 1; index < sources.size(); ++index) {
            if (!sources[index].systemSource && sources[index].id != sourceId) {
                replacementPreviewId = sources[index].id;
                break;
            }
        }
        if (replacementPreviewId == 0) {
            for (size_t index = removedIndex; index > 0; --index) {
                const auto& candidate = sources[index - 1];
                if (!candidate.systemSource && candidate.id != sourceId) {
                    replacementPreviewId = candidate.id;
                    break;
                }
            }
        }
    }
    if (m_youtubeService) m_youtubeService->cancel(sourceId);
    if (m_mediaOptimizerService) m_mediaOptimizerService->cancel(sourceId);
    for (size_t index = m_playlist->size(); index > 0; --index)
        if (m_playlist->sourceIdAt(index - 1) == sourceId) m_playlist->removeAt(index - 1);
    if (!m_sourceCatalog->remove(sourceId)) return;
    m_sourceThumbnails.erase(sourceId);
    m_sourcePosters.erase(sourceId);
    m_sourceTimelineFrames.erase(sourceId);
    m_catalogTitleLabels.erase(sourceId);
    m_youtubeProgressText.erase(sourceId);
    m_youtubeErrorText.erase(sourceId);
    m_mediaOptimizeProgressText.erase(sourceId);
    m_youtubeAutoPlayMainIds.erase(sourceId);
    m_sourceThumbnailSnapshots.erase(sourceId);
    m_sourceTimelineFrameSnapshots.erase(sourceId);
    m_sourcesWithTimelineThumbnail.erase(sourceId);
    removePausedRuntime(sourceId);
    m_lastProgramSnapshots.erase(sourceId);
    if (clearsPreview) {
        if (replacementPreviewId == 0) {
            const auto blank = std::find_if(m_sourceCatalog->sources().begin(), m_sourceCatalog->sources().end(),
                [](const ObsCatalogSource& candidate) { return candidate.systemSource; });
            if (blank != m_sourceCatalog->sources().end()) replacementPreviewId = blank->id;
        }
        if (const auto replacement = m_sourceCatalog->find(replacementPreviewId)) stagePreviewSource(*replacement);
        else clearPreviewSource();
    }
    LOG_INFO("OBS source catalog: removed source #{}; previewReplacement=#{}.", sourceId, replacementPreviewId);
    refreshCatalogUi();
    refreshPlaylistUi();
    saveWorkspace();
}

void ObsDualMediaTestWindow::addSelectedCatalogSourceToPlaylist() {
    const auto* item = m_sourceCatalogList->currentItem();
    if (!item) return;
    const uint64_t sourceId = item->data(Qt::UserRole).toULongLong();
    const auto source = m_sourceCatalog->find(sourceId);
    if (!source || !obsCatalogSourceHasTimeline(*source)) {
        QMessageBox::information(this, localized("Nguồn Playlist", "Playlist source"),
                                 localized("Camera RTSP, YouTube Live và ảnh tĩnh là nguồn trực tiếp/tĩnh nên không thể thêm vào Playlist timeline.",
                                           "RTSP cameras, YouTube Live streams, and still images are live/static sources and cannot be added to the timeline playlist."));
        return;
    }
    m_playlist->addSource(sourceId);
    refreshPlaylistUi();
    saveWorkspace();
}

void ObsDualMediaTestWindow::removeSelectedPlaylistStep() {
    const int row = m_playlistList->currentRow();
    if (row >= 0 && static_cast<size_t>(row) < m_playlistDraft.size()) {
        m_playlistDraft.erase(m_playlistDraft.begin() + row);
    }
    refreshPlaylistUi();
}

void ObsDualMediaTestWindow::movePlaylistStep(int delta) {
    const int row = m_playlistList->currentRow();
    const int target = row + delta;
    if (row < 0 || target < 0 || target >= static_cast<int>(m_playlistDraft.size())) return;
    std::iter_swap(m_playlistDraft.begin() + row, m_playlistDraft.begin() + target);
    refreshPlaylistUi();
    m_playlistList->setCurrentRow(target);
}

bool ObsDualMediaTestWindow::startPlaylist() {
    if (m_playlist->empty() || (m_layoutMode == LayoutMode::Single && m_fadeActive)) return false;
    if (m_playlistLoop) m_playlist->setLoop(m_playlistLoop->isChecked());
    if (m_autoNext) m_playlist->setAutoNext(m_autoNext->isChecked());
    m_playlistMode = true;
    refreshPlaylistButtonUi();
    if (!activatePlaylistProgram("Start")) {
        m_playlistMode = false;
        refreshPlaylistButtonUi();
        return false;
    }
    return true;
}

void ObsDualMediaTestWindow::stopPlaylist() {
    if (!m_playlistMode) return;
    m_playlistMode = false;
    if (m_layoutMode == LayoutMode::Triple) {
        if (m_tripleZones[1].activeBackend && m_tripleZones[1].activeBackend->supportsTransport()) {
            m_tripleZones[1].activeBackend->pause();
        }
        const auto mainSource = m_sourceCatalog ? m_sourceCatalog->find(m_tripleZones[1].sourceId) : std::nullopt;
        if (mainSource && isVideoOrYouTubeVod(*mainSource)) {
            m_tripleZones[1].looping = true;
            if (m_tripleZones[1].activeBackend) m_tripleZones[1].activeBackend->setLooping(true);
        }
    } else {
        if (m_program.backend && m_program.backend->supportsTransport()) {
            m_program.backend->pause();
        }
        const auto programSource = m_sourceCatalog ? m_sourceCatalog->find(m_programSourceId) : std::nullopt;
        if (programSource && isVideoOrYouTubeVod(*programSource)) {
            if (m_program.backend) m_program.backend->setLooping(true);
        }
    }
    refreshPlaylistButtonUi();
    refreshPlaylistUi();
    if (m_layoutMode == LayoutMode::Triple) updateTripleZonesUi();
    LOG_INFO("OBS playlist: stopped; output paused in place and PVW remains untouched.");
}

bool ObsDualMediaTestWindow::activatePlaylistProgram(const char* reason) {
    if (!m_playlistMode || m_playlist->empty() || (m_layoutMode == LayoutMode::Single && m_fadeActive)) return false;
    const auto source = m_sourceCatalog->find(m_playlist->currentSourceId());
    if (!source) { stopPlaylist(); return false; }

    if (m_layoutMode == LayoutMode::Triple) {
        auto& zone = m_tripleZones[1];

        // If the exact same source is already playing in Zone 1 (MAIN), restart from 0
        if (zone.sourceId == source->id && zone.activeBackend && zone.activeBackend->isOpen()) {
            zone.looping = false;
            zone.activeBackend->setLooping(false);
            if (zone.activeBackend->supportsTransport()) {
                zone.activeBackend->restart();
            }
            LOG_INFO("OBS playlist: {} restarted existing MAIN zone source #{}.", reason, source->id);
            refreshPlaylistUi();
            updateTripleZonesUi();
            refreshCatalogUi();
            return true;
        }

        // Prepare new backend prior to locking render mutex to prevent black frames on LED
        std::unique_ptr<ObsPlaybackBackend> nextBackend = takePausedRuntime(source->id);
        const bool restoredRuntime = (nextBackend != nullptr);

        if (!nextBackend) nextBackend = std::make_unique<ObsPlaybackBackend>(m_context);
        nextBackend->setRenderMode(zone.renderMode);
        nextBackend->setVolume((m_program.audioMuted || zone.audioMuted) ? 0.0f : m_program.volume);
        nextBackend->setAudioOutputEnabled(!zone.audioMuted);
        nextBackend->setLooping(false);

        if (!restoredRuntime && !nextBackend->open(*source, false)) {
            LOG_ERROR("OBS playlist: failed to open source #{} for MAIN zone in 3-zone mode.", source->id);
            stopPlaylist();
            return false;
        }

        if (nextBackend->supportsTransport()) {
            if (restoredRuntime) {
                nextBackend->restart();
            } else {
                nextBackend->play();
            }
        }

        std::unique_ptr<ObsPlaybackBackend> outgoingRuntime;
        uint64_t outgoingSourceId = 0;
        {
            std::lock_guard<std::mutex> lock(m_tripleRenderMutex);
            outgoingRuntime = std::move(zone.activeBackend);
            outgoingSourceId = zone.sourceId;
            zone.activeBackend = std::move(nextBackend);
            zone.sourceId = source->id;
            zone.looping = false;
            if (zone.pendingBackend) {
                zone.pendingBackend->close();
                zone.pendingBackend.reset();
            }
            zone.pendingSourceId = 0;
            zone.pendingSwapPreview = false;
        }

        if (outgoingRuntime && outgoingRuntime->isOpen()) {
            if (outgoingRuntime->supportsTransport()) outgoingRuntime->pause();
            const auto outgoingCatalogSource = m_sourceCatalog->find(outgoingSourceId);
            const bool outgoingIsVideo = outgoingCatalogSource &&
                isVideoOrYouTubeVod(*outgoingCatalogSource);
            if (outgoingIsVideo) outgoingRuntime->setLooping(true);
            PlaybackSnapshot outgoing;
            outgoing.sourceId = outgoingSourceId;
            outgoing.positionMs = outgoingRuntime->positionMs();
            outgoing.durationMs = outgoingRuntime->durationMs();
            outgoing.looping = outgoingIsVideo ? true : outgoingRuntime->isLooping();
            outgoing.valid = isCatalogSourceAvailable(outgoingSourceId);
            rememberProgramSnapshot(outgoing);
            const QImage outgoingFrame = captureBackendStill(*outgoingRuntime);
            if (!outgoingFrame.isNull()) showSourceThumbnail(outgoing.sourceId, outgoingFrame, outgoing, true);
            outgoingRuntime->resetRenderSource();
            outgoingRuntime->setAudioOutputEnabled(false);
            if (outgoing.valid && outgoingCatalogSource && obsCatalogSourceHasTimeline(*outgoingCatalogSource)) {
                cachePausedRuntime(outgoing.sourceId, std::move(outgoingRuntime));
            }
        }

        LOG_INFO("OBS playlist: {} activated MAIN zone source #{}; PVW untouched; restoredRuntime={}.",
                 reason, source->id, restoredRuntime);
        refreshPlaylistUi();
        updateTripleZonesUi();
        refreshCatalogUi();
        saveWorkspace();
        return true;
    }

    if (m_programSourceId == source->id && m_program.backend && m_program.backend->isOpen()) {
        m_program.backend->setLooping(false);
        if (m_program.backend->supportsTransport()) {
            m_program.backend->restart();
        }
        LOG_INFO("OBS playlist: {} restarted existing PGM source #{}.", reason, source->id);
        refreshPlaylistUi();
        return true;
    }

    if (m_program.backend && m_program.backend->isOpen() && m_programSourceId != 0) {
        if (m_program.backend->supportsTransport()) m_program.backend->pause();
        const auto outgoingCatalogSource = m_sourceCatalog->find(m_programSourceId);
        const bool outgoingIsVideo = outgoingCatalogSource &&
            isVideoOrYouTubeVod(*outgoingCatalogSource);
        if (outgoingIsVideo) m_program.backend->setLooping(true);
        PlaybackSnapshot outgoing = captureProgramSnapshot();
        if (outgoingIsVideo) outgoing.looping = true;
        const QImage outgoingFrame = captureBackendStill(*m_program.backend);
        rememberProgramSnapshot(outgoing);
        if (!outgoingFrame.isNull()) showSourceThumbnail(outgoing.sourceId, outgoingFrame, outgoing, true);
        m_program.backend->resetRenderSource();
        m_program.backend->setAudioOutputEnabled(false);
        if (outgoing.valid && outgoingCatalogSource && obsCatalogSourceHasTimeline(*outgoingCatalogSource)) {
            cachePausedRuntime(outgoing.sourceId, std::move(m_program.backend));
        }
    }
    if (m_program.backend) m_program.backend->close();
    m_program.backend = takePausedRuntime(source->id);
    const bool restoredRuntime = (m_program.backend != nullptr);
    if (!m_program.backend) m_program.backend = std::make_unique<ObsPlaybackBackend>(m_context);
    m_program.backend->setRenderMode(m_selectedProgramRenderMode);
    m_program.backend->setVolume(m_program.audioMuted ? 0.0f : m_program.volume);
    m_program.backend->setAudioOutputEnabled(true);
    m_program.backend->setLooping(false);
    if (!restoredRuntime && !m_program.backend->open(*source)) return false;
    if (m_program.backend->supportsTransport()) {
        if (restoredRuntime) {
            m_program.backend->restart();
        } else {
            m_program.backend->play();
        }
    }
    initializeDisplay(m_program);
    resizeDisplay(m_program);
    setProgramSourceId(source->id);
    LOG_INFO("OBS playlist: {} activated PGM source #{}; PVW untouched; restoredRuntime={}.",
             reason, source->id, restoredRuntime);
    refreshPlaylistUi();
    return true;
}

bool ObsDualMediaTestWindow::navigatePlaylist(bool forward, const char* reason) {
    if (!m_playlistMode || (m_layoutMode == LayoutMode::Single && m_fadeActive)) return false;
    if (!(forward ? m_playlist->advance() : m_playlist->previous())) {
        if (std::string_view(reason) == "Auto Next") stopPlaylist();
        return false;
    }
    return activatePlaylistProgram(reason);
}

bool ObsDualMediaTestWindow::jumpToPlaylistIndex(size_t index, const char* reason) {
    if (!m_playlist || m_playlist->empty() || (m_layoutMode == LayoutMode::Single && m_fadeActive)) return false;
    const size_t previousIndex = m_playlist->currentIndex();
    const bool wasPlaylistMode = m_playlistMode;
    if (!m_playlist->setCurrentIndex(index)) return false;

    if (!m_playlistMode) {
        if (m_playlistLoop) m_playlist->setLoop(m_playlistLoop->isChecked());
        if (m_autoNext) m_playlist->setAutoNext(m_autoNext->isChecked());
        m_playlistMode = true;
        refreshPlaylistButtonUi();
    }

    if (!activatePlaylistProgram(reason)) {
        m_playlist->setCurrentIndex(previousIndex);
        if (!wasPlaylistMode) m_playlistMode = false;
        refreshPlaylistUi();
        return false;
    }
    return true;
}

void ObsDualMediaTestWindow::populatePlaylistJumpMenu(QMenu& menu, bool includeHeaderAndManage) {
    if (!m_playlist || m_playlist->empty()) return;

    if (includeHeaderAndManage) {
        const QString headerText = m_playlistMode
            ? localized("Đang phát (%1/%2) — Chọn để nhảy ngay", "Playing (%1/%2) — Click to Jump")
                .arg(m_playlist->currentIndex() + 1).arg(m_playlist->size())
            : localized("Danh sách (%1 mục) — Chọn để phát ngay", "Playlist (%1 item(s)) — Click to Play")
                .arg(m_playlist->size());
        QAction* headerAction = menu.addAction(headerText);
        headerAction->setEnabled(false);
        menu.addSeparator();
    }

    const QString activeTag = (m_layoutMode == LayoutMode::Triple)
        ? QStringLiteral("  [MAIN]") : QStringLiteral("  [PGM]");
    for (size_t index = 0; index < m_playlist->size(); ++index) {
        const uint64_t sourceId = m_playlist->sourceIdAt(index);
        const auto source = m_sourceCatalog ? m_sourceCatalog->find(sourceId) : std::nullopt;
        QString name = source ? catalogSourceName(*source, m_language == UiLanguage::Vietnamese)
                              : localized("Thiếu nguồn", "Missing source");
        if (name.size() > 52) name = name.left(49) + QStringLiteral("...");
        name.replace(QLatin1Char('&'), QStringLiteral("&&"));

        const bool isCurrent = (index == m_playlist->currentIndex());
        const bool isPlayingNow = m_playlistMode && isCurrent;
        const QString prefix = isPlayingNow ? QStringLiteral("▶ ")
                             : (isCurrent ? QStringLiteral("• ") : QStringLiteral("   "));
        const QString suffix = isPlayingNow ? activeTag : QString();
        QAction* itemAction = menu.addAction(
            QStringLiteral("%1%2. %3%4").arg(prefix).arg(index + 1).arg(name).arg(suffix));
        if (isPlayingNow) {
            QFont font = itemAction->font();
            font.setBold(true);
            itemAction->setFont(font);
        }
        if (!source) {
            itemAction->setEnabled(false);
        } else {
            connect(itemAction, &QAction::triggered, this, [this, index] {
                jumpToPlaylistIndex(index, "Quick Jump");
            });
        }
    }

    if (includeHeaderAndManage) {
        menu.addSeparator();
        QAction* manageAction = menu.addAction(
            localized("Quản lý danh sách phát (Ctrl+P)...", "Manage Playlist (Ctrl+P)..."));
        connect(manageAction, &QAction::triggered, this, &ObsDualMediaTestWindow::showPlaylistManager);
    }
}

void ObsDualMediaTestWindow::showPlaylistQuickJumpMenu() {
    if (!m_playlistJumpButton || !m_playlist || m_playlist->empty()) return;
    QMenu menu(this);
    menu.setStyleSheet(QStringLiteral(
        "QMenu { background: #20272e; color: #eef3f6; border: 1px solid #52616e; menu-scrollable: 1; }"
        "QMenu::item { padding: 7px 26px 7px 14px; }"
        "QMenu::item:selected { background: #1f6b84; }"
        "QMenu::item:disabled { color: #7f919e; }"));
    populatePlaylistJumpMenu(menu, true);
    menu.exec(m_playlistJumpButton->mapToGlobal(QPoint(0, m_playlistJumpButton->height())));
}

void ObsDualMediaTestWindow::updateSourceTypeFilterCounts() {
    if (!m_sourceTypeFilter || !m_sourceCatalog || m_sourceTypeFilter->count() < 7) return;
    int totalCount = 0;
    int videoCount = 0;
    int audioCount = 0;
    int imageCount = 0;
    int rtspCount = 0;
    int ytCount = 0;
    int blankCount = 0;
    for (const auto& src : m_sourceCatalog->sources()) {
        ++totalCount;
        switch (src.type) {
        case ObsCatalogSourceType::VideoFile: ++videoCount; break;
        case ObsCatalogSourceType::AudioFile: ++audioCount; break;
        case ObsCatalogSourceType::ImageFile: ++imageCount; break;
        case ObsCatalogSourceType::RtspCamera: ++rtspCount; break;
        case ObsCatalogSourceType::YouTubeVideo: ++ytCount; break;
        case ObsCatalogSourceType::ColorBlank: ++blankCount; break;
        }
    }
    const bool compact = width() < 1500;
    const QSignalBlocker blocker(m_sourceTypeFilter);
    m_sourceTypeFilter->setItemText(0, QStringLiteral("%1 (%2)").arg(localized("Tất cả", compact ? "All" : "All types")).arg(totalCount));
    m_sourceTypeFilter->setItemText(1, QStringLiteral("Video (%1)").arg(videoCount));
    m_sourceTypeFilter->setItemText(2, QStringLiteral("%1 (%2)").arg(localized("Âm thanh", "Audio")).arg(audioCount));
    m_sourceTypeFilter->setItemText(3, QStringLiteral("%1 (%2)").arg(localized("Hình ảnh", "Images")).arg(imageCount));
    m_sourceTypeFilter->setItemText(4, QStringLiteral("%1 (%2)").arg(localized(compact ? "RTSP" : "Camera RTSP", compact ? "RTSP" : "RTSP cameras")).arg(rtspCount));
    m_sourceTypeFilter->setItemText(5, QStringLiteral("YouTube (%1)").arg(ytCount));
    m_sourceTypeFilter->setItemText(6, QStringLiteral("%1 (%2)").arg(localized(compact ? "Nền" : "Nền trống", "Blank")).arg(blankCount));
}

void ObsDualMediaTestWindow::refreshCatalogUi() {
    updateSourceTypeFilterCounts();
    const int savedScrollValue = (m_sourceCatalogList && m_sourceCatalogList->verticalScrollBar())
        ? m_sourceCatalogList->verticalScrollBar()->value()
        : 0;
    uint64_t currentSourceId = 0;
    if (m_sourceCatalogList && m_sourceCatalogList->currentItem()) {
        currentSourceId = m_sourceCatalogList->currentItem()->data(Qt::UserRole).toULongLong();
    }

    m_sourceCatalogList->setUpdatesEnabled(false);
    const QSignalBlocker catalogBlocker(m_sourceCatalogList);
    m_catalogThumbnailLabels.clear();
    m_catalogTitleLabels.clear();
    m_sourceCatalogList->clear();
    const int selectedType = m_sourceTypeFilter ? m_sourceTypeFilter->currentData().toInt() : -1;
    const int thumbnailHeight = m_catalogThumbnailWidth * 9 / 16;
    const QSize itemSize(m_catalogThumbnailWidth + 14, thumbnailHeight + 10);
    const auto& sources = m_sourceCatalog->sources();
    QListWidgetItem* restoredCurrentItem = nullptr;
    for (size_t index = 0; index < sources.size(); ++index) {
        const auto& source = sources[index];
        if (selectedType >= 0 && selectedType != static_cast<int>(source.type)) continue;
        const int displaySlot = static_cast<int>(index + 1);
        const QFileInfo info(QString::fromStdWString(source.path.wstring()));
        const bool isYouTube = source.type == ObsCatalogSourceType::YouTubeVideo;
        const bool ytDownloading = isYouTube && m_youtubeProgressText.contains(source.id);
        const auto ytErrIt = m_youtubeErrorText.find(source.id);
        const bool ytHasError = isYouTube && ytErrIt != m_youtubeErrorText.end();
        const bool ytReady = isYouTubeSourceReady(source);
        const auto optProgIt = m_mediaOptimizeProgressText.find(source.id);
        const bool mediaOptimizing = !isYouTube && optProgIt != m_mediaOptimizeProgressText.end();
        const bool missingLocalFile = source.type != ObsCatalogSourceType::RtspCamera &&
            source.type != ObsCatalogSourceType::ColorBlank && !isYouTube && !info.isFile();
        const bool vietnamese = m_language == UiLanguage::Vietnamese;
        const QString sourceName = catalogSourceName(source, vietnamese);
        QString availability = missingLocalFile ? localized("THIẾU FILE", "MISSING")
            : catalogSourceBadge(source, vietnamese);
        if (mediaOptimizing) {
            availability = QStringLiteral("⚡ ") + optProgIt->second;
        }
        if (isYouTube && !ytReady) {
            if (ytDownloading) availability = QStringLiteral("⬇ ") + m_youtubeProgressText[source.id];
            else if (ytHasError) availability = localized("YT LỖI", "YT ERR");
            else availability = localized("CHỜ TẢI YT", "YT CUE");
        }
        auto* item = new QListWidgetItem(QStringLiteral("#%1  [%2] %3").arg(displaySlot).arg(availability, sourceName), m_sourceCatalogList);
        item->setSizeHint(itemSize);
        item->setData(Qt::UserRole, QVariant::fromValue<qulonglong>(source.id));
        if (source.type == ObsCatalogSourceType::RtspCamera) {
            item->setToolTip(QString::fromUtf8(source.endpoint.c_str()));
        } else if (isYouTube) {
            QString tip = QString::fromUtf8(source.endpoint.c_str());
            if (ytHasError) tip += QStringLiteral("\n⚠ %1").arg(ytErrIt->second);
            else if (ytDownloading) tip += QStringLiteral("\n⬇ %1").arg(m_youtubeProgressText[source.id]);
            else if (!source.path.empty()) tip += QStringLiteral("\n📁 %1").arg(info.absoluteFilePath());
            item->setToolTip(tip);
        } else {
            QString tip = info.absoluteFilePath();
            if (mediaOptimizing) {
                tip += QStringLiteral("\n⚡ %1").arg(optProgIt->second);
            } else if (!source.optimizedPath.empty()) {
                tip += QStringLiteral("\n⚡ FullHD Proxy: %1")
                    .arg(QString::fromStdWString(source.optimizedPath.wstring()));
            }
            item->setToolTip(tip);
        }
        auto* tile = new CatalogTileWidget(
            [this, item, source, missingLocalFile, isYouTube, ytReady] {
                m_sourceCatalogList->setCurrentItem(item);
                if (m_fadeActive) return;
                if (missingLocalFile || (isYouTube && !ytReady)) {
                    if (!isYouTube || !m_youtubeService || !m_youtubeService->isBusy(source.id)) {
                        retryCatalogSource(source.id);
                    }
                } else {
                    stagePreviewSource(source);
                }
            },
            [this, item, source, missingLocalFile, isYouTube, ytReady] {
                m_sourceCatalogList->setCurrentItem(item);
                if (m_fadeActive || missingLocalFile) return;
                if (isYouTube && !ytReady) {
                    m_youtubeAutoPlayMainIds.insert(source.id);
                    if (!m_youtubeService || !m_youtubeService->isBusy(source.id)) {
                        retryCatalogSource(source.id);
                    }
                    return;
                }
                stagePreviewSource(source);
                if (m_layoutMode == LayoutMode::Triple) {
                    promotePreviewToZone(m_activeZoneIndex, "CUT");
                } else {
                    promotePreviewToProgram("CUT");
                }
            },
            m_sourceCatalogList);
        tile->setFixedSize(itemSize);
        tile->setObjectName(QStringLiteral("catalogTile"));
        tile->setAttribute(Qt::WA_StyledBackground, true);
        tile->setCursor(Qt::PointingHandCursor);
        const bool isSingleProgram = m_layoutMode == LayoutMode::Single &&
            source.id == m_programSourceId && m_program.backend && m_program.backend->isOpen();
        const bool isZoneLeft = m_layoutMode == LayoutMode::Triple &&
            source.id == m_tripleZones[0].sourceId && m_tripleZones[0].activeBackend && m_tripleZones[0].activeBackend->isOpen();
        const bool isZoneMain = m_layoutMode == LayoutMode::Triple &&
            source.id == m_tripleZones[1].sourceId && m_tripleZones[1].activeBackend && m_tripleZones[1].activeBackend->isOpen();
        const bool isZoneRight = m_layoutMode == LayoutMode::Triple &&
            source.id == m_tripleZones[2].sourceId && m_tripleZones[2].activeBackend && m_tripleZones[2].activeBackend->isOpen();
        const bool isProgram = isSingleProgram || isZoneLeft || isZoneMain || isZoneRight;
        const bool isPreview = source.id == m_previewSourceId;
        const bool isPurePreview = isPreview && !isProgram && !missingLocalFile && !ytHasError;
        const QString borderColor = (missingLocalFile || ytHasError) ? QStringLiteral("#d34a5d")
            : (isZoneMain ? QStringLiteral("#f5a623")
            : (isZoneRight ? QStringLiteral("#b55fe6")
            : (isZoneLeft ? QStringLiteral("#00c8e6")
            : (isProgram ? QStringLiteral("#8c4f5d")
            : (isPreview ? QStringLiteral("#2ee86c")
            : ((ytDownloading || (isYouTube && !ytReady)) ? QStringLiteral("#c88a28") : QStringLiteral("#303944")))))));
        const int borderWidth = isPurePreview ? 3
            : ((missingLocalFile || ytHasError || ytDownloading || isProgram || isPreview) ? 2 : 1);
        const QString tileBg = isPurePreview ? QStringLiteral("#123320") : QStringLiteral("#1b2128");
        QString tileStyle = QStringLiteral("#catalogTile { background: %1; border: %2px solid %3; }")
            .arg(tileBg).arg(borderWidth).arg(borderColor);
        if (!missingLocalFile && !ytHasError && !isProgram && !isPreview && !ytDownloading && !(isYouTube && !ytReady)) {
            tileStyle += QStringLiteral(" #catalogTile:hover { background: #222a33; border: 1px solid #6b8094; }");
        }
        tile->setStyleSheet(tileStyle);
        auto* tileLayout = new QVBoxLayout(tile);
        tileLayout->setContentsMargins(4, 4, 4, 4);
        tileLayout->setSpacing(0);
        tileLayout->setAlignment(Qt::AlignTop);
        // Catalog thumbnails are static during playback.  A live tile used a
        // third obs_display and competed with PGM on the render thread.
        QWidget* previewWidget = nullptr;
        {
            const auto thumbnail = m_sourceThumbnails.find(source.id);
            QPixmap previewPixmap;
            if (thumbnail != m_sourceThumbnails.end()) previewPixmap = fitCatalogThumbnail(thumbnail->second, m_catalogThumbnailWidth);
            else if (source.type == ObsCatalogSourceType::RtspCamera || isYouTube) {
                previewPixmap = fitCatalogThumbnail(style()->standardIcon(QStyle::SP_ComputerIcon).pixmap(m_catalogThumbnailWidth, thumbnailHeight),
                                                    m_catalogThumbnailWidth);
            } else if (source.type == ObsCatalogSourceType::ColorBlank) {
                QPixmap blank(m_catalogThumbnailWidth, thumbnailHeight);
                blank.fill(Qt::black);
                previewPixmap = fitCatalogThumbnail(blank, m_catalogThumbnailWidth);
            } else {
                previewPixmap = fitCatalogThumbnail(QFileIconProvider().icon(info).pixmap(m_catalogThumbnailWidth, thumbnailHeight),
                                                    m_catalogThumbnailWidth);
            }
            auto* thumbnailLabel = new QLabel(tile);
            thumbnailLabel->setFixedSize(m_catalogThumbnailWidth, thumbnailHeight);
            thumbnailLabel->setPixmap(previewPixmap);
            thumbnailLabel->setAlignment(Qt::AlignCenter);
            thumbnailLabel->setStyleSheet(QStringLiteral("background: #0e1216; border: 0;"));
            m_catalogThumbnailLabels[source.id] = thumbnailLabel;
            previewWidget = thumbnailLabel;
        }
        previewWidget->setAttribute(Qt::WA_TransparentForMouseEvents);
        tileLayout->addWidget(previewWidget, 0, Qt::AlignHCenter);
        QString zoneTag;
        if (m_layoutMode == LayoutMode::Triple && isProgram) {
            QStringList tags;
            if (isZoneLeft) tags << QStringLiteral("L");
            if (isZoneMain) tags << (m_playlistMode ? QStringLiteral("M:PL") : QStringLiteral("M"));
            if (isZoneRight) tags << QStringLiteral("R");
            zoneTag = QStringLiteral("PGM:") + tags.join(QLatin1Char('/'));
        } else if (isSingleProgram) {
            zoneTag = QStringLiteral("PGM");
        } else if (mediaOptimizing || (isYouTube && !ytReady)) {
            zoneTag = availability;
        } else {
            zoneTag = catalogSourceBadge(source, vietnamese);
        }
        auto* title = new QLabel(QStringLiteral("#%1  [%2] %3")
            .arg(displaySlot)
            .arg(missingLocalFile ? localized("THIẾU FILE", "MISSING") : zoneTag)
            .arg(sourceName), tile);
        m_catalogTitleLabels[source.id] = title;
        title->setFixedHeight(19);
        title->setWordWrap(false);
        title->setAttribute(Qt::WA_TransparentForMouseEvents);
        QString titleBg = QStringLiteral("rgba(10, 14, 18, 205)");
        if (isPurePreview) {
            titleBg = QStringLiteral("rgba(15, 74, 40, 232)");
        } else if (!isProgram && !missingLocalFile && !ytHasError) {
            switch (source.type) {
            case ObsCatalogSourceType::VideoFile: titleBg = QStringLiteral("rgba(18, 46, 62, 220)"); break;
            case ObsCatalogSourceType::AudioFile: titleBg = QStringLiteral("rgba(17, 52, 34, 220)"); break;
            case ObsCatalogSourceType::ImageFile: titleBg = QStringLiteral("rgba(18, 52, 54, 220)"); break;
            case ObsCatalogSourceType::RtspCamera: titleBg = QStringLiteral("rgba(62, 36, 12, 220)"); break;
            case ObsCatalogSourceType::YouTubeVideo: titleBg = QStringLiteral("rgba(64, 20, 26, 220)"); break;
            case ObsCatalogSourceType::ColorBlank: titleBg = QStringLiteral("rgba(22, 26, 30, 210)"); break;
            }
        }
        title->setStyleSheet(isPurePreview
            ? QStringLiteral(
                "color: #ebfff2; background: %1; font-size: 10px; font-weight: bold;"
                "border: 0; border-bottom: 1px solid #2ee86c; padding: 0 4px;").arg(titleBg)
            : QStringLiteral(
                "color: #f0f5f8; background: %1; font-size: 10px; border: 0; padding: 0 4px;").arg(titleBg));
        title->setText(title->fontMetrics().elidedText(title->text(), Qt::ElideRight, m_catalogThumbnailWidth));
        title->setGeometry(7, 4, m_catalogThumbnailWidth, 19);
        title->raise();
        if (isPreview) {
            if (isProgram) {
                auto* pvwStrip = new QWidget(tile);
                pvwStrip->setAttribute(Qt::WA_TransparentForMouseEvents);
                pvwStrip->setStyleSheet(QStringLiteral("background: #2ee86c; border: 0;"));
                pvwStrip->setGeometry(3, itemSize.height() - 5, itemSize.width() - 6, 3);
                pvwStrip->raise();
            }
            auto* pvwBadge = new QLabel(QStringLiteral("▶ PVW"), tile);
            pvwBadge->setAttribute(Qt::WA_TransparentForMouseEvents);
            pvwBadge->setStyleSheet(QStringLiteral(
                "color: #04190c; background: #2ee86c; border: 1px solid #a8ffca;"
                "border-radius: 3px; font-size: 9px; font-weight: bold; padding: 1px 5px;"));
            pvwBadge->adjustSize();
            pvwBadge->move(9, itemSize.height() - pvwBadge->height() - 7);
            pvwBadge->raise();
        }
        if (!source.systemSource) {
            auto* removeButton = new QToolButton(tile);
            removeButton->setFixedSize(16, 16);
            removeButton->setIcon(style()->standardIcon(QStyle::SP_DialogCloseButton));
            removeButton->setToolTip(localized("Xoá nguồn", "Remove source"));
            removeButton->setStyleSheet(QStringLiteral(
                "QToolButton { background: #8f2638; border: 1px solid #cf7685; border-radius: 1px; padding: 0; }"
                "QToolButton:hover { background: #c93449; border-color: #ffd0d6; }"
                "QToolButton:pressed { background: #771827; }"));
            removeButton->move(itemSize.width() - 17, -1);
            connect(removeButton, &QToolButton::clicked, this, [this, sourceId = source.id] { removeCatalogSource(sourceId); });
            removeButton->raise();

            if (missingLocalFile || isLiveStreamSource(source) || isYouTube) {
                auto* retryButton = new QToolButton(tile);
                retryButton->setFixedSize(18, 16);
                retryButton->setIcon(style()->standardIcon(QStyle::SP_BrowserReload));
                retryButton->setToolTip(localized("Thử kết nối/tải lại nguồn", "Retry / reload source"));
                retryButton->setStyleSheet(QStringLiteral(
                    "QToolButton { background: #245b70; border: 1px solid #68b5cd; border-radius: 1px; padding: 0; }"
                    "QToolButton:hover { background: #3383a0; border-color: #b9efff; }"));
                retryButton->move(itemSize.width() - 37, -1);
                connect(retryButton, &QToolButton::clicked, this,
                        [this, sourceId = source.id] { retryCatalogSource(sourceId); });
                retryButton->raise();
            }
        }
        m_sourceCatalogList->setItemWidget(item, tile);
        if (currentSourceId != 0 && source.id == currentSourceId) {
            restoredCurrentItem = item;
        }
    }
    if (restoredCurrentItem) {
        m_sourceCatalogList->setCurrentItem(restoredCurrentItem, QItemSelectionModel::SelectCurrent);
    }
    m_sourceCatalogList->doItemsLayout();
    if (auto* sb = m_sourceCatalogList->verticalScrollBar()) {
        sb->setValue(std::clamp(savedScrollValue, sb->minimum(), sb->maximum()));
    }
    m_sourceCatalogList->setUpdatesEnabled(true);
    if (savedScrollValue > 0) {
        QTimer::singleShot(0, m_sourceCatalogList, [list = m_sourceCatalogList, savedScrollValue] {
            if (auto* sb = list->verticalScrollBar()) {
                sb->setValue(std::clamp(savedScrollValue, sb->minimum(), sb->maximum()));
            }
        });
    }
}

void ObsDualMediaTestWindow::setCatalogThumbnailSize(int width) {
    if (!m_sourceCatalogList) return;
    m_catalogThumbnailWidth = width;
    const int height = width * 9 / 16;
    m_sourceCatalogList->setIconSize(QSize(width, height));
    m_sourceCatalogList->setGridSize(QSize(width + 14, height + 10));
    refreshCatalogUi();
}

void ObsDualMediaTestWindow::setProjectFrameRate(int index) {
    if (!m_projectFrameRate || index < 0) return;

    const ObsVideoFrameRate requested{
        m_projectFrameRate->itemData(index, Qt::UserRole).toUInt(),
        m_projectFrameRate->itemData(index, Qt::UserRole + 1).toUInt(),
    };
    if (m_context.setVideoFrameRate(requested)) {
        resizeDisplay(m_preview);
        resizeDisplay(m_program);
        LOG_INFO("OBS app: Project FPS selected: {}/{}.", requested.numerator, requested.denominator);
        return;
    }

    const ObsVideoFrameRate active = m_context.videoFrameRate();
    const auto& frameRates = ObsContext::supportedVideoFrameRates();
    const auto activeIt = std::find(frameRates.begin(), frameRates.end(), active);
    const QSignalBlocker blocker(m_projectFrameRate);
    if (activeIt != frameRates.end()) {
        m_projectFrameRate->setCurrentIndex(static_cast<int>(std::distance(frameRates.begin(), activeIt)));
    }
    QMessageBox::warning(this, localized("FPS dự án", "Project FPS"),
                         localized("Không thể đổi FPS khi OBS đang có output hoạt động.",
                                   "FPS cannot be changed while an OBS output is active."));
}

void ObsDualMediaTestWindow::setProgramRenderMode(int index) {
    if (!m_programRenderMode || index < 0) return;
    m_selectedProgramRenderMode = static_cast<ObsRenderMode>(m_programRenderMode->itemData(index).toInt());
    if (m_program.backend) m_program.backend->setRenderMode(m_selectedProgramRenderMode);
    if (m_program.fadeOutgoing) m_program.fadeOutgoing->setRenderMode(m_selectedProgramRenderMode);
    LOG_INFO("OBS Program render mode changed to {}.",
             m_selectedProgramRenderMode == ObsRenderMode::FitToScreen ? "FIT" : "DEFAULT");
}

void ObsDualMediaTestWindow::setProgramSourceId(uint64_t sourceId, bool refreshCatalog) {
    m_programSourceId = sourceId;
    const auto source = m_sourceCatalog ? m_sourceCatalog->find(sourceId) : std::nullopt;
    const bool captureVideo = source && (isVideoOrYouTubeVod(*source) ||
        source->type == ObsCatalogSourceType::ImageFile || isLiveStreamSource(*source));
    const bool captureContinuous = source && (isVideoOrYouTubeVod(*source) || isLiveStreamSource(*source));
    m_program.thumbnailGeneration.fetch_add(1);
    m_program.thumbnailSourceId.store(sourceId);
    m_program.thumbnailCaptureContinuous.store(captureContinuous);
    m_program.thumbnailCaptureEnabled.store(captureVideo);
    m_program.thumbnailUpdatePending.store(false);
    m_program.thumbnailFrameCounter = 0;
    m_program.thumbnailStagedFrameCount = 0;
    if (refreshCatalog) refreshCatalogUi();
}

void ObsDualMediaTestWindow::refreshPlaylistButtonUi() {
    if (!m_openPlaylistButton || !m_playlist) return;

    const bool hasPlaylist = !m_playlist->empty();
    const bool canNavigate = hasPlaylist && m_playlistMode && !m_fadeActive && m_playlist->size() > 1;
    if (m_playlistPreviousButton) {
        m_playlistPreviousButton->setEnabled(canNavigate &&
            (m_playlist->isLooping() || m_playlist->currentIndex() > 0));
        m_playlistPreviousButton->setToolTip(m_layoutMode == LayoutMode::Triple
            ? localized("Mục Playlist trước (màn MAIN)", "Previous Playlist item (MAIN)")
            : localized("Mục Playlist trước (PGM)", "Previous Playlist item (PGM)"));
    }
    if (m_playlistNextButton) {
        m_playlistNextButton->setEnabled(canNavigate &&
            (m_playlist->isLooping() || m_playlist->currentIndex() + 1 < m_playlist->size()));
        m_playlistNextButton->setToolTip(m_layoutMode == LayoutMode::Triple
            ? localized("Mục Playlist tiếp theo (màn MAIN)", "Next Playlist item (MAIN)")
            : localized("Mục Playlist tiếp theo (PGM)", "Next Playlist item (PGM)"));
    }
    if (m_playlistJumpButton) {
        const bool canJump = hasPlaylist && !(m_layoutMode == LayoutMode::Single && m_fadeActive);
        m_playlistJumpButton->setEnabled(canJump);
        if (!hasPlaylist) {
            m_playlistJumpButton->setToolTip(localized("Danh sách phát đang trống", "Playlist is empty"));
        } else if (m_playlistMode) {
            m_playlistJumpButton->setToolTip(
                localized("Chọn nhanh mục cần phát (%1/%2 đang chạy)", "Quick jump to playlist item (playing %1/%2)")
                    .arg(m_playlist->currentIndex() + 1).arg(m_playlist->size()));
        } else {
            m_playlistJumpButton->setToolTip(
                localized("Chọn nhanh mục để phát ngay trong danh sách (%1 mục)", "Quick pick playlist item to play (%1 item(s))")
                    .arg(m_playlist->size()));
        }
    }

    const bool narrow = width() < 760;

    if (m_playlistMode) {
        m_openPlaylistButton->setText(narrow ? localized("⏹ Dừng", "⏹ Stop") : localized("Dừng DS", "Stop Playlist"));
        m_openPlaylistButton->setToolTip(m_layoutMode == LayoutMode::Triple
            ? localized("Dừng danh sách phát trên màn MAIN (Chuột phải để quản lý DS)", "Stop playlist on MAIN screen (Right-click to manage)")
            : localized("Dừng danh sách phát trên PGM (Chuột phải để quản lý DS)", "Stop playlist on PGM (Right-click to manage)"));
        m_openPlaylistButton->setStyleSheet(QStringLiteral(
            "QPushButton { background: #9f2636; color: #ffffff; border: 1px solid #ff8794; font-weight: bold; padding: 0 4px; }"
            "QPushButton:hover { background: #c43146; }"
            "QPushButton:pressed { background: #7e1d2b; }"));
        return;
    }

    if (!m_playlist->empty()) {
        m_openPlaylistButton->setText(narrow ? localized("▶ Phát", "▶ Play") : localized("Phát DS", "Play Playlist"));
        m_openPlaylistButton->setToolTip(m_layoutMode == LayoutMode::Triple
            ? localized("Phát danh sách trên màn MAIN (Chuột phải để quản lý DS)", "Play playlist on MAIN screen (Right-click to manage)")
            : localized("Phát danh sách trên PGM (Chuột phải để quản lý DS)", "Play playlist on PGM (Right-click to manage)"));
        m_openPlaylistButton->setStyleSheet(QStringLiteral(
            "QPushButton { background: #168044; color: #ffffff; border: 1px solid #55c47f; font-weight: bold; padding: 0 4px; }"
            "QPushButton:hover { background: #1b9952; }"
            "QPushButton:pressed { background: #106934; }"));
        return;
    }

    m_openPlaylistButton->setText(narrow ? localized("📋 DS", "📋 List") : localized("Danh sách", "Playlist"));
    m_openPlaylistButton->setToolTip(m_layoutMode == LayoutMode::Triple
        ? localized("Mở trình quản lý danh sách phát màn MAIN", "Open MAIN playlist manager")
        : localized("Mở trình quản lý danh sách phát", "Open playlist manager"));
    m_openPlaylistButton->setStyleSheet(QString());
}

void ObsDualMediaTestWindow::refreshPlaylistUi() {
    refreshPlaylistButtonUi();
    if (!m_playlistList || !m_playlistStatus) return;

    const bool editing = m_playlistEditing && !m_playlistMode;
    const size_t itemCount = editing ? m_playlistDraft.size() : m_playlist->size();

    m_playlistList->clear();
    const QString activeTag = (m_layoutMode == LayoutMode::Triple) ? QStringLiteral("  [MAIN]") : QStringLiteral("  [PGM]");
    for (size_t index = 0; index < itemCount; ++index) {
        const uint64_t sourceId = editing ? m_playlistDraft[index] : m_playlist->sourceIdAt(index);
        const auto source = m_sourceCatalog->find(sourceId);
        const QString name = source ? catalogSourceName(*source, m_language == UiLanguage::Vietnamese)
                                    : localized("Thiếu nguồn", "Missing source");
        auto* item = new QListWidgetItem(QStringLiteral("%1. %2").arg(index + 1).arg(name), m_playlistList);
        if (m_playlistMode && index == m_playlist->currentIndex()) item->setText(item->text() + activeTag);
    }

    if (editing) {
        m_playlistStatus->setText(itemCount == 0 ? localized("Danh sách: Trống", "Playlist: Empty")
            : localized("Danh sách: Đang chỉnh sửa | %1 mục", "Playlist: Editing | %1 item(s)").arg(itemCount));
    } else {
        const QString targetName = (m_layoutMode == LayoutMode::Triple) ? QStringLiteral("MAIN") : QStringLiteral("PGM");
        m_playlistStatus->setText(m_playlist->empty() ? localized("Danh sách: Trống", "Playlist: Empty")
            : localized("Danh sách: %1 | Chỉ %4 %2/%3", "Playlist: %1 | %4-only %2/%3")
                .arg(m_playlistMode ? localized("Đang chạy", "Running") : localized("Sẵn sàng", "Ready"))
                .arg(m_playlist->currentIndex() + 1).arg(m_playlist->size()).arg(targetName));
    }
}

void ObsDualMediaTestWindow::showPlaylistManager() {
    if (!m_playlistDialog) {
        m_playlistDialog = new QDialog(this);
        bindLocalizedProperty(m_playlistDialog, "windowTitle", "Quản lý danh sách phát OBS", "OBS Playlist Manager");
        m_playlistDialog->resize(760, 470);
        auto* layout = new QVBoxLayout(m_playlistDialog);
        auto* columns = new QHBoxLayout();

        auto* availableColumn = new QVBoxLayout();
        auto* availableLabel = new QLabel(m_playlistDialog);
        bindLocalizedProperty(availableLabel, "text", "Nguồn có sẵn", "Available Inputs");
        availableColumn->addWidget(availableLabel);
        auto* available = new QListWidget(m_playlistDialog);
        available->setObjectName(QStringLiteral("playlistAvailableInputs"));
        availableColumn->addWidget(available, 1);
        columns->addLayout(availableColumn, 1);

        auto* commands = new QVBoxLayout();
        auto* add = new QPushButton(QStringLiteral(">"), m_playlistDialog);
        auto* remove = new QPushButton(QStringLiteral("<"), m_playlistDialog);
        bindLocalizedProperty(add, "toolTip", "Thêm vào danh sách phát", "Add to playlist");
        bindLocalizedProperty(remove, "toolTip", "Xoá khỏi danh sách phát", "Remove from playlist");
        commands->addStretch();
        commands->addWidget(add);
        commands->addWidget(remove);
        commands->addStretch();
        columns->addLayout(commands);

        auto* playlistColumn = new QVBoxLayout();
        auto* playlistLabel = new QLabel(m_playlistDialog);
        playlistLabel->setObjectName(QStringLiteral("playlistTargetHeaderLabel"));
        playlistColumn->addWidget(playlistLabel);
        m_playlistList = new QListWidget(m_playlistDialog);
        playlistColumn->addWidget(m_playlistList, 1);
        auto* reorder = new QHBoxLayout();
        auto* up = new QPushButton(QStringLiteral("Up"), m_playlistDialog);
        auto* down = new QPushButton(QStringLiteral("Down"), m_playlistDialog);
        bindLocalizedProperty(up, "text", "Lên", "Up");
        bindLocalizedProperty(down, "text", "Xuống", "Down");
        bindLocalizedProperty(up, "toolTip", "Di chuyển lên trên", "Move up");
        bindLocalizedProperty(down, "toolTip", "Di chuyển xuống dưới", "Move down");
        reorder->addWidget(up);
        reorder->addWidget(down);
        playlistColumn->addLayout(reorder);
        columns->addLayout(playlistColumn, 1);
        layout->addLayout(columns, 1);

        auto* footer = new QHBoxLayout();
        m_playlistLoop = new QCheckBox(QStringLiteral("Loop Playlist"), m_playlistDialog);
        m_autoNext = new QCheckBox(QStringLiteral("Auto Next"), m_playlistDialog);
        bindLocalizedProperty(m_playlistLoop, "text", "Lặp danh sách", "Loop Playlist");
        bindLocalizedProperty(m_autoNext, "text", "Tự động tiếp", "Auto Next");
        bindLocalizedProperty(m_playlistLoop, "toolTip", "Lặp lại toàn bộ danh sách khi phát hết", "Repeat entire playlist in a loop");
        bindLocalizedProperty(m_autoNext, "toolTip", "Tự động phát mục tiếp theo khi hết clip", "Automatically play next item when clip ends");
        m_playlistLoop->setChecked(m_playlist->isLooping());
        m_autoNext->setChecked(m_playlist->isAutoNext());
        m_playlistStatus = new QLabel(m_playlistDialog);
        m_playlistSaveButton = new QPushButton(QStringLiteral("Save"), m_playlistDialog);
        m_playlistCancelButton = new QPushButton(QStringLiteral("Cancel"), m_playlistDialog);
        bindLocalizedProperty(m_playlistSaveButton, "text", "Lưu", "Save");
        bindLocalizedProperty(m_playlistCancelButton, "text", "Huỷ", "Cancel");
        footer->addWidget(m_playlistLoop);
        footer->addWidget(m_autoNext);
        footer->addWidget(m_playlistStatus, 1);
        footer->addWidget(m_playlistSaveButton);
        footer->addWidget(m_playlistCancelButton);
        layout->addLayout(footer);

        connect(add, &QPushButton::clicked, this, [this, available] {
            const auto* item = available->currentItem();
            if (!item) return;
            m_playlistDraft.push_back(item->data(Qt::UserRole).toULongLong());
            refreshPlaylistUi();
        });
        connect(remove, &QPushButton::clicked, this, &ObsDualMediaTestWindow::removeSelectedPlaylistStep);
        connect(up, &QPushButton::clicked, this, [this] { movePlaylistStep(-1); });
        connect(down, &QPushButton::clicked, this, [this] { movePlaylistStep(1); });
        connect(m_playlistSaveButton, &QPushButton::clicked, this, &ObsDualMediaTestWindow::savePlaylistManager);
        connect(m_playlistCancelButton, &QPushButton::clicked, this, &ObsDualMediaTestWindow::cancelPlaylistManager);
        connect(m_playlistDialog, &QDialog::rejected, this, &ObsDualMediaTestWindow::cancelPlaylistManager);
        connect(m_playlistLoop, &QCheckBox::toggled, this, [this](bool checked) {
            if (m_playlist) m_playlist->setLoop(checked);
            refreshPlaylistUi();
            saveWorkspace();
        });
        connect(m_autoNext, &QCheckBox::toggled, this, [this](bool checked) {
            if (m_playlist) m_playlist->setAutoNext(checked);
            refreshPlaylistUi();
            saveWorkspace();
        });
    }

    if (auto* targetLabel = m_playlistDialog->findChild<QLabel*>(QStringLiteral("playlistTargetHeaderLabel"))) {
        targetLabel->setText(m_layoutMode == LayoutMode::Triple
            ? localized("Danh sách phát màn MAIN", "MAIN Screen Playlist")
            : localized("Danh sách phát PGM", "PGM Playlist"));
    }

    m_playlistDraft.clear();
    for (size_t index = 0; index < m_playlist->size(); ++index) m_playlistDraft.push_back(m_playlist->sourceIdAt(index));
    m_playlistEditing = true;
    if (m_playlistLoop) {
        const QSignalBlocker blocker(m_playlistLoop);
        m_playlistLoop->setChecked(m_playlist->isLooping());
    }
    if (m_autoNext) {
        const QSignalBlocker blocker(m_autoNext);
        m_autoNext->setChecked(m_playlist->isAutoNext());
    }

    auto* available = m_playlistDialog->findChild<QListWidget*>(QStringLiteral("playlistAvailableInputs"));
    available->clear();
    for (const auto& source : m_sourceCatalog->sources()) {
        if (!obsCatalogSourceHasTimeline(source)) continue;
        const QString name = catalogSourceName(source, m_language == UiLanguage::Vietnamese);
        auto* item = new QListWidgetItem(QStringLiteral("#%1  %2").arg(source.id).arg(name), available);
        item->setData(Qt::UserRole, QVariant::fromValue<qulonglong>(source.id));
    }
    refreshPlaylistUi();
    m_playlistDialog->show();
    m_playlistDialog->raise();
    m_playlistDialog->activateWindow();
}

void ObsDualMediaTestWindow::savePlaylistManager() {
    if (!m_playlist) return;
    m_playlist->clear();
    for (const uint64_t sourceId : m_playlistDraft) m_playlist->addSource(sourceId);
    if (m_playlistLoop) m_playlist->setLoop(m_playlistLoop->isChecked());
    if (m_autoNext) m_playlist->setAutoNext(m_autoNext->isChecked());
    m_playlistDraft.clear();
    m_playlistEditing = false;
    if (m_playlistDialog) m_playlistDialog->hide();
    refreshPlaylistUi();
    saveWorkspace();
    LOG_INFO("OBS playlist: saved {} step(s); playback remains stopped until Play Playlist is pressed.", m_playlist->size());
}

void ObsDualMediaTestWindow::cancelPlaylistManager() {
    m_playlistDraft.clear();
    m_playlistEditing = false;
    if (m_playlistDialog) m_playlistDialog->hide();
    refreshPlaylistUi();
    LOG_INFO("OBS playlist: edit cancelled.");
}

uint64_t ObsDualMediaTestWindow::restoreWorkspace() {
    if (!m_workspaceStateStore || !m_sourceCatalog || !m_playlist) return 0;

    WorkspaceState state;
    std::string error;
    const WorkspaceLoadStatus status = m_workspaceStateStore->load(state, error);
    if (status == WorkspaceLoadStatus::NotFound) {
        LOG_INFO("OBS workspace: no saved workspace found at '{}'.",
                 m_workspaceStateStore->filePath().string());
        return 0;
    }
    if (status != WorkspaceLoadStatus::Loaded) {
        LOG_WARN("OBS workspace: ignored unreadable workspace '{}': {}",
                 m_workspaceStateStore->filePath().string(), error);
        return 0;
    }

    applyWorkspaceSettings(state, false);
    const uint64_t restoredPreviewId = appendWorkspaceState(state);
    LOG_INFO("OBS workspace: automatic session loaded from '{}'.", m_workspaceStateStore->filePath().string());
    return restoredPreviewId;
}

uint64_t ObsDualMediaTestWindow::appendWorkspaceState(const WorkspaceState& state) {
    if (!m_sourceCatalog || !m_playlist) return 0;

    std::unordered_map<uint64_t, uint64_t> restoredIds;
    restoredIds.reserve(state.sources.size());
    size_t skippedSources = 0;
    for (const WorkspaceSourceRecord& savedSource : state.sources) {
        uint64_t restoredId = 0;
        if (savedSource.type == ObsCatalogSourceType::RtspCamera) {
            const QUrl endpoint(QString::fromUtf8(savedSource.endpoint.c_str()));
            const bool validScheme = endpoint.scheme().compare(QStringLiteral("rtsp"), Qt::CaseInsensitive) == 0 ||
                endpoint.scheme().compare(QStringLiteral("rtsps"), Qt::CaseInsensitive) == 0;
            if (endpoint.isValid() && validScheme && !endpoint.host().isEmpty()) {
                restoredId = m_sourceCatalog->addRtsp(savedSource.endpoint, savedSource.displayName);
            }
        } else if (savedSource.type == ObsCatalogSourceType::YouTubeVideo) {
            const QString ytUrl = QString::fromUtf8(savedSource.endpoint.c_str());
            if (ObsYouTubeService::isValidYouTubeUrl(ytUrl)) {
                const bool cacheExists = !savedSource.isLiveStream && !savedSource.path.empty() &&
                    std::filesystem::is_regular_file(savedSource.path);
                restoredId = m_sourceCatalog->addYouTube(
                    savedSource.endpoint, savedSource.displayName, savedSource.maxHeight,
                    cacheExists ? savedSource.path : std::filesystem::path{},
                    savedSource.isLiveStream, {});
            }
        } else if (savedSource.type != ObsCatalogSourceType::ColorBlank && !savedSource.path.empty()) {
            restoredId = m_sourceCatalog->add(savedSource.path);
            if (restoredId != 0 && !savedSource.optimizedPath.empty() &&
                std::filesystem::is_regular_file(savedSource.optimizedPath)) {
                m_sourceCatalog->updateOptimizedPath(restoredId, savedSource.optimizedPath);
            }
        }

        if (restoredId == 0) {
            ++skippedSources;
            continue;
        }
        restoredIds.emplace(savedSource.sourceId, restoredId);
        if (const auto source = m_sourceCatalog->find(restoredId)) {
            if (source->type == ObsCatalogSourceType::YouTubeVideo) {
                if (isYouTubeSourceReady(*source) && !source->isLiveStream) {
                    ObsThumbnailService::instance().request(source->id, source->path, source->type);
                } else if (m_youtubeService) {
                    m_youtubeProgressText[source->id] = localized("Đang chuẩn bị...", "Preparing...");
                    m_youtubeService->prepareSource(
                        source->id, QString::fromUtf8(source->endpoint.c_str()),
                        source->maxHeight, youtubeCacheDir());
                }
            } else if (source->type != ObsCatalogSourceType::RtspCamera) {
                const auto& thumbPath = (!source->optimizedPath.empty() && std::filesystem::is_regular_file(source->optimizedPath))
                    ? source->optimizedPath
                    : source->path;
                ObsThumbnailService::instance().request(source->id, thumbPath, source->type);
                if (ObsMediaOptimizerService::isOptimizationEnabled() && source->optimizedPath.empty()) {
                    scheduleMediaOptimization(source->id, false, false);
                }
            }
        }
    }

    m_playlist->clear();
    m_playlist->setLoop(state.playlistLoop);
    m_playlist->setAutoNext(state.playlistAutoNext);
    for (const uint64_t savedSourceId : state.playlistSourceIds) {
        const auto restored = restoredIds.find(savedSourceId);
        if (restored == restoredIds.end()) continue;
        const auto source = m_sourceCatalog->find(restored->second);
        if (source && obsCatalogSourceHasTimeline(*source)) m_playlist->addSource(source->id);
    }

    uint64_t restoredPreviewId = 0;
    if (const auto restored = restoredIds.find(state.previewSourceId); restored != restoredIds.end()) {
        restoredPreviewId = restored->second;
        const auto src = m_sourceCatalog->find(restoredPreviewId);
        const bool previewLoop = (src && isVideoOrYouTubeVod(*src)) ? true : state.previewLoop;
        m_lastProgramSnapshots[restoredPreviewId] = {
            restoredPreviewId, state.previewPositionMs, 0, previewLoop, true};
    }
    if (const auto restored = restoredIds.find(state.programSourceId); restored != restoredIds.end()) {
        const auto src = m_sourceCatalog->find(restored->second);
        const bool programLoop = (src && isVideoOrYouTubeVod(*src)) ? true : state.programLoop;
        m_lastProgramSnapshots[restored->second] = {
            restored->second, state.programPositionMs, 0, programLoop, true};
    }

    for (size_t z = 0; z < 3; ++z) {
        auto& zone = m_tripleZones[z];
        const auto& savedZone = state.zones[z];
        uint64_t restoredZoneSourceId = 0;
        if (const auto it = restoredIds.find(savedZone.sourceId); it != restoredIds.end()) {
            restoredZoneSourceId = it->second;
            const auto src = m_sourceCatalog->find(restoredZoneSourceId);
            const bool isMainVideo = (z == 1 && src && isVideoOrYouTubeVod(*src));
            const auto existingIt = m_lastProgramSnapshots.find(restoredZoneSourceId);
            const bool existingLoop = (existingIt != m_lastProgramSnapshots.end() && existingIt->second.looping);
            m_lastProgramSnapshots[restoredZoneSourceId] = {
                restoredZoneSourceId, savedZone.positionMs, 0, isMainVideo || savedZone.loop || existingLoop, true};
        }
        zone.sourceId = restoredZoneSourceId;
        if (z == 1) {
            const auto src = restoredZoneSourceId != 0 ? m_sourceCatalog->find(restoredZoneSourceId) : std::nullopt;
            if (!src || isVideoOrYouTubeVod(*src) || src->type == ObsCatalogSourceType::ColorBlank) {
                zone.looping = true;
            }
        }
    }

    if (state.layoutMode == 1) {
        setLayoutMode(LayoutMode::Triple);
    } else {
        setLayoutMode(LayoutMode::Single);
    }

    LOG_INFO("OBS workspace: restored {} source(s), {} playlist step(s); skipped {} invalid source(s).",
             restoredIds.size(), m_playlist->size(), skippedSources);
    return restoredPreviewId;
}

WorkspaceState ObsDualMediaTestWindow::captureWorkspaceState() const {
    WorkspaceState state;
    if (!m_sourceCatalog || !m_playlist) return state;
    state.sources.reserve(m_sourceCatalog->sources().size());
    for (const ObsCatalogSource& source : m_sourceCatalog->sources()) {
        if (source.systemSource || source.type == ObsCatalogSourceType::ColorBlank) continue;
        state.sources.push_back({source.id, source.type, source.path, source.endpoint,
                                 source.displayName, source.isLiveStream, source.maxHeight,
                                 source.optimizedPath});
    }
    state.playlistSourceIds.reserve(m_playlist->size());
    for (size_t index = 0; index < m_playlist->size(); ++index) {
        state.playlistSourceIds.push_back(m_playlist->sourceIdAt(index));
    }
    state.previewSourceId = m_previewSourceId;
    state.programSourceId = m_programSourceId;
    state.playlistLoop = m_playlist->isLooping();
    state.playlistAutoNext = m_playlist->isAutoNext();
    const ObsVideoFrameRate frameRate = m_context.videoFrameRate();
    state.fpsNumerator = frameRate.numerator;
    state.fpsDenominator = frameRate.denominator;
    state.programRenderMode = static_cast<int>(m_selectedProgramRenderMode);
    state.fadeDurationMs = m_fadeDuration ? m_fadeDuration->currentData().toInt() : 700;
    state.thumbnailWidth = m_catalogThumbnailWidth;
    state.sourceTypeFilter = m_sourceTypeFilter ? m_sourceTypeFilter->currentData().toInt() : -1;
    const PlaybackSnapshot preview = capturePreviewSnapshot();
    const PlaybackSnapshot program = captureProgramSnapshot();
    state.previewPositionMs = preview.positionMs;
    state.programPositionMs = program.positionMs;
    state.previewLoop = preview.looping;
    state.programLoop = program.looping;
    state.previewVolume = m_preview.volume;
    state.programVolume = m_program.volume;
    state.previewMuted = m_preview.audioMuted;
    state.programMuted = m_program.audioMuted;
    state.outputScreenName = m_outputScreenName;
    state.layoutMode = m_layoutMode == LayoutMode::Triple ? 1 : 0;
    state.canvasWidth = m_canvasWidth;
    state.canvasHeight = m_canvasHeight;
    state.activeZoneIndex = m_activeZoneIndex;
    state.blackoutAll = m_blackoutAll.load();
    for (size_t z = 0; z < 3; ++z) {
        const auto& zone = m_tripleZones[z];
        auto& out = state.zones[z];
        out.x = zone.x;
        out.y = zone.y;
        out.width = zone.width;
        out.height = zone.height;
        out.renderMode = static_cast<int>(zone.renderMode);
        out.sourceId = zone.sourceId;
        out.positionMs = zone.activeBackend && zone.activeBackend->isOpen() ? zone.activeBackend->positionMs() : 0;
        out.loop = zone.activeBackend && zone.activeBackend->isOpen() ? zone.activeBackend->isLooping() : zone.looping;
        out.volume = zone.volume;
        out.muted = zone.audioMuted;
        out.blackout = zone.blackout;
    }
    return state;
}

void ObsDualMediaTestWindow::applyWorkspaceSettings(const WorkspaceState& state, bool applyFrameRate) {
    if (applyFrameRate && state.fpsNumerator > 0 && state.fpsDenominator > 0) {
        const ObsVideoFrameRate requested{state.fpsNumerator, state.fpsDenominator};
        if (m_context.setVideoFrameRate(requested) && m_projectFrameRate) {
            const auto& frameRates = ObsContext::supportedVideoFrameRates();
            const auto selected = std::find(frameRates.begin(), frameRates.end(), requested);
            if (selected != frameRates.end()) {
                const QSignalBlocker blocker(m_projectFrameRate);
                m_projectFrameRate->setCurrentIndex(static_cast<int>(std::distance(frameRates.begin(), selected)));
            }
        }
    }

    if (m_programRenderMode) {
        const int index = m_programRenderMode->findData(state.programRenderMode);
        if (index >= 0) {
            const QSignalBlocker blocker(m_programRenderMode);
            m_programRenderMode->setCurrentIndex(index);
            m_selectedProgramRenderMode = static_cast<ObsRenderMode>(state.programRenderMode);
        }
    }
    if (m_program.backend) m_program.backend->setRenderMode(m_selectedProgramRenderMode);
    if (m_fadeDuration) {
        const int index = m_fadeDuration->findData(state.fadeDurationMs);
        if (index >= 0) m_fadeDuration->setCurrentIndex(index);
    }
    if (m_catalogThumbnailSize) {
        const int index = m_catalogThumbnailSize->findData(state.thumbnailWidth);
        if (index >= 0) m_catalogThumbnailSize->setCurrentIndex(index);
    }
    if (m_sourceTypeFilter) {
        const int index = m_sourceTypeFilter->findData(state.sourceTypeFilter);
        if (index >= 0) m_sourceTypeFilter->setCurrentIndex(index);
    }
    if (m_preview.volumeSlider) m_preview.volumeSlider->setValue(qRound(state.previewVolume * 100.0f));
    if (m_program.volumeSlider) m_program.volumeSlider->setValue(qRound(state.programVolume * 100.0f));
    if (m_preview.muteButton) m_preview.muteButton->setChecked(state.previewMuted);
    if (m_program.muteButton) m_program.muteButton->setChecked(state.programMuted);
    m_outputScreenName = state.outputScreenName;
    m_canvasWidth = std::clamp(state.canvasWidth, 16, 16384);
    m_canvasHeight = std::clamp(state.canvasHeight, 16, 16384);
    m_activeZoneIndex = std::clamp(state.activeZoneIndex, 0, 2);
    m_blackoutAll.store(state.blackoutAll);
    if (m_blackoutAllButton) {
        const QSignalBlocker blocker(m_blackoutAllButton);
        m_blackoutAllButton->setChecked(state.blackoutAll);
    }
    for (size_t z = 0; z < 3; ++z) {
        auto& zone = m_tripleZones[z];
        const auto& in = state.zones[z];
        zone.x = in.x;
        zone.y = in.y;
        zone.width = in.width;
        zone.height = in.height;
        zone.renderMode = static_cast<ObsRenderMode>(std::clamp(in.renderMode, 0, 2));
        zone.looping = (z == 1) ? true : in.loop;
        zone.volume = in.volume;
        zone.audioMuted = in.muted;
        zone.blackout = in.blackout;
        if (zone.fitCombo) {
            const int fitIdx = zone.fitCombo->findData(static_cast<int>(zone.renderMode));
            if (fitIdx >= 0) {
                const QSignalBlocker blocker(zone.fitCombo);
                zone.fitCombo->setCurrentIndex(fitIdx);
            }
        }
        if (zone.blackoutButton) {
            const QSignalBlocker blocker(zone.blackoutButton);
            zone.blackoutButton->setChecked(zone.blackout);
        }
    }
    m_testPatternDirty.store(true);
    selectActiveZone(m_activeZoneIndex);
}

bool ObsDualMediaTestWindow::replaceWorkspace(const WorkspaceState& state) {
    if (m_fadeActive) {
        QMessageBox::warning(this, localized("Đang chuyển cảnh", "Transition active"),
                             localized("Không thể mở workspace khi FADE đang chạy.",
                                       "A workspace cannot be opened while FADE is active."));
        return false;
    }

    if (m_playlistMode) stopPlaylist();
    cancelPlaylistManager();
    if (m_youtubeService) m_youtubeService->cancelAll();
    if (m_mediaOptimizerService) m_mediaOptimizerService->cancelAll();
    ObsThumbnailService::instance().cancelPendingAndWait();
    closePanels();

    m_sourcePosters.clear();
    m_sourceThumbnails.clear();
    m_sourceTimelineFrames.clear();
    m_catalogThumbnailLabels.clear();
    m_catalogTitleLabels.clear();
    m_youtubeProgressText.clear();
    m_youtubeErrorText.clear();
    m_mediaOptimizeProgressText.clear();
    m_youtubeAutoPlayMainIds.clear();
    m_sourceThumbnailSnapshots.clear();
    m_sourceTimelineFrameSnapshots.clear();
    m_sourcesWithTimelineThumbnail.clear();
    m_lastProgramSnapshots.clear();
    m_stagedPreviewFrame = {};
    m_stagedPreviewSnapshot = {};
    m_stagedPreviewFrameSourceId = 0;
    m_previewSourceId = 0;
    m_programSourceId = 0;

    m_playlist = std::make_unique<ObsPlaylist>();
    m_sourceCatalog = std::make_unique<ObsSourceCatalog>();
    applyWorkspaceSettings(state, true);
    const uint64_t previewBlankId = m_sourceCatalog->addSystemBlank("Blank 1");
    const uint64_t programBlankId = m_sourceCatalog->addSystemBlank("Blank 2");
    if (const auto blank = m_sourceCatalog->find(previewBlankId)) stagePreviewSource(*blank);
    if (const auto blank = m_sourceCatalog->find(programBlankId)) {
        m_program.backend->setAudioOutputEnabled(true);
        m_program.backend->setLooping(true);
        if (!m_program.backend->open(*blank)) {
            LOG_ERROR("OBS workspace: failed to open the safe Program Blank while replacing workspace.");
            return false;
        }
        setProgramSourceId(programBlankId, false);
        initializeDisplay(m_program);
    }

    const uint64_t restoredPreviewId = appendWorkspaceState(state);
    if (const auto restoredPreview = m_sourceCatalog->find(restoredPreviewId)) stagePreviewSource(*restoredPreview);
    refreshCatalogUi();
    refreshPlaylistButtonUi();
    refreshPlaylistUi();
    QTimer::singleShot(0, this, [this] {
        initializeDisplay(m_preview);
        initializeDisplay(m_program);
        updateMonitorLayout();
    });
    return true;
}

bool ObsDualMediaTestWindow::saveWorkspace() {
    if (!m_workspaceStateStore) return false;
    const WorkspaceState state = captureWorkspaceState();

    std::string error;
    if (!m_workspaceStateStore->save(state, error)) {
        LOG_ERROR("OBS workspace: failed to save '{}': {}", m_workspaceStateStore->filePath().string(), error);
        return false;
    }
    LOG_INFO("OBS workspace: atomically saved {} source(s) and {} playlist step(s) to '{}'.",
             state.sources.size(), state.playlistSourceIds.size(), m_workspaceStateStore->filePath().string());
    return true;
}

bool ObsDualMediaTestWindow::saveWorkspaceTo(const std::filesystem::path& filePath) {
    WorkspaceStateStore store(filePath);
    const WorkspaceState state = captureWorkspaceState();
    std::string error;
    if (!store.save(state, error)) {
        LOG_ERROR("OBS workspace document: failed to save '{}': {}", filePath.string(), error);
        QMessageBox::critical(this, localized("Không thể lưu workspace", "Cannot save workspace"),
                              localized("Không thể ghi file workspace:\n%1", "Cannot write workspace file:\n%1")
                                  .arg(QString::fromUtf8(error.c_str())));
        return false;
    }
    LOG_INFO("OBS workspace document: saved {} source(s) and {} playlist step(s) to '{}'.",
             state.sources.size(), state.playlistSourceIds.size(), filePath.string());
    return true;
}

void ObsDualMediaTestWindow::saveWorkspaceDocument(bool saveAs) {
    QString selectedPath;
    if (!saveAs && !m_currentWorkspaceFile.empty()) {
        selectedPath = QString::fromStdWString(m_currentWorkspaceFile.wstring());
    } else {
        QSettings settings;
        const QString initialDirectory = settings.value(
            QStringLiteral("workspace/lastDirectory"), QDir::homePath()).toString();
        selectedPath = QFileDialog::getSaveFileName(
            this, localized("Lưu workspace", "Save Workspace"),
            QDir(initialDirectory).filePath(QStringLiteral("program1.ms")),
            localized("Workspace MediaSwitcher (*.ms)", "MediaSwitcher Workspace (*.ms)"));
        if (selectedPath.isEmpty()) return;
        if (QFileInfo(selectedPath).suffix().compare(QStringLiteral("ms"), Qt::CaseInsensitive) != 0) {
            selectedPath += QStringLiteral(".ms");
        }
        settings.setValue(QStringLiteral("workspace/lastDirectory"), QFileInfo(selectedPath).absolutePath());
    }

    const std::filesystem::path filePath(selectedPath.toStdWString());
    if (!saveWorkspaceTo(filePath)) return;
    m_currentWorkspaceFile = filePath;
    setWindowTitle(QStringLiteral("%1 — %2").arg(AppInfo::NAME, QFileInfo(selectedPath).fileName()));
    QMessageBox::information(this, localized("Đã lưu workspace", "Workspace saved"),
                             localized("Đã lưu workspace vào:\n%1", "Workspace saved to:\n%1").arg(selectedPath));
}

void ObsDualMediaTestWindow::openWorkspaceDocument() {
    QSettings settings;
    const QString initialDirectory = settings.value(
        QStringLiteral("workspace/lastDirectory"), QDir::homePath()).toString();
    const QString selectedPath = QFileDialog::getOpenFileName(
        this, localized("Mở workspace", "Open Workspace"), initialDirectory,
        localized("Workspace MediaSwitcher (*.ms)", "MediaSwitcher Workspace (*.ms)"));
    if (selectedPath.isEmpty()) return;

    WorkspaceState state;
    std::string error;
    const std::filesystem::path filePath(selectedPath.toStdWString());
    const WorkspaceLoadStatus status = WorkspaceStateStore(filePath).load(state, error);
    if (status != WorkspaceLoadStatus::Loaded) {
        QMessageBox::critical(this, localized("Workspace không hợp lệ", "Invalid workspace"),
                              localized("Không thể mở file workspace:\n%1", "Cannot open workspace file:\n%1")
                                  .arg(QString::fromUtf8(error.c_str())));
        LOG_WARN("OBS workspace document: rejected '{}': {}", filePath.string(), error);
        return;
    }

    saveWorkspace();
    if (!replaceWorkspace(state)) return;
    m_currentWorkspaceFile = filePath;
    settings.setValue(QStringLiteral("workspace/lastDirectory"), QFileInfo(selectedPath).absolutePath());
    setWindowTitle(QStringLiteral("%1 — %2").arg(AppInfo::NAME, QFileInfo(selectedPath).fileName()));
    saveWorkspace();
    LOG_INFO("OBS workspace document: opened '{}'.", filePath.string());
}

void ObsDualMediaTestWindow::toggleFullscreen() {
    if (isFullScreen()) showNormal();
    else showFullScreen();
}

QScreen* ObsDualMediaTestWindow::selectedOutputScreen() const {
    const QList<QScreen*> screens = QGuiApplication::screens();
    if (!m_outputScreenName.empty()) {
        const QString selectedName = QString::fromUtf8(m_outputScreenName.c_str());
        const auto selected = std::find_if(screens.begin(), screens.end(), [&selectedName](QScreen* screen) {
            return screen && screen->name() == selectedName;
        });
        return selected != screens.end() ? *selected : nullptr;
    }
    return screens.size() >= 2 ? screens.at(1) : nullptr;
}

void ObsDualMediaTestWindow::selectOutputScreen() {
    const QList<QScreen*> screens = QGuiApplication::screens();
    if (screens.isEmpty()) return;

    QStringList choices;
    int selectedIndex = 0;
    const QString currentName = QString::fromUtf8(m_outputScreenName.c_str());
    for (int index = 0; index < screens.size(); ++index) {
        QScreen* screen = screens.at(index);
        const QRect geometry = screen->geometry();
        choices.push_back(QStringLiteral("%1 — %2×%3 (%4,%5)%6")
            .arg(screen->name())
            .arg(geometry.width()).arg(geometry.height())
            .arg(geometry.x()).arg(geometry.y())
            .arg(screen == QGuiApplication::primaryScreen()
                ? localized(" — Màn hình chính", " — Primary") : QString{}));
        if (screen->name() == currentName) selectedIndex = index;
    }

    bool accepted = false;
    const QString selected = QInputDialog::getItem(
        this, localized("Chọn màn hình output", "Select Output Screen"),
        localized("Màn hình dùng cho PGM toàn màn hình:", "Screen for fullscreen PGM output:"),
        choices, selectedIndex, false, &accepted);
    if (!accepted) return;
    const int index = choices.indexOf(selected);
    if (index < 0 || index >= screens.size()) return;

    const bool reopenOutput = m_programOutput && m_programOutput->isVisible();
    if (reopenOutput) m_programOutput->hide();
    m_outputScreenName = screens.at(index)->name().toUtf8().toStdString();
    saveWorkspace();
    LOG_INFO("OBS program output: selected screen '{}'.", m_outputScreenName);
    if (reopenOutput) toggleProgramOutputFullscreen();
}

void ObsDualMediaTestWindow::toggleProgramOutputFullscreen() {
    if (m_programOutput && m_programOutput->isVisible()) {
        m_programOutput->hide();
        updateFullscreenUi();
        LOG_INFO("OBS program output: fullscreen output closed.");
        return;
    }

    QScreen* outputScreen = selectedOutputScreen();
    if (!outputScreen) {
        QMessageBox::information(this, localized("TOÀN MÀN HÌNH", "FULL SCREEN"),
                                 localized("Màn hình output đã chọn không còn khả dụng. Hãy vào Đầu ra → Chọn màn hình output.",
                                           "The selected output screen is unavailable. Choose Output → Select Output Screen."));
        LOG_WARN("OBS program output: selected fullscreen screen is unavailable.");
        return;
    }

    if (m_layoutMode == LayoutMode::Triple) {
        const QRect screenGeom = outputScreen->geometry();
        if (screenGeom.width() != m_canvasWidth || screenGeom.height() != m_canvasHeight) {
            const auto reply = QMessageBox::warning(
                this,
                localized("Cảnh báo độ phân giải Output", "Output Resolution Mismatch"),
                localized("Canvas 3 vùng khai báo: %1×%2 px\nMàn hình output '%3' hiện tại: %4×%5 px\n\n"
                          "Để mapping đúng từng pixel sang bộ xử lý LED (Colorlight), kích thước màn hình nên khớp với Canvas.\n"
                          "Bạn có muốn tiếp tục mở Output (vẽ đúng toạ độ pixel gốc) không?",
                          "Configured 3-zone Canvas: %1×%2 px\nSelected output screen '%3': %4×%5 px\n\n"
                          "For pixel-perfect LED processor mapping, screen resolution should match Canvas.\n"
                          "Do you want to open Output anyway (1:1 pixel mapping)?")
                    .arg(m_canvasWidth).arg(m_canvasHeight)
                    .arg(outputScreen->name())
                    .arg(screenGeom.width()).arg(screenGeom.height()),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);
            if (reply != QMessageBox::Yes) return;
        }
    }

    if (!m_programOutput) {
        m_programOutput = std::make_unique<ObsProgramOutputWindow>([this](uint32_t w, uint32_t h) {
            if (m_layoutMode == LayoutMode::Triple) {
                renderProgramCanvas(w, h, false);
            } else if (m_program.backend && m_program.backend->isOpen()) {
                m_program.backend->render(w, h);
            }
        }, nullptr, true);
        m_programOutput->installEventFilter(this);
    }
    m_programOutput->setWindowTitle(localized("MediaSwitcher - Output chương trình",
                                              "MediaSwitcher Program Output"));

    m_programOutput->setGeometry(outputScreen->geometry());
    m_programOutput->winId();
    if (m_programOutput->windowHandle()) m_programOutput->windowHandle()->setScreen(outputScreen);
    m_programOutput->showFullScreen();
    m_programOutput->raise();
    updateFullscreenUi();
    LOG_INFO("OBS program output: fullscreen PGM output opened on screen '{}'.", outputScreen->name().toStdString());
}

void ObsDualMediaTestWindow::updateFullscreenUi() {
    const bool outOpen = m_programOutput && m_programOutput->isVisible();

    if (m_fullscreenButton) {
        const QSignalBlocker blocker(m_fullscreenButton);
        m_fullscreenButton->setChecked(outOpen);
        if (outOpen) {
            m_fullscreenButton->setStyleSheet(QStringLiteral(
                "QPushButton {"
                "  background: qlineargradient(x1:0, y1:0, x2:0, y2:1, stop:0 #00b4d8, stop:1 #0077b6);"
                "  border: 1.5px solid #00f0ff;"
                "  border-radius: 3px;"
                "  color: #ffffff;"
                "  font-weight: bold;"
                "  font-size: 11px;"
                "}"
                "QPushButton:hover {"
                "  background: qlineargradient(x1:0, y1:0, x2:0, y2:1, stop:0 #00c6eb, stop:1 #008cc9);"
                "  border-color: #ffffff;"
                "}"));
            m_fullscreenButton->setToolTip(localized(
                "Màn hình ngoài đang BẬT (F11) - Nhấn để TẮT",
                "Fullscreen output is ON (F11) - Click to TURN OFF"));
        } else {
            m_fullscreenButton->setStyleSheet(QStringLiteral(
                "QPushButton {"
                "  background: #35424e;"
                "  border: 1px solid #4a5c6c;"
                "  border-radius: 3px;"
                "  color: #d0dde6;"
                "  font-weight: bold;"
                "  font-size: 11px;"
                "}"
                "QPushButton:hover {"
                "  background: #415262;"
                "  border-color: #637b8f;"
                "  color: #ffffff;"
                "}"));
            m_fullscreenButton->setToolTip(localized(
                "Mở output PGM toàn màn hình trên màn hình thứ hai (F11)",
                "Open the PGM output fullscreen on the second display (F11)"));
        }
    }

    if (m_deckFullscreenButton) {
        const QSignalBlocker blocker(m_deckFullscreenButton);
        m_deckFullscreenButton->setChecked(outOpen);
        if (outOpen) {
            m_deckFullscreenButton->setStyleSheet(QStringLiteral(
                "QPushButton {"
                "  background: #007f9c;"
                "  border: 1.5px solid #00f0ff;"
                "  border-radius: 2px;"
                "  color: #ffffff;"
                "  font-size: 10px;"
                "  font-weight: bold;"
                "  padding: 0 6px;"
                "}"
                "QPushButton:hover {"
                "  background: #009ec4;"
                "  border-color: #ffffff;"
                "}"));
            m_deckFullscreenButton->setToolTip(localized(
                "🖥 Màn hình ngoài đang BẬT (F11) - Nhấn để TẮT",
                "🖥 Fullscreen output is ON (F11) - Click to TURN OFF"));
        } else {
            m_deckFullscreenButton->setStyleSheet(QStringLiteral(
                "QPushButton {"
                "  background: #232c35;"
                "  border: 1px solid #3c4b58;"
                "  border-radius: 2px;"
                "  color: #d0dde6;"
                "  font-size: 10px;"
                "  font-weight: bold;"
                "  padding: 0 6px;"
                "}"
                "QPushButton:hover {"
                "  background: #2e3a45;"
                "  border-color: #506475;"
                "  color: #ffffff;"
                "}"));
            m_deckFullscreenButton->setToolTip(localized(
                "🖥 Mở màn hình ngoài toàn màn hình (F11)",
                "🖥 Open Fullscreen External Output (F11)"));
        }
    }
}

void ObsDualMediaTestWindow::closePanels() {
    if (m_programOutput) {
        m_programOutput->hide();
        updateFullscreenUi();
    }
    if (m_program.backend) m_program.backend->resetRenderSource();
    releaseFadeTransition();
    for (Panel* panel : {&m_preview, &m_program}) {
        destroyDisplay(*panel);
        if (panel->backend) panel->backend->close();
        if (panel->fadeOutgoing) panel->fadeOutgoing->close();
    }
    {
        std::lock_guard<std::mutex> lock(m_tripleRenderMutex);
        for (auto& zone : m_tripleZones) {
            if (zone.activeBackend) zone.activeBackend->close();
            if (zone.pendingBackend) zone.pendingBackend->close();
            zone.activeBackend.reset();
            zone.pendingBackend.reset();
            zone.pendingSwapPreview = false;
        }
        if (m_testPatternTexture) {
            obs_enter_graphics();
            gs_texture_destroy(m_testPatternTexture);
            obs_leave_graphics();
            m_testPatternTexture = nullptr;
        }
    }
    clearPausedRuntimes();
}

QWidget* ObsDualMediaTestWindow::createTripleDeck(QWidget* parent) {
    auto* deck = new QWidget(parent);
    deck->setObjectName(QStringLiteral("tripleDeck"));
    deck->setStyleSheet(QStringLiteral(
        "#tripleDeck { background: #141a20; border: 1px solid #2a3744; border-radius: 4px; }"
        "QPushButton { min-height: 20px; padding: 0; font-size: 10px; }"
        "QComboBox { min-height: 20px; font-size: 10px; }"));
    auto* deckLayout = new QVBoxLayout(deck);
    deckLayout->setContentsMargins(6, 4, 6, 4);
    deckLayout->setSpacing(4);

    // Top Bar (Standardized height: 24px)
    auto* topBar = new QHBoxLayout();
    topBar->setContentsMargins(0, 0, 0, 0);
    topBar->setSpacing(4);

    auto* deckTitle = new QLabel(localized("🎛️ 3 VÙNG", "🎛️ 3-ZONE"), deck);
    m_deckTitleLabel = deckTitle;
    bindLocalizedProperty(m_deckTitleLabel, "text", "🎛️ 3 VÙNG", "🎛️ 3-ZONE");
    deckTitle->setFixedHeight(24);
    deckTitle->setStyleSheet(QStringLiteral("color: #7ee3f2; font-weight: bold; font-size: 11px; border: 0; padding-right: 2px;"));
    topBar->addWidget(deckTitle);

    m_deckActiveZoneBadge = new QLabel(deck);
    m_deckActiveZoneBadge->hide();

    // Dedicated 3-Zone Focus Selector Bar (Safe 1-click Zone selection without touching action buttons)
    for (int z = 0; z < 3; ++z) {
        auto* zBtn = new QPushButton(deck);
        zBtn->setCheckable(true);
        zBtn->setChecked(z == m_activeZoneIndex);
        zBtn->setFixedHeight(24);
        zBtn->setCursor(Qt::PointingHandCursor);
        connect(zBtn, &QPushButton::clicked, this, [this, z] { selectActiveZone(z); });
        m_deckZoneButtons[static_cast<size_t>(z)] = zBtn;
        topBar->addWidget(zBtn);
    }

    topBar->addStretch();

    // ⚙ Configure Button (Icon only)
    m_tripleConfigButton = new QPushButton(QStringLiteral("⚙"), deck);
    m_tripleConfigButton->setFixedSize(26, 24);
    m_tripleConfigButton->setCursor(Qt::PointingHandCursor);
    bindLocalizedProperty(m_tripleConfigButton, "toolTip", "⚙ Cấu hình Canvas & 3 Vùng LED...", "⚙ Configure 3-Zone LED Canvas & Regions...");
    m_tripleConfigButton->setStyleSheet(QStringLiteral(
        "QPushButton { background: #232c35; border: 1px solid #3c4b58; border-radius: 2px; color: #d0dde6; font-size: 11px; font-weight: bold; padding: 0; }"
        "QPushButton:hover { background: #2e3a45; border-color: #506475; }"));
    connect(m_tripleConfigButton, &QPushButton::clicked, this, &ObsDualMediaTestWindow::showTripleLayoutSettingsDialog);
    topBar->addWidget(m_tripleConfigButton);

    // 🏁 Test Pattern Button (Icon only)
    m_testPatternButton = new QPushButton(QStringLiteral("🏁"), deck);
    m_testPatternButton->setFixedSize(26, 24);
    m_testPatternButton->setCheckable(true);
    m_testPatternButton->setCursor(Qt::PointingHandCursor);
    bindLocalizedProperty(m_testPatternButton, "toolTip", "🏁 Bật/Tắt Test Pattern LED", "🏁 Toggle LED Test Pattern");
    m_testPatternButton->setStyleSheet(QStringLiteral(
        "QPushButton { background: #232c35; border: 1px solid #3c4b58; border-radius: 2px; color: #d0dde6; font-size: 11px; font-weight: bold; padding: 0; }"
        "QPushButton:hover { background: #2e3a45; border-color: #506475; }"
        "QPushButton:checked { background: #165b45; border: 1px solid #4be0ab; font-weight: bold; color: #fff; }"));
    connect(m_testPatternButton, &QPushButton::clicked, this, &ObsDualMediaTestWindow::toggleTestPattern);
    topBar->addWidget(m_testPatternButton);

    // ⬛ BLK ALL Button
    m_blackoutAllButton = new QPushButton(localized("⬛ TẤT CẢ", "⬛ ALL"), deck);
    m_blackoutAllButton->setFixedHeight(24);
    m_blackoutAllButton->setCheckable(true);
    m_blackoutAllButton->setCursor(Qt::PointingHandCursor);
    bindLocalizedProperty(m_blackoutAllButton, "text", "⬛ TẤT CẢ", "⬛ ALL");
    bindLocalizedProperty(m_blackoutAllButton, "toolTip", "⬛ Blackout (Tối đen) toàn bộ 3 Vùng", "⬛ Blackout All 3 Zones");
    m_blackoutAllButton->setStyleSheet(QStringLiteral(
        "QPushButton { background: #3b1b22; border: 1px solid #6b2d39; border-radius: 2px; font-size: 9.5px; font-weight: bold; color: #f5b3be; padding: 0 6px; }"
        "QPushButton:hover { background: #4d232c; border-color: #8c3b4b; color: #fff; }"
        "QPushButton:checked { background: #b81c2f; border: 1px solid #ff7a8d; color: #ffffff; }"));
    connect(m_blackoutAllButton, &QPushButton::toggled, this, &ObsDualMediaTestWindow::toggleBlackoutAll);
    topBar->addWidget(m_blackoutAllButton);

    // 🖥 Fullscreen Output Button (Available in both normal and compact/mini modes)
    m_deckFullscreenButton = new QPushButton(QStringLiteral("🖥 FULL"), deck);
    m_deckFullscreenButton->setFixedHeight(24);
    m_deckFullscreenButton->setCheckable(true);
    m_deckFullscreenButton->setCursor(Qt::PointingHandCursor);
    bindLocalizedProperty(m_deckFullscreenButton, "text", "🖥 FULL", "🖥 FULL");
    bindLocalizedProperty(m_deckFullscreenButton, "toolTip", "🖥 Bật/Tắt Output toàn màn hình (F11)", "🖥 Toggle Fullscreen Output (F11)");
    connect(m_deckFullscreenButton, &QPushButton::clicked, this, &ObsDualMediaTestWindow::toggleProgramOutputFullscreen);
    topBar->addWidget(m_deckFullscreenButton);

    // 📌 PIN Button (Always on Top)
    m_deckPinButton = new QPushButton(QStringLiteral("📌"), deck);
    m_deckPinButton->setFixedSize(26, 24);
    m_deckPinButton->setCheckable(true);
    m_deckPinButton->setCursor(Qt::PointingHandCursor);
    bindLocalizedProperty(m_deckPinButton, "toolTip", "📌 Ghim cửa sổ trên cùng (Always on Top - Ctrl+T / F9)", "📌 Always on Top (Ctrl+T / F9)");
    m_deckPinButton->setStyleSheet(QStringLiteral(
        "QPushButton { background: #232c35; border: 1px solid #3c4b58; border-radius: 2px; color: #d0dde6; font-size: 11px; font-weight: bold; padding: 0; }"
        "QPushButton:hover { background: #2e3a45; border-color: #506475; }"
        "QPushButton:checked { background: #e6a100; border: 1px solid #ffd166; color: #161b20; }"));
    connect(m_deckPinButton, &QPushButton::toggled, this, &ObsDualMediaTestWindow::toggleAlwaysOnTop);
    topBar->addWidget(m_deckPinButton);

    // 🗗 MINI Button (Compact Mode)
    m_deckMiniButton = new QPushButton(QStringLiteral("🗗"), deck);
    m_deckMiniButton->setFixedSize(26, 24);
    m_deckMiniButton->setCheckable(true);
    m_deckMiniButton->setCursor(Qt::PointingHandCursor);
    bindLocalizedProperty(m_deckMiniButton, "toolTip", "🗗 Chế độ Thu nhỏ: Ẩn PVW & Transition, tối ưu đa nhiệm (Ctrl+M / F10)", "🗗 Compact Mode: hide PVW (Ctrl+M / F10)");
    m_deckMiniButton->setStyleSheet(QStringLiteral(
        "QPushButton { background: #232c35; border: 1px solid #3c4b58; border-radius: 2px; color: #d0dde6; font-size: 11px; font-weight: bold; padding: 0; }"
        "QPushButton:hover { background: #2e3a45; border-color: #506475; }"
        "QPushButton:checked { background: #00c8e6; border: 1px solid #7ee3f2; color: #0f171d; }"));
    connect(m_deckMiniButton, &QPushButton::toggled, this, &ObsDualMediaTestWindow::toggleCompactMode);
    topBar->addWidget(m_deckMiniButton);

    deckLayout->addLayout(topBar);

    auto* cardsRow = new QBoxLayout(QBoxLayout::LeftToRight);
    m_tripleCardsLayout = cardsRow;
    cardsRow->setContentsMargins(0, 0, 0, 0);
    cardsRow->setSpacing(6);

    const char* tagTitles[3] = {"Z1·TRÁI", "Z2·CHÍNH", "Z3·PHẢI"};

    for (int z = 0; z < 3; ++z) {
        auto& zone = m_tripleZones[static_cast<size_t>(z)];
        auto* card = new QWidget(deck);
        zone.cardWidget = card;
        card->setObjectName(QStringLiteral("zoneCard"));
        card->setFixedHeight(72);
        const QString focusTip = localized(
            QStringLiteral("Vùng %1 - Bấm vào ô tên nguồn hoặc nhấn phím số [%1] để chọn làm đích TAKE").arg(z + 1),
            QStringLiteral("Zone %1 - Click source slot or press key [%1] to select as TAKE target").arg(z + 1));
        card->setToolTip(focusTip);
        card->installEventFilter(this);

        auto* cardLayout = new QVBoxLayout(card);
        cardLayout->setContentsMargins(6, 3, 5, 3);
        cardLayout->setSpacing(3);

        // Row 1: Unified Zone Focus & Source Slot (Left) + Separated Status & Broadcast Actions (Right)
        auto* row1 = new QHBoxLayout();
        row1->setContentsMargins(0, 0, 0, 0);
        row1->setSpacing(4);

        // Clickable Unified Zone Focus & Source Slot
        auto* sourceSlot = new QWidget(card);
        zone.sourceSlotWidget = sourceSlot;
        sourceSlot->setObjectName(QStringLiteral("sourceSlot"));
        sourceSlot->setFixedHeight(24);
        sourceSlot->setMinimumWidth(90);
        sourceSlot->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        sourceSlot->setCursor(Qt::PointingHandCursor);
        sourceSlot->setToolTip(focusTip);
        sourceSlot->installEventFilter(this);

        auto* slotLayout = new QHBoxLayout(sourceSlot);
        slotLayout->setContentsMargins(3, 2, 4, 2);
        slotLayout->setSpacing(4);

        // Dedicated Fixed-Width Zone Focus Pill Badge (Never shrinks or overlaps with filename)
        zone.zoneTagBadge = new QLabel(QString::fromUtf8(tagTitles[z]), sourceSlot);
        zone.zoneTagBadge->setAlignment(Qt::AlignCenter);
        zone.zoneTagBadge->setFixedSize(76, 18);
        zone.zoneTagBadge->setCursor(Qt::PointingHandCursor);
        zone.zoneTagBadge->installEventFilter(this);
        slotLayout->addWidget(zone.zoneTagBadge);

        // Media Type Icon
        zone.sourceTypeIcon = new QLabel(QStringLiteral("⏹"), sourceSlot);
        zone.sourceTypeIcon->setFixedWidth(15);
        zone.sourceTypeIcon->setAlignment(Qt::AlignCenter);
        zone.sourceTypeIcon->setStyleSheet(QStringLiteral("color: #a2b4c2; font-size: 11px; border: 0;"));
        zone.sourceTypeIcon->installEventFilter(this);
        slotLayout->addWidget(zone.sourceTypeIcon);

        // Source Name Info Label (QSizePolicy::Ignored + elidedText prevents overflowing into neighbor widgets)
        zone.infoLabel = new QLabel(sourceSlot);
        zone.infoLabel->setStyleSheet(QStringLiteral("color: #ffffff; font-size: 10.5px; font-weight: bold; border: 0;"));
        zone.infoLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        zone.infoLabel->setMinimumWidth(30);
        zone.infoLabel->setToolTip(focusTip);
        zone.infoLabel->installEventFilter(this);
        slotLayout->addWidget(zone.infoLabel, 1);

        // Resolution Badge
        zone.resolutionBadge = new QLabel(sourceSlot);
        zone.resolutionBadge->setFixedHeight(18);
        zone.resolutionBadge->setStyleSheet(QStringLiteral(
            "background: #0b1014; color: #5bd8ea; border: 1px solid #1f2c38; border-radius: 2px; padding: 0 3px; font-family: Consolas, monospace; font-size: 9px;"));
        zone.resolutionBadge->installEventFilter(this);
        slotLayout->addWidget(zone.resolutionBadge);

        row1->addWidget(sourceSlot, 1);
        row1->addSpacing(3);

        // Status badge
        zone.statusBadge = new QLabel(QStringLiteral("○ CUE"), card);
        zone.statusBadge->setAlignment(Qt::AlignCenter);
        zone.statusBadge->setFixedSize(46, 24);
        zone.statusBadge->setStyleSheet(QStringLiteral(
            "background: #1d252b; color: #83939e; border: 1px solid #374652; font-size: 9.5px; font-weight: bold; border-radius: 2px;"));
        row1->addWidget(zone.statusBadge);

        // Blackout button (Icon only: ⬛)
        zone.blackoutButton = new QPushButton(QStringLiteral("⬛"), card);
        zone.blackoutButton->setCheckable(true);
        zone.blackoutButton->setFixedSize(24, 24);
        zone.blackoutButton->setCursor(Qt::PointingHandCursor);
        zone.blackoutButton->setToolTip(localized(
            QStringLiteral("Tắt hình (Blackout) Vùng %1").arg(z + 1),
            QStringLiteral("Toggle Blackout Zone %1").arg(z + 1)));
        zone.blackoutButton->setStyleSheet(QStringLiteral(
            "QPushButton { font-size: 10px; font-weight: bold; background: #261c1f; border: 1px solid #483138; border-radius: 2px; color: #a67c85; padding: 0; }"
            "QPushButton:hover { background: #35252b; border-color: #63434d; color: #d99fa9; }"
            "QPushButton:checked { background: #b81c2f; border: 1px solid #ff7084; color: #ffffff; }"));
        connect(zone.blackoutButton, &QPushButton::toggled, this, [this, z](bool) { toggleZoneBlackout(z); });
        row1->addWidget(zone.blackoutButton);

        // TAKE button
        zone.takeButton = new QPushButton(QStringLiteral("TAKE"), card);
        zone.takeButton->setFixedSize(44, 24);
        zone.takeButton->setCursor(Qt::PointingHandCursor);
        zone.takeButton->setToolTip(localized(
            QStringLiteral("Chuyển nguồn PVW vào Vùng %1 (Phím C hoặc Click)").arg(z + 1),
            QStringLiteral("Take Preview into Zone %1 (Key C or Click)").arg(z + 1)));
        zone.takeButton->setStyleSheet(QStringLiteral(
            "QPushButton { background: #166442; border: 1px solid #35b378; font-weight: bold; font-size: 10px; border-radius: 2px; color: #ffffff; padding: 0; }"
            "QPushButton:hover { background: #1d7d53; border-color: #48cf8f; }"
            "QPushButton:pressed { background: #114e34; }"));
        connect(zone.takeButton, &QPushButton::clicked, this, [this, z] {
            selectActiveZone(z);
            promotePreviewToZone(z, "CUT");
        });
        row1->addWidget(zone.takeButton);

        cardLayout->addLayout(row1);

        // Row 2: Transport & Full-Width Draggable Timeline
        auto* row2 = new QHBoxLayout();
        row2->setContentsMargins(0, 0, 0, 0);
        row2->setSpacing(3);

        zone.playPauseButton = new QPushButton(card);
        zone.playPauseButton->setFixedSize(22, 22);
        zone.playPauseButton->setCursor(Qt::PointingHandCursor);
        zone.playPauseButton->setIcon(style()->standardIcon(QStyle::SP_MediaPlay));
        zone.playPauseButton->setIconSize(QSize(12, 12));
        zone.playPauseButton->setToolTip(localized("Phát / Tạm dừng (Phím Enter)", "Play / Pause (Enter key)"));
        zone.playPauseButton->setStyleSheet(QStringLiteral(
            "QPushButton { background: #202a33; border: 1px solid #364654; border-radius: 2px; padding: 0; }"
            "QPushButton:hover { background: #2c3945; border-color: #4c6275; }"
            "QPushButton:disabled { background: #161c22; border-color: #27313b; }"));
        connect(zone.playPauseButton, &QPushButton::clicked, this, [this, z] { toggleZonePlayback(z); });
        row2->addWidget(zone.playPauseButton);

        zone.resetButton = new QPushButton(card);
        zone.resetButton->setFixedSize(22, 22);
        zone.resetButton->setCursor(Qt::PointingHandCursor);
        zone.resetButton->setIcon(style()->standardIcon(QStyle::SP_MediaSkipBackward));
        zone.resetButton->setIconSize(QSize(12, 12));
        zone.resetButton->setToolTip(localized("Tua về đầu clip", "Reset to beginning"));
        zone.resetButton->setStyleSheet(QStringLiteral(
            "QPushButton { background: #202a33; border: 1px solid #364654; border-radius: 2px; padding: 0; }"
            "QPushButton:hover { background: #2c3945; border-color: #4c6275; }"
            "QPushButton:disabled { background: #161c22; border-color: #27313b; }"));
        connect(zone.resetButton, &QPushButton::clicked, this, [this, z] { resetZone(z); });
        row2->addWidget(zone.resetButton);

        zone.loopButton = new QPushButton(card);
        zone.loopButton->setFixedSize(22, 22);
        zone.loopButton->setCursor(Qt::PointingHandCursor);
        zone.loopButton->setIcon(style()->standardIcon(QStyle::SP_BrowserReload));
        zone.loopButton->setIconSize(QSize(12, 12));
        zone.loopButton->setToolTip(localized("Bật/Tắt lặp lại clip (Loop)", "Toggle Loop"));
        zone.loopButton->setProperty("loopActive", zone.looping);
        zone.loopButton->setStyleSheet(QStringLiteral(
            "QPushButton { background: #202a33; border: 1px solid #364654; border-radius: 2px; padding: 0; }"
            "QPushButton:hover { background: #2c3945; border-color: #4c6275; }"
            "QPushButton[loopActive=\"true\"] { background: #124d5e; border: 1px solid #36b0d1; }"
            "QPushButton:disabled { background: #161c22; border-color: #27313b; }"));
        connect(zone.loopButton, &QPushButton::clicked, this, [this, z] { toggleZoneLoop(z); });
        row2->addWidget(zone.loopButton);

        const char* sliderSubPage[3] = {
            "stop:0 #008cb0, stop:1 #00d4ff",
            "stop:0 #b87300, stop:1 #ffc300",
            "stop:0 #7a2eb8, stop:1 #d08bff"
        };
        const char* sliderHandleBorder[3] = {"#00e5ff", "#ffc300", "#d08bff"};

        zone.seekSlider = new QSlider(Qt::Horizontal, card);
        zone.seekSlider->setRange(0, 1000);
        zone.seekSlider->setFixedHeight(22);
        zone.seekSlider->setMinimumWidth(65);
        zone.seekSlider->setCursor(Qt::PointingHandCursor);
        zone.seekSlider->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        zone.seekSlider->installEventFilter(this);
        zone.seekSlider->setStyleSheet(QStringLiteral(
            "QSlider::groove:horizontal { height: 6px; background: #0c1218; border: 1px solid #283644; border-radius: 3px; }"
            "QSlider::sub-page:horizontal { background: qlineargradient(x1:0, y1:0, x2:1, y2:0, %1); border-radius: 3px; }"
            "QSlider::sub-page:horizontal:disabled { background: transparent; }"
            "QSlider::handle:horizontal { width: 10px; height: 16px; margin: -6px 0; background: #ffffff; border: 1.5px solid %2; border-radius: 3px; }"
            "QSlider::handle:horizontal:hover { background: %2; border-color: #ffffff; }"
            "QSlider::handle:horizontal:disabled { background: #222c34; border-color: #33404c; }")
            .arg(QLatin1String(sliderSubPage[z]), QLatin1String(sliderHandleBorder[z])));
        connect(zone.seekSlider, &QSlider::sliderPressed, this, [this, z] {
            m_tripleZones[static_cast<size_t>(z)].sliderDragging = true;
        });
        connect(zone.seekSlider, &QSlider::sliderMoved, this, [this, z](int value) {
            auto& zn = m_tripleZones[static_cast<size_t>(z)];
            if (zn.activeBackend && zn.activeBackend->isOpen() && zn.activeBackend->supportsTransport()) {
                const int64_t dur = zn.activeBackend->durationMs();
                if (dur > 0 && zn.timeLabel) {
                    zn.timeLabel->setText(formatTimeline(dur * value / 1000, dur));
                }
            }
        });
        connect(zone.seekSlider, &QSlider::sliderReleased, this, [this, z] {
            auto& zn = m_tripleZones[static_cast<size_t>(z)];
            zn.sliderDragging = false;
            if (zn.activeBackend && zn.activeBackend->isOpen() && zn.activeBackend->supportsTransport()) {
                const int64_t dur = zn.activeBackend->durationMs();
                if (dur > 0) zn.activeBackend->seekMs(dur * zn.seekSlider->value() / 1000);
            }
        });
        row2->addWidget(zone.seekSlider, 1);

        zone.timeLabel = new QLabel(QStringLiteral("00:00 / 00:00"), card);
        zone.timeLabel->setFixedHeight(22);
        zone.timeLabel->setFixedWidth(68);
        zone.timeLabel->setAlignment(Qt::AlignCenter);
        zone.timeLabel->setCursor(Qt::PointingHandCursor);
        zone.timeLabel->setToolTip(focusTip);
        zone.timeLabel->installEventFilter(this);
        zone.timeLabel->setStyleSheet(QStringLiteral(
            "color: #7ee3f2; font-family: Consolas, monospace; font-size: 9.5px; font-weight: bold; border: 0; padding: 0 2px;"));
        row2->addWidget(zone.timeLabel);

        zone.fitCombo = new QComboBox(card);
        zone.fitCombo->setFixedSize(50, 22);
        zone.fitCombo->addItem(localized("Vừa", "Fit"), static_cast<int>(ObsRenderMode::AspectFit));
        zone.fitCombo->addItem(localized("Đầy", "Fill"), static_cast<int>(ObsRenderMode::AspectFill));
        zone.fitCombo->addItem(localized("Giãn", "Str"), static_cast<int>(ObsRenderMode::FitToScreen));
        zone.fitCombo->setToolTip(localized(
            "Chế độ hiển thị: Vừa (Fit) / Lấp đầy (Fill) / Kéo giãn (Stretch)",
            "Aspect Mode: Fit / Fill / Stretch"));
        zone.fitCombo->setStyleSheet(QStringLiteral(
            "QComboBox { background: #1c252d; color: #dce7ee; border: 1px solid #364654; border-radius: 2px; padding: 0 2px; font-size: 9.5px; font-weight: 500; min-height: 20px; }"
            "QComboBox:hover { background: #24303b; border-color: #4b6072; }"
            "QComboBox::drop-down { border: 0; width: 12px; }"
            "QComboBox QAbstractItemView { background: #1c252d; color: #dce7ee; selection-background-color: #0e4554; }"));
        connect(zone.fitCombo, &QComboBox::currentIndexChanged, this, [this, z](int idx) { setZoneFitMode(z, idx); });
        row2->addWidget(zone.fitCombo);

        zone.muteButton = new QPushButton(card);
        zone.muteButton->setFixedSize(22, 22);
        zone.muteButton->setCursor(Qt::PointingHandCursor);
        zone.muteButton->setIcon(style()->standardIcon(zone.audioMuted ? QStyle::SP_MediaVolumeMuted : QStyle::SP_MediaVolume));
        zone.muteButton->setIconSize(QSize(12, 12));
        zone.muteButton->setToolTip(localized("Bật/Tắt âm thanh Vùng này", "Toggle Zone audio mute"));
        zone.muteButton->setStyleSheet(QStringLiteral(
            "QPushButton { background: #20272e; border: 1px solid #36444f; border-radius: 2px; padding: 0; }"
            "QPushButton:hover { background: #2a343d; border-color: #4b5d6b; }"));
        connect(zone.muteButton, &QPushButton::clicked, this, [this, z] { toggleZoneAudioMaster(z); });
        row2->addWidget(zone.muteButton);

        cardLayout->addLayout(row2);
        cardsRow->addWidget(card, 1);
    }
    deckLayout->addLayout(cardsRow);
    deck->setFixedHeight(114);
    return deck;
}

void ObsDualMediaTestWindow::renderProgramCanvas(uint32_t width, uint32_t height, bool mapCanvasToSurface) {
    if (width == 0 || height == 0) return;
    const vec4 black{};
    gs_clear(GS_CLEAR_COLOR, &black, 0.0f, 0);
    if (m_blackoutAll.load()) return;

    std::lock_guard<std::mutex> lock(m_tripleRenderMutex);
    const int canvasW = std::max(1, m_canvasWidth);
    const int canvasH = std::max(1, m_canvasHeight);

    float scale = 1.0f;
    int baseOffsetX = 0;
    int baseOffsetY = 0;
    if (mapCanvasToSurface) {
        scale = std::min(static_cast<float>(width) / static_cast<float>(canvasW),
                         static_cast<float>(height) / static_cast<float>(canvasH));
        baseOffsetX = static_cast<int>((static_cast<float>(width) - static_cast<float>(canvasW) * scale) * 0.5f);
        baseOffsetY = static_cast<int>((static_cast<float>(height) - static_cast<float>(canvasH) * scale) * 0.5f);
    }

    if (m_testPatternActive.load()) {
        if (m_testPatternDirty.exchange(false) || !m_testPatternTexture) {
            rebuildTestPatternImage();
            if (m_testPatternTexture) {
                gs_texture_destroy(m_testPatternTexture);
                m_testPatternTexture = nullptr;
            }
            if (!m_testPatternImage.isNull()) {
                const uint8_t* bits = m_testPatternImage.constBits();
                m_testPatternTexture = gs_texture_create(
                    static_cast<uint32_t>(m_testPatternImage.width()),
                    static_cast<uint32_t>(m_testPatternImage.height()),
                    GS_BGRA, 1, &bits, 0);
            }
        }
        if (m_testPatternTexture) {
            const uint32_t dstW = mapCanvasToSurface
                ? static_cast<uint32_t>(std::max(1.0f, static_cast<float>(canvasW) * scale))
                : static_cast<uint32_t>(canvasW);
            const uint32_t dstH = mapCanvasToSurface
                ? static_cast<uint32_t>(std::max(1.0f, static_cast<float>(canvasH) * scale))
                : static_cast<uint32_t>(canvasH);
            gs_viewport_push();
            gs_projection_push();
            gs_matrix_push();
            gs_set_viewport(baseOffsetX, baseOffsetY, static_cast<int>(dstW), static_cast<int>(dstH));
            gs_ortho(0.0f, static_cast<float>(dstW), 0.0f, static_cast<float>(dstH), -100.0f, 100.0f);
            gs_matrix_identity();
            gs_effect_t* effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
            if (effect) {
                gs_eparam_t* imageParam = gs_effect_get_param_by_name(effect, "image");
                gs_effect_set_texture(imageParam, m_testPatternTexture);
                while (gs_effect_loop(effect, "Draw")) {
                    gs_draw_sprite(m_testPatternTexture, 0, dstW, dstH);
                }
            }
            gs_matrix_pop();
            gs_projection_pop();
            gs_viewport_pop();
            return;
        }
    }

    for (const auto& zone : m_tripleZones) {
        if (zone.blackout || !zone.activeBackend || !zone.activeBackend->isOpen()) continue;
        const int zx = baseOffsetX + static_cast<int>(std::round(static_cast<float>(zone.x) * scale));
        const int zy = baseOffsetY + static_cast<int>(std::round(static_cast<float>(zone.y) * scale));
        const uint32_t zw = static_cast<uint32_t>(std::max(1.0f, std::round(static_cast<float>(zone.width) * scale)));
        const uint32_t zh = static_cast<uint32_t>(std::max(1.0f, std::round(static_cast<float>(zone.height) * scale)));
        zone.activeBackend->renderRect(zx, zy, zw, zh);
    }
}

void ObsDualMediaTestWindow::setLayoutMode(LayoutMode mode) {
    if (m_fadeActive) {
        if (m_layoutSingleAction && m_layoutTripleAction) {
            const QSignalBlocker b1(m_layoutSingleAction);
            const QSignalBlocker b2(m_layoutTripleAction);
            m_layoutSingleAction->setChecked(m_layoutMode == LayoutMode::Single);
            m_layoutTripleAction->setChecked(m_layoutMode == LayoutMode::Triple);
        }
        return;
    }
    if (m_layoutMode == mode) {
        if (m_tripleDeckWidget && (m_tripleDeckWidget->isHidden() != (mode == LayoutMode::Single))) {
            m_tripleDeckWidget->setVisible(mode == LayoutMode::Triple);
        }
        return;
    }
    if (m_playlistMode) stopPlaylist();

    m_layoutMode = mode;
    if (m_layoutSingleAction && m_layoutTripleAction) {
        const QSignalBlocker b1(m_layoutSingleAction);
        const QSignalBlocker b2(m_layoutTripleAction);
        m_layoutSingleAction->setChecked(mode == LayoutMode::Single);
        m_layoutTripleAction->setChecked(mode == LayoutMode::Triple);
    }
    if (m_zoneSelectorContainer) m_zoneSelectorContainer->setVisible(mode == LayoutMode::Triple);
    if (m_tripleDeckWidget) m_tripleDeckWidget->setVisible(mode == LayoutMode::Triple);
    if (m_program.controlsWidget) m_program.controlsWidget->setVisible(mode == LayoutMode::Single);
    if (m_fadeButton) m_fadeButton->setVisible(mode == LayoutMode::Single);
    if (m_fadeDuration) m_fadeDuration->setVisible(mode == LayoutMode::Single);
    if (m_openPlaylistButton) m_openPlaylistButton->setVisible(true);
    if (m_playlistPreviousButton) m_playlistPreviousButton->setVisible(true);
    if (m_playlistNextButton) m_playlistNextButton->setVisible(true);
    if (m_playlistJumpButton) m_playlistJumpButton->setVisible(true);
    refreshPlaylistButtonUi();
    if (m_programViewLabel) m_programViewLabel->setVisible(mode == LayoutMode::Single);
    if (m_programRenderMode) m_programRenderMode->setVisible(mode == LayoutMode::Single);

    if (mode == LayoutMode::Triple) {
        if (m_program.backend && m_program.backend->isOpen()) {
            m_program.backend->setAudioOutputEnabled(false);
            if (m_program.backend->supportsTransport()) m_program.backend->pause();
            else if (m_program.backend->isLiveInput()) m_program.backend->close();
        }
        clearPausedRuntimes();

        uint64_t fallbackBlankId = 0;
        if (m_sourceCatalog) {
            for (const auto& src : m_sourceCatalog->sources()) {
                if (src.systemSource && src.type == ObsCatalogSourceType::ColorBlank) {
                    fallbackBlankId = src.id;
                    break;
                }
            }
        }

        for (size_t z = 0; z < 3; ++z) {
            auto& zone = m_tripleZones[z];
            if (!zone.activeBackend) zone.activeBackend = std::make_unique<ObsPlaybackBackend>(m_context);
            zone.activeBackend->setRenderMode(zone.renderMode);
            zone.activeBackend->setVolume((m_program.audioMuted || zone.audioMuted) ? 0.0f : m_program.volume);
            zone.activeBackend->setAudioOutputEnabled(!zone.audioMuted);

            const uint64_t targetId = (zone.sourceId != 0 && m_sourceCatalog && m_sourceCatalog->find(zone.sourceId))
                ? zone.sourceId : fallbackBlankId;
            const auto targetSrc = targetId != 0 && m_sourceCatalog ? m_sourceCatalog->find(targetId) : std::nullopt;
            if (z == 1 && (!targetSrc || isVideoOrYouTubeVod(*targetSrc) ||
                           targetSrc->type == ObsCatalogSourceType::ColorBlank)) {
                zone.looping = true;
            }
            zone.activeBackend->setLooping(zone.looping);

            if (targetId != 0 && !zone.activeBackend->isOpen()) {
                if (targetSrc) {
                    if (zone.activeBackend->open(*targetSrc, false)) {
                        zone.sourceId = targetId;
                        if (const auto snap = m_lastProgramSnapshots.find(targetId);
                            snap != m_lastProgramSnapshots.end() && snap->second.positionMs > 0 &&
                            zone.activeBackend->supportsTransport()) {
                            zone.activeBackend->seekMs(snap->second.positionMs);
                        }
                        if (zone.activeBackend->supportsTransport()) zone.activeBackend->play();
                    }
                }
            }
        }
        initializeDisplay(m_program);
        selectActiveZone(m_activeZoneIndex);
        updateTripleZonesUi();
        LOG_INFO("OBS layout: switched to 3-Zone mode (canvas={}x{}).", m_canvasWidth, m_canvasHeight);
    } else {
        m_testPatternActive.store(false);
        if (m_testPatternButton) {
            const QSignalBlocker blocker(m_testPatternButton);
            m_testPatternButton->setChecked(false);
        }
        if (m_testPatternMenuAction) {
            const QSignalBlocker blocker(m_testPatternMenuAction);
            m_testPatternMenuAction->setChecked(false);
        }
        {
            std::lock_guard<std::mutex> lock(m_tripleRenderMutex);
            for (auto& zone : m_tripleZones) {
                if (zone.activeBackend && zone.activeBackend->isOpen() && zone.sourceId != 0) {
                    PlaybackSnapshot snap;
                    snap.sourceId = zone.sourceId;
                    snap.positionMs = zone.activeBackend->positionMs();
                    snap.durationMs = zone.activeBackend->durationMs();
                    snap.looping = zone.activeBackend->isLooping();
                    snap.valid = true;
                    rememberProgramSnapshot(snap);
                }
                if (zone.activeBackend) zone.activeBackend->close();
                if (zone.pendingBackend) zone.pendingBackend->close();
                zone.activeBackend.reset();
                zone.pendingBackend.reset();
                zone.pendingSourceId = 0;
            }
        }
        if (m_program.backend) {
            const auto programSrc = m_sourceCatalog ? m_sourceCatalog->find(m_programSourceId) : std::nullopt;
            if (programSrc && isVideoOrYouTubeVod(*programSrc)) {
                m_program.backend->setLooping(true);
            }
            if (!m_program.backend->isOpen() && m_programSourceId != 0) {
                openCatalogSource(*m_program.backend, m_programSourceId, false);
            }
            m_program.backend->setAudioOutputEnabled(true);
            m_program.backend->setVolume(m_program.audioMuted ? 0.0f : m_program.volume);
            if (m_program.backend->supportsTransport()) m_program.backend->play();
            initializeDisplay(m_program);
        }
        if (m_program.sourceLabel) {
            const auto src = m_sourceCatalog ? m_sourceCatalog->find(m_programSourceId) : std::nullopt;
            const QString name = src ? catalogSourceName(*src, m_language == UiLanguage::Vietnamese)
                                     : localized("CHƯƠNG TRÌNH (PGM) - ÂM THANH TRỰC TIẾP", "PROGRAM (PGM) - LIVE AUDIO");
            m_program.sourceLabel->setText(QStringLiteral("PGM — %1").arg(name));
        }
        LOG_INFO("OBS layout: switched to Single-Zone mode.");
    }
    refreshCatalogUi();
    updateMonitorLayout();
    resizeDisplay(m_preview);
    resizeDisplay(m_program);
}

void ObsDualMediaTestWindow::selectActiveZone(int zoneIndex) {
    m_activeZoneIndex = std::clamp(zoneIndex, 0, 2);
    for (int z = 0; z < 3; ++z) {
        const bool isActive = (z == m_activeZoneIndex);
        if (m_railZoneButtons[static_cast<size_t>(z)]) {
            const QSignalBlocker blocker(m_railZoneButtons[static_cast<size_t>(z)]);
            m_railZoneButtons[static_cast<size_t>(z)]->setChecked(isActive);
        }
        if (m_deckZoneButtons[static_cast<size_t>(z)]) {
            const QSignalBlocker blocker(m_deckZoneButtons[static_cast<size_t>(z)]);
            m_deckZoneButtons[static_cast<size_t>(z)]->setChecked(isActive);
        }
    }
    updateTripleZonesUi();
}

bool ObsDualMediaTestWindow::promotePreviewToZone(int zoneIndex, const char* operation) {
    if (zoneIndex < 0 || zoneIndex >= 3) return false;
    if (zoneIndex == 1 && m_playlistMode) stopPlaylist();
    const PlaybackSnapshot incoming = capturePreviewSnapshot();
    if (!incoming.valid || !m_sourceCatalog) return false;
    const auto source = m_sourceCatalog->find(incoming.sourceId);
    if (!source) return false;

    auto& zone = m_tripleZones[static_cast<size_t>(zoneIndex)];
    const bool incomingTransportStarted = m_previewTransportStarted;
    const bool shouldSwap = std::string_view(operation) == "CUT";
    const bool targetLooping = (zoneIndex == 1 && isVideoOrYouTubeVod(*source))
        ? true : (isLiveStreamSource(*source) ? false : incoming.looping);

    // Fast path: PVW already owns a warmed-up decoder for this exact source.
    if (m_preview.backend && m_preview.backend->isOpen() && m_previewSourceId == incoming.sourceId) {
        if (!incomingTransportStarted && m_preview.backend->supportsTransport()) {
            m_preview.backend->pause();
            if (!m_previewRuntimeMatchesStagedFrame) m_preview.backend->seekMs(incoming.positionMs);
        }
        obs_source_t* src = m_preview.backend->nativeSource();
        const uint32_t sw = src ? std::max(obs_source_get_width(src), obs_source_get_base_width(src)) : 0;
        const uint32_t sh = src ? std::max(obs_source_get_height(src), obs_source_get_base_height(src)) : 0;
        const bool frameReady = sw > 0 && sh > 0;
        if (frameReady || source->type == ObsCatalogSourceType::AudioFile ||
            source->type == ObsCatalogSourceType::ColorBlank ||
            isLiveStreamSource(*source)) {
            destroyDisplay(m_preview);
            auto incomingRuntime = std::move(m_preview.backend);
            m_preview.backend = std::make_unique<ObsPlaybackBackend>(m_context);
            m_preview.backend->setAudioOutputEnabled(false);
            m_preview.backend->setVolume(m_preview.audioMuted ? 0.0f : m_preview.volume);
            m_previewTransportStarted = false;
            m_previewRuntimeMatchesStagedFrame = false;

            incomingRuntime->setRenderMode(zone.renderMode);
            incomingRuntime->setLooping(targetLooping);
            incomingRuntime->setVolume((m_program.audioMuted || zone.audioMuted) ? 0.0f : m_program.volume);
            incomingRuntime->setAudioOutputEnabled(!zone.audioMuted);
            if (incomingRuntime->supportsTransport()) incomingRuntime->play();

            std::unique_ptr<ObsPlaybackBackend> outgoingRuntime;
            uint64_t outgoingSourceId = 0;
            bool outgoingLooping = zone.looping;
            {
                std::lock_guard<std::mutex> lock(m_tripleRenderMutex);
                if (zone.pendingBackend) zone.pendingBackend->close();
                zone.pendingBackend.reset();
                zone.pendingSourceId = 0;
                zone.pendingSwapPreview = false;
                outgoingRuntime = std::move(zone.activeBackend);
                outgoingSourceId = zone.sourceId;
                outgoingLooping = zone.looping;
                zone.activeBackend = std::move(incomingRuntime);
                zone.sourceId = incoming.sourceId;
                zone.looping = targetLooping;
            }

            PlaybackSnapshot outSnap;
            if (outgoingRuntime && outgoingRuntime->isOpen()) {
                if (outgoingRuntime->supportsTransport()) outgoingRuntime->pause();
                outSnap.sourceId = outgoingSourceId;
                outSnap.positionMs = outgoingRuntime->positionMs();
                outSnap.durationMs = outgoingRuntime->durationMs();
                outSnap.looping = outgoingRuntime->isLooping();
                outSnap.valid = isCatalogSourceAvailable(outgoingSourceId);
                rememberProgramSnapshot(outSnap);
                const QImage still = captureBackendStill(*outgoingRuntime);
                if (!still.isNull()) showSourceThumbnail(outgoingSourceId, still, outSnap, true);
                outgoingRuntime->setAudioOutputEnabled(false);
            } else if (outgoingSourceId != 0 && isCatalogSourceAvailable(outgoingSourceId)) {
                outSnap.sourceId = outgoingSourceId;
                outSnap.positionMs = 0;
                outSnap.durationMs = 0;
                outSnap.looping = outgoingLooping;
                outSnap.valid = true;
                if (const auto it = m_lastProgramSnapshots.find(outgoingSourceId); it != m_lastProgramSnapshots.end()) {
                    outSnap = it->second;
                }
            }

            if (shouldSwap) {
                if (outgoingRuntime && outgoingRuntime->isOpen()) {
                    if (outgoingRuntime->supportsTransport()) {
                        cachePausedRuntime(outgoingSourceId, std::move(outgoingRuntime));
                    } else {
                        outgoingRuntime->close();
                    }
                }
                if (!outSnap.valid && m_sourceCatalog) {
                    for (const auto& candidate : m_sourceCatalog->sources()) {
                        if (candidate.systemSource && candidate.type == ObsCatalogSourceType::ColorBlank) {
                            outSnap.sourceId = candidate.id;
                            outSnap.valid = true;
                            break;
                        }
                    }
                }
                if (outSnap.valid) {
                    stagePreviewSnapshot(outSnap);
                    LOG_INFO("OBS 3-zone: CUT swapped Zone #{} (was source #{}) with PVW (now source #{}, {} ms).",
                             zoneIndex + 1, incoming.sourceId, outSnap.sourceId, outSnap.positionMs);
                } else {
                    clearPreviewSource();
                }
            } else {
                if (outgoingRuntime && outgoingRuntime->isOpen()) {
                    if (outgoingRuntime->supportsTransport()) {
                        cachePausedRuntime(outgoingSourceId, std::move(outgoingRuntime));
                    } else {
                        outgoingRuntime->close();
                    }
                }
                stagePreviewSnapshot(incoming);
                LOG_INFO("OBS 3-zone: {} seamlessly promoted warmed PVW runtime into Zone #{} (source #{}, {} ms); PVW unchanged.",
                         operation, zoneIndex + 1, incoming.sourceId, incoming.positionMs);
            }

            updateTripleZonesUi();
            refreshCatalogUi();
            return true;
        }
    }

    // Double-buffered background warmup: keep current activeBackend rendering on LED without any black gap.
    auto pending = std::make_unique<ObsPlaybackBackend>(m_context);
    pending->setRenderMode(zone.renderMode);
    pending->setLooping(targetLooping);
    pending->setVolume((m_program.audioMuted || zone.audioMuted) ? 0.0f : m_program.volume);
    pending->setAudioOutputEnabled(false);
    if (!pending->open(*source, false)) {
        LOG_ERROR("OBS 3-zone: failed to open pending source #{} for Zone #{}.", incoming.sourceId, zoneIndex + 1);
        return false;
    }
    if (pending->supportsTransport() && incoming.positionMs > 0) {
        pending->seekMs(incoming.positionMs);
    }
    if (pending->supportsTransport()) pending->play();

    {
        std::lock_guard<std::mutex> lock(m_tripleRenderMutex);
        if (zone.pendingBackend) zone.pendingBackend->close();
        zone.pendingBackend = std::move(pending);
        zone.pendingSourceId = incoming.sourceId;
        zone.pendingPositionMs = incoming.positionMs;
        zone.pendingLooping = targetLooping;
        zone.pendingSwapPreview = shouldSwap;
    }
    commitPendingZoneSwaps();
    updateTripleZonesUi();
    LOG_INFO("OBS 3-zone: {} queued seamless background preload for Zone #{} (source #{}).",
             operation, zoneIndex + 1, incoming.sourceId);
    return true;
}

void ObsDualMediaTestWindow::commitPendingZoneSwaps() {
    for (int z = 0; z < 3; ++z) {
        auto& zone = m_tripleZones[static_cast<size_t>(z)];
        if (!zone.pendingBackend || !zone.pendingBackend->isOpen()) continue;

        obs_source_t* src = zone.pendingBackend->nativeSource();
        const auto catSource = m_sourceCatalog ? m_sourceCatalog->find(zone.pendingSourceId) : std::nullopt;
        const bool isAudioOrBlank = catSource &&
            (catSource->type == ObsCatalogSourceType::AudioFile || catSource->type == ObsCatalogSourceType::ColorBlank);
        const bool isLiveRtsp = catSource && isLiveStreamSource(*catSource);
        const ObsPlaybackState pendingState = zone.pendingBackend->state();
        const bool failedOrEnded = pendingState == ObsPlaybackState::Error || pendingState == ObsPlaybackState::Ended;
        const uint32_t sw = src ? std::max(obs_source_get_width(src), obs_source_get_base_width(src)) : 0;
        const uint32_t sh = src ? std::max(obs_source_get_height(src), obs_source_get_base_height(src)) : 0;
        const bool videoReady = sw > 0 && sh > 0 && pendingState != ObsPlaybackState::Opening;
        if (!isAudioOrBlank && !isLiveRtsp && !failedOrEnded && !videoReady) continue;

        std::unique_ptr<ObsPlaybackBackend> outgoingRuntime;
        uint64_t outgoingSourceId = 0;
        bool outgoingLooping = zone.looping;
        bool shouldSwap = false;
        {
            std::lock_guard<std::mutex> lock(m_tripleRenderMutex);
            outgoingRuntime = std::move(zone.activeBackend);
            outgoingSourceId = zone.sourceId;
            outgoingLooping = zone.looping;
            zone.activeBackend = std::move(zone.pendingBackend);
            zone.sourceId = zone.pendingSourceId;
            zone.looping = zone.pendingLooping;
            zone.pendingSourceId = 0;
            shouldSwap = zone.pendingSwapPreview;
            zone.pendingSwapPreview = false;
        }
        zone.activeBackend->setAudioOutputEnabled(!zone.audioMuted);
        zone.activeBackend->setVolume((m_program.audioMuted || zone.audioMuted) ? 0.0f : m_program.volume);
        if (zone.activeBackend->supportsTransport()) zone.activeBackend->play();

        PlaybackSnapshot outSnap;
        if (outgoingRuntime && outgoingRuntime->isOpen()) {
            if (outgoingRuntime->supportsTransport()) outgoingRuntime->pause();
            outSnap.sourceId = outgoingSourceId;
            outSnap.positionMs = outgoingRuntime->positionMs();
            outSnap.durationMs = outgoingRuntime->durationMs();
            outSnap.looping = outgoingRuntime->isLooping();
            outSnap.valid = isCatalogSourceAvailable(outgoingSourceId);
            rememberProgramSnapshot(outSnap);
            const QImage still = captureBackendStill(*outgoingRuntime);
            if (!still.isNull()) showSourceThumbnail(outgoingSourceId, still, outSnap, true);
            outgoingRuntime->setAudioOutputEnabled(false);
        } else if (outgoingSourceId != 0 && isCatalogSourceAvailable(outgoingSourceId)) {
            outSnap.sourceId = outgoingSourceId;
            outSnap.positionMs = 0;
            outSnap.durationMs = 0;
            outSnap.looping = outgoingLooping;
            outSnap.valid = true;
            if (const auto it = m_lastProgramSnapshots.find(outgoingSourceId); it != m_lastProgramSnapshots.end()) {
                outSnap = it->second;
            }
        }

        if (shouldSwap) {
            if (outgoingRuntime && outgoingRuntime->isOpen()) {
                if (outgoingRuntime->supportsTransport()) {
                    cachePausedRuntime(outgoingSourceId, std::move(outgoingRuntime));
                } else {
                    outgoingRuntime->close();
                }
            }
            if (!outSnap.valid && m_sourceCatalog) {
                for (const auto& candidate : m_sourceCatalog->sources()) {
                    if (candidate.systemSource && candidate.type == ObsCatalogSourceType::ColorBlank) {
                        outSnap.sourceId = candidate.id;
                        outSnap.valid = true;
                        break;
                    }
                }
            }
            if (outSnap.valid) {
                stagePreviewSnapshot(outSnap);
                LOG_INFO("OBS 3-zone: committed CUT swap on Zone #{} (source #{}) into PVW (position={} ms).",
                         z + 1, outSnap.sourceId, outSnap.positionMs);
            }
        } else {
            if (outgoingRuntime && outgoingRuntime->isOpen()) {
                if (outgoingRuntime->supportsTransport()) {
                    cachePausedRuntime(outgoingSourceId, std::move(outgoingRuntime));
                } else {
                    outgoingRuntime->close();
                }
            }
        }
        refreshCatalogUi();
        LOG_INFO("OBS 3-zone: committed seamless swap on Zone #{} to source #{}.", z + 1, zone.sourceId);
    }
}

void ObsDualMediaTestWindow::updateTripleZonesUi() {
    if (m_layoutMode != LayoutMode::Triple) return;

    const char* zoneShortVi[3] = {"TRÁI", "CHÍNH", "PHẢI"};
    const char* zoneShortEn[3] = {"LEFT", "MAIN", "RIGHT"};
    const QString activeZoneName = localized(zoneShortVi[m_activeZoneIndex], zoneShortEn[m_activeZoneIndex]);
    if (m_program.sourceLabel) {
        m_program.sourceLabel->setText(
            localized("PGM 3 VÙNG (%1×%2) — Đích TAKE: [%3]%4%5",
                      "3-ZONE PGM (%1×%2) — Target: [%3]%4%5")
                .arg(m_canvasWidth).arg(m_canvasHeight)
                .arg(activeZoneName)
                .arg(m_blackoutAll.load() ? QStringLiteral(" [BLACKOUT ALL]") : QString{})
                .arg(m_playlistMode ? QStringLiteral(" [PLAYLIST MAIN]") : QString{}));
    }
    if (m_deckActiveZoneBadge) {
        m_deckActiveZoneBadge->setText(
            localized(QStringLiteral("🎯 ĐÍCH TAKE: [VÙNG %1 · %2]").arg(m_activeZoneIndex + 1).arg(zoneShortVi[m_activeZoneIndex]),
                      QStringLiteral("🎯 TAKE TARGET: [ZONE %1 · %2]").arg(m_activeZoneIndex + 1).arg(zoneShortEn[m_activeZoneIndex])));
    }
    updateFullscreenUi();

    for (int z = 0; z < 3; ++z) {
        auto& zone = m_tripleZones[static_cast<size_t>(z)];
        const auto src = m_sourceCatalog ? m_sourceCatalog->find(zone.sourceId) : std::nullopt;
        const QString srcName = src ? catalogSourceName(*src, m_language == UiLanguage::Vietnamese)
                                    : localized("Chưa có nguồn", "Empty");

        if (zone.resolutionBadge) {
            zone.resolutionBadge->setText(QStringLiteral("%1×%2").arg(zone.width).arg(zone.height));
        }

        if (zone.sourceTypeIcon) {
            if (!src) {
                zone.sourceTypeIcon->setText(QStringLiteral("⏹"));
            } else if (isVideoOrYouTubeVod(*src)) {
                zone.sourceTypeIcon->setText(QStringLiteral("🎬"));
            } else if (src->type == ObsCatalogSourceType::ImageFile) {
                zone.sourceTypeIcon->setText(QStringLiteral("🖼"));
            } else if (isLiveStreamSource(*src)) {
                zone.sourceTypeIcon->setText(QStringLiteral("📡"));
            } else {
                zone.sourceTypeIcon->setText(QStringLiteral("▶"));
            }
        }

        if (z == 1 && m_playlistMode && m_playlist && !m_playlist->empty()) {
            zone.rawDisplayName = QStringLiteral("%1 [PL %2/%3]")
                .arg(srcName)
                .arg(m_playlist->currentIndex() + 1)
                .arg(m_playlist->size());
        } else {
            zone.rawDisplayName = srcName;
        }

        const QString slotHint = (z == m_activeZoneIndex)
            ? localized(QStringLiteral("✓ Vùng %1 (%2) [Phím %3] đang được chọn làm đích TAKE\nKích thước: %4×%5 px (X=%6, Y=%7)\nNguồn: %8")
                            .arg(z + 1).arg(localized(zoneShortVi[z], zoneShortEn[z])).arg(z + 1).arg(zone.width).arg(zone.height).arg(zone.x).arg(zone.y).arg(srcName),
                        QStringLiteral("✓ Zone %1 (%2) [Key %3] is the active TAKE target\nDimensions: %4×%5 px (X=%6, Y=%7)\nSource: %8")
                            .arg(z + 1).arg(localized(zoneShortVi[z], zoneShortEn[z])).arg(z + 1).arg(zone.width).arg(zone.height).arg(zone.x).arg(zone.y).arg(srcName))
            : localized(QStringLiteral("👉 BẤM ĐỂ CHỌN / FOCUS VÙNG %1 (%2) [Phím %3]\nKích thước: %4×%5 px (X=%6, Y=%7)\nNguồn: %8")
                            .arg(z + 1).arg(localized(zoneShortVi[z], zoneShortEn[z])).arg(z + 1).arg(zone.width).arg(zone.height).arg(zone.x).arg(zone.y).arg(srcName),
                        QStringLiteral("👉 CLICK TO SELECT / FOCUS ZONE %1 (%2) [Key %3]\nDimensions: %4×%5 px (X=%6, Y=%7)\nSource: %8")
                            .arg(z + 1).arg(localized(zoneShortVi[z], zoneShortEn[z])).arg(z + 1).arg(zone.width).arg(zone.height).arg(zone.x).arg(zone.y).arg(srcName));

        if (zone.sourceSlotWidget) zone.sourceSlotWidget->setToolTip(slotHint);
        if (zone.infoLabel) zone.infoLabel->setToolTip(slotHint);
        if (zone.resolutionBadge) zone.resolutionBadge->setToolTip(slotHint);
        if (zone.zoneTagBadge) zone.zoneTagBadge->setToolTip(slotHint);
        if (zone.cardWidget) zone.cardWidget->setToolTip(slotHint);

        const bool hasBackend = zone.activeBackend && zone.activeBackend->isOpen();
        const ObsPlaybackState st = hasBackend ? zone.activeBackend->state() : ObsPlaybackState::None;
        const bool isPending = zone.pendingBackend && zone.pendingBackend->isOpen();
        const bool isLive = hasBackend && zone.activeBackend->isLiveInput();
        const bool liveError = isLive && (st == ObsPlaybackState::Error ||
            st == ObsPlaybackState::Ended || st == ObsPlaybackState::Stopped);
        const bool liveConnecting = isLive && !liveError &&
            (st == ObsPlaybackState::Opening || st == ObsPlaybackState::Buffering ||
             st == ObsPlaybackState::None || !zone.activeBackend->hasVideoFrame());

        if (zone.statusBadge) {
            if (m_blackoutAll.load() || zone.blackout) {
                zone.statusBadge->setText(QStringLiteral("⬛ BLK"));
                zone.statusBadge->setStyleSheet(QStringLiteral(
                    "background: #4a131a; color: #ff7a8d; border: 1px solid #8f2333; font-size: 9px; font-weight: bold; border-radius: 2px;"));
            } else if (isPending) {
                zone.statusBadge->setText(localized("◌ CUE", "◌ CUE"));
                zone.statusBadge->setStyleSheet(QStringLiteral(
                    "background: #4a3810; color: #ffe28a; border: 1px solid #997520; font-size: 9px; font-weight: bold; border-radius: 2px;"));
            } else if (st == ObsPlaybackState::Error || liveError) {
                zone.statusBadge->setText(localized("⚠ LỖI", "⚠ ERR"));
                zone.statusBadge->setStyleSheet(QStringLiteral(
                    "background: #54141e; color: #ffb3be; border: 1px solid #b82335; font-size: 9px; font-weight: bold; border-radius: 2px;"));
            } else if (liveConnecting) {
                zone.statusBadge->setText(localized("◌ KẾT NỐI", "◌ CONN"));
                zone.statusBadge->setStyleSheet(QStringLiteral(
                    "background: #4a3810; color: #ffd36a; border: 1px solid #997520; font-size: 9px; font-weight: bold; border-radius: 2px;"));
            } else if (isLive) {
                zone.statusBadge->setText(QStringLiteral("● LIVE"));
                zone.statusBadge->setStyleSheet(QStringLiteral(
                    "background: #114227; color: #4be0ab; border: 1px solid #238555; font-size: 9px; font-weight: bold; border-radius: 2px;"));
            } else if (z == 1 && m_playlistMode) {
                if (st == ObsPlaybackState::Playing) {
                    zone.statusBadge->setText(QStringLiteral("▶ PL"));
                    zone.statusBadge->setStyleSheet(QStringLiteral(
                        "background: #114227; color: #4be0ab; border: 1px solid #238555; font-size: 9px; font-weight: bold; border-radius: 2px;"));
                } else {
                    zone.statusBadge->setText(QStringLiteral("⏸ PL"));
                    zone.statusBadge->setStyleSheet(QStringLiteral(
                        "background: #473110; color: #ffd166; border: 1px solid #805719; font-size: 9px; font-weight: bold; border-radius: 2px;"));
                }
            } else if (st == ObsPlaybackState::Playing) {
                zone.statusBadge->setText(QStringLiteral("▶ PLAY"));
                zone.statusBadge->setStyleSheet(QStringLiteral(
                    "background: #114227; color: #4be0ab; border: 1px solid #238555; font-size: 9px; font-weight: bold; border-radius: 2px;"));
            } else if (st == ObsPlaybackState::Paused || st == ObsPlaybackState::Buffering || st == ObsPlaybackState::Opening) {
                zone.statusBadge->setText(QStringLiteral("⏸ PAUSE"));
                zone.statusBadge->setStyleSheet(QStringLiteral(
                    "background: #473110; color: #ffd166; border: 1px solid #805719; font-size: 9px; font-weight: bold; border-radius: 2px;"));
            } else if (hasBackend) {
                zone.statusBadge->setText(QStringLiteral("● LIVE"));
                zone.statusBadge->setStyleSheet(QStringLiteral(
                    "background: #114227; color: #4be0ab; border: 1px solid #238555; font-size: 9px; font-weight: bold; border-radius: 2px;"));
            } else {
                zone.statusBadge->setText(QStringLiteral("○ CUE"));
                zone.statusBadge->setStyleSheet(QStringLiteral(
                    "background: #182026; color: #62727d; border: 1px solid #2c3842; font-size: 9px; font-weight: bold; border-radius: 2px;"));
            }
        }

        if (zone.blackoutButton) {
            const bool blk = zone.blackout;
            zone.blackoutButton->setChecked(blk);
            zone.blackoutButton->setText(QStringLiteral("⬛"));
            zone.blackoutButton->setStyleSheet(blk
                ? QStringLiteral("QPushButton { background: #b81c2f; border: 1px solid #ff7084; color: #ffffff; font-size: 10px; font-weight: bold; border-radius: 2px; padding: 0; }")
                : QStringLiteral("QPushButton { background: #261c1f; border: 1px solid #483138; color: #a67c85; font-size: 10px; font-weight: bold; border-radius: 2px; padding: 0; }"
                                 "QPushButton:hover { background: #35252b; border-color: #63434d; color: #d99fa9; }"));
        }

        const bool supportsTrans = hasBackend && zone.activeBackend->supportsTransport();
        const int64_t pos = supportsTrans ? zone.activeBackend->positionMs() : 0;
        const int64_t dur = supportsTrans ? zone.activeBackend->durationMs() : 0;
        if (zone.seekSlider) {
            zone.seekSlider->setEnabled(supportsTrans && dur > 0);
            if (!zone.sliderDragging && supportsTrans && dur > 0) {
                zone.seekSlider->setValue(static_cast<int>(pos * 1000 / dur));
            }
        }
        if (zone.playPauseButton) {
            zone.playPauseButton->setEnabled(supportsTrans);
            zone.playPauseButton->setIcon(style()->standardIcon(
                st == ObsPlaybackState::Playing ? QStyle::SP_MediaPause : QStyle::SP_MediaPlay));
        }
        if (zone.resetButton) {
            zone.resetButton->setEnabled(supportsTrans || isLive);
            zone.resetButton->setToolTip(isLive
                ? localized("Kết nối lại camera RTSP", "Reconnect RTSP camera")
                : localized("Tua về đầu clip", "Reset to beginning"));
        }
        if (zone.loopButton) {
            zone.loopButton->setEnabled(supportsTrans);
            const bool lp = hasBackend ? zone.activeBackend->isLooping() : zone.looping;
            zone.loopButton->setProperty("loopActive", lp);
            zone.loopButton->style()->unpolish(zone.loopButton);
            zone.loopButton->style()->polish(zone.loopButton);
        }
        if (zone.timeLabel) {
            if (supportsTrans) {
                const int64_t displayPos = (zone.sliderDragging && zone.seekSlider && dur > 0)
                    ? (dur * zone.seekSlider->value() / 1000)
                    : pos;
                zone.timeLabel->setText(formatTimeline(displayPos, dur));
                zone.timeLabel->setFixedWidth(68);
                zone.timeLabel->setStyleSheet(QStringLiteral(
                    "color: #7ee3f2; font-family: Consolas, monospace; font-size: 9.5px; font-weight: bold; border: 0; padding: 0 2px;"));
            } else if (isLive) {
                if (liveError) {
                    zone.timeLabel->setText(QStringLiteral("OFFLINE"));
                    zone.timeLabel->setFixedWidth(48);
                    zone.timeLabel->setStyleSheet(QStringLiteral(
                        "background: #4a131a; color: #ff7a8d; border: 1px solid #8f2333; border-radius: 2px; font-size: 9px; font-weight: bold; padding: 1px 2px;"));
                } else if (liveConnecting) {
                    zone.timeLabel->setText(localized("KẾT NỐI", "CONN..."));
                    zone.timeLabel->setFixedWidth(48);
                    zone.timeLabel->setStyleSheet(QStringLiteral(
                        "background: #4a3810; color: #ffd36a; border: 1px solid #997520; border-radius: 2px; font-size: 9px; font-weight: bold; padding: 1px 2px;"));
                } else {
                    zone.timeLabel->setText(QStringLiteral("📡 LIVE"));
                    zone.timeLabel->setFixedWidth(48);
                    zone.timeLabel->setStyleSheet(QStringLiteral(
                        "background: #113622; color: #57de98; border: 1px solid #1c613c; border-radius: 2px; font-size: 9px; font-weight: bold; padding: 1px 2px;"));
                }
            } else {
                zone.timeLabel->setText(QStringLiteral("🖼 STILL"));
                zone.timeLabel->setFixedWidth(48);
                zone.timeLabel->setStyleSheet(QStringLiteral(
                    "background: #142833; color: #69d4ea; border: 1px solid #205066; border-radius: 2px; font-size: 9px; font-weight: bold; padding: 1px 2px;"));
            }
        }
        if (zone.muteButton) {
            zone.muteButton->setIcon(style()->standardIcon(
                zone.audioMuted ? QStyle::SP_MediaVolumeMuted : QStyle::SP_MediaVolume));
            zone.muteButton->setStyleSheet(zone.audioMuted
                ? QStringLiteral("QPushButton { background: #20272e; border: 1px solid #36444f; border-radius: 2px; padding: 0; } QPushButton:hover { background: #2a343d; }")
                : QStringLiteral("QPushButton { background: #134e61; border: 1px solid #32aed1; border-radius: 2px; padding: 0; } QPushButton:hover { background: #176077; }"));
            zone.muteButton->setToolTip(localized(
                zone.audioMuted ? QStringLiteral("Âm thanh Vùng %1 đang TẮT. Bấm để bật Master Audio").arg(z + 1)
                                : QStringLiteral("Âm thanh Vùng %1 đang BẬT (Master Audio). Bấm để tắt").arg(z + 1),
                zone.audioMuted ? QStringLiteral("Zone %1 Audio is MUTED. Click to set Master Audio").arg(z + 1)
                                : QStringLiteral("Zone %1 Audio is ON (Master Audio). Click to mute").arg(z + 1)));
        }
    }
    updateTripleDeckPresentation();
}

void ObsDualMediaTestWindow::showTripleLayoutSettingsDialog() {
    QDialog dialog(this);
    dialog.setWindowTitle(localized("Cấu hình Canvas & 3 vùng hiển thị LED", "Configure 3-Zone LED Canvas & Regions"));
    dialog.resize(560, 380);
    auto* layout = new QVBoxLayout(&dialog);

    auto* presetRow = new QHBoxLayout();
    auto* presetLabel = new QLabel(localized("Nhập nhanh (Trái | Chính | Phải):", "Quick Preset (Left | Main | Right):"), &dialog);
    auto* leftWSpin = new QSpinBox(&dialog);
    auto* mainWSpin = new QSpinBox(&dialog);
    auto* rightWSpin = new QSpinBox(&dialog);
    auto* commonHSpin = new QSpinBox(&dialog);
    for (QSpinBox* sp : {leftWSpin, mainWSpin, rightWSpin, commonHSpin}) {
        sp->setRange(16, 16384);
    }
    leftWSpin->setValue(m_tripleZones[0].width);
    mainWSpin->setValue(m_tripleZones[1].width);
    rightWSpin->setValue(m_tripleZones[2].width);
    commonHSpin->setValue(m_canvasHeight);
    auto* applyPresetBtn = new QPushButton(localized("Tự tính X/Y & Canvas", "Auto-calc X/Y & Canvas"), &dialog);
    presetRow->addWidget(presetLabel);
    presetRow->addWidget(leftWSpin);
    presetRow->addWidget(mainWSpin);
    presetRow->addWidget(rightWSpin);
    presetRow->addWidget(new QLabel(QStringLiteral("× H:"), &dialog));
    presetRow->addWidget(commonHSpin);
    presetRow->addWidget(applyPresetBtn);
    layout->addLayout(presetRow);

    auto* canvasBox = new QGroupBox(localized("Kích thước Canvas tổng (Pixel)", "Total Canvas Resolution (Pixels)"), &dialog);
    auto* canvasRow = new QHBoxLayout(canvasBox);
    auto* canvasWSpin = new QSpinBox(canvasBox);
    auto* canvasHSpin = new QSpinBox(canvasBox);
    canvasWSpin->setRange(16, 16384);
    canvasHSpin->setRange(16, 16384);
    canvasWSpin->setValue(m_canvasWidth);
    canvasHSpin->setValue(m_canvasHeight);
    canvasRow->addWidget(new QLabel(localized("Rộng (Width):", "Width:"), canvasBox));
    canvasRow->addWidget(canvasWSpin);
    canvasRow->addWidget(new QLabel(localized("Cao (Height):", "Height:"), canvasBox));
    canvasRow->addWidget(canvasHSpin);
    layout->addWidget(canvasBox);

    auto* zonesBox = new QGroupBox(localized("Tọa độ & Kích thước từng vùng tự do (X, Y, Rộng, Cao)", "Custom Zone Rectangles (X, Y, Width, Height)"), &dialog);
    auto* zonesGrid = new QVBoxLayout(zonesBox);
    QSpinBox* xSpins[3]{};
    QSpinBox* ySpins[3]{};
    QSpinBox* wSpins[3]{};
    QSpinBox* hSpins[3]{};
    const QString labels[3] = {
        localized("Vùng 1 (Trái):", "Zone 1 (Left):"),
        localized("Vùng 2 (Chính):", "Zone 2 (Main):"),
        localized("Vùng 3 (Phải):", "Zone 3 (Right):"),
    };
    for (int z = 0; z < 3; ++z) {
        auto* row = new QHBoxLayout();
        auto* lbl = new QLabel(labels[z], zonesBox);
        lbl->setFixedWidth(110);
        row->addWidget(lbl);
        xSpins[z] = new QSpinBox(zonesBox);
        ySpins[z] = new QSpinBox(zonesBox);
        wSpins[z] = new QSpinBox(zonesBox);
        hSpins[z] = new QSpinBox(zonesBox);
        xSpins[z]->setRange(0, 16384);
        ySpins[z]->setRange(0, 16384);
        wSpins[z]->setRange(16, 16384);
        hSpins[z]->setRange(16, 16384);
        xSpins[z]->setValue(m_tripleZones[static_cast<size_t>(z)].x);
        ySpins[z]->setValue(m_tripleZones[static_cast<size_t>(z)].y);
        wSpins[z]->setValue(m_tripleZones[static_cast<size_t>(z)].width);
        hSpins[z]->setValue(m_tripleZones[static_cast<size_t>(z)].height);
        row->addWidget(new QLabel(QStringLiteral("X:"), zonesBox));
        row->addWidget(xSpins[z]);
        row->addWidget(new QLabel(QStringLiteral("Y:"), zonesBox));
        row->addWidget(ySpins[z]);
        row->addWidget(new QLabel(QStringLiteral("W:"), zonesBox));
        row->addWidget(wSpins[z]);
        row->addWidget(new QLabel(QStringLiteral("H:"), zonesBox));
        row->addWidget(hSpins[z]);
        zonesGrid->addLayout(row);
    }
    layout->addWidget(zonesBox);

    connect(applyPresetBtn, &QPushButton::clicked, &dialog, [&] {
        const int lw = leftWSpin->value();
        const int mw = mainWSpin->value();
        const int rw = rightWSpin->value();
        const int ch = commonHSpin->value();
        canvasWSpin->setValue(lw + mw + rw);
        canvasHSpin->setValue(ch);
        xSpins[0]->setValue(0);        ySpins[0]->setValue(0); wSpins[0]->setValue(lw); hSpins[0]->setValue(ch);
        xSpins[1]->setValue(lw);       ySpins[1]->setValue(0); wSpins[1]->setValue(mw); hSpins[1]->setValue(ch);
        xSpins[2]->setValue(lw + mw);  ySpins[2]->setValue(0); wSpins[2]->setValue(rw); hSpins[2]->setValue(ch);
    });

    auto* buttons = new QHBoxLayout();
    buttons->addStretch();
    auto* okBtn = new QPushButton(localized("Áp dụng & Lưu", "Apply & Save"), &dialog);
    auto* cancelBtn = new QPushButton(localized("Huỷ", "Cancel"), &dialog);
    connect(okBtn, &QPushButton::clicked, &dialog, &QDialog::accept);
    connect(cancelBtn, &QPushButton::clicked, &dialog, &QDialog::reject);
    buttons->addWidget(okBtn);
    buttons->addWidget(cancelBtn);
    layout->addLayout(buttons);

    if (dialog.exec() != QDialog::Accepted) return;

    {
        std::lock_guard<std::mutex> lock(m_tripleRenderMutex);
        m_canvasWidth = canvasWSpin->value();
        m_canvasHeight = canvasHSpin->value();
        for (int z = 0; z < 3; ++z) {
            auto& zone = m_tripleZones[static_cast<size_t>(z)];
            zone.x = xSpins[z]->value();
            zone.y = ySpins[z]->value();
            zone.width = wSpins[z]->value();
            zone.height = hSpins[z]->value();
        }
        m_testPatternDirty.store(true);
    }
    updateTripleZonesUi();
    saveWorkspace();
    LOG_INFO("OBS 3-zone: updated canvas={}x{} and zone rectangles.", m_canvasWidth, m_canvasHeight);
}

void ObsDualMediaTestWindow::toggleTestPattern() {
    const bool enabled = !m_testPatternActive.load();
    m_testPatternActive.store(enabled);
    if (m_testPatternButton) {
        const QSignalBlocker blocker(m_testPatternButton);
        m_testPatternButton->setChecked(enabled);
    }
    if (m_testPatternMenuAction) {
        const QSignalBlocker blocker(m_testPatternMenuAction);
        m_testPatternMenuAction->setChecked(enabled);
    }
    m_testPatternDirty.store(true);
    LOG_INFO("OBS 3-zone: LED Test Pattern {}.", enabled ? "ENABLED" : "DISABLED");
}

void ObsDualMediaTestWindow::rebuildTestPatternImage() {
    const int cw = std::clamp(m_canvasWidth, 64, 8192);
    const int ch = std::clamp(m_canvasHeight, 64, 8192);
    QImage img(cw, ch, QImage::Format_ARGB32);
    img.fill(QColor(12, 16, 20));

    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, false);

    const QColor bgColors[3] = {QColor(18, 56, 78), QColor(72, 48, 14), QColor(58, 26, 84)};
    const QColor borderColors[3] = {QColor(0, 225, 255), QColor(255, 195, 0), QColor(212, 143, 255)};
    const QString names[3] = {QStringLiteral("LEFT (ZONE 1)"), QStringLiteral("MAIN (ZONE 2)"), QStringLiteral("RIGHT (ZONE 3)")};

    for (int z = 0; z < 3; ++z) {
        const auto& zone = m_tripleZones[static_cast<size_t>(z)];
        const QRect r(zone.x, zone.y, zone.width, zone.height);
        p.fillRect(r, bgColors[z]);

        p.setPen(QPen(QColor(255, 255, 255, 38), 1));
        for (int gx = r.left(); gx <= r.right(); gx += 64) p.drawLine(gx, r.top(), gx, r.bottom());
        for (int gy = r.top(); gy <= r.bottom(); gy += 64) p.drawLine(r.left(), gy, r.right(), gy);

        p.setPen(QPen(borderColors[z], 4));
        p.drawRect(r.adjusted(2, 2, -2, -2));

        const QPoint center = r.center();
        p.setPen(QPen(Qt::yellow, 2));
        p.drawLine(center.x() - 30, center.y(), center.x() + 30, center.y());
        p.drawLine(center.x(), center.y() - 30, center.x(), center.y() + 30);

        QFont font = p.font();
        font.setPixelSize(std::clamp(zone.width / 14, 18, 56));
        font.setBold(true);
        p.setFont(font);
        p.setPen(Qt::white);
        const QString label = QStringLiteral("%1\nx=%2, y=%3\n%4 × %5 px")
            .arg(names[z]).arg(zone.x).arg(zone.y).arg(zone.width).arg(zone.height);
        p.drawText(r, Qt::AlignCenter, label);
    }
    p.end();
    m_testPatternImage = std::move(img);
}

void ObsDualMediaTestWindow::toggleZonePlayback(int zoneIndex) {
    if (zoneIndex < 0 || zoneIndex >= 3) return;
    auto& zone = m_tripleZones[static_cast<size_t>(zoneIndex)];
    if (!zone.activeBackend || !zone.activeBackend->isOpen() || !zone.activeBackend->supportsTransport()) return;
    if (zone.activeBackend->state() == ObsPlaybackState::Playing) zone.activeBackend->pause();
    else zone.activeBackend->play();
    updateTripleZonesUi();
}

void ObsDualMediaTestWindow::toggleZoneLoop(int zoneIndex) {
    if (zoneIndex < 0 || zoneIndex >= 3) return;
    auto& zone = m_tripleZones[static_cast<size_t>(zoneIndex)];
    zone.looping = !zone.looping;
    if (zone.activeBackend && zone.activeBackend->isOpen()) {
        zone.activeBackend->setLooping(zone.looping);
    }
    updateTripleZonesUi();
}

void ObsDualMediaTestWindow::resetZone(int zoneIndex) {
    if (zoneIndex < 0 || zoneIndex >= 3) return;
    auto& zone = m_tripleZones[static_cast<size_t>(zoneIndex)];
    if (zone.activeBackend && zone.activeBackend->isOpen()) {
        if (zone.activeBackend->isLiveInput()) {
            zone.activeBackend->restart();
        } else if (zone.activeBackend->supportsTransport()) {
            zone.activeBackend->seekMs(0);
        }
    }
    updateTripleZonesUi();
}

void ObsDualMediaTestWindow::setZoneFitMode(int zoneIndex, int comboIndex) {
    if (zoneIndex < 0 || zoneIndex >= 3) return;
    auto& zone = m_tripleZones[static_cast<size_t>(zoneIndex)];
    if (!zone.fitCombo || comboIndex < 0) return;
    zone.renderMode = static_cast<ObsRenderMode>(zone.fitCombo->itemData(comboIndex).toInt());
    if (zone.activeBackend) zone.activeBackend->setRenderMode(zone.renderMode);
    if (zone.pendingBackend) zone.pendingBackend->setRenderMode(zone.renderMode);
    saveWorkspace();
}

void ObsDualMediaTestWindow::toggleZoneAudioMaster(int zoneIndex) {
    if (zoneIndex < 0 || zoneIndex >= 3) return;
    const bool currentlyMuted = m_tripleZones[static_cast<size_t>(zoneIndex)].audioMuted;
    for (int z = 0; z < 3; ++z) {
        auto& zone = m_tripleZones[static_cast<size_t>(z)];
        zone.audioMuted = (z == zoneIndex) ? !currentlyMuted : true;
        if (zone.activeBackend) {
            zone.activeBackend->setAudioOutputEnabled(!zone.audioMuted);
            zone.activeBackend->setVolume((m_program.audioMuted || zone.audioMuted) ? 0.0f : m_program.volume);
        }
    }
    updateTripleZonesUi();
    saveWorkspace();
}

void ObsDualMediaTestWindow::toggleZoneBlackout(int zoneIndex) {
    if (zoneIndex < 0 || zoneIndex >= 3) return;
    auto& zone = m_tripleZones[static_cast<size_t>(zoneIndex)];
    zone.blackout = zone.blackoutButton ? zone.blackoutButton->isChecked() : !zone.blackout;
    updateTripleZonesUi();
}

void ObsDualMediaTestWindow::toggleBlackoutAll(bool checked) {
    m_blackoutAll.store(checked);
    updateTripleZonesUi();
}

void ObsDualMediaTestWindow::toggleAlwaysOnTop(bool enabled) {
    m_alwaysOnTop = enabled;
    if (m_alwaysOnTopAction) {
        const QSignalBlocker blocker(m_alwaysOnTopAction);
        m_alwaysOnTopAction->setChecked(enabled);
    }
    if (m_deckPinButton) {
        const QSignalBlocker blocker(m_deckPinButton);
        m_deckPinButton->setChecked(enabled);
        m_deckPinButton->setStyleSheet(enabled
            ? QStringLiteral("QPushButton { background: #e6a100; border: 1px solid #ffd166; color: #161b20; font-weight: bold; border-radius: 2px; padding: 1px 6px; }")
            : QStringLiteral("QPushButton { background: #232c35; border: 1px solid #3c4b58; border-radius: 2px; color: #d0dde6; font-size: 10px; font-weight: bold; padding: 1px 6px; }"
                             "QPushButton:hover { background: #2e3a45; border-color: #506475; }"));
    }
#ifdef _WIN32
    HWND hwnd = reinterpret_cast<HWND>(winId());
    if (hwnd) {
        SetWindowPos(hwnd, enabled ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
#else
    Qt::WindowFlags flags = windowFlags();
    if (enabled) flags |= Qt::WindowStaysOnTopHint;
    else flags &= ~Qt::WindowStaysOnTopHint;
    setWindowFlags(flags);
    show();
#endif
    LOG_INFO("OBS: Always on Top {}.", enabled ? "ENABLED" : "DISABLED");
}

void ObsDualMediaTestWindow::toggleCompactMode(bool enabled) {
    m_compactMode = enabled;
    if (m_compactModeAction) {
        const QSignalBlocker blocker(m_compactModeAction);
        m_compactModeAction->setChecked(enabled);
    }
    if (m_deckMiniButton) {
        const QSignalBlocker blocker(m_deckMiniButton);
        m_deckMiniButton->setChecked(enabled);
        m_deckMiniButton->setStyleSheet(enabled
            ? QStringLiteral("QPushButton { background: #00c8e6; border: 1px solid #7ee3f2; color: #0d1a22; font-weight: bold; border-radius: 2px; padding: 1px 6px; }")
            : QStringLiteral("QPushButton { background: #232c35; border: 1px solid #3c4b58; border-radius: 2px; color: #d0dde6; font-size: 10px; font-weight: bold; padding: 1px 6px; }"
                             "QPushButton:hover { background: #2e3a45; border-color: #506475; }"));
    }
    if (m_previewPanel) {
        m_previewPanel->setVisible(!enabled);
    }
    if (m_transitionWidget) {
        m_transitionWidget->setVisible(!enabled);
    }
    if (enabled) {
        setMinimumSize(500, 320);
    } else {
        setMinimumSize(580, 380);
    }
    updateMonitorLayout();
    updateTripleDeckPresentation();
    LOG_INFO("OBS: Compact Mode {}.", enabled ? "ENABLED" : "DISABLED");
}

void ObsDualMediaTestWindow::updateTripleDeckPresentation() {
    if (m_layoutMode != LayoutMode::Triple || !m_tripleDeckWidget) return;

    const int w = width();
    const bool stackCards = (w < 920 || m_compactMode);

    if (m_tripleCardsLayout) {
        const auto targetDir = stackCards ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight;
        if (m_tripleCardsLayout->direction() != targetDir) {
            m_tripleCardsLayout->setDirection(targetDir);
        }
        m_tripleCardsLayout->setSpacing(stackCards ? 4 : 6);
    }

    const int targetDeckH = stackCards ? 210 : 112;
    if (m_tripleDeckWidget->height() != targetDeckH) {
        m_tripleDeckWidget->setFixedHeight(targetDeckH);
    }

    // Top Bar responsive presentation (Uniform height: 24px)
    if (m_deckTitleLabel) {
        m_deckTitleLabel->setText(w < 600 ? QStringLiteral("🎛️") : localized("🎛️ 3 VÙNG", "🎛️ 3-ZONE"));
        m_deckTitleLabel->setFixedHeight(24);
    }

    const char* shortVi[3] = {"TRÁI", "CHÍNH", "PHẢI"};
    const char* shortEn[3] = {"LEFT", "MAIN", "RIGHT"};

    // Zone 1 = Cyan (#00d4ff), Zone 2 = Amber/Gold (#ffb703), Zone 3 = Violet (#c77dff)
    const char* activeBtnGrad[3] = {
        "stop:0 #00e1ff, stop:1 #0097ba",
        "stop:0 #ffc826, stop:1 #d48300",
        "stop:0 #d48fff, stop:1 #8b38cc"
    };
    const char* activeBtnBorder[3] = {"#9ef6ff", "#ffe885", "#eccaff"};
    const char* activeBtnText[3] = {"#031014", "#140d00", "#12051c"};

    const char* inactiveBtnBg[3] = {"#11242e", "#291e0b", "#221330"};
    const char* inactiveBtnBorder[3] = {"#23556b", "#6b4d16", "#562f78"};
    const char* inactiveBtnText[3] = {"#6be6ff", "#ffd166", "#d8a6ff"};
    const char* inactiveBtnHoverBg[3] = {"#183545", "#3b2b10", "#301b45"};

    const char* activeCardBg[3] = {"#112430", "#261d0c", "#20132e"};
    const char* activeCardBorder[3] = {"#00c8e6", "#f5a623", "#b55fe6"};
    const char* activeCardStripe[3] = {"#00e5ff", "#ffc300", "#d48fff"};
    const char* inactiveCardStripe[3] = {"#1d6880", "#8a5c12", "#6c3699"};

    const char* activeSlotBg[3] = {"#0d2e3b", "#33250d", "#2b173d"};

    for (int z = 0; z < 3; ++z) {
        const bool isActive = (z == m_activeZoneIndex);
        const QString zName = localized(shortVi[z], shortEn[z]);
        if (auto* zBtn = m_deckZoneButtons[static_cast<size_t>(z)]) {
            const QSignalBlocker blocker(zBtn);
            zBtn->setChecked(isActive);
            zBtn->setText(isActive
                ? QStringLiteral("🎯 Z%1·%2").arg(z + 1).arg(zName)
                : QStringLiteral("Z%1·%2").arg(z + 1).arg(zName));
            zBtn->setToolTip(localized(
                QStringLiteral("Chọn Vùng %1 (%2) làm đích TAKE [Phím %1]").arg(z + 1).arg(zName),
                QStringLiteral("Select Zone %1 (%2) as TAKE target [Key %1]").arg(z + 1).arg(zName)));
            zBtn->setStyleSheet(isActive
                ? QStringLiteral(
                    "QPushButton {"
                    "  background: qlineargradient(x1:0, y1:0, x2:0, y2:1, %1);"
                    "  border: 1.5px solid %2;"
                    "  border-radius: 3px;"
                    "  color: %3;"
                    "  font-weight: bold;"
                    "  font-size: 9.5px;"
                    "  padding: 0 6px;"
                    "}").arg(QLatin1String(activeBtnGrad[z]), QLatin1String(activeBtnBorder[z]), QLatin1String(activeBtnText[z]))
                : QStringLiteral(
                    "QPushButton {"
                    "  background: %1;"
                    "  border: 1px solid %2;"
                    "  border-radius: 3px;"
                    "  color: %3;"
                    "  font-weight: bold;"
                    "  font-size: 9.5px;"
                    "  padding: 0 6px;"
                    "}"
                    "QPushButton:hover {"
                    "  background: %4;"
                    "  border-color: %3;"
                    "  color: #ffffff;"
                    "}").arg(QLatin1String(inactiveBtnBg[z]), QLatin1String(inactiveBtnBorder[z]),
                             QLatin1String(inactiveBtnText[z]), QLatin1String(inactiveBtnHoverBg[z])));
        }
    }

    if (m_tripleConfigButton) {
        m_tripleConfigButton->setText(QStringLiteral("⚙"));
        m_tripleConfigButton->setFixedSize(26, 24);
    }

    if (m_testPatternButton) {
        m_testPatternButton->setText(QStringLiteral("🏁"));
        m_testPatternButton->setFixedSize(26, 24);
    }

    if (m_blackoutAllButton) {
        m_blackoutAllButton->setText(w < 540 ? QStringLiteral("⬛ ALL") : localized("⬛ TẤT CẢ", "⬛ ALL"));
        m_blackoutAllButton->setFixedHeight(24);
    }

    if (m_deckFullscreenButton) {
        m_deckFullscreenButton->setFixedHeight(24);
    }

    if (m_deckPinButton) {
        m_deckPinButton->setText(QStringLiteral("📌"));
        m_deckPinButton->setFixedSize(26, 24);
    }

    if (m_deckMiniButton) {
        m_deckMiniButton->setText(QStringLiteral("🗗"));
        m_deckMiniButton->setFixedSize(26, 24);
    }

    const bool wideBadge = stackCards || w >= 1120;
    const int cardW = stackCards ? std::max(320, w - 24) : std::max(220, (w - 36) / 3);

    for (int z = 0; z < 3; ++z) {
        auto& zone = m_tripleZones[static_cast<size_t>(z)];
        const bool isActive = (z == m_activeZoneIndex);
        const QString zName = localized(shortVi[z], shortEn[z]);

        if (zone.cardWidget) {
            zone.cardWidget->setFixedHeight(stackCards ? 56 : 70);
            zone.cardWidget->setStyleSheet(isActive
                ? QStringLiteral(
                    "#zoneCard {"
                    "  background: %1;"
                    "  border-top: 1.5px solid %2;"
                    "  border-right: 1.5px solid %2;"
                    "  border-bottom: 1.5px solid %2;"
                    "  border-left: 6px solid %3;"
                    "  border-radius: 4px;"
                    "}").arg(QLatin1String(activeCardBg[z]), QLatin1String(activeCardBorder[z]), QLatin1String(activeCardStripe[z]))
                : QStringLiteral(
                    "#zoneCard {"
                    "  background: #0f151b;"
                    "  border-top: 1px solid #24323f;"
                    "  border-right: 1px solid #24323f;"
                    "  border-bottom: 1px solid #24323f;"
                    "  border-left: 6px solid %1;"
                    "  border-radius: 4px;"
                    "}"
                    "#zoneCard:hover {"
                    "  background: #141c24;"
                    "  border-color: %2;"
                    "  border-left: 6px solid %3;"
                    "}").arg(QLatin1String(inactiveCardStripe[z]), QLatin1String(inactiveBtnBorder[z]), QLatin1String(activeCardStripe[z])));
        }

        if (zone.sourceSlotWidget) {
            zone.sourceSlotWidget->setFixedHeight(stackCards ? 23 : 25);
            zone.sourceSlotWidget->setStyleSheet(isActive
                ? QStringLiteral("#sourceSlot { background: %1; border: 1px solid %2; border-radius: 3px; } #sourceSlot:hover { border-color: #ffffff; }")
                    .arg(QLatin1String(activeSlotBg[z]), QLatin1String(activeCardBorder[z]))
                : QStringLiteral("#sourceSlot { background: #151e26; border: 1px solid %1; border-radius: 3px; } #sourceSlot:hover { background: %2; border-color: %3; }")
                    .arg(QLatin1String(inactiveBtnBorder[z]), QLatin1String(inactiveBtnBg[z]), QLatin1String(inactiveBtnText[z])));
        }

        if (zone.zoneTagBadge) {
            if (wideBadge) {
                zone.zoneTagBadge->setText(isActive
                    ? QStringLiteral("🎯 Z%1·%2").arg(z + 1).arg(zName)
                    : QStringLiteral("Z%1·%2 [%1]").arg(z + 1).arg(zName));
                zone.zoneTagBadge->setFixedSize(82, stackCards ? 18 : 19);
            } else {
                zone.zoneTagBadge->setText(isActive
                    ? QStringLiteral("🎯 Z%1").arg(z + 1)
                    : QStringLiteral("Z%1 [%1]").arg(z + 1));
                zone.zoneTagBadge->setFixedSize(48, 19);
            }
            zone.zoneTagBadge->setStyleSheet(isActive
                ? QStringLiteral("background: %1; color: %2; font-weight: bold; font-size: 9.5px; border-radius: 2px; padding: 0 3px;")
                    .arg(QLatin1String(activeCardBorder[z]), QLatin1String(activeBtnText[z]))
                : QStringLiteral("background: %1; color: %2; border: 1px solid %3; font-weight: bold; font-size: 9.5px; border-radius: 2px; padding: 0 3px;")
                    .arg(QLatin1String(inactiveBtnBg[z]), QLatin1String(inactiveBtnText[z]), QLatin1String(inactiveBtnBorder[z])));
        }

        const bool showRes = stackCards || w >= 1080;
        if (zone.resolutionBadge) {
            zone.resolutionBadge->setVisible(showRes);
        }

        if (zone.statusBadge) {
            zone.statusBadge->setFixedSize(46, stackCards ? 23 : 25);
        }

        if (zone.blackoutButton) {
            zone.blackoutButton->setText(QStringLiteral("⬛"));
            zone.blackoutButton->setFixedSize(24, stackCards ? 23 : 25);
        }

        if (zone.takeButton) {
            zone.takeButton->setText(QStringLiteral("TAKE"));
            zone.takeButton->setFixedSize(44, stackCards ? 23 : 25);
        }

        const bool showFit = stackCards || w >= 1020;
        if (zone.fitCombo) {
            zone.fitCombo->setVisible(showFit);
        }

        if (zone.infoLabel) {
            const QString raw = zone.rawDisplayName.isEmpty()
                ? localized("Chưa có nguồn", "Empty")
                : zone.rawDisplayName;
            const int fixedUsed = (wideBadge ? 82 : 48) + 18 + (showRes ? 56 : 0) + 46 + 24 + 44 + 42;
            const int availTextW = std::max(45, (zone.infoLabel->width() > 35) ? (zone.infoLabel->width() - 4) : (cardW - fixedUsed));
            zone.infoLabel->setText(zone.infoLabel->fontMetrics().elidedText(raw, Qt::ElideRight, availTextW));
        }
    }
}
