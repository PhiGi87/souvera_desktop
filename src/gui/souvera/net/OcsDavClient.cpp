/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "OcsDavClient.h"

#include <QHttpMultiPart>

#include "account.h"
#include "accountstate.h"
#include "creds/abstractcredentials.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrlQuery>

Q_LOGGING_CATEGORY(lcOcsDavClient, "souvera.net.ocsdav")

namespace OCC {

namespace {

QByteArray authBytes(AccountState *accountState)
{
    const auto acc = accountState ? accountState->account() : nullptr;
    const auto creds = acc ? acc->credentials() : nullptr;
    if (!creds) return {};
    return QStringLiteral("%1:%2").arg(creds->user(), creds->password()).toUtf8().toBase64();
}

QString statusMessage(int status, const QString &fallback)
{
    if (status == 0) {
        return QStringLiteral("Keine Verbindung zum Server: %1").arg(fallback);
    }
    if (status == 401 || status == 403) {
        return QStringLiteral("Zugriff verweigert (%1). Bitte erneut anmelden.").arg(status);
    }
    if (status == 404) {
        return QStringLiteral("Nicht gefunden (404) \u2014 ist die App auf dem Server aktiv?");
    }
    if (status >= 500) {
        return QStringLiteral("Serverfehler (%1). Bitte sp\u00E4ter erneut versuchen.").arg(status);
    }
    return QStringLiteral("Anfrage fehlgeschlagen (HTTP %1): %2").arg(status).arg(fallback);
}

void runRequest(AccountState *accountState, const QByteArray &verb, const QUrl &url,
                const QList<QPair<QByteArray, QByteArray>> &headers, const QByteArray &body,
                const std::function<void(QNetworkReply *, int)> &onFinished,
                int transferTimeoutMs = 20000)
{
    const QPointer<AccountState> guard(accountState);
    const auto acc = accountState ? accountState->account() : nullptr;
    const auto auth = authBytes(accountState);
    if (!acc || auth.isEmpty()) {
        qCWarning(lcOcsDavClient) << "Request aborted: no account or empty credentials."
                                  << "Account:" << (acc ? "present" : "null")
                                  << "Auth length:" << auth.size();
        onFinished(nullptr, -1);
        return;
    }

    QNetworkRequest req(url);
    req.setRawHeader("Authorization", "Basic " + auth);
    req.setTransferTimeout(transferTimeoutMs);
    for (const auto &h : headers) {
        req.setRawHeader(h.first, h.second);
    }

    QNetworkReply *reply = nullptr;
    auto *nam = acc->networkAccessManager();
    if (verb == "GET" && body.isEmpty()) {
        reply = nam->get(req);
    } else if (verb == "POST") {
        reply = nam->post(req, body);
    } else if (verb == "PUT") {
        reply = nam->put(req, body);
    } else if (verb == "DELETE" && body.isEmpty()) {
        reply = nam->deleteResource(req);
    } else {
        reply = nam->sendCustomRequest(req, verb, body);
    }

    // Log credentials state (NOT the password itself) for auth debugging
    const auto creds = acc->credentials();
    const auto credUser = creds ? creds->user() : QStringLiteral("NULL");
    const auto credPwLen = creds ? creds->password().size() : -1;
    qCInfo(lcOcsDavClient) << ">>>" << verb << url.toString()
                            << "user:" << credUser
                            << "password_length:" << credPwLen;

    QObject::connect(reply, &QNetworkReply::finished, reply, [guard, reply, onFinished, verb, url]() {
        reply->deleteLater();
        if (!guard) {
            return;
        }
        const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto errorStr = reply->errorString();

        // Check for redirects — Qt strips the Authorization header on redirect
        const auto redirectUrl = reply->attribute(QNetworkRequest::RedirectionTargetAttribute);
        if (redirectUrl.isValid()) {
            qCWarning(lcOcsDavClient) << "REDIRECT detected!" << url.toString()
                                       << "->" << redirectUrl.toString()
                                       << "(auth header may be stripped)";
        }

        const auto bodyPreview = QString::fromUtf8(reply->peek(500));

        if (status == 0 || (status < 200 || status >= 300)) {
            qCWarning(lcOcsDavClient) << "<<<" << verb << url.toString()
                                       << "status:" << status
                                       << "error:" << errorStr
                                       << "body:" << bodyPreview;
        } else {
            qCInfo(lcOcsDavClient) << "<<<" << verb << url.toString()
                                    << "status:" << status
                                    << "body:" << bodyPreview;
        }

        onFinished(reply, status);
    });
}

} // namespace

void OcsDavClient::ocsRequest(AccountState *accountState, const QByteArray &verb,
                              const QString &ocsPath, const QByteArray &body,
                              const JsonCallback &onJson, const ErrorCallback &onError,
                              const HeaderList &extraHeaders, bool addFormatJson,
                              int transferTimeoutMs)
{
    HeaderList headers = {{QByteArray("OCS-APIRequest"), QByteArray("true")},
                          {QByteArray("Accept"), QByteArray("application/json")}};
    if (!extraHeaders.isEmpty()) {
        headers.append(extraHeaders);
    }

    QUrl url(ocsPath);
    if (addFormatJson) {
        // Force JSON: some Nextcloud servers ignore the Accept header and
        // return XML unless format=json is in the query string.
        QUrlQuery query(url);
        query.addQueryItem(QStringLiteral("format"), QStringLiteral("json"));
        url.setQuery(query);
    }

    runRequest(accountState, verb, url,
               headers,
               body,
               [onJson, onError, ocsPath](QNetworkReply *reply, int status) {
        if (!reply) {
            onError(-1, QStringLiteral("Kein Konto verbunden."));
            return;
        }
        if (status < 200 || status >= 300) {
            onError(status, statusMessage(status, reply->errorString()));
            return;
        }

        const auto rawData = reply->readAll();
        // Some OCS endpoints (e.g. Deck comment DELETE) answer with an EMPTY
        // body on success — treat it as success with no payload instead of a
        // JSON parse failure.
        if (rawData.trimmed().isEmpty()) {
            onJson(QJsonValue(QJsonValue::Null), status);
            return;
        }
        const auto doc = QJsonDocument::fromJson(rawData);
        if (doc.isNull()) {
            // Log the first 300 bytes so the user report tells us exactly
            // what the server returned (HTML login page, XML, empty, etc.)
            const auto preview = QString::fromUtf8(rawData.left(300));
            qCWarning(lcOcsDavClient) << "OCS non-JSON response for" << ocsPath
                                      << "status:" << status
                                      << "body:" << preview;
            onError(status, QStringLiteral(
                "Ung\u00FCltige Server-Antwort. Der Server hat kein JSON zur\u00FCckgegeben.\n"
                "Antwort-Anfang: %1").arg(preview.left(120)));
            return;
        }
        const auto root = doc.object();
        // OCS v2 response format: {"ocs": {"meta": {...}, "data": ...}}
        // The meta and data fields are INSIDE the "ocs" envelope — reading
        // them from the top level silently returns empty values.
        const auto ocs = root.value(QStringLiteral("ocs")).toObject();
        const auto meta = ocs.value(QStringLiteral("meta")).toObject();
        const auto metaStatusCode = meta.value(QStringLiteral("statuscode")).toInt(0);
        const auto payload = ocs.value(QStringLiteral("data"));

        // OCS wraps errors in meta.statuscode even on HTTP 200. Success codes
        // are 100 (OCS v1) and 200 (OCS v2) — everything else is an error.
        if (metaStatusCode != 100 && (metaStatusCode < 200 || metaStatusCode >= 300)) {
            onError(metaStatusCode, meta.value(QStringLiteral("message")).toString(
                   QStringLiteral("OCS-Fehler %1").arg(metaStatusCode)));
            return;
        }
        onJson(payload, status);
    }, transferTimeoutMs);
}

void OcsDavClient::davRequestDepth(AccountState *accountState, const QByteArray &verb,
                                   const QUrl &url, const QByteArray &xmlBody, int depth,
                                   const RawCallback &onBody, const ErrorCallback &onError)
{
    HeaderList headers = {{QByteArray("Accept"), QByteArray("application/xml")},
                          {QByteArray("Content-Type"), QByteArray("application/xml; charset=utf-8")},
                          {QByteArray("Depth"), QByteArray::number(depth)}};
    runRequest(accountState, verb, url,
               headers,
               xmlBody,
               [onBody, onError, url](QNetworkReply *reply, int status) {
        if (!reply) {
            onError(-1, QStringLiteral("Kein Konto verbunden."));
            return;
        }
        if (status < 200 || status >= 300) {
            const auto bodyPreview = QString::fromUtf8(reply->readAll().left(200));
            qCWarning(lcOcsDavClient) << "DAV request failed:" << status
                                      << "url:" << url.toString()
                                      << "body:" << bodyPreview;
            onError(status, statusMessage(status, reply->errorString()));
            return;
        }
        onBody(reply->readAll(), status);
    });
}

void OcsDavClient::jsonRequest(AccountState *accountState, const QByteArray &verb,
                               const QUrl &url, const QByteArray &jsonBody,
                               const std::function<void(const QJsonDocument &, int)> &onJson,
                               const ErrorCallback &onError)
{
    runRequest(accountState, verb, url,
               {{QByteArray("Accept"), QByteArray("application/json")},
                {QByteArray("Content-Type"), QByteArray("application/json")}},
               jsonBody,
               [onJson, onError](QNetworkReply *reply, int status) {
        if (!reply) {
            onError(-1, QStringLiteral("Kein Konto verbunden."));
            return;
        }
        if (status < 200 || status >= 300) {
            onError(status, statusMessage(status, reply->errorString()));
            return;
        }
        onJson(QJsonDocument::fromJson(reply->readAll()), status);
    });
}

void OcsDavClient::binaryRequest(AccountState *accountState, const QByteArray &verb,
                                 const QUrl &url, const QByteArray &body,
                                 const std::function<void(const QByteArray &, int)> &onBody,
                                 const ErrorCallback &onError)
{
    runRequest(accountState, verb, url,
               {{QByteArray("Accept"), QByteArray("*/*")}},
               body,
               [onBody, onError](QNetworkReply *reply, int status) {
        if (!reply) {
            onError(-1, QStringLiteral("Kein Konto verbunden."));
            return;
        }
        if (status < 200 || status >= 300) {
            onError(status, statusMessage(status, reply->errorString()));
            return;
        }
        onBody(reply->readAll(), status);
    });
}

void OcsDavClient::multipartRequest(AccountState *accountState, const QUrl &url,
                                    QHttpMultiPart *multiPart,
                                    const std::function<void(const QJsonDocument &, int)> &onJson,
                                    const ErrorCallback &onError)
{
    if (!accountState || !accountState->account()) {
        delete multiPart;
        onError(-1, QStringLiteral("Kein Konto verbunden."));
        return;
    }
    const auto auth = authBytes(accountState);
    QNetworkRequest req(url);
    req.setRawHeader("Authorization", "Basic " + auth);
    req.setTransferTimeout(120000);

    const QPointer<AccountState> guard(accountState);
    auto *nam = accountState->account()->networkAccessManager();
    QNetworkReply *reply = nam->post(req, multiPart);
    if (!reply) {
        delete multiPart;
        onError(-1, QStringLiteral("Fehler beim Starten der \u00DCbertragung."));
        return;
    }
    multiPart->setParent(reply);

    QObject::connect(reply, &QNetworkReply::finished, reply, [guard, reply, onJson, onError]() {
        reply->deleteLater();
        if (!guard) {
            return; // account context destroyed mid-upload
        }
        const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status < 200 || status >= 300) {
            onError(status, statusMessage(status, reply->errorString()));
            return;
        }
        onJson(QJsonDocument::fromJson(reply->readAll()), status);
    });
}

void OcsDavClient::davRequest(AccountState *accountState, const QByteArray &verb,
                              const QUrl &url, const QByteArray &xmlBody,
                              const RawCallback &onBody, const ErrorCallback &onError)
{
    // PROPFIND/REPORT require a Depth header; default to 0 (collection only).
    const auto isPropfind = (verb == "PROPFIND");
    HeaderList headers = {{QByteArray("Accept"), QByteArray("application/xml")},
                          {QByteArray("Content-Type"), QByteArray("application/xml; charset=utf-8")},
                          {QByteArray("Depth"), isPropfind ? QByteArray("0") : QByteArray("1")}};
    runRequest(accountState, verb, url,
               headers,
               xmlBody,
               [onBody, onError, url](QNetworkReply *reply, int status) {
        if (!reply) {
            onError(-1, QStringLiteral("Kein Konto verbunden."));
            return;
        }
        if (status < 200 || status >= 300) {
            const auto bodyPreview = QString::fromUtf8(reply->readAll().left(200));
            qCWarning(lcOcsDavClient) << "DAV request failed:" << status
                                      << "url:" << url.toString()
                                      << "body:" << bodyPreview;
            onError(status, statusMessage(status, reply->errorString()));
            return;
        }
        onBody(reply->readAll(), status);
    });
}

} // namespace OCC
