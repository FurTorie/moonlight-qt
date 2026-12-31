#pragma once

#include "backend/nvapp.h"
#include "backend/nvcomputer.h"

#include <QElapsedTimer>
#include <QObject>
#include <QProcess>
#include <QRect>
#include <QVariantList>

#include <memory>
#include <vector>

class Session;
class StreamingPreferences;

/**
 * Streams several screens of the host at once, each on a screen of this computer.
 *
 * The streaming library handles one connection per process, so this starts one Moonlight per
 * screen and makes them behave as one: they are minimized, restored and closed together.
 * The first screen streams the app. The others are additional monitors of the host, which
 * knows them as screens of this same paired client.
 *
 * Only this object knows the host: each member is told where to connect and what to stream.
 * The host describes itself differently to each screen, so members must neither look for
 * the app themselves nor touch the saved list of hosts. A member that fails is started again.
 */
class ScreenGroup : public QObject
{
    Q_OBJECT

public:
    ScreenGroup(NvComputer* computer, NvApp app, QObject* parent = nullptr);
    ~ScreenGroup();

    /// Local screens, the primary one first. Each has "name", "details" and "index".
    Q_INVOKABLE QVariantList screens() const;

    /// @param selected indexes from screens()
    Q_INVOKABLE void start(QVariantList selected);

    static bool isSupported(const NvComputer* computer);

signals:
    /// All screens are visible
    void started();

    /// @param error empty if the user ended the stream
    void finished(QString error);

    // Internal: the host answered from a worker thread
    void registered(QString error);

private:
    struct Screen {
        QString name;
        QRect geometry; // Physical pixels
        int refreshRate;
        bool primary;
    };

    struct Child {
        QProcess* process = nullptr;
        bool launched = false; // At least once
        bool started = false;
        bool minimized = false;
        int attempts = 0;
        QElapsedTimer uptime;
        QString error;
    };

    /// Where a screen goes on the host's desktop, relative to an earlier one
    struct Placement {
        int anchor;
        const char* edge;
        const char* alignment;
    };

    static QList<Screen> findScreens();
    static Placement place(const QList<Screen>& screens, int index);

    static NvApp findMonitorApp(const NvComputer* computer);

    QByteArray describe(int index) const;
    void launch(int index);
    void launchNext(int index);
    void handleOutput(int index);
    void handleExit(int index);
    void setMinimized(bool minimized);
    void stop(const QString& error);
    void setRestoreHotkey(bool enabled);

    class HotkeyFilter;

    NvComputer* m_Computer;
    NvApp m_App;
    NvApp m_MonitorApp;
    QList<Screen> m_Screens;
    std::vector<Child> m_Children;
    HotkeyFilter* m_HotkeyFilter = nullptr;
    bool m_Minimized = false;
    bool m_Stopping = false;
    QString m_Error;
};

/// The other end, inside the Moonlight of each screen. Does nothing in a normal Moonlight.
namespace ScreenGroupMember {
/// Starts following the group. Commands arrive as SDL_USEREVENT with the codes below.
void start();
bool isActive();

void reportStarted();
/// The group decides whether to try again and tells the user
void reportFailed(const QString& error);
void reportMinimized(bool minimized);
/// Measurements for the performance overlay of the other screens
void reportStats(const QByteArray& stats);

constexpr int SDL_CODE_MINIMIZE = 120;
constexpr int SDL_CODE_RESTORE = 121;
constexpr int SDL_CODE_MESSAGE = 122; // data1 is a QString* to delete

/// Prepares the session that the group asked for
class Launcher : public QObject
{
    Q_OBJECT

public:
    explicit Launcher(StreamingPreferences* preferences, QObject* parent = nullptr);
    ~Launcher();

    Q_INVOKABLE void execute();
    Q_INVOKABLE void fail(const QString& error);

signals:
    void sessionCreated(QString appName, Session* session);

    // Internal: a worker thread contacted the host
    void prepared(QString error);

private:
    StreamingPreferences* m_Preferences;
    std::unique_ptr<NvComputer> m_Computer;
    NvApp m_App;
};
}
