#pragma once
#include <KModifierKeyInfo>
#include <QApplication>
#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFile>
#include <QGridLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QProcess>
#include <QPushButton>
#include <QSettings>
#include <QSpinBox>
#include <QTimer>
#include <algorithm>
#include <array>
#include <functional>

namespace desktop {
class KeyboardTimer : public QWidget {
    QCheckBox enabled{"闲置熄灯"};
    QSpinBox seconds;
    QPushButton apply{"应用计时"};
    QLabel state;
    bool supported = false, busy = true;
    int sent = -1;
    void sync() {
        seconds.setEnabled(enabled.isChecked());
        apply.setEnabled(supported && !busy &&
                         (sent != value() || state.property("error").toBool()));
    }
    int value() const { return enabled.isChecked() ? seconds.value() : 0; }

  public:
    std::function<void(int)> submit;
    KeyboardTimer() {
        auto row = new QHBoxLayout(this);
        row->setContentsMargins(0, 0, 0, 0);
        seconds.setRange(5, 3600);
        seconds.setValue(30);
        seconds.setSuffix(" 秒");
        seconds.setAccessibleName("键盘背光闲置时间");
        row->addWidget(&enabled);
        row->addWidget(&seconds);
        row->addWidget(&state, 1);
        state.setWordWrap(true);
        row->addWidget(&apply);
        connect(&enabled, &QCheckBox::toggled, this, [this] { sync(); });
        connect(&seconds, &QSpinBox::valueChanged, this, [this] { sync(); });
        connect(&apply, &QPushButton::clicked, this, [this] { submit(value()); });
        setToolTip("EC 原厂计时器，5–3600 "
                   "秒。取消勾选并应用可关闭。仅显示下发结果，不能回读剩余时间。开机及唤醒后重新下"
                   "发，不绑定方案。");
        sync();
    }
    void setBusy(bool b) {
        busy = b;
        setEnabled(supported && !busy);
        sync();
    }
    void sample(const QJsonObject &v) {
        supported = v.value("keyboard_timeout_supported").toBool();
        const auto error = v.value("keyboard_timeout_error").toString();
        const int n = v.value("keyboard_timeout").toInt(-1);
        if (sent != n) {
            sent = n;
            enabled.setChecked(n > 0);
            if (n > 0)
                seconds.setValue(n);
        }
        state.setProperty("error", !error.isEmpty());
        state.setText(!supported         ? "需要 EC 模块 0.4.0"
                      : !error.isEmpty() ? error
                      : n < 0            ? "尚未接管"
                      : n == 0           ? "已下发：关闭"
                                         : QString("已下发：%1 秒").arg(n));
        setBusy(busy);
    }
};

struct LockRule {
    int when = 0;
    QColor fixed;
    int shift = 0;
    QColor tint(QColor base) const {
        if (!shift)
            return fixed;
        // Achromatic base colors have no hue. Give them a visible reference hue.
        return QColor::fromHsv((qMax(0, base.hsvHue()) + shift) % 360,
                               qMax(145, base.hsvSaturation()), qMax(96, base.value()));
    }
};

class LockLights : public QObject {
    static constexpr std::array keys{Qt::Key_CapsLock, Qt::Key_ScrollLock, Qt::Key_NumLock};
    static constexpr std::array names{"Caps Lock", "Scroll Lock", "Num Lock"};
    std::array<LockRule, 3> rules{
        {{0, QColor("#ff563d")}, {0, QColor("#b570ff")}, {0, QColor("#ffb020")}}};
    KModifierKeyInfo *locks = nullptr;
    QTimer debounce;
    QProcess cli;
    QColor base, overlay, target;
    bool active = false, queued = false, closing = false, showOsd = false;
    bool ready = false;
    int selected() const {
        if (!locks || closing)
            return -1;
        for (int i = 0; i < 3; ++i)
            if (rules[i].when && locks->knowsKey(keys[i]) &&
                locks->isKeyLocked(keys[i]) == (rules[i].when == 1))
                return i;
        return -1;
    }
    static QStringList rgb(QColor c) {
        return {QString::number(c.red()), QString::number(c.green()), QString::number(c.blue())};
    }
    static QColor current() {
        QFile file("/sys/class/leds/rgb:kbd_backlight/multi_intensity");
        if (!file.open(QIODevice::ReadOnly))
            return {};
        const auto values = file.read(64).simplified().split(' ');
        if (values.size() != 3)
            return {};
        return QColor(values[0].toInt(), values[1].toInt(), values[2].toInt());
    }
    void schedule() {
        if (!closing && (active || overlay.isValid() || cli.state() != QProcess::NotRunning))
            debounce.start(55);
    }
    void sync() {
        if (cli.state() != QProcess::NotRunning) {
            queued = true;
            return;
        }
        const auto actual = current();
        if (!actual.isValid())
            return;
        if (actual != overlay) {
            base = actual; // A manual or KDE color change becomes the new base.
            overlay = {};
        }
        int i = selected();
        // Compare and remember the same 8-bit RGB triplet that sysfs returns, not HSV.
        target = i < 0 ? base : QColor::fromRgb(rules[i].tint(base).rgb());
        if (!target.isValid() || actual == target)
            return;
        cli.start(QCoreApplication::applicationDirPath() + "/clevoctl",
                  QStringList{"indicator"} + rgb(actual) + rgb(target));
    }
    void configure() {
        active = std::any_of(rules.begin(), rules.end(), [](auto r) { return r.when != 0; });
        if ((active || showOsd) && !locks) {
            locks = new KModifierKeyInfo(this);
            // KWin sends the initial lock state when subscribing. Do not announce it.
            ready = false;
            QTimer::singleShot(300, locks, [this] { ready = true; });
            connect(locks, &KModifierKeyInfo::keyLocked, this, [this](Qt::Key key, bool locked) {
                if (std::find(keys.begin(), keys.end(), key) == keys.end())
                    return;
                if (ready && showOsd && notify && !closing)
                    notify(key, locked);
                schedule();
            });
            connect(locks, &KModifierKeyInfo::keyAdded, this, [this] { schedule(); });
        } else if (!active && !showOsd && locks) {
            delete locks;
            locks = nullptr;
        }
        schedule();
    }

  public:
    std::function<void(QString)> error;
    std::function<void(Qt::Key, bool)> notify;
    void setOsd(bool enabled) {
        showOsd = enabled;
        configure();
    }
    void start(bool osd = false) {
        showOsd = osd;
        QSettings settings;
        for (int i = 0; i < 3; ++i) {
            settings.beginGroup(QString("lockLights/%1").arg(names[i]));
            auto &r = rules[i];
            r.when = qBound(0, settings.value("when", 0).toInt(), 2);
            r.shift = qBound(0, settings.value("shift", 0).toInt(), 359);
            r.fixed = settings.value("color", r.fixed).value<QColor>();
            settings.endGroup();
        }
        debounce.setSingleShot(true);
        connect(&debounce, &QTimer::timeout, this, [this] { sync(); });
        connect(&cli, &QProcess::finished, this, [this](int code) {
            const auto reply = QJsonDocument::fromJson(cli.readAllStandardOutput()).object();
            const auto message = QString::fromUtf8(cli.readAllStandardError()).trimmed();
            if (code == 0 && reply.value("applied").toBool())
                overlay = target == base ? QColor{} : target;
            else if (code && error && !closing)
                error(message);
            if (queued) {
                queued = false;
                schedule();
            }
        });
        connect(qApp, &QCoreApplication::aboutToQuit, this, [this] {
            closing = true;
            debounce.stop();
            if (cli.state() != QProcess::NotRunning)
                cli.waitForFinished(700);
            if (overlay.isValid()) {
                sync();
                if (cli.state() != QProcess::NotRunning)
                    cli.waitForFinished(700);
            }
        });
        configure();
    }
    void changed() { schedule(); }
    QColor original(QColor c) const { return c == overlay && base.isValid() ? base : c; }
    void edit(QWidget *parent) {
        QDialog dialog(parent);
        dialog.setWindowTitle("锁定键 · 背光提示");
        auto grid = new QGridLayout(&dialog);
        grid->setSpacing(12);
        auto note = new QLabel("单区背光同一时间显示一种提示，优先级从上到下。解除后恢复底色。\n数"
                               "字键通常默认开启，建议 Num Lock 选「关闭时」。");
        grid->addWidget(note, 0, 0, 1, 4);
        auto draft = rules;
        for (int i = 0; i < 3; ++i) {
            auto &r = draft[i];
            auto when = new QComboBox, style = new QComboBox;
            when->addItems({"不提示", "开启时", "关闭时"});
            when->setCurrentIndex(r.when);
            style->addItems({"指定颜色", "色相 +60°", "色相 +120°", "互补色 +180°", "色相 +240°"});
            style->setCurrentIndex(r.shift / 60);
            auto color = new QPushButton;
            auto update = [this, when, style, color, &r] {
                r.when = when->currentIndex();
                r.shift = style->currentIndex() * 60;
                style->setEnabled(r.when != 0);
                color->setEnabled(r.when && !r.shift);
                auto c = r.tint(original(current()));
                QPixmap swatch(20, 20);
                swatch.fill(c);
                color->setIcon(QIcon(swatch));
                color->setText(c.name().toUpper());
            };
            connect(when, &QComboBox::currentIndexChanged, &dialog, update);
            connect(style, &QComboBox::currentIndexChanged, &dialog, update);
            connect(color, &QPushButton::clicked, &dialog, [&, update] {
                auto c = QColorDialog::getColor(r.fixed, &dialog, "锁定提示颜色");
                if (c.isValid()) {
                    r.fixed = c;
                    update();
                }
            });
            grid->addWidget(new QLabel(names[i]), i + 1, 0);
            grid->addWidget(when, i + 1, 1);
            grid->addWidget(style, i + 1, 2);
            grid->addWidget(color, i + 1, 3);
            update();
        }
        auto buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel);
        grid->addWidget(buttons, 4, 0, 1, 4);
        connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        if (dialog.exec() != QDialog::Accepted)
            return;
        rules = draft;
        QSettings settings;
        for (int i = 0; i < 3; ++i) {
            settings.beginGroup(QString("lockLights/%1").arg(names[i]));
            settings.setValue("when", rules[i].when);
            settings.setValue("color", rules[i].fixed);
            settings.setValue("shift", rules[i].shift);
            settings.endGroup();
        }
        configure();
    }
};
} // namespace desktop
