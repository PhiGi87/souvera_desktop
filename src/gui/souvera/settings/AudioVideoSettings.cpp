/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "AudioVideoSettings.h"
#include "MediaDeviceSettings.h"
#include "theme/SouveraMetrics.h"
#include "theme/SouveraTheme.h"

#ifdef HAVE_GSTREAMER
// Media diagnostics: component pre-flight from the call media engine plus
// the GstDeviceMonitor the engine uses for device routing.
#include "talk/TalkMediaEngine.h"

#include <gst/gst.h>
#endif

#include <QAudioDevice>
#include <QAudioSink>
#include <QAudioSource>
#include <QCamera>
#include <QCameraDevice>
#include <QComboBox>
#include <QHBoxLayout>
#include <QIODevice>
#include <QLabel>
#include <QLoggingCategory>
#include <cmath>
#include <QMediaCaptureSession>
#include <QMediaDevices>
#include <QProgressBar>
#include <QPushButton>
#include <QSettings>
#include <QTimer>
#include <QVBoxLayout>
#include <QVideoFrame>
#include <QVideoSink>

Q_LOGGING_CATEGORY(lcAudioVideoSettings, "souvera.settings.audiovideo")

namespace OCC {

namespace Metrics = Sou::Metrics;

namespace {

constexpr int SampleRate = 48000;
constexpr int ToneMs = 500;
constexpr int ToneHz = 440;
constexpr int LevelTimerMs = 60;

QString settingsGroup()
{
    return QStringLiteral("souvera/call");
}

// A 0.5 s 440 Hz sine with short fade in/out, 48 kHz mono 16-bit.
QByteArray makeTestTone()
{
    constexpr double kTwoPi = 6.28318530717958647692;
    const int samples = SampleRate * ToneMs / 1000;
    QByteArray data;
    data.resize(samples * 2);
    auto *out = reinterpret_cast<qint16 *>(data.data());
    const int fadeIn = SampleRate / 100;
    const int fadeOut = SampleRate / 50;
    for (int i = 0; i < samples; ++i) {
        double envelope = 1.0;
        if (i < fadeIn) envelope = double(i) / fadeIn;
        else if (i > samples - fadeOut) envelope = double(samples - i) / fadeOut;
        const auto value = std::sin(kTwoPi * ToneHz * i / SampleRate) * 0.3 * 32767.0 * envelope;
        out[i] = qint16(value);
    }
    return data;
}

#ifdef HAVE_GSTREAMER

// GStreamer device display names for a device class ("Audio/Source",
// "Audio/Sink", "Video/Source") — the same enumeration the call media
// engine uses for device routing.
QStringList gstDeviceNames(const char *classes)
{
    QStringList names;
    auto *monitor = gst_device_monitor_new();
    gst_device_monitor_add_filter(monitor, classes, nullptr);
    gst_device_monitor_start(monitor);
    GList *devices = gst_device_monitor_get_devices(monitor);
    for (GList *l = devices; l; l = l->next) {
        names.append(QString::fromUtf8(gst_device_get_display_name(GST_DEVICE(l->data))));
    }
    g_list_free_full(devices, reinterpret_cast<GDestroyNotify>(gst_object_unref));
    gst_device_monitor_stop(monitor);
    gst_object_unref(monitor);
    return names;
}

// Case-insensitive containment match in both directions — a simplified
// form of the call engine's device matcher (exact > contains > simplified).
bool deviceNameMatched(const QString &wanted, const QStringList &names)
{
    const auto wantedLower = wanted.trimmed().toLower();
    if (wantedLower.isEmpty()) return false;
    for (const auto &name : names) {
        const auto displayLower = name.trimmed().toLower();
        if (displayLower.contains(wantedLower) || wantedLower.contains(displayLower)) {
            return true;
        }
    }
    return false;
}

#endif // HAVE_GSTREAMER

} // namespace

AudioVideoSettings::AudioVideoSettings(QWidget *parent)
    : QWidget(parent)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(Metrics::CardSpacing);

    auto *inputTitle = new QLabel(QStringLiteral("Mikrofon"), this);
    inputTitle->setObjectName(QStringLiteral("SettingsCardTitle"));
    layout->addWidget(inputTitle);

    _inputCombo = new QComboBox(this);
    _inputCombo->setObjectName(QStringLiteral("AudioDeviceCombo"));
    layout->addWidget(_inputCombo);

    auto *micRow = new QHBoxLayout;
    micRow->setSpacing(Metrics::SpacingS);
    _micTestButton = new QPushButton(QStringLiteral("Mikrofon testen"), this);
    _micTestButton->setObjectName(QStringLiteral("PanelSecondaryBtn"));
    _micTestButton->setCheckable(true);
    micRow->addWidget(_micTestButton);

    _levelBar = new QProgressBar(this);
    _levelBar->setObjectName(QStringLiteral("AudioLevelBar"));
    _levelBar->setRange(0, 100);
    _levelBar->setValue(0);
    _levelBar->setTextVisible(false);
    micRow->addWidget(_levelBar, 1);
    layout->addLayout(micRow);

    auto *cameraTitle = new QLabel(QStringLiteral("Kamera"), this);
    cameraTitle->setObjectName(QStringLiteral("SettingsCardTitle"));
    layout->addWidget(cameraTitle);

    _cameraCombo = new QComboBox(this);
    _cameraCombo->setObjectName(QStringLiteral("AudioDeviceCombo"));
    layout->addWidget(_cameraCombo);

    _cameraTestButton = new QPushButton(QStringLiteral("Kamera testen"), this);
    _cameraTestButton->setObjectName(QStringLiteral("PanelSecondaryBtn"));
    _cameraTestButton->setCheckable(true);
    layout->addWidget(_cameraTestButton);

    _cameraPreview = new QLabel(this);
    _cameraPreview->setObjectName(QStringLiteral("CameraPreview"));
    _cameraPreview->setMinimumHeight(180);
    _cameraPreview->setAlignment(Qt::AlignCenter);
    _cameraPreview->setText(QStringLiteral("Vorschau aus \u2013 Kamera testen klicken"));
    _cameraPreview->hide();
    layout->addWidget(_cameraPreview);

    auto *outputTitle = new QLabel(QStringLiteral("Lautsprecher"), this);
    outputTitle->setObjectName(QStringLiteral("SettingsCardTitle"));
    layout->addWidget(outputTitle);

    _outputCombo = new QComboBox(this);
    _outputCombo->setObjectName(QStringLiteral("AudioDeviceCombo"));
    layout->addWidget(_outputCombo);

    auto *outputRow = new QHBoxLayout;
    outputRow->setSpacing(Metrics::SpacingS);
    _outputTestButton = new QPushButton(QStringLiteral("Ausgabe testen"), this);
    _outputTestButton->setObjectName(QStringLiteral("PanelSecondaryBtn"));
    outputRow->addWidget(_outputTestButton);
    outputRow->addStretch();
    layout->addLayout(outputRow);

    auto *hint = new QLabel(
        QStringLiteral("Die Auswahl wird f\u00FCr Anrufe in Link verwendet."), this);
    hint->setObjectName(QStringLiteral("FolderStatusLabel"));
    hint->setWordWrap(true);
    layout->addWidget(hint);

    auto *diagTitle = new QLabel(QStringLiteral("Diagnose"), this);
    diagTitle->setObjectName(QStringLiteral("SettingsCardTitle"));
    layout->addWidget(diagTitle);

    _diagnosticsButton = new QPushButton(QStringLiteral("Medien-System pr\u00FCfen"), this);
    _diagnosticsButton->setObjectName(QStringLiteral("PanelSecondaryBtn"));
    layout->addWidget(_diagnosticsButton);

    _diagnosticsResult = new QLabel(this);
    _diagnosticsResult->setObjectName(QStringLiteral("MediaDiagnosticsResult"));
    _diagnosticsResult->setWordWrap(true);
    _diagnosticsResult->setTextInteractionFlags(Qt::TextSelectableByMouse);
    _diagnosticsResult->hide();
    layout->addWidget(_diagnosticsResult);

    layout->addStretch();

    _mediaDevices = new QMediaDevices(this);
    populateDevices();
    connect(_mediaDevices, &QMediaDevices::audioInputsChanged, this, &AudioVideoSettings::populateDevices);
    connect(_mediaDevices, &QMediaDevices::audioOutputsChanged, this, &AudioVideoSettings::populateDevices);
    connect(_mediaDevices, &QMediaDevices::videoInputsChanged, this, &AudioVideoSettings::populateDevices);

    connect(_inputCombo, &QComboBox::activated, this, [this](int) {
        storeSelection();
        if (_audioSource) {
            // The running test captures from the previously selected device.
            stopMicTest();
            startMicTest();
        }
    });
    connect(_outputCombo, &QComboBox::activated, this, [this](int) { storeSelection(); });
    connect(_cameraCombo, &QComboBox::activated, this, [this](int) {
        storeSelection();
        if (_camera && _camera->isActive()) {
            stopCameraPreview();
            startCameraPreview();
        }
    });

    // The dropdown popups are top-level windows outside the widget
    // hierarchy — theme them explicitly (QSS ancestor rules can't reach).
    const auto *theme = SouveraTheme::instance();
    theme->styleComboPopup(_inputCombo);
    theme->styleComboPopup(_outputCombo);
    theme->styleComboPopup(_cameraCombo);

    _captureSession = new QMediaCaptureSession(this);
    _previewSink = new QVideoSink(this);
    _captureSession->setVideoSink(_previewSink);
    connect(_previewSink, &QVideoSink::videoFrameChanged, this, [this](const QVideoFrame &frame) {
        if (!frame.isValid()) return;
        const auto image = frame.toImage().scaled(
            _cameraPreview->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation);
        _cameraPreview->setPixmap(QPixmap::fromImage(image));
    });
    connect(_cameraTestButton, &QPushButton::toggled, this, [this](bool checked) {
        if (checked) startCameraPreview(); else stopCameraPreview();
    });
    connect(_micTestButton, &QPushButton::toggled, this, [this](bool checked) {
        if (checked) startMicTest(); else stopMicTest();
    });
    connect(_outputTestButton, &QPushButton::clicked, this, [this]() { playTestTone(); });
    connect(_diagnosticsButton, &QPushButton::clicked, this, &AudioVideoSettings::runMediaDiagnostics);

    _levelTimer = new QTimer(this);
    _levelTimer->setInterval(LevelTimerMs);
    connect(_levelTimer, &QTimer::timeout, this, [this]() {
        if (!_sourceIo) return;
        // Peak level of the captured block, smoothed for a readable meter.
        const auto data = _sourceIo->readAll();
        const auto *samples = reinterpret_cast<const qint16 *>(data.constData());
        const auto count = data.size() / 2;
        qint16 peak = 0;
        for (int i = 0; i < count; ++i) {
            peak = qMax(peak, qint16(qAbs(samples[i])));
        }
        const auto level = int(qMin(100.0, peak / 32767.0 * 100.0 * 1.4));
        _levelSmoothed = qMax(level, _levelSmoothed * 70 / 100);
        _levelBar->setValue(_levelSmoothed);
    });
}

AudioVideoSettings::~AudioVideoSettings()
{
    stopMicTest();
    stopTestTone();
}

void AudioVideoSettings::populateDevices()
{
    _inputCombo->blockSignals(true);
    _outputCombo->blockSignals(true);
    _cameraCombo->blockSignals(true);
    _inputCombo->clear();
    _outputCombo->clear();
    _cameraCombo->clear();

    _inputCombo->addItem(QStringLiteral("Systemstandard"), QString());
    const auto inputs = QMediaDevices::audioInputs();
    for (const auto &device : inputs) {
        _inputCombo->addItem(device.description(), device.id());
    }
    _outputCombo->addItem(QStringLiteral("Systemstandard"), QString());
    const auto outputs = QMediaDevices::audioOutputs();
    for (const auto &device : outputs) {
        _outputCombo->addItem(device.description(), device.id());
    }
    _cameraCombo->addItem(QStringLiteral("Systemstandard"), QString());
    const auto cameras = QMediaDevices::videoInputs();
    for (const auto &device : cameras) {
        _cameraCombo->addItem(device.description(), device.id());
    }

    // Restore the persisted selection.
    QSettings settings;
    settings.beginGroup(settingsGroup());
    const auto storedInput = settings.value(QStringLiteral("audioInputId")).toString();
    const auto storedOutput = settings.value(QStringLiteral("audioOutputId")).toString();
    const auto storedCamera = settings.value(QStringLiteral("cameraId")).toString();
    settings.endGroup();

    const int inputIndex = _inputCombo->findData(storedInput);
    _inputCombo->setCurrentIndex(inputIndex >= 0 ? inputIndex : 0);
    const int outputIndex = _outputCombo->findData(storedOutput);
    _outputCombo->setCurrentIndex(outputIndex >= 0 ? outputIndex : 0);
    const int cameraIndex = _cameraCombo->findData(storedCamera);
    _cameraCombo->setCurrentIndex(cameraIndex >= 0 ? cameraIndex : 0);

    _inputCombo->blockSignals(false);
    _outputCombo->blockSignals(false);
    _cameraCombo->blockSignals(false);
}

void AudioVideoSettings::storeSelection()
{
    QSettings settings;
    settings.beginGroup(settingsGroup());
    settings.setValue(QStringLiteral("audioInputId"), _inputCombo->currentData().toString());
    settings.setValue(QStringLiteral("audioInputDescription"), _inputCombo->currentText());
    settings.setValue(QStringLiteral("audioOutputId"), _outputCombo->currentData().toString());
    settings.setValue(QStringLiteral("audioOutputDescription"), _outputCombo->currentText());
    settings.setValue(QStringLiteral("cameraId"), _cameraCombo->currentData().toString());
    settings.setValue(QStringLiteral("cameraDescription"), _cameraCombo->currentText());
    settings.endGroup();
}

QAudioDevice AudioVideoSettings::inputDevice()
{
    return MediaDeviceSettings::inputDevice();
}

QAudioDevice AudioVideoSettings::outputDevice()
{
    return MediaDeviceSettings::outputDevice();
}

QCameraDevice AudioVideoSettings::cameraDevice()
{
    QSettings settings;
    settings.beginGroup(settingsGroup());
    const auto stored = settings.value(QStringLiteral("cameraId")).toString();
    settings.endGroup();
    if (!stored.isEmpty()) {
        const auto cameras = QMediaDevices::videoInputs();
        for (const auto &device : cameras) {
            if (device.id() == stored.toUtf8()) return device;
        }
    }
    return QMediaDevices::defaultVideoInput();
}

void AudioVideoSettings::startCameraPreview()
{
    const auto device = cameraDevice();
    if (device.isNull()) {
        _cameraTestButton->setChecked(false);
        return;
    }
    _cameraPreview->show();
    _camera = new QCamera(device, this);
    _captureSession->setCamera(_camera);
    _camera->start();
}

void AudioVideoSettings::stopCameraPreview()
{
    if (_camera) {
        _camera->stop();
        delete _camera;
        _camera = nullptr;
    }
    _cameraPreview->hide();
    if (_cameraTestButton->isChecked()) {
        _cameraTestButton->setChecked(false);
    }
}

void AudioVideoSettings::startMicTest()
{
    const auto device = inputDevice();
    if (device.isNull()) {
        _micTestButton->setChecked(false);
        return;
    }

    QAudioFormat format;
    format.setSampleRate(SampleRate);
    format.setChannelCount(1);
    format.setSampleFormat(QAudioFormat::Int16);

    _audioSource = new QAudioSource(device, format, this);
    _sourceIo = _audioSource->start();
    if (!_sourceIo) {
        qCWarning(lcAudioVideoSettings) << "Microphone test failed to start";
        delete _audioSource;
        _audioSource = nullptr;
        _micTestButton->setChecked(false);
        return;
    }
    _levelTimer->start();
    _micTestButton->setText(QStringLiteral("Test beenden"));
}

void AudioVideoSettings::stopMicTest()
{
    _levelTimer->stop();
    if (_sourceIo) {
        _sourceIo->close();
        _sourceIo = nullptr;
    }
    if (_audioSource) {
        _audioSource->stop();
        delete _audioSource;
        _audioSource = nullptr;
    }
    _levelSmoothed = 0;
    _levelBar->setValue(0);
    _micTestButton->setText(QStringLiteral("Mikrofon testen"));
    if (_micTestButton->isChecked()) {
        _micTestButton->setChecked(false);
    }
}

void AudioVideoSettings::playTestTone()
{
    stopTestTone();
    const auto device = outputDevice();
    if (device.isNull()) return;

    QAudioFormat format;
    format.setSampleRate(SampleRate);
    format.setChannelCount(1);
    format.setSampleFormat(QAudioFormat::Int16);

    _audioSink = new QAudioSink(device, format, this);
    _sinkIo = _audioSink->start();
    if (!_sinkIo) {
        qCWarning(lcAudioVideoSettings) << "Output test failed to start";
        delete _audioSink;
        _audioSink = nullptr;
        return;
    }
    _sinkIo->write(makeTestTone());
    _toneStopTimer = new QTimer(this);
    _toneStopTimer->setSingleShot(true);
    _toneStopTimer->setInterval(ToneMs + 200);
    connect(_toneStopTimer, &QTimer::timeout, this, &AudioVideoSettings::stopTestTone);
    _toneStopTimer->start();
}

void AudioVideoSettings::stopTestTone()
{
    if (_toneStopTimer) {
        _toneStopTimer->stop();
        _toneStopTimer->deleteLater();
        _toneStopTimer = nullptr;
    }
    if (_sinkIo) {
        _sinkIo->close();
        _sinkIo = nullptr;
    }
    if (_audioSink) {
        _audioSink->stop();
        delete _audioSink;
        _audioSink = nullptr;
    }
}

// The result must be visible text in the page: a user with a broken media
// stack has to SEE what is missing, not dig through logs.
void AudioVideoSettings::runMediaDiagnostics()
{
    const auto mark = [](bool ok) {
        return ok ? QStringLiteral("\u2713") : QStringLiteral("\u2717");
    };
    QStringList lines;

#ifdef HAVE_GSTREAMER
    // 1. GStreamer initialisiert — the same on-demand gst_init_check the
    //    media engine performs before building its pipeline.
    bool gstReady = false;
    QString gstError;
    if (gst_is_initialized()) {
        gstReady = true;
    } else {
        GError *err = nullptr;
        gstReady = gst_init_check(nullptr, nullptr, &err);
        if (!gstReady) {
            gstError = QString::fromUtf8(err ? err->message : "unknown error");
            if (err) g_error_free(err);
        }
    }
    lines << (gstReady
        ? QString(mark(true) + QStringLiteral(" GStreamer initialisiert"))
        : QString(mark(false) + QStringLiteral(" GStreamer nicht initialisiert: ") + gstError));

    if (!gstReady) {
        lines << mark(false)
              + QStringLiteral(" Komponenten- und Ger\u00E4tepr\u00FCfung \u00FCbersprungen (GStreamer nicht initialisiert)");
    } else {
        // 2. Alle Komponenten: the exact pre-flight list the call engine
        //    verifies before it builds a pipeline.
        QString missing;
        const bool components = TalkMediaEngine::requiredElementsPresent(&missing);
        if (components) {
            lines << mark(true) + QStringLiteral(" Alle Medien-Komponenten vorhanden");
        } else {
            lines << mark(false) + QStringLiteral(" Fehlende Komponenten: ") + missing;
        }

        // 3.-6. Device presence plus the configured-selection match, from
        //       the same GstDeviceMonitor the engine routes devices with.
        const auto deviceCheck = [&mark](const QString &label, const QString &missingText,
                                         const QStringList &names,
                                         const QString &configured) -> QString {
            if (names.isEmpty()) {
                return mark(false) + QLatin1Char(' ') + missingText;
            }
            const bool isDefault = configured.isEmpty()
                || configured == QStringLiteral("Systemstandard");
            const bool matched = isDefault || deviceNameMatched(configured, names);
            QString detail;
            if (isDefault) {
                detail = QStringLiteral(" (Systemstandard)");
            } else if (matched) {
                detail = QStringLiteral(" \u2013 Auswahl \u201E%1\u201C gefunden").arg(configured);
            } else {
                detail = QStringLiteral(" \u2013 Auswahl \u201E%1\u201C nicht erkannt, Anrufe nutzen den Systemstandard")
                             .arg(configured);
            }
            return mark(matched)
                + QStringLiteral(" %1: %2 Ger\u00E4t(e) gefunden").arg(label).arg(names.size())
                + detail;
        };

        const auto sinks = gstDeviceNames("Audio/Sink");
        lines << deviceCheck(QStringLiteral("Mikrofon"),
                             QStringLiteral("Kein Mikrofon gefunden"),
                             gstDeviceNames("Audio/Source"),
                             MediaDeviceSettings::inputDescription());
        lines << deviceCheck(QStringLiteral("Lautsprecher"),
                             QStringLiteral("Kein Lautsprecher gefunden"),
                             sinks,
                             MediaDeviceSettings::outputDescription());
        lines << deviceCheck(QStringLiteral("Kamera"),
                             QStringLiteral("Keine Kamera gefunden"),
                             gstDeviceNames("Video/Source"),
                             MediaDeviceSettings::cameraDescription());

        // 6. Konfiguriertes Ausgabegerät: what the engine will actually
        //    route remote call audio to.
        const auto outputDesc = MediaDeviceSettings::outputDescription();
        const bool outputDefault = outputDesc.isEmpty()
            || outputDesc == QStringLiteral("Systemstandard");
        if (outputDefault) {
            lines << mark(true)
                  + QStringLiteral(" Ausgabe: Systemstandard (kein spezielles Ger\u00E4t konfiguriert)");
        } else if (deviceNameMatched(outputDesc, sinks)) {
            lines << mark(true)
                  + QStringLiteral(" Konfiguriertes Ausgabeger\u00E4t gefunden: ") + outputDesc;
        } else {
            lines << mark(false)
                  + QStringLiteral(" Konfiguriertes Ausgabeger\u00E4t \u201E%1\u201C nicht gefunden \u2013 Anrufe nutzen den Systemstandard")
                      .arg(outputDesc);
        }
    }
#else
    // Without the media engine there is nothing to pre-flight; tell the
    // user where calls run instead of showing an empty result.
    lines << mark(false)
          + QStringLiteral(" GStreamer-Medien-Engine in dieser Installation nicht enthalten \u2013 Anrufe laufen im Browser");
#endif

    _diagnosticsResult->setText(lines.join(QLatin1Char('\n')));
    _diagnosticsResult->show();
    qCInfo(lcAudioVideoSettings) << "Media diagnostics result:"
                                 << lines.join(QStringLiteral(" | "));
}

// Settings pages live inside a QStackedWidget for the whole app lifetime;
// a running mic test must never continue once the page is hidden.
void AudioVideoSettings::hideEvent(QHideEvent *event)
{
    stopMicTest();
    stopTestTone();
    stopCameraPreview();
    QWidget::hideEvent(event);
}

} // namespace OCC
