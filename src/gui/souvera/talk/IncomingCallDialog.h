/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef INCOMINGCALLDIALOG_H
#define INCOMINGCALLDIALOG_H

#include <QDialog>

class QLabel;
class QTimer;
class QAudioSink;
class QIODevice;

namespace OCC {

/**
 * @brief Native incoming call dialog with ring tone, accept and decline.
 *
 * Shown when a Talk call notification arrives from the server. Plays a
 * repeating ring tone until the user accepts or declines. On accept the
 * accepted(roomToken) signal is emitted — the caller is responsible for
 * switching to the Talk panel and joining the call. The muted accept
 * ("Stumm annehmen") joins with the microphone muted; because the caller
 * connects to accepted(roomToken) without a muted parameter, the choice is
 * recorded via takeLastAcceptWasMuted() and consumed by TalkPanel.
 */
class IncomingCallDialog : public QDialog
{
    Q_OBJECT
public:
    explicit IncomingCallDialog(const QString &roomToken, const QString &callerName,
                                QWidget *parent = nullptr);
    ~IncomingCallDialog() override;

    /** Returns and clears whether the most recent accept on any dialog was
     *  the muted variant ("Stumm annehmen"). TalkPanel consumes this in
     *  joinCallForRoom() because the window-level accepted() connection
     *  joins the room without a muted parameter. */
    static bool takeLastAcceptWasMuted();

signals:
    void accepted(const QString &roomToken);

private:
    void startRing();
    void stopRing();
    void closeEvent(QCloseEvent *event) override;

    static bool _lastAcceptWasMuted; //!< set by the last accept button click

    QString _roomToken;
    QLabel *_callerLabel = nullptr;
    QPushButton *_acceptButton = nullptr;
    QPushButton *_acceptMutedButton = nullptr; //!< "Stumm annehmen"
    QPushButton *_declineButton = nullptr;
    QAudioSink *_ringSink = nullptr;
    qint64 _ringPhase = 0;
    QIODevice *_ringIo = nullptr;
    QTimer *_ringTimer = nullptr;
};

} // namespace OCC

#endif // INCOMINGCALLDIALOG_H
