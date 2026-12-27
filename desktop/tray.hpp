#pragma once
#include "editor.hpp"
#include <KStatusNotifierItem>
#include <QApplication>
#include <QDir>
#include <QSaveFile>
#include <QStandardPaths>
#include <functional>

namespace desktop {
inline QString launchPath() {
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) +
           "/autostart/clevo-panel.desktop";
}
inline bool setLogin(bool enabled) {
    const auto path = launchPath();
    if (QFile::exists(path)) {
        QFile current(path);
        if (!current.open(QIODevice::ReadOnly) ||
            !current.readAll().contains("X-Clevoctl-Managed=true"))
            return false;
        if (!enabled)
            return QFile::remove(path);
    }
    if (!enabled)
        return true;
    if (!QDir().mkpath(QFileInfo(path).absolutePath()))
        return false;
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    auto cmd = QCoreApplication::applicationFilePath();
    if (cmd.contains('"') || cmd.contains('\n') || cmd.contains('%'))
        return false;
    auto text =
        QString("[Desktop Entry]\nType=Application\nName=Clevo Control Center\nName[zh_CN]=Clevo "
                "控制中心\nExec=\"%1\" --tray\nIcon=clevo-panel\nX-Clevoctl-Managed=true\n")
            .arg(cmd)
            .toUtf8();
    return file.write(text) == text.size() && file.commit();
}

class Tray : public QObject {
    KStatusNotifierItem item;
    QMenu *menu = new QMenu;
    QAction *current, *follow, *automatic, *battery;
    QString batterySummary;
    int urgency = 0;
    QMenu *profiles;
    std::function<void(QStringList)> submit;
    QStringList names;

  public:
    Tray(std::function<void()> show, std::function<void()> toggle, std::function<void()> quit,
         std::function<void()> openBattery, std::function<void(QStringList)> send)
        : item("clevo-panel"), submit(std::move(send)) {
        item.setStandardActionsEnabled(false);
        item.setCategory(KStatusNotifierItem::Hardware);
        item.setTitle("Clevo 控制中心");
        item.setIconByPixmap(qApp->windowIcon());
        item.setStatus(KStatusNotifierItem::Active);
        item.setToolTip(qApp->windowIcon(), "Clevo 控制中心", "正在读取硬件状态");
        item.setContextMenu(menu);
        current = menu->addAction("正在连接…");
        current->setEnabled(false);
        menu->addAction(QIcon::fromTheme("window-restore"), "打开控制面板", this, show);
        battery = menu->addAction(QIcon::fromTheme("battery"), "电池与充电", this, openBattery);
        menu->addSeparator();
        profiles =
            menu->addMenu(QIcon::fromTheme("preferences-system-performance"), "临时切换方案");
        follow = menu->addAction(QIcon::fromTheme("view-refresh"), "恢复电源联动", this,
                                 [this] { submit({"profile", "follow"}); });
        automatic = menu->addAction(QIcon::fromTheme("temperature-normal"), "交还固件散热", this,
                                    [this] { submit({"fan", "auto"}); });
        menu->addSeparator();
        menu->addAction(QIcon::fromTheme("application-exit"), "退出面板（后台继续运行）", this,
                        quit);
        connect(&item, &KStatusNotifierItem::activateRequested, this,
                [toggle](bool, const QPoint &) { toggle(); });
        connect(&item, &KStatusNotifierItem::secondaryActivateRequested, this,
                [show](const QPoint &) { show(); });
        busy(true);
    }
    void setBattery(const QString &chip, const QString &title, int level) {
        urgency = level;
        batterySummary = (title.isEmpty() ? QString("电池") : title) + "  ·  " + chip;
        battery->setText(batterySummary);
        battery->setIcon(QIcon::fromTheme(level >= 2 ? "battery-caution" : "battery"));
    }
    bool locked = false, pending = false;
    void busy(bool waiting) {
        pending = waiting;
        automatic->setEnabled(!waiting);
        profiles->menuAction()->setEnabled(!waiting && !locked);
        follow->setEnabled(!waiting && !locked);
    }
    void setProfiles(const QJsonObject &config) {
        const auto keys = config["profiles"].toObject().keys();
        if (keys == names)
            return;
        names = keys;
        profiles->clear();
        for (const auto &key : names) {
            auto a = profiles->addAction(profileLabel(key).replace("&", "&&"));
            a->setCheckable(true);
            a->setData(key);
            connect(a, &QAction::triggered, this, [this, key] { submit({"profile", "set", key}); });
        }
    }
    void error(const QString &reason) {
        item.setStatus(KStatusNotifierItem::NeedsAttention);
        item.setToolTipTitle("Clevo · 需要注意");
        item.setToolTipSubTitle(reason.toHtmlEscaped());
        current->setText("请打开面板查看状态");
    }
    void update(const QJsonObject &v) {
        const auto name = v["profile"].toString();
        locked = v["battery_locked"].toBool();
        busy(pending);
        auto title = profileLabel(name) + (locked ? " · 接电解锁" : "");
        for (auto a : profiles->actions())
            a->setChecked(a->data().toString() == name);
        auto temp = v["ec_temp_c"].toArray();
        auto fan =
            firmwareLabel(v) + " · " +
            (v["hold"].toBool() && !v["fan_override"].isString() ? QString("已交还固件")
                                                                 : modeLabel(v["fan"].toString()));
        if (v["fan_override"].isString())
            fan += "（外部切换）";
        QString details =
            QString("CPU %1 °C   /   GPU %2 °C  ·  %3")
                .arg(temp.at(0).toVariant().toString(), temp.at(1).toVariant().toString(), fan);
        if (!v["fault"].toString().isEmpty() ||
            (v["ec_mode_matches"] == false && !v["fan_override"].isString())) {
            error(v["fault"].toString("EC 风扇模式与请求不一致"));
            return;
        }
        current->setText(title.replace("&", "&&") + "  ·  " + fan);
        if (urgency >= 2) {
            error(batterySummary);
            return;
        }
        if (v["low_battery_limits"].toBool())
            details += "\n低电限频 · CPU 最大性能 42% / 核显 1050 MHz";
        details += "\n" + batterySummary;
        item.setStatus(KStatusNotifierItem::Active);
        item.setToolTipTitle("Clevo  /  " + profileLabel(name).toHtmlEscaped());
        item.setToolTipSubTitle(details.toHtmlEscaped());
    }
};
} // namespace desktop
