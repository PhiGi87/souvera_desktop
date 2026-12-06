/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "CallWindow.h"
#include "TalkOcsApi.h"
#include "TalkSignalingClient.h"
#ifdef HAVE_GSTREAMER
#include "TalkMediaEngine.h"
#endif

#include "settings/MediaDeviceSettings.h"
#include "theme/SouveraTheme.h"

#include <QCloseEvent>
#include <QColor>
#include <QDesktopServices>
#include <QHBoxLayout>
#include <QIODevice>
#include <QLabel>
#include <QMediaDevices>
#include <QPushButton>
#include <QScrollArea>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QAudioDevice>
#include <QAudioSink>
#include <QCameraDevice>
#include <QLoggingCategory>
#include <QSettings>

Q_LOGGING_CATEGORY(lcCallWindow, "souvera.talk.callwindow")

namespace OCC {

namespace {

constexpr int RingCycleMs = 5000;   // 1 s tone + 4 s silence (German ring)
constexpr int RingToneMs = 1000;
constexpr int RingChunkMs = 100;    // small write chunks to keep the UI thread free
constexpr int RingHz = 425;
constexpr int RingSampleRate = 48000;

constexpr int RemoteGoneDebounceMs = 6000; //!< >= the 5 s participants poll interval
constexpr int JoinWatchMs = 60 * 1000;     //!< nobody-joined watch for a stale join
constexpr int ChimeDrainMs = 300;          //!< grace before the chime sink is freed

constexpr double kTwoPi = 6.28318530717958647692;

// Generates the next RingChunkMs slice of the endless ring pattern
// (1 s tone with fade-in + 4 s silence) continuing at phase.
QByteArray makeRingChunk(qint64 &phase)
{
    const int samples = RingSampleRate * RingChunkMs / 1000;
    const qint64 cycleSamples = qint64(RingSampleRate) * RingCycleMs / 1000;
    const qint64 toneSamples = qint64(RingSampleRate) * RingToneMs / 1000;
    QByteArray data;
    data.resize(samples * 2);
    auto *out = reinterpret_cast<qint16 *>(data.data());
    for (int i = 0; i < samples; ++i, ++phase) {
        const qint64 inCycle = phase % cycleSamples;
        if (inCycle < toneSamples) {
            const double fade = qMin(1.0, double(inCycle) / (RingSampleRate / 100));
            out[i] = qint16(qSin(kTwoPi * RingHz * inCycle / RingSampleRate)
                            * 0.22 * 32767.0 * fade);
        } else {
            out[i] = 0;
        }
    }
    return data;
}

// Participant chime: a subtle two-tone cue (rising when a remote
// participant joined, falling when one left), played at low amplitude on
// the configured output device. Same chunked QAudioSink writer pattern as
// the ring tones.
constexpr int ChimeSampleRate = 48000;
constexpr int ChimeChunkMs = 100;
constexpr int ChimeToneMs = 120;   // duration of each of the two tones
constexpr int ChimeFadeMs = 10;
constexpr double ChimeAmplitude = 0.1;
constexpr double ChimeJoinHz1 = 587.33;  // D5 -> A5: rising pair
constexpr double ChimeJoinHz2 = 880.0;
constexpr double ChimeLeaveHz1 = 880.0;  // A5 -> D5: falling pair
constexpr double ChimeLeaveHz2 = 587.33;

// Generates the next ChimeChunkMs slice of the chime continuing at phase.
// The chime is complete once phase reaches the total sample count.
QByteArray makeChimeChunk(bool join, qint64 &phase)
{
    const int samples = ChimeSampleRate * ChimeChunkMs / 1000;
    const int toneSamples = ChimeSampleRate * ChimeToneMs / 1000;
    const int totalSamples = toneSamples * 2;
    const int fadeSamples = ChimeSampleRate * ChimeFadeMs / 1000;
    const double hz1 = join ? ChimeJoinHz1 : ChimeLeaveHz1;
    const double hz2 = join ? ChimeJoinHz2 : ChimeLeaveHz2;
    QByteArray data;
    data.resize(samples * 2);
    auto *out = reinterpret_cast<qint16 *>(data.data());
    for (int i = 0; i < samples; ++i, ++phase) {
        if (phase >= totalSamples) {
            out[i] = 0;
            continue;
        }
        const double hz = phase < toneSamples ? hz1 : hz2;
        const int inTone = int(phase % toneSamples);
        const double fade =
            qMin(1.0, double(inTone) / fadeSamples)
            * qMin(1.0, double(toneSamples - inTone) / fadeSamples);
        out[i] = qint16(qSin(kTwoPi * hz * phase / ChimeSampleRate)
                        * ChimeAmplitude * 32767.0 * fade);
    }
    return data;
}

} // namespace

CallWindow::CallWindow(TalkOcsApi *api, TalkSignalingClient *signaling,
                       const QString &token, const QString &displayName,
                       const QUrl &roomUrl, const QString &ownActorId,
                       bool callAlreadyRunning, QWidget *parent)
    : QWidget(parent, Qt::Window)
    , _api(api)
    , _signaling(signaling)
    , _token(token)
    , _ownActorId(ownActorId)
    , _roomUrl(roomUrl)
    , _callAlreadyRunning(callAlreadyRunning)
{
    setWindowTitle(QStringLiteral("Anruf \u2014 %1").arg(displayName));
    setAttribute(Qt::WA_DeleteOnClose);
    resize(520, 680);
    setObjectName(QStringLiteral("CallWindow"));

    buildUi(displayName);

    // Observe the join chain from TalkPanel (REST join -> signaling -> call).
    if (_api) {
        connect(_api, &TalkOcsApi::callStarted, this, [this](const QString &startedToken) {
            if (startedToken != _token) return;
            // The user may have hung up while the call was still being
            // created (Connecting phase): leave right away so the
            // join/leave race cannot strand a session in a call nobody is
            // watching anymore.
            if (_callLeft) {
                _api->leaveCall(_token);
                return;
            }
            // A freshly created call: the far end is ringing. Ring until
            // someone actually picks up (remote inCall flag), not just until
            // the call is created. When joining an already-running call
            // there is no ringback — the pickup detection below moves us
            // to in-call as soon as the participants fetch confirms it.
            if (!_callAlreadyRunning) {
                setState(State::Ringing);
            } else {
                // The running call we meant to join may have ended before
                // our join landed — our POST then created a fresh, empty
                // call. Staying in Connecting would never resolve: fall
                // through to the Ringing progression without the ring
                // tone. Pickup detection works as usual, and a 60 s watch
                // ends the attempt when nobody ever joins.
                _suppressRingTone = true;
                setState(State::Ringing);
                QTimer::singleShot(JoinWatchMs, this, [this]() {
                    if (_callLeft || _state == State::InCall
                        || _state == State::Ended) return;
                    if (!remoteInCallActorIds().isEmpty()) return;
                    qCInfo(lcCallWindow) << "Nobody joined the created call within 60 s, ending";
                    if (_api) {
                        _api->leaveCall(_token);
                        _callLeft = true;
                    }
                    setState(State::Ended,
                             QStringLiteral("Niemand ist dem Anruf beigetreten"));
                });
            }
        });
        connect(_api, &TalkOcsApi::participantsReceived, this,
                [this](const QString &token, const QVector<TalkParticipant> &participants) {
            if (token != _token) return;
            const auto before = remoteInCallActorIds();
            _names.clear();
            // The REST response is the authoritative participant list:
            // drop flag entries for actors that left the room entirely so
            // they cannot linger as phantom in-call participants (which
            // would keep the "everyone left" detection from ever firing).
            QSet<QString> freshActors;
            for (const auto &p : participants) {
                if (!p.actorId.isEmpty()) freshActors.insert(p.actorId);
            }
            for (auto it = _inCallFlags.begin(); it != _inCallFlags.end();) {
                if (!freshActors.contains(it.key())) {
                    it = _inCallFlags.erase(it);
                } else {
                    ++it;
                }
            }
            // REST is authoritative for actor ids: signaling updates are
            // filtered against this set below, so a signaling key that
            // diverges in casing/form cannot create phantom participants
            // (a divergent self key would otherwise count as remote and
            // premature-end a still-ringing call).
            _restActorIds = freshActors;
            QStringList flagDump;
            for (const auto &p : participants) {
                if (p.actorId.isEmpty()) continue;
                _names.insert(p.actorId, p.displayName);
                // The REST response carries live in-call flags — poll-based,
                // reliable even when signaling events use different casing.
                _inCallFlags.insert(p.actorId, p.inCall);
                flagDump.append(QStringLiteral("%1=%2").arg(p.actorId).arg(p.inCall));
            }
            qCInfo(lcCallWindow) << "Participants fetched:" << participants.size()
                                 << "flags:" << flagDump.join(QLatin1Char(','))
                                 << "self:" << _ownActorId
                                 << "state:" << int(_state);
            notifyInCallFlagChanges(before);
            updateTileRendering();
            applyInCallState();
        });
        connect(_api, &TalkOcsApi::callLeft, this, [this](const QString &token) {
            if (token != _token) return;
            _callLeft = true;
            // The call leave is confirmed server-side: now it is safe to
            // release the room session and signaling without generating a
            // second "left call" system message.
            releaseRoomSession();
        });
        connect(_api, &TalkOcsApi::apiError, this, [this](const QString &error) {
            // A hard failure before the call is really established ends the
            // attempt. In-call without a room session id means the REST join
            // never confirmed (joining a running call) — end it too; once
            // media runs, engine errors surface in the status line instead.
            if (_state == State::Connecting || _state == State::Ringing
                || (_state == State::InCall && _roomSessionId.isEmpty())) {
                // The call may already exist server-side (the join or the
                // start POST confirmed): leave it like the everyone-left
                // path does, otherwise the call strands with us as a silent
                // participant and releaseRoomSession would wait forever for
                // the callLeft that never comes.
                if (!_callLeft) {
                    _api->leaveCall(_token);
                    _callLeft = true;
                }
                setState(State::Ended, error);
            }
        });
        _api->fetchParticipants(_token);
    }
    if (_signaling) {
        connect(_signaling, &TalkSignalingClient::participantsChanged, this,
                [this](const QString &token, const QVector<TalkParticipant> &participants) {
            if (token != _token) return;
            const auto before = remoteInCallActorIds();
            for (const auto &p : participants) {
                if (p.actorId.isEmpty()) continue;
                // Signaling keys are not authoritative: only accept keys
                // the REST fetch also listed (until the first REST fetch
                // arrives there is nothing to compare against). The
                // case-insensitive self check below stays as a second
                // layer for the no-REST-yet window.
                if (!_restActorIds.isEmpty() && !_restActorIds.contains(p.actorId)) {
                    qCInfo(lcCallWindow) << "Ignoring signaling participant not in REST set:"
                                         << p.actorId;
                    continue;
                }
                _inCallFlags.insert(p.actorId, p.inCall);
                if (_names.value(p.actorId).isEmpty()) {
                    _names.insert(p.actorId, p.actorId);
                }
            }
            notifyInCallFlagChanges(before);
            updateTileRendering();
            applyInCallState();
        });
    }

    setState(State::Connecting);
}

CallWindow::~CallWindow()
{
    // Direct destruction (logout, account switch) bypasses closeEvent;
    // release the call and media here so the server state stays clean.
    leaveCallAndCleanup();
}

void CallWindow::setRoomSessionId(const QString &sessionId)
{
    _roomSessionId = sessionId;
#ifdef HAVE_GSTREAMER
    // The engine may already be waiting in-call for the session id (joining
    // a running call can reach the in-call state before the REST join
    // response arrives).
    maybeStartMediaEngine();
#endif
}

void CallWindow::setMicrophoneInitiallyMuted(bool muted)
{
    if (!muted || !_micButton) return;
    // The checked state is the single source of truth: the toggle handler
    // updates the icon, and the media engine receives the mute when it is
    // created (setMicrophoneEnabled after start()).
    _micButton->setChecked(true);
}

void CallWindow::buildUi(const QString &displayName)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // -- Header --
    auto *header = new QWidget(this);
    header->setObjectName(QStringLiteral("CallHeader"));
    auto *headerLayout = new QVBoxLayout(header);
    headerLayout->setContentsMargins(24, 20, 24, 16);
    headerLayout->setSpacing(4);

    auto *headerRow = new QHBoxLayout;
    _titleLabel = new QLabel(displayName, header);
    _titleLabel->setObjectName(QStringLiteral("CallTitle"));
    headerRow->addWidget(_titleLabel);
    headerRow->addStretch();
    _durationLabel = new QLabel(this);
    _durationLabel->setObjectName(QStringLiteral("CallDuration"));
    headerRow->addWidget(_durationLabel);
    headerLayout->addLayout(headerRow);

    auto *statusRow = new QHBoxLayout;
    statusRow->setSpacing(6);
    _stateDot = new QLabel(header);
    _stateDot->setObjectName(QStringLiteral("CallStateDot"));
    _stateDot->setFixedSize(10, 10);
    statusRow->addWidget(_stateDot);
    _stateLabel = new QLabel(header);
    _stateLabel->setObjectName(QStringLiteral("CallStatusLabel"));
    statusRow->addWidget(_stateLabel);
    statusRow->addStretch();
    headerLayout->addLayout(statusRow);

    layout->addWidget(header);

    // -- Remote video viewport --
    _videoLabel = new QLabel(this);
    _videoLabel->setObjectName(QStringLiteral("CallVideoView"));
    _videoLabel->setMinimumHeight(200);
    _videoLabel->setAlignment(Qt::AlignCenter);
    _videoLabel->setScaledContents(true);
    _videoLabel->hide();
    layout->addWidget(_videoLabel, 1);

    // -- No-GStreamer fallback: honest banner + browser hand-off --
    _mediaFallback = new QWidget(this);
    _mediaFallback->setObjectName(QStringLiteral("CallMediaFallback"));
    auto *fallbackLayout = new QVBoxLayout(_mediaFallback);
    fallbackLayout->setContentsMargins(24, 16, 24, 16);
    fallbackLayout->setSpacing(12);
    auto *fallbackText = new QLabel(
        QStringLiteral("Ton- und Video\u00FCbertragung sind auf diesem System nicht "
                       "verf\u00FCgbar. Der Anruf kann im Browser fortgef\u00FChrt werden."),
        _mediaFallback);
    fallbackText->setObjectName(QStringLiteral("CallFallbackText"));
    fallbackText->setWordWrap(true);
    fallbackText->setAlignment(Qt::AlignCenter);
    fallbackLayout->addWidget(fallbackText);
    auto *fallbackButton = new QPushButton(QStringLiteral("Im Browser \u00F6ffnen"), _mediaFallback);
    fallbackButton->setObjectName(QStringLiteral("CallFallbackButton"));
    connect(fallbackButton, &QPushButton::clicked, this, [this]() {
        QDesktopServices::openUrl(_roomUrl);
    });
    fallbackLayout->addWidget(fallbackButton);
    _mediaFallback->hide();
    layout->addWidget(_mediaFallback);

    // -- Participant tiles area --
    _tilesArea = new QWidget(this);
    _tilesArea->setObjectName(QStringLiteral("CallTilesArea"));
    _tilesLayout = new QVBoxLayout(_tilesArea);
    _tilesLayout->setContentsMargins(20, 12, 20, 12);
    _tilesLayout->setSpacing(8);
    _tilesLayout->addStretch();

    auto *scroll = new QScrollArea(this);
    scroll->setObjectName(QStringLiteral("PanelScroll"));
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(_tilesArea);
    layout->addWidget(scroll, 1);

    // -- Footer: mic | hang up | media --
    auto *footer = new QWidget(this);
    footer->setObjectName(QStringLiteral("CallFooter"));
    auto *footerLayout = new QHBoxLayout(footer);
    footerLayout->setContentsMargins(24, 12, 24, 20);
    footerLayout->setSpacing(16);

#ifdef HAVE_GSTREAMER
    // Camera toggle next to the mic (web parity). The Souvera icon set has
    // no video glyph yet, so a camera text glyph is used, matching the
    // emoji usage in the incoming call dialog. Checked = camera OFF, the
    // same "checked = muted" visual the mic button gets from the stylesheet.
    _cameraButton = new QPushButton(footer);
    _cameraButton->setObjectName(QStringLiteral("CallToggleButton"));
    _cameraButton->setFixedSize(56, 56);
    _cameraButton->setText(QStringLiteral("\U0001F4F7"));
    _cameraButton->setStyleSheet(QStringLiteral("font-size: 20px;"));
    _cameraButton->setToolTip(QStringLiteral("Kamera"));
    _cameraButton->setCheckable(true);
    _cameraButton->setAccessibleName(QStringLiteral("Kamera"));
    if (QMediaDevices::videoInputs().isEmpty()) {
        _cameraButton->setEnabled(false);
        _cameraButton->setToolTip(QStringLiteral("Keine Kamera verf\u00FCgbar"));
    }
    connect(_cameraButton, &QPushButton::toggled, this, [this](bool checked) {
        qCInfo(lcCallWindow) << "Camera toggled:" << (checked ? "off" : "on");
        _cameraButton->setText(checked ? QStringLiteral("\U0001F4F7\u0338")
                                       : QStringLiteral("\U0001F4F7"));
        if (_mediaEngine) {
            _mediaEngine->setCameraEnabled(!checked);
        }
    });
    footerLayout->addWidget(_cameraButton);
#endif
    _micButton = new QPushButton(footer);
    _micButton->setObjectName(QStringLiteral("CallToggleButton"));
    _micButton->setFixedSize(56, 56);
    _micButton->setIcon(SouveraTheme::instance()->icon(QStringLiteral("mic"), SouveraTheme::Color::TextPrimary));
    _micButton->setIconSize(QSize(24, 24));
    _micButton->setToolTip(QStringLiteral("Mikrofon"));
    _micButton->setCheckable(true);
    connect(_micButton, &QPushButton::toggled, this, [this](bool checked) {
        // Icon reflects the muted state even without a media engine.
        _micButton->setIcon(SouveraTheme::instance()->icon(
            checked ? QStringLiteral("mic-off") : QStringLiteral("mic"),
            SouveraTheme::Color::TextPrimary));
#ifdef HAVE_GSTREAMER
        if (_mediaEngine) {
            _mediaEngine->setMicrophoneEnabled(!checked);
        }
#endif
    });
    footerLayout->addWidget(_micButton);
    footerLayout->addStretch();

    _hangupButton = new QPushButton(footer);
    _hangupButton->setObjectName(QStringLiteral("CallHangupButton"));
    _hangupButton->setFixedSize(64, 64);
    _hangupButton->setIcon(SouveraTheme::instance()->icon(QStringLiteral("phone-off"), SouveraTheme::Color::TextPrimary));
    _hangupButton->setIconSize(QSize(28, 28));
    _hangupButton->setToolTip(QStringLiteral("Anruf beenden"));
    connect(_hangupButton, &QPushButton::clicked, this, [this]() {
        // Works in every state: cancels a still-ringing call too.
        if (_api && !_callLeft && _state != State::Ended) {
            _api->leaveCall(_token);
            _callLeft = true;
        }
        setState(State::Ended);
    });
    footerLayout->addWidget(_hangupButton);
    footerLayout->addStretch();

#ifndef HAVE_GSTREAMER
    // Browser hand-off button: only relevant without a native media engine —
    // with the engine present there is nothing to hand off (and opening the
    // web client would leave the native call dangling).
    _mediaButton = new QPushButton(footer);
    _mediaButton->setObjectName(QStringLiteral("CallToggleButton"));
    _mediaButton->setFixedSize(56, 56);
    _mediaButton->setIcon(SouveraTheme::instance()->icon(QStringLiteral("volume-2"), SouveraTheme::Color::TextPrimary));
    _mediaButton->setIconSize(QSize(24, 24));
    _mediaButton->setToolTip(QStringLiteral("Ton & Bild im Browser"));
    connect(_mediaButton, &QPushButton::clicked, this, [this]() {
        QDesktopServices::openUrl(_roomUrl);
    });
    footerLayout->addWidget(_mediaButton);
#endif
    layout->addWidget(footer);

    // -- Timers --
    _durationTimer = new QTimer(this);
    _durationTimer->setInterval(1000);
    connect(_durationTimer, &QTimer::timeout, this, [this]() {
        const auto secs = _elapsed.elapsed() / 1000;
        _durationLabel->setText(QStringLiteral("%1:%2:%3")
            .arg(secs / 3600, 2, 10, QLatin1Char('0'))
            .arg((secs / 60) % 60, 2, 10, QLatin1Char('0'))
            .arg(secs % 60, 2, 10, QLatin1Char('0')));
    });

    _pollTimer = new QTimer(this);
    _pollTimer->setInterval(2000);
    connect(_pollTimer, &QTimer::timeout, this, [this]() {
        // Poll in every active state: the ring-to-connected switch depends
        // on the REST inCall flags — during Ringing nobody has picked up
        // yet, so signaling-only detection would leave us ringing forever.
        if (_api && (_state == State::Connecting || _state == State::Ringing
                     || _state == State::InCall)) {
            _api->fetchParticipants(_token);
        }
    });
    _pollTimer->start();
}

void CallWindow::setState(State state, const QString &error)
{
    if (_state == State::InCall && state != State::InCall) {
        // Transitioning away from an active call: stop the timer.
        _durationTimer->stop();
    }
    _state = state;
    if (_pollTimer) {
        // Fast pickup detection while connecting/ringing, relaxed once in.
        _pollTimer->setInterval(state == State::InCall ? 5000 : 2000);
    }
    const auto *theme = SouveraTheme::instance();

    switch (state) {
    case State::Connecting:
        _stateDot->setStyleSheet(
            QStringLiteral("background: %1; border-radius: 5px;")
            .arg(theme->color(SouveraTheme::Color::Warning).name()));
        _stateLabel->setText(QStringLiteral("Verbinde\u2026"));
        break;
    case State::Ringing:
        _stateDot->setStyleSheet(
            QStringLiteral("background: %1; border-radius: 5px;")
            .arg(theme->color(SouveraTheme::Color::Warning).name()));
        _stateLabel->setText(QStringLiteral("Klingelt\u2026"));
        // Ring tone unless suppressed: the stale-join path (joining an
        // already-running call that died) waits here Ringing-like without
        // a ringback.
        if (_suppressRingTone) {
            _suppressRingTone = false;
        } else {
            startRingTone();
        }
        // The call was created — a remote participant may already be in
        // (accepting side): check flags right away instead of waiting for
        // the next poll.
        applyInCallState();
        break;
    case State::InCall:
        stopRingTone();
        _elapsed.start();
        _durationTimer->start();
        _stateDot->setStyleSheet(
            QStringLiteral("background: %1; border-radius: 5px;")
            .arg(theme->color(SouveraTheme::Color::Success).name()));
#ifdef HAVE_GSTREAMER
        _mediaState = MediaState::Connecting;
        maybeStartMediaEngine();
#else
        // No media engine on this platform: be honest about it and offer
        // the browser hand-off instead of a silently dead call.
        _mediaFallback->show();
#endif
        refreshInCallStatusLine();
        break;
    case State::Ended:
        stopRingTone();
        stopChime();
        _durationTimer->stop();
        if (_remoteGoneTimer) _remoteGoneTimer->stop();
        _stateDot->setStyleSheet(
            QStringLiteral("background: %1; border-radius: 5px;")
            .arg(theme->color(SouveraTheme::Color::Danger).name()));
        _stateLabel->setText(error.isEmpty()
            ? QStringLiteral("Anruf beendet") : error);
        // Brief feedback, then close the window on its own.
        QTimer::singleShot(2500, this, [this]() {
            if (_state == State::Ended) close();
        });
        break;
    }
}

void CallWindow::applyInCallState()
{
    // Connected means: at least one participant other than ourselves is
    // in the call (inCall bitmask != 0). Self is excluded by actor id.
    int remoteCount = 0;
    for (auto it = _inCallFlags.cbegin(); it != _inCallFlags.cend(); ++it) {
        if (it.value() == 0) continue;
        if (isSelfActor(it.key())) continue;
        ++remoteCount;
    }
    _participantCount = remoteCount + 1;
    if (remoteCount > 0 && (_state == State::Connecting || _state == State::Ringing)) {
        qCInfo(lcCallWindow) << "Remote participant picked up, switching to in-call";
        setState(State::InCall);
    } else if (_state == State::InCall) {
        refreshInCallStatusLine();
    }
    if (_state == State::InCall) {
        if (remoteCount > 0) {
            _sawRemoteInCall = true;
            if (_remoteGoneTimer) _remoteGoneTimer->stop();
        } else if (_sawRemoteInCall && !_callLeft) {
            // In-call alone after someone was here: they will have ended
            // the call — arm the debounced end (startRemoteGoneWatch).
            startRemoteGoneWatch();
        } else if (_remoteGoneTimer) {
            _remoteGoneTimer->stop();
        }
    }
}

void CallWindow::startRemoteGoneWatch()
{
    // Debounced: one flag gap (server-side list race) must not end the
    // call; the watch re-checks the live flags when it fires.
    if (!_remoteGoneTimer) {
        _remoteGoneTimer = new QTimer(this);
        _remoteGoneTimer->setSingleShot(true);
        connect(_remoteGoneTimer, &QTimer::timeout, this, [this]() {
            if (_state != State::InCall || _callLeft) return;
            if (!remoteInCallActorIds().isEmpty()) return;
            qCInfo(lcCallWindow) << "All remote participants left, ending call";
            // Leave like the hangup button does: the call still exists
            // server-side (we are its last participant) and setState
            // would otherwise skip the leave.
            if (_api) {
                _api->leaveCall(_token);
                _callLeft = true;
            }
            setState(State::Ended,
                     QStringLiteral("Teilnehmer haben den Anruf beendet"));
        });
    }
    // 6 s — comfortably above the 5 s participants poll interval so one
    // missed poll update cannot end a live call.
    _remoteGoneTimer->start(RemoteGoneDebounceMs);
}

void CallWindow::refreshInCallStatusLine()
{
    QString mediaPart;
    switch (_mediaState) {
    case MediaState::Connecting:
        mediaPart = QStringLiteral("Verbinde Medien\u2026");
        break;
    case MediaState::Active:
        mediaPart = QStringLiteral("Medien aktiv");
        break;
    case MediaState::Error:
        mediaPart = QStringLiteral("Medien fehlen \u2014 Ger\u00E4t pr\u00FCfen");
        break;
    case MediaState::None:
        break;
    }
    auto text = QStringLiteral("Verbunden");
    if (!mediaPart.isEmpty()) {
        text += QStringLiteral(" \u2014 ") + mediaPart;
    }
    text += QStringLiteral(" \u2014 %1 im Gespr\u00E4ch").arg(_participantCount);
    _stateLabel->setText(text);
}

bool CallWindow::isSelfActor(const QString &actorId) const
{
    return !_ownActorId.isEmpty()
        && actorId.compare(_ownActorId, Qt::CaseInsensitive) == 0;
}

QSet<QString> CallWindow::remoteInCallActorIds() const
{
    QSet<QString> actors;
    for (auto it = _inCallFlags.cbegin(); it != _inCallFlags.cend(); ++it) {
        if (it.value() == 0) continue;
        if (isSelfActor(it.key())) continue;
        actors.insert(it.key());
    }
    return actors;
}

void CallWindow::notifyInCallFlagChanges(const QSet<QString> &before)
{
    // Web parity: subtle chimes only for remote changes during an active
    // call — never for the pickup transition itself (state was not yet
    // in-call when the flags changed) and never for self.
    if (_state != State::InCall) return;
    const auto after = remoteInCallActorIds();
    int joined = 0;
    int left = 0;
    for (const auto &actor : after) {
        if (!before.contains(actor)) ++joined;
    }
    for (const auto &actor : before) {
        if (!after.contains(actor)) ++left;
    }
    if (joined > 0) {
        playParticipantChime(true);
    } else if (left > 0) {
        playParticipantChime(false);
    }
}

void CallWindow::playParticipantChime(bool joined)
{
    // A chime already playing is simply restarted: overlapping identical
    // cues would be more annoying than the tiny gap this can produce.
    stopChime();
    const int generation = ++_chimeGeneration;
    QAudioFormat format;
    format.setSampleRate(ChimeSampleRate);
    format.setChannelCount(1);
    format.setSampleFormat(QAudioFormat::Int16);
    // Same output device as the ring tones and the media engine sinks.
    const QAudioDevice device = MediaDeviceSettings::outputDevice();
    _chimeSink = new QAudioSink(device, format, this);
    _chimeIo = _chimeSink->start();
    if (!_chimeIo) {
        qCWarning(lcCallWindow) << "Participant chime failed to start";
        delete _chimeSink;
        _chimeSink = nullptr;
        return;
    }
    _chimeJoin = joined;
    _chimePhase = 0;
    // Prime the sink with a couple of chunks before the timer starts:
    // buffer headroom against UI-load clicks.
    _chimeIo->write(makeChimeChunk(_chimeJoin, _chimePhase));
    _chimeIo->write(makeChimeChunk(_chimeJoin, _chimePhase));
    _chimeTimer = new QTimer(this);
    _chimeTimer->setInterval(ChimeChunkMs);
    const int totalSamples = ChimeSampleRate * ChimeToneMs * 2 / 1000;
    connect(_chimeTimer, &QTimer::timeout, this, [this, totalSamples, generation]() {
        if (!_chimeIo) return;
        _chimeIo->write(makeChimeChunk(_chimeJoin, _chimePhase));
        if (_chimePhase >= totalSamples) {
            // Done writing: stop feeding and free the sink once the last
            // chunk has drained instead of cutting it off mid-tone. The
            // generation guard keeps a stale drain timer of a superseded
            // chime from stopping a newer one.
            _chimeTimer->stop();
            QTimer::singleShot(ChimeDrainMs, this, [this, generation]() {
                if (generation == _chimeGeneration) stopChime();
            });
        }
    });
    _chimeTimer->start();
    qCInfo(lcCallWindow) << "Participant chime:" << (joined ? "join" : "leave");
}

void CallWindow::stopChime()
{
    if (_chimeTimer) {
        _chimeTimer->stop();
        delete _chimeTimer;
        _chimeTimer = nullptr;
    }
    if (_chimeIo) {
        _chimeIo->close();
        _chimeIo = nullptr;
    }
    if (_chimeSink) {
        _chimeSink->stop();
        delete _chimeSink;
        _chimeSink = nullptr;
    }
}

#ifdef HAVE_GSTREAMER
void CallWindow::maybeStartMediaEngine()
{
    if (_mediaEngine) return;
    if (_state != State::InCall) return;
    // The MCU flow needs the room session id from the REST join response;
    // joining a running call can reach the in-call state before it arrived.
    if (_roomSessionId.isEmpty()) return;

    // Start the media engine (audio + video over HPB signaling).
    _mediaEngine = new TalkMediaEngine(_signaling, this);
    connect(_mediaEngine, &TalkMediaEngine::mediaConnected, this, [this]() {
        _mediaState = MediaState::Active;
        refreshInCallStatusLine();
    });
    connect(_mediaEngine, &TalkMediaEngine::errorOccurred, this,
            [this](const QString &msg) {
        qCWarning(lcCallWindow) << "Media engine error:" << msg;
        if (_state != State::InCall || _callLeft) return;
        if (_mediaRestartAttempted) {
            // The restart already failed once: stay in the error state
            // instead of retry-looping.
            _mediaState = MediaState::Error;
            refreshInCallStatusLine();
            return;
        }
        // Resilience for device hiccups (unplugged headset, USB camera
        // re-enumeration): rebuild the pipeline once after a short pause.
        _mediaRestartAttempted = true;
        _mediaState = MediaState::Connecting;
        refreshInCallStatusLine();
        QTimer::singleShot(2000, this, [this]() {
            if (_state != State::InCall || _callLeft || !_mediaEngine) return;
            qCInfo(lcCallWindow) << "Restarting media engine once after error";
            _mediaEngine->stop();
            _mediaEngine->start(_token, _roomSessionId);
            // The fresh pipeline starts unmuted/unfiltered: re-apply the
            // current toggle states.
            _mediaEngine->setMicrophoneEnabled(!_micButton->isChecked());
            if (_cameraButton) {
                _mediaEngine->setCameraEnabled(!_cameraButton->isChecked());
            }
            _mediaState = MediaState::Connecting;
            refreshInCallStatusLine();
        });
    });
    connect(_mediaEngine, &TalkMediaEngine::remoteVideoFrame, this, [this](const QImage &frame) {
        _videoLabel->setPixmap(QPixmap::fromImage(frame));
        _videoLabel->show();
    });
    _mediaEngine->start(_token, _roomSessionId);
    // Apply the pre-join mute ("Stumm beitreten"): start() builds the
    // pipeline synchronously, so the mute reaches the audio source. The
    // camera gate state is applied to the video valve the same way.
    _mediaEngine->setMicrophoneEnabled(!_micButton->isChecked());
    if (_cameraButton) {
        _mediaEngine->setCameraEnabled(!_cameraButton->isChecked());
    }
}
#endif

void CallWindow::updateTileRendering()
{
    // Clear existing tiles (keep the trailing stretch).
    while (_tilesLayout->count() > 1) {
        auto *item = _tilesLayout->takeAt(0);
        if (auto *w = item->widget()) w->deleteLater();
        delete item;
    }

    const auto *theme = SouveraTheme::instance();
    const auto inCallColor = theme->color(SouveraTheme::Color::Success).name();
    const auto surfaceColor = theme->color(SouveraTheme::Color::Surface).name();
    const auto borderColor = theme->color(SouveraTheme::Color::Border).name();

    // Render in-call participants first, then the rest, matching the
    // order the caller sees in the official clients.
    QList<QString> inCallActors;
    QList<QString> otherActors;
    for (auto it = _names.cbegin(); it != _names.cend(); ++it) {
        if (_inCallFlags.value(it.key()) != 0) {
            inCallActors.append(it.key());
        } else {
            otherActors.append(it.key());
        }
    }

    for (const auto &actorId : inCallActors + otherActors) {
        const auto inCall = _inCallFlags.value(actorId) != 0;
        const auto name = _names.value(actorId);
        const auto initial = name.left(1).toUpper();

        auto *tile = new QFrame(_tilesArea);
        tile->setObjectName(QStringLiteral("CallTile"));
        tile->setFixedHeight(64);
        auto *tileLayout = new QHBoxLayout(tile);
        tileLayout->setContentsMargins(12, 8, 12, 8);
        tileLayout->setSpacing(12);

        // Avatar circle with initials
        auto *avatar = new QLabel(initial, tile);
        avatar->setObjectName(QStringLiteral("CallAvatar"));
        avatar->setFixedSize(40, 40);
        avatar->setAlignment(Qt::AlignCenter);
        tileLayout->addWidget(avatar);

        auto *nameLabel = new QLabel(name, tile);
        nameLabel->setObjectName(QStringLiteral("CallTileName"));
        tileLayout->addWidget(nameLabel, 1);

        // In-call indicator dot
        auto *dot = new QLabel(tile);
        dot->setFixedSize(10, 10);
        dot->setStyleSheet(QStringLiteral(
            "background: %1; border-radius: 5px;").arg(
            inCall ? inCallColor : QStringLiteral("transparent")));
        dot->setToolTip(inCall ? QStringLiteral("Im Gespr\u00E4ch") : QString());
        tileLayout->addWidget(dot);

        tile->setStyleSheet(QStringLiteral(
            "QFrame#CallTile { background: %1; border: 1px solid %2;"
            " border-radius: 12px; }"
            "QLabel#CallAvatar { background: %3; color: %4; border-radius: 20px;"
            " font-weight: 600; font-size: 16px; }"
            "QLabel#CallTileName { color: %4; font-size: 13px; font-weight: 500; }")
            .arg(surfaceColor, borderColor,
                 theme->color(SouveraTheme::Color::SurfaceHover).name(),
                 theme->color(SouveraTheme::Color::TextPrimary).name()));

        _tilesLayout->insertWidget(_tilesLayout->count() - 1, tile);
    }
}

void CallWindow::startRingTone()
{
    if (_ringSink) return;
    QAudioFormat format;
    format.setSampleRate(RingSampleRate);
    format.setChannelCount(1);
    format.setSampleFormat(QAudioFormat::Int16);
    // Honor the output device the user picked in Audio & Video settings.
    const QAudioDevice device = MediaDeviceSettings::outputDevice();
    _ringSink = new QAudioSink(device, format, this);
    _ringIo = _ringSink->start();
    if (!_ringIo) {
        qCWarning(lcCallWindow) << "Ring tone failed to start";
        delete _ringSink;
        _ringSink = nullptr;
        return;
    }
    qCInfo(lcCallWindow) << "Ring tone playing on device:" << device.description();
    // Prime the sink with a few chunks before the timer starts: under UI
    // load a bare 100 ms feed underruns and clicks.
    for (int i = 0; i < 3; ++i) {
        _ringIo->write(makeRingChunk(_ringPhase));
    }
    // Feed small chunks on a short timer so writes never block the UI thread.
    _ringTimer = new QTimer(this);
    _ringTimer->setInterval(RingChunkMs);
    connect(_ringTimer, &QTimer::timeout, this, [this]() {
        if (_ringIo) _ringIo->write(makeRingChunk(_ringPhase));
    });
    _ringTimer->start();
}

void CallWindow::stopRingTone()
{
    if (_ringTimer) {
        _ringTimer->stop();
        delete _ringTimer;
        _ringTimer = nullptr;
    }
    if (_ringIo) {
        _ringIo->close();
        _ringIo = nullptr;
    }
    if (_ringSink) {
        _ringSink->stop();
        delete _ringSink;
        _ringSink = nullptr;
    }
}

void CallWindow::leaveCallAndCleanup()
{
    // Web-app hangup flow (signaling.js): leaving the call is ONLY the
    // DELETE call/{token}. The room session release and the signaling
    // bye follow once the server confirms via callLeft — releasing them
    // earlier makes the server emit a second "left call" chat message.
    if (!_callLeft && _api && _state != State::Ended) {
        _api->leaveCall(_token);
        _callLeft = true;
    }
#ifdef HAVE_GSTREAMER
    if (_mediaEngine) {
        _mediaEngine->stop();
    }
#endif
    stopRingTone();
    stopChime();
}

void CallWindow::releaseRoomSession()
{
    // Runs after the call leave is confirmed (callLeft signal): the
    // participant is no longer in the call, so releasing the room
    // session and disconnecting signaling cannot generate another
    // "left call" system message.
    if (_api) {
        _api->leaveRoomSession(_token);
    }
    // Only release the shared signaling client when it is still holding
    // THIS room: a second call that joined another room owns the client
    // now, and a stale bye would close the websocket the new call depends
    // on (the deferred callLeft of the old window can land after the new
    // join).
    if (_signaling && _signaling->currentRoomToken() == _token) {
        _signaling->leaveRoom();
    }
}

void CallWindow::closeEvent(QCloseEvent *event)
{
    leaveCallAndCleanup();
    QWidget::closeEvent(event);
}

} // namespace OCC
