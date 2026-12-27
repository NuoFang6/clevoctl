#pragma once
#include "review.hpp"
#include <QListWidget>
#include <QSettings>

namespace desktop {
inline QStringList cycleNames(const QJsonObject &profiles) {
    QStringList result;
    for (const auto &key : QSettings().value("gaugeProfiles").toStringList())
        if (profiles.contains(key) && !result.contains(key))
            result << key;
    return result;
}

inline bool editCycle(QWidget *parent, const QJsonObject &profiles) {
    QDialog dialog(parent);
    dialog.setWindowTitle("Fn+3 · 自定义循环");
    dialog.resize(560, 420);
    auto layout = new QVBoxLayout(&dialog);
    layout->setSpacing(12);
    layout->addWidget(
        new QLabel("勾选至少两个已保存的方案。每次按键按列表顺序切换，末尾回到首项。"));
    auto list = new QListWidget;
    list->setAccessibleName("Fn+3 循环顺序");
    list->setDragDropMode(QAbstractItemView::InternalMove);
    layout->addWidget(list, 1);
    const auto checked = cycleNames(profiles);
    auto keys = checked + profiles.keys();
    keys.removeDuplicates();
    for (const auto &key : keys) {
        auto item = new QListWidgetItem(summaryLine(key, profiles.value(key).toObject()), list);
        item->setData(Qt::UserRole, key);
        item->setFlags(item->flags() & ~Qt::ItemIsDropEnabled);
        item->setCheckState(checked.contains(key) ? Qt::Checked : Qt::Unchecked);
        item->setSizeHint(QSize(0, 38));
    }
    auto row = new QHBoxLayout;
    layout->addLayout(row);
    auto up = new QPushButton("上移"), down = new QPushButton("下移");
    row->addWidget(up);
    row->addWidget(down);
    row->addStretch();
    auto buttons = new QDialogButtonBox;
    auto save = buttons->addButton("保存循环顺序", QDialogButtonBox::AcceptRole);
    buttons->addButton("取消", QDialogButtonBox::RejectRole);
    row->addWidget(buttons);
    auto selection = [list] {
        QStringList order;
        for (int i = 0; i < list->count(); ++i) {
            auto item = list->item(i);
            if (item->checkState() == Qt::Checked)
                order << item->data(Qt::UserRole).toString();
        }
        return order;
    };
    auto sync = [=] {
        int i = list->currentRow();
        up->setEnabled(i > 0);
        down->setEnabled(i >= 0 && i + 1 < list->count());
        save->setEnabled(selection().size() >= 2);
    };
    for (auto b : {up, down})
        QObject::connect(b, &QPushButton::clicked, &dialog, [=] {
            int i = list->currentRow(), j = i + (b == up ? -1 : 1);
            if (i < 0 || j < 0 || j >= list->count())
                return;
            list->insertItem(j, list->takeItem(i));
            list->setCurrentRow(j);
            sync();
        });
    QObject::connect(list, &QListWidget::currentRowChanged, &dialog, sync);
    QObject::connect(list, &QListWidget::itemChanged, &dialog, sync);
    QObject::connect(list->model(), &QAbstractItemModel::rowsMoved, &dialog, sync);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    list->setCurrentRow(0);
    sync();
    if (dialog.exec() != QDialog::Accepted)
        return false;
    QSettings().setValue("gaugeProfiles", selection());
    return true;
}
} // namespace desktop
