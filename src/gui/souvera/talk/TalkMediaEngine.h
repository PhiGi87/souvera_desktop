/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TALKMEDIAENGINE_H
#define TALKMEDIAENGINE_H

#include "config.h"

#ifdef HAVE_GSTREAMER

#include <QObject>
#include <QHash>
#include <QJsonObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVector>

#include <gst/gst.h>
#include <gst/app/app.h>

class QTimer;

namespace OCC {

class TalkSignalingClient;

/**
 * @brief Native WebRTC media engine for Talk calls using GStreamer
 *        webrtcbin and the high-performance-backend MCU flow.
 *
 * Lifecycle:
 *  1. start(roomToken, roomSessionId) — builds the pipeline with
 *     webrtcbin (audio+video send, audio receive, video appsink) and
 *     starts the GStreamer pipeline. webrtcbin fires
 *     on-negotiation-needed → sends a requestoffer via signaling.
 *  2. The MCU responds with an offer; the engine sets it as the remote
 *     description, creates an answer and sends it back via signaling.
 *  3. ICE candidates are exchanged via signaling in both directions.
 *  4. stop() releases the pipeline.
 */
class TalkMediaEngine : public QObject
{
    Q_OBJECT
public:
    explicit TalkMediaEngine(TalkSignalingClient *signaling, QObject *parent = nullptr);
    ~TalkMediaEngine() override;

    void start(const QString &roomToken, const QString &roomSessionId);
    void stop();
    void setMicrophoneEnabled(bool enabled);

    /** Enables/disables the outgoing video stream at runtime: a valve in
     *  the video send chain drops the buffers when disabled, the encoder
     *  stalls and the MCU sees a paused track (web parity for the camera
     *  toggle). The state is also honoured by start() for pipelines built
     *  after the call, so the toggle can be used before the engine runs. */
    void setCameraEnabled(bool enabled);

    /** @brief The exact set of GStreamer plugin DLL file names the call
     *         pipeline needs.
     *
     *  Shared list for the startup cleanup in main.cpp: any other plugin
     *  DLL found in the bundled gstreamer-plugins directory comes from a
     *  broken old installer and is removed at startup (obsolete plugins
     *  can drag in the pango/cairo text stack that crashes the app at
     *  start-up). The installer workflow (windows-installer.yml) bundles
     *  this same list and must stay in sync.
     *  @return The 20 required plugin DLL file names (with .dll suffix).
     */
    static QStringList requiredPlugins();

    /** @brief Checks that every element factory the call pipeline creates
     *         exists in the GStreamer registry (gst_element_factory_find,
     *         no instantiation).
     *
     *  Initializes GStreamer on demand (same gst_init_check pattern as
     *  buildPipeline) so the check also works before the first call.
     *  @param missing Optional; receives the comma-separated list of
     *                missing element names, or the initialization failure
     *                note when GStreamer could not be initialized. Cleared
     *                on entry.
     *  @return @c true when all required element factories exist (and
     *          GStreamer is initialized), @c false otherwise.
     */
    static bool requiredElementsPresent(QString *missing = nullptr);

signals:
    void mediaConnected();
    void mediaStopped();
    void remoteVideoFrame(QImage frame);
    void errorOccurred(const QString &message);
    void sendSignalingMessage(const QJsonObject &data);

    // Milestone signals feeding the call window's connection protocol
    // ("Verbindungsprotokoll"). Additive diagnostics only: they mirror
    // what the log lines already record, the pipeline logic is unchanged.

    /** @brief Result of the element pre-flight in start(): @c false with
     *         the missing component list in @p missing. */
    void preflightFinished(bool ok, const QString &missing);
    /** @brief A requestoffer was sent to the MCU (negotiation needed). */
    void offerRequested();
    /** @brief The MCU's publisher offer was accepted for the sendrecv
     *         session; @p sid is the publisher session id (may be empty). */
    void publisherOfferReceived(const QString &sid);
    /** @brief A new recvonly session for a remote participant's stream
     *         was started; @p sid is the remote session id. */
    void subscriberSessionStarted(const QString &sid);
    /** @brief An SDP answer was created and sent via signaling (publisher
     *         or subscriber session). */
    void answerSent();
    /** @brief ICE connection state change routed from the webrtcbin
     *         notify handler; @p publisher marks the sendrecv session,
     *         @c false is a remote subscriber session. */
    void iceConnectionStateChanged(const QString &stateName, bool publisher);
    /** @brief Remote audio was routed to a playback sink; an empty name
     *         means the system default (fallback). */
    void audioRouted(const QString &deviceName);
    /** @brief A remote video stream was linked into a decode chain. */
    void videoInputActive();

private:
    void buildPipeline();
    void destroyPipeline();
    void requestOffer();
    void handleSignalingMessage(const QJsonObject &data);
    void handleOffer(GstElement *webrtcbin, const QString &sdp);
    void startSubscriberSession(const QString &sid, const QString &sdp);
    /** Arms (or disarms) the dead-session grace watch for a subscriber
     *  session after its ICE connection state changed; runs in the Qt
     *  main thread. */
    void onSubscriberIceStateChanged(const QString &sid, int state);
    /** Fires after the grace period: removes the subscriber session when
     *  its ICE connection is still failed/disconnected/closed. */
    void checkSubscriberDead(const QString &sid);
    /** Stops, unlinks and removes one subscriber webrtcbin together with
     *  its decode chain from the pipeline (departed participant teardown). */
    void removeSubscriber(const QString &sid);

    static gboolean onBusMessageCb(GstBus *bus, GstMessage *msg, gpointer user_data);
    static void onNegotiationNeededCb(GstElement *webrtcbin, gpointer user_data);
    static void onWebrtcPadAddedCb(GstElement *webrtcbin, GstPad *newPad, gpointer user_data);
    static GstElement *createSourceElement(bool audio);

    /**
     * @brief Creates the source or sink element for the device the user
     *        picked in Audio & Video settings, matched against GStreamer
     *        device display names.
     *
     * Falls back to the auto element for the given direction when nothing
     * is configured, no device matches or the monitor finds no devices.
     * @param audio Selects audio devices; @c false selects the camera.
     * @param sink For @p audio: @c true creates a playback sink, @c false a
     *             capture source. Ignored when @p audio is @c false.
     * @param routedDevice Optional; on a match it receives the matched
     *                     GStreamer device display name and is cleared on
     *                     fallback. Pass @c nullptr to skip the report.
     * @return A new element (floating ref, as from
     *         gst_element_factory_make), or @c nullptr when even the auto
     *         element could not be created.
     */
    static GstElement *createElementForDevice(bool audio, bool sink,
        QString *routedDevice = nullptr);
    static void onIceCandidateCb(GstElement *webrtcbin, guint mlineIndex,
                                 gchararray candidate, gpointer user_data);
    /** Property notify handlers: this GStreamer (1.22) has no dedicated
     *  "on-ice-*-state-notify" signals, so the standard GObject
     *  notify::ice-gathering-state / notify::ice-connection-state signals
     *  are used. */
    static void onIceGatheringStateNotifyCb(GObject *object, GParamSpec *pspec,
                                            gpointer user_data);
    static void onIceConnectionStateNotifyCb(GObject *object, GParamSpec *pspec,
                                             gpointer user_data);
    static void onRemoteDescriptionSetCb(GstPromise *promise, gpointer user_data);
    static void onAnswerCreatedCb(GstPromise *promise, gpointer user_data);
    static GstFlowReturn onVideoAppsinkCb(GstAppSink *appsink, gpointer user_data);

    TalkSignalingClient *_signaling = nullptr;
    QString _roomToken;
    QString _roomSessionId;
    QString _offerSid;   // publisher session id from the MCU offer (echoed back)
    QString _roomType = QStringLiteral("video");
    GstElement *_pipeline = nullptr;
    GstElement *_webrtcbin = nullptr;
    bool _mediaConnected = false;
    bool _micEnabled = true;
    bool _cameraEnabled = true; //!< camera send gate, applied to the video valve
    bool _awaitingPublisherOffer = false; // requestoffer sent, publisher offer pending
    QHash<QString, GstElement *> _subscribers; // remote sid -> recvonly webrtcbin
    /** Per-subscriber dead-session grace timers (M1): a subscriber whose
     *  ICE connection stays failed/disconnected/closed is torn down. */
    QHash<QString, QTimer *> _subscriberWatch;
    /** Decode chain elements (depay/dec/conv/sink) built per subscriber
     *  webrtcbin in pad-added, so a dead session's branch can be removed
     *  individually. The elements are owned by the pipeline bin. */
    QHash<GstElement *, QVector<GstElement *>> _subscriberChain;
    gulong _negotiationHandlerId = 0;
    gulong _iceCandidateHandlerId = 0;
    guint _busWatchId = 0;
};

} // namespace OCC

#endif // HAVE_GSTREAMER

#endif // TALKMEDIAENGINE_H
