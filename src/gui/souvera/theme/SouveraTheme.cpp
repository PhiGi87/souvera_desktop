/*
 * SPDX-FileCopyrightText: 2026 Souvera (Host-On Service Provider GmbH)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "SouveraTheme.h"

#include <QApplication>
#include <QComboBox>
#include <QFile>
#include <QListView>
#include <QHash>
#include <QLoggingCategory>
#include <QPainter>
#include <QPalette>
#include <QPixmapCache>
#include <QSettings>
#include <QSvgRenderer>

Q_LOGGING_CATEGORY(lcSouveraTheme, "souvera.theme")

namespace OCC {

namespace {

struct Palette {
    QColor background;
    QColor contentBackground;
    QColor sidebarBackground;
    QColor surface;
    QColor surfaceHover;
    QColor border;
    QColor borderStrong;
    QColor textPrimary;
    QColor textSecondary;
    QColor textMuted;
    QColor textDisabled;
    QColor accent;
    QColor accentHover;
    QColor accentPressed;
    QColor onAccent;
    QColor danger;
    QColor dangerHover;
    QColor success;
    QColor successHover;
    QColor warning;
};

// Dark theme: modern slate with a cool blue undertone. Surfaces step up
// gradually from the sidebar (deepest) to content and raised cards; text
// levels are clearly separated for hierarchy.
const Palette &darkPalette()
{
    static const Palette p{
        QStringLiteral("#10151d"),
        QStringLiteral("#141a23"),
        QStringLiteral("#0a0e14"),
        QStringLiteral("#1c2430"),
        QStringLiteral("#263140"),
        QStringLiteral("#263041"),
        QStringLiteral("#37455c"),
        QStringLiteral("#eef2f7"),
        QStringLiteral("#a9b4c4"),
        QStringLiteral("#6e7b8c"),
        QStringLiteral("#4d5970"),
        QStringLiteral("#38bdf8"),
        QStringLiteral("#5ec8fa"),
        QStringLiteral("#0ea5e9"),
        QStringLiteral("#0a1626"),
        QStringLiteral("#ef4444"),
        QStringLiteral("#f46565"),
        QStringLiteral("#34d399"),
        QStringLiteral("#59dfae"),
        QStringLiteral("#fbbf24"),
    };
    return p;
}

// Light theme: warm-neutral surfaces (soft stone grays) with a saturated
// blue accent; hover/press steps go darker for filled elements.
const Palette &lightPalette()
{
    static const Palette p{
        QStringLiteral("#f4f2ee"),
        QStringLiteral("#ffffff"),
        QStringLiteral("#ecebe6"),
        QStringLiteral("#ffffff"),
        QStringLiteral("#f2f0ea"),
        QStringLiteral("#e4e1d9"),
        QStringLiteral("#cfcbc1"),
        QStringLiteral("#201d18"),
        QStringLiteral("#5b564c"),
        QStringLiteral("#847e71"),
        QStringLiteral("#aca697"),
        QStringLiteral("#2563eb"),
        QStringLiteral("#1e53d2"),
        QStringLiteral("#1947b8"),
        QStringLiteral("#ffffff"),
        QStringLiteral("#dc2626"),
        QStringLiteral("#b91c1c"),
        QStringLiteral("#16a34a"),
        QStringLiteral("#15803d"),
        QStringLiteral("#d97706"),
    };
    return p;
}

const Palette &paletteFor(SouveraTheme::Theme theme)
{
    return theme == SouveraTheme::Theme::Dark ? darkPalette() : lightPalette();
}

QString rgba(const QColor &color, int alphaPercent)
{
    const auto alpha = alphaPercent / 100.0;
    return QStringLiteral("rgba(%1,%2,%3,%4)")
        .arg(color.red())
        .arg(color.green())
        .arg(color.blue())
        .arg(QString::number(alpha, 'g', 2));
}

QPixmap tintedSvgPixmap(const QString &resourcePath, const QColor &color, int size)
{
    const auto cacheKey = resourcePath + QLatin1Char(',') + color.name() + QLatin1Char(',') + QString::number(size);
    QPixmap cached;
    if (QPixmapCache::find(cacheKey, &cached)) {
        return cached;
    }

    QFile file(resourcePath);
    if (!file.open(QIODevice::ReadOnly)) {
        qCWarning(lcSouveraTheme) << "Could not open SVG resource" << resourcePath;
        return {};
    }
    const auto svgData = file.readAll();

    QSvgRenderer renderer(svgData);
    if (!renderer.isValid()) {
        qCWarning(lcSouveraTheme) << "Invalid SVG resource" << resourcePath;
        return {};
    }

    const auto renderSize = QSize(size * 2, size * 2);

    QImage mask(renderSize, QImage::Format_ARGB32);
    mask.fill(Qt::transparent);
    {
        QPainter maskPainter(&mask);
        renderer.render(&maskPainter);
    }

    QImage tinted(renderSize, QImage::Format_ARGB32);
    tinted.fill(color);
    {
        QPainter tintPainter(&tinted);
        tintPainter.setCompositionMode(QPainter::CompositionMode_DestinationIn);
        tintPainter.drawImage(0, 0, mask);
    }

    auto result = QPixmap::fromImage(tinted);
    result.setDevicePixelRatio(2.0);
    if (!result.isNull()) {
        QPixmapCache::insert(cacheKey, result);
    }
    return result;
}

} // namespace

SouveraTheme *SouveraTheme::instance()
{
    static auto *theme = new SouveraTheme(qApp);
    return theme;
}

SouveraTheme::SouveraTheme(QObject *parent)
    : QObject(parent)
{
    QSettings settings;
    const auto saved = settings.value(QStringLiteral("souvera/theme"), QStringLiteral("dark")).toString();
    _theme = saved.compare(QStringLiteral("light"), Qt::CaseInsensitive) == 0 ? Theme::Light : Theme::Dark;
}

void SouveraTheme::setTheme(Theme theme)
{
    if (_theme == theme) {
        return;
    }
    _theme = theme;

    QSettings settings;
    settings.setValue(QStringLiteral("souvera/theme"),
                      _theme == Theme::Light ? QStringLiteral("light") : QStringLiteral("dark"));

    applyPalette();
    applyStyleSheet();
    emit themeChanged();
}

void SouveraTheme::toggleTheme()
{
    setTheme(_theme == Theme::Dark ? Theme::Light : Theme::Dark);
}

QColor SouveraTheme::color(Color role) const
{
    const auto &p = paletteFor(_theme);
    switch (role) {
    case Color::Background:
        return p.background;
    case Color::ContentBackground:
        return p.contentBackground;
    case Color::SidebarBackground:
        return p.sidebarBackground;
    case Color::Surface:
        return p.surface;
    case Color::SurfaceHover:
        return p.surfaceHover;
    case Color::Border:
        return p.border;
    case Color::BorderStrong:
        return p.borderStrong;
    case Color::TextPrimary:
        return p.textPrimary;
    case Color::TextSecondary:
        return p.textSecondary;
    case Color::TextMuted:
        return p.textMuted;
    case Color::TextDisabled:
        return p.textDisabled;
    case Color::Accent:
        return p.accent;
    case Color::AccentHover:
        return p.accentHover;
    case Color::AccentPressed:
        return p.accentPressed;
    case Color::OnAccent:
        return p.onAccent;
    case Color::Danger:
        return p.danger;
    case Color::DangerHover:
        return p.dangerHover;
    case Color::Success:
        return p.success;
    case Color::SuccessHover:
        return p.successHover;
    case Color::Warning:
        return p.warning;
    }
    return {};
}

QPixmap SouveraTheme::pixmap(const QString &iconName, Color tint, int size) const
{
    const auto path = QStringLiteral(":/souvera/icons/") + iconName + QStringLiteral(".svg");
    return tintedSvgPixmap(path, color(tint), size);
}

QString SouveraTheme::styleSheet() const
{
    QFile file(QStringLiteral(":/souvera/souvera.qss"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qCCritical(lcSouveraTheme) << "Could not load souvera.qss - the app will run UNSTYLED. "
                                      "Check that Q_INIT_RESOURCE(souvera) was called in main().";
        return {};
    }

    auto qss = QString::fromUtf8(file.readAll());

    const auto &p = paletteFor(_theme);
    const auto overlay = _theme == Theme::Dark ? QColor(255, 255, 255) : QColor(0, 0, 0);

    QHash<QString, QString> tokens;
    tokens.insert(QStringLiteral("background"), p.background.name());
    tokens.insert(QStringLiteral("contentBackground"), p.contentBackground.name());
    tokens.insert(QStringLiteral("sidebarBackground"), p.sidebarBackground.name());
    tokens.insert(QStringLiteral("surface"), p.surface.name());
    tokens.insert(QStringLiteral("surfaceHover"), p.surfaceHover.name());
    tokens.insert(QStringLiteral("border"), p.border.name());
    tokens.insert(QStringLiteral("borderStrong"), p.borderStrong.name());
    tokens.insert(QStringLiteral("textPrimary"), p.textPrimary.name());
    tokens.insert(QStringLiteral("textSecondary"), p.textSecondary.name());
    tokens.insert(QStringLiteral("textMuted"), p.textMuted.name());
    tokens.insert(QStringLiteral("textDisabled"), p.textDisabled.name());
    tokens.insert(QStringLiteral("accent"), p.accent.name());
    tokens.insert(QStringLiteral("accentHover"), p.accentHover.name());
    tokens.insert(QStringLiteral("accentPressed"), p.accentPressed.name());
    tokens.insert(QStringLiteral("onAccent"), p.onAccent.name());
    tokens.insert(QStringLiteral("danger"), p.danger.name());
    tokens.insert(QStringLiteral("dangerHover"), p.dangerHover.name());
    tokens.insert(QStringLiteral("success"), p.success.name());
    tokens.insert(QStringLiteral("successHover"), p.successHover.name());
    tokens.insert(QStringLiteral("warning"), p.warning.name());
    tokens.insert(QStringLiteral("overlayHover"), rgba(overlay, 6));
    tokens.insert(QStringLiteral("overlayHoverStrong"), rgba(overlay, 10));
    tokens.insert(QStringLiteral("accentOverlay"), rgba(p.accent, 10));
    tokens.insert(QStringLiteral("accentOverlayHover"), rgba(p.accent, 15));
    tokens.insert(QStringLiteral("scrollThumb"), rgba(overlay, 35));
    tokens.insert(QStringLiteral("scrollThumbHover"), rgba(overlay, 55));

    const auto accentSecondary = _theme == Theme::Dark ? QColor(0x3b, 0x86, 0xd0) : QColor(0x23, 0x60, 0xc9);
    tokens.insert(QStringLiteral("accentSecondary"), accentSecondary.name());

    for (auto it = tokens.cbegin(); it != tokens.cend(); ++it) {
        qss.replace(QStringLiteral("@") + it.key() + QStringLiteral("@"), it.value());
    }

    qCInfo(lcSouveraTheme) << "QSS loaded:" << qss.size() << "chars,"
                           << (_theme == Theme::Dark ? "dark" : "light") << "theme,"
                           << "accent=" << p.accent.name();
    return qss;
}

void SouveraTheme::applyStyleSheet() const
{
    if (!qApp) {
        return;
    }
    auto sheet = styleSheet();
    if (sheet.isEmpty()) {
        qCCritical(lcSouveraTheme) << "Refusing to apply an empty stylesheet.";
        return;
    }
    qApp->setStyleSheet(sheet);
}

void SouveraTheme::styleComboPopup(QComboBox *combo) const
{
    if (!combo || !combo->view()) {
        return;
    }
    // The dropdown list is a top-level popup window outside the widget
    // hierarchy — ancestor stylesheet rules (e.g. #ContentArea) cannot
    // reach it and the native palette paints white bars around the dark
    // list. Theme the container directly.
    if (auto *container = combo->view()->parentWidget()) {
        container->setStyleSheet(QStringLiteral(
            "background: %1; border: 1px solid %2; border-radius: 10px;")
            .arg(color(Color::Surface).name(),
                 color(Color::BorderStrong).name()));
    }
    if (auto *view = qobject_cast<QWidget *>(combo->view())) {
        view->setStyleSheet(QStringLiteral(
            "QListView { background: %1; color: %2; border: none; outline: none; }"
            "QListView::item { min-height: 28px; padding: 5px 12px;"
            "  margin: 1px 2px; border-radius: 8px; }"
            "QListView::item:hover { background: %3; color: %2; }"
            "QListView::item:selected { background: %4; color: %5; }")
            .arg(color(Color::Surface).name(),
                 color(Color::TextPrimary).name(),
                 color(Color::SurfaceHover).name(),
                 color(Color::Accent).name(),
                 color(Color::OnAccent).name()));
    }
}

void SouveraTheme::applyPalette() const
{
    if (!qApp) {
        return;
    }

    const auto &p = paletteFor(_theme);

    QPalette palette;
    palette.setColor(QPalette::All, QPalette::Window, p.background);
    palette.setColor(QPalette::All, QPalette::WindowText, p.textPrimary);
    palette.setColor(QPalette::All, QPalette::Base, p.contentBackground);
    palette.setColor(QPalette::All, QPalette::AlternateBase, p.surface);
    palette.setColor(QPalette::All, QPalette::Text, p.textPrimary);
    palette.setColor(QPalette::All, QPalette::Button, p.surface);
    palette.setColor(QPalette::All, QPalette::ButtonText, p.textPrimary);
    palette.setColor(QPalette::All, QPalette::Highlight, p.accent);
    palette.setColor(QPalette::All, QPalette::HighlightedText, p.onAccent);
    palette.setColor(QPalette::All, QPalette::ToolTipBase, p.surface);
    palette.setColor(QPalette::All, QPalette::ToolTipText, p.textPrimary);
    palette.setColor(QPalette::All, QPalette::PlaceholderText, p.textMuted);
    palette.setColor(QPalette::All, QPalette::Link, p.accent);
    palette.setColor(QPalette::All, QPalette::LinkVisited, p.accentHover);
    palette.setColor(QPalette::Disabled, QPalette::Text, p.textDisabled);
    palette.setColor(QPalette::Disabled, QPalette::ButtonText, p.textDisabled);
    palette.setColor(QPalette::Disabled, QPalette::Button, p.background);

    qApp->setPalette(palette);
}

void SouveraTheme::applyTheme()
{
    auto *theme = instance();
    theme->applyPalette();
    theme->applyStyleSheet();
}

} // namespace OCC
