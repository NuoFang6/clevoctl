#pragma once
#include "dashboard.hpp"
#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QKeySequence>
#include <QLabel>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QShortcut>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QTimer>
#include <QToolTip>
#include <QVBoxLayout>
#include <array>

inline QString modeLabel(const QString &s) {
    static const QMap<QString, QString> labels = {{"performance", "性能"},
                                                  {"quiet", "安静"},
                                                  {"power_saving", "省电"},
                                                  {"entertainment", "娱乐"},
                                                  {"slow", "EC 慢风扇"},
                                                  {"table", "EC 自定义曲线"},
                                                  {"silent", "Silent 静音"},
                                                  {"full", "EC 全速"},
                                                  {"max_q", "Max-Q"},
                                                  {"auto", "EC 自动"},
                                                  {"max", "软件全速"},
                                                  {"cross", "热负载互助曲线"},
                                                  {"independent", "软件独立曲线"}};
    return labels.value(s, s);
}

inline QString profileLabel(const QString &key) {
    static const QStringList builtins{"performance", "quiet", "power_saving", "entertainment"};
    if (builtins.contains(key))
        return modeLabel(key);
    for (const auto &id : builtins)
        if (key == modeLabel(id))
            return key + "（自定义）";
    return key;
}

inline QString firmwareLabel(const QJsonObject &v) {
    const auto actual = v["odm_readback"].toString();
    return actual.isEmpty() ? "请求" + modeLabel(v["odm_request"].toString()) + "档"
                            : modeLabel(actual) + "档";
}

#include "curves.hpp"
#include <QScopedValueRollback>

class Editor : public QWidget {
    QJsonObject config;
    // Member containers must outlive their child widgets.
    QWidget curvePanel, tuning, weights;
    QComboBox names, mode, source, ecFan, fan, ac, battery, line, linkMode;
    QLabel firmware;
    QJsonObject live;
    QPushButton remove{"删除"};
    QLabel origin, behavior, assist, sensors;
    Curves curves;
    QPushButton resetProfile{"恢复默认"};
    Curves ecCurves{true};
    QLabel curveNote, thresholds;

    QSpinBox weightCPU, weightGPU, delay;
    QString current;
    bool loading = false;
    void showProfile() {
        QScopedValueRollback<bool> guard(loading, true);
        current = names.currentData().toString();
        auto p = config["profiles"].toObject().value(current).toObject();
        mode.setCurrentIndex(mode.findData(p["mode"].toString()));
        mode.setEnabled(!isBuiltin());
        auto kind = p["fan"].toString();
        int ecIndex = ecFan.findData(kind);
        source.setCurrentIndex(ecIndex >= 0 ? 0 : 1);
        ecFan.setCurrentIndex(qMax(0, ecIndex));
        linkMode.setCurrentIndex(qMax(0, linkMode.findData(kind)));
        fan.setCurrentIndex(kind == "max" ? 1 : 0);
        auto rows = p.value("ec_curve").toArray();
        for (int i : {0, 1})
            ecCurves.load(i, rows.at(i).toArray());
        curves.load(0, p["cpu"].toArray());
        curves.load(1, p["gpu"].toArray());
        auto coupling = p["coupling"].toArray();
        weightCPU.setValue(coupling.at(0).toInt());
        weightGPU.setValue(coupling.at(1).toInt());
        delay.setValue(p["delay"].toInt());
        sync();
    }
    bool isBuiltin() const { return mode.findData(current) >= 0; }
    QString strategy() const {
        if (source.currentIndex() == 0)
            return ecFan.currentData().toString();
        auto f = fan.currentData().toString();
        return f == "independent" ? linkMode.currentData().toString() : f;
    }
    void sync() {
        auto f = strategy();
        const bool ec = source.currentIndex() == 0;
        fan.setVisible(!ec);
        ecFan.setVisible(ec);
        const auto supported =
            live.value("ec").toObject().value("capabilities").toObject().value("fan").toArray();
        auto model = qobject_cast<QStandardItemModel *>(ecFan.model());
        for (int i = 1; i < ecFan.count(); ++i) {
            auto id = ecFan.itemData(i).toString();
            bool ok =
                supported.contains(id) && (id != "slow" || mode.currentData() == "entertainment");
            model->item(i)->setEnabled(ok);
        }
        const bool manual = f == "cross" || f == "independent";
        origin.setText(isBuiltin() ? "基础方案 · 固件档位固定，风扇策略可单独选择"
                                   : "自定义方案 · 下方档位只修改本方案，不会改选编辑对象");
        remove.setEnabled(!isBuiltin() && ac.currentData() != current &&
                          battery.currentData() != current);
        behavior.setText(
            f == "slow"     ? "娱乐档原生寂静模式，由 EC 控制。与 Silent 是不同的固件指令。"
            : f == "table"  ? "独立编辑 CPU 和 GPU 的中间两点，由 EC 执行，不使用软件联动。"
            : f == "silent" ? "本机未开放 FanLess。娱乐档请使用慢风扇。"
            : f == "full"   ? "由 EC 保持双扇全速；不需要软件持续下发占空比。"
            : f == "max_q"  ? "本机在娱乐和性能档均回退到自动。"
            : f == "auto"   ? "由固件按当前整机档位调速。慢风扇仅限娱乐档；Max-Q 在本机退回自动。"
            : f == "max"    ? "两只风扇持续全速，噪声较大。"
            : f == "cross"  ? "GPU 温度达到 80°C 时，CPU 风扇按曲线互助；只有 CPU 封装温度达到 85°C 且 GPU 达到 80°C，GPU 风扇才按 CPU 曲线补风。"
                            : "CPU 和 GPU 分别按各自的 EC 温度调速。");
        curvePanel.setVisible(manual || f == "table");
        curves.setVisible(manual);
        thresholds.setVisible(manual);
        ecCurves.setVisible(f == "table");
        curveNote.setText(f == "table"
                              ? "拖动空心节点可改变温度和指令。固定端点：40°C / 25% → CPU "
                                "100°C、GPU 99°C / 100%。方案生效时写入，退出自动还原。"
                              : "0% 停转，运行时最低 25%。低温持续至少 10 秒才停，回升 5°C "
                                "再启动。热负载互助受 GPU 80°C 和 CPU 封装 85°C 条件门控。80°C "
                                "起至少 30%，90°C 起至少 40%。");
        resetProfile.setVisible(!isBuiltin());

        tuning.setVisible(manual);
        weights.setVisible(f == "cross");
        assist.setText(QString("GPU ≥80°C、需求 80% 时 CPU 风扇至少 %1%；CPU 封装 ≥85°C 且 GPU ≥80°C、CPU 需求 80% 时 GPU 风扇至少 %2%。")
                           .arg((80 * weightCPU.value() + 99) / 100)
                           .arg((80 * weightGPU.value() + 99) / 100));
        auto m = mode.currentData().toString();
        auto ref = m == "performance" ? "65 / 120" : m == "entertainment" ? "45 / 115" : "15 / 30";
        QString details = QString("本机插电实测  ·  持续 / 短时：%1 W").arg(ref);
        if (live.value("odm_request") == m && live.value("pl1_w").isDouble() &&
            live.value("pl2_w").isDouble())
            details += QString("    当前回读：%1 / %2 W")
                           .arg(live.value("pl1_w").toDouble())
                           .arg(live.value("pl2_w").toDouble());
        firmware.setText(details);
    }
    QJsonObject snapshot() const {
        if (loading || current.isEmpty())
            return config;
        auto draft = config;
        QJsonObject p{{"mode", mode.currentData().toString()},
                      {"fan", strategy()},
                      {"cpu", curves.values(0)},
                      {"gpu", curves.values(1)},
                      {"coupling", QJsonArray{weightCPU.value(), weightGPU.value()}},
                      {"delay", delay.value()}};
        auto profiles = config.value("profiles").toObject();
        if (ecCurves.rows() != Curves::defaults() ||
            profiles.value(current).toObject().value("ec_curve") == Curves::defaults())
            p["ec_curve"] = ecCurves.rows();
        profiles[current] = p;
        draft["profiles"] = profiles;
        draft["ac"] = ac.currentData().toString();
        draft["battery"] = battery.currentData().toString();
        return draft;
    }

  public:
    QPushButton save{"保存本方案…"}, reload{"重新读取"};
    void addBindings(QHBoxLayout *row) {
        row->addWidget(new QLabel("插电默认"));
        row->addWidget(&ac, 1);
        row->addWidget(new QLabel("电池默认"));
        row->addWidget(&battery, 1);
        ac.setAccessibleName("全局插电默认方案");
        battery.setAccessibleName("全局电池默认方案");
        ac.setObjectName("globalAC");
        battery.setObjectName("globalBattery");
    }
    void sample(const QJsonObject &status) {
        const auto capabilities = [](const QJsonObject &v) {
            return v.value("ec").toObject().value("capabilities");
        };
        bool changed = live.isEmpty() || capabilities(live) != capabilities(status);
        for (auto key : {"odm_request", "pl1_w", "pl2_w"})
            changed |= live.value(key) != status.value(key);
        live = status;
        if (changed)
            sync();
        auto values = status.value("ec_temp_c").toArray();
        curves.sample(values);
        ecCurves.sample(values);
        auto temp = [&](int i) {
            return values.at(i).isDouble() ? QString::number(values.at(i).toInt()) + "°C"
                                           : QString("—");
        };
        sensors.setText(QString("当前   CPU %1   /   GPU %2").arg(temp(0), temp(1)));
    }
    void markDrafts(const QJsonObject &saved, const QJsonObject &draft) {
        for (int i = 0; i < names.count(); ++i) {
            auto key = names.itemData(i).toString();
            auto label = profileLabel(key) + (saved.value(key) != draft.value(key) ? " *" : "");
            if (names.itemText(i) != label)
                names.setItemText(i, label);
        }
    }
    QString selected() const { return current; }
    QString validation() const { return validation(value()); }
    static QString validation(const QJsonObject &draft) {
        auto all = draft.value("profiles").toObject();
        if (all.size() > 24)
            return "最多保存 24 个方案。";
        for (const auto &key : all.keys()) {
            auto p = all[key].toObject();
            if (p.value("fan") == "slow" && p.value("mode") != "entertainment")
                return "慢风扇仅限娱乐档。";
            if (key.toUtf8().size() > 72)
                return "方案名称过长，请控制在 24 个汉字内。";
            if (p.contains("ec_curve")) {
                auto rows = p.value("ec_curve").toArray();
                if (rows.size() != 2)
                    return "需要两路 EC 曲线。";
                for (int side = 0; side < 2; ++side) {
                    auto a = rows.at(side).toArray();
                    int x = a.at(0).toInt(-1), y = a.at(1).toInt(-1), u = a.at(2).toInt(-1),
                        v = a.at(3).toInt(-1);
                    if (a.size() != 4 || x <= 40 || x >= u || u >= 100 - side || y <= 25 ||
                        y >= v || v >= 100)
                        return profileLabel(key) + "：EC 温度和指令需在端点内严格递增。";
                }
            }
            for (QString side : {"cpu", "gpu"}) {
                auto a = p[side].toArray();
                if (a.size() != 9 || a.at(6).toInt() == 0)
                    return profileLabel(key) + "：需要九个节点，80°C 起不能停转。";
                for (auto v : a)
                    if (!v.isDouble() || v.toInt(-1) < 0 || v.toInt() > 100 ||
                        (v.toInt() > 0 && v.toInt() < 25))
                        return profileLabel(key) + "：请选择 0% 或 25–100%。";
                for (int i = 1; i < a.size(); ++i)
                    if (a[i].toInt() < a[i - 1].toInt())
                        return QString("%1 的 %2 曲线在 %3°C 下降，请调整节点。")
                            .arg(profileLabel(key), side.toUpper())
                            .arg(20 + i * 10);
            }
        }
        return {};
    }
    Editor() {
        auto root = new QVBoxLayout(this);
        root->setContentsMargins(16, 16, 16, 16);
        root->setSpacing(12);
        auto section = [root](QWidget *widget) {
            widget->setObjectName("card");
            widget->setAttribute(Qt::WA_StyledBackground);
            root->addWidget(widget);
            auto v = new QVBoxLayout(widget);
            v->setContentsMargins(16, 12, 16, 12);
            v->setSpacing(10);
            return v;
        };
        auto row = [](QVBoxLayout *v) {
            auto h = new QHBoxLayout;
            h->setSpacing(10);
            v->addLayout(h);
            return h;
        };
        auto field = [](QHBoxLayout *h, QString name, QWidget *w) {
            w->setAccessibleName(name);
            h->addWidget(new QLabel(name));
            h->addWidget(w, 1);
        };
        for (auto l : {&origin, &behavior, &assist}) {
            l->setObjectName("caption");
            l->setWordWrap(true);
        }
        auto main = section(new QWidget);
        auto top = row(main);
        auto copy = new QPushButton(QIcon::fromTheme("edit-copy"), "复制方案");
        field(top, "编辑对象", &names);
        top->addWidget(copy);
        resetProfile.setObjectName("resetProfile");
        top->addWidget(&resetProfile);
        top->addWidget(&remove);
        resetProfile.setToolTip(
            "保留名称、固件档位与电源绑定；恢复自动散热及两种默认曲线。保存后生效。");

        connect(&resetProfile, &QPushButton::clicked, this, [this] {
            if (isBuiltin())
                return;
            auto p = live.value("preset_defaults").toObject();
            if (p.isEmpty()) {
                QMessageBox::information(this, "恢复默认", "请先更新并连接后台。");
                return;
            }
            p["mode"] = mode.currentData().toString();
            auto all = config.value("profiles").toObject();
            all[current] = p;
            config["profiles"] = all;
            showProfile();
        });
        main->addWidget(&origin);
        main->setSpacing(7);
        for (QString m : {"quiet", "power_saving", "entertainment", "performance"})
            mode.addItem(modeLabel(m), m);
        source.setObjectName("fanSource");
        source.addItem("EC 调速", "ec");
        source.addItem("软件调速", "software");
        ecFan.setObjectName("ecFanMode");
        ecFan.setAccessibleName("EC 风扇模式");
        for (QString id : {"auto", "silent", "slow", "table", "full", "max_q"})
            ecFan.addItem(modeLabel(id), id);
        ecFan.setItemText(1, "Silent · 本机不支持");
        ecFan.setItemText(5, "Max-Q · 本机退回自动");
        fan.addItem("九点曲线", "independent");
        fan.addItem("全速 · 100%", "max");
        fan.setAccessibleName("软件风扇模式");
        auto selectors = row(main);
        field(selectors, "方案内档位", &mode);
        field(selectors, "风扇控制", &source);
        selectors->addWidget(&ecFan, 1);
        selectors->addWidget(&fan, 1);
        behavior.setWordWrap(true);
        firmware.setWordWrap(true);
        firmware.setToolTip("左侧为这台 CV15S "
                            "对应档位的历史测量，不是保证功耗。右侧仅在与当前固件请求一致时显示。");
        main->addWidget(&firmware);
        main->addWidget(&behavior);
        auto graph = section(&curvePanel);
        graph->setSpacing(7);
        ecCurves.setToolTip("选中 CPU 或 GPU，拖动中间两点；首尾固定。温度和指令都必须严格递增。");
        curves.setToolTip("竖虚线标记当前 EC 温度。横轴固定，上下拖动改变百分比；低于 20°C 或高于 "
                          "100°C 沿用最近端点。按 F1 查看详情。");
        auto canvas = row(graph);
        line.addItems({"CPU 实线", "GPU 虚线"});
        line.setAccessibleName("拖动编辑的曲线");
        canvas->addWidget(&line);
        connect(&line, &QComboBox::currentIndexChanged, &curves, &Curves::setRow);
        connect(&line, &QComboBox::currentIndexChanged, &ecCurves, &Curves::setRow);
        canvas->addStretch();
        canvas->addWidget(&sensors);
        auto mirror = new QPushButton("复制到另一侧");
        canvas->addWidget(mirror);
        names.setObjectName("editorProfile");
        connect(mirror, &QPushButton::clicked, this, [this] {
            int from = line.currentIndex();
            auto &graph = strategy() == "table" ? ecCurves : curves;
            auto values = graph.values(from);
            if (strategy() == "table" && from == 0 && values.at(2).toInt() >= 99) {
                QMessageBox::information(this, "复制曲线",
                                         "GPU 终点为 99°C，请先把第三个节点降至 98°C 或以下。");
                return;
            }
            graph.load(1 - from, values);
        });
        auto resetCurves = new QPushButton("重置曲线");
        canvas->addWidget(resetCurves);
        connect(resetCurves, &QPushButton::clicked, this, [this] {
            if (strategy() == "table") {
                ecCurves.load(0, {});
                ecCurves.load(1, {});
            } else {
                auto p = live.value("preset_defaults").toObject();
                if (!p.isEmpty()) {
                    curves.load(0, p.value("cpu").toArray());
                    curves.load(1, p.value("gpu").toArray());
                }
            }
        });
        fan.setObjectName("fanMode");
        curves.setObjectName("fanCurves");
        save.setObjectName("primary");
        reload.setText("重新读取");
        graph->addWidget(&thresholds);
        auto updateStops = [this] {
            thresholds.setText("CPU  " + curves.threshold(0) + "     /     GPU  " +
                               curves.threshold(1));
        };
        for (auto box : curves.findChildren<QSpinBox *>())
            connect(box, &QSpinBox::valueChanged, this, updateStops);
        updateStops();
        graph->addWidget(&curves, 1);
        ecCurves.setObjectName("ecCurves");
        graph->addWidget(&ecCurves, 1);
        curveNote.setWordWrap(true);
        auto tune = section(&tuning);
        graph->addWidget(&curveNote);

        auto speed = row(tune);
        delay.setRange(0, 60);
        delay.setSuffix(" 秒");
        linkMode.setObjectName("linkMode");
        linkMode.addItem("各自调速", "independent");
        linkMode.addItem("按比例互助", "cross");
        field(speed, "风扇联动", &linkMode);
        field(speed, "降温后等待", &delay);
        tune->addWidget(new QLabel("等待结束再逐步降速，避免噪声忽高忽低。升温时立即提速。"));
        tune->addWidget(&weights);
        auto both = new QVBoxLayout(&weights);
        both->setContentsMargins(0, 0, 0, 0);
        auto ratios = row(both);
        for (auto b : {&weightCPU, &weightGPU}) {
            b->setRange(0, 100);
            b->setSuffix(" %");
            connect(b, &QSpinBox::valueChanged, this, [this] { sync(); });
        }
        field(ratios, "CPU 风扇跟随 GPU 需求", &weightCPU);
        field(ratios, "GPU 风扇跟随 CPU 需求", &weightGPU);
        both->addWidget(&assist);
        auto explain = [](QWidget &w, QString text) {
            w.setToolTip(text);
            w.setAccessibleDescription(text);
        };
        explain(names, "切换编辑对象会保留草稿。要切换运行方案，请用概览。");
        explain(mode, "请求原厂固件档位，影响整机策略。基础方案固定，复制后可以换档。");
        explain(fan, "固件自动不使用软件曲线。自定义按 EC 温度调速；全速则持续请求两路 100%。");
        explain(line, "选择要拖动的曲线。两条重合时仍可分别修改，或直接在下方输入。");
        explain(*mirror, "将当前选中的可编辑节点覆盖到另一侧草稿。复制后仍可分别调整。");
        explain(ac, "插入电源时自动选择。保存时若正处于插电联动，也会切到它。");
        explain(battery, "拔下电源时自动选择。");
        explain(linkMode, "各自调速互不影响。按比例互助用对方需求的一部分作为下限。");
        explain(weightCPU,
                "以 GPU 需求 × 此比例作为 CPU 风扇下限。0% 不跟随，100% 至少与 GPU 需求一样高。");
        explain(weightGPU, "以 CPU 需求 × 此比例作为 GPU 风扇下限。两侧同时计算，不递归叠加。");
        explain(delay, "需求持续下降时先等 0–60 秒，再每秒约降 4 "
                       "个百分点。等待越长，风声越平稳；升速不等待。");
        root->addStretch();
        for (auto box : {&source, &ecFan, &fan, &linkMode, &mode, &ac, &battery})
            connect(box, &QComboBox::currentIndexChanged, this, [this] {
                if (!loading)
                    sync();
            });
        connect(&names, &QComboBox::currentIndexChanged, this, [this] {
            if (!loading) {
                config = snapshot();
                showProfile();
            }
        });
        connect(copy, &QPushButton::clicked, this, [this] {
            auto name = QInputDialog::getText(this, "复制方案", "新方案名称").trimmed();
            if (name.isEmpty())
                return;
            config = snapshot();
            auto profiles = config["profiles"].toObject();
            if (profiles.contains(name) || name.toUtf8().size() > 72 || profiles.size() >= 24) {
                QMessageBox::warning(this, "无法复制",
                                     "请使用唯一名称（最多 24 个汉字），方案总数不超过 24。");
                return;
            }
            profiles[name] = profiles.value(current);
            config["profiles"] = profiles;
            load(config, name);
        });
        connect(&remove, &QPushButton::clicked, this, [this] {
            if (isBuiltin() || ac.currentData() == current || battery.currentData() == current) {
                QMessageBox::information(this, "保留方案", "不能删除基础方案或电源已绑定的方案。");
                return;
            }
            config = snapshot();
            auto profiles = config["profiles"].toObject();
            if (QMessageBox::question(this, "删除副本", "从待保存配置中删除该副本？",
                                      QMessageBox::Yes | QMessageBox::No,
                                      QMessageBox::No) != QMessageBox::Yes)
                return;
            profiles.remove(current);
            config["profiles"] = profiles;
            load(config, config["ac"].toString());
        });
    }
    void load(QJsonObject c, QString selected = {}) {
        loading = true;
        config = c;
        for (auto box : {&names, &ac, &battery}) {
            box->clear();
            for (auto key : c["profiles"].toObject().keys())
                box->addItem(profileLabel(key), key);
        }
        ac.setCurrentIndex(ac.findData(c["ac"].toString()));
        battery.setCurrentIndex(battery.findData(c["battery"].toString()));
        names.setCurrentIndex(
            qMax(0, names.findData(selected.isEmpty() ? c["ac"].toString() : selected)));
        loading = false;
        showProfile();
    }
    QJsonObject value() const { return snapshot(); }
};
