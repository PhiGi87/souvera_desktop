/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TALKPANEL_H
#define TALKPANEL_H

#include <QWidget>
#include <QEvent>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QMetaObject>
#include <QPointer>
#include <QSet>
#include <QSplitter>
#include <QListView>
#include <QScrollArea>
#include <QTextEdit>
#include <QPushButton>
#include <QTimer>

namespace OCC {

class TalkConversationModel;
class EmojiPicker;
class TalkOcsApi;
class TalkSignalingClient;
class AccountState;

class TalkPanel : public QWidget
{
    Q_OBJECT
public:
    explicit TalkPanel(QWidget *parent = nullptr);
    ~TalkPanel() override = default;

    void setAccountState(AccountState *state);
    /** Joins the given room and starts/enters its call. @p muted starts the
     *  call with the microphone muted (pre-join toggle, web parity). */
    void joinCallForRoom(const QString &roomToken, bool muted = false);
    /** Selects and loads the room with the given token — notification
     *  click-through. When the conversation list has not delivered the room
     *  yet, the open is applied on the next conversation poll. */
    void openRoom(const QString &token);
    /** Stops polling (chat, conversations) and drops chat state — used
     *  during app shutdown. */
    void stopBackgroundWork();

signals:
    /** Sum of unreadMessages over all conversations, updated on every
     *  background conversation poll; 0 when state is cleared. */
    void unreadMessagesChanged(int total);
    /** A one-to-one room started a call (fast detection via the conversation
     *  poll). The receiver must guard against duplicate dialogs. */
    void incomingCallRequested(const QString &token, const QString &displayName);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void showEvent(QShowEvent *event) override;

private:
    void setupUi();
    void onConversationSelected();
    void sendMessage();
    /** Puts the panel into reply mode for the message with the given id:
     *  shows the quote bar above the input; the next send carries replyTo. */
    void startReply(qint64 messageId);
    /** Leaves reply mode and clears the quote bar. */
    void cancelReply();
    /** Removes the message from the rendered set (optimistic) and asks the
     *  server to delete it. */
    void deleteMessage(qint64 messageId);
    /** Selects the conversation row with the given token. Returns false
     *  when the model does not contain it (yet). */
    bool selectRoomInList(const QString &token);
    /** Starts (or joins) the selected room's call. @p muted joins with the
     *  microphone muted; the call window applies the mute locally — the
     *  server protocol has no muted flag. */
    void startCall(bool muted = false);
    /** Switches the call button between "Anrufen" and "Beitreten" based on
     *  whether the selected room currently has a running call. */
    void updateCallButtonText();
    void pollMessages();
    void pollConversations();
    void armLongPoll();
    void onLongPollCompleted(const QString &token, qint64 generation);
    void onLongPollFailed(const QString &token, qint64 generation);
    void onConversationsReceived(const QJsonArray &conversations);
    void onMessagesReceived(const QJsonArray &messages, const QString &token, bool isLongPollDelta);
    void rebuildChatArea(const QJsonArray &messages);
    void setApiStatus(const QString &message, bool isError = false);
    /** Marks the open room read up to the newest rendered message while
     *  the panel is visible (throttled per room by the newest marked id). */
    void markRoomReadIfVisible();

    QSplitter *_splitter = nullptr;
    QListView *_conversationList = nullptr;
    QScrollArea *_chatScroll = nullptr;
    QWidget *_chatContainer = nullptr;
    QLabel *_chatHeaderLabel = nullptr;
    QLabel *_apiStatusLabel = nullptr;
    QWidget *_replyBar = nullptr;  //!< quote bar above the input (reply mode)
    QLabel *_replyLabel = nullptr;
    QTextEdit *_messageInput = nullptr;
    QPushButton *_sendBtn = nullptr;
    QPushButton *_callBtn = nullptr;
    QPushButton *_callMuteBtn = nullptr; //!< joins muted (pre-join mic toggle)
    QTimer *_pollTimer = nullptr;
    QTimer *_longPollBackoffTimer = nullptr; //!< re-arms the chain after a failure
    QTimer *_convPollTimer = nullptr;        //!< 30s background conversation poll

    TalkConversationModel *_conversationModel = nullptr;
    EmojiPicker *_emojiPicker = nullptr;
    TalkOcsApi *_ocsApi = nullptr;
    TalkSignalingClient *_signaling = nullptr;
    QPointer<AccountState> _accountState;
    QPointer<class CallWindow> _callWindow;
    QMetaObject::Connection _callJoinedConn;  // single-shot join chain step 1
    QMetaObject::Connection _roomJoinedConn;  // single-shot join chain step 2

    QString _currentToken;
    qint64 _lastKnownId = 0;
    QString _pendingSentText; // draft restored when the async send fails
    QString _currentUserId;
    QJsonObject _replyTarget;   //!< message being replied to (empty = off)
    QString _pendingOpenToken;  //!< openRoom request waiting for the model

    // Long-poll chain state — one request in flight at a time.
    bool _longPollInFlight = false;
    int _longPollBackoffMs = 0;   //!< 0 = healthy; grows 2s→5s→10s on failures
    QString _longPollToken;       //!< room the in-flight/armed chain is for
    /** Bumped on account switches and shutdown. A long-poll completion for
     *  an older generation is stale and ignored, so it cannot free the
     *  CURRENT chain's slot (which would arm a second concurrent chain). */
    qint64 _longPollGeneration = 0;
    QJsonArray _renderedMessages; //!< chat content currently rendered (ascending ids)

    // Optimistic-delete and read-marker state.
    /** Message ids hidden from every merge and full-page replace until the
     *  delete is confirmed (a plain page no longer listing the id) or
     *  rejected (messageDeleteFailed re-renders it). Cleared with the room
     *  session, so an in-flight refetch cannot resurrect the bubble. */
    QSet<qint64> _pendingDeletedIds;
    /** Newest message id already marked read, per room token (throttle). */
    QHash<QString, qint64> _lastMarkReadByToken;

    // Background conversation poll state.
    QHash<QString, int> _lastUnreadByToken;    //!< unreadMessages of the previous poll
    QHash<QString, qint64> _lastCallStartByToken; //!< callStartTime seen per room
    bool _convBaselineDone = false;            //!< first poll is a silent baseline
    QString _callWindowToken;                  //!< room with an active call window
};

} // namespace OCC

#endif // TALKPANEL_H
