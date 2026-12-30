#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "statsoverlay.h"
#include "overlaymanager.h"
#include "streaming/multiscreen.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QFontMetrics>
#include <QPainter>
#include <QPainterPath>
#include <QQuickWindow>
#include <QTime>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#ifdef Q_OS_WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <Pdh.h>
#include <PdhMsg.h>
#endif

#define HISTORY_SECONDS 60
#define OTHER_SCREEN_TIMEOUT_MS 4000
#define SCREEN_MARGIN 8

using Prefs = StreamingPreferences;

static std::mutex s_InstanceLock;
static StatsOverlay* s_Instance;

double StreamStats::totalMs() const
{
    if (decodeMs < 0) {
        return -1;
    }
    double total = 0;
    for (const double part : {hostMs, networkMs / 2, decodeMs, queueMs, renderMs}) {
        total += std::max(part, 0.0);
    }
    return total;
}

QByteArray StreamStats::serialize() const
{
    QByteArrayList fields;
    for (const double value : {displayedFps, receivedFps, hostMs, networkMs, decodeMs, queueMs, renderMs,
                               lostPercent, skippedPercent, megabits, (double)width, (double)height}) {
        fields.append(QByteArray::number(value, 'f', 2));
    }
    fields.append(codec.toLatin1().toBase64());
    return fields.join(',');
}

bool StreamStats::parse(const QByteArray& text, StreamStats& stats)
{
    const auto fields = text.split(',');
    if (fields.count() != 13) {
        return false;
    }
    double* const targets[] = {&stats.displayedFps, &stats.receivedFps, &stats.hostMs, &stats.networkMs, &stats.decodeMs,
                               &stats.queueMs, &stats.renderMs, &stats.lostPercent, &stats.skippedPercent, &stats.megabits};
    bool ok = true;
    for (int i = 0; i < 10 && ok; i++) {
        *targets[i] = fields[i].toDouble(&ok);
    }
    stats.width = (int)fields[10].toDouble();
    stats.height = (int)fields[11].toDouble();
    stats.codec = QString::fromLatin1(QByteArray::fromBase64(fields[12]));
    return ok;
}

StatsStyle StatsStyle::fromPreferences(const StreamingPreferences* preferences)
{
    StatsStyle style;
    style.elements = preferences->statsElements;
    style.horizontal = preferences->statsHorizontal;
    style.fontSize = qBound(10, preferences->statsFontSize, 60);
    style.backgroundOpacity = qBound(0, preferences->statsBackgroundOpacity, 100);
    style.textOpacity = qBound(10, preferences->statsTextOpacity, 100);
    style.color = QColor(preferences->statsColor);
    if (!style.color.isValid()) {
        style.color = Qt::white;
    }
    return style;
}

namespace {
QString text(const char* source)
{
    return QCoreApplication::translate("StatsOverlay", source);
}

QString milliseconds(double value)
{
    return value < 0 ? QString() : QString("%1 ms").arg(value, 0, 'f', value < 10 ? 1 : 0);
}

QString percent(double value, int decimals = 0)
{
    return value < 0 ? QString() : QString("%1 %").arg(value, 0, 'f', decimals);
}

struct Row {
    QString label;
    QStringList values; // One per screen, or a single one for this computer
    bool graph = false;
    bool perScreen = true;
};

QList<Row> makeRows(const StatsStyle& style, const QList<StatsColumn>& columns, const ComputerStats& computer)
{
    QList<Row> rows;
    const auto add = [&](int element, const char* label, auto value) {
        if (!(style.elements & element)) {
            return;
        }
        Row row;
        row.label = text(label);
        bool known = false;
        for (const auto& column : columns) {
            const QString shown = value(column.stats);
            known |= !shown.isEmpty();
            row.values.append(shown.isEmpty() ? QStringLiteral("-") : shown);
        }
        if (known) {
            rows.append(row);
        }
    };
    const auto addComputer = [&](int element, const char* label, const QString& value) {
        if ((style.elements & element) && !value.isEmpty()) {
            Row row;
            row.label = text(label);
            row.values.append(value);
            row.perScreen = false;
            rows.append(row);
        }
    };

    add(Prefs::SE_FPS, QT_TRANSLATE_NOOP("StatsOverlay", "FPS"), [](const StreamStats& s) {
        return s.displayedFps < 0 ? QString() : QString::number(qRound(s.displayedFps)); });
    if (style.elements & Prefs::SE_GRAPH) {
        Row row;
        row.graph = true;
        rows.append(row);
    }
    add(Prefs::SE_RECEIVED, QT_TRANSLATE_NOOP("StatsOverlay", "Received"), [](const StreamStats& s) {
        return s.receivedFps < 0 ? QString() : QString("%1 FPS").arg(qRound(s.receivedFps)); });
    add(Prefs::SE_LATENCY, QT_TRANSLATE_NOOP("StatsOverlay", "Latency"), [](const StreamStats& s) { return milliseconds(s.totalMs()); });
    add(Prefs::SE_HOST, QT_TRANSLATE_NOOP("StatsOverlay", "Host PC"), [](const StreamStats& s) { return milliseconds(s.hostMs); });
    add(Prefs::SE_NETWORK, QT_TRANSLATE_NOOP("StatsOverlay", "Network"), [](const StreamStats& s) { return milliseconds(s.networkMs); });
    add(Prefs::SE_DECODE, QT_TRANSLATE_NOOP("StatsOverlay", "Decoding"), [](const StreamStats& s) { return milliseconds(s.decodeMs); });
    add(Prefs::SE_QUEUE, QT_TRANSLATE_NOOP("StatsOverlay", "Queue"), [](const StreamStats& s) { return milliseconds(s.queueMs); });
    add(Prefs::SE_RENDER, QT_TRANSLATE_NOOP("StatsOverlay", "Display"), [](const StreamStats& s) { return milliseconds(s.renderMs); });
    add(Prefs::SE_LOST, QT_TRANSLATE_NOOP("StatsOverlay", "Lost"), [](const StreamStats& s) { return percent(s.lostPercent, 1); });
    add(Prefs::SE_SKIPPED, QT_TRANSLATE_NOOP("StatsOverlay", "Skipped"), [](const StreamStats& s) { return percent(s.skippedPercent, 1); });
    add(Prefs::SE_BITRATE, QT_TRANSLATE_NOOP("StatsOverlay", "Bitrate"), [](const StreamStats& s) {
        return s.megabits < 0 ? QString() : QString("%1 Mbps").arg(s.megabits, 0, 'f', s.megabits < 10 ? 1 : 0); });
    add(Prefs::SE_RESOLUTION, QT_TRANSLATE_NOOP("StatsOverlay", "Picture"), [](const StreamStats& s) {
        return s.width <= 0 ? QString() : QString("%1x%2").arg(s.width).arg(s.height); });
    add(Prefs::SE_CODEC, QT_TRANSLATE_NOOP("StatsOverlay", "Codec"), [](const StreamStats& s) { return s.codec; });
    addComputer(Prefs::SE_CPU, QT_TRANSLATE_NOOP("StatsOverlay", "CPU"), percent(computer.cpu));
    addComputer(Prefs::SE_GPU, QT_TRANSLATE_NOOP("StatsOverlay", "GPU"), percent(computer.gpu));
    addComputer(Prefs::SE_MEMORY, QT_TRANSLATE_NOOP("StatsOverlay", "RAM"), percent(computer.memory));
    addComputer(Prefs::SE_BATTERY, QT_TRANSLATE_NOOP("StatsOverlay", "Battery"), percent(computer.battery));
    addComputer(Prefs::SE_CLOCK, QT_TRANSLATE_NOOP("StatsOverlay", "Time"), QTime::currentTime().toString("HH:mm"));
    return rows;
}

void drawText(QPainter& painter, const QRect& area, int alignment, const QString& string, const QColor& color, int shadow)
{
    // Keeps the text readable on a bright picture without a background
    painter.setPen(QColor(0, 0, 0, 200));
    painter.drawText(area.translated(shadow, shadow), alignment, string);
    painter.setPen(color);
    painter.drawText(area, alignment, string);
}

void drawGraph(QPainter& painter, const QRect& area, const QList<double>& history, const QColor& color, qreal thickness)
{
    painter.fillRect(area, QColor(255, 255, 255, 28));
    if (history.count() < 2) {
        return;
    }
    const double highest = std::max(*std::max_element(history.begin(), history.end()) * 1.15, 10.0);
    const double step = (double)area.width() / (HISTORY_SECONDS - 1);
    QPolygonF line;
    for (int i = 0; i < history.count(); i++) {
        line.append(QPointF(area.right() - (history.count() - 1 - i) * step,
                            area.bottom() - std::max(history[i], 0.0) / highest * area.height()));
    }
    painter.setPen(QPen(color, thickness));
    painter.drawPolyline(line);
}
}

QImage StatsPainter::paint(const StatsStyle& style, const QList<StatsColumn>& columns, const ComputerStats& computer)
{
    const auto rows = makeRows(style, columns, computer);
    if (rows.isEmpty() || columns.isEmpty()) {
        return QImage();
    }

    QFont font("Segoe UI");
    font.setPixelSize(style.fontSize);
    font.setWeight(QFont::DemiBold);
    const QFontMetrics metrics(font);
    const int lineHeight = metrics.height();
    const int padding = style.fontSize / 2;
    const int gap = style.fontSize * 3 / 4;
    const int shadow = std::max(1, style.fontSize / 16);
    const int graphWidth = style.fontSize * 6;
    const bool titles = columns.count() > 1;

    // Both layouts are measured first, then drawn with the same steps
    struct Item { QRect area; int alignment; QString string; QColor color; const QList<double>* graph; };
    QList<Item> items;
    const QColor valueColor = Qt::white;
    int width = 0;
    int height = padding;

    if (style.horizontal) {
        const int right = style.maximumWidth > 0 ? style.maximumWidth - padding : std::numeric_limits<int>::max();
        for (int c = 0; c < columns.count(); c++) {
            int x = padding;
            int start = padding;
            // Moves to the next line if the bar would leave the screen
            const auto reserve = [&](int needed) {
                if (x > start && x + needed > right) {
                    x = start;
                    height += lineHeight;
                }
            };
            if (titles) {
                int titleWidth = 0;
                for (const auto& column : columns) {
                    titleWidth = std::max(titleWidth, metrics.horizontalAdvance(column.title));
                }
                items.append({QRect(x, height, titleWidth, lineHeight), Qt::AlignLeft, columns[c].title, valueColor, nullptr});
                x += titleWidth + gap;
                start = x;
            }
            for (const auto& row : rows) {
                if (row.graph) {
                    reserve(graphWidth);
                    items.append({QRect(x, height + lineHeight / 6, graphWidth, lineHeight * 2 / 3), 0, QString(), style.color, &columns[c].history});
                    x += graphWidth + gap;
                    width = std::max(width, x);
                    continue;
                }
                if (!row.perScreen && c > 0) {
                    continue;
                }
                // Reserving the widest value keeps the bar from moving with every change
                const QString value = row.values[c];
                int valueWidth = metrics.horizontalAdvance(value);
                for (const auto& other : row.values) {
                    valueWidth = std::max(valueWidth, metrics.horizontalAdvance(other));
                }
                const int labelWidth = metrics.horizontalAdvance(row.label);
                reserve(labelWidth + style.fontSize / 3 + valueWidth);
                items.append({QRect(x, height, labelWidth, lineHeight), Qt::AlignLeft, row.label, style.color, nullptr});
                x += labelWidth + style.fontSize / 3;
                items.append({QRect(x, height, valueWidth, lineHeight), Qt::AlignRight, value, valueColor, nullptr});
                x += valueWidth + gap;
                width = std::max(width, x);
            }
            height += lineHeight;
        }
        width += padding - gap;
    }
    else {
        int labelWidth = 0;
        QList<int> widths(columns.count(), style.fontSize * 3);
        for (const auto& row : rows) {
            labelWidth = std::max(labelWidth, metrics.horizontalAdvance(row.label));
            for (int c = 0; c < row.values.count(); c++) {
                widths[c] = std::max(widths[c], metrics.horizontalAdvance(row.values[c]));
            }
        }
        if (titles) {
            for (int c = 0; c < columns.count(); c++) {
                widths[c] = std::max(widths[c], metrics.horizontalAdvance(columns[c].title));
            }
        }
        const auto columnX = [&](int c) {
            int x = padding + labelWidth + gap;
            for (int i = 0; i < c; i++) {
                x += widths[i] + gap;
            }
            return x;
        };
        width = columnX((int)columns.count()) - gap + padding;
        if (titles) {
            for (int c = 0; c < columns.count(); c++) {
                items.append({QRect(columnX(c), height, widths[c], lineHeight), Qt::AlignRight, columns[c].title, valueColor, nullptr});
            }
            height += lineHeight;
        }
        for (const auto& row : rows) {
            if (row.graph) {
                const int graphHeight = lineHeight * 3 / 2;
                for (int c = 0; c < columns.count(); c++) {
                    const int x = titles ? columnX(c) : padding;
                    items.append({QRect(x, height + 2, titles ? widths[c] : width - 2 * padding, graphHeight), 0, QString(), style.color, &columns[c].history});
                }
                height += graphHeight + 6;
                continue;
            }
            items.append({QRect(padding, height, labelWidth, lineHeight), Qt::AlignLeft, row.label, style.color, nullptr});
            for (int c = 0; c < row.values.count(); c++) {
                items.append({QRect(columnX(c), height, widths[c], lineHeight), Qt::AlignRight, row.values[c], valueColor, nullptr});
            }
            height += lineHeight;
        }
    }
    height += padding;

    QImage image(width, height, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    if (style.backgroundOpacity > 0) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(12, 14, 18, style.backgroundOpacity * 255 / 100));
        painter.drawRoundedRect(QRectF(0, 0, width, height), style.fontSize / 3.0, style.fontSize / 3.0);
    }
    painter.setOpacity(style.textOpacity / 100.0);
    painter.setFont(font);
    for (const auto& item : items) {
        if (item.graph) {
            drawGraph(painter, item.area, *item.graph, item.color, std::max(1.5, style.fontSize / 12.0));
        }
        else {
            drawText(painter, item.area, item.alignment | Qt::AlignVCenter | Qt::TextDontClip, item.string, item.color, shadow);
        }
    }
    painter.end();
    return image;
}

QPoint StatsPainter::place(int position, const QSize& overlay, const QSize& screen, int margin)
{
    const int column = position % 3;
    const int freeWidth = screen.width() - overlay.width();
    const int freeHeight = screen.height() - overlay.height();
    const int x = column == 0 ? margin : column == 1 ? freeWidth / 2 : freeWidth - margin;
    const int y = position < Prefs::SP_BOTTOM_LEFT ? margin : freeHeight - margin;
    return QPoint(std::max(x, 0), std::max(y, 0));
}

namespace {
class ComputerMonitor
{
public:
    ComputerMonitor(int elements) : m_Elements(elements)
    {
#ifdef Q_OS_WIN32
        if ((m_Elements & Prefs::SE_GPU) && PdhOpenQueryW(nullptr, 0, &m_Query) == ERROR_SUCCESS) {
            if (PdhAddEnglishCounterW(m_Query, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &m_Gpu) != ERROR_SUCCESS) {
                m_Gpu = nullptr;
            }
            PdhCollectQueryData(m_Query);
        }
#endif
    }

    ~ComputerMonitor()
    {
#ifdef Q_OS_WIN32
        if (m_Query) {
            PdhCloseQuery(m_Query);
        }
#endif
    }

    ComputerStats measure()
    {
        ComputerStats stats;
#ifdef Q_OS_WIN32
        if (m_Elements & Prefs::SE_CPU) {
            FILETIME idleTime, kernelTime, userTime;
            if (GetSystemTimes(&idleTime, &kernelTime, &userTime)) {
                const auto count = [](const FILETIME& time) { return ((quint64)time.dwHighDateTime << 32) | time.dwLowDateTime; };
                const quint64 idle = count(idleTime);
                const quint64 total = count(kernelTime) + count(userTime); // The kernel time includes the idle time
                if (m_LastTotal && total > m_LastTotal) {
                    stats.cpu = qBound(0, (int)(100 - (idle - m_LastIdle) * 100 / (total - m_LastTotal)), 100);
                }
                m_LastIdle = idle;
                m_LastTotal = total;
            }
        }
        if (m_Elements & Prefs::SE_MEMORY) {
            MEMORYSTATUSEX memory = {};
            memory.dwLength = sizeof(memory);
            if (GlobalMemoryStatusEx(&memory)) {
                stats.memory = (int)memory.dwMemoryLoad;
            }
        }
        if (m_Elements & Prefs::SE_BATTERY) {
            SYSTEM_POWER_STATUS power;
            if (GetSystemPowerStatus(&power) && power.BatteryLifePercent <= 100) {
                stats.battery = power.BatteryLifePercent;
            }
        }
        if (m_Gpu && PdhCollectQueryData(m_Query) == ERROR_SUCCESS) {
            stats.gpu = measureGpu();
        }
#endif
        return stats;
    }

private:
#ifdef Q_OS_WIN32
    /// Every program has its own counters on every GPU. Shows the busiest GPU.
    int measureGpu()
    {
        DWORD size = 0;
        DWORD count = 0;
        if (PdhGetFormattedCounterArrayW(m_Gpu, PDH_FMT_DOUBLE, &size, &count, nullptr) != (PDH_STATUS)PDH_MORE_DATA) {
            return -1;
        }
        std::vector<quint64> buffer(size / sizeof(quint64) + 1);
        const auto items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
        if (PdhGetFormattedCounterArrayW(m_Gpu, PDH_FMT_DOUBLE, &size, &count, items) != ERROR_SUCCESS) {
            return -1;
        }
        QMap<QString, double> load;
        for (DWORD i = 0; i < count; i++) {
            if (items[i].FmtValue.CStatus == ERROR_SUCCESS || items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA) {
                // pid_1234_luid_0x00000000_0x0000D3F5_phys_0_eng_0_engtype_3D
                const QString name = QString::fromWCharArray(items[i].szName);
                load[name.section("luid_", 1).section("_eng_", 0, 0)] += items[i].FmtValue.doubleValue;
            }
        }
        double busiest = 0;
        for (const double value : std::as_const(load)) {
            busiest = std::max(busiest, value);
        }
        return qBound(0, qRound(busiest), 100);
    }

    PDH_HQUERY m_Query = nullptr;
    PDH_HCOUNTER m_Gpu = nullptr;
    quint64 m_LastIdle = 0;
    quint64 m_LastTotal = 0;
#endif
    int m_Elements;
};
}

StatsOverlay::StatsOverlay(Overlay::OverlayManager& manager) : m_Manager(manager) {}

StatsOverlay::~StatsOverlay()
{
    stop();
}

void StatsOverlay::start(const StreamingPreferences* preferences, const QString& screen, int width)
{
    stop();

    m_Style = StatsStyle::fromPreferences(preferences);
    m_Style.maximumWidth = std::max(0, width - 2 * SCREEN_MARGIN);
    m_Title = StreamingPreferences::screenLabel(screen);
    m_ShareStats = preferences->statsAllScreens && ScreenGroupMember::isActive();

    const int position = preferences->statsPosition(screen);
    m_Manager.setStatsPosition(position == Prefs::SP_HIDDEN ? (int)Prefs::SP_TOP_LEFT : position, SCREEN_MARGIN);
    // The shortcut can still show it on a screen where it starts hidden
    m_Manager.setOverlayState(Overlay::OverlayDebug, preferences->showPerformanceOverlay && position != Prefs::SP_HIDDEN);

    m_Own = StatsColumn();
    m_Own.title = m_Title;
    m_Others.clear();
    m_Pending = false;
    m_Running = true;
    m_Thread = std::thread(&StatsOverlay::run, this);

    std::lock_guard<std::mutex> lock(s_InstanceLock);
    s_Instance = this;
}

void StatsOverlay::stop()
{
    {
        std::lock_guard<std::mutex> lock(s_InstanceLock);
        if (s_Instance == this) {
            s_Instance = nullptr;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_Lock);
        m_Running = false;
    }
    m_Changed.notify_all();
    if (m_Thread.joinable()) {
        m_Thread.join();
    }
}

bool StatsOverlay::isWanted()
{
    return m_ShareStats || m_Manager.isOverlayEnabled(Overlay::OverlayDebug);
}

void StatsOverlay::submit(const StreamStats& stats)
{
    if (m_ShareStats) {
        ScreenGroupMember::reportStats(m_Title.toUtf8().toBase64() + ' ' + stats.serialize());
    }
    {
        std::lock_guard<std::mutex> lock(m_Lock);
        m_Own.stats = stats;
        m_Own.history.append(stats.displayedFps);
        if (m_Own.history.count() > HISTORY_SECONDS) {
            m_Own.history.removeFirst();
        }
        m_Pending = true;
    }
    m_Changed.notify_all();
}

void StatsOverlay::receive(const QByteArray& message)
{
    const auto fields = message.split(' ');
    StreamStats stats;
    if (fields.count() != 3 || !StreamStats::parse(fields[2], stats)) {
        return;
    }

    std::lock_guard<std::mutex> instanceLock(s_InstanceLock);
    if (s_Instance && s_Instance->m_ShareStats) {
        std::lock_guard<std::mutex> lock(s_Instance->m_Lock);
        auto& other = s_Instance->m_Others[fields[0].toInt()];
        other.time = QDateTime::currentMSecsSinceEpoch();
        other.column.title = QString::fromUtf8(QByteArray::fromBase64(fields[1]));
        other.column.stats = stats;
        other.column.history.append(stats.displayedFps);
        if (other.column.history.count() > HISTORY_SECONDS) {
            other.column.history.removeFirst();
        }
    }
}

void StatsOverlay::run()
{
    ComputerMonitor computer(m_Style.elements);

    std::unique_lock<std::mutex> lock(m_Lock);
    for (;;) {
        m_Changed.wait(lock, [this] { return m_Pending || !m_Running; });
        if (!m_Running) {
            return;
        }
        m_Pending = false;

        QList<StatsColumn> columns = {m_Own};
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        for (const auto& other : std::as_const(m_Others)) {
            if (now - other.time < OTHER_SCREEN_TIMEOUT_MS) {
                columns.append(other.column);
            }
        }
        lock.unlock();
        if (m_Manager.isOverlayEnabled(Overlay::OverlayDebug)) {
            m_Manager.setStatsImage(StatsPainter::paint(m_Style, columns, computer.measure()));
        }
        lock.lock();
    }
}

StatsPreview::StatsPreview(QQuickItem* parent) : QQuickPaintedItem(parent)
{
    connect(this, &StatsPreview::changed, this, &StatsPreview::refresh);
    connect(StreamingPreferences::get(), &StreamingPreferences::statsChanged, this, &StatsPreview::refresh);
}

void StatsPreview::geometryChange(const QRectF& newGeometry, const QRectF& oldGeometry)
{
    QQuickPaintedItem::geometryChange(newGeometry, oldGeometry);
    if (newGeometry.width() != oldGeometry.width()) {
        refresh();
    }
}

double StatsPreview::pixelRatio() const
{
    return window() ? window()->effectiveDevicePixelRatio() : 1;
}

void StatsPreview::refresh()
{
    const auto preferences = StreamingPreferences::get();
    const auto example = [](int number, double fps, int w, int h) {
        StatsColumn column;
        column.title = text(QT_TRANSLATE_NOOP("StatsOverlay", "Screen %1")).arg(number);
        column.stats.displayedFps = fps;
        column.stats.receivedFps = fps;
        column.stats.hostMs = 3.2;
        column.stats.networkMs = 1;
        column.stats.decodeMs = 0.8;
        column.stats.queueMs = 0.4;
        column.stats.renderMs = 2.1;
        column.stats.lostPercent = 0;
        column.stats.skippedPercent = 0.2;
        column.stats.megabits = 48;
        column.stats.width = w;
        column.stats.height = h;
        column.stats.codec = "HEVC";
        for (int i = 0; i < HISTORY_SECONDS; i++) {
            column.history.append(fps * (0.93 + 0.05 * std::sin(i * 0.9) - (i == 38 ? 0.35 : 0)));
        }
        return column;
    };
    QList<StatsColumn> columns = {example(1, 144, 2560, 1440)};
    if (preferences->statsAllScreens && m_SeveralScreens) {
        columns.append(example(2, 60, 1920, 1080));
    }

    ComputerStats computer;
    computer.cpu = 18;
    computer.gpu = 34;
    computer.memory = 52;
    computer.battery = 80;

    auto style = StatsStyle::fromPreferences(preferences);
    style.maximumWidth = std::max(1, (m_RealSize ? (int)(width() * pixelRatio()) : m_ScreenWidth) - 2 * SCREEN_MARGIN);
    m_Image = StatsPainter::paint(style, columns, computer);
    if (m_RealSize) {
        setImplicitHeight(m_Image.height() / pixelRatio() + 2 * SCREEN_MARGIN);
    }
    update();
}

void StatsPreview::paint(QPainter* painter)
{
    if (m_Image.isNull() || m_Position == Prefs::SP_HIDDEN || m_ScreenWidth <= 0 || width() <= 0) {
        return;
    }
    const double pixels = pixelRatio();
    if (m_RealSize) {
        QImage image = m_Image;
        image.setDevicePixelRatio(pixels);
        painter->drawImage(QPointF(SCREEN_MARGIN, SCREEN_MARGIN), image);
        return;
    }
    const double scale = width() / m_ScreenWidth;
    const QPointF origin = QPointF(StatsPainter::place(m_Position, m_Image.size(), QSize(m_ScreenWidth, qRound(height() / scale)), SCREEN_MARGIN)) * scale;
    // Drawing it smaller would skip pixels
    QImage smaller = m_Image.scaled(m_Image.size() * scale * pixels, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    smaller.setDevicePixelRatio(pixels);
    painter->drawImage(origin, smaller);
}
