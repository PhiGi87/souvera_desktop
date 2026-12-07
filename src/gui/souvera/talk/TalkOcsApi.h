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
     * and answers the moment a message arrives. On success the
     * messagesReceived signal is emitted with isLongPollDelta=true. HTTP 304
     * ("no new messages" after the hold window) and transfer timeouts are
     * silent no-ops reported via longPollCompleted; other failures are
     * reported via longPollFailed. Both echo @p generation back so the
     * caller can ignore completions of requests it has since superseded
     * (an account switch invalidates the whole chain).
     */
    void longPollMessages(const QString &token, qint64 lastKnownId, qint64 generation);
    /**
     * @brief Sends a chat message (POST chat/{token}, form body).
     * @param replyTo Message id this message replies to; 0 sends a normal
     *                message (no replyTo form field is added).
     */
    void sendMessage(const QString &token, const QString &text, qint64 replyTo = 0);
    /** Deletes a chat message (DELETE chat/{token}/{messageId}). The server
     *  rejects messages the own actor is not allowed to delete. */
    void deleteMessage(const QString &token, qint64 messageId);
    /**
     * @brief Marks the room read up to lastReadMessageId.
     *
     * POST chat/{token}/read with a JSON body ("lastReadMessage") — the
     * same JSON shape the web client posts to this endpoint. On success
     * readMarkerUpdated is emitted so the caller can refresh the
     * conversation list (unread badge, unread divider); on a server
     * rejection markReadFailed lets the caller drop its throttle entry so
     * the next cycle retries.
     */
    void markRead(const QString &token, qint64 lastReadMessageId);

    /**
     * @brief Uploads @p localPath into the user's Talk attachment folder
     *        ("Talk-Anhänge") and shares it into @p token's chat.
     *
     * Flow (verified against Nextcloud Talk 24):
     *  1. MKCOL the "Talk-Anhänge" folder (405 = already exists is fine).
     *  2. DAV PUT the file into that folder.
     *  3. POST files_sharing shares with shareType=10 (room share) and
     *     shareWith=<token> — the server itself posts the chat message
     *     carrying the {file} parameter (attachment card).
     * fileSharedToRoom / fileShareFailed report the outcome per token.
     */
    void uploadAndShareFile(const QString &token, const QString &localPath);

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
    /**
     * @brief Chat messages for @p token arrived.
     * @param isLongPollDelta true when the batch carries only the messages
     *             after the caller's cursor (long-poll); false when it is
     *             the full recent-history page of a plain refetch.
     */
    void messagesReceived(const QJsonArray &messages, const QString &token, bool isLongPollDelta);
    /** A long-poll request finished without a hard error (messages, 304 or
     *  timeout) — the caller's chain may re-arm immediately. @p generation
     *  echoes the value the request was armed with; completions of an
     *  older generation are stale and must be ignored. */
    void longPollCompleted(const QString &token, qint64 generation);
    /** A long-poll request failed hard (auth, server error) — the caller's
     *  chain should back off before re-arming. @p generation as with
     *  longPollCompleted. */
    void longPollFailed(const QString &token, qint64 generation);
    void messageSent(const QString &token);
    void selfUserReceived(const QString &userId);
    void apiError(const QString &message);
    /** The server accepted a markRead() for @p token — the caller can
     *  refetch the conversations so the unread badge and divider follow. */
    void readMarkerUpdated(const QString &token);
    /** The server rejected a markRead() for @p token — the caller must drop
     *  its per-room throttle entry so the next cycle retries the cursor. */
    void markReadFailed(const QString &token);
    /** uploadAndShareFile() finished for @p token — the caller refetches the
     *  chat so the new attachment card appears immediately. */
    void fileSharedToRoom(const QString &token);
    /** uploadAndShareFile() failed for @p token; @p message is user-readable. */
    void fileShareFailed(const QString &token, const QString &message);
    /** The server rejected deleting @p messageId in @p token — the caller
     *  must drop its optimistic removal so the message renders again. */
    void messageDeleteFailed(const QString &token, qint64 messageId);

    void callJoined(const QString &token, const QString &sessionId);
    void callStarted(const QString &token);
    void callLeft(const QString &token);
    void participantsReceived(const QString &token, const QVector<TalkParticipant> &participants);

private:
    void conversationsRequest(const QString &apiBase, bool isV1Retry);
    void messagesRequest(const QString &apiBase, const QString &token, qint64 lastKnownId);
    void sendRequest(const QString &token, const QString &text, qint64 replyTo);
    void participantsRequest(const QString &apiBase, const QString &token);
    /** Step 1 of the upload chain: create the attachment folder (no-op 405). */
    void uploadStepMkcol(const QString &token, const QString &folderName,
                         const QString &fileName, const QByteArray &data);
    /** Step 2: DAV PUT the bytes into the folder. */
    void uploadStepPut(const QString &token, const QString &folderName,
                       const QString &fileName, const QByteArray &data);
    /** Step 3: room share (shareType=10) — server posts the chat message. */
    void uploadStepShare(const QString &token, const QString &folderName,
                         const QString &fileName);

    AccountState *_accountState = nullptr;
};

} // namespace OCC

#endif // TALKOCSAPI_H
