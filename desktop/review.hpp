#pragma once
#include "editor.hpp"
#include <QDialog>
#include <QDialogButtonBox>
#include <QPlainTextEdit>

namespace desktop {
enum class Scope { Profile, Bindings, All };

inline QJsonObject scopedDraft(QJsonObject saved, const QJsonObject &draft, const QString &key,
                               Scope scope) {
    if (scope == Scope::All)
        return draft;
    if (scope == Scope::Bindings) {
        for (auto k : {"ac", "battery"})
            saved[k] = draft.value(k);
    } else {
        auto profiles = saved.value("profiles").toObject();
        profiles[key] = draft.value("profiles").toObject().value(key);
        saved["profiles"] = profiles;
    }
    return saved;
}

inline QString summaryLine(const QString &key, const QJsonObject &p, bool hold = false) {
    return profileLabel(key) + "  ·  " + modeLabel(p.value("mode").toString()) + "档  ·  " +
           (hold ? QString("已交还固件") : modeLabel(p.value("fan").toString()));
}

inline QString changes(const QJsonObject &base, const QJsonObject &draft, const QString &active) {
    QStringList lines;
    auto before = base.value("profiles").toObject(), after = draft.value("profiles").toObject();
    auto keys = before.keys() + after.keys();
    keys.removeDuplicates();
    auto numbers = [](QJsonArray a) {
        QStringList parts;
        for (auto n : a)
            parts << QString::number(n.toInt());
        return parts.join(" / ");
    };
    for (auto key : keys) {
        if (before.value(key) == after.value(key))
            continue;
        const auto a = before.value(key).toObject(), b = after.value(key).toObject();
        QString action = a.isEmpty() ? "新增" : b.isEmpty() ? "删除" : "修改";
        lines << action + "  ·  " + profileLabel(key) + (key == active ? "（当前运行）" : "");
        auto diff = [&](QString title, QString oldValue, QString newValue) {
            if (oldValue == newValue)
                return;
            lines << "    " + title + "：" +
                         (a.isEmpty()   ? newValue
                          : b.isEmpty() ? oldValue
                                        : oldValue + "  →  " + newValue);
        };
        for (auto k : {"mode", "fan"})
            diff(QString(k) == "mode" ? "固件档位" : "风扇", modeLabel(a.value(k).toString()),
                 modeLabel(b.value(k).toString()));
        for (int i : {0, 1}) {
            QString side = i ? "gpu" : "cpu";
            auto stop = [&](const QJsonObject &p) {
                if (p.isEmpty())
                    return QString();
                auto values = p.value(side).toArray();
                int n = 0;
                while (n < 6 && values.at(n) == 0)
                    ++n;
                return n ? QString("%1°C 停 / %2°C 启").arg(10 + n * 10).arg(15 + n * 10)
                         : QString("不停转");
            };
            diff(side.toUpper() + " 软件启停", stop(a), stop(b));
            diff(side.toUpper() + " 软件曲线 (%)", numbers(a.value(side).toArray()),
                 numbers(b.value(side).toArray()));
            auto row = [i](const QJsonObject &p) {
                if (p.isEmpty())
                    return QString();
                auto r = p.value("ec_curve").toArray(Curves::defaults()).at(i).toArray();
                return QString("%1°C/%2% · %3°C/%4%")
                    .arg(r.at(0).toInt())
                    .arg(r.at(1).toInt())
                    .arg(r.at(2).toInt())
                    .arg(r.at(3).toInt());
            };
            diff(side.toUpper() + " EC 节点", row(a), row(b));
        }
        diff("互助 GPU→CPU / CPU→GPU (%)", numbers(a.value("coupling").toArray()),
             numbers(b.value("coupling").toArray()));
        diff("降速等待 (秒)", a.value("delay").toVariant().toString(),
             b.value("delay").toVariant().toString());
        lines << "";
    }
    for (auto k : {"ac", "battery"})
        if (base.value(k) != draft.value(k))
            lines << QString(QString(k) == "ac" ? "插电默认：" : "电池默认：") +
                         profileLabel(base.value(k).toString()) + "  →  " +
                         profileLabel(draft.value(k).toString());
    return lines.join('\n').trimmed();
}

inline bool confirmSave(QWidget *parent, const QJsonObject &base, const QJsonObject &draft,
                        const QJsonObject &plan, bool remaining) {
    QDialog dialog(parent);
    dialog.setWindowTitle("保存前核对");
    dialog.setMinimumWidth(540);
    auto layout = new QVBoxLayout(&dialog);
    layout->setSpacing(14);
    layout->setContentsMargins(20, 20, 20, 18);
    auto label = [&](QString text) {
        auto l = new QLabel;
        l->setTextFormat(Qt::PlainText);
        l->setWordWrap(true);
        l->setText(text);
        layout->addWidget(l);
        return l;
    };
    auto active = plan["profile"].toString(), next = plan["next"].toString();
    auto old = base["profiles"].toObject().value(active).toObject();
    auto target = draft["profiles"].toObject().value(next).toObject();
    bool apply = plan["apply"].toBool(), hold = plan["hold"].toBool();
    if (plan["odm_readback"].isString()) {
        old["mode"] = plan["odm_readback"];
        if (!apply)
            target["mode"] = plan["odm_readback"];
    }
    if (plan["fan_override"].isString()) {
        hold = false;
        old["fan"] = plan["fan_override"];
        if (!apply)
            target["fan"] = plan["fan_override"];
    }
    label("当前运行：" + summaryLine(active, old, hold) +
          (plan["follow"].toBool() ? "（电源联动）" : "（临时）"));
    QString impact = "仅保存，不改变当前档位和风扇控制。";
    if (apply)
        impact = "保存后立即应用：" + summaryLine(next, target);
    else if (active != next)
        impact = "切换到「" + profileLabel(next) + "」，档位和风扇控制不变。";
    if (plan["next_follow"] != plan["follow"])
        impact += "（恢复电源联动）";
    if (hold && apply)
        impact += "\n将结束交还状态，重新应用方案。";
    if (plan["offset"].isObject() && target.value("mode") != "performance")
        impact += "\n离开性能档，将关闭临时独显超频。";
    auto heading = label(impact);
    auto font = heading->font();
    font.setBold(true);
    heading->setFont(font);
    auto details = new QPlainTextEdit(changes(base, draft, active));
    details->setReadOnly(true);
    details->document()->setDocumentMargin(12);
    details->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    dialog.resize(620, 195 + qBound(3, details->blockCount(), 16) *
                                 details->fontMetrics().lineSpacing());
    details->setAccessibleName("本次保存的差异");
    layout->addWidget(details, 1);
    if (remaining)
        label("其他改动仍保留为草稿，本次不保存。");
    auto buttons = new QDialogButtonBox;
    auto back = buttons->addButton("返回编辑", QDialogButtonBox::RejectRole);
    buttons->addButton(apply ? "保存并立即应用" : "确认保存", QDialogButtonBox::AcceptRole);
    for (auto button : buttons->buttons())
        button->setMinimumHeight(36);
    layout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    back->setDefault(true);
    back->setFocus();
    return dialog.exec() == QDialog::Accepted;
}
} // namespace desktop
