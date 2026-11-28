#include "Theme.h"
#include "AppSettings.h"
#include "IconManager.h"

#include <DockManager.h>

#include <QApplication>
#include <QColor>
#include <QDialog>
#include <QEvent>
#include <QFile>
#include <QFont>
#include <QGuiApplication>
#include <QObject>
#include <QPalette>
#include <QPointer>
#include <QScopeGuard>
#include <QStyleFactory>
#include <QStyleHints>
#include <QTimer>
#include <QWidget>

#include <algorithm>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dwmapi.h>
#endif

namespace ct::theme {
namespace {

struct Vs2026Palette {
    QString shellBg;
    QString panelBg;
    QString canvasBg;
    QString surfaceSubtle;
    QString controlBg;
    QString controlHover;
    QString controlPressed;
    QString controlDisabled;
    QString borderDefault;
    QString borderStrong;
    QString borderSubtle;
    QString textPrimary;
    QString textSecondary;
    QString textDisabled;
    QString accent;
    QString accentHover;
    QString accentPressed;
    QString selectionBg;
    QString danger;
    QString warn;
    QString ok;
    QString scrollHandle;
    QString scrollHandleHover;
    bool dark = true;
};

const Vs2026Palette kVs26Dark{
    QStringLiteral("#181818"), QStringLiteral("#1F1F1F"), QStringLiteral("#141414"),
    QStringLiteral("#252526"), QStringLiteral("#2B2B2B"), QStringLiteral("#343434"),
    QStringLiteral("#232323"), QStringLiteral("#222222"), QStringLiteral("#3D3D3D"),
    QStringLiteral("#525252"), QStringLiteral("#2C2C2C"), QStringLiteral("#F0F0F0"),
    QStringLiteral("#A6A6A6"), QStringLiteral("#666666"), QStringLiteral("#9184EE"),
    QStringLiteral("#A397F2"), QStringLiteral("#7D6FDF"), QStringLiteral("#312D4B"),
    QStringLiteral("#F14C4C"), QStringLiteral("#CCA700"), QStringLiteral("#4EC9B0"),
    QStringLiteral("rgba(240, 240, 240, 0.22)"), QStringLiteral("rgba(240, 240, 240, 0.42)"),
    true
};

const Vs2026Palette kVs26Light{
    QStringLiteral("#F3F3F3"), QStringLiteral("#FFFFFF"), QStringLiteral("#202020"),
    QStringLiteral("#F8F8F8"), QStringLiteral("#FFFFFF"), QStringLiteral("#F5F5F5"),
    QStringLiteral("#EAEAEA"), QStringLiteral("#F5F5F5"), QStringLiteral("#E1DFDD"),
    QStringLiteral("#C8C6C4"), QStringLiteral("#EDECEA"), QStringLiteral("#1F1F1F"),
    QStringLiteral("#616161"), QStringLiteral("#A19F9D"), QStringLiteral("#5649B0"),
    QStringLiteral("#6658C4"), QStringLiteral("#473B99"), QStringLiteral("#ECEAF8"),
    QStringLiteral("#C42B1C"), QStringLiteral("#9D5D00"), QStringLiteral("#107C10"),
    QStringLiteral("rgba(31, 31, 31, 0.22)"), QStringLiteral("rgba(31, 31, 31, 0.44)"),
    false
};

const Vs2026Palette kVs26CoolBreeze{
    QStringLiteral("#1A1F26"), QStringLiteral("#212730"), QStringLiteral("#14171C"),
    QStringLiteral("#272E38"), QStringLiteral("#2D3542"), QStringLiteral("#36404F"),
    QStringLiteral("#252C36"), QStringLiteral("#242932"), QStringLiteral("#3A4352"),
    QStringLiteral("#4F5B6E"), QStringLiteral("#2E3643"), QStringLiteral("#EDF2F7"),
    QStringLiteral("#9CA8B8"), QStringLiteral("#5C6675"), QStringLiteral("#4CA3E8"),
    QStringLiteral("#64B2EE"), QStringLiteral("#3A8FD4"), QStringLiteral("#24384D"),
    QStringLiteral("#F14C4C"), QStringLiteral("#CCA700"), QStringLiteral("#4EC9B0"),
    QStringLiteral("rgba(237, 242, 247, 0.22)"), QStringLiteral("rgba(237, 242, 247, 0.42)"),
    true
};

const Vs2026Palette kHighContrast{
    QStringLiteral("#000000"), QStringLiteral("#0A0A0A"), QStringLiteral("#000000"),
    QStringLiteral("#141414"), QStringLiteral("#000000"), QStringLiteral("#1F1F1F"),
    QStringLiteral("#2B2B2B"), QStringLiteral("#000000"), QStringLiteral("#1AEBFF"),
    QStringLiteral("#FFFFFF"), QStringLiteral("#1AEBFF"), QStringLiteral("#FFFFFF"),
    QStringLiteral("#E0E0E0"), QStringLiteral("#808080"), QStringLiteral("#1AEBFF"),
    QStringLiteral("#66F3FF"), QStringLiteral("#00C8DB"), QStringLiteral("#003A40"),
    QStringLiteral("#FF5555"), QStringLiteral("#FFD600"), QStringLiteral("#3FF23F"),
    QStringLiteral("#1AEBFF"), QStringLiteral("#FFFFFF"),
    true
};

bool g_dark = true;
int g_mode = 0; // 0=System, 1=Light, 2=Dark, 3=CoolBreeze

bool effectiveContrast() {
#ifdef _WIN32
    HIGHCONTRASTW contrast{sizeof(HIGHCONTRASTW)};
    if (::SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
        (contrast.dwFlags & HCF_HIGHCONTRASTON)) return true;
#endif
    return AppSettings::instance().highContrast();
}

const Vs2026Palette &activePalette() {
    if (effectiveContrast()) return kHighContrast;
    if (g_mode == 3) return kVs26CoolBreeze;
    if (g_mode == 1) return kVs26Light;
    if (g_mode == 2) return kVs26Dark;
    return g_dark ? kVs26Dark : kVs26Light;
}

bool effectiveDark() { return activePalette().dark; }

Tokens makeTokens(const Vs2026Palette &p) {
    return {QColor(p.shellBg), QColor(p.panelBg), QColor(p.borderDefault),
            QColor(p.textPrimary), QColor(p.textSecondary), QColor(p.accent),
            QColor(p.textDisabled), 9, 8, 10};
}

VisualPalette makeVisual(const Vs2026Palette &p) {
    return {QColor(p.shellBg), QColor(p.panelBg), QColor(p.canvasBg),
            QColor(p.panelBg), QColor(p.shellBg), QColor(p.borderDefault),
            QColor(p.controlHover), QColor(p.controlPressed)};
}

QString substituteTokens(QString tpl, const Vs2026Palette &p, double fontScale, int density) {
    const int ctrlH = qRound((density == 0 ? 24 : density == 2 ? 32 : 28) * fontScale);
    const int tabPadV = qRound((density == 0 ? 4 : density == 2 ? 8 : 6) * fontScale);
    const int tabPadH = qRound((density == 0 ? 10 : density == 2 ? 16 : 12) * fontScale);
    const int imgBtn = metrics().imageButtonSize;
    const int imgStat = metrics().imageStatusHeight;
    const double ptBody = 9.0 * fontScale;
    const double ptSmall = 8.5 * fontScale;
    const double ptTitle = 9.5 * fontScale;
    const double ptPageTitle = 13.0 * fontScale;

    tpl.replace(QStringLiteral("@SHELL_BG"), p.shellBg);
    tpl.replace(QStringLiteral("@PANEL_BG"), p.panelBg);
    tpl.replace(QStringLiteral("@CANVAS_BG"), p.canvasBg);
    tpl.replace(QStringLiteral("@SUBTLE_BG"), p.surfaceSubtle);
    tpl.replace(QStringLiteral("@CTRL_BG"), p.controlBg);
    tpl.replace(QStringLiteral("@CTRL_HOVER"), p.controlHover);
    tpl.replace(QStringLiteral("@CTRL_PRESS"), p.controlPressed);
    tpl.replace(QStringLiteral("@CTRL_DIS"), p.controlDisabled);
    tpl.replace(QStringLiteral("@BORDER_DEF"), p.borderDefault);
    tpl.replace(QStringLiteral("@BORDER_STRONG"), p.borderStrong);
    tpl.replace(QStringLiteral("@BORDER_SUB"), p.borderSubtle);
    tpl.replace(QStringLiteral("@TEXT_PRI"), p.textPrimary);
    tpl.replace(QStringLiteral("@TEXT_SEC"), p.textSecondary);
    tpl.replace(QStringLiteral("@TEXT_DIS"), p.textDisabled);
    tpl.replace(QStringLiteral("@ACCENT_HOVER"), p.accentHover);
    tpl.replace(QStringLiteral("@ACCENT_PRESS"), p.accentPressed);
    tpl.replace(QStringLiteral("@ACCENT"), p.accent);
    tpl.replace(QStringLiteral("@SEL_BG"), p.selectionBg);
    tpl.replace(QStringLiteral("@DANGER"), p.danger);
    tpl.replace(QStringLiteral("@WARN"), p.warn);
    tpl.replace(QStringLiteral("@OK"), p.ok);
    tpl.replace(QStringLiteral("@SCROLL_H"), p.scrollHandleHover);
    tpl.replace(QStringLiteral("@SCROLL"), p.scrollHandle);
    tpl.replace(QStringLiteral("@CTRL_H"), QString::number(ctrlH));
    tpl.replace(QStringLiteral("@TAB_PV"), QString::number(tabPadV));
    tpl.replace(QStringLiteral("@TAB_PH"), QString::number(tabPadH));
    tpl.replace(QStringLiteral("@IMG_BTN"), QString::number(imgBtn));
    tpl.replace(QStringLiteral("@IMG_STAT"), QString::number(imgStat));
    tpl.replace(QStringLiteral("@PT_BODY"), QString::number(ptBody, 'f', 1));
    tpl.replace(QStringLiteral("@PT_SMALL"), QString::number(ptSmall, 'f', 1));
    tpl.replace(QStringLiteral("@PT_TITLE"), QString::number(ptTitle, 'f', 1));
    tpl.replace(QStringLiteral("@PT_PAGE"), QString::number(ptPageTitle, 'f', 1));
    return tpl;
}

QString adsBaseStyleSheet(bool dark) {
    static QString cachedDark;
    static QString cachedLight;
    static bool darkLoaded = false;
    static bool lightLoaded = false;
    auto &loaded = dark ? darkLoaded : lightLoaded;
    auto &cached = dark ? cachedDark : cachedLight;
    if (!loaded) {
        loaded = true;
        QFile file(dark ? QStringLiteral(":/ads/stylesheets/default_dark.css")
                        : QStringLiteral(":/ads/stylesheets/default.css"));
        if (file.open(QIODevice::ReadOnly)) {
            cached = QString::fromUtf8(file.readAll());
        }
    }
    return cached;
}

void applyPalette(QApplication &application) {
    const auto &p = activePalette();
    QPalette pal;
    pal.setColor(QPalette::Window, QColor(p.shellBg));
    pal.setColor(QPalette::WindowText, QColor(p.textPrimary));
    pal.setColor(QPalette::Base, QColor(p.panelBg));
    pal.setColor(QPalette::AlternateBase, QColor(p.surfaceSubtle));
    pal.setColor(QPalette::ToolTipBase, QColor(p.controlBg));
    pal.setColor(QPalette::ToolTipText, QColor(p.textPrimary));
    pal.setColor(QPalette::Text, QColor(p.textPrimary));
    pal.setColor(QPalette::Button, QColor(p.controlBg));
    pal.setColor(QPalette::ButtonText, QColor(p.textPrimary));
    pal.setColor(QPalette::Dark, QColor(p.shellBg));
    pal.setColor(QPalette::Light, QColor(p.borderStrong));
    pal.setColor(QPalette::Mid, QColor(p.borderDefault));
    pal.setColor(QPalette::Shadow, QColor(0, 0, 0, 120));
    pal.setColor(QPalette::BrightText, QColor(p.danger));
    pal.setColor(QPalette::PlaceholderText, QColor(p.textDisabled));
    pal.setColor(QPalette::Highlight, QColor(p.accent));
    pal.setColor(QPalette::HighlightedText, QColor(QStringLiteral("#FFFFFF")));
    pal.setColor(QPalette::Link, QColor(p.accent));
    const QColor dis(p.textDisabled);
    for (auto role : {QPalette::Text, QPalette::ButtonText, QPalette::WindowText}) {
        pal.setColor(QPalette::Disabled, role, dis);
    }
    application.setPalette(pal);
}

// Authentic Visual Studio 2026 Fluent UI stylesheet — crisp 1px borders, 4px
// control radii, zero nested glowing cards, unmistakable 6-state feedback.
const char *kVs2026MainTemplate = R"QSS(
QWidget {
    color: @TEXT_PRI;
    font-family: "Segoe UI", "Microsoft YaHei UI";
    font-size: @PT_BODYpt;
}
QMainWindow, QDialog {
    background: @SHELL_BG;
}
QLabel#Secondary {
    color: @TEXT_SEC;
    font-size: @PT_SMALLpt;
}
QLabel#PanelTitle {
    color: @TEXT_PRI;
    font-size: @PT_TITLEpt;
    font-weight: 600;
}
QLabel#PanelSubtitle, QLabel#PanelField {
    color: @TEXT_SEC;
    font-size: @PT_SMALLpt;
}
QLabel#PanelValue {
    color: @TEXT_PRI;
    font-family: "Cascadia Mono", "Consolas";
    font-size: @PT_SMALLpt;
}
QLabel#PanelNote {
    color: @TEXT_SEC;
    font-size: @PT_SMALLpt;
}
QLabel#PanelBadge {
    background: @SUBTLE_BG;
    color: @TEXT_PRI;
    border: 1px solid @BORDER_DEF;
    border-radius: 3px;
    padding: 1px 6px;
    font-size: @PT_SMALLpt;
    font-weight: 500;
}
QWidget#StatusPanel, QWidget#FileExplorerPanel {
    background: @PANEL_BG;
}
QFrame#PanelCard {
    background: @PANEL_BG;
    border: none;
    border-top: 1px solid @BORDER_SUB;
    border-radius: 0px;
}
QFrame#PanelRowDivider {
    background: @BORDER_SUB;
    min-height: 1px;
    max-height: 1px;
    border: none;
}
QLabel#StatusLed {
    min-width: 7px;
    max-width: 7px;
    min-height: 7px;
    max-height: 7px;
    border-radius: 3px;
    background: @TEXT_DIS;
}
QLabel#StatusLed[status="ready"] { background: @OK; }
QLabel#StatusLed[status="demo"] { background: @WARN; }
QLabel#StatusLed[status="fault"] { background: @DANGER; }

QWidget#PanelSection { background: transparent; }
QToolButton#PanelSectionHeader {
    background: transparent;
    color: @TEXT_PRI;
    border: none;
    border-bottom: 1px solid @BORDER_DEF;
    border-radius: 0px;
    min-height: @CTRL_Hpx;
    padding: 2px 4px;
    text-align: left;
    font-size: @PT_TITLEpt;
    font-weight: 600;
}
QToolButton#PanelSectionHeader:hover {
    background: @CTRL_HOVER;
    border-radius: 4px;
}
QToolButton#PanelSectionHeader:pressed {
    background: @CTRL_PRESS;
}

QWidget#ImageDocumentHost, QWidget#ImageCanvasHost {
    background: @CANVAS_BG;
}
QToolButton#EmptyWorkspaceAddButton {
    background: @CTRL_BG;
    border: 1px solid @BORDER_DEF;
    border-radius: 4px;
    color: @TEXT_SEC;
    padding: 0;
}
QToolButton#EmptyWorkspaceAddButton:hover {
    background: @CTRL_HOVER;
    color: @TEXT_PRI;
    border-color: @ACCENT;
}
QWidget#LogToolbar {
    background: @SUBTLE_BG;
    border-bottom: 1px solid @BORDER_DEF;
}
QPlainTextEdit#LogView {
    background: @SHELL_BG;
    color: @TEXT_PRI;
    border: none;
    padding: 4px 8px;
    selection-background-color: @SEL_BG;
    selection-color: @TEXT_PRI;
    font-family: "Cascadia Mono", "Consolas";
    font-size: @PT_SMALLpt;
}
QToolBar#ImageToolbar {
    background: @SUBTLE_BG;
    border: none;
    border-bottom: 1px solid @BORDER_DEF;
    spacing: 2px;
    padding: 0px 4px;
}
QToolBar#ImageToolbar::separator {
    background: @BORDER_DEF;
    width: 1px;
    margin: 5px 4px;
}
QToolBar#ImageToolbar QToolButton, QWidget#FileExplorerPanel QToolButton {
    background: transparent;
    color: @TEXT_SEC;
    border: 1px solid transparent;
    border-radius: 4px;
    min-width: @IMG_BTNpx;
    max-width: @IMG_BTNpx;
    min-height: @IMG_BTNpx;
    max-height: @IMG_BTNpx;
    padding: 0px;
}
QToolBar#ImageToolbar QToolButton:hover, QWidget#FileExplorerPanel QToolButton:hover {
    background: @CTRL_HOVER;
    border-color: @BORDER_DEF;
    color: @TEXT_PRI;
}
QToolBar#ImageToolbar QToolButton:pressed, QWidget#FileExplorerPanel QToolButton:pressed {
    background: @CTRL_PRESS;
    border-color: @BORDER_STRONG;
}
QToolBar#ImageToolbar QToolButton:checked, QWidget#FileExplorerPanel QToolButton:checked {
    background: @SEL_BG;
    border-color: @ACCENT;
    color: @TEXT_PRI;
}
QToolBar#ImageToolbar QToolButton:disabled, QWidget#FileExplorerPanel QToolButton:disabled {
    color: @TEXT_DIS;
    background: transparent;
    border-color: transparent;
}

QLabel#ToolbarCaption {
    color: @TEXT_SEC;
    font-size: @PT_SMALLpt;
    padding: 0 2px;
}
QWidget#ImageStatusBar {
    background: @SHELL_BG;
    border-top: 1px solid @BORDER_DEF;
    min-height: @IMG_STATpx;
    max-height: @IMG_STATpx;
}
QLabel#ImageInfo {
    color: @TEXT_SEC;
    font-size: @PT_SMALLpt;
}
QLabel#ImageWL {
    color: @TEXT_PRI;
    font-family: "Cascadia Mono", "Consolas";
    font-size: @PT_SMALLpt;
}
QLabel#ImageZoom {
    background: @SUBTLE_BG;
    color: @TEXT_PRI;
    border: 1px solid @BORDER_DEF;
    border-radius: 3px;
    padding: 0px 6px;
    font-family: "Cascadia Mono", "Consolas";
    font-size: @PT_SMALLpt;
    font-weight: 600;
}
QLabel#ImageInfo[imageState="error"] {
    color: @DANGER;
}
QLabel#ImageProbe {
    color: @ACCENT;
    font-family: "Cascadia Mono", "Consolas";
    font-size: @PT_SMALLpt;
}
QWidget#ImageScrollCorner {
    background: @CANVAS_BG;
}

/* ===== Unified VS 2026 Buttons (6 unmistakable states) ===== */
QPushButton {
    background: @CTRL_BG;
    color: @TEXT_PRI;
    border: 1px solid @BORDER_DEF;
    border-radius: 4px;
    min-height: @CTRL_Hpx;
    padding: 0px 12px;
}
QPushButton:hover {
    background: @CTRL_HOVER;
    border-color: @BORDER_STRONG;
}
QPushButton:pressed {
    background: @CTRL_PRESS;
    border-color: @BORDER_DEF;
}
QPushButton:checked {
    background: @SEL_BG;
    border: 1px solid @ACCENT;
    color: @TEXT_PRI;
    font-weight: 600;
}
QPushButton:focus {
    border: 1px solid @ACCENT;
}
QPushButton:disabled {
    color: @TEXT_DIS;
    background: @CTRL_DIS;
    border-color: @BORDER_SUB;
}
QPushButton:default, QPushButton[variant="primary"] {
    background: @ACCENT;
    color: #FFFFFF;
    border: 1px solid @ACCENT;
    font-weight: 600;
}
QPushButton:default:hover, QPushButton[variant="primary"]:hover {
    background: @ACCENT_HOVER;
    border-color: @ACCENT_HOVER;
}
QPushButton:default:pressed, QPushButton[variant="primary"]:pressed {
    background: @ACCENT_PRESS;
    border-color: @ACCENT_PRESS;
}
QPushButton:default:disabled, QPushButton[variant="primary"]:disabled {
    background: @CTRL_DIS;
    color: @TEXT_DIS;
    border-color: @BORDER_SUB;
}
QPushButton[variant="secondary"] {
    background: @CTRL_BG;
    border: 1px solid @BORDER_DEF;
    color: @TEXT_PRI;
}
QPushButton[variant="secondary"]:hover {
    background: @CTRL_HOVER;
    border-color: @BORDER_STRONG;
}
QPushButton[variant="secondary"]:pressed {
    background: @CTRL_PRESS;
}
QPushButton[variant="secondary"]:checked {
    background: @SEL_BG;
    border-color: @ACCENT;
}

/* ===== Unified VS 2026 Fluent Inputs & SpinBoxes ===== */
QLineEdit, QComboBox, QSpinBox, QDoubleSpinBox {
    background: @CTRL_BG;
    color: @TEXT_PRI;
    border: 1px solid @BORDER_DEF;
    border-bottom: 1px solid @BORDER_STRONG;
    border-radius: 4px;
    min-height: @CTRL_Hpx;
    padding: 0px 8px;
    selection-background-color: @ACCENT;
    selection-color: #FFFFFF;
}
QLineEdit:hover, QComboBox:hover, QSpinBox:hover, QDoubleSpinBox:hover {
    background: @CTRL_HOVER;
    border-color: @BORDER_STRONG;
}
QLineEdit:focus, QComboBox:focus, QSpinBox:focus, QDoubleSpinBox:focus {
    background: @PANEL_BG;
    border: 1px solid @BORDER_STRONG;
    border-bottom: 2px solid @ACCENT;
}
QLineEdit:disabled, QComboBox:disabled, QSpinBox:disabled, QDoubleSpinBox:disabled {
    color: @TEXT_DIS;
    background: @CTRL_DIS;
    border-color: @BORDER_SUB;
}
QSpinBox, QDoubleSpinBox {
    padding-right: 22px;
}
QSpinBox::up-button, QDoubleSpinBox::up-button {
    subcontrol-origin: border;
    subcontrol-position: top right;
    width: 20px;
    border-left: 1px solid @BORDER_DEF;
    border-top-right-radius: 3px;
    background: @SUBTLE_BG;
}
QSpinBox::down-button, QDoubleSpinBox::down-button {
    subcontrol-origin: border;
    subcontrol-position: bottom right;
    width: 20px;
    border-left: 1px solid @BORDER_DEF;
    border-top: 1px solid @BORDER_SUB;
    border-bottom-right-radius: 3px;
    background: @SUBTLE_BG;
}
QSpinBox::up-button:hover, QDoubleSpinBox::up-button:hover,
QSpinBox::down-button:hover, QDoubleSpinBox::down-button:hover {
    background: @CTRL_HOVER;
}
QSpinBox::up-button:pressed, QDoubleSpinBox::up-button:pressed,
QSpinBox::down-button:pressed, QDoubleSpinBox::down-button:pressed {
    background: @CTRL_PRESS;
}
QSpinBox::up-arrow, QDoubleSpinBox::up-arrow {
    image: url(:/ct/icons/chevron-up.svg);
    width: 9px;
    height: 9px;
}
QSpinBox::down-arrow, QDoubleSpinBox::down-arrow {
    image: url(:/ct/icons/chevron-down.svg);
    width: 9px;
    height: 9px;
}
QComboBox::drop-down {
    border: none;
    width: 22px;
}
QComboBox::down-arrow {
    image: url(:/ct/icons/chevron-down.svg);
    width: 9px;
    height: 9px;
}
QComboBox QAbstractItemView {
    background: @PANEL_BG;
    color: @TEXT_PRI;
    border: 1px solid @BORDER_STRONG;
    border-radius: 6px;
    padding: 3px;
    selection-background-color: @SEL_BG;
    selection-color: @TEXT_PRI;
    outline: 0;
}

/* ===== CheckBox & ProgressBar ===== */
QCheckBox {
    color: @TEXT_PRI;
    spacing: 7px;
}
QCheckBox:disabled {
    color: @TEXT_DIS;
}
QCheckBox::indicator {
    width: 15px;
    height: 15px;
    background: @CTRL_BG;
    border: 1px solid @BORDER_STRONG;
    border-radius: 3px;
}
QCheckBox::indicator:hover {
    border-color: @ACCENT;
    background: @CTRL_HOVER;
}
QCheckBox::indicator:checked {
    background: @ACCENT;
    border-color: @ACCENT;
    image: url(:/ct/icons/check.svg);
}
QCheckBox::indicator:checked:hover {
    background: @ACCENT_HOVER;
    border-color: @ACCENT_HOVER;
}
QCheckBox::indicator:disabled {
    background: @CTRL_DIS;
    border-color: @BORDER_SUB;
}
QProgressBar {
    background: @CTRL_BG;
    border: 1px solid @BORDER_DEF;
    border-radius: 3px;
    text-align: center;
    color: @TEXT_PRI;
    min-height: 14px;
    max-height: 14px;
    font-size: @PT_SMALLpt;
}
QProgressBar::chunk {
    background: @ACCENT;
    border-radius: 2px;
}

/* ===== Tables, Trees & Lists ===== */
QTableWidget, QTableView, QTreeView, QListView {
    background: @PANEL_BG;
    alternate-background-color: @SUBTLE_BG;
    color: @TEXT_PRI;
    border: 1px solid @BORDER_DEF;
    border-radius: 0px;
    gridline-color: @BORDER_SUB;
    selection-background-color: @SEL_BG;
    selection-color: @TEXT_PRI;
    outline: 0;
}
QTableWidget::item, QTableView::item, QTreeView::item, QListView::item {
    padding: 2px 6px;
    border: none;
}
QTableWidget::item:hover, QTableView::item:hover, QTreeView::item:hover, QListView::item:hover {
    background: @CTRL_HOVER;
}
QTableWidget::item:selected, QTableView::item:selected,
QTreeView::item:selected, QListView::item:selected {
    background: @SEL_BG;
    color: @TEXT_PRI;
}
QHeaderView { background: @SUBTLE_BG; }
QHeaderView::section {
    background: @SUBTLE_BG;
    color: @TEXT_SEC;
    border: none;
    border-bottom: 1px solid @BORDER_DEF;
    border-right: 1px solid @BORDER_SUB;
    padding: 3px 8px;
    font-size: @PT_SMALLpt;
    font-weight: 600;
}
QTableCornerButton::section {
    background: @SUBTLE_BG;
    border: none;
}

/* ===== ScrollBars & Splitters ===== */
QScrollBar:vertical {
    background: transparent;
    width: 9px;
    margin: 2px 1px;
}
QScrollBar::handle:vertical {
    background: @SCROLL;
    border-radius: 4px;
    min-height: 28px;
}
QScrollBar::handle:vertical:hover { background: @SCROLL_H; }
QScrollBar::handle:vertical:pressed { background: @ACCENT; }
QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0px; width: 0px; background: transparent; }
QScrollBar:horizontal {
    background: transparent;
    height: 9px;
    margin: 1px 2px;
}
QScrollBar::handle:horizontal {
    background: @SCROLL;
    border-radius: 4px;
    min-width: 28px;
}
QScrollBar::handle:horizontal:hover { background: @SCROLL_H; }
QScrollBar::handle:horizontal:pressed { background: @ACCENT; }
QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal { width: 0px; height: 0px; background: transparent; }
QScrollBar::add-page, QScrollBar::sub-page { background: transparent; }

QSplitter::handle { background: @BORDER_SUB; }
QSplitter::handle:hover { background: @ACCENT; }

/* ===== StatusBar ===== */
QStatusBar, QStatusBar#WorkbenchStatusBar {
    background: @SHELL_BG;
    color: @TEXT_SEC;
    border-top: 1px solid @BORDER_DEF;
    font-size: @PT_SMALLpt;
}
QStatusBar::item { border: none; }
QStatusBar QLabel#WorkbenchStatus_active {
    color: @TEXT_PRI;
    font-weight: 500;
    padding: 0 8px;
}
QStatusBar QLabel#WorkbenchStatus_count {
    color: @TEXT_PRI;
    padding: 0 8px;
    border-left: 1px solid @BORDER_DEF;
}
QStatusBar QLabel#WorkbenchStatus_message {
    color: @TEXT_SEC;
    padding: 0 8px;
    border-left: 1px solid @BORDER_DEF;
}
QStatusBar QLabel#WorkbenchStatus_product {
    color: @TEXT_SEC;
    padding: 0 10px;
}

/* ===== Menus & ToolTips ===== */
QMenu {
    background: @PANEL_BG;
    color: @TEXT_PRI;
    border: 1px solid @BORDER_STRONG;
    border-radius: 6px;
    padding: 4px;
}
QMenu::item {
    padding: 5px 22px 5px 10px;
    border-radius: 4px;
}
QMenu::item:selected {
    background: @CTRL_HOVER;
    color: @TEXT_PRI;
}
QMenu::item:disabled {
    color: @TEXT_DIS;
}
QMenu::separator {
    height: 1px;
    background: @BORDER_DEF;
    margin: 4px 6px;
}
QToolTip {
    background: @PANEL_BG;
    color: @TEXT_PRI;
    border: 1px solid @BORDER_STRONG;
    border-radius: 4px;
    padding: 4px 8px;
    font-size: @PT_SMALLpt;
}

/* ===== Settings Dialog (VS 2026 Options Style) ===== */
QWidget#SettingsSidebar {
    background: @SHELL_BG;
    border-right: 1px solid @BORDER_DEF;
}
QLabel#SettingsBrandTitle {
    color: @TEXT_PRI;
    font-size: @PT_TITLEpt;
    font-weight: 600;
}
QLabel#SettingsBrandSubtitle {
    color: @TEXT_SEC;
    font-size: @PT_SMALLpt;
}
QListWidget#SettingsNav {
    background: transparent;
    border: none;
    outline: 0;
    padding: 4px 6px;
}
QListWidget#SettingsNav::item {
    color: @TEXT_SEC;
    padding: 7px 10px;
    margin: 1px 0px;
    border-radius: 4px;
    border-left: 3px solid transparent;
}
QListWidget#SettingsNav::item:hover {
    background: @CTRL_HOVER;
    color: @TEXT_PRI;
}
QListWidget#SettingsNav::item:selected {
    background: @SEL_BG;
    color: @TEXT_PRI;
    border-left: 3px solid @ACCENT;
    font-weight: 600;
}
QLabel#SettingsPageTitle {
    color: @TEXT_PRI;
    font-size: @PT_PAGEpt;
    font-weight: 600;
}
QLabel#SettingsPageSubtitle {
    color: @TEXT_SEC;
    font-size: @PT_SMALLpt;
}
QFrame#SettingsCard {
    background: @PANEL_BG;
    border: 1px solid @BORDER_DEF;
    border-radius: 4px;
}
QLabel#SettingsCardTitle {
    color: @TEXT_PRI;
    font-size: @PT_TITLEpt;
    font-weight: 600;
}
QLabel#SettingsRowTitle {
    color: @TEXT_PRI;
    font-size: @PT_BODYpt;
    font-weight: 500;
}
QLabel#SettingsRowDesc {
    color: @TEXT_SEC;
    font-size: @PT_SMALLpt;
}
QWidget#SettingsFooter {
    background: @SHELL_BG;
    border-top: 1px solid @BORDER_DEF;
}

/* ===== Tabs & GroupBoxes ===== */
QTabWidget::pane {
    background: @PANEL_BG;
    border: 1px solid @BORDER_DEF;
    border-radius: 0px;
}
QGroupBox {
    background: @PANEL_BG;
    border: 1px solid @BORDER_DEF;
    border-radius: 4px;
    margin-top: 8px;
    padding-top: 6px;
    font-size: @PT_TITLEpt;
    font-weight: 600;
}
QGroupBox::title {
    subcontrol-origin: margin;
    subcontrol-position: top left;
    left: 10px;
    padding: 0 4px;
    color: @TEXT_PRI;
}
QTabBar::tab {
    background: @SHELL_BG;
    color: @TEXT_SEC;
    padding: @TAB_PVpx @TAB_PHpx;
    border: 1px solid transparent;
    border-bottom: 2px solid transparent;
    border-top-left-radius: 4px;
    border-top-right-radius: 4px;
    margin-right: 1px;
}
QTabBar::tab:hover:!selected {
    background: @CTRL_HOVER;
    color: @TEXT_PRI;
}
QTabBar::tab:selected {
    background: @PANEL_BG;
    color: @TEXT_PRI;
    border-bottom: 2px solid @ACCENT;
}
#imageTabPinButton, #workbenchPinButton {
    background: transparent;
    border: none;
    padding: 0;
}
#imageTabPinButton:hover, #workbenchPinButton:hover {
    background: @CTRL_HOVER;
    border-radius: 3px;
}
)QSS";

const char *kVs2026DockTemplate = R"QSS(
ads--CDockContainerWidget, ads--CDockAreaWidget {
    background: @SHELL_BG;
    border-radius: 0px;
}
ads--CDockContainerWidget#ImageDockManager {
    background: @CANVAS_BG;
}
ads--CDockContainerWidget ads--CDockSplitter::handle,
ads--CDockSplitter::handle {
    background: @BORDER_SUB;
}
ads--CDockSplitter::handle:hover {
    background: @ACCENT;
}
ads--CDockAreaTitleBar {
    background: @SHELL_BG;
    border-bottom: 1px solid @BORDER_DEF;
    padding-bottom: 0px;
    border-radius: 0px;
}
ads--CTitleBarButton {
    min-width: 22px;
    max-width: 22px;
    min-height: 22px;
    max-height: 22px;
    padding: 0px;
    border-radius: 4px;
    background: transparent;
}
ads--CTitleBarButton:hover {
    background: @CTRL_HOVER;
}
ads--CTitleBarButton:pressed {
    background: @CTRL_PRESS;
}
ads--CDockWidgetTab {
    background: @SHELL_BG;
    border: none;
    border-right: 1px solid @BORDER_SUB;
    border-top: 2px solid transparent;
    padding: 2px 8px;
    min-height: 24px;
    border-radius: 0px;
}
ads--CDockWidgetTab:hover {
    background: @CTRL_HOVER;
}
ads--CDockWidgetTab[activeTab="true"] {
    background: @PANEL_BG;
    border-top: 2px solid @BORDER_STRONG;
}
ads--CDockWidgetTab[focused="true"] {
    background: @PANEL_BG;
    border-top: 2px solid @ACCENT;
}
ads--CDockWidgetTab QLabel {
    color: @TEXT_SEC;
    font-size: @PT_SMALLpt;
}
ads--CDockWidgetTab[activeTab="true"] QLabel,
ads--CDockWidgetTab[focused="true"] QLabel {
    color: @TEXT_PRI;
    font-weight: 500;
}
ads--CDockWidgetTab[pinned="true"] {
    background: @SEL_BG;
}
ads--CDockWidgetTab[pinned="true"] QLabel {
    color: @TEXT_PRI;
}
#tabCloseButton {
    min-width: 16px;
    max-width: 16px;
    min-height: 16px;
    max-height: 16px;
    margin-top: 0px;
    padding: 0px;
    border-radius: 3px;
}
#tabCloseButton:hover {
    background: @CTRL_HOVER;
}
ads--CDockWidget {
    background: @PANEL_BG;
    border: 1px solid @BORDER_DEF;
    border-top: none;
    border-radius: 0px;
}

/* ===== Auto-Hide SideBar, Tabs & Flyout Container (VS 2026 Style) ===== */
ads--CAutoHideSideBar {
    background: @SHELL_BG;
    border: none;
    qproperty-spacing: 6;
}
ads--CAutoHideSideBar[sideBarLocation="1"] {
    border-right: 1px solid @BORDER_DEF;
}
ads--CAutoHideSideBar[sideBarLocation="2"] {
    border-left: 1px solid @BORDER_DEF;
}
ads--CAutoHideSideBar[sideBarLocation="0"] {
    border-bottom: 1px solid @BORDER_DEF;
}
ads--CAutoHideSideBar[sideBarLocation="3"] {
    border-top: 1px solid @BORDER_DEF;
}
ads--CAutoHideTab {
    background: transparent;
    color: @TEXT_SEC;
    border: 1px solid transparent;
    border-radius: 3px;
    padding: 4px 6px;
    font-size: @PT_SMALLpt;
}
ads--CAutoHideTab:hover {
    background: @CTRL_HOVER;
    color: @TEXT_PRI;
}
ads--CAutoHideTab[activeTab="true"] {
    background: @SEL_BG;
    color: @TEXT_PRI;
    border-color: @ACCENT;
}
ads--CAutoHideDockContainer {
    background: @PANEL_BG;
    border: 1px solid @BORDER_STRONG;
}
ads--CAutoHideDockContainer ads--CDockAreaTitleBar {
    background: @SUBTLE_BG;
    border-bottom: 1px solid @BORDER_DEF;
}
ads--CDockOverlayCross {
    qproperty-iconColors: "Frame=@ACCENT Background=@PANEL_BG Overlay=#559184EE Arrow=#FFFFFFFF Shadow=#60000000";
}
QScrollArea#dockWidgetScrollArea {
    padding: 0px;
    border: none;
}
)QSS";

const char *kVs2026RibbonTemplate = R"QSS(
SARibbonBar, SARibbonTabBar {
    background: @SHELL_BG;
    color: @TEXT_PRI;
    border: none;
    font-family: "Segoe UI", "Microsoft YaHei UI";
    font-size: @PT_BODYpt;
}
SARibbonStackedWidget, SARibbonCategory {
    background: @PANEL_BG;
    color: @TEXT_PRI;
    border: none;
    border-bottom: 1px solid @BORDER_DEF;
}
SARibbonPanel {
    background: @PANEL_BG;
    color: @TEXT_PRI;
    border: none;
    border-right: 1px solid @BORDER_SUB;
    margin: 2px 0px;
}
SARibbonPanelLabel {
    color: @TEXT_SEC;
    background: transparent;
    border: none;
    font-size: @PT_SMALLpt;
    padding-top: 1px;
}
SARibbonSeparatorWidget {
    background: @BORDER_DEF;
}
SARibbonTabBar::tab {
    color: @TEXT_SEC;
    background: transparent;
    padding: 3px 13px;
    min-width: 56px;
    margin: 0px 1px 0px 0px;
    border-top-left-radius: 4px;
    border-top-right-radius: 4px;
    border-bottom: 2px solid transparent;
}
SARibbonTabBar::tab:hover {
    background: @CTRL_HOVER;
    color: @TEXT_PRI;
}
SARibbonTabBar::tab:selected {
    background: @PANEL_BG;
    color: @TEXT_PRI;
    font-weight: 600;
    border-bottom: 2px solid @ACCENT;
}
SARibbonToolButton {
    color: @TEXT_PRI;
    background: transparent;
    border: 1px solid transparent;
    border-radius: 4px;
    padding: 3px 6px;
    font-size: @PT_BODYpt;
}
SARibbonToolButton:hover {
    background: @CTRL_HOVER;
    border-color: @BORDER_DEF;
}
SARibbonToolButton:pressed {
    background: @CTRL_PRESS;
    border-color: @BORDER_STRONG;
}
SARibbonToolButton:checked {
    background: @SEL_BG;
    border-color: @ACCENT;
    color: @TEXT_PRI;
}
SARibbonToolButton:disabled {
    color: @TEXT_DIS;
}
QLineEdit#CommandSearch {
    color: @TEXT_PRI;
    background: @CTRL_BG;
    border: 1px solid @BORDER_DEF;
    border-radius: 4px;
    padding: 0px 10px;
    font-size: @PT_BODYpt;
}
QLineEdit#CommandSearch:hover {
    background: @CTRL_HOVER;
    border-color: @BORDER_STRONG;
}
QLineEdit#CommandSearch:focus {
    background: @PANEL_BG;
    border: 1px solid @BORDER_STRONG;
    border-bottom: 2px solid @ACCENT;
}
QToolBar#TitleQuickBar {
    background: transparent;
    border: none;
    spacing: 2px;
}
QToolBar#TitleQuickBar QToolButton, QToolButton#TitleSearchButton {
    background: transparent;
    color: @TEXT_PRI;
    border: 1px solid transparent;
    border-radius: 4px;
    padding: 2px;
}
QToolBar#TitleQuickBar QToolButton:hover, QToolButton#TitleSearchButton:hover {
    background: @CTRL_HOVER;
    border-color: @BORDER_DEF;
}
QToolBar#TitleQuickBar QToolButton:pressed, QToolButton#TitleSearchButton:pressed {
    background: @CTRL_PRESS;
}
SARibbonSystemToolButton {
    color: @TEXT_PRI;
    qproperty-glyphColor: @TEXT_PRI;
    background: transparent;
    border: none;
    border-radius: 4px;
}
SARibbonSystemToolButton:hover {
    background: @CTRL_HOVER;
}
SARibbonSystemToolButton#SACloseWindowButton:hover {
    background: #C42B1C;
    color: #FFFFFF;
    qproperty-glyphColor: #FFFFFF;
}
)QSS";

struct AppliedAppearance {
    bool initialized = false;
    int mode = 0;
    bool dark = true;
    bool contrast = false;
    int fontScale = 100;
    int density = 1;
    QString sheet;
};
AppliedAppearance g_applied;

struct StyleCacheKey {
    int mode = 0;
    bool dark = false;
    bool contrast = false;
    int fontScale = 100;
    int density = 1;
    bool embedDock = false;
    bool operator==(const StyleCacheKey &other) const = default;
};

StyleCacheKey currentStyleCacheKey() {
    const auto &settings = AppSettings::instance();
    return {g_mode, effectiveDark(), effectiveContrast(), settings.fontScale(),
            settings.interfaceDensity(),
            ads::CDockManager::testConfigFlag(ads::CDockManager::DisableStylesheet)};
}

} // namespace

class NativeFrameFilter final : public QObject {
public:
    explicit NativeFrameFilter(QObject *parent) : QObject(parent) {}

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (event->type() != QEvent::Show) {
            return QObject::eventFilter(watched, event);
        }
        auto *widget = qobject_cast<QWidget *>(watched);
        if (!widget || !widget->isWindow()) {
            return QObject::eventFilter(watched, event);
        }
        const QString className =
            QString::fromLatin1(widget->metaObject()->className());
        const bool isDialog = qobject_cast<QDialog *>(widget) != nullptr;
        const bool isDockFloating =
            className.contains(QStringLiteral("CFloatingDockContainer"));
        if (!isDialog && !isDockFloating) {
            return QObject::eventFilter(watched, event);
        }
        QPointer<QWidget> guard(widget);
        QTimer::singleShot(0, widget, [guard]() {
            if (guard) applyNativeDarkFrame(guard);
        });
        return QObject::eventFilter(watched, event);
    }
};

Events &Events::instance() {
    static Events events;
    return events;
}

const Tokens &tokens(bool dark) {
    static const Tokens darkTok = makeTokens(kVs26Dark);
    static const Tokens lightTok = makeTokens(kVs26Light);
    static const Tokens coolTok = makeTokens(kVs26CoolBreeze);
    static const Tokens contrastTok = makeTokens(kHighContrast);
    if (effectiveContrast()) return contrastTok;
    if (g_mode == 3 && dark) return coolTok;
    return dark ? darkTok : lightTok;
}

const Tokens &tokens() { return tokens(effectiveDark()); }

const VisualPalette &visualPalette() {
    static const VisualPalette darkV = makeVisual(kVs26Dark);
    static const VisualPalette lightV = makeVisual(kVs26Light);
    static const VisualPalette coolV = makeVisual(kVs26CoolBreeze);
    static const VisualPalette contrastV = makeVisual(kHighContrast);
    if (effectiveContrast()) return contrastV;
    if (g_mode == 3) return coolV;
    return effectiveDark() ? darkV : lightV;
}

Metrics metrics() {
    const auto &settings = AppSettings::instance();
    const double scale = settings.fontScale() / 100.0;
    const int density = settings.interfaceDensity();
    Metrics result;
    result.titleBarHeight = qRound(34 * scale);
    result.ribbonTabHeight = qRound(26 * scale);
    result.titleButtonWidth = qRound(36 * scale);
    result.titleControlHeight = qRound(26 * scale);
    result.imageButtonSize = qRound((density == 0 ? 24 : density == 2 ? 30 : 26) * scale);
    result.imageToolbarHeight = result.imageButtonSize + 2 * qRound(3 * scale) + 1;
    result.imageStatusHeight = qRound((density == 0 ? 22 : density == 2 ? 28 : 24) * scale);
    return result;
}

bool isDark() { return effectiveDark(); }
int mode() { return g_mode; }

void applyAppearance(int mode) {
    g_mode = std::clamp(mode, 0, 3);
    const bool dark =
        g_mode == 2 || g_mode == 3 ||
        (g_mode == 0 && QGuiApplication::styleHints()->colorScheme() != Qt::ColorScheme::Light);
    g_dark = dark;
    const bool effDark = effectiveDark();
    const bool effContrast = effectiveContrast();
    const auto &settings = AppSettings::instance();
    const int scale = settings.fontScale();
    const int density = settings.interfaceDensity();

    const bool darkChanged = !g_applied.initialized || g_applied.dark != effDark;
    const bool modeChanged = !g_applied.initialized || g_applied.mode != g_mode;
    const bool paletteChanged = darkChanged || modeChanged || g_applied.contrast != effContrast;
    const bool scaleChanged = !g_applied.initialized || g_applied.fontScale != scale;
    const bool densityChanged = !g_applied.initialized || g_applied.density != density;

    if (!paletteChanged && !scaleChanged && !densityChanged) {
        return;
    }

    auto *application = qobject_cast<QApplication *>(QCoreApplication::instance());
    QList<QPointer<QWidget>> pausedWindows;
    if (application) {
        for (auto *widget : application->topLevelWidgets()) {
            if (widget && widget->isVisible() && widget->updatesEnabled() &&
                !(widget->windowFlags() & Qt::Popup)) {
                widget->setUpdatesEnabled(false);
                pausedWindows.append(widget);
            }
        }
    }
    auto resumeUpdates = qScopeGuard([&pausedWindows]() {
        for (const auto &widget : pausedWindows) {
            if (widget) widget->setUpdatesEnabled(true);
        }
    });

    IconManager::instance().setDark(effDark);
    if (application) {
        const qreal targetPt = tokens().bodyPoint * scale / 100.0;
        if (scaleChanged || qAbs(application->font().pointSizeF() - targetPt) > 0.01) {
            QFont font = application->font();
            font.setPointSizeF(targetPt);
            application->setFont(font);
        }
        if (paletteChanged) {
            applyPalette(*application);
        }
        const QString nextSheet = styleSheet();
        if (!g_applied.initialized || nextSheet != g_applied.sheet) {
            application->setStyleSheet(nextSheet);
            g_applied.sheet = nextSheet;
        }
        if (paletteChanged) {
            for (auto *widget : application->topLevelWidgets())
                applyNativeDarkFrame(widget);
        }
    }
    g_applied.initialized = true;
    g_applied.mode = g_mode;
    g_applied.dark = effDark;
    g_applied.contrast = effContrast;
    g_applied.fontScale = scale;
    g_applied.density = density;
    emit Events::instance().changed(effDark);
}

void setMode(int mode) { applyAppearance(mode); }

void reapplyPalette() {
    if (auto *application = qobject_cast<QApplication *>(QCoreApplication::instance())) {
        applyPalette(*application);
        for (auto *widget : application->topLevelWidgets())
            applyNativeDarkFrame(widget);
    }
}

void refreshAppearance() { applyAppearance(g_mode); }

QString styleSheet() {
    static StyleCacheKey cachedKey{};
    static QString cachedSheet;
    const StyleCacheKey key = currentStyleCacheKey();
    if (!cachedSheet.isEmpty() && cachedKey == key) return cachedSheet;

    const auto &p = activePalette();
    const double scale = key.fontScale / 100.0;
    QString sheet = substituteTokens(QString::fromLatin1(kVs2026MainTemplate),
                                     p, scale, key.density);
    if (key.embedDock) {
        const QString base = adsBaseStyleSheet(key.dark);
        if (!base.isEmpty()) {
            sheet.append(QLatin1Char('\n'));
            sheet.append(base);
        }
        sheet.append(QLatin1Char('\n'));
        sheet.append(dockStyleSheet());
    }
    cachedKey = key;
    cachedSheet = sheet;
    return cachedSheet;
}

QString dockStyleSheet() {
    static StyleCacheKey cachedKey{};
    static QString cachedDockSheet;
    const StyleCacheKey key = currentStyleCacheKey();
    if (!cachedDockSheet.isEmpty() && cachedKey == key) return cachedDockSheet;

    const auto &p = activePalette();
    const double scale = key.fontScale / 100.0;
    QString sheet = substituteTokens(QString::fromLatin1(kVs2026DockTemplate),
                                     p, scale, key.density);
    const int tabH = qRound((key.density == 0 ? 22 : key.density == 2 ? 28 : 24) * scale);
    sheet += QStringLiteral("\nads--CDockWidgetTab { min-height: %1px; }\n").arg(tabH);
    cachedKey = key;
    cachedDockSheet = sheet;
    return cachedDockSheet;
}

QString ribbonStyleSheet() {
    const auto &p = activePalette();
    const auto &s = AppSettings::instance();
    const double scale = s.fontScale() / 100.0;
    QString sheet = substituteTokens(QString::fromLatin1(kVs2026RibbonTemplate),
                                     p, scale, s.interfaceDensity());
    sheet += QStringLiteral("\nSARibbonTabBar::tab { height: %1px; }\n")
                 .arg(metrics().ribbonTabHeight);
    return sheet;
}

QByteArray ribbonPaletteJson() {
    const auto &p = activePalette();
    const QString json = QStringLiteral(R"JSON(
{
  "name": "CTStudio VS2026",
  "isDark": %1,
  "keyColors": {
    "accent": "%2",
    "content-bg": "%3",
    "text-color": "%4",
    "border-color": "%5"
  }
}
)JSON")
        .arg(p.dark ? QStringLiteral("true") : QStringLiteral("false"),
             p.accent, p.panelBg, p.textPrimary, p.borderDefault);
    return json.toUtf8();
}

void apply(QApplication &application) {
    application.setStyle(QStyleFactory::create(QStringLiteral("Fusion")));
    QFont font;
    font.setFamilies({QStringLiteral("Segoe UI"),
                      QStringLiteral("Microsoft YaHei UI")});
    font.setPointSize(tokens().bodyPoint);
    font.setStyleStrategy(QFont::PreferAntialias);
    application.setFont(font);
    application.installEventFilter(new NativeFrameFilter(&application));
    QObject::connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged,
                     &application, [](Qt::ColorScheme) { if (g_mode == 0) setMode(0); });
    applyAppearance(static_cast<int>(AppSettings::instance().themeMode()));
}

void applyNativeDarkFrame(QWidget *window) {
#ifdef _WIN32
    if (!window || window->objectName() == QStringLiteral("CTStudioSplashScreen") ||
        (window->windowFlags() & Qt::FramelessWindowHint)) {
        return;
    }
    HWND hwnd = reinterpret_cast<HWND>(window->winId());
    if (!hwnd) return;
    const auto &p = activePalette();
    const BOOL dark = p.dark ? TRUE : FALSE;
    if (FAILED(::DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark)))) {
        ::DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
    }
    const QColor capC(p.shellBg);
    const QColor txtC(p.textPrimary);
    const QColor brdC(p.borderDefault);
    const COLORREF caption = RGB(capC.red(), capC.green(), capC.blue());
    const COLORREF text = RGB(txtC.red(), txtC.green(), txtC.blue());
    const COLORREF border = RGB(brdC.red(), brdC.green(), brdC.blue());
    ::DwmSetWindowAttribute(hwnd, 35, &caption, sizeof(caption));
    ::DwmSetWindowAttribute(hwnd, 36, &text, sizeof(text));
    ::DwmSetWindowAttribute(hwnd, 34, &border, sizeof(border));
    const DWORD corner = 2; // DWMWCP_ROUND
    ::DwmSetWindowAttribute(hwnd, 33, &corner, sizeof(corner));
#else
    Q_UNUSED(window);
#endif
}

} // namespace ct::theme
