/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "TalkMessageFormatter.h"

#include "theme/SouveraTheme.h"

#include <QRegularExpression>
#include <QVariant>

namespace OCC {

namespace {

// Private-use markers that carry trusted replacement HTML (mention/file
// chips) through the escape/markdown/linkify passes. Chat text never
// contains private-use characters, so the passes cannot collide with them.
const QChar kChipSentinelBegin = QChar(0xE000);
const QChar kChipSentinelEnd = QChar(0xE001);
// Second marker pair for inline-code segments, so a chip sentinel inside
// code extraction is not confused with a code sentinel (and vice versa).
const QChar kCodeSentinelBegin = QChar(0xE002);
const QChar kCodeSentinelEnd = QChar(0xE003);

const QRegularExpression kChipSentinelRe(QStringLiteral("\uE000(\\d+)\uE001"));
const QRegularExpression kCodeSentinelRe(QStringLiteral("\uE002(\\d+)\uE003"));
const QRegularExpression kPlaceholderRe(QStringLiteral("\\{([A-Za-z0-9_-]+)\\}"));
// URL characters exclude whitespace and markup delimiters; the sentinel
// characters are excluded so a URL run can never swallow a marker.
const QRegularExpression kUrlRe(QStringLiteral("(https?://[^\\s<>\"'\uE000\uE001\uE002\uE003]+)"));
// A URL run on escaped text can end with an entity like &amp; or &quot; —
// that tail must stay literal text outside the anchor.
const QRegularExpression kTrailingEntityRe(QStringLiteral("&[A-Za-z]+;$"));
const QRegularExpression kInlineCodeRe(QStringLiteral("`([^`]+)`"));
const QRegularExpression kStrikeRe(QStringLiteral("~~(.+?)~~"));
const QRegularExpression kBoldRe(QStringLiteral("\\*\\*(.+?)\\*\\*"));
const QRegularExpression kItalicRe(QStringLiteral("(?<!\\*)\\*([^*]+?)\\*(?!\\*)"));

/**
 * @brief Replaces sentinel markers with their trusted replacement HTML.
 *
 * Unknown indices are dropped, so a stray marker can never index outside
 * the replacement list.
 */
QString restoreSentinels(const QString &html, const QRegularExpression &sentinelRe,
                         const QStringList &replacements)
{
    QString out;
    qsizetype pos = 0;
    auto it = sentinelRe.globalMatch(html);
    while (it.hasNext()) {
        const auto m = it.next();
        out += html.mid(pos, m.capturedStart() - pos);
        const auto idx = m.captured(1).toInt();
        if (idx >= 0 && idx < replacements.size()) {
            out += replacements.at(idx);
        }
        pos = m.capturedEnd();
    }
    out += html.mid(pos);
    return out;
}

/**
 * @brief Wraps bare URLs of an escaped text in anchors.
 *
 * A trailing HTML entity the run swallowed is trimmed back off the anchor
 * and remains literal text, keeping both anchor and display text intact.
 */
QString linkify(const QString &escaped)
{
    QString html;
    qsizetype pos = 0;
    auto it = kUrlRe.globalMatch(escaped);
    while (it.hasNext()) {
        const auto m = it.next();
        auto url = m.captured(1);
        while (true) {
            const auto entity = kTrailingEntityRe.match(url);
            if (!entity.hasMatch()) break;
            url.chop(entity.capturedLength());
        }
        const auto urlStart = m.capturedStart(1);
        html += escaped.mid(pos, urlStart - pos);
        if (!url.isEmpty()) {
            // The URL comes from escaped text, so inserting it into the
            // attribute and the label cannot inject markup.
            html += QStringLiteral("<a href=\"%1\">%1</a>").arg(url);
        }
        pos = urlStart + url.size();
    }
    html += escaped.mid(pos);
    return html;
}

/**
 * @brief Inline pass: code extraction, strike, bold, italic, linkify.
 *
 * Inline code is protected by sentinels first so its content never gets
 * re-marked-up or linkified; the segments re-enter after all other passes.
 */
QString formatInline(const QString &escaped)
{
    QStringList codeSegments;
    QString work;
    qsizetype pos = 0;
    auto it = kInlineCodeRe.globalMatch(escaped);
    while (it.hasNext()) {
        const auto m = it.next();
        work += escaped.mid(pos, m.capturedStart() - pos);
        work += kCodeSentinelBegin + QString::number(codeSegments.size()) + kCodeSentinelEnd;
        codeSegments.append(QStringLiteral(
            "<code style=\"background-color: rgba(128,128,128,60); font-family: monospace;\">%1</code>")
            .arg(m.captured(1)));
        pos = m.capturedEnd();
    }
    work += escaped.mid(pos);

    work.replace(kStrikeRe, QStringLiteral("<s>\\1</s>"));
    work.replace(kBoldRe, QStringLiteral("<b>\\1</b>"));
    work.replace(kItalicRe, QStringLiteral("<i>\\1</i>"));
    work = linkify(work);
    return restoreSentinels(work, kCodeSentinelRe, codeSegments);
}

/**
 * @brief Block pass over the ESCAPED text: fenced code blocks, quotes and
 *        bullet lists are detected line by line; everything else goes
 *        through the inline pass. Consecutive plain lines are joined with
 *        @c <br/>; block elements break lines on their own.
 */
QString formatBody(const QString &escaped)
{
    const auto lines = escaped.split(QLatin1Char('\n'));
    QString out;
    bool lastWasPlain = false;

    int i = 0;
    while (i < lines.size()) {
        const auto &line = lines.at(i);

        // Fenced code block: ``` until the closing fence. The content is
        // already escaped and never passes the inline pass, so it stays
        // literal (QTextDocument preserves newlines inside <pre>).
        if (line.startsWith(QLatin1String("```"))) {
            QString content;
            ++i;
            while (i < lines.size() && !lines.at(i).startsWith(QLatin1String("```"))) {
                if (!content.isEmpty()) content += QLatin1Char('\n');
                content += lines.at(i);
                ++i;
            }
            if (i < lines.size()) ++i; // consume the closing fence
            out += QStringLiteral(
                "<pre style=\"background-color: rgba(128,128,128,60); "
                "border-radius: 6px; font-family: monospace;\">%1</pre>").arg(content);
            lastWasPlain = false;
            continue;
        }

        // Blockquote: consecutive lines starting with the escaped "&gt; ".
        // The outer check matches the inner loop condition exactly, so the
        // loop always consumes at least one line and cannot stall.
        if (line.startsWith(QStringLiteral("&gt; ")) || line == QStringLiteral("&gt;")) {
            QString content;
            while (i < lines.size()
                   && (lines.at(i).startsWith(QStringLiteral("&gt; "))
                       || lines.at(i) == QStringLiteral("&gt;"))) {
                if (!content.isEmpty()) content += QStringLiteral("<br/>");
                if (lines.at(i) != QStringLiteral("&gt;")) {
                    content += lines.at(i).mid(5); // strip the "&gt; " prefix
                }
                ++i;
            }
            out += QStringLiteral(
                "<blockquote style=\"background-color: rgba(128,128,128,60); "
                "border-radius: 4px; margin-left: 6px;\">%1</blockquote>")
                .arg(formatInline(content));
            lastWasPlain = false;
            continue;
        }

        // Bullet list: consecutive "- " / "* " lines.
        if (line.startsWith(QStringLiteral("- ")) || line.startsWith(QStringLiteral("* "))) {
            QString items;
            while (i < lines.size()
                   && (lines.at(i).startsWith(QStringLiteral("- "))
                       || lines.at(i).startsWith(QStringLiteral("* ")))) {
                items += QStringLiteral("<li>%1</li>").arg(formatInline(lines.at(i).mid(2)));
                ++i;
            }
            out += QStringLiteral("<ul>%1</ul>").arg(items);
            lastWasPlain = false;
            continue;
        }

        // Plain line — joined with <br/> so multi-line text keeps its breaks.
        if (lastWasPlain && !out.isEmpty()) out += QStringLiteral("<br/>");
        out += formatInline(line);
        lastWasPlain = true;
        ++i;
    }
    return out;
}

} // namespace

QString TalkMessageFormatter::format(const QString &text, const QJsonObject &messageParameters)
{
    const auto accent = SouveraTheme::instance()->color(SouveraTheme::Color::Accent).name();

    // Step 1: pull {mention-*} / {file} placeholders out and remember their
    // trusted replacement chips. Unmatched placeholders stay literal text.
    QStringList chipHtml;
    QString work;
    qsizetype pos = 0;
    auto it = kPlaceholderRe.globalMatch(text);
    while (it.hasNext()) {
        const auto m = it.next();
        const auto key = m.captured(1);
        QString html;
        const auto param = messageParameters.value(key);
        if (param.isObject()) {
            const auto paramObj = param.toObject();
            auto name = paramObj.value(QStringLiteral("name")).toString();
            if (name.isEmpty()) name = paramObj.value(QStringLiteral("id")).toString();
            if (key.startsWith(QLatin1String("mention-"))) {
                // user / guest / call mentions render as @Name chips (web
                // parity). The name is escaped — display names can contain
                // markup characters.
                if (name.isEmpty()) name = QStringLiteral("?");
                const auto prefix = name.startsWith(QLatin1Char('@'))
                    ? QString() : QStringLiteral("@");
                html = QStringLiteral(
                    "<span style=\"font-weight:600; color:%1;\">%2%3</span>")
                    .arg(accent, prefix, name.toHtmlEscaped());
            } else if (key == QLatin1String("file")) {
                if (name.isEmpty()) name = QStringLiteral("Anhang");
                html = QStringLiteral(
                    "<span style=\"color:%1;\">\U0001F4CE %2</span>")
                    .arg(accent, name.toHtmlEscaped());
            }
        }
        if (!html.isEmpty()) {
            work += text.mid(pos, m.capturedStart() - pos);
            work += kChipSentinelBegin + QString::number(chipHtml.size()) + kChipSentinelEnd;
            chipHtml.append(html);
            pos = m.capturedEnd();
        }
    }
    work += text.mid(pos);

    // Step 2: escape everything that came from the user. From here on no
    // pass can turn message content into markup.
    const auto escaped = work.toHtmlEscaped();

    // Step 3 (markdown on the escaped text) and step 4 (linkify, inside the
    // inline pass), then the trusted chips re-enter.
    return restoreSentinels(formatBody(escaped), kChipSentinelRe, chipHtml);
}

} // namespace OCC
