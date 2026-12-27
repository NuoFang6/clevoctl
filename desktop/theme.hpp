#pragma once
#include <QApplication>
#include <QPalette>
#include <QWidget>

namespace desktop {
inline void stylePanel(QWidget *shell) {
    const bool dark = shell->palette().window().color().lightness() < 128;
    const QColor surface(dark ? "#1b2938" : "#ffffff");
    const QColor text(dark ? "#edf5fa" : "#182f43");
    const QColor line(dark ? "#354859" : "#d7e2eb");
    const QColor accent(dark ? "#67e1cf" : "#006c64");
    auto p = shell->palette();
    for (auto role : {QPalette::WindowText, QPalette::Text, QPalette::ButtonText}) {
        p.setColor(role, text);
        p.setColor(QPalette::Disabled, role, dark ? QColor("#889aaa") : QColor("#788795"));
    }
    p.setColor(QPalette::Base, surface);
    p.setColor(QPalette::Window, surface);
    p.setColor(QPalette::Button, surface);
    p.setColor(QPalette::Mid, line);
    p.setColor(QPalette::Highlight, accent);
    p.setColor(QPalette::HighlightedText, surface);
    shell->setPalette(p);
    shell->setObjectName("shell");
    shell->setStyleSheet(QString(R"(
        QWidget#shell, QScrollArea, QScrollArea > QWidget > QWidget { background:%1; }
        QWidget#card, QFrame#metric, QWidget#history, QGroupBox {
            background:%2; border:1px solid %3; border-radius:14px;
        }
        QGroupBox { margin-top:8px; padding:24px 10px 8px; }
        QGroupBox::title { subcontrol-origin:padding; left:14px; top:8px; color:%4; font-weight:600; }
        QFrame#mast { background:qlineargradient(x1:0,y1:0,x2:1,y2:0,stop:0 #12304b,stop:1 #0b525b); border-radius:15px; }
        QFrame#mast QLabel { color:#f2fafc; }
        QFrame#mast QLabel#stamp { color:#c4e3e4; }
        QProgressBar { background:%3; border:0; border-radius:4px; }
        QProgressBar::chunk { background:qlineargradient(x1:0,y1:0,x2:1,y2:0,stop:0 %4,stop:1 %8); border-radius:4px; }
        QLabel#section { color:%4; font-size:11pt; font-weight:600; }
        QLabel#caption { color:%6; }
        QLabel#badge { color:%4; background:%7; padding:6px 10px; border-radius:7px; font-weight:600; }
        QLabel#reading { color:%4; font-weight:700; }
        QTabWidget::pane { border:0; }
        QTabBar { background:transparent; border:none; }
        QTabBar::tab { color:%6; padding:10px 18px; margin:0 3px; border-radius:9px; }
        QTabBar::tab:hover:!selected { background:%3; }
        QTabBar::tab:selected { color:%4; background:%7; font-weight:700; }
        QTabBar::tab:selected:focus { border:1px solid %4; }
        QPushButton { background:%2; border:1px solid %5; padding:0 13px; border-radius:9px; min-height:33px; }
        QPushButton:hover:enabled { background:%7; border-color:%4; color:%4; }
        QPushButton#primary:enabled { background:%4; border-color:%4; color:%2; font-weight:600; }
        QPushButton#primary:hover:enabled { background:%8; }
        QPushButton:pressed:enabled, QPushButton#primary:pressed:enabled { background:%3; color:palette(text); }
        QPushButton:disabled { border-color:%3; background:%1; }
        QFrame#mast QPushButton { background:#184d60; color:#f5ffff; border:1px solid #60929e; }
        QFrame#mast QPushButton#chargeChip { background:#d0f6ed; color:#064c48; font-weight:700; border:0; }
        QFrame#mast QPushButton#chargeChip[urgent="true"] { background:#ffe1d9; color:#85182b; }
        QFrame#mast QPushButton:hover, QFrame#mast QPushButton:focus { background:#206674; border:2px solid #aefff1; }
        QFrame#mast QPushButton#chargeChip:hover, QFrame#mast QPushButton#chargeChip:focus { background:#ffffff; border:2px solid #58ecd0; }
        QPushButton:focus, QPushButton#primary:focus { border:2px solid %8; }
        QComboBox, QSpinBox, QLineEdit, QListWidget, QTextBrowser { background:%2; border:1px solid %5; border-radius:8px; padding:1px 6px; }
        QComboBox, QSpinBox { min-height:32px; selection-background-color:%4; }
        QComboBox:hover:enabled, QSpinBox:hover:enabled, QLineEdit:focus, QComboBox:focus, QSpinBox:focus { border-color:%4; }
        QComboBox QAbstractItemView, QMenu { background:%2; padding:5px; border:1px solid %3; selection-background-color:%4; }
        QMenu::item { padding:7px 24px; border-radius:5px; }
        QMenu::item:selected { background:%7; color:%4; }
        QCheckBox { spacing:9px; padding:2px 0; }
        QScrollBar:vertical { background:transparent; width:9px; }
        QScrollBar::handle:vertical { background:%5; border-radius:4px; min-height:36px; }
        QScrollBar::handle:vertical:hover { background:%4; }
        QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height:0; }
        QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { background:transparent; }
        QLabel#warning { border:2px solid #c58527; padding:8px; border-radius:8px; }
    )")
                             .arg(dark ? "#101b27" : "#eff4f8", surface.name(), line.name(),
                                  accent.name(), dark ? "#526879" : "#b7c8d6",
                                  dark ? "#b2c8db" : "#455f74", dark ? "#173f44" : "#d4f2ec",
                                  dark ? "#a3f3df" : "#004f4c"));
}
} // namespace desktop
