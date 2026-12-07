/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef CALLWINDOW_H
#define CALLWINDOW_H

#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <QVBoxLayout>
#include <QUrl>
#include <QWidget>

class QLabel;
class QPushButton;
class QScrollArea;
class QTimer;
class QAudioSink;
class QIODevice;

namespace OCC {

class TalkOcsApi;
class TalkSignalingClient;
#ifdef HAVE_GSTREAMER
class TalkMediaEngine;
#endif

/**
 * @brief Native call window — the single UI surface for the full call
 *        lifecycle (connecting, ringing, in-call, ended).
 *
 * Opens immediately when the user taps "Anrufen" (showing a connecting
 * state), starts the ringback tone once the call object exists on the
 * server, and switches to the connected view only when a remote
 * participant has actually joined the call. A camera toggle gates the
 * outgoing video stream and short chimes announce remote participants
 * joining or leaving. Ended calls show feedback briefly and close
 * themselves. When the call already runs in the room (joining an ongoing
 * call) the ringback is skipped.
 *
 * The window is a self-explanatory surface: a collapsible connection
 * protocol ("Verbindungsprotokoll") lists every join and media step with
 * timestamps (open while connecting/ringing, collapsed once media runs,
 * copyable for support tickets), failure rows carry the exact reason, and
 * the video area shows a placeholder until the first remote frame
 * arrives so it never looks broken-blank.
 */
class CallWindow : public QWidget
{
    Q_OBJECT
public:
    explicit CallWindow(TalkOcsApi *api, TalkSignalingClient *signaling,
                        const QString &token, const QString &displayName,
                        const QUrl &roomUrl, const QString &ownActorId = {},
                        bool callAlreadyRunning = false,
                        QWidget *parent = nullptr);
    ~CallWindow() override;

    /** Sets the room session id (from the REST join response). */
    void setRoomSessionId(const QString &sessionId);

    /** Pre-join mic toggle (web parity): starts the call with the mic button
     *  checked; the mute is applied to the media engine when it starts. */
    void setMicrophoneInitiallyMuted(bool muted);

    /** The room token this window is bound to. The owner panel can use it
     *  to detect a second call attempt for a room that already has a live
     *  window: windows close themselves 2.5 s after entering the ended
     *  state, so a window for a token existing at all means the call in
     *  that room is still alive on this client. */
    QString roomToken() const { return _token; }

private:
    enum class State { Connecting, Ringing, InCall, Ended };
    /** Live state of the native media transport, surfaced in the status
     *  line while in-call. */
    enum class MediaState { None, Connecting, Active, Error };
    /** Severity of a connection protocol row; drives the row color. */
    enum class ProtocolLevel { Info, Success, Warning, Danger };

    void buildUi(const QString &displayName);
    void setState(State state, const QString &error = {});
    void refreshParticipants();
    void updateTileRendering();
    void applyInCallState();
    /** Composes the in-call status line: connection word, media state and
     *  participant count. */
    void refreshInCallStatusLine();
    /** Appends one timestamped plain-text row to the connection protocol
     *  feed; the oldest rows are dropped beyond the ~100 entry cap. */
    void addProtocolEntry(const QString &message,
                          ProtocolLevel level = ProtocolLevel::Info);
    /** Shows or hides the protocol panel, keeping the footer toggle in
     *  sync; reopening scrolls to the newest entry. */
    void setProtocolPanelOpen(bool open);
    /** Shows the video placeholder while in-call without remote frames
     *  (initials of the first remote participant) and hides it otherwise. */
    void updateVideoPlaceholder();
    /** Actor ids of remote participants currently flagged in-call (self
     *  excluded). */
    QSet<QString> remoteInCallActorIds() const;
    /** Case-insensitive self check: signaling actor keys can diverge in
     *  casing/form from the REST actor id. */
    bool isSelfActor(const QString &actorId) const;
    /** Plays the join/leave chime when the remote in-call set changed
     *  between two participant updates; a no-op outside the in-call state. */
    void notifyInCallFlagChanges(const QSet<QString> &before);
    /** Plays a short two-tone chime at low amplitude: rising when a remote
     *  participant joined, falling when one left. */
    void playParticipantChime(bool joined);
    void stopChime();
    /** Arms the debounced watch that ends the call when every remote
     *  participant has left (they ended the call). */
    void startRemoteGoneWatch();
#ifdef HAVE_GSTREAMER
    /** Creates and starts the media engine once in-call AND the room
     *  session id is known; a no-op otherwise. */
    void maybeStartMediaEngine();
#endif
    void startRingTone();
    void stopRingTone();
    void leaveCallAndCleanup();
    void releaseRoomSession();
    void closeEvent(QCloseEvent *event) override;

    TalkOcsApi *_api = nullptr;
    TalkSignalingClient *_signaling = nullptr;
#ifdef HAVE_GSTREAMER
    TalkMediaEngine *_mediaEngine = nullptr;
#endif
    QString _token;
    QString _ownActorId;
    QString _roomSessionId;
    QUrl _roomUrl;
    State _state = State::Connecting;
    bool _callAlreadyRunning = false; //!< joining an already-running call: no ringback
    bool _callLeft = false;
    int _participantCount = 1;        //!< last known count shown in the status line
    MediaState _mediaState = MediaState::None;
    QHash<QString, QString> _names;    // actorId -> display name (REST)
    QHash<QString, int> _inCallFlags;  // actorId -> inCall bitmask (REST/signaling)
    /** Authoritative actor-id set from the REST participant fetches:
     *  signaling updates for keys outside this set are ignored, so a
     *  divergent signaling self key cannot count as remote. */
    QSet<QString> _restActorIds;
    QList<QPair<QString, bool>> _tiles; // ordered (name, inCall) snapshot

    QLabel *_titleLabel = nullptr;
    QLabel *_videoLabel = nullptr;
    QLabel *_durationLabel = nullptr;
    QLabel *_stateLabel = nullptr;
    QLabel *_stateDot = nullptr;
    QWidget *_mediaFallback = nullptr;
    QLabel *_fallbackText = nullptr; //!< fallback banner text; carries the pre-flight result when known
    QWidget *_videoPlaceholder = nullptr; //!< in-call video area placeholder until frames arrive
    QLabel *_videoPlaceholderAvatar = nullptr;
    QWidget *_protocolPanel = nullptr;
    QScrollArea *_protocolScroll = nullptr;
    QWidget *_protocolList = nullptr;
    QVBoxLayout *_protocolLayout = nullptr;
    QPushButton *_protocolButton = nullptr;      //!< footer toggle for the protocol panel
    QPushButton *_protocolCopyButton = nullptr;
    QWidget *_tilesArea = nullptr;
    QVBoxLayout *_tilesLayout = nullptr;
    QPushButton *_micButton = nullptr;
#ifdef HAVE_GSTREAMER
    QPushButton *_cameraButton = nullptr; //!< camera send toggle (engine builds only)
#endif
    QPushButton *_hangupButton = nullptr;
    QPushButton *_mediaButton = nullptr;
    QTimer *_durationTimer = nullptr;
    QTimer *_pollTimer = nullptr;
    QElapsedTimer _elapsed;
    QAudioSink *_ringSink = nullptr;
    QIODevice *_ringIo = nullptr;
    QTimer *_ringTimer = nullptr;
    qint64 _ringPhase = 0;
    QAudioSink *_chimeSink = nullptr;
    QIODevice *_chimeIo = nullptr;
    QTimer *_chimeTimer = nullptr;
    qint64 _chimePhase = 0;
    int _chimeGeneration = 0; //!< increments per chime; drain timers check currency
    bool _chimeJoin = false;
    bool _suppressRingTone = false; //!< next Ringing transition skips the ring tone
    bool _mediaRestartAttempted = false; //!< one engine restart after a mid-call error
    bool _sawRemoteInCall = false;       //!< at least one remote was in-call with us
    bool _remoteVideoSeen = false;       //!< first remote video frame has arrived
    QString _lastMediaError = {};        //!< exact reason of the last media failure (protocol/status)
    QString _statusOverride = {};        //!< non-empty: replaces the composed in-call status line
    QTimer *_remoteGoneTimer = nullptr;  //!< debounced "every remote left" watch
};

} // namespace OCC

#endif // CALLWINDOW_H
