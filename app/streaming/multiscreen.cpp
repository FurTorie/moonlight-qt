#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "multiscreen.h"

#include "backend/identitymanager.h"
#include "backend/nvhttp.h"
#include "path.h"
#include "session.h"
#include "video/statsoverlay.h"
#include "SDL_compat.h"

#include <QAbstractNativeEventFilter>
#include <QCoreApplication>
#include <QDir>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScreen>
#include <QThread>
#include <QThreadPool>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <future>
#include <limits>
#include <thread>

#ifdef Q_OS_WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#endif

#define REQUEST_TIMEOUT_MS 15000
#define EXIT_TIMEOUT_MS 5000

// Opening a screen involves changing the displays of the host, which takes a few seconds
#define START_TIMEOUT_MS 60000
#define MAX_ATTEMPTS 3
#define RETRY_DELAY_MS 1000
// A screen that worked this long gets all its attempts again
#define STABLE_MS 60000

// The app that Vibepollo offers to turn a client into an additional monitor
#define MONITOR_APP "Remote Monitor"

#define MESSAGE_PREFIX "@screen "

#ifdef Q_OS_WIN32
/// Same shortcut as minimizing, to come back from the desktop
class ScreenGroup::HotkeyFilter : public QAbstractNativeEventFilter
{
public:
    static constexpr int ID = 0x4D53;

    explicit HotkeyFilter(ScreenGroup* group) : m_Group(group) {}

    bool nativeEventFilter(const QByteArray&, void* message, qintptr*) override
    {
        const auto msg = static_cast<MSG*>(message);
        if (msg->message == WM_HOTKEY && msg->wParam == ID) {
            m_Group->setMinimized(false);
            return true;
        }
        return false;
    }

private:
    ScreenGroup* m_Group;
};
#else
class ScreenGroup::HotkeyFilter {};
#endif

ScreenGroup::ScreenGroup(NvComputer* computer, NvApp app, QObject* parent)
    : QObject(parent), m_Computer(computer), m_App(app)
{
    connect(this, &ScreenGroup::registered, this, [this](QString error) {
        if (error.isEmpty() && !m_Stopping) {
            launch(0);
        }
        else {
            stop(error);
        }
    });
}

ScreenGroup::~ScreenGroup()
{
    setRestoreHotkey(false);
    for (auto& child : m_Children) {
        if (child.process) {
            // Closing its input ends the stream
            child.process->disconnect(this);
            child.process->closeWriteChannel();
            if (!child.process->waitForFinished(EXIT_TIMEOUT_MS)) {
                child.process->kill();
            }
        }
    }
}

NvApp ScreenGroup::findMonitorApp(const NvComputer* computer)
{
    for (const NvApp& app : computer->appList) {
        // The host adds spaces to sort it while another client uses the desktop
        if (app.name.trimmed() == MONITOR_APP) {
            return app;
        }
    }
    return NvApp();
}

bool ScreenGroup::isSupported(const NvComputer* computer)
{
#ifdef Q_OS_WIN32
    return computer->clientScreensVersion >= 1 && QGuiApplication::screens().count() >= 2 && findMonitorApp(computer).id != 0;
#else
    Q_UNUSED(computer);
    return false;
#endif
}

/// Windows truncates rates such as 59.94 Hz. Streaming at 59 would then skip a picture every second.
static int roundRefreshRate(int rate)
{
    static const int truncated[] = {23, 29, 47, 59, 71, 74, 89, 99, 119, 143, 164, 239};
    return std::find(std::begin(truncated), std::end(truncated), rate) != std::end(truncated) ? rate + 1 : rate;
}

QList<ScreenGroup::Screen> ScreenGroup::findScreens()
{
    QList<Screen> found;
#ifdef Q_OS_WIN32
    const auto screens = QGuiApplication::screens();
    for (const QScreen* screen : screens) {
        // Qt scales the size but not the position, so ask Windows for the real mode
        const POINT corner = {screen->geometry().x(), screen->geometry().y()};
        MONITORINFOEXW info = {};
        info.cbSize = sizeof(info);
        DEVMODEW mode = {};
        mode.dmSize = sizeof(mode);
        if (!GetMonitorInfoW(MonitorFromPoint(corner, MONITOR_DEFAULTTONEAREST), &info) ||
                !EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode)) {
            continue;
        }
        Screen entry = {screen->name(),
                        QRect(mode.dmPosition.x, mode.dmPosition.y, mode.dmPelsWidth, mode.dmPelsHeight),
                        roundRefreshRate((int)mode.dmDisplayFrequency),
                        (info.dwFlags & MONITORINFOF_PRIMARY) != 0};
        if (entry.primary) {
            found.prepend(entry);
        }
        else {
            found.append(entry);
        }
    }
#endif
    return found;
}

QVariantList ScreenGroup::screens() const
{
    QVariantList list;
    const auto found = findScreens();
    for (int i = 0; i < found.count(); i++) {
        const auto& screen = found[i];
        list.append(QVariantMap {
            {"index", i},
            {"name", screen.primary ? tr("%1 (main screen)").arg(StreamingPreferences::screenLabel(screen.name)) : StreamingPreferences::screenLabel(screen.name)},
            {"details", QString("%1 x %2, %3 Hz").arg(screen.geometry.width()).arg(screen.geometry.height()).arg(screen.refreshRate)},
        });
    }
    return list;
}

ScreenGroup::Placement ScreenGroup::place(const QList<Screen>& screens, int index)
{
    const QRect& own = screens[index].geometry;
    Placement best = {0, "right", "center"};
    qint64 bestDistance = std::numeric_limits<qint64>::max();
    for (int anchor = 0; anchor < index; anchor++) {
        const QRect& other = screens[anchor].geometry;
        const struct { const char* edge; int gap; bool sideways; } edges[] = {
            {"left", other.x() - (own.x() + own.width()), true},
            {"right", own.x() - (other.x() + other.width()), true},
            {"above", other.y() - (own.y() + own.height()), false},
            {"below", own.y() - (other.y() + other.height()), false},
        };
        for (const auto& edge : edges) {
            if (edge.gap < 0) {
                continue;
            }
            // How far the screens are from touching along that edge
            const int apart = edge.sideways ?
                        std::max(other.y() - (own.y() + own.height()), own.y() - (other.y() + other.height())) :
                        std::max(other.x() - (own.x() + own.width()), own.x() - (other.x() + other.width()));
            const qint64 distance = (qint64)edge.gap + std::max(apart, 0);
            if (distance >= bestDistance) {
                continue;
            }
            bestDistance = distance;

            const int start = edge.sideways ? own.y() - other.y() : own.x() - other.x();
            const int end = edge.sideways ? (own.y() + own.height()) - (other.y() + other.height()) :
                                            (own.x() + own.width()) - (other.x() + other.width());
            const int center = (start + end) / 2;
            const int closest = std::min({qAbs(start), qAbs(end), qAbs(center)});
            best = {anchor, edge.edge, closest == qAbs(start) ? "start" : closest == qAbs(end) ? "end" : "center"};
        }
    }
    return best;
}

void ScreenGroup::start(QVariantList selected)
{
    const auto available = findScreens();
    for (const auto& index : std::as_const(selected)) {
        if (index.toInt() >= 0 && index.toInt() < available.count()) {
            m_Screens.append(available[index.toInt()]);
        }
    }
    if (m_Screens.isEmpty()) {
        stop(tr("No screen is available"));
        return;
    }
    m_Children.resize(m_Screens.count());

    {
        QReadLocker lock(&m_Computer->lock);
        m_MonitorApp = findMonitorApp(m_Computer);
    }
    if (m_MonitorApp.id == 0 && m_Screens.count() > 1) {
        stop(tr("The host PC does not offer additional screens"));
        return;
    }

    // Settings may only be accessed here, so prepare the requests before leaving this thread
    QStringList requests;
    for (int i = 1; i < m_Screens.count(); i++) {
        const auto placement = place(m_Screens, i);
        requests.append(QString("index=%1&anchor=%2&edge=%3&alignment=%4&cert=%5")
                        .arg(i).arg(placement.anchor).arg(placement.edge, placement.alignment,
                                                          QString::fromLatin1(IdentityManager::getScreenCertificate(i).toHex())));
    }

    QThreadPool::globalInstance()->start([this, requests, computer = m_Computer] {
        QString error;
        try {
            NvHTTP http(computer);
            for (const QString& request : requests) {
                for (int attempt = 1;; attempt++) {
                    try {
                        NvHTTP::verifyResponseStatus(http.openConnectionToString(http.m_BaseUrlHttps, "screens/v1", request, REQUEST_TIMEOUT_MS));
                        break;
                    } catch (const QtNetworkReplyException& e) {
                        // Registering a screen again changes nothing
                        if (attempt == MAX_ATTEMPTS) {
                            throw;
                        }
                        qWarning() << "Registering a screen failed, trying again:" << e.toQString();
                        QThread::msleep(RETRY_DELAY_MS);
                    }
                }
            }
        } catch (const GfeHttpResponseException& e) {
            error = tr("The host PC refused the additional screens: %1").arg(e.toQString());
        } catch (const QtNetworkReplyException& e) {
            error = tr("The host PC did not answer: %1").arg(e.toQString());
        }
        emit registered(error);
    });
}

/// Everything a member needs to connect
QByteArray ScreenGroup::describe(int index) const
{
    const NvApp& app = index == 0 ? m_App : m_MonitorApp;
    QReadLocker lock(&m_Computer->lock);
    const QJsonObject target = {
        {"address", m_Computer->activeAddress.address()},
        {"port", m_Computer->activeAddress.port()},
        {"httpsPort", m_Computer->activeHttpsPort},
        {"certificate", QString::fromLatin1(m_Computer->serverCert.toPem())},
        {"uuid", m_Computer->uuid},
        {"name", m_Computer->name},
        {"appId", app.id},
        {"appName", app.name.trimmed()},
        {"appHdr", app.hdrSupported},
    };
    return QJsonDocument(target).toJson(QJsonDocument::Compact).toBase64();
}

void ScreenGroup::launch(int index)
{
    const auto& screen = m_Screens[index];
    auto& child = m_Children[index];
    child.launched = true;
    child.started = false;
    child.minimized = false;
    child.error.clear();
    child.attempts++;

    QStringList arguments = {
        "stream", m_Computer->uuid, index == 0 ? m_App.name : m_MonitorApp.name.trimmed(),
        "--screen-group-member", QString::number(index),
        "--screen-position", QString("%1,%2").arg(screen.geometry.x()).arg(screen.geometry.y()),
        "--resolution", QString("%1x%2").arg(screen.geometry.width()).arg(screen.geometry.height()),
        "--fps", QString::number(qBound(30, screen.refreshRate, 480)),
        "--display-mode", "borderless",
        // Lets the cursor move from one screen to another
        "--absolute-mouse",
    };

    auto process = new QProcess(this);
    child.process = process;
    process->setProcessChannelMode(QProcess::SeparateChannels);
    // Members log to their error output instead of a file
    process->setStandardErrorFile(Path::getLogDir() + QString("/Moonlight-screen%1.log").arg(index + 1),
                                  child.attempts > 1 ? QIODevice::Append : QIODevice::Truncate);
    process->setWorkingDirectory(QDir::currentPath());
    connect(process, &QProcess::readyReadStandardOutput, this, [this, index] { handleOutput(index); });
    connect(process, &QProcess::finished, this, [this, index] { handleExit(index); });
    connect(process, &QProcess::errorOccurred, this, [this, index](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            handleExit(index);
        }
    });
    // Tied to the process, so it never reaches the next attempt
    QTimer::singleShot(START_TIMEOUT_MS, process, [this, index, process] {
        auto& child = m_Children[index];
        if (child.process == process && !child.started) {
            child.error = tr("The screen took too long to open");
            process->kill();
        }
    });
    qInfo() << "Starting screen" << index << screen.name << screen.geometry << screen.refreshRate << "attempt" << child.attempts;
    process->start(QCoreApplication::applicationFilePath(), arguments);
    process->write("open " + describe(index) + '\n');
}

/// Additional monitors join a desktop that is already visible, one after the other
void ScreenGroup::launchNext(int index)
{
    if (m_Stopping) {
        return;
    }
    if (index + 1 >= m_Screens.count()) {
        emit started();
    }
    else if (!m_Children[index + 1].launched) {
        launch(index + 1);
    }
}

void ScreenGroup::handleOutput(int index)
{
    auto& child = m_Children[index];
    while (child.process->canReadLine()) {
        const auto line = child.process->readLine().trimmed();
        if (!line.startsWith(MESSAGE_PREFIX)) {
            continue;
        }
        const auto message = line.mid(sizeof(MESSAGE_PREFIX) - 1);
        if (message.startsWith("stats ")) {
            const QByteArray command = "stats " + QByteArray::number(index) + message.mid(5) + '\n';
            for (int other = 0; other < (int)m_Children.size(); other++) {
                if (other != index && m_Children[other].started && m_Children[other].process) {
                    m_Children[other].process->write(command);
                }
            }
            continue;
        }
        if (message.startsWith("failed ")) {
            child.error = QString::fromUtf8(QByteArray::fromBase64(message.mid(7)));
            continue;
        }
        qInfo() << "Screen" << index << message;
        if (message == "started" && !child.started) {
            child.started = true;
            child.uptime.start();
            if (m_Minimized) {
                child.process->write("minimize\n");
            }
            launchNext(index);
        }
        else if (message == "minimized" || message == "restored") {
            child.minimized = message == "minimized";
            setMinimized(child.minimized);
        }
    }
}

void ScreenGroup::setMinimized(bool minimized)
{
    if (m_Minimized != minimized) {
        m_Minimized = minimized;
        setRestoreHotkey(minimized);
        for (auto& child : m_Children) {
            if (child.process && child.minimized != minimized) {
                child.process->write(minimized ? "minimize\n" : "restore\n");
            }
        }
    }
}

void ScreenGroup::setRestoreHotkey(bool enabled)
{
#ifdef Q_OS_WIN32
    if (enabled == (m_HotkeyFilter != nullptr)) {
        return;
    }
    if (enabled) {
        m_HotkeyFilter = new HotkeyFilter(this);
        QCoreApplication::instance()->installNativeEventFilter(m_HotkeyFilter);
        if (!RegisterHotKey(nullptr, HotkeyFilter::ID, MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, 'D')) {
            qWarning() << "Unable to register the restore shortcut:" << GetLastError();
        }
    }
    else {
        UnregisterHotKey(nullptr, HotkeyFilter::ID);
        QCoreApplication::instance()->removeNativeEventFilter(m_HotkeyFilter);
        delete m_HotkeyFilter;
        m_HotkeyFilter = nullptr;
    }
#else
    Q_UNUSED(enabled);
#endif
}

void ScreenGroup::handleExit(int index)
{
    auto& child = m_Children[index];
    if (!child.process) {
        return;
    }
    // Its last words may explain why
    handleOutput(index);
    const bool crashed = child.process->error() == QProcess::FailedToStart || child.process->exitStatus() == QProcess::CrashExit;
    qInfo() << "Screen" << index << "ended:" << child.process->exitCode() << (crashed ? child.process->errorString() : QString()) << child.error;
    child.process->deleteLater();
    child.process = nullptr;

    // The user can end the stream from any screen
    if (m_Stopping || (child.started && !crashed && child.error.isEmpty())) {
        stop(QString());
        return;
    }

    if (child.error.isEmpty()) {
        child.error = tr("Moonlight stopped unexpectedly");
    }
    if (index == 0 && child.started) {
        // The others are part of its desktop
        stop(child.error);
        return;
    }
    if (child.started && child.uptime.elapsed() > STABLE_MS) {
        child.attempts = 0;
    }
    if (child.attempts < MAX_ATTEMPTS) {
        QTimer::singleShot(RETRY_DELAY_MS * (child.attempts + 1), this, [this, index] {
            if (!m_Stopping) {
                launch(index);
            }
        });
        return;
    }
    if (index == 0) {
        stop(child.error);
        return;
    }

    // Keep the screens that work, and say why this one is missing
    if (m_Children[0].process) {
        m_Children[0].process->write("message " + tr("Screen %1 could not be opened: %2").arg(index + 1).arg(child.error).toUtf8().toBase64() + '\n');
    }
    launchNext(index);
}

void ScreenGroup::stop(const QString& error)
{
    if (!error.isEmpty()) {
        m_Error = error;
    }

    bool running = false;
    for (auto& child : m_Children) {
        if (child.process) {
            running = true;
            if (!m_Stopping) {
                child.process->write("quit\n");
                // A member that hangs must not keep the others from ending
                QTimer::singleShot(EXIT_TIMEOUT_MS * 2, child.process, &QProcess::kill);
            }
        }
    }
    m_Stopping = true;
    if (!running) {
        setRestoreHotkey(false);
        emit finished(m_Error);
    }
}

namespace ScreenGroupMember {
static std::atomic<bool> s_Active;

/// What the group asked to stream. Empty if it ended first.
static std::promise<QByteArray> s_Target;

static void report(const char* message)
{
    if (s_Active) {
        const QByteArray line = QByteArray(MESSAGE_PREFIX) + message + "\n";
#ifdef Q_OS_WIN32
        // The C runtime may have been redirected to a console
        DWORD written;
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line.constData(), (DWORD)line.size(), &written, nullptr);
#endif
    }
}

static void pushEvent(Uint32 type, int code, void* data = nullptr)
{
    SDL_Event event = {};
    event.type = type;
    if (type == SDL_USEREVENT) {
        event.user.code = code;
        event.user.data1 = data;
    }
    SDL_PushEvent(&event);
}

bool isActive()
{
    return s_Active;
}

void start()
{
    s_Active = true;
#ifdef Q_OS_WIN32
    std::thread([input = GetStdHandle(STD_INPUT_HANDLE)] {
        QByteArray pending;
        bool opened = false;
        char buffer[1024];
        DWORD count;
        // Fails when the group ends, even if it crashes
        while (ReadFile(input, buffer, sizeof(buffer), &count, nullptr) && count > 0) {
            pending.append(buffer, (int)count);
            for (int end; (end = pending.indexOf('\n')) >= 0; pending.remove(0, end + 1)) {
                const auto command = pending.left(end).trimmed();
                if (command.startsWith("open ")) {
                    if (!opened) {
                        opened = true;
                        s_Target.set_value(QByteArray::fromBase64(command.mid(5)));
                    }
                }
                else if (command.startsWith("message ")) {
                    pushEvent(SDL_USEREVENT, SDL_CODE_MESSAGE, new QString(QString::fromUtf8(QByteArray::fromBase64(command.mid(8)))));
                }
                else if (command == "minimize") {
                    pushEvent(SDL_USEREVENT, SDL_CODE_MINIMIZE);
                }
                else if (command == "restore") {
                    pushEvent(SDL_USEREVENT, SDL_CODE_RESTORE);
                }
                else if (command.startsWith("stats ")) {
                    StatsOverlay::receive(command.mid(6));
                }
                else if (command == "quit") {
                    goto Quit;
                }
            }
        }
    Quit:
        if (!opened) {
            s_Target.set_value(QByteArray());
        }
        // Ends the stream, then the program. Without a stream, only the second one matters.
        pushEvent(SDL_QUIT, 0);
        QMetaObject::invokeMethod(QCoreApplication::instance(), &QCoreApplication::quit, Qt::QueuedConnection);
    }).detach();
#endif
}

void reportStarted()
{
    report("started");
}

void reportFailed(const QString& error)
{
    report(("failed " + error.toUtf8().toBase64()).constData());
}

void reportStats(const QByteArray& stats)
{
    report(("stats " + stats).constData());
}

void reportMinimized(bool minimized)
{
    report(minimized ? "minimized" : "restored");
}

Launcher::Launcher(StreamingPreferences* preferences, QObject* parent)
    : QObject(parent), m_Preferences(preferences)
{
    connect(this, &Launcher::prepared, this, [this](const QString& error) {
        if (error.isEmpty()) {
            emit sessionCreated(m_App.name, new Session(m_Computer.get(), m_App, m_Preferences));
        }
        else {
            fail(error);
        }
    });
}

Launcher::~Launcher() {}

void Launcher::execute()
{
    QThreadPool::globalInstance()->start([this] {
        const auto target = QJsonDocument::fromJson(s_Target.get_future().get()).object();
        if (target.isEmpty()) {
            // The group is already ending
            return;
        }

        m_App.id = target["appId"].toInt();
        m_App.name = target["appName"].toString();
        m_App.hdrSupported = target["appHdr"].toBool();

        QString error;
        try {
            NvHTTP http(NvAddress(target["address"].toString(), (uint16_t)target["port"].toInt()),
                        (uint16_t)target["httpsPort"].toInt(),
                        QSslCertificate(target["certificate"].toString().toLatin1()),
                        true);
            m_Computer = std::make_unique<NvComputer>(http, http.getServerInfo(NvHTTP::NVLL_ERROR));
            m_Computer->name = target["name"].toString();
            if (m_Computer->uuid != target["uuid"].toString()) {
                error = tr("Another PC answered instead of %1").arg(m_Computer->name);
            }
            else if (m_Computer->pairState != NvComputer::PS_PAIRED) {
                error = tr("%1 does not recognize this screen").arg(m_Computer->name);
            }
            else if (m_Computer->currentGameId != 0 && m_Computer->currentGameId != m_App.id) {
                error = tr("Another app is running on %1").arg(m_Computer->name);
            }
        } catch (const GfeHttpResponseException& e) {
            error = e.toQString();
        } catch (const QtNetworkReplyException& e) {
            error = e.toQString();
        }
        emit prepared(error);
    });
}

void Launcher::fail(const QString& error)
{
    qWarning() << "This screen failed:" << error;
    reportFailed(error);
    QCoreApplication::quit();
}
}
