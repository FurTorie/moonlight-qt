#pragma once

#include "backend/nvapp.h"
#include "backend/nvcomputer.h"

#include <QObject>
#include <QProcess>
#include <QRect>
#include <QVariantList>

#include <vector>

/**
 * Streams several screens of the host at once, each on a screen of this computer.
 *
 * The streaming library handles one connection per process, so this starts one Moonlight per
 * screen and makes them behave as one: they are minimized, restored and closed together.
 * The first screen streams the app. The others are additional monitors of the host, which
 * knows them as screens of this same paired client.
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
        bool started = false;
        bool minimized = false;
    };

    /// Where a screen goes on the host's desktop, relative to an earlier one
    struct Placement {
        int anchor;
        const char* edge;
        const char* alignment;
    };

    static QList<Screen> findScreens();
    static Placement place(const QList<Screen>& screens, int index);

    void launch(int index);
    void handleOutput(int index);
    void handleExit(int index);
    void setMinimized(bool minimized);
    void stop(const QString& error);
    void setRestoreHotkey(bool enabled);

    class HotkeyFilter;

    NvComputer* m_Computer;
    NvApp m_App;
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
void reportMinimized(bool minimized);
/// Measurements for the performance overlay of the other screens
void reportStats(const QByteArray& stats);

/// Asks the group to end. Works at any time, unlike an SDL event.
constexpr int SDL_CODE_MINIMIZE = 120;
constexpr int SDL_CODE_RESTORE = 121;
}
