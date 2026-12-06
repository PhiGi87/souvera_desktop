/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "EmojiPicker.h"
#include "theme/SouveraTheme.h"

#include <QGridLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>

namespace OCC {

namespace {
// Common emoji set (~214) in five categories; a general-purpose selection
// like the web client's quick picker. Only BMP + plane-1 codepoints.
const QStringList kSmileys = {
    QStringLiteral("\U0001F600"), QStringLiteral("\U0001F601"), QStringLiteral("\U0001F602"), QStringLiteral("\U0001F923"),
    QStringLiteral("\U0001F603"), QStringLiteral("\U0001F604"), QStringLiteral("\U0001F605"), QStringLiteral("\U0001F606"),
    QStringLiteral("\U0001F609"), QStringLiteral("\U0001F60A"), QStringLiteral("\U0001F60B"), QStringLiteral("\U0001F60E"),
    QStringLiteral("\U0001F929"), QStringLiteral("\U0001F60D"), QStringLiteral("\U0001F970"), QStringLiteral("\U0001F618"),
    QStringLiteral("\U0001F617"), QStringLiteral("\U0001F619"), QStringLiteral("\U0001F61A"), QStringLiteral("\U0001F634"),
    QStringLiteral("\U0001F924"), QStringLiteral("\U0001F62A"), QStringLiteral("\U0001F635"), QStringLiteral("\U0001F92F"),
    QStringLiteral("\U0001F973"), QStringLiteral("\U0001F978"), QStringLiteral("\U0001F633"), QStringLiteral("\U0001F975"),
    QStringLiteral("\U0001F976"), QStringLiteral("\U0001F631"), QStringLiteral("\U0001F628"), QStringLiteral("\U0001F630"),
    QStringLiteral("\U0001F625"), QStringLiteral("\U0001F622"), QStringLiteral("\U0001F62D"), QStringLiteral("\U0001F624"),
    QStringLiteral("\U0001F620"), QStringLiteral("\U0001F92C"), QStringLiteral("\U0001F621"), QStringLiteral("\U0001F608"),
    QStringLiteral("\U0001F480"), QStringLiteral("\U0001F4A9"), QStringLiteral("\U0001F921"), QStringLiteral("\U0001F47B"),
    QStringLiteral("\U0001F916"), QStringLiteral("\U0001F974"), QStringLiteral("\U0001F637"), QStringLiteral("\U0001F912"),
    QStringLiteral("\U0001F915"), QStringLiteral("\U0001F927"),
};
const QStringList kGestures = {
    QStringLiteral("\U0001F44D"), QStringLiteral("\U0001F44E"), QStringLiteral("\U0001F44C"), QStringLiteral("\u270C\uFE0F"),
    QStringLiteral("\U0001F91E"), QStringLiteral("\U0001F91F"), QStringLiteral("\U0001F918"), QStringLiteral("\U0001F919"),
    QStringLiteral("\U0001F448"), QStringLiteral("\U0001F449"), QStringLiteral("\U0001F446"), QStringLiteral("\U0001F447"),
    QStringLiteral("\u270B"), QStringLiteral("\U0001F91A"), QStringLiteral("\U0001F590\uFE0F"), QStringLiteral("\U0001F44B"),
    QStringLiteral("\U0001F91D"), QStringLiteral("\U0001F64F"), QStringLiteral("\U0001F4AA"), QStringLiteral("\U0001F44F"),
    QStringLiteral("\U0001F64C"), QStringLiteral("\U0001F450"), QStringLiteral("\U0001F932"), QStringLiteral("\U0001F91B"),
    QStringLiteral("\U0001F91C"), QStringLiteral("\u270D\uFE0F"), QStringLiteral("\U0001F485"), QStringLiteral("\U0001F933"),
};
const QStringList kHearts = {
    QStringLiteral("\u2764\uFE0F"), QStringLiteral("\U0001F9E1"), QStringLiteral("\U0001F49B"), QStringLiteral("\U0001F49A"),
    QStringLiteral("\U0001F499"), QStringLiteral("\U0001F49C"), QStringLiteral("\U0001F5A4"), QStringLiteral("\U0001F90D"),
    QStringLiteral("\U0001F90E"), QStringLiteral("\U0001F494"), QStringLiteral("\U0001F495"), QStringLiteral("\U0001F496"),
    QStringLiteral("\U0001F493"), QStringLiteral("\U0001F497"), QStringLiteral("\U0001F498"), QStringLiteral("\U0001F49D"),
    QStringLiteral("\U0001F49F"),
};
const QStringList kObjects = {
    QStringLiteral("\u2705"), QStringLiteral("\u274C"), QStringLiteral("\u2753"), QStringLiteral("\u2757"),
    QStringLiteral("\u26A0\uFE0F"), QStringLiteral("\U0001F6AB"), QStringLiteral("\U0001F525"), QStringLiteral("\U0001F4A7"),
    QStringLiteral("\u2B50"), QStringLiteral("\U0001F31F"), QStringLiteral("\U0001F4AB"), QStringLiteral("\U0001F389"),
    QStringLiteral("\U0001F38A"), QStringLiteral("\U0001F388"), QStringLiteral("\U0001F381"), QStringLiteral("\U0001F382"),
    QStringLiteral("\U0001F370"), QStringLiteral("\u2615"), QStringLiteral("\U0001F355"), QStringLiteral("\U0001F354"),
    QStringLiteral("\U0001F32E"), QStringLiteral("\U0001F34E"), QStringLiteral("\U0001F34C"), QStringLiteral("\U0001F37A"),
    QStringLiteral("\U0001F942"), QStringLiteral("\u26BD"), QStringLiteral("\U0001F3C0"), QStringLiteral("\U0001F3AE"),
    QStringLiteral("\U0001F3B2"), QStringLiteral("\U0001F3AF"), QStringLiteral("\U0001F3B5"), QStringLiteral("\U0001F3A7"),
    QStringLiteral("\U0001F4F1"), QStringLiteral("\U0001F4BB"), QStringLiteral("\u2328\uFE0F"), QStringLiteral("\U0001F5A5\uFE0F"),
    QStringLiteral("\U0001F5A8\uFE0F"), QStringLiteral("\U0001F4BE"), QStringLiteral("\U0001F4F7"), QStringLiteral("\U0001F3AC"),
    QStringLiteral("\U0001F4DE"), QStringLiteral("\u260E\uFE0F"), QStringLiteral("\U0001F4E7"), QStringLiteral("\U0001F4E8"),
    QStringLiteral("\u2709\uFE0F"), QStringLiteral("\U0001F4DD"), QStringLiteral("\U0001F4C5"), QStringLiteral("\U0001F4CC"),
    QStringLiteral("\U0001F4CE"), QStringLiteral("\U0001F4C2"), QStringLiteral("\U0001F5C2\uFE0F"), QStringLiteral("\U0001F512"),
    QStringLiteral("\U0001F511"), QStringLiteral("\U0001F550"), QStringLiteral("\U0001F30D"), QStringLiteral("\U0001F680"),
    QStringLiteral("\U0001F697"), QStringLiteral("\u2708\uFE0F"), QStringLiteral("\U0001F3E0"), QStringLiteral("\U0001F4A1"),
    QStringLiteral("\U0001F514"), QStringLiteral("\U0001F441\uFE0F"), QStringLiteral("\U0001F440"),
};
const QStringList kSymbols = {
    QStringLiteral("\u2714\uFE0F"), QStringLiteral("\u2716\uFE0F"), QStringLiteral("\u2795"), QStringLiteral("\u2796"),
    QStringLiteral("\u2797"), QStringLiteral("\u203C\uFE0F"), QStringLiteral("\u2049\uFE0F"), QStringLiteral("\u2122"),
    QStringLiteral("\u00A9"), QStringLiteral("\u00AE"),
    QStringLiteral("0\u20E3"), QStringLiteral("1\u20E3"), QStringLiteral("2\u20E3"), QStringLiteral("3\u20E3"),
    QStringLiteral("4\u20E3"), QStringLiteral("5\u20E3"), QStringLiteral("6\u20E3"), QStringLiteral("7\u20E3"),
    QStringLiteral("8\u20E3"), QStringLiteral("9\u20E3"),
    QStringLiteral("\U0001F534"), QStringLiteral("\U0001F7E0"), QStringLiteral("\U0001F7E1"), QStringLiteral("\U0001F7E2"),
    QStringLiteral("\U0001F535"), QStringLiteral("\U0001F7E3"), QStringLiteral("\u26AB"), QStringLiteral("\u26AA"),
    QStringLiteral("\U0001F7E5"), QStringLiteral("\U0001F7E7"), QStringLiteral("\U0001F7E8"), QStringLiteral("\U0001F7E9"),
    QStringLiteral("\U0001F7E6"), QStringLiteral("\U0001F7E4"), QStringLiteral("\u2B1B"), QStringLiteral("\u2B1C"),
    QStringLiteral("\U0001F53A"), QStringLiteral("\U0001F53B"), QStringLiteral("\U0001F4A0"), QStringLiteral("\u26A1"),
    QStringLiteral("\u2600\uFE0F"), QStringLiteral("\u2602\uFE0F"), QStringLiteral("\u2601\uFE0F"), QStringLiteral("\u2744\uFE0F"),
    QStringLiteral("\U0001F308"), QStringLiteral("\u267B\uFE0F"), QStringLiteral("\u2733\uFE0F"), QStringLiteral("\u2734\uFE0F"),
    QStringLiteral("\u27A1\uFE0F"), QStringLiteral("\u2B05\uFE0F"), QStringLiteral("\u2B06\uFE0F"), QStringLiteral("\u2B07\uFE0F"),
    QStringLiteral("\u3030\uFE0F"), QStringLiteral("\u27B0"), QStringLiteral("\u27BF"), QStringLiteral("\u2139\uFE0F"),
};
constexpr int kColumns = 8;
constexpr int kButtonSize = 34;
} // namespace

EmojiPicker::EmojiPicker(QWidget *parent)
    : QFrame(parent)
{
    setObjectName(QStringLiteral("EmojiPicker"));
    setFrameShape(QFrame::StyledPanel);
    setWindowFlags(Qt::Popup);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(8, 8, 8, 8);
    layout->setSpacing(0);

    // Scrollable so the full set stays reachable on short desktop windows.
    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setFixedSize(kColumns * (kButtonSize + 2) + 14, 340);

    auto *content = new QWidget(scroll);
    auto *contentLayout = new QVBoxLayout(content);
    contentLayout->setContentsMargins(0, 0, 0, 0);
    contentLayout->setSpacing(0);

    _grid = new QGridLayout;
    _grid->setSpacing(2);

    int row = 0;
    addCategory(QStringLiteral("Smileys"), kSmileys, row);
    addCategory(QStringLiteral("Gesten"), kGestures, row);
    addCategory(QStringLiteral("Herzen"), kHearts, row);
    addCategory(QStringLiteral("Objekte"), kObjects, row);
    addCategory(QStringLiteral("Zeichen"), kSymbols, row);

    contentLayout->addLayout(_grid);
    contentLayout->addStretch();
    scroll->setWidget(content);
    layout->addWidget(scroll);
}

void EmojiPicker::addCategory(const QString &title, const QStringList &emojis, int &row)
{
    auto *label = new QLabel(title, this);
    label->setStyleSheet(QStringLiteral("color: %1; font-size: 11px; padding-top: 4px;")
        .arg(SouveraTheme::instance()->color(SouveraTheme::Color::TextMuted).name()));
    _grid->addWidget(label, row++, 0, 1, kColumns);

    int col = 0;
    for (const auto &emoji : emojis) {
        auto *btn = new QPushButton(emoji, this);
        btn->setFixedSize(kButtonSize, kButtonSize);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setStyleSheet(QStringLiteral(
            "QPushButton { border: none; border-radius: 6px; font-size: 17px; background: transparent; }"
            "QPushButton:hover { background: rgba(128,128,128,40); }"));
        connect(btn, &QPushButton::clicked, this, [this, emoji]() {
            emit emojiClicked(emoji);
            close();
        });
        _grid->addWidget(btn, row, col);
        ++col;
        if (col >= kColumns) {
            col = 0;
            ++row;
        }
    }
    ++row;
}

void EmojiPicker::showEvent(QShowEvent *event)
{
    QFrame::showEvent(event);
    setFocus();
}

bool EmojiPicker::event(QEvent *event)
{
    if (event->type() == QEvent::KeyPress) {
        auto *keyEvent = static_cast<QKeyEvent *>(event);
        if (keyEvent->key() == Qt::Key_Escape) {
            close();
            return true;
        }
    }
    return QFrame::event(event);
}

} // namespace OCC
