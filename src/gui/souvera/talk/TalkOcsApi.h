/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TALKOCSAPI_H
#define TALKOCSAPI_H

#include <QObject>
#include <QJsonArray>
#include <QJsonObject>
#include <QVector>

namespace OCC {

class AccountState;

/** One member of a Talk room as returned by the participants endpoint. */
struct TalkParticipant
{
    QString actorId;
    QString displayName;
    int inCall = 0; //!< non-zero while the participant is inside a call
};

class TalkOcsApi : public QObject
{
    Q_OBJECT
public:
    explicit TalkOcsApi(QObject *parent = nullptr);

    void setAccountState(AccountState *state);

    void fetchConversations();
    void fetchSelfUser();
    void fetchMessages(const QString &token, qint64 lastKnownId = 0);
    /**
     * @brief Long-polls the chat endpoint for messages newer than lastKnownId.
     *
     * Uses lookIntoFuture=1 so the server holds the request open (up to ~30s)
     * and answers the moment a message arrives. On success the existing
     * messagesReceived signal is emitted. HTTP 304 ("no new messages" after
     * the hold window) and transfer timeouts are silent no-ops reported via
     * longPollCompleted; other failures are reported via longPollFailed.
     */
    void longPollMessages(const QString &token, qint64 lastKnownId);
    /**
     * @brief Sends a chat message (POST chat/{token}, form body).
     * @param replyTo Message id this message replies to; 0 sends a normal
     *                message (no replyTo form field is added).
     */
    void sendMessage(const QString &token, const QString &text, qint64 replyTo = 0);
    /** Deletes a chat message (DELETE chat/{token}/{messageId}). The server
     *  rejects messages the own actor is not allowed to delete. */
    void deleteMessage(const QString &token, qint64 messageId);

    // Native call layer (the mobile-app flow: join/leave over the REST API).
    void joinCall(const QString &token, int flags = 0);
    void leaveCall(const QString &token);
    /**
     * @brief Releases the participant session (DELETE participants/active).
     *        Only call after leaveCall confirmed via callLeft — releasing
     *        while still in-call makes the server log a second
     *        "left call" message.
     */
    void leaveRoomSession(const QString &token);
    void fetchParticipants(const QString &token);

    /**
     * @brief Starts (or joins) the running call — the counterpart of the
     *        web app's POST call/{token}. Must be called after the
     *        signaling room join; this is what sets the server-side
     *        in-call state.
     */
    void startCall(const QString &token, int flags = 1, bool recordingConsent = false);

signals:
    void conversationsReceived(const QJsonArray &conversations);
    void messagesReceived(const QJsonArray &messages, const QString &token);
    /** A long-poll request finished without a hard error (messages, 304 or
     *  timeout) — the caller's chain may re-arm immediately. */
    void longPollCompleted(const QString &token);
    /** A long-poll request failed hard (auth, server error) — the caller's
     *  chain should back off before re-arming. */
    void longPollFailed(const QString &token);
    void messageSent(const QString &token);
    void selfUserReceived(const QString &userId);
    void apiError(const QString &message);

    void callJoined(const QString &token, const QString &sessionId);
    void callStarted(const QString &token);
    void callLeft(const QString &token);
    void participantsReceived(const QString &token, const QVector<TalkParticipant> &participants);

private:
    void conversationsRequest(const QString &apiBase, bool isV1Retry);
    void messagesRequest(const QString &apiBase, const QString &token, qint64 lastKnownId);
    void sendRequest(const QString &token, const QString &text, qint64 replyTo);
    void participantsRequest(const QString &apiBase, const QString &token);

    AccountState *_accountState = nullptr;
};

} // namespace OCC

#endif // TALKOCSAPI_H
