/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "TalkMediaEngine.h"

#ifdef HAVE_GSTREAMER

#include "TalkSignalingClient.h"
#include "settings/MediaDeviceSettings.h"

#include <QImage>
#include <QLoggingCategory>
#include <QTimer>

#include <gst/app/app.h>
#include <gst/gst.h>
#include <gst/sdp/sdp.h>
#include <gst/webrtc/webrtc.h>

Q_LOGGING_CATEGORY(lcTalkMediaEngine, "souvera.talk.mediaengine", QtInfoMsg)

namespace OCC {

namespace {
constexpr auto kWebrtcbinName = "talk-sendrecv";
constexpr auto kVideoAppsinkName = "remote-video-sink";
constexpr auto kVideoValveName = "video-valve";
constexpr double kTwoPi = 6.28318530717958647692;

// Per-session context threaded through the promise callbacks: the MCU uses
// one WebRTC session per stream (publisher + one subscriber per remote
// participant), so every callback must know WHICH webrtcbin it serves.
struct WbCtx
{
    TalkMediaEngine *self = nullptr;
    GstElement *wb = nullptr;
    // set-remote-description processes the description asynchronously;
    // it must stay alive until the promise fires.
    GstWebRTCSessionDescription *remoteDesc = nullptr;
};

// Match quality between the configured device description and a GStreamer
// device display name; higher values beat lower ones when several devices
// match.
enum class DeviceMatchQuality { None = 0, Simplified = 1, Contains = 2, Exact = 3 };

// Simplified comparison form of a device name: every non-alphanumeric
// character becomes a separator, whitespace runs collapse, lowercase.
QString simplifiedDeviceName(const QString &name)
{
    QString stripped;
    stripped.reserve(name.size());
    for (const QChar ch : name) {
        stripped.append(ch.isLetterOrNumber() ? ch : QLatin1Char(' '));
    }
    return stripped.simplified().toLower();
}

// Best-match quality between the device description the user picked in
// Audio & Video settings and a GStreamer device display name: exact
// equality wins over containment, which wins over simplified containment
// (both case-insensitive).
DeviceMatchQuality matchDeviceName(const QString &wanted, const QString &display)
{
    const QString wantedLower = wanted.trimmed().toLower();
    const QString displayLower = display.trimmed().toLower();
    if (wantedLower.isEmpty() || displayLower.isEmpty()) {
        return DeviceMatchQuality::None;
    }
    if (wantedLower == displayLower) {
        return DeviceMatchQuality::Exact;
    }
    if (displayLower.contains(wantedLower) || wantedLower.contains(displayLower)) {
        return DeviceMatchQuality::Contains;
    }
    const QString wantedSimplified = simplifiedDeviceName(wanted);
    const QString displaySimplified = simplifiedDeviceName(display);
    if (!wantedSimplified.isEmpty() && !displaySimplified.isEmpty()
        && (displaySimplified.contains(wantedSimplified)
            || wantedSimplified.contains(displaySimplified))) {
        return DeviceMatchQuality::Simplified;
    }
    return DeviceMatchQuality::None;
}

// Human-readable direction for the device-selection log lines.
QString deviceRoleForLog(bool audio, bool sink)
{
    if (audio) return sink ? QStringLiteral("output") : QStringLiteral("input");
    return QStringLiteral("camera");
}

// Human-readable ICE connection state for the diagnostic log lines.
const char *iceConnectionStateName(GstWebRTCICEConnectionState state)
{
    switch (state) {
    case GST_WEBRTC_ICE_CONNECTION_STATE_NEW: return "new";
    case GST_WEBRTC_ICE_CONNECTION_STATE_CHECKING: return "checking";
    case GST_WEBRTC_ICE_CONNECTION_STATE_CONNECTED: return "connected";
    case GST_WEBRTC_ICE_CONNECTION_STATE_COMPLETED: return "completed";
    case GST_WEBRTC_ICE_CONNECTION_STATE_FAILED: return "failed";
    case GST_WEBRTC_ICE_CONNECTION_STATE_DISCONNECTED: return "disconnected";
    case GST_WEBRTC_ICE_CONNECTION_STATE_CLOSED: return "closed";
    default: return "unknown";
    }
}
} // namespace

TalkMediaEngine::TalkMediaEngine(TalkSignalingClient *signaling, QObject *parent)
    : QObject(parent)
    , _signaling(signaling)
{
    if (_signaling) {
        connect(_signaling, &TalkSignalingClient::mediaMessageReceived,
                this, &TalkMediaEngine::handleSignalingMessage);
        connect(this, &TalkMediaEngine::sendSignalingMessage, this,
                [this](const QJsonObject &data) {
            if (_signaling) _signaling->sendMediaMessage(data);
        });
    }
}

TalkMediaEngine::~TalkMediaEngine()
{
    stop();
}

void TalkMediaEngine::start(const QString &roomToken, const QString &roomSessionId)
{
    _roomToken = roomToken;
    _roomSessionId = roomSessionId;
    buildPipeline();
}

void TalkMediaEngine::stop()
{
    destroyPipeline();
    if (_mediaConnected) {
        _mediaConnected = false;
        emit mediaStopped();
    }
}

void TalkMediaEngine::setMicrophoneEnabled(bool enabled)
{
    _micEnabled = enabled;
    if (_pipeline) {
        auto *src = gst_bin_get_by_name(GST_BIN(_pipeline), "audio-src");
        if (src) {
            g_object_set(src, "mute", !enabled, nullptr);
            gst_object_unref(src);
        }
    }
}

void TalkMediaEngine::setCameraEnabled(bool enabled)
{
    if (_cameraEnabled == enabled) return;
    _cameraEnabled = enabled;
    qCInfo(lcTalkMediaEngine) << "Camera send"
                              << (enabled ? "enabled" : "disabled (valve drops buffers)");
    if (!_pipeline) return;
    auto *valve = gst_bin_get_by_name(GST_BIN(_pipeline), kVideoValveName);
    if (!valve) {
        // No camera source in this pipeline (the video branch was not
        // built): nothing to gate.
        return;
    }
    g_object_set(valve, "drop", gboolean(!enabled), nullptr);
    gst_object_unref(valve);
}

gboolean TalkMediaEngine::onBusMessageCb(GstBus *, GstMessage *msg, gpointer user_data)
{
    auto *self = static_cast<TalkMediaEngine *>(user_data);
    switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_ERROR: {
        GError *err = nullptr;
        gchar *debug = nullptr;
        gst_message_parse_error(msg, &err, &debug);
        qCCritical(lcTalkMediaEngine) << "Pipeline error from"
            << GST_OBJECT_NAME(msg->src) << ":" << (err ? err->message : "unknown")
            << (debug ? debug : "");
        if (err) g_error_free(err);
        if (debug) g_free(debug);
        QMetaObject::invokeMethod(self, [self]() {
            if (self) emit self->errorOccurred(QStringLiteral("Medien-Pipeline-Fehler"));
        }, Qt::QueuedConnection);
        break;
    }
    case GST_MESSAGE_WARNING: {
        GError *err = nullptr;
        gchar *debug = nullptr;
        gst_message_parse_warning(msg, &err, &debug);
        qCWarning(lcTalkMediaEngine) << "Pipeline warning from"
            << GST_OBJECT_NAME(msg->src) << ":" << (err ? err->message : "unknown")
            << (debug ? debug : "");
        if (err) g_error_free(err);
        if (debug) g_free(debug);
        break;
    }
    default:
        break;
    }
    return TRUE;
}

void TalkMediaEngine::buildPipeline()
{
    if (_pipeline) return;

    // GStreamer must be initialized before any factory call — without this
    // every gst_element_factory_make fails its gst_is_initialized assertion
    // and the engine silently produces no media at all.
    if (!gst_is_initialized()) {
        GError *err = nullptr;
        if (!gst_init_check(nullptr, nullptr, &err)) {
            qCCritical(lcTalkMediaEngine) << "gst_init failed:"
                                          << (err ? err->message : "unknown error");
            if (err) g_error_free(err);
            emit errorOccurred(QStringLiteral("GStreamer konnte nicht initialisiert werden."));
            return;
        }
    }

    _pipeline = gst_pipeline_new(nullptr);
    _webrtcbin = gst_element_factory_make("webrtcbin", kWebrtcbinName);
    if (!_webrtcbin || !_pipeline) {
        qCCritical(lcTalkMediaEngine) << "Failed to create webrtcbin";
        emit errorOccurred(QStringLiteral("GStreamer webrtcbin nicht verf\u00FCgbar."));
        if (_pipeline) { gst_object_unref(_pipeline); _pipeline = nullptr; }
        if (_webrtcbin) { gst_object_unref(_webrtcbin); _webrtcbin = nullptr; }
        return;
    }

    g_object_set_data_full(G_OBJECT(_webrtcbin), "engine-ptr", this, nullptr);
    g_object_set(_webrtcbin, "bundle-policy", GST_WEBRTC_BUNDLE_POLICY_MAX_BUNDLE, nullptr);
    gst_bin_add(GST_BIN(_pipeline), _webrtcbin);

    // Surface GStreamer errors/warnings — without a watch a pipeline error
    // (e.g. a missing audio device) dies silently and stalls all SDP ops.
    auto *bus = gst_element_get_bus(_pipeline);
    _busWatchId = gst_bus_add_watch(bus, &TalkMediaEngine::onBusMessageCb, this);
    gst_object_unref(bus);

    // Audio send
    auto *audiosrc = createSourceElement(true);
    if (audiosrc) gst_object_ref_sink(audiosrc);
    if (audiosrc) {
        // Name the source so setMicrophoneEnabled() can find it by name —
        // device-created elements get auto names otherwise.
        gst_element_set_name(audiosrc, "audio-src");
        auto *conv = gst_element_factory_make("audioconvert", nullptr);
        auto *resample = gst_element_factory_make("audioresample", nullptr);
        auto *queue = gst_element_factory_make("queue", nullptr);
        auto *enc = gst_element_factory_make("opusenc", nullptr);
        auto *pay = gst_element_factory_make("rtpopuspay", nullptr);
        gst_bin_add_many(GST_BIN(_pipeline), audiosrc, conv, resample, queue, enc, pay, nullptr);
        gst_element_link_many(audiosrc, conv, resample, queue, enc, pay, nullptr);
        auto *srcPad = gst_element_get_static_pad(pay, "src");
        auto *sinkPad = gst_element_request_pad_simple(_webrtcbin, "sink_%u");
        gst_pad_link(srcPad, sinkPad);
        gst_object_unref(srcPad); gst_object_unref(sinkPad);
    } else {
        qCWarning(lcTalkMediaEngine) << "No audio source, audio send disabled";
    }

    // Video send. The valve between capsfilter and encoder gates the
    // stream: with drop=true the buffers never reach the encoder, it
    // stalls and the MCU sees a paused track (web parity for the camera
    // toggle, setCameraEnabled()).
    auto *videosrc = createSourceElement(false);
    if (videosrc) gst_object_ref_sink(videosrc);
    if (videosrc) {
        auto *conv = gst_element_factory_make("videoconvert", nullptr);
        auto *scale = gst_element_factory_make("videoscale", nullptr);
        auto *rate = gst_element_factory_make("videorate", nullptr);
        auto *capsflt = gst_element_factory_make("capsfilter", nullptr);
        auto *caps = gst_caps_from_string("video/x-raw,width=640,height=480,framerate=15/1");
        g_object_set(capsflt, "caps", caps, nullptr); gst_caps_unref(caps);
        auto *valve = gst_element_factory_make("valve", kVideoValveName);
        if (valve) {
            g_object_set(valve, "drop", gboolean(!_cameraEnabled), nullptr);
        } else {
            qCWarning(lcTalkMediaEngine) << "No valve element, camera toggle cannot gate the stream";
        }
        auto *queue = gst_element_factory_make("queue", nullptr);
        auto *enc = gst_element_factory_make("vp8enc", nullptr);
        g_object_set(enc, "deadline", 1, "cpu-used", 8, "threads", 2, nullptr);
        auto *pay = gst_element_factory_make("rtpvp8pay", nullptr);
        g_object_set(pay, "mtu", 1200, nullptr);
        if (valve) {
            gst_bin_add_many(GST_BIN(_pipeline), videosrc, conv, scale, rate, capsflt, valve, queue, enc, pay, nullptr);
            gst_element_link_many(videosrc, conv, scale, rate, capsflt, valve, queue, enc, pay, nullptr);
        } else {
            gst_bin_add_many(GST_BIN(_pipeline), videosrc, conv, scale, rate, capsflt, queue, enc, pay, nullptr);
            gst_element_link_many(videosrc, conv, scale, rate, capsflt, queue, enc, pay, nullptr);
        }
        auto *srcPad = gst_element_get_static_pad(pay, "src");
        auto *sinkPad = gst_element_request_pad_simple(_webrtcbin, "sink_%u");
        gst_pad_link(srcPad, sinkPad);
        gst_object_unref(srcPad); gst_object_unref(sinkPad);
    } else {
        qCWarning(lcTalkMediaEngine) << "No video source, video send disabled";
    }

    // Remote media: handle pad-added on webrtcbin for incoming streams.
    g_signal_connect(_webrtcbin, "pad-added",
        G_CALLBACK(&TalkMediaEngine::onWebrtcPadAddedCb), this);

    // Video receive: appsink → QImage
    auto *videosink = gst_element_factory_make("appsink", kVideoAppsinkName);
    if (videosink) {
        g_object_set(videosink, "emit-signals", TRUE, "sync", FALSE,
                     "max-buffers", 2, "drop", TRUE, nullptr);
        auto *caps = gst_caps_from_string("video/x-raw,format=RGB");
        g_object_set(videosink, "caps", caps, nullptr);
        gst_caps_unref(caps);
        gst_bin_add(GST_BIN(_pipeline), videosink);
        g_signal_connect(videosink, "new-sample",
            G_CALLBACK(&TalkMediaEngine::onVideoAppsinkCb), this);
    }

    _negotiationHandlerId = g_signal_connect(_webrtcbin, "on-negotiation-needed",
        G_CALLBACK(&TalkMediaEngine::onNegotiationNeededCb), this);
    _iceCandidateHandlerId = g_signal_connect(_webrtcbin, "on-ice-candidate",
        G_CALLBACK(&TalkMediaEngine::onIceCandidateCb), this);
    // webrtcbin exposes the ICE states as GObject properties on this
    // GStreamer (1.22): hook the standard property notify signals — there
    // are no dedicated "on-ice-*-state-notify" signals in this version.
    g_signal_connect(_webrtcbin, "notify::ice-gathering-state",
        G_CALLBACK(&TalkMediaEngine::onIceGatheringStateNotifyCb), this);
    g_signal_connect(_webrtcbin, "notify::ice-connection-state",
        G_CALLBACK(&TalkMediaEngine::onIceConnectionStateNotifyCb), this);

    gst_element_set_state(_pipeline, GST_STATE_PLAYING);
    qCInfo(lcTalkMediaEngine) << "Media pipeline started for room" << _roomToken;
}

void TalkMediaEngine::destroyPipeline()
{
    if (_pipeline) {
        gst_element_set_state(_pipeline, GST_STATE_NULL);
        gst_object_unref(_pipeline);
        _pipeline = nullptr;
        _webrtcbin = nullptr;
    }
    if (_busWatchId) {
        g_source_remove(_busWatchId);
        _busWatchId = 0;
    }
    _subscribers.clear();
    _awaitingPublisherOffer = false;
    // The publisher session id belonged to the destroyed webrtcbin: without
    // the reset a restarted pipeline would misroute offers/candidates of
    // the old session id.
    _offerSid.clear();
    _negotiationHandlerId = 0;
    _iceCandidateHandlerId = 0;
}

// ---------------------------------------------------------------------------
// webrtcbin callbacks
// ---------------------------------------------------------------------------

void TalkMediaEngine::onWebrtcPadAddedCb(GstElement *wb, GstPad *newPad, gpointer)
{
    auto *parent = gst_element_get_parent(wb); // transfer full
    if (!parent) return;
    auto *bin = GST_BIN(parent);

    auto *caps = gst_pad_get_current_caps(newPad);
    if (!caps) caps = gst_pad_query_caps(newPad, nullptr);
    auto *st = gst_caps_get_structure(caps, 0);
    const gchar *media = gst_structure_get_string(st, "media");
    const bool isAudio = media && g_strcmp0(media, "audio") == 0;
    const bool isVideo = media && g_strcmp0(media, "video") == 0;
    gst_caps_unref(caps);

    if (isAudio) {
        auto *depay = gst_element_factory_make("rtpopusdepay", nullptr);
        auto *dec = gst_element_factory_make("opusdec", nullptr);
        auto *conv = gst_element_factory_make("audioconvert", nullptr);
        auto *resample = gst_element_factory_make("audioresample", nullptr);
        // A fresh sink element per audio pad: every subscriber session has
        // its own pad and needs its own sink on the selected output device.
        QString routedDevice;
        auto *sink = createElementForDevice(true, true, &routedDevice);
        if (depay && dec && conv && resample && sink) {
            gst_bin_add_many(bin, depay, dec, conv, resample, sink, nullptr);
            gst_element_link_many(depay, dec, conv, resample, sink, nullptr);
            auto *sp = gst_element_get_static_pad(depay, "sink");
            gst_pad_link(newPad, sp);
            gst_object_unref(sp);
            gst_element_sync_state_with_parent(depay);
            gst_element_sync_state_with_parent(dec);
            gst_element_sync_state_with_parent(conv);
            gst_element_sync_state_with_parent(resample);
            gst_element_sync_state_with_parent(sink);
            if (!routedDevice.isEmpty()) {
                qCInfo(lcTalkMediaEngine) << "Remote audio routed to device:"
                                          << routedDevice << "(matched)";
            } else {
                qCInfo(lcTalkMediaEngine) << "Remote audio routed to system default (fallback)";
            }
            qCInfo(lcTalkMediaEngine) << "Remote audio pad linked via opus decode chain";
        } else {
            qCWarning(lcTalkMediaEngine) << "Audio decode chain unavailable, dropping remote audio";
            if (depay) gst_object_unref(depay);
            if (dec) gst_object_unref(dec);
            if (conv) gst_object_unref(conv);
            if (resample) gst_object_unref(resample);
            if (sink) gst_object_unref(sink);
        }
    } else if (isVideo) {
        auto *depay = gst_element_factory_make("rtpvp8depay", nullptr);
        auto *dec = gst_element_factory_make("vp8dec", nullptr);
        auto *conv = gst_element_factory_make("videoconvert", nullptr);
        auto *sink = gst_bin_get_by_name(bin, kVideoAppsinkName);
        if (depay && dec && conv && sink) {
            gst_bin_add_many(bin, depay, dec, conv, nullptr);
            gst_element_link_many(depay, dec, conv, sink, nullptr);
            auto *sp = gst_element_get_static_pad(depay, "sink");
            gst_pad_link(newPad, sp);
            gst_object_unref(sp);
            gst_element_sync_state_with_parent(depay);
            gst_element_sync_state_with_parent(dec);
            gst_element_sync_state_with_parent(conv);
            qCInfo(lcTalkMediaEngine) << "Remote video pad linked via vp8 decode chain";
        } else {
            qCWarning(lcTalkMediaEngine) << "Video decode chain unavailable, dropping remote video";
            if (depay) gst_object_unref(depay);
            if (dec) gst_object_unref(dec);
            if (conv) gst_object_unref(conv);
        }
        if (sink) gst_object_unref(sink);
    }
    gst_object_unref(parent);
}

// Returns a GStreamer source element matching the device description the
// user picked in Audio & Video settings (matched against GStreamer device
// display names). Falls back to the auto source when nothing matches or the
// monitor yields no devices.
GstElement *TalkMediaEngine::createSourceElement(bool audio)
{
    return createElementForDevice(audio, false);
}

// Shared device selection for capture and playback: creates the element of
// the GStreamer device matching the description the user picked in Audio &
// Video settings and reports its display name through routedDevice. Falls
// back to the auto element for the direction when nothing is configured, no
// device matches or the monitor finds no devices.
GstElement *TalkMediaEngine::createElementForDevice(bool audio, bool sink, QString *routedDevice)
{
    if (routedDevice) routedDevice->clear();

    const QString wanted = audio
        ? (sink ? MediaDeviceSettings::outputDescription()
                : MediaDeviceSettings::inputDescription())
        : MediaDeviceSettings::cameraDescription();

    const auto makeAutoElement = [audio, sink]() {
        return gst_element_factory_make(
            audio ? (sink ? "autoaudiosink" : "autoaudiosrc") : "autovideosrc", nullptr);
    };

    if (wanted.isEmpty()) {
        qCInfo(lcTalkMediaEngine) << "No" << deviceRoleForLog(audio, sink)
                                  << "device selected in settings, using system default";
        return makeAutoElement();
    }

    auto *monitor = gst_device_monitor_new();
    gst_device_monitor_add_filter(monitor,
        audio ? (sink ? "Audio/Sink" : "Audio/Source") : "Video/Source", nullptr);
    gst_device_monitor_start(monitor);

    // Keep the best match across all devices; the device list holds a ref
    // on each device, so ref the best one before the list is freed.
    GstDevice *bestDevice = nullptr;
    QString bestDisplay;
    auto bestQuality = DeviceMatchQuality::None;
    GList *devices = gst_device_monitor_get_devices(monitor);
    for (GList *l = devices; l; l = l->next) {
        auto *device = GST_DEVICE(l->data);
        const QString display = QString::fromUtf8(gst_device_get_display_name(device));
        const auto quality = matchDeviceName(wanted, display);
        if (quality > bestQuality) {
            bestQuality = quality;
            bestDisplay = display;
            if (bestDevice) gst_object_unref(bestDevice);
            bestDevice = GST_DEVICE(gst_object_ref(device));
        }
        if (bestQuality == DeviceMatchQuality::Exact) break;
    }
    g_list_free_full(devices, reinterpret_cast<GDestroyNotify>(gst_object_unref));
    gst_device_monitor_stop(monitor);
    gst_object_unref(monitor);

    if (!bestDevice) {
        qCInfo(lcTalkMediaEngine) << "No match for configured" << deviceRoleForLog(audio, sink)
                                  << "device" << wanted << ", falling back to auto";
        return makeAutoElement();
    }

    auto *element = gst_device_create_element(bestDevice, nullptr);
    gst_object_unref(bestDevice);
    if (element) {
        qCInfo(lcTalkMediaEngine) << "Matched configured" << deviceRoleForLog(audio, sink)
                                  << "device" << wanted << "to GStreamer device" << bestDisplay;
        if (routedDevice) *routedDevice = bestDisplay;
        return element;
    }
    qCWarning(lcTalkMediaEngine) << "Element creation failed for matched"
                                 << deviceRoleForLog(audio, sink) << "device" << bestDisplay
                                 << ", falling back to auto";
    return makeAutoElement();
}

void TalkMediaEngine::onNegotiationNeededCb(GstElement *, gpointer user_data)
{
    auto *self = static_cast<TalkMediaEngine *>(user_data);
    qCInfo(lcTalkMediaEngine) << "on-negotiation-needed: requesting offer from MCU";
    self->requestOffer();
}

void TalkMediaEngine::requestOffer()
{
    // signaling.js sendRequestOffer: sid is null — the MCU assigns the
    // publisher session id and echoes it in the offer.
    _awaitingPublisherOffer = true;
    QJsonObject data;
    data.insert(QStringLiteral("type"), QStringLiteral("requestoffer"));
    data.insert(QStringLiteral("roomType"), _roomType);
    data.insert(QStringLiteral("sid"), QJsonValue::Null);
    emit sendSignalingMessage(data);
}

void TalkMediaEngine::onIceCandidateCb(GstElement *wb, guint mlineIndex,
                                       gchararray candidate, gpointer user_data)
{
    auto *self = static_cast<TalkMediaEngine *>(user_data);
    qCInfo(lcTalkMediaEngine) << "Local ICE candidate:" << candidate;
    const auto sid = static_cast<const gchar *>(
        g_object_get_data(G_OBJECT(wb), "talk-sid"));
    QJsonObject data;
    data.insert(QStringLiteral("type"), QStringLiteral("candidate"));
    data.insert(QStringLiteral("roomType"), self->_roomType);
    data.insert(QStringLiteral("sid"), QString::fromUtf8(sid ? sid : ""));
    QJsonObject cobj;
    cobj.insert(QStringLiteral("candidate"), QString::fromUtf8(candidate));
    cobj.insert(QStringLiteral("sdpMLineIndex"), int(mlineIndex));
    data.insert(QStringLiteral("payload"), cobj);
    emit self->sendSignalingMessage(data);
}

void TalkMediaEngine::onIceGatheringStateNotifyCb(GObject *object, GParamSpec *,
                                                  gpointer)
{
    GstWebRTCICEGatheringState state;
    g_object_get(object, "ice-gathering-state", &state, nullptr);
    qCInfo(lcTalkMediaEngine) << "ICE gathering state:" << int(state);
}

void TalkMediaEngine::onIceConnectionStateNotifyCb(GObject *object, GParamSpec *,
                                                   gpointer)
{
    GstWebRTCICEConnectionState state;
    g_object_get(object, "ice-connection-state", &state, nullptr);
    qCInfo(lcTalkMediaEngine) << "ICE connection state:" << int(state)
                              << iceConnectionStateName(state);
}

void TalkMediaEngine::onRemoteDescriptionSetCb(GstPromise *promise, gpointer user_data)
{
    auto *ctx = static_cast<WbCtx *>(user_data);
    gst_promise_unref(promise);
    auto *self = ctx->self;
    auto *wb = ctx->wb;
    if (ctx->remoteDesc) {
        // The set-remote op completed: the description can go now.
        gst_webrtc_session_description_free(ctx->remoteDesc);
        ctx->remoteDesc = nullptr;
    }
    if (!self || !wb || !self->_pipeline) { delete ctx; return; }

    qCInfo(lcTalkMediaEngine) << "Remote description applied, creating answer";
    GstPromise *answerPromise = gst_promise_new_with_change_func(
        reinterpret_cast<GstPromiseChangeFunc>(&TalkMediaEngine::onAnswerCreatedCb),
        ctx, nullptr);
    g_signal_emit_by_name(wb, "create-answer", nullptr, nullptr, answerPromise);
}

void TalkMediaEngine::onAnswerCreatedCb(GstPromise *promise, gpointer user_data)
{
    auto *ctx = static_cast<WbCtx *>(user_data);
    auto *self = ctx->self;
    auto *wb = ctx->wb;
    if (!self || !wb || !self->_pipeline) { gst_promise_unref(promise); delete ctx; return; }

    const GstStructure *reply = gst_promise_get_reply(promise);
    GstWebRTCSessionDescription *answer = nullptr;
    gst_structure_get(reply, "answer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION, &answer, nullptr);
    gst_promise_unref(promise);
    if (!answer || !answer->sdp) {
        qCWarning(lcTalkMediaEngine) << "Answer creation failed";
        if (answer) gst_webrtc_session_description_free(answer);
        delete ctx;
        return;
    }

    gchar *sdpText = gst_sdp_message_as_text(answer->sdp);
    qCInfo(lcTalkMediaEngine) << "Answer created:" << strlen(sdpText) << "chars";

    // Set local description with the answer; the description is freed
    // when the set-local op completed (promise change func).
    GstSDPMessage *sdpMsg = nullptr;
    gst_sdp_message_new_from_text(sdpText, &sdpMsg);
    GstWebRTCSessionDescription *localDesc =
        gst_webrtc_session_description_new(GST_WEBRTC_SDP_TYPE_ANSWER, sdpMsg);
    auto *localCtx = new WbCtx{self, wb, localDesc};
    GstPromise *localPromise = gst_promise_new_with_change_func(
        +[](GstPromise *promise, gpointer user_data) {
            auto *c = static_cast<WbCtx *>(user_data);
            gst_promise_unref(promise);
            gst_webrtc_session_description_free(c->remoteDesc);
            delete c;
        }, localCtx, nullptr);
    g_signal_emit_by_name(wb, "set-local-description", localDesc, localPromise);

    // Send the answer via signaling, echoing THIS session's sid and the
    // roomType so the MCU routes it to the right session (signaling.js
    // keeps one peer connection per sid — same here).
    const auto sid = static_cast<const gchar *>(
        g_object_get_data(G_OBJECT(wb), "talk-sid"));
    QJsonObject payload;
    payload.insert(QStringLiteral("type"), QStringLiteral("answer"));
    payload.insert(QStringLiteral("sdp"), QString::fromUtf8(sdpText));
    QJsonObject data;
    data.insert(QStringLiteral("type"), QStringLiteral("answer"));
    data.insert(QStringLiteral("roomType"), self->_roomType);
    data.insert(QStringLiteral("sid"), QString::fromUtf8(sid ? sid : ""));
    data.insert(QStringLiteral("payload"), payload);
    emit self->sendSignalingMessage(data);

    g_free(sdpText);
    gst_webrtc_session_description_free(localDesc);
    gst_webrtc_session_description_free(answer);

    if (wb == self->_webrtcbin) {
        self->_mediaConnected = true;
        QPointer<TalkMediaEngine> selfPtr(self);
        QMetaObject::invokeMethod(self, [selfPtr]() {
            if (selfPtr) emit selfPtr->mediaConnected();
        }, Qt::QueuedConnection);
    }
    delete ctx;
}

GstFlowReturn TalkMediaEngine::onVideoAppsinkCb(GstAppSink *appsink, gpointer user_data)
{
    auto *self = static_cast<TalkMediaEngine *>(user_data);
    GstSample *sample = gst_app_sink_pull_sample(appsink);
    if (!sample) return GST_FLOW_OK;

    GstCaps *caps = gst_sample_get_caps(sample);
    GstStructure *st = gst_caps_get_structure(caps, 0);
    int w = 0, h = 0;
    gst_structure_get_int(st, "width", &w);
    gst_structure_get_int(st, "height", &h);

    GstBuffer *buffer = gst_sample_get_buffer(sample);
    GstMapInfo map;
    if (gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        if (w > 0 && h > 0 && map.size >= gsize(w * h * 3)) {
            QImage frame(map.data, w, h, w * 3, QImage::Format_RGB888);
            if (!frame.isNull()) {
                QImage copy = frame.copy();
                QPointer<TalkMediaEngine> selfPtr(self);
                QMetaObject::invokeMethod(self, [selfPtr, copy]() {
                    if (selfPtr) emit selfPtr->remoteVideoFrame(copy);
                }, Qt::QueuedConnection);
            }
        }
        gst_buffer_unmap(buffer, &map);
    }
    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

// ---------------------------------------------------------------------------
// Signaling media message handling
// ---------------------------------------------------------------------------

void TalkMediaEngine::handleSignalingMessage(const QJsonObject &data)
{
    const auto type = data.value(QStringLiteral("type")).toString();
    qCInfo(lcTalkMediaEngine) << "Signaling media message:" << type;

    if (type == QStringLiteral("offer")) {
        const auto payload = data.value(QStringLiteral("payload")).toObject();
        const auto sdp = payload.value(QStringLiteral("sdp")).toString();
        if (sdp.isEmpty()) return;
        const auto sid = data.value(QStringLiteral("sid")).toString();
        const auto offerRoomType = data.value(QStringLiteral("roomType")).toString();
        if (!offerRoomType.isEmpty()) {
            _roomType = offerRoomType;
        }
        if (_awaitingPublisherOffer || sid == _offerSid) {
            // Response to our requestoffer (or its renegotiation): the
            // publisher session on the sendrecv webrtcbin.
            _awaitingPublisherOffer = false;
            _offerSid = sid;
            g_object_set_data_full(G_OBJECT(_webrtcbin), "talk-sid",
                g_strdup(_offerSid.toUtf8().constData()), g_free);
            qCInfo(lcTalkMediaEngine) << "Publisher offer, sid present:"
                                      << !_offerSid.isEmpty();
            handleOffer(_webrtcbin, sdp);
        } else if (_subscribers.contains(sid)) {
            // Renegotiation of an existing subscriber session.
            handleOffer(_subscribers.value(sid), sdp);
        } else {
            // A remote participant publishes: the MCU offers their stream
            // as a separate session. One recvonly webrtcbin per sid, like
            // signaling.js PeerConnection_v2 per sid.
            startSubscriberSession(sid, sdp);
        }
    } else if (type == QStringLiteral("candidate")) {
        const auto candidate = data.value(QStringLiteral("payload")).toObject();
        const auto cstr = candidate.value(QStringLiteral("candidate")).toString();
        const auto mline = guint(candidate.value(QStringLiteral("sdpMLineIndex")).toInt());
        const auto sid = data.value(QStringLiteral("sid")).toString();
        GstElement *target = nullptr;
        if (sid == _offerSid) {
            target = _webrtcbin;
        } else if (_subscribers.contains(sid)) {
            target = _subscribers.value(sid);
        }
        if (!cstr.isEmpty() && target) {
            g_signal_emit_by_name(target, "add-ice-candidate", mline, cstr.toUtf8().constData());
        }
    }
}

void TalkMediaEngine::startSubscriberSession(const QString &sid, const QString &sdp)
{
    if (!_pipeline || sid.isEmpty()) return;
    qCInfo(lcTalkMediaEngine) << "Subscriber offer: new recvonly session";
    auto *wb = gst_element_factory_make("webrtcbin", nullptr);
    if (!wb) return;
    g_object_set(wb, "bundle-policy", GST_WEBRTC_BUNDLE_POLICY_MAX_BUNDLE, nullptr);
    g_object_set_data_full(G_OBJECT(wb), "talk-sid",
        g_strdup(sid.toUtf8().constData()), g_free);
    gst_bin_add(GST_BIN(_pipeline), wb);
    _subscribers.insert(sid, wb);
    // Recv-only: no sources are linked, so the answer carries no senders.
    g_signal_connect(wb, "pad-added",
        G_CALLBACK(&TalkMediaEngine::onWebrtcPadAddedCb), this);
    g_signal_connect(wb, "on-ice-candidate",
        G_CALLBACK(&TalkMediaEngine::onIceCandidateCb), this);
    g_signal_connect(wb, "notify::ice-connection-state",
        G_CALLBACK(&TalkMediaEngine::onIceConnectionStateNotifyCb), this);
    gst_element_sync_state_with_parent(wb);
    handleOffer(wb, sdp);
}

void TalkMediaEngine::handleOffer(GstElement *wb, const QString &sdp)
{
    if (!wb || !_pipeline) return;

    // The webrtcbin task that processes SDP ops runs from PAUSED on;
    // sync_state_with_parent is async, so retry until it has settled.
    GstState state = GST_STATE_NULL, pending = GST_STATE_NULL;
    gst_element_get_state(wb, &state, &pending, 0);
    if (state < GST_STATE_PAUSED && pending < GST_STATE_PAUSED) {
        QPointer<TalkMediaEngine> selfPtr(this);
        QTimer::singleShot(100, this, [selfPtr, wb, sdp]() {
            if (!selfPtr || !selfPtr->_pipeline) return;
            if (wb != selfPtr->_webrtcbin
                && !selfPtr->_subscribers.values().contains(wb)) return;
            selfPtr->handleOffer(wb, sdp);
        });
        return;
    }

    qCInfo(lcTalkMediaEngine) << "Setting remote offer SDP (" << sdp.size() << "chars)";
    GstSDPMessage *sdpMsg = nullptr;
    if (gst_sdp_message_new_from_text(sdp.toUtf8().constData(), &sdpMsg) != GST_SDP_OK) {
        qCWarning(lcTalkMediaEngine) << "Malformed remote SDP, ignoring offer";
        return;
    }
    GstWebRTCSessionDescription *remoteDesc =
        gst_webrtc_session_description_new(GST_WEBRTC_SDP_TYPE_OFFER, sdpMsg);
    auto *ctx = new WbCtx{this, wb, remoteDesc};
    GstPromise *promise = gst_promise_new_with_change_func(
        reinterpret_cast<GstPromiseChangeFunc>(&TalkMediaEngine::onRemoteDescriptionSetCb),
        ctx, nullptr);
    g_signal_emit_by_name(wb, "set-remote-description", remoteDesc, promise);
    // ctx owns remoteDesc — freed when the promise fired (callback).
}

} // namespace OCC

#endif // HAVE_GSTREAMER
