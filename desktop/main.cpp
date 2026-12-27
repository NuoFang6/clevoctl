#include "theme.hpp"
#include <QAbstractSlider>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QGroupBox>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QTabBar>
#include <QTimer>
#include <QVBoxLayout>
#include <QWheelEvent>

static QString display(QJsonValue value) {
    return value.isNull() || value.isUndefined() ? QStringLiteral("—")
                                                 : value.toVariant().toString();
}

class Panel : public QWidget {
    QProcess backend;
    QTimer timer;
    QLabel title, current, sensors, battery, result, feedback, stamp;
    QComboBox profiles;
    QPushButton apply{"临时切换"}, charge{"充电模式"}, preview{"用当前温度模拟"}, refresh{"刷新"};
    QString chargeMode;
    bool writing = false;

    void closeEvent(QCloseEvent *event) override {
        if (writing)
            event->ignore();
        else
            event->accept();
    }
    void busy(bool value) {
        apply.setEnabled(!value && profiles.currentIndex() >= 0);
        charge.setEnabled(!value && !chargeMode.isEmpty());
        preview.setEnabled(!value);
        refresh.setEnabled(!value);
    }
    void run(QStringList args, bool write = false) {
        if (backend.state() != QProcess::NotRunning)
            return;
        writing = write;
        if (write)
            feedback.setText("正在请求 TCC…");
        busy(true);
        backend.start(QCoreApplication::applicationDirPath() + "/clevoctl", args);
    }
    void updateStatus(QJsonObject v) {
        auto ec = v["ec_temp_c"].toArray();
        auto b = v["battery"].toObject();
        title.setText(display(v["model"]) + "   /   " +
                      (b["ac"] == 1   ? "外接电源"
                       : b["ac"] == 0 ? "电池供电"
                                      : "电源未知"));
        current.setText(QString("当前：%1    ·    固件请求：%2")
                            .arg(display(v["profile"]), display(v["odm_request"])));
        sensors.setText(QString("CPU 封装  %1 °C     ·     EC 处理器 / 显卡  %2 / %3 °C\n功耗限制  "
                                "PL1 %4 W    PL2 %5 W     ·     独显  %6")
                            .arg(display(v["cpu_c"]), display(ec.at(0)), display(ec.at(1)),
                                 display(v["pl1_w"]), display(v["pl2_w"]),
                                 display(v["gpu_runtime"])));
        chargeMode = b["mode"].toString();
        if (chargeMode != "Custom" && chargeMode != "Standard")
            chargeMode.clear();
        charge.setText(chargeMode == "Custom" ? "恢复标准充电" : "启用已存阈值");
        battery.setText(QString("电量 %1%    ·    %2    ·    已存 %3–%4%")
                            .arg(display(b["capacity"]),
                                 chargeMode == "Custom"     ? "阈值已启用"
                                 : chargeMode == "Standard" ? "标准充电"
                                                            : "模式未知",
                                 display(b["start"]), display(b["end"])));
        stamp.setText(QTime::currentTime().toString("HH:mm:ss") +
                      (v.contains("tcc_error") ? " · TCC 离线" : " · TCC 协作"));
    }
    void finished(int code) {
        auto args = backend.arguments();
        auto output = backend.readAllStandardOutput();
        auto error = backend.readAllStandardError();
        bool write = writing;
        writing = false;
        auto doc = QJsonDocument::fromJson(output);
        if (code != 0 || backend.exitStatus() != QProcess::NormalExit || (!write && doc.isNull())) {
            feedback.setText(error.isEmpty() ? "后端返回异常，请刷新。"
                                             : QString::fromUtf8(error).trimmed());
            if (args.first() == "fan")
                result.setText("本次模拟不可用");
        } else if (write) {
            result.clear();
            feedback.setText("已回读软件状态。功耗限制可能延迟几秒变化。");
        } else if (args.first() == "profile") {
            profiles.clear();
            for (auto p : doc.array()) {
                auto obj = p.toObject();
                profiles.addItem(obj["name"].toString() + "  /  " +
                                     display(obj["odmProfile"].toObject()["name"]),
                                 obj["id"].toString());
            }
            profiles.setCurrentIndex(-1);
        } else if (args.first() == "fan") {
            auto v = doc.object();
            auto pair = [&](QString k) {
                auto a = v[k].toArray();
                return display(a.at(0)) + " / " + display(a.at(1));
            };
            result.setText(QString("%1 · %2 °C\n独立 %3    交叉 %4（%）")
                               .arg(display(v["profile"]), pair("temp_c"), pair("independent_pct"),
                                    pair("cross_pct")));
            feedback.clear();
        } else
            updateStatus(doc.object());
        busy(false);
        if (write || args.value(1) == "list")
            run({"status", "--json"});
    }

  public:
    Panel() {
        desktop::stylePanel(this);
        apply.setObjectName("primary");
        stamp.setObjectName("badge");
        setWindowTitle("Clevo 控制中心");
        auto root = new QVBoxLayout(this);
        root->setContentsMargins(22, 18, 22, 18);
        root->setSpacing(12);
        auto header = new QHBoxLayout;
        title.setText("读取硬件…");
        auto font = title.font();
        font.setBold(true);
        font.setPointSizeF(font.pointSizeF() * 1.4);
        title.setFont(font);
        header->addWidget(&title, 1);
        header->addWidget(&stamp);
        header->addWidget(&refresh);
        root->addLayout(header);
        auto section = [&](QString name) {
            auto box = new QGroupBox(name);
            root->addWidget(box);
            auto layout = new QVBoxLayout(box);
            layout->setSpacing(10);
            return layout;
        };
        auto perf = section("性能与散热");
        perf->addWidget(&sensors);
        perf->addWidget(&current);
        auto row = new QHBoxLayout;
        profiles.setAccessibleName("目标方案");
        profiles.setPlaceholderText("选择目标方案…");
        row->addWidget(&profiles, 1);
        row->addWidget(&apply);
        perf->addLayout(row);
        auto power = section("电池保护");
        auto controls = new QHBoxLayout;
        controls->addWidget(&battery, 1);
        controls->addWidget(&charge);
        power->addLayout(controls);
        auto sim = section("风扇预演 · CPU / GPU · 不写入硬件");
        sim->addWidget(&result);
        sim->addWidget(&preview, 0, Qt::AlignLeft);
        result.setText("使用当前方案的自定义曲线，比较三种联动方式。");
        feedback.setWordWrap(true);
        feedback.setMinimumHeight(fontMetrics().height() * 2);
        root->addWidget(&feedback);
        for (auto label : {&feedback, &current, &result, &sensors, &battery, &title})
            label->setTextFormat(Qt::PlainText);
        for (auto button : {&refresh, &apply, &charge, &preview})
            button->setMinimumHeight(44);
        profiles.setMinimumHeight(44);
        connect(&backend, &QProcess::finished, this, &Panel::finished);
        connect(&backend, &QProcess::errorOccurred, this, [this](auto err) {
            if (err == QProcess::FailedToStart) {
                writing = false;
                busy(false);
                feedback.setText("无法启动同目录下的 clevoctl");
            }
        });
        connect(&profiles, &QComboBox::currentIndexChanged, this, [this](int i) {
            apply.setEnabled(i >= 0 && backend.state() == QProcess::NotRunning);
        });
        connect(&apply, &QPushButton::clicked, this,
                [this] { run({"profile", "set", profiles.currentData().toString()}, true); });
        connect(&charge, &QPushButton::clicked, this, [this] {
            auto mode = chargeMode;
            timer.stop();
            auto answer = QMessageBox::question(
                this, "更改充电模式", charge.text() + "？此操作会修改固件充电设置。",
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (answer == QMessageBox::Yes)
                run({"charge", mode == "Custom" ? "standard" : "custom"}, true);
            timer.start();
        });
        connect(&preview, &QPushButton::clicked, this, [this] { run({"fan", "preview"}); });
        connect(&refresh, &QPushButton::clicked, this, [this] {
            feedback.clear();
            run({"profile", "list", "--json"});
        });
        connect(&timer, &QTimer::timeout, this, [this] {
            if (isVisible() && !isMinimized())
                run({"status", "--json"});
        });
        timer.start(5000);
        run({"profile", "list", "--json"});
        resize(570, 540);
    }
};

#include <QFileInfo>
int runNative(QApplication &app);
// Keep wheel scrolling on the page even when an input has keyboard focus.
class PageWheelFilter final : public QObject {
    bool eventFilter(QObject *object, QEvent *event) override {
        if (event->type() != QEvent::Wheel)
            return false;
        auto w = qobject_cast<QWidget *>(object);
        if (!w || qobject_cast<QScrollBar *>(w))
            return false;
        if (!qobject_cast<QComboBox *>(w) && !qobject_cast<QAbstractSpinBox *>(w) &&
            !qobject_cast<QAbstractSlider *>(w) && !qobject_cast<QTabBar *>(w))
            return false;
        for (auto parent = w->parentWidget(); parent; parent = parent->parentWidget()) {
            if (auto page = qobject_cast<QScrollArea *>(parent)) {
                auto wheel = static_cast<QWheelEvent *>(event);
                auto viewport = page->viewport();
                QWheelEvent forwarded(
                    viewport->mapFromGlobal(wheel->globalPosition()), wheel->globalPosition(),
                    wheel->pixelDelta(), wheel->angleDelta(), wheel->buttons(), wheel->modifiers(),
                    wheel->phase(), wheel->inverted(), wheel->source(), wheel->pointingDevice());
                QApplication::sendEvent(viewport, &forwarded);
                break;
            }
        }
        event->accept();
        return true;
    }
};

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    PageWheelFilter wheelFilter;
    app.installEventFilter(&wheelFilter);
    if (QFileInfo::exists("/run/clevoctl/control") ||
        QFileInfo::exists("/etc/systemd/system/multi-user.target.wants/clevoctl.service") ||
        app.arguments().contains("--tray"))
        return runNative(app);
    Panel panel;
    panel.show();
    if (app.arguments().contains("--smoke-test"))
        QTimer::singleShot(1500, &app,
                           [&] { app.exit(panel.findChild<QComboBox *>()->count() > 0 ? 0 : 1); });
    return app.exec();
}
