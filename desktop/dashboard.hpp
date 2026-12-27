#pragma once
#include <QDateTime>
#include <QFrame>
#include <QGridLayout>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QPainter>
#include <QVBoxLayout>
#include <deque>

namespace desktop {
inline QColor tint(QPalette palette, bool secondary = false) {
    bool dark = palette.window().color().lightness() < 128;
    return secondary ? QColor(dark ? "#ffbd78" : "#a94f0c") : QColor(dark ? "#5edcca" : "#007668");
}
class Metric : public QFrame {
    QLabel label, value, detail;

  public:
    Metric(QString name) : label(name) {
        setObjectName("metric");
        auto grid = new QVBoxLayout(this);
        grid->setContentsMargins(15, 13, 15, 13);
        grid->setSpacing(5);
        label.setObjectName("caption");
        detail.setObjectName("caption");
        value.setObjectName("reading");
        auto font = value.font();
        font.setPointSizeF(font.pointSizeF() * 1.6);
        font.setWeight(QFont::DemiBold);
        value.setFont(font);
        for (auto l : {&label, &value, &detail}) {
            l->setTextFormat(Qt::PlainText);
            grid->addWidget(l);
        }
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    }
    void showValue(QString text, QString info) {
        value.setText(text);
        detail.setText(info);
        setAccessibleName(label.text() + " " + text + " " + info);
    }
};
class History : public QWidget {
    struct Sample {
        qint64 time;
        int cpu, gpu;
    };
    std::deque<Sample> samples;
    static constexpr int window = 120;

  public:
    History() {
        setMinimumHeight(142);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        setAccessibleName("最近两分钟 CPU 和 GPU 的 EC 温度趋势");
    }
    void add(QJsonArray values) {
        auto now = QDateTime::currentSecsSinceEpoch();
        if (!samples.empty() && now <= samples.back().time) {
            if (now < samples.back().time)
                samples.clear();
            else
                samples.pop_back();
        }
        while (!samples.empty() && samples.front().time < now - window)
            samples.pop_front();
        samples.push_back({now, values.at(0).toInt(-1), values.at(1).toInt(-1)});
        update();
    }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const int h = fontMetrics().height();
        QRect r = rect().adjusted(fontMetrics().horizontalAdvance("100° ") + 4, h / 2, -8, -h - 7);
        if (r.width() < 100 || r.height() < 50)
            return;
        auto y = [&](int c) { return r.bottom() - qBound(0, c - 20, 80) * r.height() / 80; };
        for (int v : {20, 40, 60, 80, 100}) {
            auto line = palette().text().color();
            line.setAlpha(40);
            p.setPen(line);
            p.drawLine(r.left(), y(v), r.right(), y(v));
            p.setPen(palette().text().color());
            p.drawText(QRect(0, y(v) - h / 2, r.left() - 7, h), Qt::AlignRight | Qt::AlignVCenter,
                       QString::number(v) + "°");
        }
        p.drawText(QRect(r.left(), r.bottom() + 5, r.width(), h), Qt::AlignLeft, "2 分钟前");
        p.drawText(QRect(r.left(), r.bottom() + 5, r.width(), h), Qt::AlignRight, "现在");
        if (samples.empty())
            return;
        for (int row = 0; row < 2; row++) {
            p.setPen(QPen(tint(palette(), row == 1), 2.4, row ? Qt::DashLine : Qt::SolidLine,
                          Qt::RoundCap));
            QPoint prev;
            qint64 prior = 0;
            for (const auto &s : samples) {
                int temp = row ? s.gpu : s.cpu;
                if (temp < 1) {
                    prior = 0;
                    continue;
                }
                QPoint point(r.right() - int((samples.back().time - s.time) * r.width() / window),
                             y(temp));
                if (prior && s.time - prior <= 9)
                    p.drawLine(prev, point);
                else
                    p.drawPoint(point);
                prev = point;
                prior = s.time;
            }
            if (prior == samples.back().time) {
                p.setBrush(tint(palette(), row == 1));
                p.drawEllipse(prev, 3, 3);
                p.setBrush(Qt::NoBrush);
            }
        }
        if (samples.size() < 2) {
            p.setPen(palette().text().color());
            p.drawText(r, Qt::AlignCenter, "正在采集温度…");
        }
    }
};
class Dashboard : public QWidget {
    Metric cpu{"处理器温度"}, gpu{"显卡侧温度 · EC"}, power{"CPU 上限 · 持续 / 短时"};
    History chart;

  public:
    Dashboard() {
        auto grid = new QGridLayout(this);
        grid->setContentsMargins(0, 0, 0, 0);
        grid->setSpacing(12);
        grid->addWidget(&cpu, 0, 0);
        grid->addWidget(&gpu, 0, 1);
        grid->addWidget(&power, 0, 2);
        for (int i = 0; i < 3; ++i)
            grid->setColumnStretch(i, 1);
        auto panel = new QFrame;
        panel->setObjectName("history");
        auto body = new QVBoxLayout(panel);
        body->setContentsMargins(18, 16, 18, 16);
        auto legend = new QHBoxLayout;
        auto heading = new QLabel("温度趋势   /   散热控制器采样");
        heading->setObjectName("section");
        auto font = heading->font();
        font.setBold(true);
        heading->setFont(font);
        legend->addWidget(heading);
        legend->addStretch();
        for (int i = 0; i < 2; ++i) {
            auto l = new QLabel(i ? "GPU  虚线" : "CPU  实线");
            auto pal = l->palette();
            pal.setColor(QPalette::WindowText, tint(pal, i));
            l->setPalette(pal);
            legend->addWidget(l);
        }
        body->addLayout(legend);
        body->addWidget(&chart, 1);
        grid->addWidget(panel, 1, 0, 1, 3);
        grid->setRowStretch(1, 1);
        cpu.setToolTip("CPU 封装温度。曲线按 CPU 侧 EC 温度调速，不使用封装温度调速。");
        gpu.setToolTip("显卡侧传感器，不代表独显芯片实时温度。风扇百分比是占空比，不是转速。");
        power.setToolTip("PL1 持续功耗上限，PL2 短时加速上限。不是实时耗电。切档后会延迟更新。");
    }
    void sample(const QJsonObject &v) {
        auto temp = v["ec_temp_c"].toArray();
        auto ch = v["ec"].toObject()["channels"].toArray();
        auto number = [](QJsonValue x) {
            return x.isDouble() ? QString::number(x.toDouble(), 'g', 4) : QStringLiteral("—");
        };
        auto fan = [&](int i) {
            auto duty = number(ch.at(i).toObject()["duty_pct_estimate"]);
            auto target = v["fan_target"].toArray().at(i);
            auto rpm = ch.at(i).toObject().value("rpm");
            if (target.isDouble() && target.toInt() == 0) {
                if (!rpm.isDouble())
                    return QString("已请求停转 · RPM 未知");
                return rpm.toInt() == 0 ? QString("已停转 · 0 RPM")
                                        : QString("请求停转 · %1 RPM").arg(rpm.toInt());
            }
            if (rpm.isDouble())
                return QString("%1 RPM  ·  %2")
                    .arg(rpm.toInt())
                    .arg(target.isDouble() ? QString("目标 %1% / 读 %2%").arg(number(target), duty)
                                           : QString("回读 %1%").arg(duty));
            return target.isDouble()
                       ? QString("风扇目标 %1%  /  回读 %2%").arg(number(target), duty)
                       : QString("风扇回读  %1%").arg(duty);
        };
        cpu.showValue(number(v["cpu_c"]) + " °C", fan(0));
        gpu.showValue(number(temp.at(1)) + " °C", fan(1));
        power.showValue(number(v["pl1_w"]) + " / " + number(v["pl2_w"]) + " W",
                        "PL1 / PL2  ·  固件管理，只读");
        chart.add(temp);
    }
};
} // namespace desktop
