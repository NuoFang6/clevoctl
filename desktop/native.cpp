#include "battery.hpp"
#include "cycle.hpp"
#include "hotkeys.hpp"
#include "keyboard.hpp"
#include <KGlobalAccel>
#include <QFileSystemWatcher>
#include "guide.hpp"
#include "offsets.hpp"
#include "tray.hpp"
#include "theme.hpp"
#include <KDBusService>
#include <QApplication>
#include <QCloseEvent>
#include <QColorDialog>
#include <QDBusConnectionInterface>
#include <QFileDialog>
#include <QFileInfo>
#include <QHideEvent>
#include <QJsonDocument>
#include <QProcess>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QShortcut>
#include <QShowEvent>
#include <QStandardPaths>
#include <QTabBar>
#include <QTabWidget>
#include <QTime>
#include <QTimer>
#include <QWheelEvent>
#include <utility>
#include <memory>

namespace {
QString str(QJsonValue v) {
    return v.isNull() || v.isUndefined() ? QStringLiteral("—") : v.toVariant().toString();
}
QLabel *note(QString s) {
    auto l = new QLabel(s);
    l->setObjectName("caption");
    l->setWordWrap(true);
    l->setTextFormat(Qt::PlainText);
    return l;
}
QVBoxLayout *group(QVBoxLayout *parent, QString name) {
    auto box = new QFrame;
    box->setObjectName("card");
    parent->addWidget(box);
    auto layout = new QVBoxLayout(box);
    layout->setContentsMargins(20, 17, 20, 17);
    layout->setSpacing(13);
    auto title = new QLabel(name);
    title->setObjectName("section");
    layout->addWidget(title);
    return layout;
}
class NativePanel : public QWidget {
    QProcess proc;
    QTimer timer, editTimer, eventTimer, batteryTimer;
    std::function<void()> afterRead;
    bool canAct() const {
        return !writing && !reviewing && !afterRead &&
               (proc.state() == QProcess::NotRunning || proc.arguments().value(0) == "status");
    }
    QTabWidget tabs;
    desktop::battery::Panel batteryPanel;
    desktop::battery::Banner batteryWarning;
    QPushButton batteryChip;
    void showBattery() {
        tabs.setCurrentIndex(3);
        openWindow();
    }
    void batteryStatus(bool history, bool demo = false) {
        auto reading = batteryPanel.refresh(history, demo);
        if (demo)
            heading.setText("CV15S  ·  模拟离电");
        batteryWarning.display(reading, tabs.currentIndex() == 3);
        if (!smoke && reading.level >= 2 && isVisible() && !isMinimized()) {
            if (!batteryTimer.isActive())
                batteryTimer.start(1000);
        } else
            batteryTimer.stop();
        if (batteryChip.property("urgent").toBool() != (reading.level >= 2)) {
            batteryChip.setProperty("urgent", reading.level >= 2);
            batteryChip.style()->unpolish(&batteryChip);
            batteryChip.style()->polish(&batteryChip);
        }
        batteryChip.setText(reading.chip);
        batteryChip.setAccessibleName("电池 · " + reading.chip);
        if (tray)
            tray->setBattery(reading.chip, reading.title, reading.level);
    }
    QFileSystemWatcher signalsDir;
    QCheckBox osd{"显示风扇、方案、摄像头与跟色开关变化"},
        lockOsd{"显示 Caps Lock、Num Lock 和 Scroll Lock 开关状态"},
        backlightOsd{"补充键盘亮度提示（KDE 已提示时无需开启）"};
    QPushButton resumeFan{"恢复方案散热"};
    bool refreshQueued = false, gaugeQueued = false;
    QComboBox gaugeMode;
    QPushButton chooseCycle{"选择与排序…"};
    QLabel cycleSummary;
    desktop::AccentToggle accent;
    desktop::KeyboardTimer keyboardTimer;
    desktop::LockLights lockLights;
    void syncCycle() {
        auto names = desktop::cycleNames(config.value("profiles").toObject());
        for (auto &key : names)
            key = profileLabel(key);
        cycleSummary.setVisible(gaugeMode.currentData() == "rotate");
        cycleSummary.setText(names.size() < 2 ? QString("请选取至少两个已保存的方案")
                                              : names.join(" → "));
        chooseCycle.setEnabled(!config.isEmpty());
    }
    void gauge() {
        if (reviewing || writing) {
            if (osd.isChecked())
                desktop::Osd{"computer-laptop", "操作进行中，未切档"}.show();
            return;
        }
        if (proc.state() != QProcess::NotRunning) {
            gaugeQueued = true;
            return;
        }
        if (gaugeMode.currentData() == "rotate") {
            auto order = desktop::cycleNames(config.value("profiles").toObject());
            if (order.size() < 2) {
                if (osd.isChecked())
                    desktop::Osd{"computer-laptop", "请在设置中选择至少两个 Fn+3 方案"}.show();
                return;
            }
            request(
                {"profile", "rotate", "-"}, true,
                QJsonDocument(QJsonArray::fromStringList(order)).toJson(QJsonDocument::Compact));
        } else
            request({"profile", gaugeMode.currentData().toString()}, true);
    }
    Editor editor;
    desktop::Offsets offsets;
    desktop::Dashboard dashboard;
    std::unique_ptr<desktop::Tray> tray;
    QCheckBox login{"登录 KDE 时启动托盘"}, stay{"关闭主窗口时保留托盘"};
    QPushButton retry{"刷新"}, exportButton{"导出当前配置…"}, importButton{"导入方案…"};
    bool quitting = false, online = false;
    QString validation;
    QPushButton saveBindings{"保存电源绑定…"}, saveAll{"保存全部…"};
    bool reviewing = false;
    QWidget *bindingCard = nullptr;
    bool dirty() { return !config.isEmpty() && editor.value() != config; }
    bool allowDiscard() {
        return !dirty() ||
               QMessageBox::question(this, "未保存的方案", "有未保存的改动。放弃这些改动？",
                                     QMessageBox::Discard | QMessageBox::Cancel,
                                     QMessageBox::Cancel) == QMessageBox::Discard;
    }
    void exitPanel() {
        if (writing || offsets.busy() || !allowDiscard())
            return;
        quitting = true;
        QCoreApplication::quit();
    }
    void showEvent(QShowEvent *e) override {
        QWidget::showEvent(e);
        timer.start(3000);
        if (!last.isEmpty())
            poll();
    }
    void hideEvent(QHideEvent *e) override {
        QWidget::hideEvent(e);
        timer.start(30000);
    }
    void syncEditor() {
        if (config.isEmpty() || writing || reviewing)
            return;
        const auto draft = editor.value();
        const auto key = editor.selected();
        const auto saved = config.value("profiles").toObject(),
                   profiles = draft["profiles"].toObject();
        editor.markDrafts(saved, profiles);
        const bool changed = profiles.value(key) != saved.value(key);
        const auto active = last.value("profile").toString();
        const QJsonObject live{
            {"mode", last.value("odm_readback").toString(last.value("odm_request").toString())},
            {"fan", last.value("fan")}};
        editStatus.setText(
            (active.isEmpty()
                 ? QString("运行状态读取中")
                 : "运行：" + desktop::summaryLine(active, live,
                                                   last.value("hold").toBool() &&
                                                       !last.value("fan_override").isString())) +
            "\n编辑：" + desktop::summaryLine(key, profiles.value(key).toObject()) +
            (changed ? "  *" : ""));
        bool bindings =
            draft["ac"] != config.value("ac") || draft["battery"] != config.value("battery");
        tabs.setTabText(4, bindings ? "设置 *" : "设置");
        tabs.setTabText(1, draft["profiles"] != config.value("profiles") ? "方案与曲线 *"
                                                                         : "方案与曲线");
        validation = changed ? Editor::validation(desktop::scopedDraft(config, draft, key,
                                                                       desktop::Scope::Profile))
                             : QString{};
        const bool ready = online && canAct();
        editor.save.setEnabled(ready && changed && validation.isEmpty());
        saveBindings.setEnabled(ready && bindings);
        saveAll.setEnabled(ready && draft != config);
        saveAll.setVisible(draft != config &&
                           desktop::scopedDraft(config, draft, key, desktop::Scope::Profile) !=
                               draft);
        if (!validation.isEmpty()) {
            feedback.setText(validation);
            feedback.setProperty("validation", true);
        } else if (feedback.property("validation").toBool()) {
            feedback.clear();
            feedback.setProperty("validation", false);
        }
    }
    void setupTray() {
        tray = std::make_unique<desktop::Tray>([this] { openWindow(); },
                                               [this] {
                                                   if (isVisible() && !isMinimized())
                                                       hide();
                                                   else
                                                       openWindow();
                                               },
                                               [this] { exitPanel(); },
                                               [this] { showBattery(); },
                                               [this](QStringList args) { request(args, true); });
    }

    QLabel heading, stamp, profile, thermal, limits, gpu, battery, keyboard, camera, feedback,
        fault;
    QComboBox selection, start, end;
    QPushButton apply{"临时切换"}, follow{"恢复电源联动"}, autoFan{"交还固件散热"},
        camButton{"切换摄像头"}, color{"选择键盘颜色…"}, standard{"标准充电"},
        custom{"应用充电范围"};
    QLabel chargeHint, editStatus;
    QColor led;
    bool chargeReady = false;
    void chargeActions() {
        bool valid = start.currentText().toInt() < end.currentText().toInt();
        bool active = last.value("battery").toObject()["mode"] == "Custom";
        bool ready = online && chargeReady && canAct();
        custom.setEnabled(ready && valid);
        standard.setEnabled(ready && active);
        chargeHint.setText(!chargeReady ? "无法读取充电设置"
                           : !valid     ? "起充电量必须低于停止电量"
                           : !active    ? "标准模式不执行已存阈值。观察电量跳变期间，建议保持标准充电。"
                                        : "低于起点才开始充电，达到终点停止。不会主动放电。");
    }
    QJsonObject last, config, pending;
    bool writing = false, smoke = false;
    void closeEvent(QCloseEvent *event) override {
        if (writing || offsets.busy()) {
            event->ignore();
            return;
        }
        if (!smoke)
            QSettings().setValue("geometry", saveGeometry());
        if (!quitting && tray && stay.isChecked() &&
            QDBusConnection::sessionBus()
                .interface()
                ->isServiceRegistered("org.kde.StatusNotifierWatcher")
                .value()) {
            event->ignore();
            hide();
            return;
        }
        if (!allowDiscard()) {
            event->ignore();
            return;
        }
        event->accept();
        QCoreApplication::quit();
    }
    QLabel ecoStatus{"低电限频中    ·    CPU 最大性能 42%    /    Intel 核显上限 1050 MHz"};
    QCheckBox batteryProtect{"压降时自动切换并锁定省电档"};
    QLabel protectionState;
    void protectionActions(bool pendingWrite) {
        const bool locked = last["battery_locked"].toBool();
        const bool enabled = !pendingWrite && online && !locked;
        batteryProtect.setEnabled(enabled && last["battery_protection"].isString());
        selection.setEnabled(enabled);
        follow.setEnabled(enabled);
        apply.setEnabled(enabled && selection.currentIndex() >= 0);
    }
    void busy(bool value) {
        keyboardTimer.setBusy(value || !online);
        for (auto b : {&follow, &autoFan, &resumeFan})
            b->setEnabled(!value && online);
        if (tray)
            tray->busy(value || !online);
        if (!value) {
            chargeActions();
            color.setEnabled(online && led.isValid());
        }
        retry.setEnabled(!value);
        editor.reload.setEnabled(!value);
        importButton.setEnabled(!value && online);
        exportButton.setEnabled(!value && !config.isEmpty());
        camButton.setEnabled(!value && online && last.value("camera").isBool());
        protectionActions(value);
        editor.setEnabled(!config.isEmpty() && !writing);
        bindingCard->setEnabled(!config.isEmpty() && !writing);
        if (value) {
            for (auto b : {&color, &standard, &custom, &editor.save, &saveAll})
                b->setEnabled(false);
            saveBindings.setEnabled(false);
        }
        if (!value)
            syncEditor();
    }
    void review(desktop::Scope scope) {
        pending = desktop::scopedDraft(config, editor.value(), editor.selected(), scope);
        const auto profiles = pending.value("profiles").toObject();
        if (!profiles.contains(pending.value("ac").toString()) ||
            !profiles.contains(pending.value("battery").toString())) {
            feedback.setText("绑定包含新方案，请先保存该方案，或在方案页选择保存全部。");
            return;
        }
        auto error = Editor::validation(pending);
        if (!error.isEmpty()) {
            feedback.setText(error);
            return;
        }
        sendReview({});
    }
    void sendReview(QJsonObject expected) {
        QJsonObject payload{{"base", config}, {"draft", pending}};
        if (!expected.isEmpty())
            payload["expected"] = expected;
        request({"config", "review", "-"}, true,
                QJsonDocument(payload).toJson(QJsonDocument::Compact));
        feedback.setText(expected.isEmpty() ? "正在核对…" : "正在保存…");
    }
    void request(QStringList args, bool write = false, QByteArray input = {}) {
        if (reviewing || afterRead)
            return;
        const bool reading = args.value(0) == "status";
        if (proc.state() != QProcess::NotRunning) {
            if (!reading && canAct()) {
                afterRead = [this, args, write, input] { request(args, write, input); };
                busy(true);
            }
            return;
        }
        writing = write;
        if (!reading)
            busy(true);
        if (write)
            feedback.setText("正在应用…");
        proc.start(QCoreApplication::applicationDirPath() + "/clevoctl", args);
        if (!input.isEmpty()) {
            proc.write(input);
            proc.closeWriteChannel();
        }
    }
    void poll() {
        const bool shown = isVisible() && !isMinimized();
        batteryStatus(shown && tabs.currentIndex() == 3);
        const int interval = !shown                     ? 30000
                             : tabs.currentIndex() == 2 ? 1500
                             : tabs.currentIndex() == 4 ? 15000
                                                        : 3000;
        if (timer.interval() != interval)
            timer.setInterval(interval);
        if (shown || tray) {
            if (config.isEmpty())
                request({"config", "show"});
            else
                request({"status", "--json"});
        }
    }
    static void expandCurves(QJsonObject &c) {
        auto profiles = c.value("profiles").toObject();
        for (auto key : profiles.keys()) {
            auto p = profiles.value(key).toObject();
            for (auto side : {"cpu", "gpu"}) {
                auto a = p.value(side).toArray();
                if (a.size() == 7) {
                    auto first = a.first();
                    a.prepend(first);
                    a.prepend(first);
                    p[side] = a;
                }
            }
            profiles[key] = p;
        }
        c["profiles"] = profiles;
    }
    void showConfig(QJsonObject c, bool reload) {
        expandCurves(c);
        config = c;
        syncCycle();
        if (tray)
            tray->setProfiles(c);
        if (reload)
            editor.load(c, last.value("profile").toString());
        selection.clear();
        for (auto name : c["profiles"].toObject().keys())
            selection.addItem(profileLabel(name), name);
        selection.setCurrentIndex(-1);
    }
    void updateStatus(QJsonObject v) {
        keyboardTimer.sample(v);
        if (!smoke && (!online || last.value("keyboard_rgb") != v.value("keyboard_rgb") ||
                       last.value("brightness") != v.value("brightness")))
            lockLights.changed();
        if (!smoke && online &&
            (proc.arguments().value(0) == "status" || proc.arguments().value(0) == "profile" ||
             proc.arguments().value(0) == "fan") &&
            osd.isChecked())
            desktop::hotkeyChange(last, v, backlightOsd.isChecked()).show();
        if (!smoke && signalsDir.directories().isEmpty())
            signalsDir.addPath("/run/clevoctl");
        if (!online && !last.isEmpty())
            feedback.clear();
        if (last.isEmpty() && !dirty())
            editor.load(config, v.value("profile").toString());
        online = true;
        dashboard.sample(v);
        batteryPanel.limits(v);
        ecoStatus.setVisible(v["low_battery_limits"].toBool());
        editor.sample(v);
        if (tray)
            tray->update(v);
        auto b = v["battery"].toObject();
        offsets.sample(v);
        heading.setText(QString("%1   ·   %2")
                            .arg(str(v["model"]), b["ac"] == 1   ? "已接电源"
                                                  : b["ac"] == 0 ? "使用电池"
                                                                 : "供电未知"));
        stamp.setText("已连接   " + QTime::currentTime().toString("HH:mm:ss"));
        const bool locked = v["battery_locked"].toBool();
        const auto protection = v["battery_protection"].toString();
        batteryProtect.setChecked(!protection.isEmpty() && protection != "off");
        const QString why = protection == "low" ? "实测低压" : protection == "near" ? "接近提醒线" : "电压急降";
        protectionState.setText(locked ? why + (v["odm_readback"] == "power_saving"
                                     ? " · 已锁定省电档，接电后恢复插电方案"
                                     : " · 已禁止切档，省电档未确认，请立即接电")
                                : protection.isEmpty() ? "后台不支持动态保护"
                                : protection == "off" ? "自动降档已关闭，独立低压关机策略不变"
                                                       : "离电时监测电压，触发后只能接电解锁");
        profile.setText(profileLabel(str(v["profile"])) + (locked ? " · 压降锁定" : ""));
        thermal.setText(QString("%1     /     %2     /     %3")
                            .arg(v["follow"].toBool() ? "随电源切换" : "临时使用", firmwareLabel(v),
                                 v["hold"].toBool() && !v["fan_override"].isString()
                                     ? QString("已交还固件")
                                     : modeLabel(str(v["fan"]))));
        limits.setText("CPU 能效偏好   ·   " + str(v["epp"]));
        fault.setText(v["fault"].toString());
        bool external = v.value("fan_override").isString();
        resumeFan.setVisible(external || v.value("hold").toBool() ||
                             v.value("ec_mode_matches") == false);
        if (external) {
            fault.setText(fault.text() + " 当前回读：" + modeLabel(v["fan"].toString()) +
                          "；原请求：" + modeLabel(v["fan_request"].toString()) +
                          "。Fn+1 或外部控制可能改变散热，方案未改写。");
        } else if (v.value("ec_mode_matches") == false)
            fault.setText(fault.text() + QString(" EC 回读 0x%1 与请求不一致，请检查当前散热模式。")
                                             .arg(v["ec_mode_raw"].toInt(), 2, 16, QChar('0')));
        if (v["odm_readback"].isString() && v["odm_readback"] != v["odm_request"]) {
            fault.setText(fault.text() + " 固件实际为" + firmwareLabel(v) + "，方案请求" +
                          modeLabel(str(v["odm_request"])) + "档。");
            resumeFan.show();
        }
        fault.setVisible(!fault.text().isEmpty());
        gpu.setText(QString("RTX 4060 Laptop   ·   ") + (v["gpu_runtime"] == "suspended" ? "休眠"
                                                         : v["gpu_runtime"] == "active"
                                                             ? "活动"
                                                             : "状态未知"));
        battery.setText(QString("%1    ·    已存范围 %2 – %3%")
                            .arg(b["mode"] == "Custom"     ? "范围充电已开启"
                                 : b["mode"] == "Standard" ? "标准充电（不限充）"
                                                           : "模式未知",
                                 str(b["start"]), str(b["end"])));
        auto previous = last.value("battery").toObject();
        int a = start.findText(str(b["start"])), z = end.findText(str(b["end"]));
        chargeReady = a >= 0 && z >= 0 && (b["mode"] == "Standard" || b["mode"] == "Custom");
        if (!chargeReady || previous["start"] != b["start"] || previous["end"] != b["end"] ||
            previous["mode"] != b["mode"] || proc.arguments().value(0) == "charge") {
            start.setCurrentIndex(chargeReady ? a : -1);
            end.setCurrentIndex(chargeReady ? z : -1);
        }
        if (last.isEmpty() || last.value("keyboard_rgb") != v.value("keyboard_rgb")) {
            auto rgb = v["keyboard_rgb"].toString().simplified().split(' ');
            led = QColor();
            if (rgb.size() == 3) {
                bool r, g, bOk;
                QColor value(rgb[0].toInt(&r), rgb[1].toInt(&g), rgb[2].toInt(&bOk));
                if (r && g && bOk && value.isValid())
                    led = value;
            }
            QPixmap chip(22, 22);
            chip.fill(led);
            color.setIcon(led.isValid() ? QIcon(chip) : QIcon());
        }
        keyboard.setText(
            QString("%1     ·     亮度 %2（KDE 管理）")
                .arg(led.isValid() ? led.name().toUpper() : "颜色未知",
                     v["brightness"].isDouble()
                         ? QString::number(qRound(v["brightness"].toDouble() * 100 / 255)) + "%"
                         : "未知"));
        keyboard.setToolTip("RGB   " + str(v["keyboard_rgb"]));
        camera.setText(v["camera"].isBool()
                           ? (v["camera"].toBool() ? "摄像头已开启" : "摄像头已关闭")
                           : "摄像头状态不可用");
        camButton.setText(v["camera"].toBool() ? "关闭摄像头" : "开启摄像头");
        last = v;
        protectionActions(!canAct());
    }
    void finish(int code) {
        auto args = proc.arguments();
        auto out = QJsonDocument::fromJson(proc.readAllStandardOutput()).object();
        auto error = QString::fromUtf8(proc.readAllStandardError()).trimmed();
        const auto before = last;
        const bool connected = online;
        bool write = writing;
        writing = false;
        if (code != 0 || proc.exitStatus() != QProcess::NormalExit || out.isEmpty()) {
            feedback.setText(error.isEmpty() ? "无法连接独立后台。请检查 clevoctl.service。"
                                             : error);
            if (args.first() == "status" || args.value(1) == "show") {
                online = false;
                batteryPanel.limits({});
                ecoStatus.hide();
                stamp.setText("离线 · 保留上次读数");
            }
            if (tray)
                tray->error(feedback.text());
        } else if (args == QStringList{"config", "show"}) {
            showConfig(out, true);
            feedback.clear();
        } else if (args.value(1) == "review" && out.value("apply").isBool()) {
            reviewing = true;
            const bool confirmed =
                desktop::confirmSave(this, config, pending, out, pending != editor.value());
            reviewing = false;
            if (confirmed) {
                sendReview(out);
                return;
            }
            feedback.setText("已取消保存，草稿保留");
        } else if (out["backend"] == "native") {
            if (args.first() == "config")
                showConfig(pending, false);
            updateStatus(out);
            if (write)
                feedback.setText(args.first() == "config"
                                     ? (dirty() ? "已保存所选修改，其他草稿仍未保存" : "已保存")
                                 : args.first() == "offset" ? "偏移请求已提交，请查看回读"
                                                            : "已应用");
        } else {
            feedback.setText("后台已变更，请重新打开面板。");
        }
        if (afterRead) {
            auto action = std::exchange(afterRead, {});
            if (online) {
                action();
                return;
            }
        }
        if (!online || !connected || args.first() != "status") {
            busy(false);
        } else {
            if (before.value("battery") != last.value("battery"))
                chargeActions();
            color.setEnabled(led.isValid());
            camButton.setEnabled(last.value("camera").isBool());
            for (auto key :
                 {"profile", "odm_request", "odm_readback", "fan", "hold", "fan_override"})
                if (before.value(key) != last.value(key)) {
                    syncEditor();
                    break;
                }
        }
        if (gaugeQueued) {
            gaugeQueued = false;
            gauge();
            return;
        }
        if (refreshQueued) {
            refreshQueued = false;
            QTimer::singleShot(0, this, [this] { poll(); });
        }
        if (args == QStringList{"config", "show"} && !out.isEmpty())
            request({"status", "--json"});
        else if (write && code == 0)
            QTimer::singleShot(6500, this, [this] { poll(); });
    }
    QVBoxLayout *page(QString title) {
        auto body = new QWidget;
        auto root = new QVBoxLayout(body);
        root->setSpacing(14);
        root->setContentsMargins(16, 16, 16, 16);
        auto scroll = new QScrollArea;
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidget(body);
        QStringList icons = {"view-statistics", "configure", "input-keyboard", "battery",
                             "preferences-system"};
        tabs.addTab(scroll, QIcon::fromTheme(icons.value(tabs.count())), title);
        return root;
    }
    void overview() {
        auto root = page("概览");

        auto plans = group(root, "当前方案");
        auto title = new QHBoxLayout;
        plans->addLayout(title);
        title->addWidget(&profile, 1);
        thermal.setObjectName("badge");
        title->addWidget(&thermal);
        auto row = new QHBoxLayout;
        plans->addLayout(row);
        selection.setAccessibleName("临时方案");
        selection.setPlaceholderText("选择临时方案…");
        row->addWidget(&selection, 1);
        row->addWidget(&apply);
        row->addWidget(&follow);
        row->addWidget(&autoFan);
        plans->addWidget(&resumeFan);
        resumeFan.hide();
        resumeFan.setToolTip("重新应用已保存的运行方案，保留临时选择或电源联动，不提交草稿。");
        connect(&resumeFan, &QPushButton::clicked, this,
                [this] { request({"fan", "resume"}, true); });
        limits.setToolTip("EPP 是系统电源策略的性能与节能偏好，并非功耗上限。由 KDE 和系统管理。");
        gpu.setToolTip(
            "活动仅表示独显未休眠，不代表游戏正在使用它。面板不会为了读取功耗而唤醒它。");
        follow.setToolTip("结束临时选择并恢复当前供电方式绑定的默认方案。");
        apply.setToolTip("仅使用到下次切换电源或重启后台");
        autoFan.setToolTip("切档、切换电源或保存会改变当前散热的设置后恢复方案。");
        ecoStatus.setObjectName("badge");
        ecoStatus.setWordWrap(true);
        ecoStatus.hide();
        root->addWidget(&ecoStatus);
        root->addWidget(&dashboard, 1);
        auto footer = new QHBoxLayout;
        root->addLayout(footer);
        footer->addWidget(&gpu);
        footer->addStretch();
        footer->addWidget(&limits);
        connect(&selection, &QComboBox::currentIndexChanged, this,
                [this](int) { protectionActions(!canAct()); });
        connect(&apply, &QPushButton::clicked, this,
                [this] { request({"profile", "set", selection.currentData().toString()}, true); });
        connect(&follow, &QPushButton::clicked, this,
                [this] { request({"profile", "follow"}, true); });
        connect(&autoFan, &QPushButton::clicked, this, [this] { request({"fan", "auto"}, true); });
    }
    void devices() {
        auto root = page("设备");
        color.setToolTip("手动选色不改亮度。Fn+小键盘 / 切换 KDE 跟色；开启时 KDE 可在主题变化时重新配色。");
        auto device = [root](QString title, QLabel *status, QPushButton *button) {
            auto card = group(root, title);
            auto line = new QHBoxLayout;
            card->addLayout(line);
            line->addWidget(status, 1);
            line->addWidget(button);
            return card;
        };
        auto lights = device("键盘灯光    /    单区 RGB", &keyboard, &color);
        lights->addWidget(&keyboardTimer);
        keyboardTimer.submit = [this](int n) {
            request({"keyboard-timeout", QString::number(n)}, true);
        };
        auto lockButton = new QPushButton("锁定键背光提示…");
        auto lockRow = new QHBoxLayout;
        lockRow->addWidget(note("Caps / Scroll / Num Lock 可临时改变底色，不改变亮度。"), 1);
        lockRow->addWidget(lockButton);
        lights->addLayout(lockRow);
        connect(lockButton, &QPushButton::clicked, this, [this] { lockLights.edit(this); });
        lockLights.error = [this](const QString &message) { feedback.setText(message); };
        lockLights.notify = [](Qt::Key key, bool locked) {
            desktop::lockChange(key, locked).show();
        };
        device("摄像头    /    关闭会中断视频通话", &camera, &camButton);
        auto gpuCard = group(root, "RTX 4060  ·  性能状态 P0 频率偏移");
        offsets.submit = [this](QStringList args) { request(args, true); };
        gpuCard->addWidget(&offsets);
        gpuCard->addWidget(note("仅插电性能档可开启。同档位切换方案不影响超频；拔电、离开性能档或重"
                                "启后关闭，不会自动重开。手动读取会唤醒独显。"));
        gpuCard->addWidget(note("独显闲置时由 Linux 自动休眠（Runtime D3）。低电限频只针对 CPU 和 Intel 核显，不修改 RTX 4060 功率上限。"));
        root->addStretch();
        connect(&camButton, &QPushButton::clicked, this,
                [this] { request({"camera", last["camera"].toBool() ? "off" : "on"}, true); });
        connect(&color, &QPushButton::clicked, this, [this] {
            auto initial = lockLights.original(led);
            auto c = QColorDialog::getColor(initial, this, "键盘底色");
            if (!c.isValid() || c == initial)
                return;
            if (initial != lockLights.original(led) || !online ||
                proc.state() != QProcess::NotRunning) {
                feedback.setText("颜色已被外部更改或正在同步，请确认最新颜色后重选。");
                return;
            }
            request({"color", QString::number(c.red()), QString::number(c.green()),
                     QString::number(c.blue())},
                    true);
        });
    }
    void batteryPage() {
        auto root = page("电池");
        root->addWidget(&batteryPanel);
        auto guard = group(root, "压降自动切档   /   不影响独立关机保护");
        guard->addWidget(&batteryProtect);
        guard->addWidget(&protectionState);
        protectionState.setWordWrap(true);
        batteryProtect.setEnabled(false);
        batteryProtect.setToolTip("离电急降、逼近 14 V 或实测低压时切换到省电档。电压回升不会自动解锁。");
        connect(&batteryProtect, &QCheckBox::clicked, this, [this](bool enabled) {
            batteryProtect.setChecked(!enabled);
            if (!enabled && QMessageBox::question(this, "关闭压降自动保护",
                    "关闭后重载压降将不再自动切换省电档。仍保留低压提醒和关机保护。",
                    QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
                return;
            request({"battery-protection", enabled ? "on" : "off"}, true);
        });
        auto bat = group(root, "充电策略   /   FlexiCharger");
        bat->addWidget(&battery);
        auto row = new QHBoxLayout;
        bat->addLayout(row);
        for (int n : {40, 50, 60, 70, 80, 95})
            start.addItem(QString::number(n));
        for (int n : {60, 70, 80, 90, 100})
            end.addItem(QString::number(n));
        start.setToolTip("电量低于起点才开始充电。必须低于停止电量。只有应用充电范围后才启用。");
        end.setToolTip("达到停止电量后不再充电。当前电量高于此值时不会主动放电。");
        standard.setToolTip("退出范围充电，保留固件中已保存的起点和终点。");
        custom.setToolTip("把两个阈值写入固件并启用范围充电。外部修改后会同步显示。");
        start.setAccessibleName("开始充电百分比");
        end.setAccessibleName("停止充电百分比");
        row->addWidget(new QLabel("起充 (%)"));
        row->addWidget(&start);
        row->addWidget(new QLabel("停止 (%)"));
        row->addWidget(&end);
        row->addStretch();
        row->addWidget(&custom);
        row->addWidget(&standard);
        chargeHint.setWordWrap(true);
        bat->addWidget(&chargeHint);
        for (auto box : {&start, &end})
            connect(box, &QComboBox::currentIndexChanged, this, [this] { chargeActions(); });
        root->addStretch();
        connect(&custom, &QPushButton::clicked, this, [this] {
            if (start.currentText().toInt() >= end.currentText().toInt()) {
                feedback.setText("开始阈值必须低于停止阈值。");
                return;
            }
            const auto a = start.currentText(), b = end.currentText();
            if (QMessageBox::question(this, "启用范围充电",
                    QString("将启用 %1% – %2% 充电范围，阈值会保存到固件。\n正在排查电量跳变时建议保持标准充电。继续吗？").arg(a,b),
                    QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes)
                return;
            if (!online || a != start.currentText() || b != end.currentText()) {
                feedback.setText("充电设置已变化，请重新确认。");
                return;
            }
            request({"charge", a, b}, true);
        });
        connect(&standard, &QPushButton::clicked, this,
                [this] { request({"charge", "standard"}, true); });
    }
    void desktop() {
        auto root = page("设置");
        auto binding = group(root, "全局 · 电源自动切换");
        bindingCard = binding->parentWidget();
        auto choices = new QHBoxLayout;
        binding->addLayout(choices);
        editor.addBindings(choices);
        auto applyRow = new QHBoxLayout;
        binding->addLayout(applyRow);
        applyRow->addWidget(
            note("只保存绑定，使用已保存的方案内容。联动时修改当前供电的绑定会切换运行方案。"), 1);
        applyRow->addWidget(&saveBindings);
        connect(&saveBindings, &QPushButton::clicked, this,
                [this] { review(desktop::Scope::Bindings); });
        auto ui = group(root, "面板与托盘");
        ui->addWidget(&login);
        ui->addWidget(&stay);
        auto keys = new QHBoxLayout;
        keys->addWidget(new QLabel("Fn+3 切换方案"));
        gaugeMode.addItem("娱乐 ↔ 性能", "toggle");
        gaugeMode.addItem("安静 → 省电 → 娱乐 → 性能", "cycle");
        gaugeMode.addItem("自定义循环", "rotate");
        gaugeMode.setCurrentIndex(
            qMax(0, gaugeMode.findData(QSettings().value("gaugeMode", "toggle"))));
        connect(&gaugeMode, &QComboBox::currentIndexChanged, this, [this] {
            QSettings().setValue("gaugeMode", gaugeMode.currentData());
            syncCycle();
        });
        connect(&chooseCycle, &QPushButton::clicked, this, [this] {
            if (desktop::editCycle(this, config.value("profiles").toObject())) {
                gaugeMode.setCurrentIndex(gaugeMode.findData("rotate"));
                syncCycle();
            }
        });
        keys->addWidget(&gaugeMode, 1);
        keys->addWidget(&chooseCycle);
        ui->addLayout(keys);
        cycleSummary.setWordWrap(true);
        cycleSummary.setTextFormat(Qt::PlainText);
        ui->addWidget(&cycleSummary);
        syncCycle();
        ui->addWidget(note("Fn+3 临时切换已保存的方案，不提交草稿。离开性能档会关闭超频。Fn+Esc "
                           "打开面板，Fn+小键盘 / 切换 KDE「跟随强调色」。"));
        ui->addWidget(&osd);
        ui->addWidget(&lockOsd);
        lockOsd.setChecked(QSettings().value("lockKeyOsd", true).toBool());
        if (!smoke)
            lockLights.start(lockOsd.isChecked());
        connect(&lockOsd, &QCheckBox::toggled, this, [this](bool enabled) {
            QSettings().setValue("lockKeyOsd", enabled);
            lockLights.setOsd(enabled);
        });
        ui->addWidget(&backlightOsd);
        osd.setChecked(QSettings().value("hotkeyOsd", true).toBool());
        backlightOsd.setChecked(QSettings().value("backlightOsd", false).toBool());
        backlightOsd.setEnabled(osd.isChecked());
        connect(&osd, &QCheckBox::toggled, this, [this](bool enabled) {
            QSettings().setValue("hotkeyOsd", enabled);
            backlightOsd.setEnabled(enabled);
        });
        connect(&backlightOsd, &QCheckBox::toggled, this,
                [](bool enabled) { QSettings().setValue("backlightOsd", enabled); });
        ui->addWidget(note("左键显示或隐藏面板，右键选择方案。退出托盘不会停止硬件后台。"));
        login.setChecked(QFileInfo::exists(desktop::launchPath()));
        stay.setChecked(QSettings().value("trayOnClose", true).toBool());
        connect(&login, &QCheckBox::clicked, this, [this](bool enabled) {
            if (!desktop::setLogin(enabled)) {
                login.setChecked(!enabled);
                feedback.setText("登录启动项不可写或由其他应用管理。");
            }
        });
        connect(&stay, &QCheckBox::clicked, this,
                [](bool checked) { QSettings().setValue("trayOnClose", checked); });
        auto files = new QHBoxLayout;
        files->addWidget(&exportButton);
        files->addWidget(&importButton);
        group(root, "方案备份")->addLayout(files);
        connect(&exportButton, &QPushButton::clicked, this, [this] {
            auto path =
                QFileDialog::getSaveFileName(this, "导出已保存方案", "cv15s.json", "JSON (*.json)");
            if (path.isEmpty())
                return;
            QSaveFile file(path);
            auto bytes = QJsonDocument(config).toJson();
            feedback.setText(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() &&
                                     file.commit()
                                 ? "已导出当前配置。"
                                 : "导出失败，请检查保存位置。");
        });
        connect(&importButton, &QPushButton::clicked, this, [this] {
            if (!allowDiscard())
                return;
            auto path = QFileDialog::getOpenFileName(this, "导入方案", {}, "JSON (*.json)");
            if (path.isEmpty())
                return;
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly) || file.size() > 65536) {
                feedback.setText("无法读取配置或文件太大。");
                return;
            }
            auto c = QJsonDocument::fromJson(file.readAll()).object();
            auto profiles = c.value("profiles").toObject();
            bool migrated = false;
            for (auto name : profiles.keys()) {
                auto p = profiles.value(name).toObject();
                if (p.contains("watts") || p.contains("offsets") || p.value("fan") == "silent" ||
                    p.value("fan") == "max_q") {
                    p.remove("watts");
                    p.remove("offsets");
                    if (p.value("fan") == "silent" || p.value("fan") == "max_q")
                        p["fan"] = "auto";
                    profiles[name] = p;
                    migrated = true;
                }
                if (p.contains("four_points")) {
                    p.remove("four_points");
                    profiles[name] = p;
                    migrated = true;
                }
                if (p.value("fan") == "sync") {
                    p["fan"] = "independent";
                    profiles[name] = p;
                    migrated = true;
                }
            }
            if (migrated)
                c["profiles"] = profiles;
            expandCurves(c);
            if (!validImport(c)) {
                feedback.setText("文件不是有效的 CV15S 配置，未修改现有方案。");
                return;
            }
            editor.load(c);
            tabs.setCurrentIndex(1);
            syncEditor();
            feedback.setText(migrated ? "已移除旧配置中不支持的项目，请检查草稿后保存。"
                                      : "已导入整套草稿。要提交所有差异，请选择「保存全部」。");
        });
        auto settings = group(root, "打开 KDE 系统设置");
        auto grid = new QGridLayout;
        settings->addLayout(grid);
        int index = 0;
        auto add = [&](QString label, QString id) {
            auto b = new QPushButton(label);
            b->setIcon(QIcon::fromTheme("go-next"));
            grid->addWidget(b, index / 2, index % 2);
            ++index;
            connect(b, &QPushButton::clicked, this, [this, id] {
                if (!QProcess::startDetached("/usr/bin/kcmshell6", {id}))
                    feedback.setText("无法打开 KDE 系统设置");
            });
        };
        add("电源策略、背光与休眠", "kcm_powerdevilprofilesconfig");
        add("显示器与刷新率", "kcm_kscreen");
        add("夜间色温", "kcm_nightlight");
        add("键盘布局与修饰键", "kcm_keyboard");
        add("触摸板", "kcm_touchpad");
        add("全局快捷键", "kcm_keys");
        root->addStretch();
    }

    bool validImport(const QJsonObject &c) {
        auto p = c["profiles"].toObject();
        if (p.size() < 4 || p.size() > 24 || !p.contains(c["ac"].toString()) ||
            !p.contains(c["battery"].toString()))
            return false;
        QStringList modes = {"performance", "quiet", "power_saving", "entertainment"};
        for (const auto &m : modes)
            if (p[m].toObject()["mode"] != m)
                return false;
        QStringList fans = {"auto", "independent", "cross", "max", "slow", "table", "full"};
        for (auto entry : p) {
            auto v = entry.toObject();
            if (!modes.contains(v["mode"].toString()) || !fans.contains(v["fan"].toString()) ||
                v["cpu"].toArray().size() != 9 || v["gpu"].toArray().size() != 9 ||
                v["coupling"].toArray().size() != 2)
                return false;
        }
        Editor test;
        test.load(c);
        return test.value() == c && test.validation().isEmpty();
    }

  public:
    void openWindow() {
        if (isMinimized())
            showNormal();
        else
            show();
        raise();
        activateWindow();
        poll();
    }
    explicit NativePanel(bool test) : smoke(test) {
        setWindowTitle("Clevo 控制中心");
        if (!smoke)
            setupTray();
        desktop::stylePanel(this);
        tabs.setDocumentMode(true);
        tabs.setUsesScrollButtons(true);
        tabs.setElideMode(Qt::ElideRight);
        auto shortcut = [this](QKeySequence key, auto fn) {
            auto action = new QShortcut(key, this);
            connect(action, &QShortcut::activated, this, fn);
        };
        shortcut(QKeySequence::Refresh, [this] { poll(); });
        shortcut(QKeySequence::Quit, [this] { exitPanel(); });
        shortcut(QKeySequence::Save, [this] {
            if (tabs.currentIndex() == 4)
                saveBindings.click();
            else if (tabs.currentIndex() == 1)
                editor.save.click();
        });
        for (int i = 0; i < 5; i++)
            shortcut(QKeySequence(QString("Ctrl+%1").arg(i + 1)),
                     [this, i] { tabs.setCurrentIndex(i); });
        auto root = new QVBoxLayout(this);
        root->setContentsMargins(18, 16, 18, 12);
        root->setSpacing(10);
        auto mast = new QFrame;
        mast->setObjectName("mast");
        root->addWidget(mast);
        auto top = new QHBoxLayout(mast);
        top->setContentsMargins(15,12,15,12);
        top->setSpacing(9);
        auto emblem = new QLabel;
        emblem->setPixmap(qApp->windowIcon().pixmap(36));
        top->addWidget(emblem);
        top->addWidget(&heading, 1);
        stamp.setObjectName("stamp");
        top->addWidget(&stamp);
        top->addSpacing(6);
        batteryChip.setObjectName("chargeChip");
        batteryChip.setToolTip("系统余量来自 UPower · 查看负载估算与低电保护 (Ctrl+4)");
        connect(&batteryChip,&QPushButton::clicked,this,[this] { showBattery(); });
        connect(&batteryWarning.open,&QPushButton::clicked,this,[this] { showBattery(); });
        top->addWidget(&batteryChip);
        auto help = new QPushButton(QIcon::fromTheme("help-contents"), "参数说明");
        help->setToolTip("打开当前页面的详细说明（F1）");
        auto guide = [this] { desktop::showGuide(this, tabs.currentIndex()); };
        connect(help, &QPushButton::clicked, this, guide);
        shortcut(QKeySequence(Qt::Key_F1), guide);
        top->addWidget(help);
        top->addWidget(&retry);
        retry.setIcon(QIcon::fromTheme("view-refresh"));
        retry.setToolTip("刷新状态 (F5)");
        connect(&retry, &QPushButton::clicked, this, [this] { poll(); });
        auto font = heading.font();
        font.setBold(true);
        font.setPointSizeF(font.pointSizeF() * 1.35);
        heading.setFont(font);
        heading.setText("读取 CV15S…");
        profile.setFont(font);
        fault.setObjectName("warning");
        fault.hide();
        root->addWidget(&batteryWarning);
        root->addWidget(&fault);
        root->addWidget(&tabs, 1);
        root->addWidget(&feedback);
        feedback.setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
        for (auto label : {&heading, &profile, &thermal, &limits, &gpu, &battery, &keyboard,
                           &camera, &feedback, &fault}) {
            label->setTextFormat(Qt::PlainText);
            label->setWordWrap(true);
        }
        for (auto l : {&gpu, &thermal, &limits})
            l->setWordWrap(false);
        overview();
        auto scroll = new QScrollArea;
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidget(&editor);
        auto scheme = new QWidget;
        auto layout = new QVBoxLayout(scheme);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->addWidget(scroll, 1);
        auto bar = new QHBoxLayout;
        bar->setContentsMargins(16, 0, 16, 0);
        editStatus.setTextFormat(Qt::PlainText);
        editStatus.setWordWrap(true);
        bar->addWidget(&editStatus, 1);
        bar->addWidget(&editor.reload);
        bar->addWidget(&saveAll);
        bar->addWidget(&editor.save);
        layout->addLayout(bar);
        tabs.addTab(scheme, QIcon::fromTheme("configure"), "方案与曲线");
        devices();
        batteryPage();
        desktop();
        standard.setText("使用标准充电");
        connect(&tabs, &QTabWidget::currentChanged, this, [this](int) {
            if (!smoke)
                poll();
        });
        apply.setObjectName("primary");
        editor.save.setToolTip("仅核对正在编辑的方案 (Ctrl+S)");
        saveAll.setToolTip("包括新增、删除、所有方案草稿和电源绑定");
        editTimer.setSingleShot(true);
        connect(&editTimer, &QTimer::timeout, this, [this] { syncEditor(); });
        auto edited = [this] { editTimer.start(0); };
        for (auto box : editor.findChildren<QSpinBox *>())
            connect(box, &QSpinBox::valueChanged, this, edited);
        for (auto box : bindingCard->findChildren<QComboBox *>())
            connect(box, &QComboBox::currentIndexChanged, this, edited);
        for (auto box : editor.findChildren<QComboBox *>())
            connect(box, &QComboBox::currentIndexChanged, this, edited);
        for (auto box : editor.findChildren<QCheckBox *>())
            connect(box, &QCheckBox::toggled, this, edited);
        for (auto b : findChildren<QPushButton *>())
            b->setMinimumHeight(38);
        connect(&editor.save, &QPushButton::clicked, this,
                [this] { review(desktop::Scope::Profile); });
        connect(&saveAll, &QPushButton::clicked, this, [this] { review(desktop::Scope::All); });
        connect(&editor.reload, &QPushButton::clicked, this, [this] {
            if (allowDiscard())
                request({"config", "show"});
        });
        connect(&proc, &QProcess::finished, this, &NativePanel::finish);
        connect(&proc, &QProcess::errorOccurred, this, [this](auto e) {
            if (e == QProcess::FailedToStart) {
                writing = false;
                afterRead = {};
                busy(false);
                feedback.setText("缺少同目录下的 clevoctl");
            }
        });
        if (!smoke && QDBusConnection::sessionBus()
                          .interface()
                          ->isServiceRegistered("org.kde.kglobalaccel")
                          .value()) {
            auto bind = [this](QString id, QString title, Qt::Key function, auto callback) {
                auto action = new QAction(title, this);
                action->setObjectName(id);
                action->setAutoRepeat(false);
                connect(action, &QAction::triggered, this, callback);
                const QKeySequence key(Qt::META | Qt::ALT | function);
                auto accel = KGlobalAccel::self();
                accel->setDefaultShortcut(action, {key});
                if (!accel->setShortcut(action, {key}) || accel->shortcut(action).isEmpty())
                    feedback.setText("请在 KDE 快捷键中检查：" + title);
            };
            bind("clevo-firmware-toggle", "切换 Clevo 固件档位", Qt::Key_F6, [this] { gauge(); });
            bind("clevo-open", "打开 Clevo 控制中心", Qt::Key_F7, [this] { openWindow(); });
            bind("clevo-lighting", "切换键盘跟随 KDE 强调色", Qt::Key_F8, [this] {
                if (QApplication::activeModalWidget() || writing || reviewing)
                    return;
                accent.toggle([this](const QString &message) {
                    if (osd.isChecked())
                        desktop::Osd{"input-keyboard", message}.show();
                    if (isVisible() && !feedback.property("validation").toBool())
                        feedback.setText(message);
                });
            });
        }
        eventTimer.setSingleShot(true);
        connect(&signalsDir, &QFileSystemWatcher::directoryChanged, this,
                [this] { eventTimer.start(60); });
        connect(&eventTimer, &QTimer::timeout, this, [this] {
            if (reviewing || proc.state() != QProcess::NotRunning)
                refreshQueued = true;
            else
                poll();
        });
        connect(&timer, &QTimer::timeout, this, &NativePanel::poll);
        if (!smoke)
            batteryPanel.system.changed = [this] {
                batteryStatus(tabs.currentIndex() == 3 && isVisible() && !isMinimized());
            };
        connect(&batteryTimer, &QTimer::timeout, this, [this] {
            batteryStatus(tabs.currentIndex() == 3 && isVisible() && !isMinimized());
        });
        timer.start(30000);
        resize(1000, 840);
        if (!smoke)
            restoreGeometry(QSettings().value("geometry").toByteArray());
        request({"config", "show"});
        if (smoke)
            batteryStatus(true);
        if (smoke)
            QTimer::singleShot(1400, this, [this] {
                auto dir = qEnvironmentVariable("CLEVO_RENDER_DIR");
                bool ok = !last.isEmpty() && last["backend"] == "native" &&
                          selection.count() >= 4 && editor.value() == config && validImport(config);
                auto check = [&](bool condition, int line) {
                    if (!condition) {
                        fprintf(stderr, "Panel check failed at native.cpp:%d\n", line);
                        ok = false;
                    }
                };
                check(ok, __LINE__);
                desktop::LockRule rule{1, QColor("#ff0000"), 180};
                check(rule.tint(Qt::blue).rgb() == QColor(Qt::yellow).rgb(), __LINE__);
                check(rule.tint(Qt::white).saturation() > 0, __LINE__);
                rule.shift = 0;
                check(rule.tint(Qt::blue) == Qt::red, __LINE__);
                QTimer::singleShot(0, this, [&] {
                    auto dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                    check(dialog != nullptr, __LINE__);
                    if (dialog) {
                        auto boxes = dialog->findChildren<QComboBox *>();
                        check(boxes.size() == 6, __LINE__);
                        if (boxes.size() == 6) {
                            boxes[0]->setCurrentIndex(1);
                            boxes[1]->setCurrentIndex(3);
                            boxes[4]->setCurrentIndex(2);
                        }
                        dialog->reject();
                    }
                });
                lockLights.edit(this);
                // Only change the entertainment draft. Re-reading the form and processing
                // queued status updates must not rewrite the running custom profile.
                {
                    auto original = config;
                    auto profiles = original.value("profiles").toObject();
                    auto custom = profiles.value("performance").toObject();
                    custom["fan"] = "independent";
                    custom["ec_curve"] = Curves::defaults();
                    profiles["静音 满功耗"] = custom;
                    auto game = profiles.value("entertainment").toObject();
                    game["fan"] = "auto";
                    profiles["entertainment"] = game;
                    original["profiles"] = profiles;
                    original["ac"] = "静音 满功耗";
                    editor.load(original, "静音 满功耗");
                    auto names = editor.findChild<QComboBox *>("editorProfile");
                    auto ec = editor.findChild<QComboBox *>("ecFanMode");
                    names->setCurrentIndex(names->findData("entertainment"));
                    ec->setCurrentIndex(ec->findData("slow"));
                    game["fan"] = "slow";
                    profiles["entertainment"] = game;
                    auto expected = original;
                    expected["profiles"] = profiles;
                    for (QString name : {"静音 满功耗", "entertainment"}) {
                        names->setCurrentIndex(names->findData(name));
                        editor.sample(last);
                        syncEditor();
                        QCoreApplication::processEvents();
                        check(editor.validation().isEmpty() && editor.value() == expected,
                              __LINE__);
                    }
                    names->setCurrentIndex(names->findData("静音 满功耗"));
                    auto source = editor.findChild<QComboBox *>("fanSource");
                    source->setCurrentIndex(0);
                    names->setCurrentIndex(names->findData("entertainment"));
                    auto both = editor.value();
                    auto one = desktop::scopedDraft(original, both, "entertainment",
                                                    desktop::Scope::Profile);
                    check(one == expected && both != one, __LINE__);
                    check(desktop::scopedDraft(original, both, "", desktop::Scope::Bindings) ==
                              original,
                          __LINE__);
                    auto diff = desktop::changes(original, one, "静音 满功耗");
                    check(diff.contains("EC 自动  →  EC 慢风扇") && !diff.contains("静音 满功耗"),
                          __LINE__);
                    check(desktop::changes(original, both, "静音 满功耗")
                              .contains("静音 满功耗（当前运行）"),
                          __LINE__);
                    QJsonObject plan{{"profile", "静音 满功耗"},
                                     {"next", "静音 满功耗"},
                                     {"follow", true},
                                     {"next_follow", true},
                                     {"apply", false}};
                    QTimer::singleShot(0, this, [&] {
                        auto dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                        check(dialog != nullptr, __LINE__);
                        if (dialog) {
                            auto text = dialog->findChild<QPlainTextEdit *>();
                            check(text && text->toPlainText() == diff, __LINE__);
                            if (!dir.isEmpty())
                                dialog->grab().save(dir + "/review.png");
                            dialog->reject();
                        }
                    });
                    check(!desktop::confirmSave(this, original, one, plan, true) &&
                              editor.value() == both,
                          __LINE__);
                    QJsonObject full{{"fan", "full"}, {"ec_mode_raw", 16}, {"camera", true}};
                    QJsonObject automatic{{"fan", "auto"},
                                          {"ec_mode_raw", 2},
                                          {"fan_override", "auto"},
                                          {"camera", true}};
                    check(desktop::hotkeyChange(full, automatic, false).text.contains("未恢复"),
                          __LINE__);
                    check(desktop::hotkeyChange(automatic, automatic, true).text.isEmpty(),
                          __LINE__);
                    auto rgb = automatic;
                    rgb["keyboard_rgb"] = "255 0 0";
                    auto restored = rgb;
                    restored["keyboard_rgb"] = "61 174 233";
                    check(desktop::hotkeyChange(rgb, restored, true).text.isEmpty(), __LINE__);
                    for (auto key : {Qt::Key_CapsLock, Qt::Key_NumLock, Qt::Key_ScrollLock}) {
                        check(desktop::lockChange(key, true).text.contains("已开启"), __LINE__);
                        check(desktop::lockChange(key, false).text.contains("已关闭"), __LINE__);
                    }
                    check(desktop::lockChange(Qt::Key_Shift, true).text.isEmpty(), __LINE__);
                    auto off = automatic;
                    off["camera"] = false;
                    check(desktop::hotkeyChange(automatic, off, false).text.contains("已关闭"),
                          __LINE__);
                }
                QTimer::singleShot(0, this, [&] {
                    auto dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                    check(dialog != nullptr, __LINE__);
                    if (dialog) {
                        auto list = dialog->findChild<QListWidget *>();
                        check(list && list->count() >= 4, __LINE__);
                        if (list) {
                            list->item(0)->setCheckState(Qt::Checked);
                            list->item(1)->setCheckState(Qt::Checked);
                            if (!dir.isEmpty())
                                dialog->grab().save(dir + "/cycle.png");
                        }
                        dialog->reject();
                    }
                });
                check(!desktop::editCycle(this, config.value("profiles").toObject()), __LINE__);
                auto fixture = config;
                auto list = fixture.value("profiles").toObject();
                auto base = list.value("performance").toObject();
                base.remove("offsets");
                list["test-custom"] = base;
                fixture["profiles"] = list;
                editor.load(fixture, "test-custom");
                auto mock = last;
                mock["preset_defaults"] = base;
                editor.sample(mock);
                check(!editor.findChild<QCheckBox *>("profileBoost"), __LINE__);
                auto tempNode = editor.findChild<QSpinBox *>("ec_0_0");
                tempNode->setValue(65);
                auto custom =
                    editor.value().value("profiles").toObject().value("test-custom").toObject();
                check(custom.value("ec_curve").toArray().at(0).toArray().at(0) == 65 &&
                          !custom.contains("offsets") && !custom.contains("watts"),
                      __LINE__);
                tempNode->setValue(81);
                check(!editor.validation().isEmpty(), __LINE__);
                auto reset = editor.findChild<QPushButton *>("resetProfile");
                check(reset != nullptr, __LINE__);
                if (reset)
                    reset->click();
                check(editor.value() == fixture, __LINE__);
                editor.load(config);
                editor.sample(last);
                auto batteryInfo = last["battery"].toObject();
                check(start.currentText() == batteryInfo["start"].toString() &&
                          end.currentText() == batteryInfo["end"].toString(),
                      __LINE__);
                const QJsonObject range{{"system_pct", 2}};
                auto critical = desktop::battery::assess("0", "Discharging", 53, 13.088, range);
                check(desktop::battery::minutes(0) == "—" && desktop::battery::minutes(59) == "< 1 分" &&
                      desktop::battery::minutes(125) == "约 2 分", __LINE__);
                check(critical.level == 3 && critical.percent == "2%", __LINE__);
                check(desktop::battery::assess("1", "Full", 100, 17.3, {}).percent == "—", __LINE__);
                check(desktop::battery::assess("0", "Discharging", 80, 15, range).percent == "2%", __LINE__);
                check(std::abs(desktop::battery::burstVoltage(14.3, 30) - 13.4) < 1e-6 &&
                      desktop::battery::burstVoltage(14.3, 90) == 14.3 &&
                      std::isnan(desktop::battery::burstVoltage(14.3, 0)), __LINE__);
                desktop::battery::Plot history;
                history.points = {{100, 1, "a", 12.9, 20, 30, true, false},
                                  {1000, 10, "b", 14.3, 50, 30, true, false},
                                  {1100, 110, "b", 14.5, 49, 20, true, false},
                                  {1200, 210, "b", 14.6, 48, 20, true, false},
                                  {1300, 310, "b", 14.5, 47, 20, true, false},
                                  {1400, 410, "b", 14.4, 46, 20, true, false},
                                  {30000, 510, "b", 17.6, 100, 0, false, true}};
                check(history.range(0).contains("14.300 V"), __LINE__);
                check(history.range(-5).contains("14.400 V"), __LINE__);
                check(tabs.count() == 5 && tabs.tabText(3) == "电池", __LINE__);
                check(!desktop::battery::warning(true, 13.088, 53, false, "Discharging").isEmpty(), __LINE__);
                check(desktop::battery::warning(false, 17.37, 100, true, "Full").isEmpty(), __LINE__);
                check(!desktop::battery::warning(false, 17.6, 100, true, "Charging").isEmpty(), __LINE__);
                check(!desktop::battery::warning(false, 16, 0, true, "Not charging").isEmpty(), __LINE__);
                for (int i = 0; i < tabs.count(); i++) {
                    tabs.setCurrentIndex(i);
                    batteryStatus(i == 3);
                    QCoreApplication::processEvents();
                    auto image = grab();
                    check(!image.isNull(), __LINE__);
                    if (!dir.isEmpty() && QGuiApplication::platformName() == "offscreen")
                        check(image.save(dir + QString("/panel%1.png").arg(i)), __LINE__);
                }
                tabs.setCurrentIndex(3);
                auto normalHeading = heading.text();
                batteryStatus(true, true);
                check(!batteryWarning.isHidden() && batteryChip.text().contains("系统 0%"), __LINE__);
                if (!dir.isEmpty() && QGuiApplication::platformName() == "offscreen") {
                    QCoreApplication::processEvents();
                    check(grab().save(dir + "/battery-alert.png"), __LINE__);
                }
                heading.setText(normalHeading);
                batteryStatus(true);
                auto original = last;
                auto simulated = original;
                auto b = batteryInfo;
                b["start"] = batteryInfo["start"] == "40" ? "50" : "40";
                b["end"] = "90";
                b["mode"] = "Custom";
                simulated["battery"] = b;
                simulated["keyboard_rgb"] = "15 86 130";
                simulated["brightness"] = 0;
                updateStatus(simulated);
                check(start.currentText() == b["start"].toString() && end.currentText() == "90" &&
                          led == QColor(15, 86, 130) && keyboard.text().contains("0%"),
                      __LINE__);
                start.setCurrentText("60");
                updateStatus(simulated);
                check(start.currentText() == "60", __LINE__);
                b["mode"] = "Standard";
                simulated["battery"] = b;
                simulated["keyboard_rgb"] = QJsonValue::Null;
                updateStatus(simulated);
                check(start.currentText() == b["start"].toString() && !led.isValid() &&
                          color.icon().isNull(),
                      __LINE__);
                updateStatus(original);
                tabs.setCurrentIndex(1);
                auto names = editor.findChild<QComboBox *>("editorProfile");
                auto fan = editor.findChild<QComboBox *>("fanMode");
                auto curves = editor.findChild<QWidget *>("fanCurves");
                if (names && fan && curves) {
                    names->setCurrentIndex(names->findData("performance"));
                    auto source = editor.findChild<QComboBox *>("fanSource");
                    auto nativeFan = editor.findChild<QComboBox *>("ecFanMode");
                    source->setCurrentIndex(0);
                    for (QString kind : {"auto", "table", "full"}) {
                        nativeFan->setCurrentIndex(nativeFan->findData(kind));
                        check(editor.value()
                                      .value("profiles")
                                      .toObject()
                                      .value("performance")
                                      .toObject()
                                      .value("fan") == kind,
                              __LINE__);
                    }
                    nativeFan->setCurrentIndex(nativeFan->findData("table"));
                    auto graph = editor.findChild<QWidget *>("ecCurves");
                    QCoreApplication::processEvents();
                    check(graph->isVisible() && graph->findChildren<QSpinBox *>().size() == 8,
                          __LINE__);
                    if (!dir.isEmpty() && QGuiApplication::platformName() == "offscreen")
                        check(grab().save(dir + "/ec.png"), __LINE__);
                    check(!curves->isVisible(), __LINE__);
                    source->setCurrentIndex(1);
                    fan->setCurrentIndex(fan->findData("independent"));
                    check(curves->isVisible(), __LINE__);
                    auto globalAC = bindingCard->findChild<QComboBox *>("globalAC");
                    int previous = globalAC->currentIndex();
                    globalAC->setCurrentIndex((previous + 1) % globalAC->count());
                    syncEditor();
                    check(editor.value()["ac"].toString() == globalAC->currentData().toString() &&
                              tabs.tabText(4).endsWith('*'),
                          __LINE__);
                    globalAC->setCurrentIndex(previous);
                    check(!editor.findChild<QComboBox *>("shape"), __LINE__);
                    check(!editor.findChild<QComboBox *>("globalAC") &&
                              bindingCard->findChild<QComboBox *>("globalAC"),
                          __LINE__);
                    auto link = editor.findChild<QComboBox *>("linkMode");
                    for (QString m : {"cross", "independent"}) {
                        link->setCurrentIndex(link->findData(m));
                        auto draft = editor.value();
                        check(draft["profiles"].toObject()["performance"].toObject()["fan"] == m,
                              __LINE__);
                        editor.load(draft, "performance");
                        check(editor.value() == draft, __LINE__);
                    }
                    QCoreApplication::processEvents();
                    auto points = curves->findChildren<QSpinBox *>();
                    if (points.size() != 18)
                        check(false, __LINE__);
                    else {
                        auto wheel = [](QWidget *control, int delta) {
                            control->setFocus();
                            QPoint pos = control->rect().center();
                            QWheelEvent event(pos, control->mapToGlobal(pos), {}, QPoint(0, delta),
                                              Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase,
                                              false);
                            QApplication::sendEvent(control, &event);
                        };
                        auto before = editor.value();
                        auto area = editor.parentWidget()->parentWidget();
                        auto bar = qobject_cast<QScrollArea *>(area)->verticalScrollBar();
                        bar->setValue(0);
                        wheel(fan, -120);
                        bool scrolled = bar->value() > 0;
                        wheel(points[0], 120);
                        wheel(points[0], -120);
                        wheel(names, 120);
                        if (!scrolled || editor.value() != before ||
                            names->currentData() != "performance" ||
                            static_cast<QGridLayout *>(curves->layout())->cellRect(0, 1).height() <
                                330) {
                            qWarning() << "wheel/graph regression" << scrolled << bar->maximum()
                                       << curves->height();
                            check(false, __LINE__);
                        }
                        points[0]->setValue(100);
                        points[2]->setValue(35);
                        syncEditor();
                        check(!editor.validation().isEmpty() && !editor.save.isEnabled(), __LINE__);
                        points[0]->setValue(0);
                        points[2]->setValue(0);
                        points[4]->setValue(0);
                        points[6]->setValue(28);
                        check(editor.validation().isEmpty(), __LINE__);
                        syncEditor();
                        if (!dir.isEmpty())
                            grab().save(dir + "/stop.png");
                        names->setCurrentIndex(names->findData("quiet"));
                        names->setCurrentIndex(names->findData("performance"));
                        check(points[6]->value() == 28 && dirty(), __LINE__);
                    }
                    editor.load(config);
                    syncEditor();
                    check(!dirty() && !editor.save.isEnabled(), __LINE__);
                } else
                    check(false, __LINE__);
                if (QGuiApplication::platformName() == "offscreen") {
                    desktop::showGuide(this, 1);
                    auto guide = findChild<QDialog *>("parameterGuide");
                    check(guide &&
                              guide->findChild<QTextBrowser *>()->toPlainText().contains("EC 调速"),
                          __LINE__);
                    if (guide && !dir.isEmpty())
                        check(guide->grab().save(dir + "/guide.png"), __LINE__);
                }
                QCoreApplication::exit(ok ? 0 : 1);
            });
    }
};
} // namespace
int runNative(QApplication &app) {
    app.setOrganizationDomain("local.clevoctl");
    app.setOrganizationName("clevoctl");
    app.setApplicationName("clevo-panel");
    app.setApplicationDisplayName("Clevo 控制中心");
    app.setDesktopFileName("clevo-panel");
    auto icon = QIcon(QCoreApplication::applicationDirPath() +
                      "/../share/icons/hicolor/scalable/apps/clevo-panel.svg");
    if (icon.pixmap(32).isNull())
        icon = QIcon(QCoreApplication::applicationDirPath() + "/../../desktop/clevo-panel.svg");
    if (icon.pixmap(32).isNull())
        icon = QIcon::fromTheme("preferences-system-power-management");
    app.setWindowIcon(icon);
    const bool test = app.arguments().contains("--smoke-test");
    if (test && app.arguments().contains("--dark")) {
        QPalette colors;
        for (auto r : {QPalette::Window, QPalette::Button, QPalette::Base, QPalette::AlternateBase})
            colors.setColor(r, QColor("#20252c"));
        for (auto r : {QPalette::Text, QPalette::ButtonText, QPalette::WindowText})
            colors.setColor(r, QColor("#f1f5f9"));
        colors.setColor(QPalette::Mid, QColor("#536075"));
        app.setPalette(colors);
    }
    if (app.arguments().contains("--enable-login"))
        return desktop::setLogin(true) ? 0 : 1;
    std::unique_ptr<KDBusService> unique;
    if (!test)
        unique = std::make_unique<KDBusService>(KDBusService::Unique);
    NativePanel panel(test);
    if (unique)
        QObject::connect(unique.get(), &KDBusService::activateRequested, &panel,
                         [&](const QStringList &args, const QString &) {
                             if (!args.contains("--tray"))
                                 panel.openWindow();
                         });
    if (test || !app.arguments().contains("--tray"))
        panel.show();
    return app.exec();
}
