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
 *  1. @c {mention-*} / @c {file} placeholders from messageParameters are
 *     swapped out for private-use sentinel markers; their replacement chips
 *     (with HTML-escaped display names) re-enter only after every pass that
 *     could mangle them.
 *  2. The remaining text is HTML-escaped, so message content can never
 *     become markup.
 *  3. Markdown tokens are applied to the ESCAPED text only: fenced code
 *     blocks, inline code, **bold**, *italic*, ~~strike~~, "&gt; " quotes
 *     and "- "/"* " bullet lists.
 *  4. Bare https?:// URLs are linkified.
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
     */
    static QString format(const QString &text, const QJsonObject &messageParameters);
};

} // namespace OCC

#endif // TALKMESSAGEFORMATTER_H
