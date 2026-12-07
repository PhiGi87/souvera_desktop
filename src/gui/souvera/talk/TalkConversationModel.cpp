/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "TalkConversationModel.h"

#include <algorithm>
#include <vector>

#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcTalkConvModel, "souvera.talk.conversationmodel")

namespace OCC {

TalkConversationModel::TalkConversationModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

int TalkConversationModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) return 0;
    return _conversations.size();
}

QVariant TalkConversationModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() >= _conversations.size()) return {};

    const auto conv = _conversations.at(index.row()).toObject();

    switch (role) {
    case DisplayNameRole: {
        auto name = conv.value(QStringLiteral("displayName")).toString();
        if (name.isEmpty()) {
            name = conv.value(QStringLiteral("token")).toString();
        }
        return name;
    }
    case LastMessageRole: {
        const auto lastMsg = conv.value(QStringLiteral("lastMessage")).toObject();
        if (lastMsg.isEmpty()) return QStringLiteral("Noch keine Nachrichten");
        const auto author = lastMsg.value(QStringLiteral("actorDisplayName")).toString();
        const auto text = lastMsg.value(QStringLiteral("message")).toString();
        return author.isEmpty() ? text : QStringLiteral("%1: %2").arg(author, text);
    }
    case LastTimestampRole: {
        const auto lastMsg = conv.value(QStringLiteral("lastMessage")).toObject();
        return static_cast<qint64>(lastMsg.value(QStringLiteral("timestamp")).toDouble());
    }
    case UnreadCountRole:
        return conv.value(QStringLiteral("unreadMessages")).toInt(0);
    case IsUnreadRole:
        return conv.value(QStringLiteral("unreadMessages")).toInt(0) > 0;
    case TokenRole:
        return conv.value(QStringLiteral("token")).toString();
    case IsFavoriteRole:
        return conv.value(QStringLiteral("isFavorite")).toBool(false);
    case HasUnreadMentionRole:
        return conv.value(QStringLiteral("hasUnreadMention")).toBool(false);
    case IsGroupRole: {
        // type: 1=one-to-one, 2=group, 3=public, 4=changelog
        return conv.value(QStringLiteral("type")).toInt(1) != 1;
    }
    case AvatarInitialRole: {
        auto name = conv.value(QStringLiteral("displayName")).toString();
        if (name.isEmpty()) name = QStringLiteral("#");
        return name.left(1).toUpper();
    }
    case HasCallRole:
    case CallActiveRole:
        return conv.value(QStringLiteral("hasCall")).toBool(false);
    default:
        return {};
    }
}

QHash<int, QByteArray> TalkConversationModel::roleNames() const
{
    return {
        { DisplayNameRole, "displayName" },
        { LastMessageRole, "lastMessage" },
        { LastTimestampRole, "lastTimestamp" },
        { UnreadCountRole, "unreadCount" },
        { IsUnreadRole, "isUnread" },
        { TokenRole, "token" },
        { IsFavoriteRole, "isFavorite" },
        { HasUnreadMentionRole, "hasUnreadMention" },
        { IsGroupRole, "isGroup" },
        { AvatarInitialRole, "avatarInitial" },
        { HasCallRole, "hasCall" },
        { CallActiveRole, "callActive" },
    };
}

void TalkConversationModel::clear()
{
    beginResetModel();
    _conversations = QJsonArray();
    endResetModel();
}

void TalkConversationModel::setConversations(const QJsonArray &conversations)
{
    // Newest conversation always on top (like WhatsApp/Telegram).
    // QJsonArray cannot be std::sort-ed directly (QJsonValueRef is a proxy
    // type without std::swap), so sort through a plain vector of objects.
    std::vector<QJsonObject> list;
    list.reserve(conversations.size());
    for (const auto &v : conversations) {
        list.push_back(v.toObject());
    }
    std::sort(list.begin(), list.end(), [](const QJsonObject &a, const QJsonObject &b) {
        const auto ta = a.value(QStringLiteral("lastMessage")).toObject()
                            .value(QStringLiteral("timestamp")).toDouble();
        const auto tb = b.value(QStringLiteral("lastMessage")).toObject()
                            .value(QStringLiteral("timestamp")).toDouble();
        return ta > tb;
    });
    QJsonArray sorted;
    for (const auto &obj : list) {
        sorted.append(obj);
    }
    beginResetModel();
    _conversations = sorted;
    endResetModel();
    qCInfo(lcTalkConvModel) << "Model updated with" << _conversations.size() << "conversations";
}

bool TalkConversationModel::recordingConsentRequired(const QString &token) const
{
    for (const auto &v : _conversations) {
        const auto obj = v.toObject();
        if (obj.value(QStringLiteral("token")).toString() == token) {
            // RecordingService::CONSENT_REQUIRED_NO is 0; anything else
            // (required/optional per room) needs explicit user consent.
            return obj.value(QStringLiteral("recordingConsent")).toInt() != 0;
        }
    }
    return false;
}

bool TalkConversationModel::hasCall(const QString &token) const
{
    for (const auto &v : _conversations) {
        const auto obj = v.toObject();
        if (obj.value(QStringLiteral("token")).toString() == token) {
            return obj.value(QStringLiteral("hasCall")).toBool(false);
        }
    }
    return false;
}

qint64 TalkConversationModel::lastReadMessage(const QString &token) const
{
    for (int row = 0; row < _conversations.size(); ++row) {
        const auto obj = _conversations.at(row).toObject();
        if (obj.value(QStringLiteral("token")).toString() == token) {
            return static_cast<qint64>(obj.value(QStringLiteral("lastReadMessage")).toDouble());
        }
    }
    return 0;
}

void TalkConversationModel::setUnreadCount(const QString &token, int count)
{
    for (int row = 0; row < _conversations.size(); ++row) {
        auto obj = _conversations.at(row).toObject();
        if (obj.value(QStringLiteral("token")).toString() != token) continue;
        const auto current = obj.value(QStringLiteral("unreadMessages")).toInt(0);
        if (current == count) return;
        obj.insert(QStringLiteral("unreadMessages"), count);
        // In-place element replacement via QJsonValueRef — no model reset,
        // so the list selection and scroll position survive.
        _conversations[row] = obj;
        emit dataChanged(index(row), index(row));
        qCDebug(lcTalkConvModel) << "Optimistic unread update:" << token << count;
        return;
    }
}

int TalkConversationModel::totalUnread() const
{
    int total = 0;
    for (const auto &v : _conversations) {
        total += v.toObject().value(QStringLiteral("unreadMessages")).toInt(0);
    }
    return total;
}

} // namespace OCC
