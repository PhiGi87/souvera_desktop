/*
 * SPDX-FileCopyrightText: 2025 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TALKMESSAGEWIDGET_H
#define TALKMESSAGEWIDGET_H

#include <QWidget>
#include <QJsonObject>
#include <QLabel>

namespace OCC {

class LinkPreviewCard;

/**
 * @brief One WhatsApp-style chat bubble.
 *
 * Own messages render right-aligned with an accent background and on-accent
 * text; others left-aligned on a surface background. The bubble width is
 * capped at ~70% of the chat width. The timestamp (plus a check mark on own
 * messages) sits inside the bubble's bottom corner. Grouped messages
 * (consecutive same-sender) hide the avatar and name row for a compact
 * look. Reply quotes and link previews render inside the bubble above the
 * text.
 */
class TalkMessageWidget : public QWidget
{
    Q_OBJECT
public:
    explicit TalkMessageWidget(bool isOwn, QWidget *parent = nullptr);

    void setMessage(const QJsonObject &msg);

    /** Small muted quote above the bubble for messages that reply to a
     *  message which is present in the rendered batch. */
    void setReplyContext(const QString &author, const QString &snippet);

    /** Marks the message as part of a same-sender run: hides avatar and
     *  name and tightens the top spacing. */
    void setGrouped(bool grouped);

    [[nodiscard]] qint64 messageId() const { return _messageId; }

signals:
    /** The user picked "Antworten" in the context menu. */
    void replyRequested(qint64 messageId);
    /** The user picked "Löschen" — only emitted for own messages. */
    void deleteRequested(qint64 messageId);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;

private:
    void applyBubbleStyle();
    /** Re-applies the theme-derived styles of the reply quote and the
     *  attachment card name (both widgets are created on demand). */
    void applyThemeDependentStyles();
    void showContextMenu(const QPoint &globalPos);
    /** Adds a LinkPreviewCard below the text when the message contains a
     *  shareable http(s) URL (outside code fences). */
    void maybeAddLinkPreview(const QString &plainText);

    bool _isOwn = false;
    bool _grouped = false;
    qint64 _messageId = 0;
    QString _plainText; //!< substituted plain text for the "Kopieren" action

    QLabel *_avatarLabel = nullptr;
    QLabel *_nameLabel = nullptr;
    QWidget *_bubble = nullptr;
    QLabel *_textLabel = nullptr;
    QLabel *_metaLabel = nullptr; //!< timestamp + check inside the bubble corner
    QWidget *_attachmentCard = nullptr;
    LinkPreviewCard *_linkPreviewCard = nullptr;
    QLabel *_quoteLabel = nullptr;          //!< reply quote above the text
    QLabel *_attachmentNameLabel = nullptr; //!< file name inside the card

    void setMessageText(const QString &text, const QJsonObject &messageParameters);
    void renderAttachment(const QJsonObject &fileParam);
};

} // namespace OCC

#endif // TALKMESSAGEWIDGET_H
