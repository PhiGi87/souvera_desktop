/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "TalkMessageWidget.h"
#include "TalkMessageFormatter.h"
#include <QPushButton>
#include <QDesktopServices>
#include "theme/SouveraTheme.h"

#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QHBoxLayout>
#include <QMenu>
#include <QVBoxLayout>
#include <QDateTime>
#include <QPainter>
#include <QRegularExpression>
#include <QPixmap>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcTalkMsgWidget, "souvera.talk.messagewidget")

namespace OCC {

TalkMessageWidget::TalkMessageWidget(bool isOwn, QWidget *parent)
    : QWidget(parent)
    , _isOwn(isOwn)
{
    auto *outerLayout = new QHBoxLayout(this);
    outerLayout->setContentsMargins(4, 2, 4, 2);

    _bubble = new QWidget(this);
    _bubble->setMinimumWidth(200);
    _bubble->setMaximumWidth(400);

    auto *bubbleLayout = new QVBoxLayout(_bubble);
    bubbleLayout->setContentsMargins(10, 6, 10, 6);
    bubbleLayout->setSpacing(2);

    auto *headerLayout = new QHBoxLayout;
    headerLayout->setSpacing(6);

    _avatarLabel = new QLabel(_bubble);
    _avatarLabel->setFixedSize(24, 24);
    headerLayout->addWidget(_avatarLabel);

    _nameLabel = new QLabel(_bubble);
    // Actor display names are remote data — plain text only.
    _nameLabel->setTextFormat(Qt::PlainText);
    headerLayout->addWidget(_nameLabel);

    headerLayout->addStretch();

    _timestampLabel = new QLabel(_bubble);
    headerLayout->addWidget(_timestampLabel);

    bubbleLayout->addLayout(headerLayout);

    _textLabel = new QLabel(_bubble);
    _textLabel->setWordWrap(true);
    _textLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    bubbleLayout->addWidget(_textLabel);

    if (_isOwn) {
        outerLayout->addStretch();
    }
    outerLayout->addWidget(_bubble);
    if (!_isOwn) {
        outerLayout->addStretch();
    }

    applyBubbleStyle();

    // Right-click anywhere on the bubble (including child labels) opens the
    // message context menu — the filter intercepts the labels' own menus.
    for (auto *child : std::initializer_list<QObject *>{_bubble, _avatarLabel, _nameLabel, _timestampLabel, _textLabel}) {
        child->installEventFilter(this);
    }

    connect(SouveraTheme::instance(), &SouveraTheme::themeChanged, this, [this]() {
        applyBubbleStyle();
        // The quote and the attachment card are created on demand; their
        // theme-derived styles re-apply here so a theme switch keeps the
        // whole bubble consistent.
        applyThemeDependentStyles();
    });
}

bool TalkMessageWidget::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::ContextMenu) {
        auto *contextEvent = static_cast<QContextMenuEvent *>(event);
        showContextMenu(contextEvent->globalPos());
        return true;
    }
    return QWidget::eventFilter(watched, event);
}

void TalkMessageWidget::contextMenuEvent(QContextMenuEvent *event)
{
    showContextMenu(event->globalPos());
}

void TalkMessageWidget::showContextMenu(const QPoint &globalPos)
{
    QMenu menu(this);
    const auto *replyAction = menu.addAction(QStringLiteral("Antworten"));
    auto *copyAction = menu.addAction(QStringLiteral("Kopieren"));
    copyAction->setEnabled(!_plainText.trimmed().isEmpty());
    QAction *deleteAction = nullptr;
    if (_isOwn) {
        deleteAction = menu.addAction(QStringLiteral("L\u00F6schen"));
    }

    const auto *chosen = menu.exec(globalPos);
    if (chosen == replyAction) {
        emit replyRequested(_messageId);
    } else if (chosen == copyAction) {
        QApplication::clipboard()->setText(_plainText);
    } else if (deleteAction && chosen == deleteAction) {
        emit deleteRequested(_messageId);
    }
}

void TalkMessageWidget::setMessage(const QJsonObject &msg)
{
    _messageId = static_cast<qint64>(msg.value(QStringLiteral("id")).toDouble());

    const auto actorDisplayName = msg.value(QStringLiteral("actorDisplayName")).toString();
    const auto messageText = msg.value(QStringLiteral("message")).toString();
    const auto timestamp = static_cast<qint64>(msg.value(QStringLiteral("timestamp")).toDouble());

    _nameLabel->setText(actorDisplayName.isEmpty() ? QStringLiteral("\U0001F464") : actorDisplayName);

    const auto dt = QDateTime::fromSecsSinceEpoch(timestamp);
    _timestampLabel->setText(dt.toString(QStringLiteral("HH:mm")));

    const auto messageParameters = msg.value(QStringLiteral("messageParameters")).toObject();

    // Plain substituted text for the clipboard copy (and for system
    // messages, which keep their plain substitution path below).
    auto plainText = messageText;
    const auto keys = messageParameters.keys();
    for (const auto &key : keys) {
        const auto param = messageParameters.value(key);
        auto replacement = param.isObject()
            ? param.toObject().value(QStringLiteral("name")).toString()
            : param.toVariant().toString();
        if (!replacement.isEmpty()) {
            plainText.replace(QLatin1Char('{') + key + QLatin1Char('}'), replacement);
        }
    }
    _plainText = plainText.trimmed();

    const auto fileParam = messageParameters.value(QStringLiteral("file")).toObject();

    // When an attachment card renders below, the {file} chip would show the
    // same file twice — strip the placeholder from the rendered text.
    auto effectiveText = messageText;
    if (!fileParam.isEmpty()) {
        effectiveText.remove(QStringLiteral("{file}"));
    }

    if (msg.value(QStringLiteral("messageType")).toString() == QLatin1String("system")) {
        // System messages keep their plain substitution path (no mention
        // chips); the formatter only escapes, marks up and linkifies.
        setMessageText(plainText, QJsonObject());
    } else {
        setMessageText(effectiveText, messageParameters);
    }

    if (!fileParam.isEmpty()) {
        if (messageText.trimmed() == QLatin1String("{file}")) {
            // The attachment card below carries the file already — an
            // otherwise empty message renders as the card only.
            _textLabel->setVisible(false);
            _plainText = fileParam.value(QStringLiteral("name")).toString();
        }
        renderAttachment(fileParam);
    } else if (_attachmentCard) {
        _attachmentCard->deleteLater();
        _attachmentCard = nullptr;
    }

    QPixmap avatar(24, 24);
    avatar.fill(Qt::transparent);
    {
        QPainter p(&avatar);
        p.setRenderHint(QPainter::Antialiasing);
        const auto initial = actorDisplayName.isEmpty() ? QStringLiteral("?") : actorDisplayName.at(0).toUpper();
        const auto hue = qHash(actorDisplayName) % 360;
        p.setBrush(QColor::fromHsl(hue, 130, 130));
        p.setPen(Qt::NoPen);
        p.drawEllipse(0, 0, 24, 24);
        p.setPen(Qt::white);
        auto font = p.font();
        font.setPixelSize(12);
        font.setBold(true);
        p.setFont(font);
        p.drawText(QRect(0, 0, 24, 24), Qt::AlignCenter, initial);
    }
    _avatarLabel->setPixmap(avatar);
}

void TalkMessageWidget::setReplyContext(const QString &author, const QString &snippet)
{
    auto *bubbleLayout = qobject_cast<QVBoxLayout *>(_bubble->layout());
    if (!bubbleLayout || !_textLabel) return;

    delete _quoteLabel;
    _quoteLabel = new QLabel(_bubble);
    _quoteLabel->setWordWrap(true);
    _quoteLabel->setTextFormat(Qt::RichText);
    _quoteLabel->setText(QStringLiteral("<b>%1</b><br/>%2")
        .arg(author.isEmpty() ? QStringLiteral("?") : author.toHtmlEscaped(),
             snippet.toHtmlEscaped()));
    applyThemeDependentStyles();

    // Above the message text, below the header line.
    bubbleLayout->insertWidget(bubbleLayout->indexOf(_textLabel), _quoteLabel);
}

void TalkMessageWidget::setMessageText(const QString &text, const QJsonObject &messageParameters)
{
    _textLabel->setVisible(true);
    // TalkMessageFormatter escapes all message content BEFORE any markup is
    // introduced, then applies mention chips, markdown and linkification.
    // Results are cached per message id (cleared by TalkPanel on room and
    // theme changes) so chat rebuilds skip the pipeline for old bubbles.
    _textLabel->setTextFormat(Qt::RichText);
    _textLabel->setText(TalkMessageFormatter::formatCached(_messageId, text, messageParameters, _isOwn));
    _textLabel->setOpenExternalLinks(true);
    _textLabel->setTextInteractionFlags(Qt::TextBrowserInteraction
                                        | Qt::TextSelectableByKeyboard);
}

void TalkMessageWidget::renderAttachment(const QJsonObject &fileParam)
{
    if (_attachmentCard) {
        _attachmentCard->deleteLater();
        _attachmentCard = nullptr;
    }
    // Keep the accompanying message text visible above the file card;
    // only a genuinely empty text is hidden.
    if (_textLabel->text().trimmed().isEmpty()) {
        _textLabel->setVisible(false);
    }

    auto *bubbleLayout = qobject_cast<QVBoxLayout *>(_bubble->layout());
    if (!bubbleLayout) return;

    const auto name = fileParam.value(QStringLiteral("name")).toString(
        QStringLiteral("Anhang"));
    const auto link = fileParam.value(QStringLiteral("link")).toString();
    const auto sizeBytes = static_cast<qint64>(fileParam.value(QStringLiteral("size")).toDouble());

    auto sizeText = QString();
    if (sizeBytes > 0) {
        if (sizeBytes >= 1024 * 1024) {
            sizeText = QStringLiteral(" \u00B7 %1 MB").arg(sizeBytes / (1024.0 * 1024.0), 0, 'f', 1);
        } else if (sizeBytes >= 1024) {
            sizeText = QStringLiteral(" \u00B7 %1 KB").arg(sizeBytes / 1024.0, 0, 'f', 0);
        } else {
            sizeText = QStringLiteral(" \u00B7 %1 B").arg(sizeBytes);
        }
    }

    _attachmentCard = new QWidget(_bubble);
    auto *cardLayout = new QHBoxLayout(_attachmentCard);
    cardLayout->setContentsMargins(8, 8, 8, 8);
    cardLayout->setSpacing(10);

    auto *iconLabel = new QLabel(QStringLiteral("\U0001F4CE"), _attachmentCard);
    iconLabel->setStyleSheet(QStringLiteral("font-size: 22px;"));
    cardLayout->addWidget(iconLabel);

    auto *nameLabel = new QLabel(name + sizeText, _attachmentCard);
    nameLabel->setWordWrap(true);
    // File names are remote data — plain text only.
    nameLabel->setTextFormat(Qt::PlainText);
    _attachmentNameLabel = nameLabel;
    applyThemeDependentStyles();
    cardLayout->addWidget(nameLabel, 1);

    auto *openBtn = new QPushButton(QStringLiteral("\u00D6ffnen"), _attachmentCard);
    openBtn->setObjectName(QStringLiteral("PanelSecondaryBtn"));
    openBtn->setEnabled(!link.isEmpty());
    if (!link.isEmpty()) {
        connect(openBtn, &QPushButton::clicked, this, [link]() {
            QDesktopServices::openUrl(QUrl(link));
        });
    }
    cardLayout->addWidget(openBtn);

    _attachmentCard->setStyleSheet(QStringLiteral(
        "background-color: rgba(128,128,128,40); border-radius: 10px;"));
    bubbleLayout->addWidget(_attachmentCard);
}

void TalkMessageWidget::applyThemeDependentStyles()
{
    const auto *theme = SouveraTheme::instance();
    if (_quoteLabel) {
        _quoteLabel->setStyleSheet(QStringLiteral(
            "color: %1; font-size: 11px; border-left: 2px solid %2; "
            "padding-left: 6px;")
            .arg(theme->color(SouveraTheme::Color::TextMuted).name(),
                 theme->color(SouveraTheme::Color::Accent).name()));
    }
    if (_attachmentNameLabel) {
        _attachmentNameLabel->setStyleSheet(QStringLiteral(
            "font-size: 13px; color: %1;")
            .arg(theme->color(SouveraTheme::Color::TextPrimary).name()));
    }
}

void TalkMessageWidget::applyBubbleStyle()
{
    const auto *theme = SouveraTheme::instance();
    if (_isOwn) {
        _bubble->setStyleSheet(QStringLiteral(
            "background-color: %1; border-radius: 14px;")
            .arg(theme->color(SouveraTheme::Color::Accent).name()));
        _nameLabel->setStyleSheet(QStringLiteral(
            "font-weight: bold; font-size: 12px; color: %1;")
            .arg(theme->color(SouveraTheme::Color::OnAccent).name()));
        _textLabel->setStyleSheet(QStringLiteral(
            "font-size: 13px; color: %1;")
            .arg(theme->color(SouveraTheme::Color::OnAccent).name()));
        _timestampLabel->setStyleSheet(QStringLiteral(
            "font-size: 11px; color: %1;")
            .arg(theme->color(SouveraTheme::Color::OnAccent).name()));
    } else {
        _bubble->setStyleSheet(QStringLiteral(
            "background-color: %1; border-radius: 14px;")
            .arg(theme->color(SouveraTheme::Color::Surface).name()));
        _nameLabel->setStyleSheet(QStringLiteral(
            "font-weight: bold; font-size: 12px; color: %1;")
            .arg(theme->color(SouveraTheme::Color::TextPrimary).name()));
        _textLabel->setStyleSheet(QStringLiteral(
            "font-size: 13px; color: %1;")
            .arg(theme->color(SouveraTheme::Color::TextPrimary).name()));
        _timestampLabel->setStyleSheet(QStringLiteral(
            "font-size: 11px; color: %1;")
            .arg(theme->color(SouveraTheme::Color::TextMuted).name()));
    }
}

} // namespace OCC
