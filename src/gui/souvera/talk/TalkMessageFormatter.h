/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TALKMESSAGEFORMATTER_H
#define TALKMESSAGEFORMATTER_H

#include <QJsonObject>
#include <QString>

namespace OCC {

/**
 * @brief Renders one Talk chat message body as safe rich-text HTML.
 *
 * Pipeline (the order is what makes the output safe):
 *  1. Private-use characters (U+E000..U+E003) are stripped from the raw
 *     text — pasted text carrying them would collide with the internal
 *     sentinel markers below.
 *  2. @c {mention-*} / @c {file} placeholders from messageParameters are
 *     swapped out for private-use sentinel markers; their replacement chips
 *     (with HTML-escaped display names) re-enter only after every pass that
 *     could mangle them, and never inside code segments — there a chip
 *     degrades back to its literal placeholder text.
 *  3. The remaining text is HTML-escaped, so message content can never
 *     become markup.
 *  4. Markdown tokens are applied to the ESCAPED text only: fenced code
 *     blocks, inline code, **bold**, *italic*, ~~strike~~, "&gt; " quotes
 *     and "- "/"* " bullet lists.
 *  5. Bare https?:// URLs are linkified.
 */
class TalkMessageFormatter
{
public:
    /**
     * @brief Returns the HTML for one message body.
     * @param text Raw message text as delivered by the server (may contain
     *             @c {mention-*} / @c {file} placeholders).
     * @param messageParameters The OCS messageParameters object mapping
     *             placeholder keys to their payloads.
     * @param isOwn true when the message renders inside one of the user's
     *             own bubbles: the chips then use the on-accent color,
     *             because accent-colored chips are invisible on an
     *             accent-colored bubble background.
     */
    static QString format(const QString &text, const QJsonObject &messageParameters,
                          bool isOwn = false);

    /**
     * @brief format() with a cache keyed by message id.
     *
     * Chat rebuilds recreate every bubble; unchanged messages reuse the
     * previously formatted HTML instead of running the pipeline again. An
     * entry is reused only while text, messageParameters and isOwn are
     * unchanged, so an edited message re-formats. clearCache() drops all
     * entries — call it on room/account switches and theme changes so
     * stale colors or foreign ids can never be served.
     */
    static QString formatCached(qint64 messageId, const QString &text,
                                const QJsonObject &messageParameters, bool isOwn);

    /** @brief Drops every formatCached() entry. */
    static void clearCache();
};

} // namespace OCC

#endif // TALKMESSAGEFORMATTER_H
