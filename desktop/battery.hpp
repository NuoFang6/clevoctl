#pragma once
#include "dashboard.hpp"
#include <QComboBox>
#include "power.hpp"
#include <QProgressBar>
#include <QDesktopServices>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonDocument>
#include <QMouseEvent>
#include <QPainterPath>
#include <QProcess>
#include <QPushButton>
#include <QStandardPaths>
#include <QStyle>
#include <QToolTip>
#include <QUrl>
#include <QtConcurrentRun>
#include <cmath>
#include <ctime>

namespace desktop {
namespace battery {
inline QByteArray read(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().trimmed() : QByteArray();
}
inline double number(const QByteArray &value) {
    bool ok;
    auto n = value.toLongLong(&ok);
    return ok ? double(n) : NAN;
}
inline QString fmt(double n, int digits, QString unit) {
    return std::isfinite(n) ? QString::number(n, 'f', digits) + unit : QStringLiteral("—");
}
inline QColor reserveColor(const QPalette &palette) {
    return palette.window().color().lightness() < 128 ? QColor("#a7baff") : QColor("#424bb8");
}
struct Point {
    qint64 time, uptime;
    QByteArray boot;
    double volts, pct, watts;
    bool discharging, full;
    double systemPct = NAN;
    bool connects(const Point &prev) const {
        return boot == prev.boot && time >= prev.time && time - prev.time <= 125 &&
               uptime >= prev.uptime && std::abs((time - prev.time) - (uptime - prev.uptime)) <= 3;
    }
    QString stamp() const { return QDateTime::fromSecsSinceEpoch(time).toString("MM-dd HH:mm:ss"); }
};
struct Batch {
    QList<Point> points;
    qint64 offset = 0;
};
// Load a bounded tail once. Afterwards read only newly committed complete lines.
inline Batch load(QString path, qint64 offset) {
    Batch result;
    auto append = [&](QString name, qint64 start) {
        QFile f(name);
        if (!f.open(QIODevice::ReadOnly))
            return;
        if (!start && f.size() > 6 * 1024 * 1024) {
            f.seek(f.size() - 6 * 1024 * 1024);
            f.readLine();
        } else if (!f.seek(start))
            return;
        while (!f.atEnd()) {
            auto line = f.readLine();
            if (!line.endsWith('\n'))
                break;
            if (name == path)
                result.offset = f.pos();
            auto row = line.trimmed().split(',');
            if (row.size() != 13 && row.size() != 20)
                continue;
            auto time = QDateTime::fromString(QString::fromLatin1(row[0]), Qt::ISODate);
            double v = number(row[6]) / 1e6, pct = number(row[5]);
            if (!time.isValid() || !(v > 0 && v < 30 && pct >= 0 && pct <= 100))
                continue;
            double systemPct = row.size() > 13 ? number(row[13]) : NAN;
            result.points.append({time.toSecsSinceEpoch(), row[2].toLongLong(), row[1], v, pct,
                                  v * std::abs(number(row[7])) / 1e6,
                                  row[3] == "0" || row[4] == "Discharging", row[4] == "Full",
                                  systemPct >= 0 && systemPct <= 100 ? systemPct : NAN});
        }
    };
    if (!offset)
        append(path + ".1", 0);
    append(path, offset);
    return result;
}
inline QString warning(bool discharging, double volts, double pct, bool ac, QByteArray status) {
    if (discharging && volts > 0 && volts <= 14)
        return QString("%1 · 请立即保存并接通电源，不要依赖剩余百分比。")
            .arg(volts <= 13.6 ? "电压很低" : "电压偏低");
    if (ac && pct == 0 && (status == "Full" || status == "Not charging"))
        return "接电后显示 0% 且未充电。请检查指示灯和充电模式，保留日志。";
    if (pct == 100 && status == "Charging")
        return "已显示 100%，仍在充电。请结合电流和状态判断是否结束。";
    if (!(volts > 0))
        return "无法读取电池电压，不能判断低压状态。";
    return {};
}
struct Reading {
    QString chip, title, body, percent;
    int level = 0;
};
inline QJsonObject reference(const QByteArray &ac, const QByteArray &status) {
    auto dir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (dir.isEmpty())
        return {};
    auto info = QJsonDocument::fromJson(read(dir + "/clevoctl-battery.json")).object();
    timespec ts{};
    clock_gettime(CLOCK_BOOTTIME, &ts);
    double ttl = info.value("until").toDouble() - (ts.tv_sec + ts.tv_nsec / 1e9);
    if (ttl <= 0 || ttl > 124 || info.value("ac").toString() != QString::fromLatin1(ac) ||
        info.value("status").toString() != QString::fromLatin1(status))
        return {};
    return info;
}
inline Reading assess(QByteArray ac, QByteArray status, double pct, double volts,
                      const QJsonObject &info) {
    Reading r;
    bool discharging = ac == "0" || status == "Discharging";
    r.chip = "固件 " + fmt(pct, 0, "%") + "  ·  " + fmt(volts, 2, " V");
    r.percent = "—";
    double systemPct = info.value("system_pct").toDouble(-1);
    if (systemPct >= 0 && systemPct <= 100) {
        r.percent = fmt(systemPct, 0, "%");
        r.chip = "系统 " + r.percent + "  ·  " + fmt(volts, 2, " V");
    }
    r.body = warning(discharging, volts, pct, ac == "1", status);
    if (!r.body.isEmpty()) {
        const bool low = discharging && volts > 0 && volts <= 14;
        r.level = low && volts <= 13.6 ? 3 : low || pct == 0 ? 2 : 1;
        r.title = low ? (r.level == 3 ? "电池危急  /  可能突然断电" : "低压预警  /  请接通电源")
                      : "电池读数需要核对";
        if (low)
            r.body = QString("整包 %1，固件仍报 %2。立即保存并接电，不要等待电量归零。")
                         .arg(fmt(volts, 3, " V"), fmt(pct, 0, "%"));
    } else if (ac == "0" && status == "Discharging" && systemPct >= 0 && systemPct <= 5) {
        r.level = systemPct <= 2 ? 3 : 2;
        r.title = "系统余量危急  /  请立即保存并接电";
        r.body = "系统余量 " + r.percent + "。桌面可能即将休眠，电压回升不会恢复余量。";
    } else if (info.value("load_warning").toBool() && ac == "0" && status == "Discharging") {
        auto trend = info.value("trend").toString();
        r.level = trend == "near" ? 2 : 1;
        r.title = trend == "near" ? "接近 14 V 提醒线  /  非关机倒计时"
                  : trend == "drop" ? "电压快速下降" : "重载压降风险";
        r.body = info.value("event").toString();
    } else if (!info.value("event").toString().isEmpty()) {
        r.level = 1;
        r.title = "电量计异常迹象";
        r.body = info.value("event").toString() + "。请结合电压与负载判断。";
    }
    return r;
}
class Banner : public QFrame {
    QLabel icon, title, body;
    int level = 0;

  public:
    QPushButton open{"查看电池"};
    Banner() {
        setObjectName("batteryBanner");
        auto row = new QHBoxLayout(this);
        row->setContentsMargins(16, 10, 14, 10);
        row->setSpacing(12);
        icon.setObjectName("alertSymbol");
        icon.setFixedSize(32, 32);
        icon.setAlignment(Qt::AlignCenter);
        row->addWidget(&icon);
        auto copy = new QVBoxLayout;
        copy->setSpacing(3);
        title.setObjectName("alertTitle");
        title.setTextFormat(Qt::PlainText);
        body.setTextFormat(Qt::PlainText);
        body.setWordWrap(true);
        copy->addWidget(&title);
        copy->addWidget(&body);
        row->addLayout(copy, 1);
        row->addWidget(&open);
        hide();
    }
    void display(const Reading &r, bool onPage) {
        setVisible(r.level > 0);
        open.setVisible(!onPage);
        if (!r.level)
            return;
        if (level != r.level) {
            level = r.level;
            auto bg = level == 3 ? "#9f2137" : level == 2 ? "#88400a" : "#27506e";
            setStyleSheet(
                QString(
                    "QFrame#batteryBanner {background:%1;border-radius:12px;}"
                    "QLabel{color:white;} QLabel#alertTitle{font-weight:700;font-size:12pt;}"
                    "QLabel#alertSymbol "
                    "{background:white;color:%1;font-weight:800;font-size:16pt;border-radius:16px;}"
                    "QPushButton {background:white;color:%1;font-weight:600;}")
                    .arg(bg));
            icon.setText(level > 1 ? "!" : "i");
        }
        title.setText(r.title);
        body.setText(r.body);
        setAccessibleName(r.title + "：" + r.body);
    }
};
class Plot : public QWidget {
    QRect area() const {
        auto fm = fontMetrics();
        int side = fm.horizontalAdvance("00-00 00:00") / 2 + 4;
        return rect().adjusted(qMax(side, fm.horizontalAdvance("18.000 V") + 10), fm.height() / 2 + 3,
                               -qMax(side, fm.horizontalAdvance("100%") + 10), -fm.height() - 18);
    }
    static constexpr double emptyV = 13.4, fullV = 17.6;
    double minimum = emptyV, maximum = fullV;
    double fraction(double v) const { return (v - minimum) / (maximum - minimum); }
    qint64 begin = 0, end = 0;
    int first = 0;
    int jump = -1;
    double x(const QRect &r, qint64 t) const {
        return r.left() + (r.width() - 1) * double(t - begin) / (end - begin);
    }

  public:
    QList<Point> points;
    Plot() {
        setMinimumHeight(qMax(180, fontMetrics().height() * 8));
        setMouseTracking(true);
        setAccessibleName("电池历史，阶梯线为系统余量，实线为整包电压，13.4 V 对齐 0%，17.6 V 对齐 100%，虚线为固件电量；点划线为 14 V 提醒线，底部色带为 13.6 V 以下");
    }
    // Positive values follow the clock. A discharge window ends at the
    // last matching sample, not at wake-up several hours later.
    QString range(int minutes) {
        end = QDateTime::currentSecsSinceEpoch();
        begin = end - 60 * (minutes > 0 ? minutes : 60);
        if (minutes <= 0) {
            int last = points.size() - 1;
            while (last >= 0 && !points[last].discharging)
                --last;
            if (last >= 0) {
                int start = last;
                while (start > 0 && points[start - 1].discharging && points[start].connects(points[start - 1]))
                    --start;
                end = points[last].time;
                begin = points[start].time;
                if (minutes < 0)
                    begin = qMax(begin, end + 60 * minutes);
                if (begin == end)
                    ++end;
            }
        }
        first = 0;
        QString event;
        jump = -1;
        minimum = emptyV;
        maximum = fullV;
        double low = 100;
        int count = 0, recorded = 0;
        for (int i = 0; i < points.size(); ++i) {
            const auto &p = points[i];
            if (p.time < begin || p.time > end)
                continue;
            if (!count++)
                first = i;
            recorded += std::isfinite(p.systemPct);
            minimum = qMin(minimum, p.volts);
            maximum = qMax(maximum, p.volts);
            if (p.discharging)
                low = qMin(low, p.volts);
            if (i > first && p.connects(points[i - 1]) &&
                std::abs(p.pct - points[i - 1].pct) >= 5) {
                jump = i;
                event = QString("   ·   固件跳变 %1  %2% → %3%")
                            .arg(p.stamp())
                            .arg(points[i - 1].pct)
                            .arg(p.pct);
            }
        }
        if (!count)
            first = points.size();
        if (count && !recorded)
            event += "   ·   该时段未记录系统余量";
        else if (recorded < count)
            event += "   ·   系统余量仅显示有记录的时段";
        update();
        return QDateTime::fromSecsSinceEpoch(begin).toString("MM-dd HH:mm") + "   ·   " +
               (low < 100 ? QString("放电最低 %1 V").arg(low, 0, 'f', 3)
                          : QString("时段内无放电样本")) +
               event;
    }

  protected:
    void mouseMoveEvent(QMouseEvent *e) override {
        auto r = area();
        if (!r.contains(e->position().toPoint()) || first >= points.size())
            return;
        const Point *near = nullptr;
        double distance = 9;
        for (int i = first; i < points.size(); ++i) {
            const auto &p = points[i];
            if (p.time < begin || p.time > end)
                continue;
            double d = std::abs(x(r, p.time) - e->position().x());
            if (d <= distance) {
                distance = d;
                near = &p;
            }
        }
        if (near)
            QToolTip::showText(e->globalPosition().toPoint(),
                               QString("%1\n系统余量 %2  ·  固件 %3\n%4  ·  %5")
                                   .arg(near->stamp(), fmt(near->systemPct, 0, "%"),
                                        fmt(near->pct, 0, "%"), fmt(near->volts, 3, " V"),
                                        fmt(near->watts, 2, " W")),
                               this);
        else
            QToolTip::hideText();
    }
    void paintEvent(QPaintEvent *) override {
        if (!end)
            return;
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        auto r = area();
        auto voltage = tint(palette()), charge = tint(palette(), true);
        auto yAt = [&](double ratio) { return r.bottom() - ratio * (r.bottom() - r.top()); };
        auto yVolt = [&](double v) { return yAt(fraction(v)); };
        auto yPct = [&](double ratio) { return yVolt(emptyV + ratio * (fullV - emptyV)); };
        if (minimum < 13.6) {
            QColor danger("#ed5b52");
            danger.setAlpha(23);
            double top = qMax(double(r.top()), yVolt(13.6));
            p.fillRect(QRectF(r.left(), top, r.width(), r.bottom() - top), danger);
        }
        const int h = fontMetrics().height();
        for (int i = 0; i <= 4; ++i) {
            double ratio = i / 4.;
            int y = qRound(yPct(ratio));
            p.setPen(palette().mid().color());
            p.drawLine(r.left(), y, r.right(), y);
            p.setPen(voltage);
            p.drawText(0, y - h / 2, r.left() - 8, h, Qt::AlignRight | Qt::AlignVCenter,
                       fmt(emptyV + ratio * (fullV - emptyV), 2, " V"));
            p.setPen(reserveColor(palette()));
            p.drawText(r.right() + 8, y - h / 2, width() - r.right() - 8, h,
                       Qt::AlignLeft | Qt::AlignVCenter, QString::number(i * 25) + "%");
        }
        if (minimum <= 14 && maximum >= 14) {
            int y = qRound(yVolt(14));
            p.setPen(QPen(charge, 1.5, Qt::DashDotLine));
            p.drawLine(r.left(), y, r.right(), y);
            p.drawText(r.left() + 6, y - r.top() > h + 2 ? y - h - 2 : y + 2,
                       r.width() - 12, h, Qt::AlignLeft | Qt::AlignVCenter, "14 V 提醒线");
        }
        p.setPen(palette().windowText().color());
        for (int i = 0; i <= 4; ++i) {
            auto t = begin + (end - begin) * i / 4;
            int half = fontMetrics().horizontalAdvance("00-00 00:00") / 2 + 3;
            p.drawText(int(x(r, t)) - half, r.bottom() + 10, 2 * half, h, Qt::AlignCenter,
                       QDateTime::fromSecsSinceEpoch(t).toString(
                           end - begin >= 86400 ? "MM-dd HH:mm" : end - begin < 600 ? "HH:mm:ss" : "HH:mm"));
        }
        if (first >= points.size()) {
            p.drawText(r, Qt::AlignCenter, "该时段暂无记录");
            return;
        }
        p.setClipRect(r.adjusted(-2, -2, 2, 2));
        auto draw = [&](double Point::*field, QPen pen) {
            QPainterPath path;
            const Point *prev = nullptr;
            for (int i = first; i < points.size(); ++i) {
                const auto &s = points[i];
                double value = s.*field;
                if (s.time < begin || s.time > end || !std::isfinite(value)) {
                    prev = nullptr;
                    continue;
                }
                QPointF pos(x(r, s.time), field == &Point::volts ? yVolt(value) : yPct(value / 100));
                if (!prev || !s.connects(*prev)) {
                    path.moveTo(pos);
                    path.lineTo(pos + QPointF(0.5, 0));
                } else {
                    if (field == &Point::systemPct && value != prev->systemPct)
                        path.lineTo(pos.x(), yPct(prev->systemPct / 100));
                    path.lineTo(pos);
                }
                prev = &s;
            }
            p.setPen(pen);
            p.drawPath(path);
        };
        draw(&Point::volts, QPen(voltage, 1.7));
        draw(&Point::systemPct, QPen(reserveColor(palette()), 2.5));
        draw(&Point::pct, QPen(charge, 1.7, Qt::DashLine));
        if (jump >= 0 && jump < points.size()) {
            const auto &s = points[jump];
            p.setPen(QPen(charge, 1, Qt::DotLine));
            p.drawLine(QPointF(x(r, s.time), r.top()), QPointF(x(r, s.time), r.bottom()));
            p.setBrush(charge);
            p.drawEllipse(QPointF(x(r, s.time), yPct(s.pct / 100)), 4, 4);
        }
    }
};
inline double burstVoltage(double volts, double watts) {
    if (!(volts >= 9 && volts <= 18 && watts > 0 && watts <= 250))
        return NAN;
    return volts - 0.018 * qMax(0., 80. - watts);
}
class Panel : public QWidget {
    Metric estimate{"系统余量"}, runtime{"时间估算"}, voltage{"整包电压"}, power{"电池功率"};
    QProgressBar reserve;
    QLabel details, summary, recording, protection, margin, eco, policy, forecast, guardNote, native;
    Plot plot;
    QComboBox period;
    QFutureWatcher<Batch> loader;
    const QString log = QDir::homePath() + "/.local/state/cv15s-battery/samples.log";
    const QByteArray boot = read("/proc/sys/kernel/random/boot_id").left(8);
    qint64 offset = 0;
    QProcess service;
    QString state = "正在检查记录器";
    QElapsedTimer probe;
    void describe() {
        QString text = state;
        if (plot.points.isEmpty())
            text += "   ·   尚无有效样本";
        else {
            const auto &last = plot.points.last();
            timespec now{};
            clock_gettime(CLOCK_MONOTONIC, &now);
            auto age = now.tv_sec - last.uptime;
            text += "   ·   最近落盘 " + last.stamp();
            if (last.boot != boot)
                text += "（上次启动）";
            else if (age < 0 || age > (last.discharging ? (last.volts > 15 ? 75 : 25) : last.full ? 370 : 150))
                text += "（记录可能滞后）";
        }
        recording.setText(text);
    }
    void redraw() {
        summary.setText(plot.range(period.currentData().toInt()));
        describe();
    }

  public:
    SystemPower system;
    void limits(const QJsonObject &v) {
        auto active = v.value("low_battery_limits");
        eco.setText(!active.isBool() ? "状态未知" : active.toBool() ? "限频中" : "未限频");
        policy.setText(active.toBool() ? "CPU 最大性能 42%   ·   Intel 核显上限与 Boost 1050 MHz"
                                      : "离电省电档   ·   余量 ≤25% 且持续 ≥30 W 时可启用");
    }
    Panel() {
        auto root = new QVBoxLayout(this);
        root->setContentsMargins(0, 0, 0, 0);
        root->setSpacing(10);
        auto row = new QHBoxLayout;
        for (auto m : {&estimate, &runtime, &voltage, &power}) {
            m->setMinimumWidth(0);
            row->addWidget(m, 1);
        }
        root->addLayout(row);
        reserve.setRange(0, 100);
        reserve.setAccessibleName("系统供电余量");
        reserve.setTextVisible(false);
        reserve.setFixedHeight(8);
        auto strategy = new QFrame;
        strategy->setObjectName("history");
        root->addWidget(strategy);
        auto grid = new QGridLayout(strategy);
        grid->setContentsMargins(18, 14, 18, 14);
        grid->setHorizontalSpacing(18);
        grid->setVerticalSpacing(7);
        grid->setColumnStretch(2, 1);
        grid->addWidget(&reserve, 0, 0, 1, 3);
        auto stage = [&](int i, QString name, QLabel *value, QLabel *note, QString tip) {
            auto label = new QLabel(name);
            label->setObjectName("section");
            value->setObjectName("badge");
            value->setAlignment(Qt::AlignCenter);
            note->setWordWrap(true);
            for (auto l : {label, value, note}) {
                l->setToolTip(tip);
                l->setTextFormat(Qt::PlainText);
            }
            grid->addWidget(label, i, 0);
            grid->addWidget(value, i, 1);
            grid->addWidget(note, i, 2);
        };
        stage(1, "80 W 负载估算", &margin, &forecast,
              "按当前电压和功率，每增加 1 W 预留 18 mV 压降。单次估算未经滤波，13.4 V 是软件参考线，不是硬件断电点。");
        stage(2, "低电节能", &eco, &policy,
              "持续约 5 秒 ≥30 W 才尝试限频；约 10 秒 ≤23 W 后解除。离开电量窗口或睡眠前撤销。独显不改功率上限。");
        limits({});
        stage(3, "独立关机保护", &protection, &guardNote,
              "实测 ≤14 V 或 V80 ≤13.5 V 持续 70 秒，实测 ≤13.8 V 或 V80 ≤13.4 V 持续 35 秒后兜底。已准备睡眠或关机时不重复请求。实测 ≤13.6 V 持续 2 秒或 ≤13.4 V 持续 1 秒可提前关机。");
        native.setText("默认低电动作     5%   KDE 约 60 秒后请求休眠     /     2%   UPower 约 20 秒后请求关机");
        native.setObjectName("caption");
        native.setWordWrap(true);
        native.setToolTip("两条独立的系统策略，不是连续倒计时。以本机接管版 Auto 为例，实际动作以系统设置为准。");
        grid->addWidget(&native, 4, 0, 1, 3);
        runtime.setToolTip("UPower 近期趋势估算，不是关机倒计时。负载改变后会修正；"
                           "刚切换电源、读数中断或停止充放电时可能暂无估算。");
        estimate.setToolTip("读取系统 UPower。启用 CV15S 接管时，按放电积分与重载电压余量取低值。"
                            "不是电芯实际容量，收到低压提醒请立即接电。");
        recording.setObjectName("caption");
        details.setObjectName("caption");
        auto history = new QFrame;
        history->setObjectName("history");
        root->addWidget(history);
        auto card = new QVBoxLayout(history);
        card->setContentsMargins(18, 12, 18, 12);
        auto header = new QHBoxLayout;
        card->addLayout(header);
        auto name = new QLabel("电池记录");
        name->setObjectName("section");
        header->addWidget(name);
        header->addSpacing(16);
        auto legend = [&](QString text, QColor color) {
            auto label = new QLabel(text);
            label->setStyleSheet("color:" + color.name());
            header->addWidget(label);
        };
        legend("阶梯  系统余量", reserveColor(palette()));
        legend("┄ 固件电量", tint(palette(), true));
        legend("━ 整包电压", tint(palette()));
        header->addStretch();
        period.setAccessibleName("电池记录时间范围");
        period.addItem("最近一次放电", 0);
        for (int m : {5, 15, 30})
            period.addItem(QString("放电末 %1 分钟").arg(m), -m);
        for (int m : {5, 15, 30})
            period.addItem(QString("近 %1 分钟").arg(m), m);
        for (int h : {1, 2, 3, 6, 12, 24, 48})
            period.addItem(QString("近 %1 小时").arg(h), h * 60);
        period.setToolTip("放电窗口以最近一次连续放电的末条记录为准；没有放电记录时显示近一小时。");
        header->addWidget(&period);
        auto folder = new QPushButton("打开日志");
        folder->setIcon(QIcon::fromTheme("folder-open"));
        header->addWidget(folder);
        connect(folder, &QPushButton::clicked, this, [this] {
            QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(log).absolutePath()));
        });
        card->addWidget(&plot);
        card->addWidget(&summary);
        card->addWidget(&recording);
        card->addWidget(&details);
        for (auto l : {&summary, &details, &recording, &protection}) {
            l->setTextFormat(Qt::PlainText);
            l->setWordWrap(true);
        }
        recording.setToolTip(
            "满电约五分钟落盘；离电轻载每五秒采样，最多约一分钟落盘，重载或低压时每秒采样。关闭面板不停止记录。");
        connect(&period, &QComboBox::currentIndexChanged, this, [this] { redraw(); });
        connect(&loader, &QFutureWatcher<Batch>::finished, this, [this] {
            auto batch = loader.result();
            offset = batch.offset;
            if (batch.offset)
                plot.points.append(std::move(batch.points));
            if (plot.points.size() > 40000)
                plot.points.remove(0, plot.points.size() - 40000);
            redraw();
        });
        connect(&service, &QProcess::finished, this, [this](int code) {
            state = code == 0 ? "记录器运行中" : "记录器未运行或不可用";
            describe();
        });
        connect(&service, &QProcess::errorOccurred, this, [this] {
            state = "无法检查记录服务";
            describe();
        });
    }
    Reading refresh(bool history, bool demo = false) {
        auto raw = read("/sys/class/power_supply/BAT0/uevent");
        QHash<QByteArray, QByteArray> data;
        for (const auto &line : raw.split('\n')) {
            auto i = line.indexOf('=');
            if (i > 0)
                data.insert(line.left(i), line.mid(i + 1));
        }
        auto field = [&](QByteArray key) { return data.value("POWER_SUPPLY_" + key); };
        auto ac = read("/sys/class/power_supply/AC/online"), status = field("STATUS");
        double pct = number(field("CAPACITY")), volts = number(field("VOLTAGE_NOW")) / 1e6;
        double amps = std::abs(number(field("CURRENT_NOW"))) / 1e6;
        auto info = reference(ac, status);
        if (!demo)
            system.request();
        info["system_pct"] = system.percent();
        if (demo) {
            ac = "0";
            status = "Discharging";
            volts = 13.088;
            pct = 53;
            amps = 4.24;
            info = {{"system_pct", 0}};
        }
        auto result = assess(ac, status, pct, volts, info);
        double systemPct = info.value("system_pct").toDouble(-1);
        bool urgent = ac == "0" && ((systemPct >= 0 && systemPct <= 5) || (volts > 0 && volts <= 14));
        auto seconds = demo || urgent ? 0 : system.seconds(status);
        if (seconds > 0)
            result.chip = result.percent + (status == "Charging" ? "  ·  充满" : "  ·  剩余") + minutes(seconds);
        auto guard = QJsonDocument::fromJson(read("/run/clevo-battery/status.json")).object();
        timespec now{};
        clock_gettime(CLOCK_BOOTTIME, &now);
        double age = now.tv_sec + now.tv_nsec / 1e9 - guard.value("until").toDouble() + 12;
        bool armed = age >= 0 && age < 12;
        int left = guard.value("remaining").toInt(-1);
        if (demo) {
            armed = true;
            left = 3;
            age = 0;
        }
        const bool counting = armed && age < 2.5 && left >= 0 && ac == "0" && status == "Discharging" && volts > 0 &&
            volts <= 14.94;
        if (counting) {
            urgent = true;
            result.chip = "系统 " + result.percent + "  ·  " + fmt(volts, 2, " V");
            result.level = 3;
            result.title =
                QString("供电余量不足  /  保护关机约 %1 秒").arg(qMax(0, left - int(age)));
            result.body =
                QString("整包 %1，固件上报 %2。立即接电可取消尚未提交的关机请求，未保存的工作可能丢失。")
                    .arg(fmt(volts, 3, " V"), fmt(pct, 0, "%"));
        }
        if (demo)
            result.title.prepend("模拟  ·  ");
        if (!history)
            return result;
        protection.setText(!armed ? "未收到心跳" : counting ? "倒计时" : "服务在线");
        guardNote.setText(!armed ? "无法确认关机保护，请检查 clevo-battery-guard.service"
                          : counting ? "立即接电。关机请求一旦提交，接电也无法撤销。"
                          : ac == "0" && status == "Discharging" && volts > 0 && volts <= 14 ? "实测 ≤13.6 V 持续 2 秒或 ≤13.4 V 持续 1 秒可紧急关机"
                          : "危急持续 70 秒或更低一级持续 35 秒后兜底");
        native.setVisible(!counting);
        auto tone = [](QLabel &label, bool warn) {
            QString name = warn ? "warning" : "badge";
            if (label.objectName() != name) {
                label.setObjectName(name);
                label.style()->unpolish(&label);
                label.style()->polish(&label);
            }
        };
        tone(protection, !armed || counting);
        double burst = burstVoltage(volts, volts * amps);
        bool draining = ac == "0" && status == "Discharging";
        tone(margin, draining && burst <= 13.5);
        margin.setText(draining ? fmt(burst, 3, " V") : "—");
        forecast.setText(!draining ? (ac == "1" ? "已接电源，放电时估算" : "等待确认放电状态")
                         : !std::isfinite(burst) ? "缺少有效功率或电压，暂无估算"
                         : burst <= 13.4 ? "已到软件保护参考线，请立即保存并接电"
                         : "比 13.4 V 参考线高 " + fmt(burst - 13.4, 3, " V") + "   ·   瞬时估算");
        reserve.setVisible(systemPct >= 0);
        reserve.setValue(int(systemPct));
        QString phase = status == "Full" ? "已充满" : status == "Charging" ? "充电中" :
                        status == "Discharging" ? "放电中" : status == "Not charging" ? "未充电" : "状态未知";
        estimate.showValue(result.percent, systemPct < 0 ? "等待 UPower" : phase + " · UPower");
        runtime.showValue(urgent ? "请接电" : minutes(seconds),
                          urgent ? "优先保存工作" : seconds > 0 ? (status == "Charging" ? "预计充满" : "预计可用")
                          : status == "Charging" || status == "Discharging" ? "暂无稳定趋势" : phase);
        QString voltageNote = ac == "1" ? "已接电源" : "供电未知";
        if (ac == "0" && volts > 0)
            voltageNote = volts > 14 ? "距 14 V 线 " + fmt(volts - 14, 2, " V")
                                : volts <= 13.6 ? "危急低压 · 立即接电" : "已到低压提醒线";
        voltage.showValue(fmt(volts, 3, " V"), voltageNote);
        power.showValue(fmt(volts * amps, 2, " W"), fmt(amps * 1000, 0, " mA"));
        auto mah = [&](QByteArray key) { return fmt(number(field(key)) / 1000, 0, ""); };
        details.setText(QString("固件上报  %1   ·   剩余 / 满充  %2 / %3 mAh   ·   设计  %4 mAh   ·   循环  %5 次")
                            .arg(fmt(pct, 0, "%"), mah("CHARGE_NOW"), mah("CHARGE_FULL"),
                                 mah("CHARGE_FULL_DESIGN"), fmt(number(field("CYCLE_COUNT")), 0, "")));
        details.setToolTip(info.contains("v60") && info.contains("v90")
            ? QString("记录器诊断（不用于关机判断）\n60 W → %1   ·   90 W → %2   ·   %3")
                  .arg(fmt(info.value("v60").toDouble(), 2, " V"), fmt(info.value("v90").toDouble(), 2, " V"),
                       info.contains("r_mohm") ? "动态内阻 " + fmt(info.value("r_mohm").toDouble(), 0, " mΩ") : "历史系数")
            : QString());
        if (demo)
            details.setText(
                "历史情景模拟  ·  2026-12-18 10:55:16  ·  上图为实际记录，不是同期数据");
        if (!probe.isValid() || probe.elapsed() > 30000) {
            probe.start();
            if (service.state() == QProcess::NotRunning)
                service.start("/usr/bin/systemctl",
                              {"--user", "is-active", "--quiet", "cv15s-battery.service"});
            redraw();
        }
        auto size = QFileInfo(log).size();
        if (size != offset && !loader.isRunning()) {
            if (size < offset) {
                offset = 0;
                plot.points.clear();
            }
            loader.setFuture(QtConcurrent::run(load, log, offset));
        }
        return result;
    }
};
} // namespace battery
} // namespace desktop
