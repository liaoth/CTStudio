#pragma once

// Centralized Visual Studio 2026 Fluent UI Theme Manager.
//
// Single source of truth:
//   - Design tokens:  :/ct/design/design-tokens.json  (design/design-tokens.json)
//   - Stylesheets:    :/ct/themes/{main,dock,ribbon,dark,light,cool_breeze,high_contrast}.qss
//
// Exposes both the object-oriented ct::ui::ThemeManager singleton and the
// ergonomic ct::theme::* namespace facade.

#include <QByteArray>
#include <QColor>
#include <QObject>
#include <QString>

class QApplication;
class QWidget;

namespace ct::theme {

struct Tokens {
    QColor background;
    QColor surface;
    QColor border;
    QColor text;
    QColor secondaryText;
    QColor accent;
    QColor disabledText;
    int bodyPoint = 11;
    int secondaryPoint = 10;
    int titlePoint = 12;
    QColor action, actionHover, actionPressed, actionText, stopBackground, danger, focus, warning, ready;
};

struct Metrics {
    int titleBarHeight = 34;
    int ribbonTabHeight = 26;
    int titleButtonWidth = 36;
    int titleControlHeight = 26;
    int imageToolbarHeight = 32;
    int imageButtonSize = 26;
    int imageStatusHeight = 24;
    int controlRadius = 4;
    int panelRadius = 4;
    int controlHeight = 32, tableRowHeight = 32, dockTabHeight = 30;
    int panelPadding = 12, formGap = 8, groupGap = 16;
    int tabRadius = 4;
};

struct CanvasOverlayPalette {
    QColor calloutBg{24, 24, 24};
    QColor measureDefault{QStringLiteral("#3CE1FF")};
    QColor measureSelected{QStringLiteral("#FFBE32")};
    QColor measureText{QStringLiteral("#F5F7FA")};
    QColor crosshairDefault{QStringLiteral("#00E5A0")};
    QColor hudBg{16, 20, 28, 210};
    QColor hudText{QStringLiteral("#F0F4F8")};
    QColor hudSubtleText{QStringLiteral("#CBD5E1")};
    QColor hudMutedText{QStringLiteral("#94A3B8")};
    QColor hudHintText{QStringLiteral("#64748B")};
    QColor hudHistBg{15, 20, 30, 218};
    QColor hudHistBorder{79, 148, 255, 110};
    QColor hudHistBar{QStringLiteral("#4F94FF")};
    QColor badgeRawBg{180, 83, 9, 220};
    QColor badgeFilteredBg{30, 58, 138, 220};
    QColor badgeBorder{255, 255, 255, 80};
    QColor badgeText{QStringLiteral("#F8FAFC")};
    QColor caliperStroke{56, 189, 248, 110};
    QColor caliperFill{56, 189, 248, 16};
    QColor edgeSegment{QStringLiteral("#22D3EE")};
    QColor edgeMarker{QStringLiteral("#F59E0B")};
    QColor profileLine{QStringLiteral("#10B981")};
    QColor profileCorridorStroke{16, 185, 129, 120};
    QColor profileCorridorFill{16, 185, 129, 20};
    QColor handleStroke{QStringLiteral("#0F172A")};
    QColor handleFill{QStringLiteral("#E2E8F0")};
    QColor fftAxis{255, 255, 255, 70};
    QColor fftRingPrimary{QStringLiteral("#38BDF8")};
    QColor fftRingSecondary{QStringLiteral("#A855F7")};
    QColor fftNotchStroke{QStringLiteral("#F59E0B")};
    QColor fftNotchFill{245, 158, 11, 64};
};

struct VisualPalette {
    QColor chrome;
    QColor command;
    QColor canvas;
    QColor panel;
    QColor log;
    QColor divider;
    QColor hover;
    QColor pressed;
    CanvasOverlayPalette overlay{};
};

class Events final : public QObject {
    Q_OBJECT
public:
    static Events &instance();

signals:
    void changed(bool dark);
};

} // namespace ct::theme

namespace ct::ui {

enum class ThemeKind : int {
    System = 0,
    Light = 1,
    Dark = 2,
    CoolBreeze = 3
};

class ThemeManager final {
public:
    static ThemeManager &instance();

    // Ensure embedded Qt resources (icons, QSS themes, design-tokens.json) are registered.
    static void ensureResourcesLoaded();

    bool tokensLoadedFromJson() const;
    QString activeThemeKey() const;
    int motionDurationMs(bool normal = true) const;

    const ct::theme::Tokens &tokens() const;
    const ct::theme::Tokens &tokens(bool dark) const;
    ct::theme::Metrics metrics() const;
    const ct::theme::VisualPalette &visualPalette() const;

    bool isDark() const;
    int mode() const;
    void setMode(int mode);
    void setTheme(ThemeKind kind) { setMode(static_cast<int>(kind)); }
    void applyAppearance(int mode);
    void refreshAppearance();
    void reapplyPalette();

    QString styleSheet() const;
    QString dockStyleSheet() const;
    QString ribbonStyleSheet() const;
    QByteArray ribbonPaletteJson() const;

    void apply(QApplication &application);
    void applyNativeDarkFrame(QWidget *window) const;

private:
    ThemeManager();
    ThemeManager(const ThemeManager &) = delete;
    ThemeManager &operator=(const ThemeManager &) = delete;
};

} // namespace ct::ui

namespace ct::theme {

inline const Tokens &tokens() { return ct::ui::ThemeManager::instance().tokens(); }
inline const Tokens &tokens(bool dark) { return ct::ui::ThemeManager::instance().tokens(dark); }
inline Metrics metrics() { return ct::ui::ThemeManager::instance().metrics(); }
inline const VisualPalette &visualPalette() { return ct::ui::ThemeManager::instance().visualPalette(); }

inline bool isDark() { return ct::ui::ThemeManager::instance().isDark(); }
inline int mode() { return ct::ui::ThemeManager::instance().mode(); }
inline void setMode(int mode) { ct::ui::ThemeManager::instance().setMode(mode); }
inline void applyAppearance(int mode) { ct::ui::ThemeManager::instance().applyAppearance(mode); }
inline void refreshAppearance() { ct::ui::ThemeManager::instance().refreshAppearance(); }
inline void reapplyPalette() { ct::ui::ThemeManager::instance().reapplyPalette(); }

inline QString styleSheet() { return ct::ui::ThemeManager::instance().styleSheet(); }
inline QString dockStyleSheet() { return ct::ui::ThemeManager::instance().dockStyleSheet(); }
inline QString ribbonStyleSheet() { return ct::ui::ThemeManager::instance().ribbonStyleSheet(); }
inline QByteArray ribbonPaletteJson() { return ct::ui::ThemeManager::instance().ribbonPaletteJson(); }
inline void apply(QApplication &application) { ct::ui::ThemeManager::instance().apply(application); }
inline void applyNativeDarkFrame(QWidget *window) { ct::ui::ThemeManager::instance().applyNativeDarkFrame(window); }

} // namespace ct::theme
