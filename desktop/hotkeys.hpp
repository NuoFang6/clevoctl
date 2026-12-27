#pragma once
#include "editor.hpp"
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>

namespace desktop {
struct Osd {
    QString icon, text;
    void show() const {
        if (text.isEmpty())
            return;
        auto call = QDBusMessage::createMethodCall("org.kde.plasmashell", "/org/kde/osdService",
                                                   "org.kde.osdService", "showText");
        call << icon << text;
        QDBusConnection::sessionBus().call(call, QDBus::NoBlock);
    }
};

// Use the same switch as Plasma's Brightness & Color applet. Never poll for accent changes.
class AccentToggle final : public QObject {
    bool pending = false;
    std::function<void(QString)> report;
    void finish(QString message) {
        pending = false;
        report(message);
    }
    void call(QString method, QVariantList args, std::function<void(QDBusMessage)> next) {
        auto message = QDBusMessage::createMethodCall("org.kde.kded6", "/modules/kameleon",
                                                      "org.kde.kameleon", method);
        message.setArguments(args);
        auto watcher = new QDBusPendingCallWatcher(
            QDBusConnection::sessionBus().asyncCall(message, 1800), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, next](auto w) {
            w->deleteLater();
            if (w->isError())
                finish("KDE 键盘跟色服务不可用");
            else
                next(w->reply());
        });
    }

  public:
    void toggle(std::function<void(QString)> notify) {
        if (pending)
            return;
        pending = true;
        report = std::move(notify);
        call("isSupported", {}, [this](auto support) {
            if (!QDBusPendingReply<bool>(support).value())
                return finish("KDE 未检测到可跟色的设备");
            call("isEnabled", {}, [this](auto before) {
                QDBusPendingReply<bool> current(before);
                if (current.isError())
                    return finish("无法读取 KDE 跟色状态");
                bool target = !current.value();
                call("setEnabled", {target}, [this, target](auto) {
                    call("isEnabled", {}, [this, target](auto after) {
                        QDBusPendingReply<bool> result(after);
                        if (result.isError() || result.value() != target)
                            return finish("KDE 跟色开关未生效");
                        finish(target ? "跟随 KDE 强调色 · 已开启" : "跟随 KDE 强调色 · 已关闭");
                    });
                });
            });
        });
    }
};

inline Osd lockChange(Qt::Key key, bool locked) {
    QString name;
    switch (key) {
    case Qt::Key_CapsLock:
        name = "Caps Lock";
        break;
    case Qt::Key_NumLock:
        name = "Num Lock";
        break;
    case Qt::Key_ScrollLock:
        name = "Scroll Lock";
        break;
    default:
        return {};
    }
    return {"input-keyboard", name + (locked ? " · 已开启" : " · 已关闭")};
}

inline Osd hotkeyChange(const QJsonObject &before, const QJsonObject &now, bool brightnessOsd) {
    if (before.isEmpty())
        return {};
    auto changed = [&](QString key) {
        return before.contains(key) && now.contains(key) && !before[key].isNull() &&
               !now[key].isNull() && before[key] != now[key];
    };
    if (changed("profile") || changed("odm_readback"))
        return {"preferences-system-performance",
                profileLabel(now["profile"].toString()) + " · " + firmwareLabel(now)};
    if (changed("fan") && now["ec_mode_raw"].isDouble()) {
        auto text = modeLabel(now["fan"].toString());
        if (now["fan_override"] == "auto")
            text += " · 未恢复方案散热";
        return {"computer-laptop", text};
    }
    if (changed("camera") && now["camera"].isBool())
        return {"camera-web", now["camera"].toBool() ? "摄像头已开启" : "摄像头已关闭"};
    if (brightnessOsd && changed("brightness") && now["brightness"].isDouble())
        return {"input-keyboard",
                QString("键盘背光 %1%").arg(qRound(now["brightness"].toDouble() * 100 / 255))};
    return {};
}
} // namespace desktop
