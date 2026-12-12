#include "QmlHost.h"

#include "ChartItem.h"
#include "DiskViewModel.h"
#include "DockState.h"
#include "ScanService.h"
#include "HistoryService.h"
#include "ScanSettings.h"
#include "ThemeBridge.h"
#include "Phosphor.h"

#include <QClipboard>
#include <QDateTime>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStorageInfo>
#include <QRegularExpression>
#include <QDirIterator>
#include <QPointer>
#include <QTimer>
#include <QThread>
#include <QUrl>
#include <QDir>
#include <QFileInfo>
#include <QStorageInfo>

#include <utility>

#include <wrl/client.h>
#include <wrl/implements.h>
#include <shobjidl.h>

#include <windows.h>
#include <shlobj.h>
#include <sherrors.h>
#include <objbase.h>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHoverEvent>
#include <QMouseEvent>
#include <QQmlContext>
#include <QQmlExpression>
#include <QQmlError>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QTimer>
#include <QUrl>

#include <windows.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <shlwapi.h>

namespace {
const char* kBuiltInFixture = ":/fixtures/disk-tree.json";

QString cleanPath(QString path)
{
    path = QDir::fromNativeSeparators(path.trimmed());
    if (path.size() == 2 && path[1] == QLatin1Char(':')) path += QLatin1Char('/');
    return QDir::cleanPath(path);
}

bool sameOrBelowPath(const QString& path, const QString& root)
{
    const QString p = cleanPath(path).toCaseFolded();
    QString r = cleanPath(root).toCaseFolded();
    if (r.endsWith(QLatin1Char('/')) && r.size() > 3) r.chop(1);
    if (p == r) return true;
    // A drive root is already a complete path component: C:/foo is below
    // C:/, even though the character immediately after "c:/" is not '/'.
    if (r.size() == 3 && r[1] == QLatin1Char(':') && r[2] == QLatin1Char('/'))
        return p.startsWith(r);
    return p.startsWith(r) && p.size() > r.size() && p[r.size()] == QLatin1Char('/');
}

bool protectedPath(const QString& source)
{
    const QString path = cleanPath(QFileInfo(source).canonicalFilePath().isEmpty()
                                   ? source : QFileInfo(source).canonicalFilePath());
    if (path.isEmpty() || path.startsWith(QStringLiteral("//"))
        || (path.size() == 3 && path[1] == QLatin1Char(':'))) return true;
    const QString windows = QDir::cleanPath(QString::fromWCharArray([] { static wchar_t p[32768]{}; ::GetWindowsDirectoryW(p, 32768); return p; }()));
    if (sameOrBelowPath(path, windows)) return true;
    for (const wchar_t* variable : {L"ProgramFiles", L"ProgramFiles(x86)", L"ProgramData"}) {
        wchar_t value[32768]{};
        const DWORD size = ::GetEnvironmentVariableW(variable, value, 32768);
        if (size && size < 32768 && sameOrBelowPath(path, QString::fromWCharArray(value))) return true;
    }
    const QString name = QFileInfo(path).fileName().toCaseFolded();
    if (name == QStringLiteral("pagefile.sys") || name == QStringLiteral("hiberfil.sys")
        || name == QStringLiteral("swapfile.sys") || name == QStringLiteral("system volume information")) return true;
    const QString drive = QFileInfo(path).absolutePath().left(3);
    if (drive.size() < 3 || ::GetDriveTypeW(reinterpret_cast<LPCWSTR>(drive.utf16())) != DRIVE_FIXED) return true;
    const DWORD attrs = ::GetFileAttributesW(reinterpret_cast<LPCWSTR>(path.utf16()));
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & (FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_REPARSE_POINT))) return true;
    QString ancestor = QFileInfo(path).absolutePath();
    while (!ancestor.isEmpty() && ancestor.size() >= 3) {
        const DWORD parentAttrs = ::GetFileAttributesW(reinterpret_cast<LPCWSTR>(ancestor.utf16()));
        if (parentAttrs == INVALID_FILE_ATTRIBUTES || (parentAttrs & FILE_ATTRIBUTE_REPARSE_POINT)) return true;
        const QString next = QFileInfo(ancestor).absolutePath();
        if (next == ancestor) break;
        ancestor = next;
    }
    return false;
}

class FileOperationSink final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IFileOperationProgressSink> {public:
    bool requireRecycle = true;
    bool completed = false;
    bool recycled = false;
    HRESULT itemResult = E_PENDING;
    // Which callback refused, for the error text when an operation is aborted.
    QString abortedAt;
    Microsoft::WRL::ComPtr<IShellItem> destination;
    IFACEMETHODIMP StartOperations() override { return S_OK; }
    IFACEMETHODIMP FinishOperations(HRESULT) override { return S_OK; }
    IFACEMETHODIMP PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { abortedAt = QStringLiteral("rename"); return E_ABORT; }
    IFACEMETHODIMP PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    IFACEMETHODIMP PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { abortedAt = QStringLiteral("move"); return E_ABORT; }
    IFACEMETHODIMP PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    IFACEMETHODIMP PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { abortedAt = QStringLiteral("copy"); return E_ABORT; }
    IFACEMETHODIMP PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    IFACEMETHODIMP PreDeleteItem(DWORD flags, IShellItem*) override
    {
        // Refuse a silent hard delete: when the shell will not recycle this
        // item (a drive without a recycle bin, an oversized file), the caller
        // asked for a recoverable delete and must not get an irreversible one.
        if (!requireRecycle || (flags & TSF_DELETE_RECYCLE_IF_POSSIBLE)) return S_OK;
        abortedAt = QStringLiteral("delete-without-recycle");
        return E_ABORT;
    }
    IFACEMETHODIMP PostDeleteItem(DWORD, IShellItem*, HRESULT hr, IShellItem* binItem) override
    { completed = true; itemResult = hr; recycled = SUCCEEDED(hr) && hr != S_FALSE && binItem; destination = binItem; return S_OK; }
    IFACEMETHODIMP PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return E_ABORT; }
    IFACEMETHODIMP PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    IFACEMETHODIMP UpdateProgress(UINT, UINT) override { return S_OK; }
    IFACEMETHODIMP ResetTimer() override { return S_OK; }
    IFACEMETHODIMP PauseTimer() override { return S_OK; }
    IFACEMETHODIMP ResumeTimer() override { return S_OK; }
};

// The one place the window deletes anything. Both the dialog's action and the
// command-line check go through it, so what is verified is what ships.
bool runDeleteOperation(const QString& path, bool permanent, QString* error)
{
    // Shell parsing names require native path separators.
    const QString nativePath = QDir::toNativeSeparators(path);
    const HRESULT initialized = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Microsoft::WRL::ComPtr<IFileOperation> operation;
    Microsoft::WRL::ComPtr<IShellItem> item;
    auto sink = Microsoft::WRL::Make<FileOperationSink>();
    sink->requireRecycle = !permanent;
    HRESULT hr = ::CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(operation.GetAddressOf()));
    QString step = QStringLiteral("create");
    if (SUCCEEDED(hr)) {
        step = QStringLiteral("shell-item");
        hr = ::SHCreateItemFromParsingName(reinterpret_cast<LPCWSTR>(nativePath.utf16()), nullptr,
                                           IID_PPV_ARGS(item.GetAddressOf()));
    }
    if (SUCCEEDED(hr)) {
        step = QStringLiteral("flags");
        hr = operation->SetOperationFlags(permanent
            ? (FOF_NOCONFIRMATION | FOF_NOERRORUI | FOFX_EARLYFAILURE)
            : (FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOFX_EARLYFAILURE));
    }
    if (SUCCEEDED(hr)) { step = QStringLiteral("queue"); hr = operation->DeleteItem(item.Get(), sink.Get()); }
    if (SUCCEEDED(hr)) { step = QStringLiteral("perform"); hr = operation->PerformOperations(); }
    BOOL aborted = TRUE;
    HRESULT abortedResult = E_PENDING;
    if (SUCCEEDED(hr)) {
        abortedResult = operation->GetAnyOperationsAborted(&aborted);
    }
    const bool ok = SUCCEEDED(hr) && SUCCEEDED(abortedResult) && !aborted && sink->completed
        && (permanent ? SUCCEEDED(sink->itemResult) && sink->itemResult != S_FALSE : sink->recycled);
    if (!ok && error) {
        // The first failure is the interesting one: PerformOperations can
        // succeed while the single item was refused, and an unfinished sink
        // still holds E_PENDING.
        const HRESULT failure = sink->completed && FAILED(sink->itemResult) ? sink->itemResult : hr;
        *error = permanent ? QStringLiteral("Windows 未确认完成永久删除。")
                           : QStringLiteral("Windows 未确认完成回收。");
        if (!permanent && failure == COPYENGINE_E_RECYCLE_SIZE_TOO_BIG)
            *error = QStringLiteral("此文件超过该磁盘回收站当前可接收的容量。请调整回收站容量后重试。");
        else if (failure == COPYENGINE_E_USER_CANCELLED || failure == COPYENGINE_E_CANCELLED || failure == HRESULT_FROM_WIN32(ERROR_CANCELLED))
            *error = QStringLiteral("操作已取消。");
        else if (failure == E_ACCESSDENIED || failure == COPYENGINE_E_ACCESS_DENIED_SRC)
            *error = QStringLiteral("访问被拒绝，请检查文件权限或在资源管理器中重试。");
        *error += QFileInfo::exists(path) ? QStringLiteral(" 文件仍在原位置。")
                                        : QStringLiteral(" 原路径已不存在，请在回收站或资源管理器中核对结果。");
        *error += QStringLiteral("\n步骤：%1\n执行状态：0x%2\n单项状态：0x%3\n操作中止：%4\n可恢复目标：%5\n中止查询：0x%6")
            .arg(step)
            .arg(static_cast<quint32>(hr), 8, 16, QLatin1Char('0'))
            .arg(static_cast<quint32>(sink->itemResult), 8, 16, QLatin1Char('0'))
            .arg(aborted ? QStringLiteral("是") : QStringLiteral("否"))
            .arg(sink->recycled ? QStringLiteral("已确认") : QStringLiteral("未确认"))
            .arg(static_cast<quint32>(abortedResult), 8, 16, QLatin1Char('0'));
    }
    sink.Reset();
    item.Reset();
    operation.Reset();
    if (SUCCEEDED(initialized)) ::CoUninitialize();
    return ok;
}
}

QmlHost::QmlHost(Options options, QObject* parent) : QObject(parent), m_options(std::move(options)) {}

QmlHost::~QmlHost()
{
    if (m_snapshotRestoreCancel) m_snapshotRestoreCancel->store(true);
    if (m_snapshotRestoreThread) {
        m_snapshotRestoreThread->wait();
        delete m_snapshotRestoreThread;
        m_snapshotRestoreThread = nullptr;
    }
}

bool QmlHost::load(QString* error)
{
    // The host's own QtQuick modules, when the app is a plugin on WinShun's Qt
    // rather than on its own deployment. Later paths win for a module that
    // exists in more than one.
    for (const QString& path : m_options.importPaths) {
        if (!path.isEmpty()) m_engine.addImportPath(path);
    }
    m_engine.rootContext()->setContextProperty("fixtureSource",
                                               m_options.fixture.isEmpty() ? QString::fromLatin1(kBuiltInFixture) : m_options.fixture);
    m_engine.rootContext()->setContextProperty("fixtureOnly", m_options.fixtureOnly);

    // The scanner is a plain object owned by the host and handed to the QML as
    // a context property: the same instance drives the window and the command
    // line. The settings decide how the next scan runs. A settings-only window
    // builds neither: looking at the settings must not touch a disk tree.
    m_scanSettings = m_options.settings ? m_options.settings : new ScanSettings(this);
    if (!m_options.settings) {
        m_scanSettings->setDefaultVolumeEnumerationEnabled(!m_options.fixtureOnly);
        m_scanSettings->load();
    }
    m_engine.rootContext()->setContextProperty("scanSettings", m_scanSettings);
    // An explicit --view-mode wins; otherwise the window opens on the default
    // view the settings hold, which in plugin mode is the host's choice.
    m_options.viewMode = m_options.viewModeSet ? m_options.viewMode : m_scanSettings->defaultView();
    m_engine.rootContext()->setContextProperty("diskViewMode", m_options.viewMode);
    QString initialPath = m_options.scanPath.isEmpty() ? m_scanSettings->lastPath() : m_options.scanPath;
    if (!m_options.settingsOnly) {
        m_scanService = new ScanService(this);
        m_scanService->setSettings(m_scanSettings);
        m_engine.rootContext()->setContextProperty("scanService", m_scanService);
        connect(m_scanService, &ScanService::started, this, [this] {
            ++m_snapshotRestoreRequest;
            m_pendingSnapshotTarget = QString();
            if (m_snapshotRestoreCancel) m_snapshotRestoreCancel->store(true);
        });
        m_historyService = new HistoryService(m_scanService->snapshotStoreDirectory(), this);
        m_engine.rootContext()->setContextProperty("historyService", m_historyService);
        // Snapshot restoration starts after the window is visible. Loading a
        // full-volume snapshot here would block startup and temporarily hold
        // the startup tree together with the QML model.
    }
    // The settings the host owns are edited here and sent back through it; a
    // standalone run has no one to send them to and keeps them in the file.
    m_engine.rootContext()->setContextProperty("hostBridge", m_options.hostBridge);
    // The window asks the host for the two things QML cannot do on its own.
    m_engine.rootContext()->setContextProperty("appHost", this);
    // The look: one token set the whole window and the chart read. The icon
    // fonts have to be in place before the engine draws its first glyph.
    ws::phosphor::loadFonts();
    m_theme = new ThemeBridge(this);
    m_engine.rootContext()->setContextProperty("theme", m_theme);
    // A standalone run can be given a real appearance object for screenshots
    // and checks, the way the host sends it.
    if (const QByteArray appearance = qgetenv("WS_APPEARANCE"); !appearance.isEmpty()) {
        const QJsonDocument document = QJsonDocument::fromJson(appearance);
        if (document.isObject()) m_theme->setAppearance(document.object().toVariantMap());
    }
    if (m_scanSettings->appearanceMode() != 0)
        m_theme->setLocalMode(m_scanSettings->appearanceMode());
    // A path given on the command line wins over the remembered one.
    m_engine.rootContext()->setContextProperty("initialScanPath", initialPath);
    m_engine.rootContext()->setContextProperty("initialSnapshotRoot", QString());
    m_engine.rootContext()->setContextProperty("initialSnapshotRestored", false);
    m_engine.rootContext()->setContextProperty("initialSnapshotTime", QString());

    // The engine only says why a load failed through this signal.
    connect(&m_engine, &QQmlApplicationEngine::warnings, this, [this](const QList<QQmlError>& warnings) {
        for (const QQmlError& warning : warnings) {
            m_loadWarnings << warning.toString();
        }
    });

    if (m_options.qmlDir.isEmpty()) {
        m_engine.loadFromModule("DiskViewPrototype", m_options.settingsOnly ? "SettingsWindow" : "Main");
    } else {
        const QString rootName = m_options.settingsOnly ? QStringLiteral("SettingsWindow") : QStringLiteral("Main");
        const QString mainQml = QDir(m_options.qmlDir).filePath(rootName + QStringLiteral(".qml"));
        if (!QFileInfo::exists(mainQml)) {
            *error = QStringLiteral("no %1.qml under %2").arg(rootName, m_options.qmlDir);
            return false;
        }
        m_engine.load(QUrl::fromLocalFile(mainQml));
    }

    if (m_engine.rootObjects().isEmpty()) {
        // The engine reports the reasons through its warnings signal, which is
        // the only way to say why the module did not load.
        *error = m_options.qmlDir.isEmpty()
                     ? QStringLiteral("the built-in QML module failed to load")
                     : QStringLiteral("the window failed to load from %1").arg(m_options.qmlDir);
        if (!m_loadWarnings.isEmpty()) {
            *error += QStringLiteral(": ") + m_loadWarnings.join(QStringLiteral("; "));
        }
        return false;
    }
    if (auto* window = qobject_cast<QQuickWindow*>(m_engine.rootObjects().value(0))) {
        // The same icon the native (GDI) edition shows: it embeds app.ico in
        // its rc and picks it up through WM_SETICON. The resource is compiled
        // into this binary, so both editions show one icon.
        window->setIcon(QIcon(QStringLiteral(":/app.ico")));
        // An alpha swap chain, so a see-through window background shows the
        // Mica behind it instead of black. Qt drops the alpha from the format
        // whenever the window colour turns opaque, so it is put back on every
        // colour change. The software renderer has no swap chain.
        if (QQuickWindow::graphicsApi() == QSGRendererInterface::Direct3D11) {
            const auto keepAlpha = [window] {
                QSurfaceFormat format = window->requestedFormat();
                if (format.alphaBufferSize() < 8) {
                    format.setAlphaBufferSize(8);
                    window->setFormat(format);
                }
            };
            keepAlpha();
            connect(window, &QQuickWindow::colorChanged, window, keepAlpha);
        }
        const auto applyTitleBarTheme = [this, window] {
            if (!m_theme) return;
            const BOOL darkAttribute = m_theme->dark() ? TRUE : FALSE;
            ::DwmSetWindowAttribute(reinterpret_cast<HWND>(window->winId()), 20,
                                    &darkAttribute, sizeof(darkAttribute));
            // The main window only. ComboBox popups are their own windows and
            // stay opaque.
            m_theme->applyWindowBackdrop(reinterpret_cast<HWND>(window->winId()));
        };
        applyTitleBarTheme();
        connect(m_theme, &ThemeBridge::changed, this, applyTitleBarTheme);
        // Hand the finished tree to the model by move. The QML signal handler
        // would copy the whole tree through a QVariant; on a full C: volume
        // that is a second multi-hundred-megabyte allocation.
        if (m_scanService) {
            if (auto* model = window->findChild<DiskViewModel*>(QStringLiteral("diskModel"))) {
                connect(m_scanService, &ScanService::finished, model, [this, model] {
                    if (auto tree = m_scanService->takeFinishedTree()) {
                        model->loadFlat(std::move(*tree), false);
                    }
                });
                connect(m_scanService, &ScanService::finished, window, [this, window] {
                    auto* scanService = m_scanService;
                    connect(window, &QQuickWindow::frameSwapped, scanService, [scanService] {
                        scanService->saveFinishedSnapshot();
                    }, Qt::SingleShotConnection);
                });
            }
            connect(m_scanService, &ScanService::snapshotSaved, this, [this] {
                if (m_historyService) m_historyService->refresh();
            });
            connect(m_scanService, &ScanService::finished, this, [this] {
                if (m_historyService) m_historyService->refresh();
            });
            connect(m_scanService, &ScanService::snapshotChanged, this, [this] {
                if (m_historyService && !m_scanService->snapshotError().isEmpty())
                    m_historyService->refresh();
            });
        }
        // --maximize drives the same pane action as its dock title-bar button.
        if (!m_options.maximizeOnStart.isEmpty()) {
            QQmlExpression expression(m_engine.rootContext(), window,
                                      QStringLiteral("maximizePane(\"%1\")").arg(m_options.maximizeOnStart));
            expression.evaluate();
        }
        // WS_SETTINGS_APPLY presses the settings window's 应用 button, so the
        // write-back to the host can be checked without a pointer.
        if (m_options.settingsOnly && qEnvironmentVariableIsSet("WS_SETTINGS_APPLY")) {
            QTimer::singleShot(0, window, [window] {
                if (auto* apply = window->findChild<QObject*>(QStringLiteral("applySettings")))
                    QMetaObject::invokeMethod(apply, "clicked");
            });
        }
        if (!m_options.fixtureOnly && m_options.scanPath.isEmpty()) {
            QTimer::singleShot(0, window, [this, initialPath] {
                if (initialPath.isEmpty()) {
                    if (auto* root = this->window()) root->setProperty("snapshotRestorePending", true);
                    ++m_snapshotRestoreRequest;
                    startSnapshotRestore({});
                } else {
                    setScanTarget(initialPath);
                }
            });
        }
    }
    return true;
}

void QmlHost::startSnapshotRestore(const QString& target)
{
    if (m_snapshotRestoreThread) return;
    if (m_pendingSnapshotTarget == target) m_pendingSnapshotTarget = QString();
    auto* root = window();
    if (!root || !m_scanService) return;

    const quint64 request = m_snapshotRestoreRequest;
    const QString directory = m_scanService->snapshotStoreDirectory();
    const auto cancel = std::make_shared<std::atomic_bool>(false);
    m_snapshotRestoreCancel = cancel;
    QPointer<QmlHost> self(this);
    QThread* thread = QThread::create([self, target, directory, request, cancel] {
        constexpr qint64 kMaximumRestoredEntries = 6000000;
        auto tree = std::make_shared<FlatTree>();
        SnapshotInfo info;
        QString error;
        QString restoreNotice;
        bool loaded = false;
        try {
            SnapshotStore store(directory);
            QString wanted = QDir::fromNativeSeparators(target.trimmed());
            if (wanted.size() == 2 && wanted.at(1) == QLatin1Char(':')) wanted += QLatin1Char('/');
            wanted = QDir::cleanPath(wanted).replace('/', '\\').toCaseFolded();
            const QVector<SnapshotInfo> snapshots = store.list(&error);
            for (const SnapshotInfo& snapshot : snapshots) {
                if (cancel->load()) return;
                QString root = QDir::fromNativeSeparators(snapshot.root.trimmed());
                if (root.size() == 2 && root.at(1) == QLatin1Char(':')) root += QLatin1Char('/');
                root = QDir::cleanPath(root).replace('/', '\\').toCaseFolded();
                if (target.isEmpty() || root == wanted) {
                    qint64 entryCount = 0;
                    loaded = store.load(snapshot.path, tree.get(), &info, &error,
                                        [cancel] { return cancel->load(); },
                                        kMaximumRestoredEntries, &entryCount);
                    if (!loaded && entryCount > kMaximumRestoredEntries) {
                        restoreNotice = QStringLiteral("历史快照包含 %1 个项目，超过 %2 项的恢复上限；为避免内存耗尽，已跳过恢复。请扫描较小的目录。")
                                            .arg(entryCount).arg(kMaximumRestoredEntries);
                    }
                    break;
                }
            }
            if (!loaded && error.isEmpty()) error = QStringLiteral("没有该路径的扫描快照");
        } catch (const std::exception& exception) {
            error = QString::fromUtf8(exception.what());
        } catch (...) {
            error = QStringLiteral("读取历史快照时发生未知错误");
        }
        if (!self || cancel->load()) return;
        QMetaObject::invokeMethod(self.data(), [self, target, request, tree, info, loaded, restoreNotice] {
            if (!self || self->m_snapshotRestoreRequest != request) return;
            auto* root = self->window();
            if (!root) return;
            root->setProperty("snapshotRestorePending", false);
            root->setProperty("snapshotRestoreNotice", restoreNotice);
            if (loaded) {
                if (target.isEmpty()) {
                    root->setProperty("scanTargetPath", info.root);
                    if (auto* pathField = root->findChild<QObject*>(QStringLiteral("pathField")))
                        pathField->setProperty("text", info.root);
                    if (self->m_scanSettings) {
                        self->m_scanSettings->setLastPath(info.root);
                        self->m_scanSettings->save();
                    }
                }
                if (auto* model = root->findChild<DiskViewModel*>(QStringLiteral("diskModel")))
                    model->loadFlat(std::move(*tree), false);
                root->setProperty("displayedRootPath", info.root);
                root->setProperty("displayedScanTime",
                                  QDateTime::fromSecsSinceEpoch(info.scannedAt).toString(Qt::ISODate));
                root->setProperty("restoredScanNeedsRefresh", false);
            } else {
                if (auto* model = root->findChild<DiskViewModel*>(QStringLiteral("diskModel"))) model->clear();
                root->setProperty("displayedRootPath", QString());
                root->setProperty("displayedScanTime", QString());
                root->setProperty("restoredScanNeedsRefresh", !target.isEmpty());
            }
        }, Qt::QueuedConnection);
    });
    m_snapshotRestoreThread = thread;
    connect(thread, &QThread::finished, this, [this, thread] {
        if (m_snapshotRestoreThread != thread) return;
        m_snapshotRestoreThread = nullptr;
        m_snapshotRestoreCancel.reset();
        thread->deleteLater();
        const QString next = std::exchange(m_pendingSnapshotTarget, QString());
        if (!next.isNull() && m_scanService && !m_scanService->isRunning()) {
            const QString target = next;
            QTimer::singleShot(0, this, [this, target] { startSnapshotRestore(target); });
        }
    });
    thread->start();
}

bool QmlHost::setScanTarget(const QString& path)
{
    const QString target = path.trimmed();
    if (target.isEmpty() || !m_scanSettings) return false;
    m_scanSettings->setLastPath(target);
    auto* root = window();
    if (!root) return false;
    root->setProperty("scanTargetPath", target);
    if (auto* pathField = root->findChild<QObject*>(QStringLiteral("pathField")))
        pathField->setProperty("text", target);
    m_scanSettings->save();
    if (!m_options.fixtureOnly && m_scanService && !m_scanService->isRunning()) {
        ++m_snapshotRestoreRequest;
        root->setProperty("snapshotRestorePending", true);
        root->setProperty("snapshotRestoreNotice", QString());
        root->setProperty("displayedRootPath", QString());
        root->setProperty("displayedScanTime", QString());
        root->setProperty("restoredScanNeedsRefresh", true);
        if (auto* model = root->findChild<DiskViewModel*>(QStringLiteral("diskModel")))
            model->clear();

        m_pendingSnapshotTarget = target;
        if (m_snapshotRestoreThread) {
            m_snapshotRestoreCancel->store(true);
        } else {
            startSnapshotRestore(target);
        }
    }
    return true;
}

QQuickWindow* QmlHost::window() const
{
    if (m_engine.rootObjects().isEmpty()) return nullptr;
    return qobject_cast<QQuickWindow*>(m_engine.rootObjects().value(0));
}

bool QmlHost::startScan(const QString& path, QString* error)
{
    if (!m_scanService) {
        *error = QStringLiteral("the scan service is not available");
        return false;
    }
    connect(m_scanService, &ScanService::finished, this, [this] { emit scanFinished(); });
    connect(m_scanService, &ScanService::failed, this, [this](const QString& message) { emit scanFailed(message); });

    if (m_options.pauseOnStart) {
        if (!m_scanService->startPaused(path)) {
            *error = QStringLiteral("a scan is already running");
            return false;
        }
        return true;
    }
    if (m_options.selfTest) {
        // The self-test starts the scan paused and lets it go again: a scan
        // that is held must produce nothing, and it has to go on when it is
        // resumed.
        if (!m_scanService->startPaused(path)) {
            *error = QStringLiteral("a scan is already running");
            return false;
        }
        QTimer::singleShot(400, this, [this] {
            auto* model = m_engine.rootObjects().isEmpty()
                              ? nullptr
                              : m_engine.rootObjects().value(0)->findChild<DiskViewModel*>(
                                    QStringLiteral("diskModel"));
            m_pauseVerified = m_scanService->paused() && (!model || model->rowCount() == 0);
            m_scanService->resume();
        });
        return true;
    }
    if (!m_scanService->start(path)) {
        *error = QStringLiteral("a scan is already running");
        return false;
    }
    return true;
}

QString QmlHost::scanStatusLine() const
{
    if (!m_scanService) {
        return {};
    }
    const bool fast = m_scanService->fast();
    QString line = QStringLiteral("scan\tstate=%1\tmode=%2\tworkers=%3\texcluded=%4\tpartials=%5\tfiles=%6\tdirs=%7\tskipped=%8")
                       .arg(m_scanService->paused() ? QStringLiteral("paused") : m_scanService->state())
                       .arg(fast ? QStringLiteral("fast") : QStringLiteral("ordinary"))
                       .arg(m_scanService->scanWorkers())
                       .arg(m_scanService->excludedItems())
                       .arg(m_scanService->partialCount())
                       .arg(m_scanService->fileCount())
                       .arg(m_scanService->dirCount())
                       .arg(m_scanService->skippedDirs());
    // Whether the process could read the MFT at all: the fast scan exists
    // only for the elevated Win顺 runner's plugins.
    line += QStringLiteral("\televated=%1").arg(m_scanService->elevated() ? QStringLiteral("true") : QStringLiteral("false"));
    if (!m_scanService->fallbackReason().isEmpty()) {
        line += QStringLiteral("\tfallback=%1").arg(m_scanService->fallbackReason());
    }
    return line + QStringLiteral("\n");
}

namespace {
// A tree shaped like a disk: a dozen top folders, each holding one flat level
// of files, so the benchmark's node count is exact and its layout is realistic.
QVariantMap syntheticTree(int nodes)
{
    const int topCount = 12;
    const int perTop = std::max(1, (nodes - 1) / topCount);
    std::uint64_t state = 88172645463325252ull;
    const auto next = [&state] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    QVariantList top;
    double total = 0;
    for (int t = 0; t < topCount; ++t) {
        QVariantList files;
        double folderTotal = 0;
        for (int i = 0; i < perTop; ++i) {
            const double size = double(1024 + (next() % (8u << 20)));
            folderTotal += size;
            files.push_back(QVariantMap{{"name", QStringLiteral("f_%1_%2.dat").arg(t).arg(i)},
                                        {"size", size}, {"dir", false}});
        }
        total += folderTotal;
        top.push_back(QVariantMap{{"name", QStringLiteral("dir_%1").arg(t)},
                                  {"size", folderTotal}, {"dir", true}, {"children", files}});
    }
    return QVariantMap{{"name", QStringLiteral("bench")}, {"size", total},
                       {"dir", true}, {"children", top}};
}

// The same shape as a flat tree, so the two loaders can be compared.
FlatTree flattenSynthetic(int nodes)
{
    const int topCount = 12;
    const int perTop = std::max(1, (nodes - 1) / topCount);
    FlatTree out;
    out.names.append(QStringLiteral("bench"));
    out.parents.append(-1);
    out.sizes.append(0);
    out.allocs.append(0);
    out.modified.append(0);
    out.attributes.append(0x10);
    out.fileCounts.append(perTop * topCount);
    out.dirCounts.append(topCount);
    out.flags.append(1);
    for (int t = 0; t < topCount; ++t) {
        const int topIndex = out.names.size();
        out.names.append(QStringLiteral("dir_%1").arg(t));
        out.parents.append(0);
        out.sizes.append(perTop * 4096);
        out.allocs.append(perTop * 4096);
        out.modified.append(0);
        out.attributes.append(0x10);
        out.fileCounts.append(perTop);
        out.dirCounts.append(0);
        out.flags.append(1);
        for (int i = 0; i < perTop; ++i) {
            out.names.append(QStringLiteral("f_%1_%2.dat").arg(t).arg(i));
            out.parents.append(topIndex);
            out.sizes.append(4096);
            out.allocs.append(4096);
            out.modified.append(0);
            out.attributes.append(0x20);
            out.fileCounts.append(0);
            out.dirCounts.append(0);
            out.flags.append(0);
        }
    }
    return out;
}
} // namespace

bool QmlHost::runDockChecks(QString* report)
{
    auto* window = qobject_cast<QQuickWindow*>(m_engine.rootObjects().value(0));
    auto* chart = window ? window->findChild<ChartItem*>(QStringLiteral("diskViewChart")) : nullptr;
    auto* model = window ? window->findChild<DiskViewModel*>(QStringLiteral("diskModel")) : nullptr;
    if (!chart || !model) {
        *report = QStringLiteral("bench: the chart or the model is missing\n");
        return false;
    }

    QQmlExpression dockCheck(m_engine.rootContext(), window, QStringLiteral("verifyDock()"));
    if (!dockCheck.evaluate().toBool() || dockCheck.hasError()) {
        *report = QStringLiteral("FAIL\tdock layout/fullscreen round trip: %1\n").arg(dockCheck.error().toString());
        return false;
    }
    QCoreApplication::processEvents();

    // Drive the actual title-bar MouseAreas through the window: drag the
    // files tab into the centre of the tree, then drag it out to the chart.
    if (auto* state = window->findChild<DockState*>(QStringLiteral("diskViewDockState"));
        state && window->property("chartLayout").toString() == QStringLiteral("dock")) {
        const auto original = state->layout();
        const std::function<QQuickItem*(QQuickItem*, const QString&)> findVisual =
            [&](QQuickItem* root, const QString& name) -> QQuickItem* {
                if (root->objectName() == name) return root;
                for (auto* child : root->childItems()) if (auto* found = findVisual(child, name)) return found;
                return nullptr;
            };
        const auto send = [&](QEvent::Type type, QPointF position, Qt::MouseButton button, Qt::MouseButtons buttons) {
            QMouseEvent event(type, position, window->mapToGlobal(position.toPoint()), button, buttons, Qt::NoModifier);
            QCoreApplication::sendEvent(window, &event);
            QCoreApplication::processEvents();
        };
        QString dragDetail;
        const auto dragTab = [&](const QString& pane, const QString& target, bool center) {
            const auto before = state->layout();
            auto* source = findVisual(window->contentItem(), QStringLiteral("dock-tab-") + pane);
            auto* destination = findVisual(window->contentItem(), QStringLiteral("dock-group-") + target);
            if (!source) { dragDetail += pane + ": no tab; "; return false; }
            if (!destination) { dragDetail += target + ": no group; "; return false; }
            const QPointF start = source->mapToScene(QPointF(source->width() / 2, source->height() / 2));
            auto* workspace = window->findChild<QQuickItem*>(QStringLiteral("diskViewDockWorkspace"));
            if (!workspace) return false;
            QPointF end;
            for (const auto& entry : state->placements(workspace->width(), workspace->height())) {
                const auto rect = entry.toMap();
                if (rect.value("type") == "tabs"
                    && rect.value("panes").toStringList().contains(target)) {
                    end = workspace->mapToScene(QPointF(rect.value("x").toDouble() + rect.value("width").toDouble() * .5,
                        rect.value("y").toDouble() + rect.value("height").toDouble() * (center ? .5 : .9)));
                    break;
                }
            }
            send(QEvent::MouseButtonPress, start, Qt::LeftButton, Qt::LeftButton);
            send(QEvent::MouseMove, end, Qt::NoButton, Qt::LeftButton);
            send(QEvent::MouseButtonRelease, end, Qt::LeftButton, Qt::NoButton);
            if (state->layout() == before) {
                dragDetail += QStringLiteral("%1->%2 tab %3x%4 at (%5,%6), drop (%7,%8) did not move it; ")
                    .arg(pane, target)
                    .arg(source->width()).arg(source->height())
                    .arg(start.x()).arg(start.y()).arg(end.x()).arg(end.y());
                return false;
            }
            return true;
        };
        if (!dragTab(QStringLiteral("files"), QStringLiteral("chart"), true)
            || !dragTab(QStringLiteral("files"), QStringLiteral("tree"), false)) {
            *report = QStringLiteral("FAIL\tdock pointer drag %1\n").arg(dragDetail);
            state->setLayout(original);
            return false;
        }
        state->setLayout(original);
        QCoreApplication::processEvents();
        auto* handle = findVisual(window->contentItem(), QStringLiteral("dock-handle-"));
        if (!handle) { *report = QStringLiteral("FAIL\tdock divider missing\n"); return false; }
        const QPointF start = handle->mapToScene(QPointF(handle->width() / 2, handle->height() / 2));
        const QPointF end = start + QPointF(65, 0);
        send(QEvent::MouseButtonPress, start, Qt::LeftButton, Qt::LeftButton);
        send(QEvent::MouseMove, end, Qt::NoButton, Qt::LeftButton);
        send(QEvent::MouseButtonRelease, end, Qt::LeftButton, Qt::NoButton);
        if (state->layout() == original) { *report = QStringLiteral("FAIL\tdock pointer divider resize\n"); return false; }
        state->setLayout(original);
        QCoreApplication::processEvents();
        QQmlExpression saveDock(m_engine.rootContext(), window, QStringLiteral("flushDockLayout()"));
        if (!saveDock.evaluate().toBool()) { *report = QStringLiteral("FAIL\tdock persistence\n"); return false; }
    }
    return true;
}

bool QmlHost::runChartBenchmark(int nodes, QString* report)
{
    auto* window = qobject_cast<QQuickWindow*>(m_engine.rootObjects().value(0));
    auto* chart = window ? window->findChild<ChartItem*>(QStringLiteral("diskViewChart")) : nullptr;
    auto* model = window ? window->findChild<DiskViewModel*>(QStringLiteral("diskModel")) : nullptr;
    if (!chart || !model) return false;
    const QVariantMap tree = syntheticTree(nodes);
    const FlatTree flat = flattenSynthetic(nodes);
    const int runs = 3;
    QElapsedTimer timer;

    timer.start();
    for (int i = 0; i < runs; ++i) model->loadFlat(flat, false);
    const double modelMs = double(timer.nsecsElapsed()) / 1e6 / runs;

    timer.restart();
    for (int i = 0; i < runs; ++i) model->loadTree(tree);
    const double nestedMs = double(timer.nsecsElapsed()) / 1e6 / runs;

    // Enter a folder and come back: the model reset and row rebuild that a
    // chart double click pays, measured apart from export and painting.
    qint64 enterNs = 0, resetNs = 0;
    for (int i = 0; i < runs; ++i) {
        timer.restart();
        model->enterNode(QStringLiteral("2"));
        enterNs += timer.nsecsElapsed();
        timer.restart();
        model->resetChart();
        resetNs += timer.nsecsElapsed();
    }
    const double navMs = double(enterNs) / 1e6 / runs;
    const double resetMs = double(resetNs) / 1e6 / runs;

    timer.restart();
    QVariantMap payload;
    for (int i = 0; i < runs; ++i) payload = model->chartTree();
    const double exportMs = double(timer.nsecsElapsed()) / 1e6 / runs;

    chart->setTreeData(payload);
    // Both drawing depths: one level is the default, two is what the 2 层
    // button shows, and the paint cost only shows up there.
    const QString shallow = chart->benchmark(runs);
    chart->setDepth(2);
    const QString deep = chart->benchmark(runs);
    chart->setDepth(1);
    const double nameMB = double(flat.nameBytes()) / (1024.0 * 1024.0);
    *report = QStringLiteral("bench model flat=%1ms nested=%2ms export=%3ms enter=%4ms reset=%5ms names=%6MB\nbench depth=1 %7\nbench depth=2 %8\n")
                  .arg(modelMs, 0, 'f', 1)
                  .arg(nestedMs, 0, 'f', 1)
                  .arg(exportMs, 0, 'f', 1)
                  .arg(navMs, 0, 'f', 1)
                  .arg(resetMs, 0, 'f', 1)
                  .arg(nameMB, 0, 'f', 1)
                  .arg(shallow, deep);
    return true;
}

bool QmlHost::runListChecks(DiskViewModel* model, QString* detail)
{
    if (!model) {
        *detail = QStringLiteral("no-model");
        return false;
    }
    const QString rootPath = model->currentPath();
    const auto value = [&](int row, int role) {
        return model->data(model->index(row, 0), role);
    };

    // The list starts with the biggest entries first.
    bool sizeSorted = true;
    for (int row = 1; row < model->rowCount(); ++row) {
        if (value(row - 1, DiskViewModel::SizeRole).toULongLong() < value(row, DiskViewModel::SizeRole).toULongLong()) {
            sizeSorted = false;
            break;
        }
    }
    // The filter looks at the whole path; a row survives when it contains the
    // text or when it is a folder on the way to one that does.
    const int allRows = model->rowCount();
    const QString sample = allRows > 0 ? value(0, DiskViewModel::NameRole).toString() : QString();
    model->setFilter(sample);
    const int filteredRows = model->rowCount();
    QSet<QString> onTheWay;
    for (int row = 0; row < filteredRows; ++row) {
        const QString path = value(row, DiskViewModel::PathRole).toString();
        if (!path.contains(sample, Qt::CaseInsensitive)) continue;
        for (int cut = path.indexOf(QLatin1Char('\\'), 3); cut > 0; cut = path.indexOf(QLatin1Char('\\'), cut + 1)) {
            onTheWay.insert(path.left(cut));
        }
    }
    bool filterWorks = !sample.isEmpty() && filteredRows >= 1;
    for (int row = 0; row < filteredRows && filterWorks; ++row) {
        const QString path = value(row, DiskViewModel::PathRole).toString();
        if (!path.contains(sample, Qt::CaseInsensitive) && !onTheWay.contains(path)) filterWorks = false;
    }
    model->setFilter(QString());

    // The file view lists the files of the subtree, nothing else.
    model->setViewMode(DiskViewModel::FileView);
    bool filesOnly = model->rowCount() > 0;
    for (int row = 0; row < model->rowCount() && filesOnly; ++row) {
        if (value(row, DiskViewModel::DirectoryRole).toBool()) filesOnly = false;
    }
    model->setViewMode(DiskViewModel::TreeView);

    // Expanding a folder adds its children, collapsing takes them away.
    bool expand = false;
    for (int row = 0; row < model->rowCount(); ++row) {
        if (!value(row, DiskViewModel::DirectoryRole).toBool()) continue;
        if (!value(row, DiskViewModel::HasChildrenRole).toBool()) continue;
        const QString id = value(row, DiskViewModel::IdRole).toString();
        const int before = model->rowCount();
        model->toggleExpanded(id);
        const int after = model->rowCount();
        model->toggleExpanded(id);
        expand = after > before && model->rowCount() == before;
        break;
    }

    // The history goes back and forward again.
    bool history = false;
    for (int row = 0; row < model->rowCount(); ++row) {
        if (!value(row, DiskViewModel::DirectoryRole).toBool()) continue;
        model->navigate(value(row, DiskViewModel::IdRole).toString());
        const QString inside = model->currentPath();
        model->goBack();
        const bool back = model->currentPath() == rootPath;
        model->goForward();
        history = back && inside != rootPath && model->currentPath() == inside;
        model->goBack();
        break;
    }

    QStringList passed;
    if (sizeSorted) passed << QStringLiteral("sort");
    if (filterWorks) passed << QStringLiteral("filter");
    if (filesOnly) passed << QStringLiteral("files");
    if (expand) passed << QStringLiteral("expand");
    if (history) passed << QStringLiteral("history");
    *detail = passed.join(QLatin1Char(','));
    return passed.size() == 5;
}

bool QmlHost::runSelfTest(QString* report)
{
    bool scanTargetSync = true;
    QString scanTargetError;
    if (m_options.fixtureOnly && m_scanSettings) {
        auto* root = window();
        auto* driveBox = root ? root->findChild<QObject*>(QStringLiteral("driveBox")) : nullptr;
        const QString savedPath = m_scanSettings->lastPath();
        auto* pathField = root ? root->findChild<QObject*>(QStringLiteral("pathField")) : nullptr;
        const QVariantList drives = this->drives();
        if (!driveBox || !pathField || drives.size() < 2) {
            scanTargetSync = false;
        } else {
            for (int index = 0; index < 2; ++index) {
                const QString target = drives.at(index).toMap().value(QStringLiteral("path")).toString();
                if (!QMetaObject::invokeMethod(driveBox, "activated", Q_ARG(int, index))
                    || root->property("scanTargetPath").toString() != target
                    || pathField->property("text").toString() != target) {
                    scanTargetSync = false;
                    break;
                }
            }
        }
        setScanTarget(savedPath.isEmpty() ? QStringLiteral("C:\\") : savedPath);
        m_scanSettings->setLastPath(savedPath);
        m_scanSettings->save();
    }
    // The address bar's location menu needs at least one fixed drive.
    if (QObject* root = m_engine.rootObjects().value(0)) {
        QQmlExpression drives(m_engine.rootContext(), root,
                              QStringLiteral("appHost.drives().length"));
        if (drives.hasError() || drives.evaluate().toInt() <= 0) {
            *report = QStringLiteral("FAIL\tlocation menu has no drives\n");
            return false;
        }
    }
    // The column grips: dragging a table's "size" header has to widen that one
    // column, and a double click has to put it back. Each table is brought to
    // the front first: in the dock layout a pane behind another tab has no
    // visible grip, and a check that passes without dragging anything proves
    // nothing about the table it claims to have checked.
    bool columnsOk = false;
    bool legendNameGripOk = false;
    QString columnDetail;
    if (QObject* root = m_engine.rootObjects().value(0)) {
        auto* columnWindow = qobject_cast<QQuickWindow*>(root);
        auto* dockStateObject = root->findChild<QObject*>(QStringLiteral("diskViewDockState"));
        // Bring the pane that owns a table to the front of whatever tab group
        // holds it, so its headers really are on screen.
        const auto showPane = [&](const QString& pane) {
            // Through the object, not through a QML expression: `dockState` is
            // an id of the window's component and is not visible from the
            // engine's root context.
            bool shown = false;
            if (dockStateObject)
                QMetaObject::invokeMethod(dockStateObject, "activate", Q_RETURN_ARG(bool, shown),
                                          Q_ARG(QString, pane));
            QCoreApplication::processEvents();
            return shown;
        };
        // A Repeater's delegates are visual children only, so they are not in
        // the window's QObject tree. The Repeater itself is, and itemAt(i)
        // gives each cell, which owns its grip.
        const auto findGrip = [&](const QString& repeaterName, const QString& gripName) -> QQuickItem* {
            auto* repeater = root->findChild<QObject*>(repeaterName);
            if (!repeater) return nullptr;
            const int count = repeater->property("count").toInt();
            for (int i = 0; i < count; ++i) {
                QQuickItem* cell = nullptr;
                if (!QMetaObject::invokeMethod(repeater, "itemAt", Q_RETURN_ARG(QQuickItem*, cell),
                                               Q_ARG(int, i)))
                    return nullptr;
                if (!cell) continue;
                if (auto* found = cell->findChild<QQuickItem*>(gripName)) return found;
            }
            return nullptr;
        };
        // Widen one column by 24 px, then double click it back: the neighbour
        // has to give up exactly what the dragged column took, the table's
        // total width has to stay, and the reset has to match the fit width.
        const auto dragWiden = [&](QQuickItem* grip, const QString& listName, QString* detail) {
            if (!columnWindow || !grip) {
                *detail = QStringLiteral("no-window");
                return false;
            }
            const auto widthOf = [&](const QString& key) {
                QVariant result;
                if (auto* store = grip->property("store").value<QObject*>())
                    QMetaObject::invokeMethod(store, "width", Q_RETURN_ARG(QVariant, result),
                                              Q_ARG(QVariant, key));
                return result.toInt();
            };
            const auto send = [&](QEvent::Type type, const QPointF& local, Qt::MouseButton button,
                                  Qt::MouseButtons buttons) {
                // Sent straight to the mouse area: a synthetic double click
                // through the window does not reach its double-click handler,
                // while the drag itself goes through the same code either way.
                auto* area = grip->findChild<QQuickItem*>(QStringLiteral("columnHandleMouse"));
                if (!area) return;
                QMouseEvent event(type, local, area->mapToGlobal(local), button, buttons, Qt::NoModifier);
                QCoreApplication::sendEvent(area, &event);
            };
            auto* list = columnWindow->findChild<QQuickItem*>(listName);
            const QPointF center(grip->width() / 2, grip->height() / 2);
            const int before = widthOf(QStringLiteral("size"));
            const int neighborBefore = widthOf(QStringLiteral("alloc"));
            const int totalBefore = list ? int(list->width()) : 0;
            send(QEvent::MouseButtonPress, center, Qt::LeftButton, Qt::LeftButton);
            send(QEvent::MouseMove, center + QPointF(24, 0), Qt::NoButton, Qt::LeftButton);
            send(QEvent::MouseButtonRelease, center + QPointF(24, 0), Qt::LeftButton, Qt::NoButton);
            QCoreApplication::processEvents();
            const int dragged = widthOf(QStringLiteral("size"));
            const int neighborDragged = widthOf(QStringLiteral("alloc"));
            const QPointF again(grip->width() / 2, grip->height() / 2);
            send(QEvent::MouseButtonPress, again, Qt::LeftButton, Qt::LeftButton);
            send(QEvent::MouseButtonRelease, again, Qt::LeftButton, Qt::NoButton);
            send(QEvent::MouseButtonDblClick, again, Qt::LeftButton, Qt::LeftButton);
            send(QEvent::MouseButtonRelease, again, Qt::LeftButton, Qt::NoButton);
            QCoreApplication::processEvents();
            const int reset = widthOf(QStringLiteral("size"));
            QVariant expectedFit;
            const QString panel = listName == QLatin1String("diskViewList")
                ? QStringLiteral("tree") : QStringLiteral("file");
            const bool fitAvailable = QMetaObject::invokeMethod(root, "autoFitWidth",
                Q_RETURN_ARG(QVariant, expectedFit), Q_ARG(QVariant, panel),
                Q_ARG(QVariant, QStringLiteral("size")));
            const int totalAfter = list ? int(list->width()) : -1;
            *detail = QStringLiteral("%1->%2 neighbor=%3->%4 autofit=%5 total=%6/%7")
                          .arg(before).arg(dragged).arg(neighborBefore).arg(neighborDragged)
                          .arg(reset).arg(totalBefore).arg(totalAfter);
            return dragged == before + 24 && neighborDragged == neighborBefore - 24
                   && totalBefore == totalAfter && fitAvailable && reset == expectedFit.toInt();
        };

        struct TableCheck {
            const char* pane;      // the dock pane that has to be shown
            const char* repeater;  // its column-header repeater
            const char* grip;      // the draggable header of one column
            const char* listName;  // the table itself, for the total width
        };
        const TableCheck tables[] = {
            {"tree", "treeColumnRepeater", "columnHandle:tree:size", "diskViewList"},
            {"files", "fileColumnRepeater", "columnHandle:file:size", "diskViewFileList"},
        };
        // Showing one pane after another changes which tab each group has in
        // front; put that back, so the checks leave the window as they found it.
        const QVariant savedLayout = dockStateObject ? dockStateObject->property("layout") : QVariant();
        columnsOk = true;
        QStringList parts;
        for (const TableCheck& table : tables) {
            const QString pane = QString::fromLatin1(table.pane);
            if (!showPane(pane)) {
                columnsOk = false;
                parts << pane + "=not-shown";
                continue;
            }
            QQuickItem* grip = findGrip(QString::fromLatin1(table.repeater),
                                        QString::fromLatin1(table.grip));
            QString detail;
            if (!grip || !grip->isVisible() || grip->width() <= 0) {
                columnsOk = false;
                detail = QStringLiteral("grip-not-shown");
            } else if (!dragWiden(grip, QString::fromLatin1(table.listName), &detail)) {
                columnsOk = false;
            }
            parts << pane + "=" + detail;
        }
        // The legend's header cells are declared directly rather than in a
        // Repeater, so they are part of the regular QObject tree. Its pane has
        // to be shown for that name grip to have a width to check.
        const bool legendShown = showPane(QStringLiteral("legend"));
        auto* legendGrip = root->findChild<QQuickItem*>(QStringLiteral("columnHandle:legend:name"));
        legendNameGripOk = legendShown && legendGrip && legendGrip->isVisible()
                           && legendGrip->width() > 0;
        columnDetail += (columnDetail.isEmpty() ? QString() : QStringLiteral(" "))
                        + parts.join(QLatin1Char(' '))
                        + QStringLiteral(" legend=")
                        + (legendNameGripOk ? QStringLiteral("shown") : QStringLiteral("missing"));
        if (dockStateObject && savedLayout.isValid()) {
            dockStateObject->setProperty("layout", savedLayout);
            QCoreApplication::processEvents();
        }
    }
    if (!columnsOk && columnDetail.isEmpty()) columnDetail = QStringLiteral("no-window");
    if (!runDockChecks(report)) return false;
    auto* window = qobject_cast<QQuickWindow*>(m_engine.rootObjects().value(0));
    auto* chart = window ? window->findChild<ChartItem*>(QStringLiteral("diskViewChart")) : nullptr;
    auto* model = window ? window->findChild<DiskViewModel*>(QStringLiteral("diskModel")) : nullptr;
    if (!chart || !model) {
        *report = QStringLiteral("FAIL\tmissing chart or model\n");
        return false;
    }

    // Zoom only magnifies: the whole picture fills the item at 1:1 and cannot
    // be shrunk away.
    chart->setZoom(0.25);
    const bool zoomFloor = qFuzzyCompare(chart->zoom(), 1.0);
    chart->setZoom(50.0);
    const bool zoomCeiling = chart->zoom() <= 12.0 && chart->zoom() > 1.0;
    chart->resetView();
    if (!zoomFloor || !zoomCeiling) {
        *report = QStringLiteral("FAIL\tchart zoom range\n");
        return false;
    }

    const QString hit = chart->firstRegionHit();
    const bool regions = chart->validateHitTest();
    const bool transform = !hit.isEmpty() && chart->validateHitTransform();
    // A click has to end: after the button is released, moving the mouse over
    // the chart must not keep panning it. The same events first prove that a
    // real drag still pans, so the check cannot pass by doing nothing.
    bool drag = false;
    {
        const QPointF before = chart->pan();
        const QPointF start(10, 10);
        const QPointF moved(60, 60);
        QMouseEvent press(QEvent::MouseButtonPress, start, chart->mapToGlobal(start), Qt::LeftButton,
                          Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(chart, &press);
        QMouseEvent move(QEvent::MouseMove, moved, chart->mapToGlobal(moved), Qt::NoButton,
                         Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(chart, &move);
        const bool dragged = chart->pan() != before;
        QMouseEvent release(QEvent::MouseButtonRelease, moved, chart->mapToGlobal(moved), Qt::LeftButton,
                            Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(chart, &release);
        const QPointF afterRelease = chart->pan();
        const QPointF hover(200, 200);
        QHoverEvent hoverMove(QEvent::HoverMove, hover, chart->mapToGlobal(hover), hover);
        QCoreApplication::sendEvent(chart, &hoverMove);
        drag = dragged && chart->pan() == afterRelease;
        chart->setPan(before);
    }
    const QString rootPath = model->currentPath();
    bool navigate = false;
    bool back = false;
    if (m_options.scanPath.isEmpty()) {
        model->navigate(QStringLiteral("2"));
        navigate = model->currentPath().contains(QStringLiteral("WinShun"));
        model->goUp();
        back = model->currentPath() == rootPath;
    } else {
        // A scanned tree has no fixed layout: enter the first directory of the
        // list and come back.
        for (int row = 0; row < model->rowCount(); ++row) {
            const QModelIndex index = model->index(row, 0);
            if (!model->data(index, DiskViewModel::DirectoryRole).toBool()) {
                continue;
            }
            model->navigate(model->data(index, DiskViewModel::IdRole).toString());
            navigate = model->currentPath() != rootPath;
            model->goUp();
            back = model->currentPath() == rootPath;
            break;
        }
    }
    // The chart has to answer a real double click: once on a folder tile and,
    // in the sunburst, once in the hole that returns to the parent.
    QStringList chartDetail;
    {
        const auto doubleClick = [&](const QPointF& point) {
            const QPointF global = chart->mapToGlobal(point);
            QMouseEvent press(QEvent::MouseButtonPress, point, global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(chart, &press);
            QMouseEvent release(QEvent::MouseButtonRelease, point, global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QCoreApplication::sendEvent(chart, &release);
            QMouseEvent again(QEvent::MouseButtonDblClick, point, global, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(chart, &again);
            QMouseEvent done(QEvent::MouseButtonRelease, point, global, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QCoreApplication::sendEvent(chart, &done);
        };
        // A double click on a folder tile enters the folder, the way the
        // native chart does; the tree's triangle is the in-place opener.
        const QPointF folder = chart->firstDirectoryCenter();
        const QString chartRoot = model->currentPath();
        if (!folder.isNull()) {
            doubleClick(folder);
            QCoreApplication::processEvents();
            if (model->currentPath() != chartRoot) chartDetail << QStringLiteral("double");
        }
        // The centre of the sunburst returns to the parent, so the check goes
        // into a folder and clicks the hole. It runs in the sunburst mode
        // only; the treemap has no hole.
        if (m_options.viewMode == 1) {
            // The folder the chart's double click just entered is the parent
            // the hole returns from.
            const QPointF center(chart->width() / 2, chart->height() / 2);
            QCoreApplication::processEvents();
            doubleClick(center);
            QCoreApplication::processEvents();
            if (model->currentPath() == rootPath) chartDetail << QStringLiteral("center");
        }
        while (model->canGoBack()) model->goBack();
    }
    // The list has to follow the model: opening a folder changes the rows the
    // model reports, and the view only learns about it through the model's own
    // reset. Reading the view's count back is the only way to see that.
    // The interaction checks above open folders; the checks below expect the
    // top level closed, so close whatever was opened.
    const auto collapseAll = [model] {
        QVector<QString> opened;
        for (int row = 0; row < model->rowCount(); ++row) {
            const QModelIndex index = model->index(row, 0);
            if (model->data(index, DiskViewModel::ExpandedRole).toBool()) {
                opened.push_back(model->data(index, DiskViewModel::IdRole).toString());
            }
        }
        for (const QString& id : opened) model->toggleExpanded(id);
    };
    collapseAll();
    // The list has to follow the model: opening a folder changes the rows the
    // model reports, and the view only learns about it through the model's own
    // reset. Reading the view's count back is the only way to see that.
    bool viewFollows = false;
    if (auto* view = window->findChild<QObject*>(QStringLiteral("diskViewList"))) {
        for (int row = 0; row < model->rowCount(); ++row) {
            const QModelIndex index = model->index(row, 0);
            if (!model->data(index, DiskViewModel::DirectoryRole).toBool()) continue;
            if (!model->data(index, DiskViewModel::HasChildrenRole).toBool()) continue;
            if (model->data(index, DiskViewModel::ExpandedRole).toBool()) continue;
            const QString id = model->data(index, DiskViewModel::IdRole).toString();
            const int before = model->rowCount();
            model->toggleExpanded(id);
            QCoreApplication::processEvents();
            viewFollows = model->rowCount() > before
                          && view->property("count").toInt() == model->rowCount();
            model->toggleExpanded(id);
            QCoreApplication::processEvents();
            break;
        }
    }
    const bool chartOk = chartDetail.contains(QStringLiteral("double"))
                         && (m_options.viewMode != 1 || chartDetail.contains(QStringLiteral("center")));
    // A scan that could be held and then let go is part of what the scan mode
    // has to show.
    const bool paused = m_options.scanPath.isEmpty() || m_pauseVerified;
    QString listDetail;
    const bool list = runListChecks(model, &listDetail);
    QString columnsMenuToggleFail;
    {
        QQmlExpression controls(m_engine.rootContext(), window, QStringLiteral("verifyFileControls()"));
        const QString failure = controls.evaluate().toString();
        if (controls.hasError() || !failure.isEmpty()) {
            *report = QStringLiteral("FAIL\tfile-controls %1\n").arg(controls.hasError() ? controls.error().toString() : failure);
            return false;
        }
        listDetail += QStringLiteral(",file-controls");
        QQmlExpression menuToggle(m_engine.rootContext(), window, QStringLiteral("verifyColumnsMenuToggle()"));
        if (menuToggle.hasError())
            columnsMenuToggleFail = menuToggle.error().toString();
        else
            columnsMenuToggleFail = menuToggle.evaluate().toString();
    }
    if (auto* button = window->findChild<QQuickItem*>(QStringLiteral("columnsButton:tree"))) {
        const auto send = [&](QEvent::Type type, const QPointF& position) {
            QMouseEvent event(type, position, window->mapToGlobal(position.toPoint()), Qt::LeftButton,
                              type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(window, &event);
            QCoreApplication::processEvents();
        };
        const auto shown = [&]() -> bool {
            QQmlExpression expression(m_engine.rootContext(), window, QStringLiteral("columnsMenuShown()"));
            return !expression.hasError() && expression.evaluate().toBool();
        };
        const QPointF center = button->mapToScene(QPointF(button->width() / 2, button->height() / 2));
        send(QEvent::MouseButtonPress, center);
        send(QEvent::MouseButtonRelease, center);
        const bool opened = shown();
        if (!opened) columnsMenuToggleFail = QStringLiteral("real-click did not open");
        if (opened) {
            const QPointF entry = button->mapToScene(QPointF(button->width() / 2, button->height() / 2));
            send(QEvent::MouseButtonPress, entry);
            send(QEvent::MouseButtonRelease, entry);
            if (shown()) columnsMenuToggleFail = QStringLiteral("outside-click did not close");
        }
    }
    if (viewFollows) {
        if (!listDetail.isEmpty()) listDetail += QStringLiteral(",view");
    } else {
        listDetail = listDetail.isEmpty() ? QStringLiteral("bad-view") : listDetail + QStringLiteral(",bad-view");
    }
    // The toolbar's layout menu has to apply each preset and tick it.
    QString presetFail;
    {
        QQmlExpression presets(m_engine.rootContext(), window, QStringLiteral("verifyPresetMenu()"));
        presetFail = presets.hasError() ? presets.error().toString() : presets.evaluate().toString();
    }
    // A live light/dark switch must reach the chart without a restart. The
    // chart's theme and tokens are QML bindings onto the token object, so this
    // only holds while nothing writes those properties from C++.
    bool themeSwitch = true;
    if (auto* chartItem = window->findChild<ChartItem*>(QStringLiteral("diskViewChart"))) {
        const int previousMode = m_scanSettings ? m_scanSettings->appearanceMode() : 0;
        const bool wasDark = window->property("dark").toBool();
        const QColor surfaceBefore = chartItem->surfaceToken();
        setLocalAppearanceMode(wasDark ? 1 : 2);
        QCoreApplication::processEvents();
        const QColor surfaceAfter = chartItem->surfaceToken();
        themeSwitch = chartItem->theme() == (wasDark ? QStringLiteral("light") : QStringLiteral("dark"))
                      && surfaceAfter != surfaceBefore;
        setLocalAppearanceMode(previousMode);
        QCoreApplication::processEvents();
    } else {
        themeSwitch = false;
    }
    bool selectionSync = false;
    {
        QQmlExpression check(qmlContext(window), window, QStringLiteral(R"JS(
            (function() {
                dockState.activate("tree");
                for (let i = 0; i < list.count; ++i) {
                    list.positionViewAtIndex(i, ListView.Contain);
                    list.forceLayout();
                    let row = list.itemAtIndex(i);
                    if (!row) continue;
                    chart.clicked(row.nodeId, 0, 0);
                    list.forceLayout();
                    row = list.itemAtIndex(diskModel.selectedRow);
                    if (!row || !row.highlighted || row.background.color != theme.selection) return false;
                    const id = row.nodeId;
                    diskModel.select("");
                    row.clicked();
                    if (chart.selectedId !== id || !row.highlighted) return false;
                    if (row.directory) {
                        chart.activated(id, true);
                        list.forceLayout();
                        row = list.itemAtIndex(diskModel.selectedRow);
                        return row !== null && row.highlighted && chart.selectedId === id;
                    }
                }
                return false;
            })()
        )JS"));
        selectionSync = check.evaluate().toBool() && !check.hasError();
        if (check.hasError()) listDetail += check.error().toString();
    }
    if (selectionSync) listDetail += QStringLiteral(",selection-sync");
    else listDetail += QStringLiteral(",bad-selection-sync");
    const bool pass = !hit.isEmpty() && regions && transform && navigate && back && paused && list && selectionSync
                      && scanTargetSync
                      && viewFollows && drag && chartOk && columnsOk && legendNameGripOk
                      && columnsMenuToggleFail.isEmpty() && presetFail.isEmpty() && themeSwitch;


    *report = QStringLiteral("%1\t%2\t%3\t%4\t%5\t%6\t%7\t%8\t%9\t%10\t%11\t%12\t%13\t%14\n")
                  .arg(m_options.viewMode)
                  .arg(hit)
                  .arg(regions ? QStringLiteral("regions") : QStringLiteral("no-regions"))
                  .arg(transform ? QStringLiteral("transform") : QStringLiteral("bad-transform"))
                  .arg(navigate ? QStringLiteral("navigate") : QStringLiteral("bad-navigate"))
                  .arg(back ? QStringLiteral("return") : QStringLiteral("bad-return"))
                  .arg(listDetail.isEmpty() ? QStringLiteral("bad-list")
                                             : QStringLiteral("list=%1").arg(listDetail))
                  .arg(drag ? QStringLiteral("drag") : QStringLiteral("bad-drag"))
                  .arg(chartOk ? QStringLiteral("chart=%1").arg(chartDetail.join(QLatin1Char(',')))
                               : QStringLiteral("bad-chart:%1").arg(chartDetail.join(QLatin1Char(','))))
                  .arg(columnsOk && legendNameGripOk ? QStringLiteral("columns=%1,legend-name-grip").arg(columnDetail)
                                 : !legendNameGripOk ? QStringLiteral("bad-legend-name-grip:%1").arg(columnDetail)
                                 : QStringLiteral("bad-columns:%1").arg(columnDetail))
                  .arg(columnsMenuToggleFail.isEmpty() ? QStringLiteral("columns-menu-toggle")
                                 : QStringLiteral("bad-columns-menu-toggle:%1").arg(columnsMenuToggleFail))
                  .arg(presetFail.isEmpty() ? QStringLiteral("presets")
                                 : QStringLiteral("bad-presets:%1").arg(presetFail))
                  .arg(themeSwitch ? QStringLiteral("theme-live") : QStringLiteral("bad-theme-live"))
                  .arg(pass ? QStringLiteral("PASS") : QStringLiteral("FAIL"));
    *report += QStringLiteral("scan-target-sync\t%1\n")
                   .arg(scanTargetSync ? QStringLiteral("PASS") : QStringLiteral("FAIL"));
    if (!scanTargetError.isEmpty()) *report += scanTargetError + QLatin1Char('\n');
    if (!m_options.scanPath.isEmpty() && m_scanService) {
        // What the scan made of the settings, and how much of it was published
        // before it was over.
        *report += QStringLiteral("scan\tworkers=%1\texcluded=%2\tpartials=%3\tfiles=%4\tdirs=%5\tskipped=%6\tpause=%7\n")
                      .arg(m_scanService->scanWorkers())
                      .arg(m_scanService->excludedItems())
                      .arg(m_scanService->partialCount())
                      .arg(m_scanService->fileCount())
                      .arg(m_scanService->dirCount())
                      .arg(m_scanService->skippedDirs())
                      .arg(m_pauseVerified ? QStringLiteral("verified") : QStringLiteral("bad"));
    }
    return pass;
}

QVariantList QmlHost::drives() const
{
    if (m_options.fixtureOnly) {
        return {QVariantMap{
            {"path", QStringLiteral("C:\\")},
            {"label", QStringLiteral("C: (fixture)")},
            {"root", QStringLiteral("C:\\")},
            {"detail", QStringLiteral("内置视觉验收数据")},
            {"usedPercent", 0},
        }, QVariantMap{
            {"path", QStringLiteral("D:\\")},
            {"label", QStringLiteral("D: (fixture)")},
            {"root", QStringLiteral("D:\\")},
            {"detail", QStringLiteral("内置视觉验收数据")},
            {"usedPercent", 0},
        }};
    }
    const auto gb = [](qint64 bytes) {
        return QStringLiteral("%1 GB").arg(static_cast<double>(bytes) / (1024.0 * 1024 * 1024), 0, 'f', 1);
    };
    QVariantList rows;
    for (const QFileInfo& entry : QDir::drives()) {
        QStorageInfo storage(entry.absoluteFilePath());
        if (!storage.isValid() || !storage.isReady() || storage.bytesTotal() <= 0) continue;
        QString root = entry.absoluteFilePath();
        while (root.endsWith(QLatin1Char('/')) || root.endsWith(QLatin1Char('\\'))) root.chop(1);
        root += QLatin1Char('\\');
        const QString volumeName = storage.displayName().trimmed();
        const QString label = volumeName.isEmpty() ? QStringLiteral("本地磁盘 (%1)").arg(root.left(2))
                                                   : QStringLiteral("%1 (%2)").arg(volumeName, root.left(2));
        const int usedPercent = storage.bytesTotal() > 0
            ? static_cast<int>(100.0 * (storage.bytesTotal() - storage.bytesAvailable()) / storage.bytesTotal()) : 0;
        rows.append(QVariantMap{
            {"path", root},
            {"label", label},
            {"root", root},
            {"detail", QStringLiteral("%1 可用 / %2").arg(gb(storage.bytesAvailable()), gb(storage.bytesTotal()))},
            {"usedPercent", usedPercent},
        });
    }
    return rows;
}

QVariantMap QmlHost::diskForPath(const QString& source) const
{
    const QString path = cleanPath(source);
    for (const QVariant& value : drives()) {
        const QVariantMap drive = value.toMap();
        if (sameOrBelowPath(path, drive.value(QStringLiteral("path")).toString())) return drive;
    }
    return drives().value(0).toMap();
}

QVariantList QmlHost::defaultPaths(const QString& nearPath) const
{
    QVariantList rows;
    QSet<QString> seen;
    const auto appendPath = [&](const QString& raw, bool isDir) {
        if (raw.isEmpty()) return;
        const QString path = cleanPath(raw);
        const QString key = path.toCaseFolded();
        if (seen.contains(key)) return;
        seen.insert(key);
        rows.append(QVariantMap{{"path", path}, {"name", QFileInfo(path).fileName().isEmpty() ? path : QFileInfo(path).fileName()},
                                {"dir", isDir}, {"parent", QFileInfo(path).absolutePath()}});
    };
    if (m_scanSettings) appendPath(m_scanSettings->lastPath(), true);
    const QFileInfo nearInfo(nearPath);
    const QString folder = nearInfo.isDir() ? nearInfo.absoluteFilePath() : nearInfo.absolutePath();
    if (!folder.isEmpty() && QDir(folder).exists()) {
        const QFileInfoList children = QDir(folder).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QFileInfo& child : children) { appendPath(child.absoluteFilePath(), true); if (rows.size() >= 10) break; }
    }
    for (const QVariant& drive : drives()) {
        const QVariantMap d = drive.toMap();
        if (!seen.contains(cleanPath(d.value(QStringLiteral("path")).toString()).toCaseFolded())) {
            rows.append(QVariantMap{{"path", d.value("path")}, {"name", d.value("label")}, {"dir", true},
                                    {"parent", d.value("path")}, {"detail", d.value("detail")}});
        }
    }
    return rows.mid(0, 12);
}

void QmlHost::searchPathsAsync(const QString& text, int requestId)
{
    ++m_searchRequest;
    const int generation = m_searchRequest;
    if (m_searchProcess) {
        m_searchProcess->disconnect(this);
        if (m_searchProcess->state() != QProcess::NotRunning) m_searchProcess->kill();
        m_searchProcess->deleteLater();
        m_searchProcess = nullptr;
    }
    const QString query = text.trimmed();
    if (m_options.fixtureOnly) {
        emit pathSuggestionsReady(requestId, defaultPaths(m_scanService ? m_scanService->rootPath() : QString()));
        return;
    }
    if (query.isEmpty()) {
        emit pathSuggestionsReady(requestId, defaultPaths(m_scanService ? m_scanService->rootPath() : QString()));
        return;
    }
    auto* process = new QProcess(this);
    m_searchProcess = process;
    process->setProgram(QStringLiteral("ws"));
    process->setArguments({QStringLiteral("find"), query, QStringLiteral("--json"), QStringLiteral("-n"), QStringLiteral("12")});
    connect(process, &QProcess::finished, this, [this, process, generation, requestId](int exitCode, QProcess::ExitStatus exitStatus) {
        QVariantList rows;
        if (generation == m_searchRequest && exitStatus == QProcess::NormalExit && exitCode == 0) {
            const QJsonDocument document = QJsonDocument::fromJson(process->readAllStandardOutput());
            if (document.isArray()) {
                for (const QJsonValue& value : document.array()) {
                    const QJsonObject object = value.toObject();
                    const QString path = object.value(QStringLiteral("path")).toString();
                    if (path.isEmpty()) continue;
                    const QString type = object.value(QStringLiteral("type")).toString();
                    const bool dir = type == QStringLiteral("folder") || type == QStringLiteral("dir") || type == QStringLiteral("directory");
                    rows.append(QVariantMap{{"path", path}, {"name", QFileInfo(path).fileName()}, {"dir", dir},
                                            {"parent", QFileInfo(path).absolutePath()}});
                }
            }
        }
        if (rows.isEmpty() && generation == m_searchRequest) rows = defaultPaths(m_scanService ? m_scanService->rootPath() : QString());
        if (generation == m_searchRequest) emit pathSuggestionsReady(requestId, rows);
        process->deleteLater();
        if (m_searchProcess == process) m_searchProcess = nullptr;
    });
    process->start();
}

QVariantList QmlHost::searchPaths(const QString& text) const
{
    QVariantList rows;
    const QString query = text.trimmed();
    if (query.isEmpty()) return rows;
    // `ws` indexes names (pinyin included) and is already the host's own
    // search. It is started on demand; a missing CLI or a cold index simply
    // leaves the suggestions empty and the field keeps working by hand.
    QProcess process;
    process.setProgram(QStringLiteral("ws"));
    process.setArguments({QStringLiteral("find"), query, QStringLiteral("--json"),
                          QStringLiteral("-n"), QStringLiteral("12")});
    process.start();
    if (!process.waitForFinished(3000)) {
        process.kill();
        process.waitForFinished(500);
        return rows;
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
        return rows;
    const QJsonDocument document = QJsonDocument::fromJson(process.readAllStandardOutput());
    if (!document.isArray()) return rows;
    for (const QJsonValue& value : document.array()) {
        const QJsonObject object = value.toObject();
        const QString path = object.value(QStringLiteral("path")).toString();
        if (path.isEmpty()) continue;
        const QString type = object.value(QStringLiteral("type")).toString();
        const bool dir = type == QStringLiteral("folder") || type == QStringLiteral("dir")
                      || type == QStringLiteral("directory");
        rows.append(QVariantMap{
            {"path", path},
            {"name", QFileInfo(path).fileName()},
            {"dir", dir},
            {"parent", QFileInfo(path).absolutePath()},
        });
    }
    return rows;
}

QString QmlHost::chooseFolder(const QString& initial) const
{
    Q_UNUSED(initial);
    // New-style picker; the shell needs an apartment-threaded COM on this
    // thread, which the GUI thread may not have initialised yet.
    const HRESULT com = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    BROWSEINFOW info{};
    info.lpszTitle = const_cast<LPWSTR>(L"选择要扫描的位置");
    info.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_USENEWUI;
    LPITEMIDLIST id = ::SHBrowseForFolderW(&info);
    QString result;
    if (id) {
        wchar_t path[32768]{};
        if (::SHGetPathFromIDListW(id, path)) result = QString::fromWCharArray(path);
        ::CoTaskMemFree(id);
    }
    if (SUCCEEDED(com)) ::CoUninitialize();
    return result;
}

void QmlHost::setAppearance(const QVariantMap& appearance)
{
    // The tokens only: the chart reads them through QML bindings (see
    // setTheme), and writing its properties here would break those bindings.
    if (m_theme) m_theme->setAppearance(appearance);
}

void QmlHost::setLocalAppearanceMode(int mode)
{
    if (m_scanSettings) m_scanSettings->setAppearanceMode(mode);
    if (m_theme) m_theme->setLocalMode(mode);
}

void QmlHost::performFileActionAsync(const QString& path, bool permanent,
                                     const QString& nodeId, int requestId)
{
    const QVariantMap validation = validateFileActionPath(path);
    if (!validation.value(QStringLiteral("ok")).toBool()) {
        emit fileActionFinished(requestId, nodeId, {{"ok", false}, {"error", validation.value(QStringLiteral("reason"))}});
        return;
    }

    const QString checkedPath = validation.value(QStringLiteral("path")).toString();
    QPointer<QmlHost> guard(this);
    QThread* worker = QThread::create([guard, checkedPath, permanent, nodeId, requestId] {
        QString error;
        const bool ok = runDeleteOperation(checkedPath, permanent, &error);
        if (guard) QMetaObject::invokeMethod(guard, [guard, requestId, nodeId, ok, error] {
            if (guard) emit guard->fileActionFinished(requestId, nodeId, {{"ok", ok}, {"error", error}});
        }, Qt::QueuedConnection);
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

bool QmlHost::runFileActionTest(const QString& action, const QString& path, QString* error)
{
    const bool permanent = action != QStringLiteral("recycle");
    const QVariantMap validation = validateFileActionPath(path);
    if (!validation.value(QStringLiteral("ok")).toBool()) {
        if (error) *error = validation.value(QStringLiteral("reason")).toString();
        return false;
    }
    auto* window = qobject_cast<QQuickWindow*>(m_engine.rootObjects().value(0));
    if (!window) return false;
    const bool opened = QMetaObject::invokeMethod(window, "askDestructive",
        Q_ARG(QVariant, validation.value(QStringLiteral("path"))),
        Q_ARG(QVariant, QString()), Q_ARG(QVariant, permanent));
    QCoreApplication::processEvents();
    auto* button = window->findChild<QQuickItem*>(QStringLiteral("destructiveConfirm"));
    if (!opened || !button || !button->isVisible()) {
        if (error) *error = QStringLiteral("Confirmation button is not visible");
        return false;
    }
    QEventLoop loop;
    bool ok = false;
    const auto connection = connect(this, &QmlHost::fileActionFinished, &loop,
        [&](int, const QString&, const QVariantMap& result) {
            ok = result.value(QStringLiteral("ok")).toBool();
            if (error) *error = result.value(QStringLiteral("error")).toString();
            loop.quit();
        });
    QTimer timeout;
    timeout.setSingleShot(true);
    connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    timeout.start(15000);
    const QPointF point = button->mapToScene(QPointF(button->width() / 2, button->height() / 2));
    for (const auto type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
        QMouseEvent event(type, point, window->mapToGlobal(point.toPoint()), Qt::LeftButton,
            type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(window, &event);
    }
    loop.exec();
    disconnect(connection);
    if (!timeout.isActive() && error) *error = QStringLiteral("File action timed out");
    return ok;
}

void QmlHost::setTheme(const QString& theme) const
{
    // Only the token bridge is written from here. The chart's own theme string
    // and palette are QML bindings onto those tokens; assigning them from C++
    // would replace the bindings, and the window would then keep the look it
    // had when the host first sent an appearance — a live light/dark switch
    // would reach the window but never the chart.
    if (m_theme) m_theme->setTheme(theme);
}

void QmlHost::copyToClipboard(const QString& text) const
{
    if (auto* clipboard = QGuiApplication::clipboard()) {
        clipboard->setText(text);
    }
}

void QmlHost::revealInExplorer(const QString& path) const
{
    if (path.isEmpty()) return;
    const HRESULT initialized = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    PIDLIST_ABSOLUTE full = nullptr;
    HRESULT hr = ::SHParseDisplayName(reinterpret_cast<LPCWSTR>(path.utf16()), nullptr, &full, 0, nullptr);
    if (SUCCEEDED(hr) && full) {
        PIDLIST_ABSOLUTE parent = ::ILCloneFull(full);
        if (parent) {
            ::ILRemoveLastID(parent);
            PCUITEMID_CHILD child = ::ILFindLastID(full);
            hr = ::SHOpenFolderAndSelectItems(parent, 1, &child, 0);
            ::CoTaskMemFree(parent);
        } else hr = E_OUTOFMEMORY;
        ::CoTaskMemFree(full);
    }
    if (FAILED(hr)) {
        const QString parent = QFileInfo(path).absolutePath();
        if (!parent.isEmpty()) ::ShellExecuteW(nullptr, L"open", reinterpret_cast<LPCWSTR>(parent.utf16()), nullptr, nullptr, SW_SHOWNORMAL);
    }
    if (SUCCEEDED(initialized)) ::CoUninitialize();
}

bool QmlHost::openPath(const QString& path) const
{
    if (path.isEmpty()) return false;
    return reinterpret_cast<INT_PTR>(::ShellExecuteW(nullptr, L"open", reinterpret_cast<LPCWSTR>(path.utf16()), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
}

bool QmlHost::showProperties(const QString& path) const
{
    if (path.isEmpty()) return false;
    SHELLEXECUTEINFOW info{sizeof(info)};
    info.fMask = SEE_MASK_INVOKEIDLIST;
    info.hwnd = window() ? reinterpret_cast<HWND>(window()->winId()) : nullptr;
    info.lpVerb = L"properties";
    info.lpFile = reinterpret_cast<LPCWSTR>(path.utf16());
    info.nShow = SW_SHOWNORMAL;
    return ::ShellExecuteExW(&info) != FALSE;
}

bool QmlHost::copyFilesToClipboard(const QString& path, bool cut) const
{
    if (path.isEmpty()) return false;
    std::wstring list = QDir::toNativeSeparators(path).toStdWString();
    list.push_back(L'\0'); list.push_back(L'\0');
    const SIZE_T bytes = sizeof(DROPFILES) + list.size() * sizeof(wchar_t);
    HGLOBAL drop = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    HGLOBAL effect = ::GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
    if (!drop || !effect) { if (drop) ::GlobalFree(drop); if (effect) ::GlobalFree(effect); return false; }
    if (auto* header = static_cast<DROPFILES*>(::GlobalLock(drop))) {
        header->pFiles = sizeof(DROPFILES); header->fWide = TRUE;
        std::memcpy(reinterpret_cast<char*>(header) + sizeof(DROPFILES), list.c_str(), list.size() * sizeof(wchar_t));
        ::GlobalUnlock(drop);
    }
    if (auto* value = static_cast<DWORD*>(::GlobalLock(effect))) {
        *value = cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY; ::GlobalUnlock(effect);
    }
    HWND owner = window() ? reinterpret_cast<HWND>(window()->winId()) : nullptr;
    if (!::OpenClipboard(owner)) { ::GlobalFree(drop); ::GlobalFree(effect); return false; }
    ::EmptyClipboard();
    const bool ok = ::SetClipboardData(CF_HDROP, drop) != nullptr;
    if (!ok) ::GlobalFree(drop);
    const UINT format = ::RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    if (ok && format && !::SetClipboardData(format, effect)) ::GlobalFree(effect);
    else if (!ok || !format) ::GlobalFree(effect);
    ::CloseClipboard();
    return ok;
}

QVariantMap QmlHost::validateFileActionPath(const QString& source) const
{
    const QString path = cleanPath(QFileInfo(source).canonicalFilePath().isEmpty() ? source : QFileInfo(source).canonicalFilePath());
    if (path.isEmpty() || !QDir::isAbsolutePath(path)) return {{"ok", false}, {"reason", QStringLiteral("路径不是绝对路径")}};
    if (!m_scanService) return {{"ok", false}, {"reason", QStringLiteral("扫描服务不可用")}};
    if (m_scanService->isRunning()) return {{"ok", false}, {"reason", QStringLiteral("扫描进行中，请完成扫描后再操作")}};
    if (!QFileInfo::exists(path)) return {{"ok", false}, {"reason", QStringLiteral("项目已不存在，请重新扫描")}};
    if (protectedPath(path)) return {{"ok", false}, {"reason", QStringLiteral("系统项目、重解析点或非本地固定磁盘受保护")}};
    return {{"ok", true}, {"reason", QString()}, {"path", path}};
}

QVariantMap QmlHost::canModifyPath(const QString& path) const { return validateFileActionPath(path); }

bool QmlHost::openSettingsDialog(QString* error){
    auto* window = qobject_cast<QQuickWindow*>(m_engine.rootObjects().value(0));
    if (!window) {
        *error = QStringLiteral("the window is not available");
        return false;
    }
    auto* dialog = window->findChild<QObject*>(QStringLiteral("scanSettingsDialog"));
    if (!dialog) {
        *error = QStringLiteral("the scan settings dialog is not part of the window");
        return false;
    }
    if (!QMetaObject::invokeMethod(dialog, "open")) {
        *error = QStringLiteral("the scan settings dialog did not open");
        return false;
    }
    return true;
}

bool QmlHost::saveScreenshot(const QString& path)
{
    auto* window = qobject_cast<QQuickWindow*>(m_engine.rootObjects().value(0));
    if (!window) return false;
    const QByteArray visualState = qgetenv("WS_VISUAL_STATE");
    if (m_options.fixtureOnly && !visualState.isEmpty()) {
        const QString state = QString::fromLatin1(visualState);
        if (state == QLatin1String("columns") || state == QLatin1String("suggestions")
            || state == QLatin1String("drives") || state == QLatin1String("resized-columns")
            || state == QLatin1String("address-focus") || state == QLatin1String("dock-tabs")
            || state == QLatin1String("dock-compass") || state == QLatin1String("columns-menu")
            || state == QLatin1String("maximized")
            || state == QLatin1String("dock-maximized")
            || state == QLatin1String("scan-settings-dialog")
            || state == QLatin1String("theme-dialog")
            || state == QLatin1String("file-filter") || state == QLatin1String("extension-highlight")
            || state == QLatin1String("depth-menu") || state == QLatin1String("extension-highlight-dock")
            || state == QLatin1String("context-menu") || state == QLatin1String("delete-confirmation")
            || state == QLatin1String("recycle-confirmation") || state == QLatin1String("recycle-error")
            || state == QLatin1String("preset-menu")) {
            QQmlExpression prepare(m_engine.rootContext(), window,
                                  QStringLiteral("prepareFixtureVisualState('%1')").arg(state));
            prepare.evaluate();
            if (prepare.hasError()) {
                qWarning() << "fixture visual state failed:" << state << prepare.error().toString();
                return false;
            }
            QCoreApplication::processEvents();
            if (state == QLatin1String("context-menu") || state == QLatin1String("delete-confirmation")
                || state == QLatin1String("recycle-confirmation") || state == QLatin1String("recycle-error")
                || state == QLatin1String("preset-menu")
                || state == QLatin1String("drives") || state == QLatin1String("depth-menu")
                || state == QLatin1String("dock-tabs") || state == QLatin1String("extension-highlight-dock")
                || state == QLatin1String("dock-compass") || state == QLatin1String("columns-menu")
                || state == QLatin1String("dock-maximized") || state == QLatin1String("scan-settings-dialog")
                || state == QLatin1String("theme-dialog")) {
                for (int frame = 0; frame < 4; ++frame)
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            }
            if (state == QLatin1String("drives") || state == QLatin1String("depth-menu")) {
                // The ComboBox popup lives in its own transient window
                // (popupType Window); prefer that grab so the open picker is
                // visible in the shot, and fall back to the main window.
                const auto windows = QGuiApplication::allWindows();
                for (QWindow* candidate : windows) {
                    if (candidate == window || !candidate->isVisible()) continue;
                    auto* popupWindow = qobject_cast<QQuickWindow*>(candidate);
                    if (!popupWindow) continue;
                    const QImage popup = popupWindow->grabWindow();
                    if (!popup.isNull() && popup.width() > 60 && popup.height() > 20)
                        return popup.save(path);
                }
            }
        }
        if (state == QLatin1String("columns")) {
            QQmlExpression widen(m_engine.rootContext(), window,
                                 QStringLiteral("columnStore('tree').setWidth('name', 480)"));
            widen.evaluate();
            QCoreApplication::processEvents();
            if (auto* list = window->findChild<QQuickItem*>(QStringLiteral("diskViewList")))
                list->setProperty("contentX", 160);
            QCoreApplication::processEvents();
        }
    }
    // A screenshot aid, next to WS_APPEARANCE: select a node by its display
    // path, so the selected state can be looked at without a pointer.
    if (const QByteArray wanted = qgetenv("WS_SELECT_PATH"); !wanted.isEmpty()) {
        if (auto* model = window->findChild<DiskViewModel*>(QStringLiteral("diskModel"))) {
            const QString wantedPath = QString::fromUtf8(wanted);
            // Open the folders on the way down (the rows only list what is
            // open), then select the node. The root's own name may carry
            // characters a shell mangles, so a path tail is enough.
            QString prefix;
            QString selected;
            bool started = false;
            const QStringList parts = wantedPath.split(QLatin1Char('\\'), Qt::SkipEmptyParts);
            for (const QString& part : parts) {
                prefix = prefix.isEmpty() ? part : prefix + QLatin1Char('\\') + part;
                selected.clear();
                for (int row = 0; row < model->rowCount(); ++row) {
                    const QModelIndex index = model->index(row, 0);
                    if (model->data(index, DiskViewModel::NameRole).toString() != part) continue;
                    const QString rowPath = model->data(index, DiskViewModel::PathRole).toString();
                    if (rowPath != prefix && !rowPath.endsWith(QLatin1Char('\\') + prefix)) continue;
                    selected = model->data(index, DiskViewModel::IdRole).toString();
                    break;
                }
                if (selected.isEmpty()) {
                    // The leading components may be the root's own name, which
                    // is not a row; skip them, but stop once matching has begun.
                    if (started) break;
                    prefix.clear();
                    continue;
                }
                started = true;
                if (part != parts.last() && !model->isExpanded(selected)) model->toggleExpanded(selected);
            }
            if (!selected.isEmpty()) model->select(selected);
            QCoreApplication::processEvents();
        }
    }
    const QString state = QString::fromLatin1(visualState);
    if (m_options.fixtureOnly && (state == QLatin1String("drives")
                                  || state == QLatin1String("depth-menu")
                                  || state == QLatin1String("context-menu")
                                  || state == QLatin1String("delete-confirmation"))) {
        // Qt Quick Controls render Menu/Dialog as a separate popup window, so
        // the main window grab deliberately cannot contain it.
        for (QWindow* candidate : QGuiApplication::allWindows()) {
            if (candidate == window || !candidate->isVisible()) continue;
            auto* popupWindow = qobject_cast<QQuickWindow*>(candidate);
            if (!popupWindow) continue;
            const QImage popup = popupWindow->grabWindow();
            if (!popup.isNull() && popup.width() > 100 && popup.height() > 40) {
                return popup.save(path);
            }
            qWarning() << "fixture popup was not capturable:" << candidate->title()
                       << candidate->size() << popup.size();
        }
    }
    return window->grabWindow().save(path);
}

bool QmlHost::parseArgs(const QStringList& arguments, Options* options, QString* error)
{
    for (int i = 1; i < arguments.size(); ++i) {
        const QString argument = arguments.at(i);
        const auto value = [&](const QString& name) -> QString {
            if (i + 1 >= arguments.size()) {
                *error = QStringLiteral("%1 needs a value").arg(name);
                return {};
            }
            return arguments.at(++i);
        };

        if (argument == QStringLiteral("--help") || argument == QStringLiteral("-h")) {
            options->help = true;
        } else if (argument == QStringLiteral("--qml-dir")) {
            options->qmlDir = value(argument);
        } else if (argument == QStringLiteral("--fixture")) {
            options->fixture = value(argument);
        } else if (argument == QStringLiteral("--scan")) {
            options->scanPath = value(argument);
        } else if (argument == QStringLiteral("--view-mode")) {
            bool ok = false;
            const int mode = value(argument).toInt(&ok);
            if (!ok || (mode != 0 && mode != 1)) {
                *error = QStringLiteral("--view-mode takes 0 (treemap) or 1 (sunburst)");
                return false;
            }
            options->viewMode = mode;
            options->viewModeSet = true;
        } else if (argument == QStringLiteral("--screenshot")) {
            options->screenshotPath = value(argument);
        } else if (argument == QStringLiteral("--delay")) {
            bool ok = false;
            const int delay = value(argument).toInt(&ok);
            if (!ok || delay < 0) {
                *error = QStringLiteral("--delay takes milliseconds");
                return false;
            }
            options->screenshotDelayMs = delay;
        } else if (argument == QStringLiteral("--self-test")) {
            options->selfTest = true;
        } else if (argument == QStringLiteral("--fixture-only")) {
            options->fixtureOnly = true;
        } else if (argument == QStringLiteral("--settings")) {
            options->openSettings = true;
        } else if (argument == QStringLiteral("--settings-window")) {
            options->settingsWindow = true;
        } else if (argument == QStringLiteral("--pause")) {
            options->pauseOnStart = true;
        } else if (argument == QStringLiteral("--hold-window")) {
            options->holdWindow = true;
        } else if (argument == QStringLiteral("--maximize")) {
            const QString group = value(argument);
            if (group != QStringLiteral("tables") && group != QStringLiteral("tree")
                && group != QStringLiteral("files") && group != QStringLiteral("legend")
                && group != QStringLiteral("chart")) {
                *error = QStringLiteral("--maximize takes tree, files, legend, chart or tables");
                return false;
            }
            options->maximizeOnStart = group;
        } else if (argument == QStringLiteral("--file-action")) {
            // --file-action recycle|delete <path>: run the same IFileOperation
            // the dialog runs, then print the result and exit.
            const QString action = value(argument);
            if (action != QStringLiteral("recycle") && action != QStringLiteral("delete")) {
                *error = QStringLiteral("--file-action takes recycle or delete");
                return false;
            }
            options->fileAction = action;
            options->fileActionPath = value(argument);
        } else if (argument == QStringLiteral("--bench-chart")) {
            bool ok = false;
            const int nodes = value(argument).toInt(&ok);
            if (!ok || nodes < 10) {
                *error = QStringLiteral("--bench-chart takes the number of nodes (at least 10)");
                return false;
            }
            options->benchNodes = nodes;
        } else {
            *error = QStringLiteral("unknown option %1").arg(argument);
            return false;
        }

        if (!error->isEmpty()) return false;
    }
    return true;
}

QString QmlHost::usage()
{
    return QStringLiteral(
        "Usage: diskview-qml [options]\n"
        "  --qml-dir <dir>    load Main.qml from <dir> instead of the built-in module\n"
        "  --fixture <file>   disk tree JSON; the built-in fixture is used by default\n"
        "  --scan <path>      scan <path> for real and show the result\n"
        "  --view-mode <0|1>  0 = treemap, 1 = sunburst\n"
        "  --screenshot <png> save a window grab and exit\n"
        "  --delay <ms>       wait before the grab (default 1200)\n"
        "  --settings         open the scan settings dialog on startup\n"
        "  --settings-window  open the settings window instead of the viewer\n"
        "  --pause            start the scan and hold it there\n"
        "  --hold-window      keep a standalone validation window open after scan\n"
        "  --maximize <tree|files|legend|chart|tables>  open with that pane in the fullscreen layer\n"
        "  --bench-chart <n>  build a tree of n nodes and time the chart pipeline\n"
        "  --file-action <recycle|delete> <path>  run the same file operation the\n"
        "                     context menu runs, print the result and exit\n"
        "  --self-test        run the interaction checks and print the verdict\n"
        "  --fixture-only     use built-in data without enumerating mounted volumes\n"
        "  -h, --help         show this help\n");
}
