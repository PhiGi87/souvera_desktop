/*
 * SPDX-FileCopyrightText: 2025 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "SouveraMainWindow.h"

#include "systray.h"

#include "StatusHeader.h"
#include "LeftSidebar.h"
#include "FilesPanel.h"
#include "mail/MailPanel.h"
#include "talk/TalkPanel.h"
#include "talk/IncomingCallDialog.h"
#include "deck/DeckPanel.h"
#include "notifications/NotificationService.h"
#include "calendar/CalendarPanel.h"
#include "notes/NotesPanel.h"
#include "SettingsPanel.h"
#include "accountmanager.h"
#include "owncloudsetupwizard.h"
#include "accountstate.h"
#include "theme/SouveraTheme.h"

#include <QApplication>
#include <QCloseEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QLoggingCategory>
#include <QScreen>
#include <QSettings>
#include <QTimer>
#include <QShortcut>
#include <QVBoxLayout>

Q_LOGGING_CATEGORY(lcSouveraMainWindow, "souvera.mainwindow")

namespace OCC {

SouveraMainWindow::SouveraMainWindow(QWidget *parent)
    : QMainWindow(parent)
{
    qDebug() << "[SouveraMainWindow] constructor started";
    setWindowTitle(QStringLiteral("Souvera Workspace"));
    setWindowFlags(Qt::Window | Qt::WindowTitleHint | Qt::WindowSystemMenuHint
                   | Qt::WindowMinimizeButtonHint | Qt::WindowMaximizeButtonHint
                   | Qt::WindowCloseButtonHint);
    setAttribute(Qt::WA_QuitOnClose, false);

    loadStyleSheet();
    qDebug() << "[SouveraMainWindow] loadStyleSheet done";
    setupUi();
    qDebug() << "[SouveraMainWindow] setupUi done";

    QSettings settings;
    settings.beginGroup(QStringLiteral("souveraMainWindow"));
    const auto geometry = settings.value(QStringLiteral("geometry"));
    const auto maximized = settings.value(QStringLiteral("maximized"), true).toBool();
    settings.endGroup();

    if (geometry.isValid()) {
        restoreGeometry(geometry.toByteArray());
    } else {
        resize(1280, 860);
        if (auto *screen = QApplication::primaryScreen()) {
            const auto geo = screen->availableGeometry();
            move((geo.width() - width()) / 2, (geo.height() - height()) / 2);
        }
    }
    if (maximized) {
        setWindowState(windowState() | Qt::WindowMaximized);
    }

    // Fullscreen toggle (F11)
    auto *fullscreenShortcut = new QShortcut(QKeySequence(Qt::Key_F11), this);
    connect(fullscreenShortcut, &QShortcut::activated, this, [this]() {
        setWindowState(isFullScreen() ? (windowState() & ~Qt::WindowFullScreen)
                                      : (windowState() | Qt::WindowFullScreen));
    });

    switchToTab(0);

    setupAccountGate();
    qDebug() << "[SouveraMainWindow] setupAccountGate done — constructor complete";
}

void SouveraMainWindow::setupAccountGate()
{
    auto *am = AccountManager::instance();
    if (!am) return;

    // As soon as a workspace account exists, unlock the window and wire
    // every panel to it (the wizard adds the account at runtime).
    connect(am, &AccountManager::accountAdded, this, [this](AccountState *state) {
        if (_setupPending) {
            _setupPending = false;
            setEnabled(true);
        }
        connectAccount(state);
    });

    connect(am, &AccountManager::accountRemoved, this, [this]() {
        auto *manager = AccountManager::instance();
        if (manager && manager->accounts().isEmpty()) {
            // Mandatory setup again: close the workspace content, disable the
            // window and bring the login wizard back to the front.
            _setupPending = true;
            setEnabled(false);
            showNormal(); // un-fullscreen so the wizard is visible
            QTimer::singleShot(200, this, &SouveraMainWindow::enforceWorkspaceSetup);
        }
    });

    const auto accounts = am->accounts();
    if (accounts.isEmpty()) {
        // Mandatory workspace setup: the wizard stays in front until the
        // connection to *.souvera.work exists; nothing is clickable before.
        _setupPending = true;
        setEnabled(false);
        QTimer::singleShot(200, this, &SouveraMainWindow::enforceWorkspaceSetup);
    } else {
        connectAccount(accounts.first().data());
    }
}

void SouveraMainWindow::showIncomingCallDialog(const QString &roomToken, const QString &callerName)
{
    // One dialog per room: the Talk panel's conversation-poll detection and
    // the server notification path can both fire for the same call.
    if (_incomingCallDialogs.contains(roomToken)) return;

    auto *dialog = new IncomingCallDialog(roomToken, callerName, this);
    _incomingCallDialogs.insert(roomToken, dialog);
    connect(dialog, &IncomingCallDialog::destroyed, this, [this, roomToken]() {
        _incomingCallDialogs.remove(roomToken);
    });
    connect(dialog, &IncomingCallDialog::accepted, this,
            [this](const QString &token) {
        switchToTab(1); // Talk panel
        _talkPanel->joinCallForRoom(token);
    });
    dialog->show();
}

void SouveraMainWindow::connectAccount(AccountState *accountState)
{
    if (!accountState) return;
    qDebug() << "[SouveraMainWindow] connectAccount started";
    _mailPanel->setAccountState(accountState);
    qDebug() << "[SouveraMainWindow] mailPanel wired";
    _talkPanel->setAccountState(accountState);
    qDebug() << "[SouveraMainWindow] talkPanel wired";
    _deckPanel->setAccountState(accountState);
    _calendarPanel->setAccountState(accountState);
    _notesPanel->setAccountState(accountState);
    _filesPanel->setAccountState(accountState);
    _settingsPanel->setAccountState(accountState);
    if (!_notificationService) {
        _notificationService = new NotificationService(this);
    }
    _notificationService->setAccountState(accountState);
    connect(_notificationService, &NotificationService::incomingCall, this,
            [this](const QString &roomToken, const QString &callerName) {
        showIncomingCallDialog(roomToken, callerName);
    });
    connect(_talkPanel, &TalkPanel::incomingCallRequested, this,
            [this](const QString &roomToken, const QString &displayName) {
        showIncomingCallDialog(roomToken, displayName);
    });
    connect(_notificationService, &NotificationService::incomingCallGone, this,
            [this](const QString &roomToken) {
        // The caller hung up or the call was answered elsewhere: stop ringing.
        if (auto dialog = _incomingCallDialogs.take(roomToken)) {
            dialog->deleteLater();
        }
    });
    // Unread badge on the Mail tab: fed by the background poller and by the
    // mail panel itself (e.g. directly after opening a message).
    connect(_notificationService, &NotificationService::unreadMailCountChanged, this,
            [this](int count) {
        _sidebar->setBadge(_mailTabIndex, count);
    });
    connect(_mailPanel, &MailPanel::unreadCountChanged, this,
            [this](int count) {
        _sidebar->setBadge(_mailTabIndex, count);
    });
    // Unread badge on the Link (Talk) tab: fed by the Talk panel's 30s
    // background conversation poll.
    connect(_talkPanel, &TalkPanel::unreadMessagesChanged, this,
            [this](int total) {
        _sidebar->setBadge(_talkTabIndex, total);
    });
    // Clicking an OS notification (chat or mail) brings the workspace to
    // front and opens the Link tab where the news live.
    connect(Systray::instance(), &QSystemTrayIcon::messageClicked, this, [this]() {
        showNormal();
        raise();
        activateWindow();
        switchToTab(_talkTabIndex);
    });
}

void SouveraMainWindow::enforceWorkspaceSetup()
{
    auto *am = AccountManager::instance();
    if (!am || !am->accounts().isEmpty()) {
        return; // setup completed in the meantime
    }
    if (OwncloudSetupWizard::bringWizardToFrontIfVisible()) {
        return; // wizard is already open
    }
    OwncloudSetupWizard::runWizard(this, SLOT(slotWorkspaceWizardDone(int)), this);
}

void SouveraMainWindow::slotWorkspaceWizardDone(int result)
{
    Q_UNUSED(result)
    if (!_setupPending) return;

    auto *am = AccountManager::instance();
    if (am && !am->accounts().isEmpty()) {
        return; // accountAdded handler takes over
    }
    // Mandatory setup: re-open the wizard until the workspace is connected.
    QTimer::singleShot(200, this, &SouveraMainWindow::enforceWorkspaceSetup);
}

void SouveraMainWindow::setupUi()
{
    auto *root = new QWidget(this);
    root->setObjectName(QStringLiteral("ContentArea"));

    auto *rootLayout = new QHBoxLayout(root);
    rootLayout->setContentsMargins(0, 0, 0, 0);
    rootLayout->setSpacing(0);

    _sidebar = new LeftSidebar(root);
    _sidebar->addItem(QStringLiteral("mail"), QStringLiteral("Mail"));
    // Mail is the first sidebar item and the first content stack page below,
    // so both indexes are 0 by construction.
    _mailTabIndex = 0;
    _sidebar->addItem(QStringLiteral("chat"), QStringLiteral("Link"));
    _sidebar->addItem(QStringLiteral("folder"), QStringLiteral("Dateien"));
    _sidebar->addItem(QStringLiteral("board"), QStringLiteral("Deck"));
    _sidebar->addItem(QStringLiteral("calendar"), QStringLiteral("Kalender"));
    _sidebar->addItem(QStringLiteral("notes"), QStringLiteral("Notizen"));
    _sidebar->addItem(QStringLiteral("settings"), QStringLiteral("Einstellungen"));
    rootLayout->addWidget(_sidebar);

    auto *contentArea = new QWidget(root);
    contentArea->setObjectName(QStringLiteral("ContentArea"));
    auto *contentLayout = new QVBoxLayout(contentArea);
    contentLayout->setContentsMargins(0, 0, 0, 0);
    contentLayout->setSpacing(0);

    _statusHeader = new StatusHeader(contentArea);
    connect(_statusHeader, &StatusHeader::settingsClicked, this, [this]() {
        switchToTab(_contentStack->count() - 1);
        emit settingsRequested();
    });
    contentLayout->addWidget(_statusHeader);

    _mailPanel = new MailPanel(contentArea);
    _talkPanel = new TalkPanel(contentArea);
    _filesPanel = new FilesPanel(contentArea);
    _deckPanel = new DeckPanel(contentArea);
    _calendarPanel = new CalendarPanel(contentArea);
    _notesPanel = new NotesPanel(nullptr, contentArea);
    _settingsPanel = new SettingsPanel(contentArea);

    _contentStack = new QStackedWidget(contentArea);
    _contentStack->setObjectName(QStringLiteral("ContentArea"));
    _contentStack->addWidget(_mailPanel);
    _contentStack->addWidget(_talkPanel);
    _contentStack->addWidget(_filesPanel);
    _contentStack->addWidget(_deckPanel);
    _contentStack->addWidget(_calendarPanel);
    _contentStack->addWidget(_notesPanel);
    _contentStack->addWidget(_settingsPanel);
    contentLayout->addWidget(_contentStack, 1);

    rootLayout->addWidget(contentArea, 1);

    connect(_sidebar, &LeftSidebar::currentChanged, this, &SouveraMainWindow::switchToTab);
    connect(_settingsPanel, &SettingsPanel::viewSettingsChanged,
            _mailPanel, &MailPanel::applyViewSettings);

    setCentralWidget(root);
}

void SouveraMainWindow::loadStyleSheet()
{
    // The QSS is applied immediately (safe during construction).
    // The palette is deferred to after the window is shown — changing
    // the global palette while the Systray QML engine and other widgets
    // are mid-initialization can crash on Windows.
    SouveraTheme::instance()->applyStyleSheet();
    QTimer::singleShot(0, this, []() {
        SouveraTheme::instance()->applyPalette();
    });
}

void SouveraMainWindow::switchToTab(int index)
{
    if (index < 0 || index >= _contentStack->count()) return;
    _contentStack->setCurrentIndex(index);
    _sidebar->setCurrentIndex(index);
    // Mail became visible: refresh the unread count right away instead of
    // waiting for the next poll.
    if (index == _mailTabIndex && _notificationService) {
        _notificationService->refreshMail();
    }
}

void SouveraMainWindow::showSettingsPage()
{
    // Settings live at the end of the content stack (after mail, talk,
    // files, deck, calendar, notes).
    switchToTab(_contentStack->count() - 1);
    showNormal();
    raise();
    activateWindow();
}

void SouveraMainWindow::prepareShutdown()
{
    if (_notificationService) {
        _notificationService->stop();
    }
    if (_talkPanel) {
        _talkPanel->stopBackgroundWork();
    }
    // Dismiss any ringing incoming-call dialogs so nothing holds audio.
    for (auto it = _incomingCallDialogs.begin(); it != _incomingCallDialogs.end(); ++it) {
        if (auto dialog = it.value()) {
            dialog->close();
        }
    }
    _incomingCallDialogs.clear();
}

void SouveraMainWindow::closeEvent(QCloseEvent *event)
{
    QSettings settings;
    settings.beginGroup(QStringLiteral("souveraMainWindow"));
    settings.setValue(QStringLiteral("geometry"), saveGeometry());
    settings.setValue(QStringLiteral("maximized"), isMaximized());
    settings.endGroup();

    hide();
    event->ignore();
}

} // namespace OCC
