#pragma once
#include <QComboBox>
#include <QGridLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QTimer>
#include <functional>

namespace desktop {
class Offsets : public QWidget {
    QProcess process;
    QLabel status, measured;
    QPushButton read{"读取实际偏移"}, apply{"开启超频"}, off{"关闭超频"};
    QComboBox core, memory;
    bool available = false;
    QJsonObject requested;
    void sync() {
        apply.setEnabled(!busy() && available &&
                         (core.currentData().toInt() || memory.currentData().toInt()));
        read.setEnabled(!busy());
    }

  public:
    std::function<void(QStringList)> submit;
    bool busy() const { return process.state() != QProcess::NotRunning; }
    void sample(const QJsonObject &v) {
        auto o = v.value("offset_request").toObject();
        bool on = !o.isEmpty();
        if (o != requested) {
            requested = o;
            if (on) {
                core.setCurrentIndex(core.findData(o.value("core").toInt()));
                memory.setCurrentIndex(memory.findData(o.value("memory").toInt()));
            }
        }
        available = v.contains("offset_note") && v.value("odm_request") == "performance" &&
                    v.value("odm_readback") == "performance" &&
                    v.value("battery").toObject().value("ac") == 1 && v.value("fault").isNull();
        auto note = v.value("offset_note").toString("请更新后台");
        status.setText((on          ? QString("请求 · 核心 +%1 / 显存 +%2 MHz · ")
                                          .arg(o.value("core").toInt())
                                          .arg(o.value("memory").toInt())
                        : !v.value("odm_readback").isString() ? QString("无法确认固件档位 · ")
                        : available ? QString()
                                    : QString("需插电并使用性能档 · ")) +
                       note);
        apply.setText(on ? "更新偏移" : "开启超频");
        off.setEnabled(on || note.contains("撤销失败"));
        sync();
    }
    Offsets() {
        auto g = new QGridLayout(this);
        g->setContentsMargins(0, 0, 0, 0);
        status.setWordWrap(true);
        status.setTextFormat(Qt::PlainText);
        g->addWidget(&status, 0, 0, 1, 5);
        g->addWidget(&read, 0, 5);
        for (auto b : {&core, &memory}) {
            for (int n = 0; n <= (b == &core ? 200 : 300); n += 100)
                b->addItem(QString("%1 MHz").arg(n), n);
            connect(b, &QComboBox::currentIndexChanged, this, [this] { sync(); });
        }
        core.setAccessibleName("核心偏移");
        memory.setAccessibleName("显存偏移");
        g->addWidget(new QLabel("核心"), 1, 0);
        g->addWidget(&core, 1, 1);
        g->addWidget(new QLabel("显存"), 1, 2);
        g->addWidget(&memory, 1, 3);
        g->addWidget(&apply, 1, 4);
        g->addWidget(&off, 1, 5);
        g->addWidget(&measured, 2, 0, 1, 6);

        off.setEnabled(false);
        off.setToolTip("撤销本次开启的核心与显存偏移。");
        connect(&apply, &QPushButton::clicked, this, [this] {
            if (submit &&
                QMessageBox::warning(this, "临时超频",
                                     "超频可能导致花屏、崩溃或数据丢失。确认应用当前偏移？",
                                     QMessageBox::Yes | QMessageBox::Cancel,
                                     QMessageBox::Cancel) == QMessageBox::Yes)
                submit({"offset", QString::number(core.currentData().toInt()),
                        QString::number(memory.currentData().toInt())});
        });
        connect(&off, &QPushButton::clicked, this, [this] {
            if (submit)
                submit({"offset", "off"});
        });
        connect(&read, &QPushButton::clicked, this, [this] {
            measured.setText("正在读取…");
            process.start("/usr/bin/timeout", {"-k", "1", "6", "/usr/local/libexec/clevo-offset"});
            sync();
        });
        connect(&process, &QProcess::errorOccurred, this, [this](auto) {
            measured.setText("无法启动读取工具");
            sync();
        });
        connect(&process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus exit) {
            auto result = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
            measured.setText(!code && exit == QProcess::NormalExit &&
                                     result.value("core").isDouble() &&
                                     result.value("memory").isDouble()
                                 ? QString("上次手动读取：核心 %1 / 显存 %2 MHz")
                                       .arg(result.value("core").toInt())
                                       .arg(result.value("memory").toInt())
                                 : QString("未能读取偏移"));
            sync();
        });
        sync();
    }
};
} // namespace desktop
