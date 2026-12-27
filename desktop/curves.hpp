#pragma once
#include "dashboard.hpp"
#include <QGridLayout>
#include <QMouseEvent>
#include <QSpinBox>
#include <QToolTip>
#include <array>

// Keep keyboard stepping and dragging out of the motor's unsupported 1–24% range.
class DutyBox final : public QSpinBox {
    void stepBy(int n) override {
        if (value() == 0 && n > 0)
            setValue(25);
        else if (value() == 25 && n < 0)
            setValue(0);
        else
            setValue(qBound(25, value() + n, 100));
    }

  public:
    explicit DutyBox(bool stop) {
        setRange(stop ? 0 : 25, 100);
        if (stop)
            setSpecialValueText("停转");
        setKeyboardTracking(false);
        connect(this, &QSpinBox::editingFinished, this, [this] {
            if (value() > 0 && value() < 25)
                setValue(25);
        });
    }
};

// Both editors share axes, hit testing, keyboard inputs and the live EC markers.
class Curves final : public QWidget {
    const bool native;
    std::array<std::array<QSpinBox *, 9>, 2> fields{};
    QJsonArray temperatures;
    int selected = 0, drag = -1;
    int start() const { return native ? 40 : 20; }
    int floorDuty() const { return native ? 20 : 0; }
    int count() const { return native ? 4 : 9; }
    QPoint node(int side, int i) const {
        if (!native)
            return {20 + i * 10, fields[side][i]->value()};
        if (i == 0)
            return {40, 25};
        if (i == 3)
            return {100 - side, 100};
        return {fields[side][2 * i - 2]->value(), fields[side][2 * i - 1]->value()};
    }
    QRect plot() const {
        int bottom = static_cast<QGridLayout *>(layout())->cellRect(0, 1).bottom() - 12;
        return {52, 16, qMax(2, width() - 83), qMax(2, bottom - 16)};
    }
    QPoint screen(QPoint pt) const {
        auto r = plot();
        return {r.left() + qRound((pt.x() - start()) * (r.width() - 1.) / (100 - start())),
                r.bottom() -
                    qRound((pt.y() - floorDuty()) * (r.height() - 1.) / (100 - floorDuty()))};
    }
    void mousePressEvent(QMouseEvent *e) override {
        if (e->button() != Qt::LeftButton)
            return;
        drag = -1;
        int best = 19 * 19;
        for (int i = native ? 1 : 0; i < count() - (native ? 1 : 0); ++i) {
            auto d = screen(node(selected, i)) - e->pos();
            int distance = QPoint::dotProduct(d, d);
            if (distance < best) {
                drag = i;
                best = distance;
            }
        }
        if (drag >= 0)
            setCursor(Qt::ClosedHandCursor);
    }
    void mouseMoveEvent(QMouseEvent *e) override {
        if (drag < 0 || !(e->buttons() & Qt::LeftButton))
            return;
        auto r = plot();
        int t = 40 + qRound((e->pos().x() - r.left()) * 60. / (r.width() - 1));
        int duty = floorDuty() +
                   qRound((r.bottom() - e->pos().y()) * (100. - floorDuty()) / (r.height() - 1));
        if (!native && duty < 25)
            duty = drag < 6 && duty < 13 ? 0 : 25;
        QPoint low = drag ? node(selected, drag - 1) : QPoint(start(), native ? 25 : 0),
               high = drag + 1 < count() ? node(selected, drag + 1) : QPoint(100, 100);
        if (!native && !duty) {
            for (int j = 0; j < drag; ++j)
                fields[selected][j]->setValue(0);
            low.setY(0);
        }
        if (native) {
            low += QPoint(1, 1);
            high -= QPoint(1, 1);
        }
        if (low.y() > high.y() || low.x() > high.x())
            return;
        auto &line = fields[selected];
        if (native)
            line[2 * drag - 2]->setValue(qBound(low.x(), t, high.x()));
        line[native ? 2 * drag - 1 : drag]->setValue(qBound(low.y(), duty, high.y()));
        auto v = node(selected, drag);
        QToolTip::showText(
            e->globalPosition().toPoint(),
            QString("%1   %2°C   %3%").arg(selected ? "GPU" : "CPU").arg(v.x()).arg(v.y()), this);
    }
    void mouseReleaseEvent(QMouseEvent *) override {
        drag = -1;
        unsetCursor();
        QToolTip::hideText();
    }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        auto r = plot();
        if (r.height() < 90)
            return;
        if (!native) {
            auto band = palette().highlight().color();
            band.setAlpha(18);
            p.fillRect(QRect(screen({20, 25}), screen({100, 0})), band);
            p.setPen(palette().text().color());
            p.drawText(QRect(r.left() + 8, screen({20, 15}).y() - 12, r.width() - 16, 24),
                       Qt::AlignCenter, "停转与运转之间不输出 1–24%");
        }
        for (int v = floorDuty(); v <= 100; v += 10) {
            if (!native && (v == 10 || v == 20))
                continue;
            int y = screen({40, v}).y();
            p.setPen(palette().text().color());
            p.drawText(QRect(0, y - 11, 43, 22), Qt::AlignRight | Qt::AlignVCenter,
                       v == 0 ? QString("停转") : QString::number(v) + "%");
            p.setPen(palette().mid().color());
            p.drawLine(r.left(), y, r.right(), y);
        }
        for (int t = start(); t <= 100; t += 10) {
            int x = screen({t, 20}).x();
            p.setPen(QPen(palette().mid().color(), 1, Qt::DotLine));
            p.drawLine(x, r.top(), x, r.bottom());
            p.setPen(palette().text().color());
            p.drawText(QRect(x - 29, r.bottom() + 6, 58, 24), Qt::AlignCenter,
                       QString::number(t) + "°C");
        }
        for (int side : {1 - selected, selected}) {
            auto color = desktop::tint(palette(), side);
            if (side != selected)
                color.setAlpha(150);
            int temp = temperatures.at(side).toInt(-1);
            if (temp >= start() && temp <= 100) {
                auto x = screen({temp, 20}).x();
                p.setPen(QPen(color, 1.5, Qt::DotLine));
                p.drawLine(x, r.top(), x, r.bottom());
            }
            QPolygon line;
            for (int i = 0; i < count(); ++i)
                line << screen(node(side, i));
            p.setPen(QPen(color, side == selected ? 3 : 2, side ? Qt::DashLine : Qt::SolidLine));
            QPolygon path;
            for (int i = 0; i < count(); ++i) {
                if (!native && i && node(side, i - 1).y() == 0 && node(side, i).y() > 0) {
                    auto x = node(side, i - 1).x();
                    path << screen({x, 25}) << screen({x + 5, 25});
                    if (side == selected) {
                        p.save();
                        p.setPen(QPen(color, 1, Qt::DotLine));
                        p.drawLine(screen({x, 0}), screen({x + 5, 0}));
                        p.drawLine(screen({x + 5, 0}), screen({x + 5, 25}));
                        p.restore();
                    }
                }
                path << line[i];
            }
            p.drawPolyline(path);
            for (int i = 0; i < count(); ++i) {
                bool fixed = native && (i == 0 || i == 3);
                int radius = fixed ? 4 : side == selected ? 6 : 3;
                p.setPen(QPen(color, 2));
                p.setBrush(fixed ? QBrush(color) : palette().base());
                if (side)
                    p.drawRect(
                        QRect(line[i] - QPoint(radius, radius), QSize(radius * 2, radius * 2)));
                else
                    p.drawEllipse(line[i], radius, radius);
            }
        }
    }

  public:
    explicit Curves(bool ec = false) : native(ec) {
        auto grid = new QGridLayout(this);
        grid->setContentsMargins(0, 0, 0, 0);
        grid->setRowMinimumHeight(0, 340);
        grid->setRowStretch(0, 1);
        grid->setRowMinimumHeight(1, 24);
        grid->setColumnMinimumWidth(0, 48);
        QStringList titles = {"节点 2 · 温度", "节点 2 · 指令", "节点 3 · 温度", "节点 3 · 指令"};
        for (int i = 0; i < (native ? 4 : 9); ++i) {
            QString title = native ? titles[i] : QString::number(20 + 10 * i) + "°C";
            if (native)
                grid->addWidget(new QLabel(title), 2, i + 1, Qt::AlignCenter);
            grid->setColumnStretch(i + 1, 1);
            for (int side = 0; side < 2; ++side) {
                auto b = fields[side][i] = native ? new QSpinBox : new DutyBox(i < 6);
                bool temp = native && i % 2 == 0;
                if (temp)
                    b->setRange(41 + (i == 2), 100 - side - (i == 0 ? 2 : 1));
                else if (native)
                    b->setRange(i == 1 ? 26 : 27, i == 1 ? 98 : 99);
                else {
                    b->setToolTip(i < 6 ? "0% 为停转；运行范围 25–100%。从 25% 向下一级即停转。"
                                        : "80°C 起不能停转。");
                    b->setMinimumWidth(62);
                }
                b->setSuffix(temp ? " °C" : "%");
                b->setAccessibleName(QString(side ? "GPU " : "CPU ") + title);
                b->setObjectName(QString("%1_%2_%3").arg(native ? "ec" : "sw").arg(side).arg(i));
                if (!native && i < 6)
                    connect(b, &QSpinBox::editingFinished, this, [this, b, side, i] {
                        if (!b->value())
                            for (int j = 0; j < i; ++j)
                                fields[side][j]->setValue(0);
                    });
                grid->addWidget(b, 3 + side, i + 1);
                connect(b, &QSpinBox::valueChanged, this, [this] { update(); });
            }
        }
        grid->addWidget(new QLabel("CPU"), 3, 0);
        grid->addWidget(new QLabel("GPU"), 4, 0);
    }
    void setRow(int side) {
        selected = side;
        drag = -1;
        unsetCursor();
        update();
    }
    void sample(QJsonArray values) {
        if (temperatures == values)
            return;
        temperatures = values;
        update();
    }
    void load(int side, QJsonArray values) {
        constexpr int defaults[] = {60, 40, 80, 80};
        for (int i = 0; i < (native ? 4 : 9); ++i)
            fields[side][i]->setValue(values.at(i).toInt(native ? defaults[i] : 25));
    }
    QJsonArray values(int side) const {
        QJsonArray a;
        for (auto b : fields[side])
            if (b)
                a.append(b->value());
        return a;
    }
    QString threshold(int side) const {
        int i = 0;
        while (i < 6 && node(side, i).y() == 0)
            ++i;
        return i ? QString("≤%1°C 停 · ≥%2°C 启").arg(10 + 10 * i).arg(15 + 10 * i)
                 : QString("不停转");
    }
    QJsonArray rows() const { return {values(0), values(1)}; }
    static QJsonArray defaults() {
        QJsonArray row{60, 40, 80, 80};
        return {row, row};
    }
};
