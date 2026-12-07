/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef LINKPREVIEW_H
#define LINKPREVIEW_H

#include <QHash>
#include <QList>
#include <QObject>
#include <QPixmap>
#include <QSet>
#include <QUrl>
#include <QWidget>

class QLabel;
class QNetworkAccessManager;

namespace OCC {

/** OpenGraph metadata of one chat-message URL. */
struct LinkPreviewMeta
{
    QUrl url;
    QString siteName;   //!< og:site_name or the URL host
    QString title;      //!< og:title, falling back to the page <title>
    QString description; //!< og:description (may be empty)
    QUrl imageUrl;      //!< absolute og:image URL (empty when none)
    QPixmap image;      //!< 64x64 rendering of the image, when it downloaded
    bool valid = false; //!< true once metadata has been fetched
};

/**
 * @brief Fetches OpenGraph link-preview metadata for chat message URLs.
 *
 * One shared instance per process owns the QNetworkAccessManager and a
 * cache of the last 100 results (message list rebuilds recreate the preview
 * cards, which would otherwise re-fetch on every chat poll). HTML requests
 * use a 5s transfer timeout and abort beyond 256 KiB; image requests 3s and
 * 128 KiB. Redirects are restricted to same-or-safer schemes (https→http is
 * blocked). Only http(s) URLs are fetched.
 */
class LinkPreview : public QObject
{
    Q_OBJECT
public:
    static LinkPreview &instance();

    /** Fetches @p url when it is http(s) and not cached; finished() fires
     *  once the metadata is available (also on cache hits). */
    void fetch(const QUrl &url);

    /** True when @p url already has fetched metadata. */
    [[nodiscard]] bool contains(const QUrl &url) const;

    /** The cached metadata; an invalid (valid=false) meta when unknown. */
    [[nodiscard]] LinkPreviewMeta cached(const QUrl &url) const;

signals:
    /** Metadata for @p url became available (or was replaced). */
    void finished(const QUrl &url);

private:
    explicit LinkPreview(QObject *parent = nullptr);

    void fetchHtml(const QUrl &url);
    void fetchImage(const QUrl &pageUrl, const LinkPreviewMeta &meta);
    void store(const LinkPreviewMeta &meta);

    QNetworkAccessManager *_nam = nullptr;
    QHash<QUrl, LinkPreviewMeta> _cache;
    QList<QUrl> _cacheOrder; //!< insertion order for the cap-100 eviction
    QSet<QUrl> _inFlight;
};

/**
 * @brief Compact link-preview card rendered below a chat bubble's text.
 *
 * Shows a site row (globe icon + site name), the bold title and a two-line
 * elided description, plus a 64x64 og:image thumbnail when one downloaded.
 * Clicking anywhere on the card opens the URL externally. The card renders
 * immediately on a cache hit and refreshes itself when the fetch finishes.
 */
class LinkPreviewCard : public QWidget
{
    Q_OBJECT
public:
    /** @param isOwn true renders the card inside an own bubble (on-accent
     *             text colors). */
    LinkPreviewCard(const QUrl &url, bool isOwn, QWidget *parent = nullptr);

    [[nodiscard]] QUrl url() const { return _url; }

protected:
    void mousePressEvent(QMouseEvent *event) override;

private:
    void buildUi();
    void applyStyle();
    void populate(const LinkPreviewMeta &meta);
    /** Word-wraps @p text to at most two lines of @p width, eliding the
     *  second line with an ellipsis. */
    [[nodiscard]] QString twoLineElided(const QString &text, int width) const;

    QUrl _url;
    bool _isOwn = false;
    QLabel *_siteLabel = nullptr;
    QLabel *_titleLabel = nullptr;
    QLabel *_descriptionLabel = nullptr;
    QLabel *_imageLabel = nullptr;
};

} // namespace OCC

#endif // LINKPREVIEW_H
