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
#include "TalkMessageWidget.h"
#include "IncomingCallDialog.h"
#include "net/SouveraAccountGate.h"
#include "notifications/NotificationService.h"
#include "systray.h"

#include "account.h"
#include "accountstate.h"

#include <QDateTime>
#include <QTimer>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QMessageBox>
#include <QPainter>
#include <QStyledItemDelegate>
#include <QLabel>
#include <QLoggingCategory>
#include <QPushButton>
#include <QScrollBar>
#include <QSystemTrayIcon>
#include <QVBoxLayout>

#include <algorithm>

Q_LOGGING_CATEGORY(lcTalkPanel, "souvera.talk.panel")

namespace OCC {

namespace Metrics = Sou::Metrics;

namespace {

constexpr int PlainPageLimit = 50;   //!< matches the plain refetch limit in TalkOcsApi
constexpr int MaxRenderedMessages = 150;
constexpr int ConvPollIntervalMs = 30 * 1000;

/** Chat message id as qint64 (JSON numbers arrive as double). */
qint64 messageIdOf(const QJsonObject &msg)
{
    return static_cast<qint64>(msg.value(QStringLiteral("id")).toDouble());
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
        QFont timeFont = option.font;
        timeFont.setPointSizeF(option.font.pointSizeF() * 0.8);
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
        msgFont.setPointSizeF(option.font.pointSizeF() * 0.9);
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
            // Server confirmed: the draft can go now.
            _pendingSentText.clear();
            _messageInput->clear();
            _lastKnownId = 0;
            _ocsApi->fetchMessages(_currentToken);
        }
    });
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
    _accountState = state;
    _ocsApi->setAccountState(state);
    if (_pollTimer) _pollTimer->stop();
    if (_convPollTimer) _convPollTimer->stop();
    if (_longPollBackoffTimer) _longPollBackoffTimer->stop();
    _longPollInFlight = false;
    _longPollBackoffMs = 0;
    _longPollToken.clear();
    // Drop every trace of the previous account: pending room, pagination
    // cursor and the rendered chat history would otherwise leak into the
    // next account's view (and poll a foreign token against the new API).
    _currentToken.clear();
    _lastKnownId = 0;
    _renderedMessages = QJsonArray();
    _lastUnreadByToken.clear();
    _lastCallStartByToken.clear();
    _convBaselineDone = false;
    emit unreadMessagesChanged(0);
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
    chatHeaderLayout->addWidget(_chatHeaderLabel);
    chatHeaderLayout->addStretch();
    chatLayout->addWidget(chatHeader);

    _chatScroll = new QScrollArea(chatWidget);
    _chatScroll->setObjectName(QStringLiteral("TalkChatArea"));
    _chatScroll->setWidgetResizable(true);
    _chatScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    _chatContainer = new QWidget(_chatScroll);
    auto *containerLayout = new QVBoxLayout(_chatContainer);
    containerLayout->setContentsMargins(8, 8, 8, 8);
    containerLayout->setSpacing(4);
    containerLayout->addStretch();

    auto *placeholder = new QLabel(QStringLiteral("W\u00E4hle links einen Chat aus"), _chatContainer);
    placeholder->setObjectName(QStringLiteral("PanelPlaceholder"));
    placeholder->setAlignment(Qt::AlignCenter);
    containerLayout->addWidget(placeholder);

    _chatScroll->setWidget(_chatContainer);
    chatLayout->addWidget(_chatScroll, 1);

    auto *inputBar = new QWidget(chatWidget);
    inputBar->setObjectName(QStringLiteral("PanelToolbar"));
    auto *inputLayout = new QHBoxLayout(inputBar);
    inputLayout->setContentsMargins(12, 8, 12, 8);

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
        _emojiPicker->move(emojiBtn->mapToGlobal(QPoint(0, -_emojiPicker->height() - 6)));
        _emojiPicker->show();
    });

    auto *buttonColumn = new QVBoxLayout;
    buttonColumn->setContentsMargins(0, 0, 0, 0);
    buttonColumn->setSpacing(4);
    _sendBtn = new QPushButton(QStringLiteral("Senden"), inputBar);
    _sendBtn->setObjectName(QStringLiteral("PanelPrimaryBtn"));
    buttonColumn->addWidget(_sendBtn);
    _callBtn = new QPushButton(QStringLiteral("\U0001F4DE Anrufen"), inputBar);
    _callBtn->setObjectName(QStringLiteral("PanelSecondaryBtn"));
    _callBtn->setFixedHeight(44);
    _callMuteBtn = new QPushButton(inputBar);
    _callMuteBtn->setObjectName(QStringLiteral("PanelSecondaryBtn"));
    _callMuteBtn->setFixedSize(44, 44);
    _callMuteBtn->setIcon(SouveraTheme::instance()->icon(
        QStringLiteral("mic-off"), SouveraTheme::Color::TextPrimary));
    _callMuteBtn->setIconSize(QSize(20, 20));
    _callMuteBtn->setToolTip(QStringLiteral("Stumm beitreten (Mikrofon aus)"));
    auto *callRow = new QHBoxLayout;
    callRow->setContentsMargins(0, 0, 0, 0);
    callRow->setSpacing(4);
    callRow->addWidget(_callBtn, 1);
    callRow->addWidget(_callMuteBtn);
    buttonColumn->addLayout(callRow);
    inputLayout->addLayout(buttonColumn);

    chatLayout->addWidget(inputBar);

    _splitter->addWidget(chatWidget);
    _splitter->setStretchFactor(0, 0);
    _splitter->setStretchFactor(1, 1);
    _splitter->setSizes({280, 1000});

    layout->addWidget(_splitter, 1);

    _apiStatusLabel = new QLabel(this);
    _apiStatusLabel->setObjectName(QStringLiteral("MailStatusLabel"));
    _apiStatusLabel->setFixedHeight(0);
    layout->addWidget(_apiStatusLabel);

    connect(_conversationList, &QListView::clicked, this, [this]() { onConversationSelected(); });

    // Enter = send, Shift+Enter = newline
    _messageInput->installEventFilter(this);

    connect(_sendBtn, &QPushButton::clicked, this, &TalkPanel::sendMessage);
    connect(_callBtn, &QPushButton::clicked, this, [this]() { startCall(false); });
    connect(_callMuteBtn, &QPushButton::clicked, this, [this]() { startCall(true); });
}

bool TalkPanel::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == _messageInput && event->type() == QEvent::KeyPress) {
        auto *keyEvent = static_cast<QKeyEvent *>(event);
        if (keyEvent->key() == Qt::Key_Return || keyEvent->key() == Qt::Key_Enter) {
            if (!(keyEvent->modifiers() & Qt::ShiftModifier)) {
                sendMessage();
                return true;
            }
        }
    }
    return QWidget::eventFilter(watched, event);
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
        .arg(isError ? QStringLiteral("#ef4444") : QStringLiteral("#64748b")));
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
    _chatHeaderLabel->setText(displayName);
    updateCallButtonText();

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
        _callWindow->raise();
        _callWindow->activateWindow();
        return;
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
    _longPollInFlight = false;
    _longPollBackoffMs = 0;
    _longPollToken.clear();
    _currentToken.clear();
    _lastKnownId = 0;
    _renderedMessages = QJsonArray();
    _pendingSentText.clear();
    _lastUnreadByToken.clear();
    _lastCallStartByToken.clear();
    _convBaselineDone = false;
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
    startCall(muted);
}

void TalkPanel::updateCallButtonText()
{
    if (!_callBtn) return;
    const auto running = !_currentToken.isEmpty()
        && _conversationModel->hasCall(_currentToken);
    _callBtn->setText(running ? QStringLiteral("\U0001F4DE Beitreten")
                              : QStringLiteral("\U0001F4DE Anrufen"));
}

void TalkPanel::sendMessage()
{
    const auto text = _messageInput->toPlainText().trimmed();
    if (text.isEmpty() || _currentToken.isEmpty()) return;

    qCInfo(lcTalkPanel) << "Sending message to" << _currentToken;
    // The input is only cleared when the server confirms (messageSent) —
    // clearing before the async send would destroy the draft on failure.
    _pendingSentText = text;
    _ocsApi->sendMessage(_currentToken, text);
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
    _ocsApi->longPollMessages(_currentToken, _lastKnownId);
}

void TalkPanel::onLongPollCompleted(const QString &token)
{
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

void TalkPanel::onLongPollFailed(const QString &token)
{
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
    updateCallButtonText();
    if (conversations.isEmpty()) {
        setApiStatus(QStringLiteral("Keine Chats gefunden. Ist Nextcloud Talk (Souvera Link) auf dem Server aktiv?"));
    } else {
        setApiStatus(QString());
    }
    qCInfo(lcTalkPanel) << "Conversations updated:" << conversations.size();

    const auto baseline = !_convBaselineDone;
    qint64 totalUnread = 0;

    for (const auto &convVal : conversations) {
        const auto conv = convVal.toObject();
        const auto token = conv.value(QStringLiteral("token")).toString();
        if (token.isEmpty()) continue;

        const auto unread = conv.value(QStringLiteral("unreadMessages")).toInt(0);
        totalUnread += unread;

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
            }
        }
        _lastUnreadByToken.insert(token, unread);

        // --- Fast incoming-call detection (one-to-one rooms only) -----------
        // Group rooms are covered by the server-controlled NC notification
        // path (NotificationService), so they never ring here.
        const auto type = conv.value(QStringLiteral("type")).toInt(1);
        const auto hasCall = conv.value(QStringLiteral("hasCall")).toBool(false);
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

    if (baseline) {
        _convBaselineDone = true;
    }
    emit unreadMessagesChanged(static_cast<int>(totalUnread));
}

void TalkPanel::onMessagesReceived(const QJsonArray &messages, const QString &token)
{
    if (token != _currentToken) return;

    qCInfo(lcTalkPanel) << "Messages received for" << token << ":" << messages.size();

    if (messages.isEmpty()) {
        setApiStatus(QString());
        return;
    }

    // Rebuild only when something actually arrived — the 5s poll returns the
    // same page constantly, and rebuilding would yank the view to the bottom
    // and destroy text selection / scroll position. Message ids are unique
    // per room, so a batch max above our cursor means the batch contains at
    // least one message that is not rendered yet.
    qint64 maxIdInBatch = 0;
    for (const auto &msgVal : messages) {
        const auto id = messageIdOf(msgVal.toObject());
        if (id > maxIdInBatch) maxIdInBatch = id;
    }
    if (maxIdInBatch > _lastKnownId) {
        // A long-poll batch carries ONLY the messages after our cursor, a
        // plain page refetch carries the full recent history. Merge deltas
        // into the rendered set so older bubbles stay on screen; a full page
        // replaces the set so server-side deletions disappear again.
        if (messages.size() >= PlainPageLimit) {
            _renderedMessages = messages;
        } else {
            QHash<qint64, QJsonObject> byId;
            byId.reserve(_renderedMessages.size() + messages.size());
            for (const auto &v : _renderedMessages) {
                const auto obj = v.toObject();
                byId.insert(messageIdOf(obj), obj);
            }
            for (const auto &v : messages) {
                const auto obj = v.toObject();
                byId.insert(messageIdOf(obj), obj);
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

    // The cursor may just have become valid (first page of a fresh room):
    // (re)arm the long-poll chain — every guard lives inside armLongPoll().
    armLongPoll();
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

    // The Talk API returns messages newest-first; render oldest→newest so the
    // latest message is always at the BOTTOM (WhatsApp-style).
    QDate lastDate;
    for (int i = messages.size() - 1; i >= 0; --i) {
        const auto msgVal = messages.at(i);
        const auto msgObj = msgVal.toObject();
        const auto actorId = msgObj.value(QStringLiteral("actorId")).toString();
        const auto isOwn = (actorId == _currentUserId);
        const auto timestamp = static_cast<qint64>(msgObj.value(QStringLiteral("timestamp")).toDouble());
        const auto msgDate = timestamp > 0 ? QDateTime::fromSecsSinceEpoch(timestamp).date() : QDate();

        // Date separator
        if (msgDate.isValid() && msgDate != lastDate) {
            lastDate = msgDate;
            auto *dateLabel = new QLabel(msgDate.toString(QStringLiteral("dddd, dd. MMMM yyyy")), _chatContainer);
            dateLabel->setObjectName(QStringLiteral("PanelPlaceholder"));
            dateLabel->setAlignment(Qt::AlignCenter);
            layout->addWidget(dateLabel);
        }

        auto *msgWidget = new TalkMessageWidget(isOwn, _chatContainer);
        msgWidget->setMessage(msgObj);
        layout->addWidget(msgWidget);
    }

    _chatScroll->setWidget(_chatContainer);
}

} // namespace OCC
