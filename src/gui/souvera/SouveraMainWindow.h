/*
 * SPDX-FileCopyrightText: 2025 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef SOUVERAMAINWINDOW_H
#define SOUVERAMAINWINDOW_H

#include <QHash>
#include <QMainWindow>
#include <QPointer>
#include <QStackedWidget>

class QHBoxLayout;

namespace OCC {

class MailPanel;
class TalkPanel;
class DeckPanel;
class CalendarPanel;
class FilesPanel;
class NotesPanel;
class SettingsPanel;
class StatusHeader;
class LeftSidebar;

class SouveraMainWindow : public QMainWindow
{
    Q_OBJECT
public:
    explicit SouveraMainWindow(QWidget *parent = nullptr);
    ~SouveraMainWindow() override = default;

    [[nodiscard]] MailPanel *mailPanel() const { return _mailPanel; }
    class NotificationService *_notificationService = nullptr;
    [[nodiscard]] TalkPanel *talkPanel() const { return _talkPanel; }
    [[nodiscard]] DeckPanel *deckPanel() const { return _deckPanel; }
    [[nodiscard]] CalendarPanel *calendarPanel() const { return _calendarPanel; }
    [[nodiscard]] NotesPanel *notesPanel() const { return _notesPanel; }

    void switchToTab(int index);

    /** Opens the main window and shows the integrated settings page. */
    void showSettingsPage();

    /** Stops all background activity (polling, dialogs) before quit. */
    void prepareShutdown();

signals:
    void settingsRequested();

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void enforceWorkspaceSetup();
    void slotWorkspaceWizardDone(int result);

private:
    void setupUi();
    void setupAccountGate();
    void connectAccount(class AccountState *accountState);
    /** One ringing dialog per room — both call paths (server notifications
     *  and the Talk panel's fast conversation-poll detection) funnel here. */
    void showIncomingCallDialog(const QString &roomToken, const QString &callerName);
    void loadStyleSheet();

    LeftSidebar *_sidebar = nullptr;
    StatusHeader *_statusHeader = nullptr;
    QStackedWidget *_contentStack = nullptr;

    FilesPanel *_filesPanel = nullptr;
    MailPanel *_mailPanel = nullptr;
    int _mailTabIndex = 0; //!< sidebar/content position of the Mail panel
    TalkPanel *_talkPanel = nullptr;
    int _talkTabIndex = 1; //!< sidebar/content position of the Talk (Link) panel
    DeckPanel *_deckPanel = nullptr;
    CalendarPanel *_calendarPanel = nullptr;
    NotesPanel *_notesPanel = nullptr;
    SettingsPanel *_settingsPanel = nullptr;
    bool _setupPending = false;
    QHash<QString, QPointer<class IncomingCallDialog>> _incomingCallDialogs;
};

} // namespace OCC

#endif // SOUVERAMAINWINDOW_H
