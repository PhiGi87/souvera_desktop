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
            // A freshly created call: the far end is ringing. Ring until
            // someone actually picks up (remote inCall flag), not just until
            // the call is created. When joining an already-running call
            // there is no ringback — the pickup detection below moves us
            // to in-call as soon as the participants fetch confirms it.
            if (!_callAlreadyRunning) {
                setState(State::Ringing);
            }
        });
        connect(_api, &TalkOcsApi::participantsReceived, this,
                [this](const QString &token, const QVector<TalkParticipant> &participants) {
            if (token != _token) return;
            _names.clear();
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
                setState(State::Ended, error);
            }
        });
        _api->fetchParticipants(_token);
    }
    if (_signaling) {
        connect(_signaling, &TalkSignalingClient::participantsChanged, this,
                [this](const QString &token, const QVector<TalkParticipant> &participants) {
            if (token != _token) return;
            for (const auto &p : participants) {
                if (p.actorId.isEmpty()) continue;
                _inCallFlags.insert(p.actorId, p.inCall);
                if (_names.value(p.actorId).isEmpty()) {
                    _names.insert(p.actorId, p.actorId);
                }
            }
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
        startRingTone();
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
        _durationTimer->stop();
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
        if (!_ownActorId.isEmpty() && it.key() == _ownActorId) continue;
        ++remoteCount;
    }
    _participantCount = remoteCount + 1;
    if (remoteCount > 0 && (_state == State::Connecting || _state == State::Ringing)) {
        qCInfo(lcCallWindow) << "Remote participant picked up, switching to in-call";
        setState(State::InCall);
    } else if (_state == State::InCall) {
        refreshInCallStatusLine();
    }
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
        _mediaState = MediaState::Error;
        refreshInCallStatusLine();
    });
    connect(_mediaEngine, &TalkMediaEngine::remoteVideoFrame, this, [this](const QImage &frame) {
        _videoLabel->setPixmap(QPixmap::fromImage(frame));
        _videoLabel->show();
    });
    _mediaEngine->start(_token, _roomSessionId);
    // Apply the pre-join mute ("Stumm beitreten"): start() builds the
    // pipeline synchronously, so the mute reaches the audio source.
    _mediaEngine->setMicrophoneEnabled(!_micButton->isChecked());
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
            " border-radius: 10px; }"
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
    if (_signaling) {
        _signaling->leaveRoom();
    }
}

void CallWindow::closeEvent(QCloseEvent *event)
{
    leaveCallAndCleanup();
    QWidget::closeEvent(event);
}

} // namespace OCC
