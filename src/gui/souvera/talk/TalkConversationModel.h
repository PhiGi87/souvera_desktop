/*
 * SPDX-FileCopyrightText: 2025 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TALKCONVERSATIONMODEL_H
#define TALKCONVERSATIONMODEL_H

#include <QAbstractListModel>
#include <QJsonArray>
#include <QJsonObject>

namespace OCC {

class TalkConversationModel : public QAbstractListModel
{
    Q_OBJECT
public:
    enum Roles {
        DisplayNameRole = Qt::DisplayRole,
        LastMessageRole = Qt::UserRole + 1,
        LastTimestampRole,
        UnreadCountRole,
        IsUnreadRole,
        TokenRole,
        IsFavoriteRole,
        HasUnreadMentionRole,
        IsGroupRole,
        AvatarInitialRole,
        HasCallRole,
        CallActiveRole, //!< alias of HasCallRole
    };

    explicit TalkConversationModel(QObject *parent = nullptr);

    [[nodiscard]] int rowCount(const QModelIndex &parent = {}) const override;
    [[nodiscard]] QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    [[nodiscard]] QHash<int, QByteArray> roleNames() const override;

    void setConversations(const QJsonArray &conversations);
    void clear();

    /** True when joining this room's call requires recording consent. */
    [[nodiscard]] bool recordingConsentRequired(const QString &token) const;

    /** True while a call is running in the given room (server "hasCall").
     *  Unknown/empty tokens report false. */
    [[nodiscard]] bool hasCall(const QString &token) const;

    /** Message id of the room's lastReadMessage cursor (0 when unknown).
     *  The chat view draws the "Neue Nachrichten" divider just above the
     *  first message newer than this id. */
    [[nodiscard]] qint64 lastReadMessage(const QString &token) const;

private:
    QJsonArray _conversations;
};

} // namespace OCC

#endif // TALKCONVERSATIONMODEL_H
