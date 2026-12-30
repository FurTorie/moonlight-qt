#pragma once

#include "settings/streamingpreferences.h"

#include <QColor>
#include <QImage>
#include <QList>
#include <QMap>
#include <QQuickPaintedItem>
#include <QString>

#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

namespace Overlay {
class OverlayManager;
}

/// What one screen measured during the last seconds. Negative values are unknown.
struct StreamStats {
    double displayedFps = -1;
    double receivedFps = -1;
    double hostMs = -1;
    double networkMs = -1; // Round trip
    double decodeMs = -1;
    double queueMs = -1;
    double renderMs = -1;
    double lostPercent = -1;
    double skippedPercent = -1;
    double megabits = -1;
    int width = 0;
    int height = 0;
    QString codec;

    /// From the capture on the host to this screen
    double totalMs() const;

    QByteArray serialize() const;
    static bool parse(const QByteArray& text, StreamStats& stats);
};

/// Load of this computer, in percent
struct ComputerStats {
    int cpu = -1;
    int gpu = -1;
    int memory = -1;
    int battery = -1;
};

/// Look of the overlay, copied from the preferences
struct StatsStyle {
    int elements = 0;
    bool horizontal = false;
    int fontSize = 20;
    int backgroundOpacity = 50;
    int textOpacity = 100;
    QColor color;
    int maximumWidth = 0; // A bar continues on the next line. 0 is unlimited.

    static StatsStyle fromPreferences(const StreamingPreferences* preferences);
};

/// One column (or row) of the overlay
struct StatsColumn {
    QString title;
    StreamStats stats;
    QList<double> history; // Displayed frame rate, once per second
};

namespace StatsPainter {
QImage paint(const StatsStyle& style, const QList<StatsColumn>& columns, const ComputerStats& computer);

/// Top left corner of an overlay at one of StreamingPreferences::StatsPosition
QPoint place(int position, const QSize& overlay, const QSize& screen, int margin);
}

/**
 * Draws the performance overlay during a stream.
 *
 * It has its own thread, because measuring and drawing would delay the video on the one that
 * receives it. In a group of screens, each one can also show what the others measured.
 */
class StatsOverlay
{
public:
    explicit StatsOverlay(Overlay::OverlayManager& manager);
    ~StatsOverlay();

    /// @param screen name of the QScreen that shows the stream
    /// @param width of that screen, in pixels
    void start(const StreamingPreferences* preferences, const QString& screen, int width);
    void stop();

    /// Whether anyone wants to see new measurements
    bool isWanted();
    void submit(const StreamStats& stats);

    /// From another screen of the group: "<index> <title in base64> <stats>"
    static void receive(const QByteArray& message);

private:
    struct Other {
        StatsColumn column;
        qint64 time;
    };

    void run();

    Overlay::OverlayManager& m_Manager;
    StatsStyle m_Style;
    QString m_Title;
    bool m_ShareStats = false;

    std::mutex m_Lock;
    std::condition_variable m_Changed;
    std::thread m_Thread;
    bool m_Running = false;
    bool m_Pending = false;
    StatsColumn m_Own;
    QMap<int, Other> m_Others;
};

/// The overlay as it will look, for the settings
class StatsPreview : public QQuickPaintedItem
{
    Q_OBJECT
    Q_PROPERTY(int position MEMBER m_Position NOTIFY changed)
    Q_PROPERTY(int screenWidth MEMBER m_ScreenWidth NOTIFY changed)
    /// Shows the overlay alone in its real size, and adapts the implicit height to it
    Q_PROPERTY(bool realSize MEMBER m_RealSize NOTIFY changed)
    Q_PROPERTY(bool severalScreens MEMBER m_SeveralScreens NOTIFY changed)

public:
    explicit StatsPreview(QQuickItem* parent = nullptr);
    void paint(QPainter* painter) override;

protected:
    void geometryChange(const QRectF& newGeometry, const QRectF& oldGeometry) override;

signals:
    void changed();

private:
    int m_Position = 0;
    int m_ScreenWidth = 1280;
    bool m_SeveralScreens = false;
    bool m_RealSize = false;
    QImage m_Image;

    void refresh();
    double pixelRatio() const;
};
