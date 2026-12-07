/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "LinkPreview.h"
#include "theme/SouveraTheme.h"

#include <QDesktopServices>
#include <QHBoxLayout>
#include <QLabel>
#include <QLoggingCategory>
#include <QMouseEvent>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QVBoxLayout>

Q_LOGGING_CATEGORY(lcLinkPreview, "souvera.talk.linkpreview")

namespace OCC {

namespace {

constexpr int HtmlTransferTimeoutMs = 5000;
constexpr int HtmlMaxBytes = 256 * 1024;
constexpr int ImageTransferTimeoutMs = 3000;
constexpr int ImageMaxBytes = 128 * 1024;
constexpr int CacheCapacity = 100;
constexpr int ThumbSize = 64;

QString decodeHtmlEntities(QString value)
{
    value.replace(QStringLiteral("&amp;"), QStringLiteral("&"));
    value.replace(QStringLiteral("&lt;"), QStringLiteral("<"));
    value.replace(QStringLiteral("&gt;"), QStringLiteral(">"));
    value.replace(QStringLiteral("&quot;"), QStringLiteral("\""));
    value.replace(QStringLiteral("&#39;"), QStringLiteral("'"));
    value.replace(QStringLiteral("&apos;"), QStringLiteral("'"));
    return value.trimmed();
}

/** The content attribute of a <meta> tag carrying @p property. Matches both
 *  attribute orders (property before content and content before property).
 *  Note: deliberately NOT static — the pattern embeds @p property, so a
 *  static instance would cache the first caller's property forever. */
QString ogContent(const QString &html, const QString &property)
{
    const QRegularExpression before(QStringLiteral(
        "<meta[^>]*property=[\"']%1[\"'][^>]*content=[\"']([^\"']*)[\"']")
        .arg(property), QRegularExpression::CaseInsensitiveOption);
    const QRegularExpression after(QStringLiteral(
        "<meta[^>]*content=[\"']([^\"']*)[\"'][^>]*property=[\"']%1[\"']")
        .arg(property), QRegularExpression::CaseInsensitiveOption);
    auto match = before.match(html);
    if (match.hasMatch()) return decodeHtmlEntities(match.captured(1));
    match = after.match(html);
    if (match.hasMatch()) return decodeHtmlEntities(match.captured(1));
    return {};
}

} // namespace

LinkPreview &LinkPreview::instance()
{
    static LinkPreview inst;
    return inst;
}

LinkPreview::LinkPreview(QObject *parent)
    : QObject(parent)
    , _nam(new QNetworkAccessManager(this))
{
}

bool LinkPreview::contains(const QUrl &url) const
{
    return _cache.contains(url);
}

LinkPreviewMeta LinkPreview::cached(const QUrl &url) const
{
    return _cache.value(url);
}

void LinkPreview::fetch(const QUrl &url)
{
    if (!url.isValid() || (url.scheme() != QLatin1String("http")
                           && url.scheme() != QLatin1String("https"))) {
        return;
    }
    if (_cache.contains(url) || _inFlight.contains(url)) return;
    _inFlight.insert(url);
    fetchHtml(url);
}

void LinkPreview::fetchHtml(const QUrl &url)
{
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setTransferTimeout(HtmlTransferTimeoutMs);
    request.setAttribute(QNetworkRequest::CacheLoadControlAttribute,
                         QNetworkRequest::PreferNetwork);

    auto *reply = _nam->get(request);
    qCInfo(lcLinkPreview) << "Fetching preview for" << url.host();
    // Accumulate only up to the cap; anything beyond aborts (the head of an
    // HTML page already contains the og: tags).
    auto *buffer = new QByteArray;
    connect(reply, &QNetworkReply::readyRead, reply, [reply, buffer]() {
        *buffer += reply->read(HtmlMaxBytes + 1);
        if (buffer->size() > HtmlMaxBytes) {
            reply->abort();
        }
    });
    connect(reply, &QNetworkReply::finished, reply, [this, reply, buffer, url]() {
        reply->deleteLater();
        _inFlight.remove(url);
        auto meta = cached(url);
        meta.url = url;
        meta.valid = true;
        // A size-cap abort (OperationCanceled) still yields a usable page
        // head — parse it; hard network errors fall through to the minimal
        // host-only card below.
        const auto usable = reply->error() == QNetworkReply::NoError
            || reply->error() == QNetworkReply::OperationCanceledError;
        if (buffer->size() > 0 && usable) {
            const auto html = QString::fromUtf8(*buffer);
            meta.siteName = ogContent(html, QStringLiteral("og:site_name"));
            meta.title = ogContent(html, QStringLiteral("og:title"));
            meta.description = ogContent(html, QStringLiteral("og:description"));
            auto image = ogContent(html, QStringLiteral("og:image"));
            qCInfo(lcLinkPreview) << "Preview parsed for" << url.host()
                                  << "bytes:" << buffer->size()
                                  << "title:" << meta.title.left(60)
                                  << "desc:" << meta.description.left(60)
                                  << "image:" << image.left(80);
            if (meta.siteName.isEmpty()) meta.siteName = url.host();
            if (meta.title.isEmpty()) {
                static const QRegularExpression titleRe(
                    QStringLiteral("<title[^>]*>([^<]*)</title>"),
                    QRegularExpression::CaseInsensitiveOption);
                const auto titleMatch = titleRe.match(html);
                if (titleMatch.hasMatch()) meta.title = decodeHtmlEntities(titleMatch.captured(1));
            }
            if (!image.isEmpty()) {
                meta.imageUrl = QUrl(image);
                // Relative og:image values resolve against the page URL.
                if (meta.imageUrl.isRelative()) meta.imageUrl = url.resolved(meta.imageUrl);
            }
        } else {
            // Still show a minimal card: host name only, no fetch looping.
            meta.siteName = url.host();
            meta.title = url.toString(QUrl::RemoveUserInfo);
            qCInfo(lcLinkPreview) << "Preview fetch failed for" << url.host()
                                  << "error:" << int(reply->error())
                                  << "bytes:" << buffer->size();
        }
        if (meta.imageUrl.isValid()
            && (meta.imageUrl.scheme() == QLatin1String("http")
                || meta.imageUrl.scheme() == QLatin1String("https"))) {
            fetchImage(url, meta);
            return; // store() happens when the image settles
        }
        store(meta);
    });
    // Keep the buffer alive until the reply is gone.
    connect(reply, &QObject::destroyed, reply, [buffer]() { delete buffer; });
}

void LinkPreview::fetchImage(const QUrl &pageUrl, const LinkPreviewMeta &meta)
{
    QNetworkRequest request(meta.imageUrl);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setTransferTimeout(ImageTransferTimeoutMs);

    auto *reply = _nam->get(request);
    auto *buffer = new QByteArray;
    connect(reply, &QNetworkReply::readyRead, reply, [reply, buffer]() {
        *buffer += reply->read(ImageMaxBytes + 1);
        if (buffer->size() > ImageMaxBytes) {
            reply->abort();
        }
    });
    connect(reply, &QNetworkReply::finished, reply, [this, reply, buffer, pageUrl, meta]() {
        reply->deleteLater();
        auto stored = meta;
        if (reply->error() == QNetworkReply::NoError && buffer->size() > 0) {
            QPixmap pixmap;
            pixmap.loadFromData(*buffer);
            if (!pixmap.isNull()) {
                stored.image = pixmap.scaled(ThumbSize, ThumbSize,
                                             Qt::KeepAspectRatio, Qt::SmoothTransformation);
            }
        }
        qCInfo(lcLinkPreview) << "Preview image for" << pageUrl.host()
                              << (stored.image.isNull() ? QStringLiteral("failed")
                                                        : QStringLiteral("ok"))
                              << "error:" << int(reply->error())
                              << "bytes:" << buffer->size();
        store(stored);
    });
    connect(reply, &QObject::destroyed, reply, [buffer]() { delete buffer; });
}

void LinkPreview::store(const LinkPreviewMeta &meta)
{
    _cache.insert(meta.url, meta);
    _cacheOrder.removeAll(meta.url);
    _cacheOrder.append(meta.url);
    while (_cacheOrder.size() > CacheCapacity) {
        _cache.remove(_cacheOrder.takeFirst());
    }
    emit finished(meta.url);
}

// ---------------------------------------------------------------------------

LinkPreviewCard::LinkPreviewCard(const QUrl &url, bool isOwn, QWidget *parent)
    : QWidget(parent)
    , _url(url)
    , _isOwn(isOwn)
{
    setCursor(Qt::PointingHandCursor);
    setToolTip(QStringLiteral("Vorschau \u2014 %1").arg(url.host()));
    buildUi();
    applyStyle();

    auto &service = LinkPreview::instance();
    connect(&service, &LinkPreview::finished, this,
            [this](const QUrl &finishedUrl) {
        if (finishedUrl != _url) return;
        populate(LinkPreview::instance().cached(_url));
    });

    if (service.contains(_url)) {
        populate(service.cached(_url));
    } else {
        service.fetch(_url);
    }

    connect(SouveraTheme::instance(), &SouveraTheme::themeChanged,
            this, &LinkPreviewCard::applyStyle);
}

void LinkPreviewCard::buildUi()
{
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(8, 6, 8, 6);
    layout->setSpacing(10);

    auto *textColumn = new QVBoxLayout;
    textColumn->setContentsMargins(0, 0, 0, 0);
    textColumn->setSpacing(1);

    // Site row: globe glyph + host/site name (no extra favicon fetch).
    auto *siteRow = new QHBoxLayout;
    siteRow->setContentsMargins(0, 0, 0, 0);
    siteRow->setSpacing(5);
    auto *siteIcon = new QLabel(this);
    siteIcon->setPixmap(SouveraTheme::instance()->pixmap(
        QStringLiteral("globe"), SouveraTheme::Color::TextMuted, 12));
    siteIcon->setFixedSize(12, 12);
    siteRow->addWidget(siteIcon);
    _siteLabel = new QLabel(this);
    // Site names are remote data — plain text only.
    _siteLabel->setTextFormat(Qt::PlainText);
    siteRow->addWidget(_siteLabel);
    siteRow->addStretch();
    textColumn->addLayout(siteRow);

    _titleLabel = new QLabel(this);
    _titleLabel->setTextFormat(Qt::PlainText);
    textColumn->addWidget(_titleLabel);

    _descriptionLabel = new QLabel(this);
    _descriptionLabel->setTextFormat(Qt::PlainText);
    textColumn->addWidget(_descriptionLabel);

    layout->addLayout(textColumn, 1);

    _imageLabel = new QLabel(this);
    _imageLabel->setFixedSize(ThumbSize, ThumbSize);
    _imageLabel->setVisible(false);
    layout->addWidget(_imageLabel);
}

void LinkPreviewCard::applyStyle()
{
    const auto *theme = SouveraTheme::instance();
    const auto textPrimary = _isOwn
        ? theme->color(SouveraTheme::Color::OnAccent).name()
        : theme->color(SouveraTheme::Color::TextPrimary).name();
    const auto textMuted = _isOwn
        ? theme->color(SouveraTheme::Color::OnAccent).name(QColor::HexArgb)
        : theme->color(SouveraTheme::Color::TextMuted).name();

    // Card inside the bubble: subtle translucent frame, no own background —
    // the bubble's surface/accent shows through.
    setStyleSheet(QStringLiteral(
        "LinkPreviewCard { border: 1px solid rgba(128,128,128,90); border-radius: 8px; }"));

    _siteLabel->setStyleSheet(QStringLiteral(
        "font-size: 10px; color: %1;").arg(textMuted));
    _titleLabel->setStyleSheet(QStringLiteral(
        "font-weight: bold; font-size: 12px; color: %1;").arg(textPrimary));
    _descriptionLabel->setStyleSheet(QStringLiteral(
        "font-size: 11px; color: %1;").arg(textMuted));
}

void LinkPreviewCard::populate(const LinkPreviewMeta &meta)
{
    if (!meta.valid) return;
    _siteLabel->setText(meta.siteName.isEmpty() ? _url.host() : meta.siteName);
    _titleLabel->setText(meta.title.isEmpty() ? _url.host() : meta.title);
    _titleLabel->setVisible(!_titleLabel->text().isEmpty());

    const auto descriptionWidth = qMax(160, 420 - (meta.image.isNull() ? 0 : ThumbSize + 10)
                                        - 34);
    _descriptionLabel->setVisible(!meta.description.isEmpty());
    _descriptionLabel->setText(twoLineElided(meta.description, descriptionWidth));

    if (!meta.image.isNull()) {
        _imageLabel->setPixmap(meta.image);
        _imageLabel->setVisible(true);
    } else {
        _imageLabel->setVisible(false);
    }
    adjustSize();
}

QString LinkPreviewCard::twoLineElided(const QString &text, int width) const
{
    const auto fm = QFontMetrics(_descriptionLabel->font());
    if (fm.horizontalAdvance(text) <= width) return text;
    QStringList words = text.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    QString firstLine;
    while (!words.isEmpty()
           && fm.horizontalAdvance(firstLine + words.constFirst() + QLatin1Char(' ')) <= width) {
        firstLine += words.takeFirst() + QLatin1Char(' ');
    }
    firstLine = firstLine.trimmed();
    if (words.isEmpty()) return firstLine;
    const auto rest = words.join(QLatin1Char(' '));
    const auto secondLine = fm.elidedText(rest, Qt::ElideRight, width);
    return firstLine + QLatin1Char('\n') + secondLine;
}

void LinkPreviewCard::mousePressEvent(QMouseEvent *event)
{
    QWidget::mousePressEvent(event);
    if (event->button() == Qt::LeftButton) {
        QDesktopServices::openUrl(_url);
    }
}

} // namespace OCC
