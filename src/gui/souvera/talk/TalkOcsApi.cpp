/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "TalkOcsApi.h"
#include "net/OcsDavClient.h"

#include "accountstate.h"
#include "account.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLoggingCategory>
#include <QPointer>
#include <QUrlQuery>

Q_LOGGING_CATEGORY(lcTalkOcsApi, "souvera.talk.ocsapi")

namespace OCC {

namespace {

/**
 * Every ocsRequest callback captures a QPointer guard: requests cannot be
 * cancelled, so a callback can fire after this API object (and its parent
 * panel) was destroyed — e.g. an account switch or shutdown during a 45s
 * long-poll. A null guard means the receiver is gone; the callback bails
 * out instead of touching the dangling this.
 */

QString baseUrlOf(AccountState *state)
{
    if (!state || !state->account()) return QString();
    auto base = state->account()->url().toString();
    if (base.endsWith(QLatin1Char('/'))) base.chop(1);
    return base;
}

QByteArray chatBody(const QString &text, qint64 replyTo)
{
    QUrlQuery body;
    body.addQueryItem(QStringLiteral("message"), text);
    if (replyTo > 0) {
        // Reply form field — makes the server mark this message as a reply
        // to the given message id (web parity).
        body.addQueryItem(QStringLiteral("replyTo"), QString::number(replyTo));
    }
    return body.toString(QUrl::FullyEncoded).toUtf8();
}

} // namespace

TalkOcsApi::TalkOcsApi(QObject *parent)
    : QObject(parent)
{
}

void TalkOcsApi::setAccountState(AccountState *state)
{
    _accountState = state;
}

void TalkOcsApi::fetchConversations()
{
    const auto base = baseUrlOf(_accountState);
    if (base.isEmpty()) {
        emit apiError(QStringLiteral("Kein Konto verbunden."));
        return;
    }
    // Try the clean URL first (no /index.php). If it fails with 404 or
    // returns non-JSON (some reverse-proxy setups need /index.php),
    // conversationsRequest falls back internally.
    conversationsRequest(base + QStringLiteral("/ocs/v2.php/apps/spreed/api/v4"), false);
}

void TalkOcsApi::conversationsRequest(const QString &apiBase, bool isV1Retry)
{
    const auto url = apiBase + QStringLiteral("/room");
    qCInfo(lcTalkOcsApi) << "Fetching conversations from:" << url;
    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::ocsRequest(_accountState, "GET", url, {},
        [this, self](const QJsonValue &payload, int) {
            if (!self) return;
            // OCS data for Talk rooms is an ARRAY of conversation objects
            const auto data = payload.toArray();
            qCInfo(lcTalkOcsApi) << "Conversations received:" << data.size()
                                  << "payload type:" << (payload.isArray() ? "array" : payload.isObject() ? "object" : "other")
                                  << "payload preview:" << QJsonDocument(payload.toObject()).toJson(QJsonDocument::Compact).left(200);
            if (data.isEmpty()) {
                qCWarning(lcTalkOcsApi) << "Talk returned 0 conversations!"
                                         << "Raw payload:" << QJsonDocument(payload.toObject()).toJson(QJsonDocument::Compact);
            }
            emit conversationsReceived(data);
        },
        [this, self, apiBase, isV1Retry, url](int status, const QString &message) {
            if (!self) return;
            if (status == 404 && !isV1Retry) {
                // v4 not available (older Talk server) — fall back to v1
                qCInfo(lcTalkOcsApi) << "v4 returned 404, retrying with v1";
                conversationsRequest(baseUrlOf(_accountState) + QStringLiteral("/ocs/v2.php/apps/spreed/api/v1"), true);
                return;
            }
            qCWarning(lcTalkOcsApi) << "conversationsRequest FAILED:"
                                     << "status:" << status
                                     << "url_len:" << url.size()
                                     << "msg_len:" << message.size()
                                     << "msg_head:" << message.left(80);
            emit apiError(QStringLiteral("Link: %1").arg(message));
        });
}

void TalkOcsApi::fetchMessages(const QString &token, qint64 lastKnownId)
{
    const auto base = baseUrlOf(_accountState);
    if (base.isEmpty()) {
        emit apiError(QStringLiteral("Kein Konto verbunden."));
        return;
    }
    messagesRequest(base + QStringLiteral("/ocs/v2.php/apps/spreed/api/v1"), token, lastKnownId);
}

void TalkOcsApi::fetchSelfUser()
{
    // The Talk actorId is the plain Nextcloud user id (e.g. "users/jdoe" style
    // prefixes stripped server-side), which can differ from the DAV login
    // name. /cloud/user returns the authoritative id used in chat payloads.
    const auto base = baseUrlOf(_accountState);
    if (base.isEmpty()) return;

    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::ocsRequest(_accountState, "GET",
        base + QStringLiteral("/ocs/v2.php/cloud/user"), {},
        [this, self](const QJsonValue &payload, int) {
            if (!self) return;
            const auto id = payload.toObject().value(QStringLiteral("id")).toString();
            if (!id.isEmpty()) {
                emit selfUserReceived(id);
            }
        },
        [this, self](int status, const QString &message) {
            if (!self) return;
            qCWarning(lcTalkOcsApi) << "fetchSelfUser failed:" << status << message;
        });
}

void TalkOcsApi::messagesRequest(const QString &apiBase, const QString &token, qint64 lastKnownId)
{
    QUrl url(apiBase + QStringLiteral("/chat/%1").arg(token));
    QUrlQuery query;
    // lookIntoFuture is a REQUIRED parameter of the Talk chat endpoint —
    // omitting it makes some Talk server versions answer with HTTP 500.
    // setReadMarker=0 keeps the read cursor exclusively under the client's
    // control (chat/{token}/read from markRead) — the server would otherwise
    // advance it on every future poll, marking messages read the user has
    // never seen (e.g. while the panel is hidden).
    if (lastKnownId > 0) {
        query.addQueryItem(QStringLiteral("lookIntoFuture"), QStringLiteral("1"));
        query.addQueryItem(QStringLiteral("lastKnownMessageId"), QString::number(lastKnownId));
        query.addQueryItem(QStringLiteral("limit"), QStringLiteral("100"));
    } else {
        query.addQueryItem(QStringLiteral("lookIntoFuture"), QStringLiteral("0"));
        query.addQueryItem(QStringLiteral("limit"), QStringLiteral("50"));
    }
    query.addQueryItem(QStringLiteral("setReadMarker"), QStringLiteral("0"));
    url.setQuery(query);

    // A plain refetch returns the room's full recent-history page — the
    // delta flag tells the panel it may replace its rendered set.
    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::ocsRequest(_accountState, "GET", url.toString(), {},
        [this, self, token](const QJsonValue &payload, int) {
            if (!self) return;
            const auto data = payload.toArray();
            emit messagesReceived(data, token, false);
        },
        [this, self, token, lastKnownId](int status, const QString &message) {
            if (!self) return;
            qCWarning(lcTalkOcsApi) << "fetchMessages failed:" << status << message;
            emit apiError(message);
        });
}

void TalkOcsApi::longPollMessages(const QString &token, qint64 lastKnownId, qint64 generation)
{
    const auto base = baseUrlOf(_accountState);
    if (base.isEmpty() || token.isEmpty()) {
        emit longPollFailed(token, generation);
        return;
    }

    // Long-polling — how the Talk web app gets instant chat: the server
    // holds the GET open for up to ~30s and returns as soon as a message
    // arrives; with no traffic it answers 304 when the window expires.
    // Our transfer timeout (45s) must be comfortably above the server hold
    // window, hence the non-default timeout on ocsRequest.
    QUrl url(base + QStringLiteral("/ocs/v2.php/apps/spreed/api/v1/chat/%1").arg(token));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("lookIntoFuture"), QStringLiteral("1"));
    query.addQueryItem(QStringLiteral("lastKnownMessageId"), QString::number(qMax<qint64>(lastKnownId, 0)));
    query.addQueryItem(QStringLiteral("limit"), QStringLiteral("100"));
    // setReadMarker=0: the read cursor is set explicitly via markRead() while
    // the panel is visible — never implicitly by a background poll.
    query.addQueryItem(QStringLiteral("setReadMarker"), QStringLiteral("0"));
    url.setQuery(query);

    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::ocsRequest(_accountState, "GET", url.toString(), {},
        [this, self, token, generation](const QJsonValue &payload, int) {
            if (!self) return;
            const auto data = payload.toArray();
            // A long-poll batch carries ONLY the messages after the
            // caller's cursor — flagged so the panel merges instead of
            // replacing its rendered history.
            emit messagesReceived(data, token, true);
            emit longPollCompleted(token, generation);
        },
        [this, self, token, generation](int status, const QString &message) {
            if (!self) return;
            // 304 is Talk's "nothing new" after the server hold window; a
            // transfer timeout (status 0) is the client-side equivalent
            // while the server was holding the connection. Both are silent
            // no-ops — the chain re-arms. Everything else (auth failures,
            // server errors, no account) is a hard failure the panel backs
            // off from.
            if (status == 304 || status == 0) {
                emit longPollCompleted(token, generation);
                return;
            }
            qCWarning(lcTalkOcsApi) << "longPollMessages failed:" << status << message;
            emit longPollFailed(token, generation);
        },
        {}, true, 45000);
}

void TalkOcsApi::sendMessage(const QString &token, const QString &text, qint64 replyTo)
{
    const auto base = baseUrlOf(_accountState);
    if (base.isEmpty()) {
        emit apiError(QStringLiteral("Kein Konto verbunden."));
        return;
    }
    sendRequest(token, text, replyTo);
}

void TalkOcsApi::deleteMessage(const QString &token, qint64 messageId)
{
    const auto base = baseUrlOf(_accountState);
    if (base.isEmpty()) {
        emit apiError(QStringLiteral("Kein Konto verbunden."));
        return;
    }
    const auto url = base
        + QStringLiteral("/ocs/v2.php/apps/spreed/api/v1/chat/%1/%2").arg(token).arg(messageId);
    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::ocsRequest(_accountState, "DELETE", url, {},
        [this, self, token, messageId](const QJsonValue &, int) {
            if (!self) return;
            qCInfo(lcTalkOcsApi) << "Message deleted:" << messageId << "in" << token;
        },
        [this, self, token, messageId](int status, const QString &message) {
            if (!self) return;
            qCWarning(lcTalkOcsApi) << "deleteMessage failed:" << status << message;
            emit apiError(message);
            // The caller removed the message optimistically — tell it the
            // server kept the message so it can render the bubble again.
            emit messageDeleteFailed(token, messageId);
        });
}

void TalkOcsApi::markRead(const QString &token, qint64 lastReadMessageId)
{
    const auto base = baseUrlOf(_accountState);
    if (base.isEmpty() || token.isEmpty() || lastReadMessageId <= 0) return;
    // POST chat/{token}/read with a JSON body — the web client posts the
    // read cursor to this endpoint the same way (Content-Type application/
    // json, like startCall).
    const auto url = base
        + QStringLiteral("/ocs/v2.php/apps/spreed/api/v1/chat/%1/read").arg(token);
    QJsonObject body;
    body.insert(QStringLiteral("lastReadMessage"), lastReadMessageId);
    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::ocsRequest(_accountState, "POST", url,
        QJsonDocument(body).toJson(QJsonDocument::Compact),
        [this, self, token](const QJsonValue &, int) {
            if (!self) return;
            emit readMarkerUpdated(token);
        },
        [this, self, token](int status, const QString &message) {
            if (!self) return;
            qCWarning(lcTalkOcsApi) << "markRead failed:" << status << message;
            // Let the panel drop its per-room throttle so the next cycle
            // retries the cursor instead of silently never advancing it.
            emit markReadFailed(token);
        },
        {{QByteArray("Content-Type"), QByteArray("application/json")}});
}

void TalkOcsApi::uploadAndShareFile(const QString &token, const QString &localPath)
{
    const auto base = baseUrlOf(_accountState);
    if (base.isEmpty() || token.isEmpty()) {
        emit fileShareFailed(token, QStringLiteral("Kein Konto verbunden."));
        return;
    }
    QFile file(localPath);
    if (!file.open(QIODevice::ReadOnly)) {
        emit fileShareFailed(token, QStringLiteral("Datei konnte nicht gelesen werden: %1")
            .arg(QDir::toNativeSeparators(localPath)));
        return;
    }
    const auto data = file.readAll();
    const auto fileName = QFileInfo(localPath).fileName();
    if (fileName.isEmpty() || fileName == QLatin1String(".")) {
        emit fileShareFailed(token, QStringLiteral("Ung\u00FCltiger Dateiname."));
        return;
    }
    qCInfo(lcTalkOcsApi) << "Uploading attachment" << fileName << "(" << data.size()
                         << "bytes ) to room" << token;
    uploadStepMkcol(token, QStringLiteral("Talk-Anh\u00E4nge"), fileName, data);
}

void TalkOcsApi::uploadStepMkcol(const QString &token, const QString &folderName,
                                 const QString &fileName, const QByteArray &data)
{
    // The DAV user root is the account's DAV login name. The attachment
    // folder sits directly below it; MKCOL answers 405 when it exists —
    // both outcomes continue the chain.
    const auto base = baseUrlOf(_accountState);
    auto url = QUrl(base + QStringLiteral("/remote.php/dav/files/"));
    url.setPath(url.path() + _accountState->account()->davUser()
                + QStringLiteral("/") + folderName);
    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::davRequest(_accountState, "MKCOL", url, {},
        [this, self, token, folderName, fileName, data](const QByteArray &, int status) {
            if (!self) return;
            if (status >= 200 && status < 300) {
                uploadStepPut(token, folderName, fileName, data);
                return;
            }
            // 405 = collection already exists — proceed with the upload.
            if (status == 405) {
                uploadStepPut(token, folderName, fileName, data);
                return;
            }
            qCWarning(lcTalkOcsApi) << "MKCOL for attachment folder failed:" << status;
            emit fileShareFailed(token, QStringLiteral("Anhangsordner konnte nicht erstellt werden (HTTP %1).").arg(status));
        },
        [this, self, token, folderName, fileName, data](int status, const QString &message) {
            if (!self) return;
            // A 405 surfaces through the error callback as well.
            if (status == 405) {
                uploadStepPut(token, folderName, fileName, data);
                return;
            }
            qCWarning(lcTalkOcsApi) << "MKCOL for attachment folder failed:" << status << message;
            emit fileShareFailed(token, message);
        });
}

void TalkOcsApi::uploadStepPut(const QString &token, const QString &folderName,
                               const QString &fileName, const QByteArray &data)
{
    const auto base = baseUrlOf(_accountState);
    auto url = QUrl(base + QStringLiteral("/remote.php/dav/files/"));
    // File names are arbitrary user input — percent-encode the single path
    // segment so spaces, umlauts and quotes survive the DAV layer.
    const auto encodedName = QString::fromUtf8(QUrl::toPercentEncoding(fileName));
    url.setPath(url.path() + _accountState->account()->davUser()
                + QStringLiteral("/") + folderName + QStringLiteral("/") + encodedName);
    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::binaryRequest(_accountState, "PUT", url, data,
        [this, self, token, folderName, fileName](const QByteArray &, int) {
            if (!self) return;
            uploadStepShare(token, folderName, fileName);
        },
        [this, self, token](int status, const QString &message) {
            if (!self) return;
            qCWarning(lcTalkOcsApi) << "DAV PUT of attachment failed:" << status;
            emit fileShareFailed(token, message);
        });
}

void TalkOcsApi::uploadStepShare(const QString &token, const QString &folderName,
                                 const QString &fileName)
{
    // Room share (shareType=10): the server posts the chat message with the
    // {file} parameter itself — no extra chat call needed.
    const auto base = baseUrlOf(_accountState);
    const auto url = base + QStringLiteral("/ocs/v2.php/apps/files_sharing/api/v1/shares");
    QUrlQuery body;
    body.addQueryItem(QStringLiteral("shareType"), QStringLiteral("10"));
    body.addQueryItem(QStringLiteral("path"), QStringLiteral("/%1/%2").arg(folderName, fileName));
    body.addQueryItem(QStringLiteral("shareWith"), token);
    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::ocsRequest(_accountState, "POST", url,
        body.toString(QUrl::FullyEncoded).toUtf8(),
        [this, self, token, fileName](const QJsonValue &, int) {
            if (!self) return;
            qCInfo(lcTalkOcsApi) << "Attachment shared:" << fileName << "to" << token;
            emit fileSharedToRoom(token);
        },
        [this, self, token](int status, const QString &message) {
            if (!self) return;
            qCWarning(lcTalkOcsApi) << "Room share of attachment failed:" << status;
            emit fileShareFailed(token, message);
        },
        {{QByteArray("Content-Type"), QByteArray("application/x-www-form-urlencoded")}});
}

void TalkOcsApi::sendRequest(const QString &token, const QString &text, qint64 replyTo)
{
    const auto url = baseUrlOf(_accountState) + QStringLiteral("/ocs/v2.php/apps/spreed/api/v1/chat/%1").arg(token);
    // Talk API contract: form-urlencoded body with the "message" field
    // (plus "replyTo" when this message quotes another one).
    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::ocsRequest(_accountState, "POST", url, chatBody(text, replyTo),
        [this, self, token](const QJsonValue &, int) {
            if (!self) return;
            qCInfo(lcTalkOcsApi) << "Message sent to" << token;
            emit messageSent(token);
        },
        [this, self, token](int status, const QString &message) {
            if (!self) return;
            qCWarning(lcTalkOcsApi) << "sendMessage failed:" << status << message;
            emit apiError(message);
        },
        {{QByteArray("Content-Type"), QByteArray("application/x-www-form-urlencoded")}});
}

// ---------------------------------------------------------------------------
// Native call layer — the mobile-app flow: register / deregister as a call
// participant over the REST API. Media transport (WebRTC) is a separate
// engine on top of this layer.
// ---------------------------------------------------------------------------

void TalkOcsApi::joinCall(const QString &token, int flags)
{
    const auto base = baseUrlOf(_accountState);
    if (base.isEmpty()) {
        emit apiError(QStringLiteral("Kein Konto verbunden."));
        return;
    }
    // v4 join; older servers keep the same endpoint since Talk 4.
    const auto url = base + QStringLiteral("/ocs/v2.php/apps/spreed/api/v4/room/%1/participants/active?flags=%2")
        .arg(token).arg(flags);
    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::ocsRequest(_accountState, "POST", url, {},
        [this, self, token](const QJsonValue &payload, int) {
            if (!self) return;
            // The response carries the room session id that identifies this
            // participant's call session at the signaling backend.
            const auto sessionId = payload.toObject().value(QStringLiteral("sessionId")).toString();
            qCInfo(lcTalkOcsApi) << "Call joined:" << token << "session:" << sessionId.left(8);
            emit callJoined(token, sessionId);
        },
        [this, self](int status, const QString &message) {
            if (!self) return;
            qCWarning(lcTalkOcsApi) << "joinCall failed:" << status << message;
            emit apiError(message);
        });
}

void TalkOcsApi::startCall(const QString &token, int flags, bool recordingConsent)
{
    const auto base = baseUrlOf(_accountState);
    if (base.isEmpty()) {
        emit apiError(QStringLiteral("Kein Konto verbunden."));
        return;
    }
    // The web app (signaling.js joinCall) posts JSON to call/{token} after
    // the signaling room join — this is what sets the in-call state.
    const auto url = base + QStringLiteral("/ocs/v2.php/apps/spreed/api/v4/call/%1").arg(token);
    QJsonObject body;
    body.insert(QStringLiteral("flags"), flags);
    body.insert(QStringLiteral("silent"), false);
    body.insert(QStringLiteral("recordingConsent"), recordingConsent);
    body.insert(QStringLiteral("silentFor"), QJsonArray{});
    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::ocsRequest(_accountState, "POST", url,
        QJsonDocument(body).toJson(QJsonDocument::Compact),
        [this, self, token](const QJsonValue &, int) {
            if (!self) return;
            qCInfo(lcTalkOcsApi) << "Call started:" << token;
            emit callStarted(token);
        },
        [this, self](int status, const QString &message) {
            if (!self) return;
            qCWarning(lcTalkOcsApi) << "startCall failed:" << status << message;
            emit apiError(message);
        },
        {{QByteArray("Content-Type"), QByteArray("application/json")}});
}

void TalkOcsApi::leaveCall(const QString &token)
{
    const auto base = baseUrlOf(_accountState);
    if (base.isEmpty()) return;

    // Web-app hangup flow (signaling.js leaveCall): leaving the call is
    // ONLY the DELETE call/{token}. The room session is released
    // separately (leaveRoomSession) once the leave is confirmed — doing
    // both here makes the server emit a second "left call" chat message.
    const auto callUrl = base + QStringLiteral("/ocs/v2.php/apps/spreed/api/v4/call/%1").arg(token);
    QJsonObject body;
    body.insert(QStringLiteral("all"), false);
    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::ocsRequest(_accountState, "DELETE", callUrl,
        QJsonDocument(body).toJson(QJsonDocument::Compact),
        [this, self, token](const QJsonValue &, int) {
            if (!self) return;
            qCInfo(lcTalkOcsApi) << "Call call-session left:" << token;
            emit callLeft(token);
        },
        [this, self, token](int status, const QString &message) {
            if (!self) return;
            qCWarning(lcTalkOcsApi) << "leaveCall (call) failed:" << status << message;
            emit callLeft(token);
        },
        {{QByteArray("Content-Type"), QByteArray("application/json")}});
}

void TalkOcsApi::leaveRoomSession(const QString &token)
{
    const auto base = baseUrlOf(_accountState);
    if (base.isEmpty()) return;

    // Releases the participant session (DELETE room/{token}/participants/
    // active). Only safe after the call leave was confirmed — while the
    // in-call flag is still set the server logs a second "left call".
    const auto url = base + QStringLiteral("/ocs/v2.php/apps/spreed/api/v4/room/%1/participants/active").arg(token);
    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::ocsRequest(_accountState, "DELETE", url, {},
        [this, self, token](const QJsonValue &, int) {
            if (!self) return;
            qCInfo(lcTalkOcsApi) << "Room session released:" << token;
        },
        [this, self, token](int status, const QString &message) {
            if (!self) return;
            qCWarning(lcTalkOcsApi) << "leaveRoomSession failed:" << status << message;
        });
}

void TalkOcsApi::fetchParticipants(const QString &token)
{
    participantsRequest(baseUrlOf(_accountState) + QStringLiteral("/ocs/v2.php/apps/spreed/api/v4"), token);
}

void TalkOcsApi::participantsRequest(const QString &apiBase, const QString &token)
{
    const auto url = apiBase + QStringLiteral("/room/%1/participants").arg(token);
    const QPointer<TalkOcsApi> self{this};
    OcsDavClient::ocsRequest(_accountState, "GET", url, {},
        [this, self, token](const QJsonValue &payload, int) {
            if (!self) return;
            QVector<TalkParticipant> participants;
            const auto data = payload.toArray();
            for (const auto &v : data) {
                const auto obj = v.toObject();
                TalkParticipant p;
                p.actorId = obj.value(QStringLiteral("actorId")).toString();
                p.displayName = obj.value(QStringLiteral("displayName")).toString();
                p.inCall = obj.value(QStringLiteral("inCall")).toInt();
                participants.append(p);
            }
            emit participantsReceived(token, participants);
        },
        [this, self, apiBase, token](int status, const QString &message) {
            if (!self) return;
            if (status == 404 && apiBase.contains(QStringLiteral("v1"))) {
                participantsRequest(baseUrlOf(_accountState) + QStringLiteral("/ocs/v2.php/apps/spreed/api/v4"), token);
                return;
            }
            qCWarning(lcTalkOcsApi) << "fetchParticipants failed:" << status << message;
        });
}

} // namespace OCC
