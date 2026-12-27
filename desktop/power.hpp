#pragma once
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QElapsedTimer>
#include <QVariantMap>
#include <functional>

namespace desktop::battery {
inline QString minutes(qint64 seconds) {
    if (seconds <= 0)
        return "—";
    return seconds < 60 ? QStringLiteral("< 1 分") : QString("约 %1 分").arg(seconds / 60);
}

// One asynchronous snapshot: never mix a previous charge ETA with a new discharge.
class SystemPower : public QObject {
    QVariantMap values;
    QElapsedTimer received;
    bool querying = false;

  public:
    std::function<void()> changed;
    void request() {
        if (querying || (received.isValid() && received.elapsed() < 400))
            return;
        querying = true;
        auto msg = QDBusMessage::createMethodCall("org.freedesktop.UPower",
            "/org/freedesktop/UPower/devices/battery_BAT0", "org.freedesktop.DBus.Properties", "GetAll");
        msg << "org.freedesktop.UPower.Device";
        auto call = new QDBusPendingCallWatcher(QDBusConnection::systemBus().asyncCall(msg, 1500), this);
        connect(call, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *done) {
            QDBusPendingReply<QVariantMap> reply = *done;
            values = reply.isError() ? QVariantMap{} : reply.value();
            received.start();
            querying = false;
            done->deleteLater();
            if (changed)
                changed();
        });
    }
    double percent() const {
        if (!received.isValid() || received.elapsed() > 5000)
            return -1;
        bool ok;
        double pct = values.value("Percentage").toDouble(&ok);
        return ok && pct >= 0 && pct <= 100 ? pct : -1;
    }
    qint64 seconds(const QByteArray &status) const {
        if (percent() < 0)
            return 0;
        int state = values.value("State").toInt();
        if (status == "Charging" && state == 1)
            return values.value("TimeToFull").toLongLong();
        if (status == "Discharging" && state == 2)
            return values.value("TimeToEmpty").toLongLong();
        return 0;
    }
};
} // namespace desktop::battery
