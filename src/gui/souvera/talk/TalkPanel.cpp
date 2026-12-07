/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "TalkPanel.h"
#include "theme/SouveraMetrics.h"
#include "EmojiPicker.h"
#include "CallWindow.h"
#include "TalkSignalingClient.h"
#include "theme/SouveraTheme.h"
#include "TalkConversationModel.h"
#include "TalkOcsApi.h"
#include "TalkMessageFormatter.h"
#include "TalkMessageWidget.h"
#include "IncomingCallDialog.h"
#include "net/SouveraAccountGate.h"
#include "notifications/NotificationService.h"
#include "settings/MediaDeviceSettings.h"
#include "pushnotifications.h"
#include "systray.h"

#include "account.h"
#include "accountstate.h"

#include <QAudioSink>
#include <QDateTime>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLocale>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QScreen>
#include <QStyledItemDelegate>
#include <QStyle>
#include <QStyleOption>
#include <QLabel>
#include <QLoggingCategory>
#include <QPushButton>
#include <QScrollBar>
#include <QSystemTrayIcon>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

Q_LOGGING_CATEGORY(lcTalkPanel, "souvera.talk.panel")

namespace OCC {

namespace Metrics = Sou::Metrics;

namespace {

constexpr int PlainPageLimit = 50;   //!< matches the plain refetch limit in TalkOcsApi
constexpr int MaxRenderedMessages = 150;
constexpr int ConvPollIntervalMs = 30 * 1000;
constexpr int ConvPollUrgentIntervalMs = 10 * 1000;
constexpr int StartPageRecentCount = 5; //!< "Zuletzt aktiv" row count

/** Chat message id as qint64 (JSON numbers arrive as double). */
qint64 messageIdOf(const QJsonObject &msg)
{
    return static_cast<qint64>(msg.value(QStringLiteral("id")).toDouble());
}

/** One-line plain preview of a message with {placeholders} substituted. */
QString plainSnippetOf(const QJsonObject &msg)
{
    auto text = msg.value(QStringLiteral("message")).toString();
    const auto params = msg.value(QStringLiteral("messageParameters")).toObject();
    const auto keys = params.keys();
    for (const auto &key : keys) {
        const auto param = params.value(key);
        const auto replacement = param.isObject()
            ? param.toObject().value(QStringLiteral("name")).toString()
            : param.toVariant().toString();
        if (!replacement.isEmpty()) {
            text.replace(QLatin1Char('{') + key + QLatin1Char('}'), replacement);
        }
    }
    text.replace(QLatin1Char('\n'), QLatin1Char(' '));
    return text.size() > 60 ? text.left(60) + QStringLiteral("\u2026") : text;
}

/**
 * @brief Resolves a message's replyTo reference against the rendered batch.
 *
 * @param parentsById Messages of the rendered batch keyed by id.
 * @param author Receives the quoted message's author display name.
 * @param snippet Receives a one-line plain preview of the quoted message.
 * @return false when the message carries no replyTo or the quoted message
 *         is not available (neither embedded nor in the batch).
 */
bool resolveReplyContext(const QJsonObject &msg, const QHash<qint64, QJsonObject> &parentsById,
                         QString *author, QString *snippet)
{
    const auto replyToVal = msg.value(QStringLiteral("replyTo"));
    qint64 replyId = 0;
    QJsonObject direct;
    if (replyToVal.isDouble()) {
        replyId = static_cast<qint64>(replyToVal.toDouble());
    } else if (replyToVal.isObject()) {
        direct = replyToVal.toObject();
        replyId = static_cast<qint64>(direct.value(QStringLiteral("id")).toDouble());
    }
    if (replyId <= 0) return false;

    QJsonObject parent;
    if (!direct.isEmpty() && !direct.value(QStringLiteral("message")).toString().isEmpty()) {
        // The server embedded the quoted message directly.
        parent = direct;
    } else {
        const auto it = parentsById.constFind(replyId);
        if (it == parentsById.constEnd()) return false; // not in the batch
        parent = it.value();
    }

    *author = parent.value(QStringLiteral("actorDisplayName")).toString();
    if (author->isEmpty()) *author = parent.value(QStringLiteral("actorId")).toString();
    *snippet = plainSnippetOf(parent);
    return true;
}

/** WhatsApp-style relative time ("gerade eben", "vor 5 Min.", "HH:mm"). */
QString relativeTimeLabel(qint64 epochSecs)
{
    if (epochSecs <= 0) return QString();
    const auto dt = QDateTime::fromSecsSinceEpoch(epochSecs);
    const auto secs = dt.secsTo(QDateTime::currentDateTime());
    if (secs < 60) return QStringLiteral("gerade eben");
    if (secs < 3600) return QStringLiteral("vor %1 Min.").arg(secs / 60);
    const auto now = QDateTime::currentDateTime();
    if (dt.date() == now.date()) return dt.toString(QStringLiteral("HH:mm"));
    if (dt.date() == now.date().addDays(-1)) return QStringLiteral("Gestern");
    return dt.toString(QStringLiteral("dd.MM."));
}

/** Centered small-caps chat divider text ("Heute", "Gestern", "12. Mai"). */
QString dateSeparatorLabel(const QDate &date)
{
    const auto today = QDate::currentDate();
    if (date == today) return QStringLiteral("Heute");
    if (date == today.addDays(-1)) return QStringLiteral("Gestern");
    return QLocale(QLocale::German).toString(date, QStringLiteral("d. MMMM yyyy"));
}

/** Centered, muted, uppercase divider — date separators and the unread
 *  divider share this look. */
QLabel *makeChatDivider(const QString &text, QWidget *parent)
{
    auto *label = new QLabel(text.toUpper(), parent);
    label->setObjectName(QStringLiteral("PanelPlaceholder"));
    label->setAlignment(Qt::AlignCenter);
    label->setStyleSheet(QStringLiteral(
        "font-size: 10px; color: %1; padding: 2px 0;")
        .arg(SouveraTheme::instance()->color(SouveraTheme::Color::TextMuted).name()));
    return label;
}

// Chat start page (empty state) ----------------------------------------------

/**
 * @brief One clickable row of the start page's "Zuletzt aktiv" list.
 *
 * Avatar initial, conversation name, relative last-activity time and an
 * unread chip; a click invokes @p onClick with the conversation's token.
 */
class RecentConversationRow : public QWidget
{
public:
    RecentConversationRow(const QString &token, const QString &name,
                          const QString &initial, const QString &timeText,
                          int unread,
                          std::function<void(const QString &)> onClick,
                          QWidget *parent = nullptr)
        : QWidget(parent)
        , _token(token)
        , _onClick(std::move(onClick))
    {
        setAttribute(Qt::WA_StyledBackground, true);
        setCursor(Qt::PointingHandCursor);
        setToolTip(QStringLiteral("%1 \u00F6ffnen").arg(name));
        auto *layout = new QHBoxLayout(this);
        layout->setContentsMargins(10, 6, 10, 6);
        layout->setSpacing(10);

        const auto hue = qHash(name) % 360;
        QPixmap avatar(36, 36);
        avatar.fill(Qt::transparent);
        {
            QPainter p(&avatar);
            p.setRenderHint(QPainter::Antialiasing);
            p.setBrush(QColor::fromHsl(hue, 120, 110));
            p.setPen(Qt::NoPen);
            p.drawEllipse(0, 0, 36, 36);
            p.setPen(Qt::white);
            auto font = p.font();
            font.setPixelSize(15);
            font.setBold(true);
            p.setFont(font);
            p.drawText(QRect(0, 0, 36, 36), Qt::AlignCenter, initial);
        }
        auto *avatarLabel = new QLabel(this);
        avatarLabel->setPixmap(avatar);
        avatarLabel->setFixedSize(36, 36);
        layout->addWidget(avatarLabel);

        auto *nameLabel = new QLabel(name, this);
        // Remote data — plain text only.
        nameLabel->setTextFormat(Qt::PlainText);
        auto nameFont = font();
        nameFont.setBold(true);
        nameLabel->setFont(nameFont);
        layout->addWidget(nameLabel, 1);

        auto *timeLabel = new QLabel(timeText, this);
        timeLabel->setTextFormat(Qt::PlainText);
        timeLabel->setStyleSheet(QStringLiteral("color: %1; font-size: 11px;")
            .arg(SouveraTheme::instance()->color(SouveraTheme::Color::TextMuted).name()));
        layout->addWidget(timeLabel);

        if (unread > 0) {
            auto *chip = new QLabel(this);
            const auto chipText = unread > 99 ? QStringLiteral("99+") : QString::number(unread);
            chip->setText(chipText);
            chip->setAlignment(Qt::AlignCenter);
            chip->setFixedWidth(qMax(24, QFontMetrics(chip->font()).horizontalAdvance(chipText) + 14));
            chip->setStyleSheet(QStringLiteral(
                "background-color: %1; color: %2; border-radius: 10px;"
                "font-size: 10px; font-weight: bold; padding: 2px 5px;")
                .arg(SouveraTheme::instance()->color(SouveraTheme::Color::Accent).name(),
                     SouveraTheme::instance()->color(SouveraTheme::Color::OnAccent).name()));
            layout->addWidget(chip);
        }
    }

protected:
    void mousePressEvent(QMouseEvent *event) override
    {
        QWidget::mousePressEvent(event);
        if (event->button() == Qt::LeftButton && _onClick) {
            _onClick(_token);
        }
    }

    void paintEvent(QPaintEvent *event) override
    {
        // WA_StyledBackground drives the hover/background QSS painting.
        Q_UNUSED(event);
        QStyleOption opt;
        opt.initFrom(this);
        auto p = QPainter(this);
        style()->drawPrimitive(QStyle::PE_Widget, &opt, &p, this);
    }

private:
    QString _token;
    std::function<void(const QString &)> _onClick;
};

// Two-tone new-message chime (880 Hz → 1320 Hz, ~150 ms total) — the audio
// counterpart of the tray notification. Fed in small chunks like the call
// ring tone so writes never block the UI thread.
constexpr int PingSampleRate = 48000;
constexpr int PingChunkMs = 50;
constexpr int PingChunks = 3; //!< 3 × 50 ms = 150 ms (two tones + silence)

constexpr double kTwoPi = 6.28318530717958647692;

/** Next PingChunkMs slice of the chime; chunkIndex >= 2 yields silence. */
QByteArray makePingChunk(int chunkIndex)
{
    const int samples = PingSampleRate * PingChunkMs / 1000;
    QByteArray data;
    data.resize(samples * 2);
    auto *out = reinterpret_cast<qint16 *>(data.data());
    const double hz = chunkIndex == 0 ? 880.0 : 1320.0;
    const qint64 toneSamples = qint64(PingSampleRate) / 10; // both tones: 100 ms
    const qint64 fadeIn = qint64(PingSampleRate) / 200;     // 5 ms click-free edges
    for (int i = 0; i < samples; ++i) {
        if (chunkIndex >= 2) {
            out[i] = 0;
            continue;
        }
        const qint64 phase = qint64(chunkIndex) * samples + i;
        auto gain = 1.0;
        if (phase < fadeIn) gain = double(phase) / fadeIn;
        if (phase > toneSamples - fadeIn) {
            gain = qMin(gain, double(toneSamples - phase) / fadeIn);
        }
        out[i] = qint16(qSin(kTwoPi * hz * phase / PingSampleRate) * 0.12 * gain * 32767.0);
    }
    return data;
}

/** Plays the new-message chime on the configured output device; the sink
 *  frees itself once the buffered audio has drained. */
void playNewMessagePing(QObject *parent)
{
    QAudioFormat format;
    format.setSampleRate(PingSampleRate);
    format.setChannelCount(1);
    format.setSampleFormat(QAudioFormat::Int16);
    auto *sink = new QAudioSink(MediaDeviceSettings::outputDevice(), format, parent);
    auto *io = sink->start();
    if (!io) {
        qCWarning(lcTalkPanel) << "New-message chime could not start";
        sink->deleteLater();
        return;
    }
    auto *chunkTimer = new QTimer(sink);
    QObject::connect(chunkTimer, &QTimer::timeout, sink,
        [io, sink, chunkTimer, chunk = 0]() mutable {
            if (chunk >= PingChunks) {
                chunkTimer->stop();
                chunkTimer->deleteLater();
                // Let the buffered audio drain, then release the device.
                QTimer::singleShot(100, sink, [sink]() {
                    sink->stop();
                    sink->deleteLater();
                });
                return;
            }
            io->write(makePingChunk(chunk));
            ++chunk;
        });
    chunkTimer->start(PingChunkMs);
    // Safety net in case the drain callback never fires.
    QTimer::singleShot(1000, sink, [sink]() {
        sink->stop();
        sink->deleteLater();
    });
}

// Conversation list delegate (WhatsApp-style rows) ----------------------------

class ConversationDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter *painter, const QStyleOptionViewItem &option,
               const QModelIndex &index) const override
    {
        if (!index.isValid()) return;
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);

        const auto &rect = option.rect;

        const auto *theme = SouveraTheme::instance();
        const auto isDark = theme->theme() == SouveraTheme::Theme::Dark;

        if (option.state & QStyle::State_Selected) {
            auto accent = theme->color(SouveraTheme::Color::Accent);
            accent.setAlpha(isDark ? 40 : 30);
            painter->fillRect(rect, accent);
        } else if (option.state & QStyle::State_MouseOver) {
            auto overlay = isDark ? QColor(255, 255, 255) : QColor(0, 0, 0);
            overlay.setAlpha(isDark ? 10 : 8);
            painter->fillRect(rect, overlay);
        }

        const auto name = index.data(TalkConversationModel::DisplayNameRole).toString();
        const auto lastMessage = index.data(TalkConversationModel::LastMessageRole).toString();
        const auto ts = index.data(TalkConversationModel::LastTimestampRole).toLongLong();
        const auto unread = index.data(TalkConversationModel::UnreadCountRole).toInt(0);
        const auto isUnread = index.data(TalkConversationModel::IsUnreadRole).toBool();
        const auto isGroup = index.data(TalkConversationModel::IsGroupRole).toBool();
        const auto initial = index.data(TalkConversationModel::AvatarInitialRole).toString();
        const auto hasCall = index.data(TalkConversationModel::HasCallRole).toBool();

        // Avatar circle
        const auto avatarCx = rect.left() + 10 + 20;
        const auto avatarCy = rect.top() + rect.height() / 2;
        const auto hue = qHash(name) % 360;
        painter->setPen(Qt::NoPen);
        painter->setBrush(QColor::fromHsl(hue, 120, 110));
        painter->drawEllipse(QPoint(avatarCx, avatarCy), 20, 20);
        painter->setPen(Qt::white);
        QFont avatarFont = option.font;
        avatarFont.setPixelSize(13);
        avatarFont.setBold(true);
        painter->setFont(avatarFont);
        painter->drawText(QRect(avatarCx - 20, avatarCy - 20, 40, 40), Qt::AlignCenter, initial);

        // Name
        const auto textX = avatarCx + 30;
        QFont nameFont = option.font;
        nameFont.setBold(isUnread);
        const auto nameFm = QFontMetrics(nameFont);
        auto timeStr = QString();
        if (ts > 0) {
            const auto dt = QDateTime::fromSecsSinceEpoch(ts);
            timeStr = dt.date() == QDate::currentDate()
                ? dt.toString(QStringLiteral("HH:mm"))
                : dt.toString(QStringLiteral("dd.MM."));
        }
        // Stylesheet-driven fonts may carry a pixel size (point size invalid
        // — scaling it would log warnings); fall back to pixel scaling.
        QFont timeFont = option.font;
        if (timeFont.pointSizeF() > 0) {
            timeFont.setPointSizeF(timeFont.pointSizeF() * 0.8);
        } else {
            timeFont.setPixelSize(qMax(9, timeFont.pixelSize() * 8 / 10));
        }
        const auto timeFm = QFontMetrics(timeFont);
        const auto timeX = rect.right() - 10 - (timeStr.isEmpty() ? 0 : timeFm.horizontalAdvance(timeStr));

        // Name — tinted with a call dot while a call runs in this room
        // (web parity: the running call is visible without opening the room).
        const auto nameSpace = timeX - textX - 8 - (hasCall ? 16 : 0);
        const auto elidedName = nameFm.elidedText(name, Qt::ElideRight, nameSpace);
        painter->setFont(nameFont);
        painter->setPen(hasCall ? theme->color(SouveraTheme::Color::Success)
                                : theme->color(SouveraTheme::Color::TextPrimary));
        painter->drawText(QPoint(textX, rect.top() + 12 + nameFm.ascent()), elidedName);
        if (hasCall) {
            painter->setPen(Qt::NoPen);
            painter->setBrush(theme->color(SouveraTheme::Color::Success));
            const auto dotCx = textX + nameFm.horizontalAdvance(elidedName) + 6;
            const auto dotCy = rect.top() + 12 + nameFm.height() / 2;
            painter->drawEllipse(QPoint(dotCx, dotCy), 5, 5);
        }

        // Time
        if (!timeStr.isEmpty()) {
            painter->setFont(timeFont);
            painter->setPen(unread > 0 ? theme->color(SouveraTheme::Color::Accent)
                                       : theme->color(SouveraTheme::Color::TextMuted));
            painter->drawText(QPoint(timeX, rect.top() + 12 + timeFm.ascent()), timeStr);
        }

        // Last message
        QFont msgFont = option.font;
        if (msgFont.pointSizeF() > 0) {
            msgFont.setPointSizeF(msgFont.pointSizeF() * 0.9);
        } else {
            msgFont.setPixelSize(qMax(10, msgFont.pixelSize() * 9 / 10));
        }
        const auto msgFm = QFontMetrics(msgFont);
        painter->setFont(msgFont);
        painter->setPen(theme->color(SouveraTheme::Color::TextSecondary));
        const auto badgeSpace = unread > 0 ? 40 : 0;
        painter->drawText(QPoint(textX, rect.top() + 14 + nameFm.height() + msgFm.ascent()),
                          msgFm.elidedText(lastMessage, Qt::ElideRight,
                                           timeX - textX - 12 - badgeSpace));

        // Unread badge
        if (unread > 0) {
            painter->setPen(Qt::NoPen);
            painter->setBrush(theme->color(SouveraTheme::Color::Accent));
            const auto badgeText = unread > 99 ? QStringLiteral("99+") : QString::number(unread);
            QFont badgeFont = option.font;
            badgeFont.setPixelSize(10);
            badgeFont.setBold(true);
            const auto bfm = QFontMetrics(badgeFont);
            const auto badgeWidth = qMax(bfm.horizontalAdvance(badgeText) + 12, 22);
            painter->drawRoundedRect(QRect(timeX - badgeWidth - 6, rect.bottom() - 26,
                                           badgeWidth, 18), 9, 9);
            painter->setPen(Qt::white);
            painter->setFont(badgeFont);
            painter->drawText(QRect(timeX - badgeWidth - 6, rect.bottom() - 26,
                                    badgeWidth, 18), Qt::AlignCenter, badgeText);
        }

        // Group icon hint next to the name
        if (isGroup) {
            painter->setPen(theme->color(SouveraTheme::Color::TextMuted));
            painter->setFont(timeFont);
            painter->drawText(QPoint(rect.left() + 2, rect.top() + 8),
                              QStringLiteral(""));
        }

        painter->restore();
    }

    [[nodiscard]] QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &) const override
    {
        return QSize(option.rect.width(), 64);
    }
};

} // namespace

TalkPanel::TalkPanel(QWidget *parent)
    : QWidget(parent)
{
    _ocsApi = new TalkOcsApi(this);
    _signaling = new TalkSignalingClient(this);
    _conversationModel = new TalkConversationModel(this);

    setupUi();

    _pollTimer = new QTimer(this);
    _pollTimer->setInterval(5000);
    connect(_pollTimer, &QTimer::timeout, this, &TalkPanel::pollMessages);

    // Background conversation poll: feeds the unread badge, OS notifications
    // and fast incoming-call detection — independent of panel visibility.
    _convPollTimer = new QTimer(this);
    _convPollTimer->setInterval(ConvPollIntervalMs);
    connect(_convPollTimer, &QTimer::timeout, this, &TalkPanel::pollConversations);

    // Self-re-arming long-poll chain: after a hard failure the chain waits
    // (exponential backoff) before re-arming; on success it re-arms at once.
    _longPollBackoffTimer = new QTimer(this);
    _longPollBackoffTimer->setSingleShot(true);
    connect(_longPollBackoffTimer, &QTimer::timeout, this, &TalkPanel::armLongPoll);

    connect(_ocsApi, &TalkOcsApi::conversationsReceived,
            this, &TalkPanel::onConversationsReceived);
    connect(_ocsApi, &TalkOcsApi::longPollCompleted,
            this, &TalkPanel::onLongPollCompleted);
    connect(_ocsApi, &TalkOcsApi::longPollFailed,
            this, &TalkPanel::onLongPollFailed);
    connect(_ocsApi, &TalkOcsApi::callLeft, this, [this](const QString &token) {
        // The call window may still be on screen showing "Ended" — the call
        // itself is over, so incoming calls for this room may ring again.
        if (token == _callWindowToken) {
            _callWindowToken.clear();
        }
    });
    connect(SouveraTheme::instance(), &SouveraTheme::themeChanged,
            _conversationList, [this]() { _conversationList->viewport()->update(); });
    connect(_ocsApi, &TalkOcsApi::selfUserReceived, this, [this](const QString &userId) {
        if (!userId.isEmpty() && userId != _currentUserId) {
            qCInfo(lcTalkPanel) << "Own Talk actor id:" << userId;
            _currentUserId = userId;
        }
    });
    connect(_ocsApi, &TalkOcsApi::messagesReceived,
            this, &TalkPanel::onMessagesReceived);
    connect(_ocsApi, &TalkOcsApi::messageSent,
            this, [this](const QString &token) {
        if (token == _currentToken) {
            // Server confirmed: the draft can go now — but only if the user
            // has not typed on top of it while the send was in flight
            // (typed-during-send race). The reply quote was consumed by the
            // sent message either way.
            if (_messageInput->toPlainText().trimmed() == _pendingSentText) {
                _messageInput->clear();
            }
            _pendingSentText.clear();
            cancelReply();
            _lastKnownId = 0;
            _ocsApi->fetchMessages(_currentToken);
        }
    });
    connect(_ocsApi, &TalkOcsApi::readMarkerUpdated, this, [this](const QString &token) {
        // The server accepted the read cursor — refresh the conversations
        // so the unread badge and the unread divider follow.
        if (token == _currentToken) {
            _ocsApi->fetchConversations();
        }
    });
    connect(_ocsApi, &TalkOcsApi::markReadFailed, this, [this](const QString &token) {
        // The server rejected the read cursor — drop the per-room throttle
        // entry so the next poll cycle retries it instead of the room never
        // reaching a cleared unread state.
        qCInfo(lcTalkPanel) << "Read marker rejected, will retry:" << token;
        _lastMarkReadByToken.remove(token);
    });
    const auto restorePaperclip = [this]() {
        _uploadBusy = false;
        _attachBtn->setEnabled(true);
        _attachBtn->setText(QStringLiteral("\U0001F4CE"));
        _attachBtn->setToolTip(QStringLiteral("Datei senden"));
    };
    connect(_ocsApi, &TalkOcsApi::fileSharedToRoom, this,
            [this, restorePaperclip](const QString &token) {
        if (token == _currentToken) {
            // Show the new attachment card without waiting for the next poll.
            _ocsApi->fetchMessages(token);
        }
        restorePaperclip();
        processNextUpload();
    });
    connect(_ocsApi, &TalkOcsApi::fileShareFailed, this,
            [this, restorePaperclip](const QString &token, const QString &message) {
        qCWarning(lcTalkPanel) << "Attachment share failed for" << token;
        restorePaperclip();
        if (isVisible()) {
            QMessageBox::warning(this,
                QStringLiteral("Datei senden fehlgeschlagen"), message);
        }
        processNextUpload();
    });
    connect(SouveraTheme::instance(), &SouveraTheme::themeChanged,
            this, [this]() { updateStartPage(); });
    connect(_ocsApi, &TalkOcsApi::messageDeleteFailed, this,
            [this](const QString &token, qint64 messageId) {
        if (token != _currentToken) return;
        // The server rejected the delete: stop filtering the id so the next
        // refetch renders the message again (undo the optimistic removal).
        _pendingDeletedIds.remove(messageId);
        _ocsApi->fetchMessages(_currentToken);
    });
    // The formatted-HTML cache holds theme colors — drop it on a theme
    // switch so bubbles re-render with the new palette.
    connect(SouveraTheme::instance(), &SouveraTheme::themeChanged,
            this, [this]() { TalkMessageFormatter::clearCache(); });
    connect(_ocsApi, &TalkOcsApi::apiError, this, [this](const QString &message) {
        // Timeouts of background polls are transient noise — log only.
        if (message.contains(QStringLiteral("timed out"))
            || message.contains(QStringLiteral("Operation canceled"))) {
            qCWarning(lcTalkPanel) << "Transient Talk API failure:" << message;
            return;
        }
        // A failed send restores the draft so nothing typed is lost.
        if (!_pendingSentText.isEmpty() && _messageInput->toPlainText().trimmed().isEmpty()) {
            _messageInput->setPlainText(_pendingSentText);
            _messageInput->moveCursor(QTextCursor::End);
        }
        _pendingSentText.clear();
        setApiStatus(message, true);
    });
}

void TalkPanel::setAccountState(AccountState *state)
{
    if (state == _accountState) return;
    if (_callWindow) {
        // An account switch must not leave a call window bound to the old
        // account's call: close() runs the clean leave/cleanup flow.
        _callWindow->close();
    }
    _accountState = state;
    _ocsApi->setAccountState(state);
    wirePushNotifications();
    if (_pollTimer) _pollTimer->stop();
    if (_convPollTimer) _convPollTimer->stop();
    if (_longPollBackoffTimer) _longPollBackoffTimer->stop();
    // A long-poll still in flight belongs to the previous account: bump the
    // generation so its late completion is ignored instead of freeing the
    // slot of the NEXT account's chain (which would arm a second chain).
    ++_longPollGeneration;
    _longPollInFlight = false;
    _longPollBackoffMs = 0;
    _longPollToken.clear();
    // Drop every trace of the previous account: pending room, pagination
    // cursor and the rendered chat history would otherwise leak into the
    // next account's view (and poll a foreign token against the new API).
    _currentToken.clear();
    _lastKnownId = 0;
    _renderedMessages = QJsonArray();
    _pendingDeletedIds.clear();
    _lastMarkReadByToken.clear();
    TalkMessageFormatter::clearCache();
    _lastUnreadByToken.clear();
    _lastCallStartByToken.clear();
    _convBaselineDone = false;
    _convPollUrgent = false;
    if (_convPollTimer) {
        _convPollTimer->setInterval(ConvPollIntervalMs);
    }
    _pendingUploads.clear();
    _uploadBusy = false;
    _startPageSignature.clear();
    updateStartPage();
    updateStartPageVisibility();
    emit unreadMessagesChanged(0);
    cancelReply();
    _pendingOpenToken.clear();
    if (_callJoinedConn) QObject::disconnect(_callJoinedConn);
    if (_roomJoinedConn) QObject::disconnect(_roomJoinedConn);
    _conversationModel->clear();
    rebuildChatArea(QJsonArray());
    if (state && state->account()) {
        _currentUserId = state->account()->davUser();
        setApiStatus(QStringLiteral("Lade Chats\u2026"));
        // Wait for the keychain fetch: requests fired with empty credentials
        // never complete.
        Sou::whenCredentialsReady(state, this, [this, state]() {
            if (state != _accountState) return;
            _ocsApi->fetchSelfUser();
            // First fetch also builds the silent notification baseline; the
            // 30s poll then keeps badge, notifications and call detection
            // current while the panel may be hidden.
            _ocsApi->fetchConversations();
            _convPollTimer->start();
        });
    } else {
        _currentUserId.clear();
        setApiStatus(QStringLiteral("Kein Konto verbunden."), true);
    }
}

void TalkPanel::setupUi()
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    auto *toolbar = new QWidget(this);
    toolbar->setObjectName(QStringLiteral("PanelToolbar"));
    auto *toolbarLayout = new QHBoxLayout(toolbar);
    toolbarLayout->setContentsMargins(Metrics::CardMargin, Metrics::SpacingS, Metrics::CardMargin, Metrics::SpacingS);

    auto *title = new QLabel(QStringLiteral("Link"), toolbar);
    title->setObjectName(QStringLiteral("PanelTitle"));
    toolbarLayout->addWidget(title);
    toolbarLayout->addStretch();

    auto *refreshBtn = new QPushButton(QStringLiteral("Aktualisieren"), toolbar);
    refreshBtn->setObjectName(QStringLiteral("PanelSecondaryBtn"));
    connect(refreshBtn, &QPushButton::clicked, this, [this]() {
        _ocsApi->fetchConversations();
        if (!_currentToken.isEmpty()) {
            _lastKnownId = 0;
            _ocsApi->fetchMessages(_currentToken);
        }
    });
    toolbarLayout->addWidget(refreshBtn);

    layout->addWidget(toolbar);

    _splitter = new QSplitter(Qt::Horizontal, this);

    // ---- Conversation list (WhatsApp style) ----
    auto *conversationPanel = new QWidget(_splitter);
    conversationPanel->setObjectName(QStringLiteral("MailFolderPanel"));
    auto *conversationLayout = new QVBoxLayout(conversationPanel);
    conversationLayout->setContentsMargins(0, 0, 0, 0);
    conversationLayout->setSpacing(0);

    _conversationList = new QListView(conversationPanel);
    _conversationList->setObjectName(QStringLiteral("RemoteFilesView"));
    _conversationList->setModel(_conversationModel);
    _conversationList->setFixedWidth(280);
    _conversationList->setEditTriggers(QAbstractItemView::NoEditTriggers);
    _conversationList->setSelectionMode(QAbstractItemView::SingleSelection);
    _conversationList->setMouseTracking(true);
    _conversationList->setItemDelegate(new ConversationDelegate(_conversationList));
    conversationLayout->addWidget(_conversationList);
    _splitter->addWidget(conversationPanel);

    // ---- Chat area (header + bubbles + composer) ----
    auto *chatWidget = new QWidget(_splitter);
    auto *chatLayout = new QVBoxLayout(chatWidget);
    chatLayout->setContentsMargins(0, 0, 0, 0);
    chatLayout->setSpacing(0);

    auto *chatHeader = new QWidget(chatWidget);
    chatHeader->setObjectName(QStringLiteral("MailToolbar"));
    auto *chatHeaderLayout = new QHBoxLayout(chatHeader);
    chatHeaderLayout->setContentsMargins(Metrics::CardMargin, Metrics::SpacingS, Metrics::CardMargin, Metrics::SpacingS);
    _chatHeaderLabel = new QLabel(QStringLiteral("W\u00E4hle einen Chat"), chatHeader);
    _chatHeaderLabel->setObjectName(QStringLiteral("PanelTitle"));
    // Display names are remote data — never let them become rich text.
    _chatHeaderLabel->setTextFormat(Qt::PlainText);
    chatHeaderLayout->addWidget(_chatHeaderLabel);
    chatHeaderLayout->addStretch();

    // Call controls live in the header (web parity): compact icon-style
    // buttons right of the room name.
    _callBtn = new QPushButton(chatHeader);
    _callBtn->setObjectName(QStringLiteral("PanelSecondaryBtn"));
    _callBtn->setFixedHeight(34);
    _callBtn->setIconSize(QSize(18, 18));
    _callBtn->setToolTip(QStringLiteral("Anruf starten"));
    chatHeaderLayout->addWidget(_callBtn);
    _callMuteBtn = new QPushButton(chatHeader);
    _callMuteBtn->setObjectName(QStringLiteral("PanelSecondaryBtn"));
    _callMuteBtn->setFixedSize(34, 34);
    _callMuteBtn->setIconSize(QSize(18, 18));
    _callMuteBtn->setIcon(SouveraTheme::instance()->icon(
        QStringLiteral("mic-off"), SouveraTheme::Color::TextPrimary));
    _callMuteBtn->setToolTip(QStringLiteral("Stumm beitreten (Mikrofon aus)"));
    chatHeaderLayout->addWidget(_callMuteBtn);
    chatLayout->addWidget(chatHeader);

    // Chat start page — shown instead of the history while no room is open.
    _startPage = new QWidget(chatWidget);
    auto *startLayout = new QVBoxLayout(_startPage);
    startLayout->setContentsMargins(24, 16, 24, 16);
    startLayout->setSpacing(6);
    startLayout->addStretch(2);

    auto *brandIcon = new QLabel(_startPage);
    brandIcon->setPixmap(SouveraTheme::instance()->pixmap(
        QStringLiteral("chat"), SouveraTheme::Color::Accent, 96));
    brandIcon->setAlignment(Qt::AlignCenter);
    startLayout->addWidget(brandIcon, 0, Qt::AlignHCenter);

    auto *welcomeLabel = new QLabel(QStringLiteral("Willkommen bei Link"), _startPage);
    welcomeLabel->setObjectName(QStringLiteral("PanelTitle"));
    welcomeLabel->setAlignment(Qt::AlignCenter);
    // Stylesheet-driven fonts may carry a pixel size (invalid point size) —
    // scale only when a point size exists, otherwise bump via pixel size.
    auto welcomeFont = welcomeLabel->font();
    if (welcomeFont.pointSizeF() > 0) {
        welcomeFont.setPointSizeF(welcomeFont.pointSizeF() * 1.6);
    } else {
        welcomeFont.setPixelSize(qMax(22, welcomeFont.pixelSize() * 2));
    }
    welcomeFont.setBold(true);
    welcomeLabel->setFont(welcomeFont);
    startLayout->addWidget(welcomeLabel);

    const auto hintTexts = {
        QStringLiteral("W\u00E4hle links ein Gespr\u00E4ch aus"),
        QStringLiteral("Neue Nachrichten erscheinen sofort"),
        QStringLiteral("Tippe #Label oder @Name im Chat"),
    };
    for (const auto &hint : hintTexts) {
        auto *hintLabel = new QLabel(hint, _startPage);
        hintLabel->setAlignment(Qt::AlignCenter);
        hintLabel->setStyleSheet(QStringLiteral("color: %1; font-size: 12px;")
            .arg(SouveraTheme::instance()->color(SouveraTheme::Color::TextMuted).name()));
        startLayout->addWidget(hintLabel);
    }

    startLayout->addStretch(3);

    auto *recentTitle = new QLabel(QStringLiteral("Zuletzt aktiv"), _startPage);
    recentTitle->setAlignment(Qt::AlignCenter);
    auto recentTitleFont = recentTitle->font();
    if (recentTitleFont.pointSizeF() > 0) {
        recentTitleFont.setPointSizeF(recentTitleFont.pointSizeF() * 0.95);
    }
    recentTitleFont.setBold(true);
    recentTitle->setFont(recentTitleFont);
    recentTitle->setStyleSheet(QStringLiteral("color: %1;")
        .arg(SouveraTheme::instance()->color(SouveraTheme::Color::TextSecondary).name()));
    startLayout->addWidget(recentTitle);

    // Card that hosts the recent-conversation rows; updateStartPage() fills it.
    _startRecentHost = new QWidget(_startPage);
    _startRecentHost->setFixedWidth(420);
    auto *recentHostLayout = new QVBoxLayout(_startRecentHost);
    recentHostLayout->setContentsMargins(0, 0, 0, 0);
    recentHostLayout->setSpacing(0);
    startLayout->addWidget(_startRecentHost, 0, Qt::AlignHCenter);
    startLayout->addStretch(4);

    _startPage->setVisible(false);
    chatLayout->addWidget(_startPage, 1);

    _chatScroll = new QScrollArea(chatWidget);
    _chatScroll->setObjectName(QStringLiteral("TalkChatArea"));
    _chatScroll->setWidgetResizable(true);
    _chatScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    _chatContainer = new QWidget(_chatScroll);
    auto *containerLayout = new QVBoxLayout(_chatContainer);
    containerLayout->setContentsMargins(8, 8, 8, 8);
    containerLayout->setSpacing(4);
    containerLayout->addStretch();

    _chatScroll->setWidget(_chatContainer);
    chatLayout->addWidget(_chatScroll, 1);

    // Reply quote bar — shown in reply mode, carries the message being
    // answered; sending then includes the replyTo id.
    _replyBar = new QWidget(chatWidget);
    _replyBar->setObjectName(QStringLiteral("TalkReplyBar"));
    auto *replyLayout = new QHBoxLayout(_replyBar);
    replyLayout->setContentsMargins(12, 4, 12, 4);
    replyLayout->setSpacing(6);
    _replyLabel = new QLabel(_replyBar);
    _replyLabel->setWordWrap(true);
    // Author and snippet are remote data — never let them become rich text.
    _replyLabel->setTextFormat(Qt::PlainText);
    replyLayout->addWidget(_replyLabel, 1);
    auto *cancelReplyBtn = new QPushButton(QStringLiteral("\u2715"), _replyBar);
    cancelReplyBtn->setObjectName(QStringLiteral("PanelSecondaryBtn"));
    cancelReplyBtn->setFixedSize(24, 24);
    cancelReplyBtn->setToolTip(QStringLiteral("Antwort abbrechen"));
    connect(cancelReplyBtn, &QPushButton::clicked, this, &TalkPanel::cancelReply);
    replyLayout->addWidget(cancelReplyBtn);
    _replyBar->setStyleSheet(QStringLiteral(
        "background-color: %1; border-top: 1px solid %2;")
        .arg(SouveraTheme::instance()->color(SouveraTheme::Color::Surface).name(),
             SouveraTheme::instance()->color(SouveraTheme::Color::Border).name()));
    _replyBar->setVisible(false);
    chatLayout->addWidget(_replyBar);

    auto *inputBar = new QWidget(chatWidget);
    inputBar->setObjectName(QStringLiteral("PanelToolbar"));
    _inputBar = inputBar;
    auto *inputLayout = new QHBoxLayout(inputBar);
    inputLayout->setContentsMargins(12, 8, 12, 8);

    // Paperclip — pick files and share them into the open room. Drag&drop
    // onto the chat area goes through the same queue.
    _attachBtn = new QPushButton(QStringLiteral("\U0001F4CE"), inputBar);
    _attachBtn->setObjectName(QStringLiteral("PanelSecondaryBtn"));
    _attachBtn->setFixedSize(44, 44);
    _attachBtn->setToolTip(QStringLiteral("Datei senden"));
    inputLayout->addWidget(_attachBtn);
    connect(_attachBtn, &QPushButton::clicked, this, [this]() {
        if (_currentToken.isEmpty()) return;
        const auto files = QFileDialog::getOpenFileNames(this,
            QStringLiteral("Datei zum Senden ausw\u00E4hlen"), QString());
        if (!files.isEmpty()) {
            startFileUpload(files);
        }
    });

    _messageInput = new QTextEdit(inputBar);
    _messageInput->setObjectName(QStringLiteral("TalkMessageInput"));
    auto *emojiBtn = new QPushButton(QStringLiteral("\U0001F600"), inputBar);
    emojiBtn->setObjectName(QStringLiteral("PanelSecondaryBtn"));
    emojiBtn->setFixedSize(44, 44);
    emojiBtn->setToolTip(QStringLiteral("Emoji ausw\u00E4hlen"));
    inputLayout->addWidget(emojiBtn);

    _messageInput->setPlaceholderText(QStringLiteral("Nachricht schreiben\u2026"));
    _messageInput->setFixedHeight(44);
    _messageInput->setAcceptRichText(false);
    inputLayout->addWidget(_messageInput, 1);

    connect(emojiBtn, &QPushButton::clicked, this, [this, emojiBtn]() {
        if (!_emojiPicker) {
            _emojiPicker = new EmojiPicker(this);
            connect(_emojiPicker, &EmojiPicker::emojiClicked, this, [this](const QString &emoji) {
                _messageInput->insertPlainText(emoji);
                _messageInput->setFocus();
            });
        }
        _emojiPicker->adjustSize();
        auto pos = emojiBtn->mapToGlobal(QPoint(0, -_emojiPicker->height() - 6));
        // Keep the popup inside the available screen area — the button can
        // sit right at a screen edge.
        const auto available = emojiBtn->screen()->availableGeometry();
        pos.setX(qBound(available.left(), pos.x(), available.right() - _emojiPicker->width() + 1));
        pos.setY(qBound(available.top(), pos.y(), available.bottom() - _emojiPicker->height() + 1));
        _emojiPicker->move(pos);
        _emojiPicker->show();
    });

    _sendBtn = new QPushButton(QStringLiteral("Senden"), inputBar);
    _sendBtn->setObjectName(QStringLiteral("PanelPrimaryBtn"));
    inputLayout->addWidget(_sendBtn);

    chatLayout->addWidget(inputBar);

    _splitter->addWidget(chatWidget);
    _splitter->setStretchFactor(0, 0);
    _splitter->setStretchFactor(1, 1);
    _splitter->setSizes({280, 1000});

    layout->addWidget(_splitter, 1);

    _apiStatusLabel = new QLabel(this);
    _apiStatusLabel->setObjectName(QStringLiteral("MailStatusLabel"));
    _apiStatusLabel->setFixedHeight(0);
    // Status/error texts carry server response previews — plain text only.
    _apiStatusLabel->setTextFormat(Qt::PlainText);
    layout->addWidget(_apiStatusLabel);

    // Files dropped onto the chat area share into the open room.
    setAcceptDrops(true);

    connect(_conversationList, &QListView::clicked, this, [this]() { onConversationSelected(); });

    // Enter = send, Shift+Enter = newline
    _messageInput->installEventFilter(this);

    connect(_sendBtn, &QPushButton::clicked, this, &TalkPanel::sendMessage);
    connect(_callBtn, &QPushButton::clicked, this, [this]() { startCall(false); });
    connect(_callMuteBtn, &QPushButton::clicked, this, [this]() { startCall(true); });

    updateCallButtonText();
    updateStartPageVisibility();
    updateStartPage();
}

bool TalkPanel::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == _messageInput) {
        // Files dropped onto the composer share into the open room instead
        // of the input inserting their URLs as text.
        if (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove) {
            auto *dragEvent = static_cast<QDragMoveEvent *>(event);
            if (dragEvent->mimeData()->hasUrls() && !_currentToken.isEmpty()) {
                dragEvent->acceptProposedAction();
                return true;
            }
        } else if (event->type() == QEvent::Drop) {
            auto *dropEvent = static_cast<QDropEvent *>(event);
            if (dropEvent->mimeData()->hasUrls() && !_currentToken.isEmpty()) {
                dropEvent->acceptProposedAction();
                QStringList localPaths;
                const auto urls = dropEvent->mimeData()->urls();
                for (const auto &url : urls) {
                    if (url.isLocalFile()) {
                        localPaths << url.toLocalFile();
                    }
                }
                if (!localPaths.isEmpty()) {
                    startFileUpload(localPaths);
                }
                return true;
            }
        }
        auto *keyEvent = static_cast<QKeyEvent *>(event);
        if (event->type() == QEvent::KeyPress) {
            if (keyEvent->key() == Qt::Key_Return || keyEvent->key() == Qt::Key_Enter) {
                // Enter and Ctrl+Return send; Shift+Enter inserts a newline.
                if (keyEvent->modifiers() & Qt::ShiftModifier) {
                    return QWidget::eventFilter(watched, event);
                }
                sendMessage();
                return true;
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

void TalkPanel::dragEnterEvent(QDragEnterEvent *event)
{
    // Whole-panel drop target: the chat area and its children have no own
    // drop handling, so file drags bubble up to here.
    if (_currentToken.isEmpty() || !event->mimeData()->hasUrls()) return;
    for (const auto &url : event->mimeData()->urls()) {
        if (url.isLocalFile()) {
            event->acceptProposedAction();
            return;
        }
    }
}

void TalkPanel::dropEvent(QDropEvent *event)
{
    if (_currentToken.isEmpty() || !event->mimeData()->hasUrls()) return;
    QStringList localPaths;
    for (const auto &url : event->mimeData()->urls()) {
        if (url.isLocalFile()) {
            localPaths << url.toLocalFile();
        }
    }
    if (localPaths.isEmpty()) return;
    event->acceptProposedAction();
    startFileUpload(localPaths);
}

void TalkPanel::setApiStatus(const QString &message, bool isError)
{
    if (!_apiStatusLabel) return;
    if (message.isEmpty()) {
        _apiStatusLabel->setFixedHeight(0);
        _apiStatusLabel->clear();
        return;
    }
    _apiStatusLabel->setWordWrap(true);
    // Errors can contain a response preview — give them room to be read.
    _apiStatusLabel->setFixedHeight(isError ? 58 : 22);
    _apiStatusLabel->setText(message);
    _apiStatusLabel->setStyleSheet(QStringLiteral(
        "color: %1; padding: 2px 14px; font-size: 11px; background: transparent;")
        .arg(isError ? SouveraTheme::instance()->color(SouveraTheme::Color::Danger).name()
                     : SouveraTheme::instance()->color(SouveraTheme::Color::TextMuted).name()));
}

void TalkPanel::onConversationSelected()
{
    const auto idx = _conversationList->currentIndex();
    if (!idx.isValid()) return;

    const auto token = idx.data(TalkConversationModel::TokenRole).toString();
    const auto displayName = idx.data(TalkConversationModel::DisplayNameRole).toString();
    if (token.isEmpty()) return;

    qCInfo(lcTalkPanel) << "Conversation selected:" << displayName << token;

    _currentToken = token;
    _lastKnownId = 0;
    _renderedMessages = QJsonArray();
    // The pending-delete filter and the format cache are room-session
    // state — a room switch drops them.
    _pendingDeletedIds.clear();
    TalkMessageFormatter::clearCache();
    cancelReply();
    _chatHeaderLabel->setText(displayName);
    updateCallButtonText();
    updateStartPageVisibility();

    // Optimistic read state: the user opened the room, so its chip and the
    // badge clear at once — before the server confirms the read cursor.
    _conversationModel->setUnreadCount(token, 0);
    emit unreadMessagesChanged(_conversationModel->totalUnread());
    updateStartPage();

    // Room switch restarts the long-poll chain: drop any backoff, and let an
    // in-flight long-poll for the previous room finish on its own — its
    // response is filtered out by the token guards and then re-arms for this
    // room. If nothing is in flight, the chain arms once the initial page
    // arrives and the cursor (_lastKnownId) becomes valid.
    if (_longPollBackoffTimer) _longPollBackoffTimer->stop();
    _longPollBackoffMs = 0;

    setApiStatus(QStringLiteral("Lade Nachrichten\u2026"));
    _ocsApi->fetchMessages(_currentToken);
    _pollTimer->start();
}

void TalkPanel::startCall(bool muted)
{
    if (_currentToken.isEmpty() || !_accountState) return;

    const auto acc = _accountState->account();
    if (!acc) return;

    if (_callWindow) {
        if (_callWindow->roomToken() == _currentToken) {
            // Already in this call: bring the window to front.
            _callWindow->raise();
            _callWindow->activateWindow();
            return;
        }
        // A call in ANOTHER room is active: the server allows only one
        // call per session — close() runs the clean leave flow; the
        // QPointer clears itself when the window is destroyed.
        _callWindow->close();
    }

    const auto displayName = _conversationList->currentIndex()
        .data(TalkConversationModel::DisplayNameRole).toString();
    auto url = acc->url();
    url.setPath(QStringLiteral("/index.php/call/") + _currentToken);

    // The mobile-app flow: register the participant via the REST API first
    // (the server then knows the room session), connect to the
    // high-performance-backend signaling and join the room there. The call
    // start (POST call/{token}) follows the confirmed signaling room join.
    const auto token = _currentToken;
    const auto name = displayName.isEmpty() ? _currentToken : displayName;

    // Rooms with recording consent required only join after the user
    // explicitly agrees to being recorded (server replies 400 otherwise).
    const auto recordingConsent = _conversationModel->recordingConsentRequired(token);
    if (recordingConsent) {
        const auto answer = QMessageBox::question(this,
            QStringLiteral("Aufzeichnung"),
            QStringLiteral("Anrufe in dieser Unterhaltung k\u00F6nnen aufgezeichnet werden. "
                           "Mit dem Beitritt stimmen Sie der Aufzeichnung zu.\n\n"
                           "Am Anruf teilnehmen?"),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);
        if (answer != QMessageBox::Yes) return;
    }

    // A call already runs in this room (web parity): skip the ringback —
    // the call window goes straight to the connected view as soon as the
    // participants fetch confirms a remote participant in-call.
    const auto callAlreadyRunning = _conversationModel->hasCall(token);

    // Single-shot join chain: REST join -> signaling room -> startCall.
    // The connections are tracked as members so the lambdas can disconnect
    // on the first emission matching this token without heap bookkeeping.
    // Starting a new call while an older chain is still pending overwrites
    // the member handles — disconnect the stale ones first, otherwise the
    // old emission later tears down the NEW chain and the call stalls.
    if (_callJoinedConn) QObject::disconnect(_callJoinedConn);
    if (_roomJoinedConn) QObject::disconnect(_roomJoinedConn);
    _callJoinedConn = connect(_ocsApi, &TalkOcsApi::callJoined, this,
            [this, token](const QString &joinedToken, const QString &sessionId) {
        if (joinedToken != token) return;
        QObject::disconnect(_callJoinedConn);
        _signaling->setAccountState(_accountState);
        _signaling->joinRoom(token, sessionId);
    });
    _roomJoinedConn = connect(_signaling, &TalkSignalingClient::roomJoined, this,
            [this, token, recordingConsent](const QString &joinedToken) {
        if (joinedToken != token) return;
        // Web-app order: once the signaling room join is confirmed, the
        // POST call/{token} starts the call and sets the in-call state.
        QObject::disconnect(_roomJoinedConn);
        _ocsApi->startCall(token, 1, recordingConsent);
    });
    // Open the call window immediately (connecting state + ringback);
    // the join chain runs in the background.
    _callWindow = new CallWindow(_ocsApi, _signaling, token, name, url,
                                 _currentUserId, callAlreadyRunning, this);
    if (muted) {
        _callWindow->setMicrophoneInitiallyMuted(true);
    }
    _callWindowToken = token;
    // The room claim must be released when the window dies on any path —
    // including the apiError "Ended" close, which never produces a
    // callLeft for this room.
    connect(_callWindow, &CallWindow::destroyed, this, [this, token]() {
        if (_callWindowToken == token) {
            _callWindowToken.clear();
        }
    });
    _callWindow->show();
    // Pass the room session id to the call window when the REST join responds.
    connect(_ocsApi, &TalkOcsApi::callJoined, this,
            [this, token](const QString &joinedToken, const QString &sessionId) {
        if (joinedToken == token && _callWindow) {
            _callWindow->setRoomSessionId(sessionId);
        }
    }, Qt::SingleShotConnection);
    _ocsApi->joinCall(token, 1);
}

void TalkPanel::stopBackgroundWork()
{
    if (_pollTimer) _pollTimer->stop();
    if (_convPollTimer) _convPollTimer->stop();
    if (_longPollBackoffTimer) _longPollBackoffTimer->stop();
    ++_longPollGeneration;
    _longPollInFlight = false;
    _longPollBackoffMs = 0;
    _longPollToken.clear();
    _currentToken.clear();
    _lastKnownId = 0;
    _renderedMessages = QJsonArray();
    _pendingDeletedIds.clear();
    _lastMarkReadByToken.clear();
    TalkMessageFormatter::clearCache();
    _pendingSentText.clear();
    cancelReply();
    _pendingOpenToken.clear();
    _lastUnreadByToken.clear();
    _lastCallStartByToken.clear();
    _convBaselineDone = false;
    _convPollUrgent = false;
    if (_convPollTimer) {
        _convPollTimer->setInterval(ConvPollIntervalMs);
    }
    _pendingUploads.clear();
    _uploadBusy = false;
    _startPageSignature.clear();
    updateStartPage();
    updateStartPageVisibility();
    _callWindowToken.clear();
    emit unreadMessagesChanged(0);
    _conversationModel->clear();
}

void TalkPanel::joinCallForRoom(const QString &roomToken, bool muted)
{
    if (roomToken.isEmpty() || !_accountState) return;
    // The incoming-call dialog offers a muted accept ("Stumm annehmen");
    // the window-level accepted() connection joins without a muted flag,
    // so the dialog's choice rides along here (consume-on-read).
    if (IncomingCallDialog::takeLastAcceptWasMuted()) {
        muted = true;
    }
    _currentToken = roomToken;
    updateStartPageVisibility();
    startCall(muted);
}

void TalkPanel::updateCallButtonText()
{
    if (!_callBtn) return;
    const auto running = !_currentToken.isEmpty()
        && _conversationModel->hasCall(_currentToken);
    _callBtn->setText(running ? QStringLiteral("Beitreten") : QStringLiteral("Anrufen"));
    _callBtn->setIcon(SouveraTheme::instance()->icon(
        running ? QStringLiteral("phone-incoming") : QStringLiteral("phone-outgoing"),
        SouveraTheme::Color::TextPrimary));
    _callBtn->setToolTip(running
        ? QStringLiteral("Laufendem Anruf beitreten")
        : QStringLiteral("Anruf starten"));
}

void TalkPanel::updateStartPageVisibility()
{
    const auto empty = _currentToken.isEmpty();
    if (_startPage) _startPage->setVisible(empty);
    if (_chatScroll) _chatScroll->setVisible(!empty);
    // The composer belongs to an open room — hidden entirely on the start
    // page (WhatsApp-web parity).
    if (_inputBar) _inputBar->setVisible(!empty);
    if (empty && _replyBar) _replyBar->setVisible(false);
    if (_attachBtn) _attachBtn->setEnabled(!empty);
    if (_sendBtn) _sendBtn->setEnabled(!empty);
    if (_messageInput) _messageInput->setEnabled(!empty);
    if (_callBtn) _callBtn->setVisible(!empty);
    if (_callMuteBtn) _callMuteBtn->setVisible(!empty);
    if (empty && _chatHeaderLabel) {
        _chatHeaderLabel->setText(QStringLiteral("Link"));
    }
}

void TalkPanel::updateStartPage()
{
    if (!_startRecentHost) return;
    auto *layout = qobject_cast<QVBoxLayout *>(_startRecentHost->layout());
    if (!layout) return;

    // Rebuild only when the recent rows' data actually changed — the
    // conversation poll fires regularly while the page is visible.
    const auto *model = _conversationModel;
    QStringList signatureParts;
    const auto rows = qMin(StartPageRecentCount, model->rowCount());
    for (int i = 0; i < rows; ++i) {
        const auto idx = model->index(i, 0);
        signatureParts << idx.data(TalkConversationModel::TokenRole).toString()
                       << QString::number(idx.data(TalkConversationModel::UnreadCountRole).toInt(0))
                       << QString::number(idx.data(TalkConversationModel::LastTimestampRole).toLongLong());
    }
    const auto signature = signatureParts.join(QLatin1Char('|'));
    if (signature == _startPageSignature) return;
    _startPageSignature = signature;

    while (layout->count() > 0) {
        auto *item = layout->takeAt(0);
        if (auto *child = item->widget()) {
            child->deleteLater();
        }
        delete item;
    }
    for (int i = 0; i < rows; ++i) {
        const auto idx = model->index(i, 0);
        const auto token = idx.data(TalkConversationModel::TokenRole).toString();
        if (token.isEmpty()) continue;
        const auto name = idx.data(TalkConversationModel::DisplayNameRole).toString();
        const auto initial = idx.data(TalkConversationModel::AvatarInitialRole).toString();
        const auto ts = idx.data(TalkConversationModel::LastTimestampRole).toLongLong();
        const auto unread = idx.data(TalkConversationModel::UnreadCountRole).toInt(0);
        layout->addWidget(new RecentConversationRow(token, name, initial,
            relativeTimeLabel(ts), unread,
            [this](const QString &rowToken) { selectRoomInList(rowToken); },
            _startRecentHost));
    }
    _startRecentHost->setVisible(rows > 0);
}

void TalkPanel::startFileUpload(const QStringList &localPaths)
{
    if (_currentToken.isEmpty() || localPaths.isEmpty()) return;
    qCInfo(lcTalkPanel) << "Queued" << localPaths.size() << "file(s) for sharing into" << _currentToken;
    _pendingUploads.append(localPaths);
    processNextUpload();
}

void TalkPanel::processNextUpload()
{
    if (_uploadBusy || _pendingUploads.isEmpty()) return;
    if (_currentToken.isEmpty()) {
        _pendingUploads.clear();
        return;
    }
    _uploadBusy = true;
    const auto path = _pendingUploads.takeFirst();
    _attachBtn->setEnabled(false);
    _attachBtn->setText(QStringLiteral("\u23F3"));
    _attachBtn->setToolTip(QStringLiteral("Datei wird hochgeladen\u2026"));
    _ocsApi->uploadAndShareFile(_currentToken, path);
}

void TalkPanel::updateConvPollInterval(bool urgent)
{
    if (!_convPollTimer) return;
    if (urgent == _convPollUrgent) return;
    _convPollUrgent = urgent;
    _convPollTimer->setInterval(urgent ? ConvPollUrgentIntervalMs : ConvPollIntervalMs);
    qCInfo(lcTalkPanel) << "Conversation poll interval now"
                        << (_convPollTimer->interval() / 1000) << "s";
}

void TalkPanel::wirePushNotifications()
{
    if (_pushConn) QObject::disconnect(_pushConn);
    if (_pushReadyConn) QObject::disconnect(_pushReadyConn);
    if (!_accountState || !_accountState->account()) return;
    const auto acc = _accountState->account();
    const auto hookPush = [this](PushNotifications *push) {
        if (!push) return;
        // notify_push delivers a notification push the moment the server
        // creates one (messages, mentions, calls) — refetching the
        // conversations at once beats any poll interval for call and badge
        // visibility.
        _pushConn = connect(push, &PushNotifications::notificationsChanged, this,
            [this]() {
                qCInfo(lcTalkPanel) << "Push notification received — instant conversation refetch";
                pollConversations();
            });
    };
    hookPush(acc->pushNotifications());
    // The push websocket may not be set up yet — hook it when it becomes ready.
    _pushReadyConn = connect(acc.data(), &Account::pushNotificationsReady, this,
        [this, hookPush]() {
            if (_accountState && _accountState->account()) {
                hookPush(_accountState->account()->pushNotifications());
            }
        });
}

void TalkPanel::sendMessage()
{
    const auto text = _messageInput->toPlainText().trimmed();
    if (text.isEmpty() || _currentToken.isEmpty()) return;

    qCInfo(lcTalkPanel) << "Sending message to" << _currentToken;
    // The input is only cleared when the server confirms (messageSent) —
    // clearing before the async send would destroy the draft on failure.
    // In reply mode the quoted message id rides along as replyTo.
    const auto replyTo = static_cast<qint64>(_replyTarget.value(QStringLiteral("id")).toDouble());
    _pendingSentText = text;
    _ocsApi->sendMessage(_currentToken, text, replyTo);
}

void TalkPanel::startReply(qint64 messageId)
{
    for (const auto &v : _renderedMessages) {
        const auto obj = v.toObject();
        if (messageIdOf(obj) != messageId) continue;
        _replyTarget = obj;
        const auto author = obj.value(QStringLiteral("actorDisplayName")).toString();
        _replyLabel->setText(QStringLiteral("Antworten auf %1: %2")
            .arg(author.isEmpty() ? QStringLiteral("?") : author, plainSnippetOf(obj)));
        _replyBar->setVisible(true);
        _messageInput->setFocus();
        return;
    }
}

void TalkPanel::cancelReply()
{
    _replyTarget = QJsonObject();
    if (_replyBar) _replyBar->setVisible(false);
}

void TalkPanel::deleteMessage(qint64 messageId)
{
    if (_currentToken.isEmpty()) return;
    // A reply to the message being deleted loses its target.
    if (static_cast<qint64>(_replyTarget.value(QStringLiteral("id")).toDouble()) == messageId) {
        cancelReply();
    }
    // The id stays filtered from every merge and full-page replace until
    // the delete is confirmed (a plain page no longer listing it) or
    // rejected (messageDeleteFailed re-renders it) — an in-flight refetch
    // must not resurrect the bubble. The set dies with the room session.
    _pendingDeletedIds.insert(messageId);
    // Optimistic removal — messageDeleteFailed restores the message if the
    // server rejects the delete (apiError is shown in that case).
    for (int i = 0; i < _renderedMessages.size(); ++i) {
        if (messageIdOf(_renderedMessages.at(i).toObject()) == messageId) {
            _renderedMessages.removeAt(i);
            break;
        }
    }
    rebuildChatArea(_renderedMessages);
    qCInfo(lcTalkPanel) << "Deleting message" << messageId << "from" << _currentToken;
    _ocsApi->deleteMessage(_currentToken, messageId);
}

bool TalkPanel::selectRoomInList(const QString &token)
{
    const auto *model = _conversationList->model();
    for (int row = 0; row < model->rowCount(); ++row) {
        const auto idx = model->index(row, 0);
        if (idx.data(TalkConversationModel::TokenRole).toString() == token) {
            _conversationList->setCurrentIndex(idx);
            onConversationSelected();
            return true;
        }
    }
    return false;
}

void TalkPanel::openRoom(const QString &token)
{
    if (token.isEmpty() || !_accountState) return;
    if (!selectRoomInList(token)) {
        // The conversation list has not delivered this room yet — retry on
        // the next conversation poll instead of opening a bare token.
        _pendingOpenToken = token;
        _ocsApi->fetchConversations();
    }
}

void TalkPanel::pollMessages()
{
    if (_currentToken.isEmpty()) return;
    // Fallback/secondary refresh: while a long-poll holds this room, new
    // messages arrive the moment they are sent and the plain refetch would
    // only duplicate work. When the chain is idle (backoff, no cursor yet),
    // this keeps the view current every 5s.
    if (_longPollInFlight && _longPollToken == _currentToken) return;
    _ocsApi->fetchMessages(_currentToken);
}

void TalkPanel::pollConversations()
{
    if (!_accountState) {
        if (_convPollTimer) _convPollTimer->stop();
        return;
    }
    _ocsApi->fetchConversations();
}

void TalkPanel::armLongPoll()
{
    if (!_accountState || _currentToken.isEmpty()) return;
    if (_longPollInFlight) return; // only one request in flight — no stacking
    if (_lastKnownId <= 0) return; // wait for the initial page to set the cursor
    _longPollInFlight = true;
    _longPollToken = _currentToken;
    // The generation rides with the request; its completion echoes it back
    // so completions of requests superseded by an account switch or
    // shutdown are ignored instead of freeing the CURRENT chain's slot.
    _ocsApi->longPollMessages(_currentToken, _lastKnownId, _longPollGeneration);
}

void TalkPanel::onLongPollCompleted(const QString &token, qint64 generation)
{
    if (generation != _longPollGeneration) {
        // Stale completion of a superseded request (account switch /
        // shutdown bumped the generation): ignore it — the slot may
        // already belong to a newer chain.
        return;
    }
    if (token != _longPollToken) {
        // Orphaned response from a previous room: it kept the single slot
        // busy, so free it and (re)arm the chain for the room that is open
        // now. If none is armed yet the guard no-ops.
        if (_longPollInFlight) {
            _longPollInFlight = false;
            _longPollToken.clear();
            armLongPoll();
        }
        return;
    }
    _longPollInFlight = false;
    _longPollToken.clear();
    _longPollBackoffMs = 0; // healthy again
    armLongPoll();
}

void TalkPanel::onLongPollFailed(const QString &token, qint64 generation)
{
    if (generation != _longPollGeneration) return; // stale request
    if (token != _longPollToken) return; // stale response from a previous room
    _longPollInFlight = false;
    _longPollToken.clear();
    // Exponential backoff 2s → 5s → 10s (capped), reset on success only.
    if (_longPollBackoffMs <= 0) {
        _longPollBackoffMs = 2000;
    } else if (_longPollBackoffMs < 10000) {
        _longPollBackoffMs = (_longPollBackoffMs == 2000) ? 5000 : 10000;
    }
    _longPollBackoffTimer->start(_longPollBackoffMs);
}

void TalkPanel::onConversationsReceived(const QJsonArray &conversations)
{
    _conversationModel->setConversations(conversations);
    // The model reset dropped the list selection — restore the highlight
    // of the open room. setCurrentIndex() does not emit clicked(), so this
    // never re-triggers the room load.
    if (!_currentToken.isEmpty()) {
        const auto *model = _conversationModel;
        for (int row = 0; row < model->rowCount(); ++row) {
            const auto idx = model->index(row, 0);
            if (idx.data(TalkConversationModel::TokenRole).toString() == _currentToken) {
                _conversationList->setCurrentIndex(idx);
                break;
            }
        }
    }
    updateCallButtonText();
    if (conversations.isEmpty()) {
        setApiStatus(QStringLiteral("Keine Chats gefunden. Ist Nextcloud Talk (Souvera Link) auf dem Server aktiv?"));
    } else {
        setApiStatus(QString());
    }
    qCInfo(lcTalkPanel) << "Conversations updated:" << conversations.size();

    const auto baseline = !_convBaselineDone;
    bool chimeDue = false;
    bool urgent = false;
    qint64 totalUnread = 0;

    for (const auto &convVal : conversations) {
        const auto conv = convVal.toObject();
        const auto token = conv.value(QStringLiteral("token")).toString();
        if (token.isEmpty()) continue;

        const auto unread = conv.value(QStringLiteral("unreadMessages")).toInt(0);
        const auto hasCall = conv.value(QStringLiteral("hasCall")).toBool(false);
        totalUnread += unread;
        if (unread > 0 || hasCall) {
            // Any room with an open call or unread messages accelerates the
            // conversation poll (fast call visibility, fast badge catch-up).
            urgent = true;
        }

        // --- OS notification on unread growth -------------------------------
        if (unread > _lastUnreadByToken.value(token, 0)) {
            // Suppress while the user is actively reading this room.
            const auto *win = window();
            const bool userReading = (token == _currentToken) && isVisible()
                && win && win->isActiveWindow();
            if (!baseline && !userReading && NotificationService::notificationsEnabled()) {
                const auto displayName = [&] {
                    auto name = conv.value(QStringLiteral("displayName")).toString();
                    if (name.isEmpty()) name = token;
                    return name;
                }();
                const auto lastMsg = conv.value(QStringLiteral("lastMessage")).toObject();
                auto actor = lastMsg.value(QStringLiteral("actorDisplayName")).toString();
                if (actor.isEmpty()) actor = lastMsg.value(QStringLiteral("actorId")).toString();
                const auto text = lastMsg.value(QStringLiteral("message")).toString();
                const auto preview = text.size() > 60
                    ? text.left(60) + QStringLiteral("\u2026")
                    : text;
                const auto body = QStringLiteral("%1: %2: %3").arg(displayName, actor, preview);
                if (auto *tray = Systray::instance()) {
                    tray->showMessage(QStringLiteral("Neue Nachricht"), body,
                                      QSystemTrayIcon::Information);
                }
                // Quiet two-tone chime, same condition as the tray message —
                // played once per poll cycle after the loop.
                chimeDue = true;
            }
        }
        _lastUnreadByToken.insert(token, unread);

        // --- Fast incoming-call detection (one-to-one rooms only) -----------
        // Group rooms are covered by the server-controlled NC notification
        // path (NotificationService), so they never ring here.
        const auto type = conv.value(QStringLiteral("type")).toInt(1);
        const auto callStart = static_cast<qint64>(conv.value(QStringLiteral("callStartTime")).toDouble());
        if (type == 1 && hasCall && callStart > 0
            && _lastCallStartByToken.value(token) != callStart) {
            _lastCallStartByToken.insert(token, callStart);
            // One call UI per room: skip while this room's call window is
            // still active. Duplicate IncomingCallDialogs are guarded by the
            // main window (both paths feed the same dialog map).
            if (!baseline && token != _callWindowToken) {
                auto name = conv.value(QStringLiteral("displayName")).toString();
                if (name.isEmpty()) name = token;
                qCInfo(lcTalkPanel) << "Incoming call detected in room:" << token;
                emit incomingCallRequested(token, name);
            }
        }
    }

    // At most ONE chime per conversation-poll cycle, even when several
    // rooms lit up at once.
    if (chimeDue) {
        playNewMessagePing(this);
    }

    updateConvPollInterval(urgent);
    updateStartPage();

    if (baseline) {
        _convBaselineDone = true;
    }
    emit unreadMessagesChanged(static_cast<int>(totalUnread));

    // A notification click-through requested a room the list did not have
    // yet — apply it now that the model is populated.
    if (!_pendingOpenToken.isEmpty()) {
        const auto token = _pendingOpenToken;
        _pendingOpenToken.clear();
        qCInfo(lcTalkPanel) << "Applying pending openRoom for" << token;
        selectRoomInList(token);
    }
}

void TalkPanel::onMessagesReceived(const QJsonArray &messages, const QString &token, bool isLongPollDelta)
{
    if (token != _currentToken) return;

    qCInfo(lcTalkPanel) << "Messages received for" << token << ":" << messages.size();

    if (messages.isEmpty()) {
        setApiStatus(QString());
        return;
    }

    // Rebuild only when something actually arrived — the 5s poll returns the
    // same page constantly, and rebuilding would yank the view to the bottom
    // and destroy text selection / scroll position.
    qint64 maxIdInBatch = 0;
    for (const auto &msgVal : messages) {
        const auto id = messageIdOf(msgVal.toObject());
        if (id > maxIdInBatch) maxIdInBatch = id;
    }

    if (!isLongPollDelta) {
        // A plain page mirrors the server's recent history: pending-deleted
        // ids still listed stay filtered (delete in flight), ids no longer
        // listed are confirmed deleted and stop being filtered.
        QSet<qint64> presentIds;
        presentIds.reserve(messages.size());
        for (const auto &msgVal : messages) {
            presentIds.insert(messageIdOf(msgVal.toObject()));
        }
        _pendingDeletedIds.intersect(presentIds);
    }

    if (maxIdInBatch > _lastKnownId) {
        // A long-poll batch carries ONLY the messages after our cursor
        // (isLongPollDelta); a plain page refetch carries the full recent
        // history. Merge deltas into the rendered set so older bubbles stay
        // on screen; a full LIMIT-sized page replaces the set so
        // server-side deletions disappear again. The size guard keeps short
        // plain pages (the 5s backoff-poll refresh) merging instead of
        // shrinking the view.
        // The rendered set is ALWAYS kept ascending (oldest→newest), no
        // matter which path produced it: markRoomReadIfVisible() reads the
        // newest id from the array's end and rebuildChatArea() renders
        // forward — a newest-first server page must be reversed here or the
        // read cursor would advance to the OLDEST message of the window
        // (unread never fully clears in rooms with ≥ 50 messages).
        if (!isLongPollDelta && messages.size() >= PlainPageLimit) {
            QJsonArray filtered;
            for (const auto &msgVal : messages) {
                if (!_pendingDeletedIds.contains(messageIdOf(msgVal.toObject()))) {
                    filtered.append(msgVal);
                }
            }
            // The server delivers newest-first — reverse into ascending.
            QJsonArray ascending;
            for (int i = filtered.size() - 1; i >= 0; --i) {
                ascending.append(filtered.at(i));
            }
            _renderedMessages = ascending;
        } else {
            QHash<qint64, QJsonObject> byId;
            byId.reserve(_renderedMessages.size() + messages.size());
            for (const auto &v : _renderedMessages) {
                const auto obj = v.toObject();
                byId.insert(messageIdOf(obj), obj);
            }
            for (const auto &v : messages) {
                const auto obj = v.toObject();
                const auto id = messageIdOf(obj);
                // A message whose delete is pending never re-enters the
                // rendered set.
                if (_pendingDeletedIds.contains(id)) continue;
                byId.insert(id, obj);
            }
            auto list = byId.values();
            std::sort(list.begin(), list.end(), [](const QJsonObject &a, const QJsonObject &b) {
                return messageIdOf(a) < messageIdOf(b);
            });
            // The chat is a bounded window: as new messages arrive, the
            // oldest ones drop off the top.
            while (list.size() > MaxRenderedMessages) {
                list.removeFirst();
            }
            _renderedMessages = QJsonArray();
            for (const auto &obj : list) {
                _renderedMessages.append(obj);
            }
        }

        auto *scrollBar = _chatScroll->verticalScrollBar();
        const auto wasAtBottom = scrollBar->value() >= scrollBar->maximum() - 50;

        rebuildChatArea(_renderedMessages);
        _lastKnownId = maxIdInBatch;

        // Autoscroll only when the user was already at the bottom. The deferred
        // call repeats it once the new layout has been computed.
        if (wasAtBottom) {
            scrollBar->setValue(scrollBar->maximum());
            QTimer::singleShot(0, this, [this]() {
                auto *bar = _chatScroll->verticalScrollBar();
                bar->setValue(bar->maximum());
            });
        }
    }

    setApiStatus(QString());

    // Keep the server read cursor current while the room is open and the
    // panel visible — that is what clears the unread badge; the
    // readMarkerUpdated handler refetches the conversations for it.
    markRoomReadIfVisible();

    // The cursor may just have become valid (first page of a fresh room):
    // (re)arm the long-poll chain — every guard lives inside armLongPoll().
    armLongPoll();
}

void TalkPanel::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    // Becoming visible may catch up on messages that arrived while the
    // panel was hidden — bring the read cursor up to date.
    markRoomReadIfVisible();
}

void TalkPanel::markRoomReadIfVisible()
{
    if (_currentToken.isEmpty() || !isVisible() || _renderedMessages.isEmpty()) return;
    // The rendered batch is ascending; its last message is the newest.
    // (onMessagesReceived normalizes every path to ascending — posting the
    // cursor of any other element would strand the unread badge.)
    const auto newestId = messageIdOf(_renderedMessages.last().toObject());
    if (newestId <= _lastMarkReadByToken.value(_currentToken, 0)) return;
    qCInfo(lcTalkPanel) << "Marking room read up to message" << newestId;
    _lastMarkReadByToken.insert(_currentToken, newestId);
    _ocsApi->markRead(_currentToken, newestId);
}

void TalkPanel::rebuildChatArea(const QJsonArray &messages)
{
    auto *old = _chatScroll->takeWidget();
    if (old) {
        old->deleteLater();
    }

    _chatContainer = new QWidget(_chatScroll);
    auto *layout = new QVBoxLayout(_chatContainer);
    layout->setContentsMargins(8, 8, 8, 8);
    layout->setSpacing(4);
    layout->addStretch();

    // Unread divider (web parity): rendered just above the first message
    // newer than the room's lastReadMessage cursor. The rendered batch is
    // ascending, so the first match scanning forward is the first unread.
    const auto lastReadId = _conversationModel->lastReadMessage(_currentToken);
    int firstUnreadIndex = -1;
    if (lastReadId > 0) {
        for (int i = 0; i < messages.size(); ++i) {
            if (messageIdOf(messages.at(i).toObject()) > lastReadId) {
                firstUnreadIndex = i;
                break;
            }
        }
    }

    // Reply parents: the batch keyed by id, used to resolve replyTo refs.
    QHash<qint64, QJsonObject> parentsById;
    parentsById.reserve(messages.size());
    for (const auto &v : messages) {
        const auto obj = v.toObject();
        parentsById.insert(messageIdOf(obj), obj);
    }

    // The rendered batch is ascending (oldest→newest): iterate forward so
    // the latest message stays at the BOTTOM (WhatsApp-style).
    QDate lastDate;
    QString prevActorId;
    bool prevWasComment = false;
    for (int i = 0; i < messages.size(); ++i) {
        const auto msgVal = messages.at(i);
        const auto msgObj = msgVal.toObject();
        const auto actorId = msgObj.value(QStringLiteral("actorId")).toString();
        const auto isComment = msgObj.value(QStringLiteral("messageType")).toString()
            == QLatin1String("comment");
        const auto timestamp = static_cast<qint64>(msgObj.value(QStringLiteral("timestamp")).toDouble());
        const auto msgDate = timestamp > 0 ? QDateTime::fromSecsSinceEpoch(timestamp).date() : QDate();

        // Date separator ("Heute", "Gestern", "12. Mai")
        if (msgDate.isValid() && msgDate != lastDate) {
            lastDate = msgDate;
            layout->addWidget(makeChatDivider(dateSeparatorLabel(msgDate), _chatContainer));
            // A day break always starts a new visual group.
            prevActorId.clear();
        }

        // "── Neue Nachrichten ──" above the first unread message
        if (i == firstUnreadIndex) {
            layout->addWidget(makeChatDivider(QStringLiteral("Neue Nachrichten"), _chatContainer));
            prevActorId.clear();
        }

        if (!isComment) {
            // System messages render centered, muted and full-width —
            // WhatsApp-style status lines, not bubbles.
            layout->addWidget(makeChatDivider(plainSnippetOf(msgObj), _chatContainer));
            prevActorId.clear();
            prevWasComment = false;
            continue;
        }

        const auto isOwn = (actorId == _currentUserId);
        // Consecutive same-sender messages group visually: sender name and
        // avatar render only on the first of the run.
        const auto grouped = (actorId == prevActorId && prevWasComment);
        prevActorId = actorId;
        prevWasComment = true;

        auto *msgWidget = new TalkMessageWidget(isOwn, _chatContainer);
        msgWidget->setMessage(msgObj);
        msgWidget->setGrouped(grouped);
        connect(msgWidget, &TalkMessageWidget::replyRequested,
                this, &TalkPanel::startReply);
        connect(msgWidget, &TalkMessageWidget::deleteRequested,
                this, &TalkPanel::deleteMessage);

        // Quoted parent for replies — only when the referenced message is
        // available here (embedded or in the rendered batch); fetching it
        // separately is overkill.
        QString replyAuthor;
        QString replySnippet;
        if (resolveReplyContext(msgObj, parentsById, &replyAuthor, &replySnippet)) {
            msgWidget->setReplyContext(replyAuthor, replySnippet);
        }

        layout->addWidget(msgWidget);
    }

    _chatScroll->setWidget(_chatContainer);
}

} // namespace OCC
