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

class TalkMessageWidget : public QWidget
{
    Q_OBJECT
public:
    explicit TalkMessageWidget(bool isOwn, QWidget *parent = nullptr);

    void setMessage(const QJsonObject &msg);

    /** Small muted quote above the bubble for messages that reply to a
     *  message which is present in the rendered batch. */
    void setReplyContext(const QString &author, const QString &snippet);

    [[nodiscard]] qint64 messageId() const { return _messageId; }

signals:
    /** The user picked "Antworten" in the context menu. */
    void replyRequested(qint64 messageId);
    /** The user picked "Löschen" — only emitted for own messages. */
    void deleteRequested(qint64 messageId);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;

private:
    void applyBubbleStyle();
    /** Re-applies the theme-derived styles of the reply quote and the
     *  attachment card name (both widgets are created on demand). */
    void applyThemeDependentStyles();
    void showContextMenu(const QPoint &globalPos);

    bool _isOwn = false;
    qint64 _messageId = 0;
    QString _plainText; //!< substituted plain text for the "Kopieren" action

    QLabel *_avatarLabel = nullptr;
    QLabel *_nameLabel = nullptr;
    QLabel *_timestampLabel = nullptr;
    QLabel *_textLabel = nullptr;
    QWidget *_bubble = nullptr;
    QWidget *_attachmentCard = nullptr;
    QLabel *_quoteLabel = nullptr;          //!< reply quote above the text
    QLabel *_attachmentNameLabel = nullptr; //!< file name inside the card

    void setMessageText(const QString &text, const QJsonObject &messageParameters);
    void renderAttachment(const QJsonObject &fileParam);
};

} // namespace OCC

#endif // TALKMESSAGEWIDGET_H
