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
#include <QHash>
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

bool g_dark = true;
int g_mode = 0;
bool g_initialized = false;
bool effectiveContrast() {
#ifdef _WIN32
    HIGHCONTRASTW contrast{sizeof(HIGHCONTRASTW)};
    if (::SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
        (contrast.dwFlags & HCF_HIGHCONTRASTON)) return true;
#endif
    return AppSettings::instance().highContrast();
}
bool effectiveDark() { return g_dark || effectiveContrast(); }

const Tokens kDarkTokens{QColor("#12161E"), QColor("#1D2330"),
                         QColor("#2A3242"), QColor("#F1F5F9"),
                         QColor("#94A3B8"), QColor("#4F94FF"),
                         QColor("#526077")};
const Tokens kLightTokens{QColor("#ECEFF4"), QColor("#FFFFFF"),
                          QColor("#D0D8E4"), QColor("#0F172A"),
                          QColor("#475569"), QColor("#2563EB"),
                          QColor("#94A3B8")};
const VisualPalette kDarkVisual{QColor("#12161E"), QColor("#1B212D"),
                                QColor("#0B0E14"), QColor("#171C26"),
                                QColor("#11151C"), QColor("#262E3E"),
                                QColor("#252E3F"), QColor("#2F3A50")};
const VisualPalette kLightVisual{QColor("#E9EDF4"), QColor("#F7F9FC"),
                                 QColor("#1B202A"), QColor("#F8FAFC"),
                                 QColor("#F1F5F9"), QColor("#D2DAE6"),
                                 QColor("#E2E8F0"), QColor("#CBD5E1")};
const VisualPalette kContrastVisual{QColor("#000000"), QColor("#11141B"),
                                    QColor("#000000"), QColor("#161B24"),
                                    QColor("#0A0D12"), QColor("#80B5FF"),
                                    QColor("#252E3F"), QColor("#2F3A50")};

bool isHexDigit(QChar ch) {
    const ushort u = ch.unicode();
    return (u >= '0' && u <= '9') || (u >= 'A' && u <= 'F') || (u >= 'a' && u <= 'f');
}

QString themed(const QString &base) {
    if (effectiveDark()) return base;
    static const QHash<QString, QString> kLightColorMap = {
        {QStringLiteral("#0B0E14"), QStringLiteral("#1B202A")},
        {QStringLiteral("#11151C"), QStringLiteral("#F1F5F9")},
        {QStringLiteral("#12161E"), QStringLiteral("#E9EDF4")},
        {QStringLiteral("#141923"), QStringLiteral("#EEF2F7")},
        {QStringLiteral("#151B26"), QStringLiteral("#FFFFFF")},
        {QStringLiteral("#171C26"), QStringLiteral("#F8FAFC")},
        {QStringLiteral("#181E2B"), QStringLiteral("#F4F7FB")},
        {QStringLiteral("#191F2B"), QStringLiteral("#F3F6FA")},
        {QStringLiteral("#1B212D"), QStringLiteral("#F1F5F9")},
        {QStringLiteral("#1C222E"), QStringLiteral("#FFFFFF")},
        {QStringLiteral("#1D2330"), QStringLiteral("#FFFFFF")},
        {QStringLiteral("#1F2736"), QStringLiteral("#E5EBF4")},
        {QStringLiteral("#222938"), QStringLiteral("#E8EEF6")},
        {QStringLiteral("#252E3F"), QStringLiteral("#E2E8F0")},
        {QStringLiteral("#262E3E"), QStringLiteral("#D2DAE6")},
        {QStringLiteral("#273041"), QStringLiteral("#D8E0EB")},
        {QStringLiteral("#2A3242"), QStringLiteral("#CBD5E1")},
        {QStringLiteral("#2B3548"), QStringLiteral("#E2E8F0")},
        {QStringLiteral("#2F3A50"), QStringLiteral("#CBD5E1")},
        {QStringLiteral("#323C4F"), QStringLiteral("#C5D0DF")},
        {QStringLiteral("#333E52"), QStringLiteral("#C5D0DF")},
        {QStringLiteral("#47556F"), QStringLiteral("#94A3B8")},
        {QStringLiteral("#F1F5F9"), QStringLiteral("#0F172A")},
        {QStringLiteral("#FFFFFF"), QStringLiteral("#0F172A")},
        {QStringLiteral("#E2E8F0"), QStringLiteral("#1E293B")},
        {QStringLiteral("#CBD5E1"), QStringLiteral("#334155")},
        {QStringLiteral("#94A3B8"), QStringLiteral("#475569")},
        {QStringLiteral("#64748B"), QStringLiteral("#64748B")},
        {QStringLiteral("#4F94FF"), QStringLiteral("#2563EB")},
        {QStringLiteral("#6BA6FF"), QStringLiteral("#3B82F6")},
        {QStringLiteral("#3B82F6"), QStringLiteral("#1D4ED8")},
        {QStringLiteral("#1B2A44"), QStringLiteral("#E8F0FE")},
        {QStringLiteral("#93C5FD"), QStringLiteral("#1D4ED8")},
        {QStringLiteral("#38BDF8"), QStringLiteral("#0284C7")},
        {QStringLiteral("#FBBF24"), QStringLiteral("#B45309")},
        {QStringLiteral("#FF99A4"), QStringLiteral("#DC2626")}};
    QString result;
    result.reserve(base.size());
    const qsizetype len = base.size();
    for (qsizetype i = 0; i < len;) {
        if (base[i] == QLatin1Char('#') && i + 7 <= len &&
            (i + 7 == len || !isHexDigit(base[i + 7]))) {
            bool hex6 = true;
            for (qsizetype k = 1; k <= 6; ++k) {
                if (!isHexDigit(base[i + k])) {
                    hex6 = false;
                    break;
                }
            }
            if (hex6) {
                const QString token = base.mid(i, 7).toUpper();
                const auto it = kLightColorMap.constFind(token);
                if (it != kLightColorMap.cend()) {
                    result.append(it.value());
                    i += 7;
                    continue;
                }
            }
        }
        result.append(base[i++]);
    }
    result.replace(QStringLiteral("rgba(255, 255, 255,"), QStringLiteral("rgba(15, 23, 42,"));
    result.replace(QStringLiteral("rgba(255,255,255,"), QStringLiteral("rgba(15, 23, 42,"));
    result.replace(QStringLiteral("rgba(241, 245, 249,"), QStringLiteral("rgba(15, 23, 42,"));
    result.replace(QStringLiteral("rgba(241,245,249,"), QStringLiteral("rgba(15, 23, 42,"));
    return result;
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

QString withRadii(QString sheet) {
    const auto sizes = metrics();
    for (const QString &property : {QStringLiteral("border-radius"),
                                    QStringLiteral("border-top-left-radius"),
                                    QStringLiteral("border-top-right-radius"),
                                    QStringLiteral("border-bottom-left-radius"),
                                    QStringLiteral("border-bottom-right-radius")}) {
        sheet.replace(property + QStringLiteral(": 6px"),
                      property + QStringLiteral(": %1px").arg(sizes.controlRadius));
        sheet.replace(property + QStringLiteral(": 8px"),
                      property + QStringLiteral(": %1px").arg(sizes.panelRadius));
    }
    return sheet;
}

void applyPalette(QApplication &application) {
    const auto color = [](const char *dark, const char *light) {
        return QColor(effectiveDark() ? dark : light);
    };
    QPalette palette;
    const auto &t = tokens();
    palette.setColor(QPalette::Window, t.background);
    palette.setColor(QPalette::WindowText, t.text);
    palette.setColor(QPalette::Base, color("#171C26", "#FFFFFF"));
    palette.setColor(QPalette::AlternateBase, color("#1D2330", "#F1F5F9"));
    palette.setColor(QPalette::ToolTipBase, color("#1D2330", "#FFFFFF"));
    palette.setColor(QPalette::ToolTipText, color("#F1F5F9", "#0F172A"));
    palette.setColor(QPalette::Text, t.text);
    palette.setColor(QPalette::Button, color("#222938", "#FFFFFF"));
    palette.setColor(QPalette::ButtonText, t.text);
    palette.setColor(QPalette::Dark, color("#0B0E14", "#D0D8E4"));
    palette.setColor(QPalette::Light, color("#323C4F", "#FFFFFF"));
    palette.setColor(QPalette::Mid, color("#262E3E", "#C5D0DF"));
    palette.setColor(QPalette::Shadow, color("#000000", "#94A3B8"));
    palette.setColor(QPalette::BrightText, color("#FF99A4", "#DC2626"));
    palette.setColor(QPalette::PlaceholderText, color("#64748B", "#64748B"));
    palette.setColor(QPalette::Highlight, t.accent);
    palette.setColor(QPalette::HighlightedText, QColor("#FFFFFF"));
    palette.setColor(QPalette::Link, color("#38BDF8", "#0284C7"));
    const QColor disabled = t.disabledText;
    for (auto role : {QPalette::Text, QPalette::ButtonText, QPalette::WindowText})
        palette.setColor(QPalette::Disabled, role, disabled);
    if (effectiveContrast()) {
        palette.setColor(QPalette::Window, QColor("#000000"));
        palette.setColor(QPalette::Base, QColor("#000000"));
        palette.setColor(QPalette::AlternateBase, QColor("#11141B"));
        palette.setColor(QPalette::Text, Qt::white);
        palette.setColor(QPalette::WindowText, Qt::white);
        palette.setColor(QPalette::ButtonText, Qt::white);
    }
    application.setPalette(palette);
}

// Precision industrial dark base; light colors are derived from the same tokens.
const char *kVs2026StyleSheet = R"QSS(
QWidget {
    color: #F1F5F9;
    font-family: "Segoe UI Variable Text", "Microsoft YaHei UI", "Segoe UI";
    font-size: 11pt;
}
QMainWindow, QDialog {
    background: #12161E;
}
QLabel#Secondary {
    color: #94A3B8;
    font-size: 10pt;
}
QLabel#PanelTitle {
    color: #F1F5F9;
    font-size: 11pt;
    font-weight: 600;
}
QLabel#PanelSubtitle, QLabel#PanelField {
    color: #94A3B8;
    font-size: 10pt;
}
QLabel#PanelValue {
    color: #E2E8F0;
    font-family: "Cascadia Mono", "Consolas";
    font-size: 10pt;
}
QLabel#PanelNote {
    color: #64748B;
    font-size: 10pt;
}
QLabel#PanelBadge {
    background: rgba(245, 158, 11, 0.12);
    color: #FBBF24;
    border: 1px solid rgba(245, 158, 11, 0.30);
    border-radius: 10px;
    padding: 1px 8px;
    font-size: 9pt;
    font-weight: 500;
}
QWidget#StatusPanel {
    background: #171C26;
}
QFrame#PanelCard {
    background: #1C222E;
    border: 1px solid #273041;
    border-radius: 8px;
}
QFrame#PanelRowDivider {
    background: #222938;
    min-height: 1px;
    max-height: 1px;
    border: none;
}
QLabel#StatusLed {
    min-width: 8px;
    max-width: 8px;
    min-height: 8px;
    max-height: 8px;
    border-radius: 4px;
    background: #64748B;
}
QLabel#StatusLed[status="ready"] {
    background: #22C55E;
}
QLabel#StatusLed[status="demo"] {
    background: #F59E0B;
}
QLabel#StatusLed[status="fault"] {
    background: #EF4444;
}
QWidget#PanelSection {
    background: transparent;
}
QToolButton#PanelSectionHeader {
    background: transparent;
    color: #CBD5E1;
    border: none;
    border-bottom: 1px solid #262E3E;
    border-radius: 0px;
    min-height: 28px;
    padding: 2px 4px;
    text-align: left;
    font-size: 10pt;
    font-weight: 600;
}
QToolButton#PanelSectionHeader:hover {
    background: #252E3F;
    color: #F1F5F9;
    border-radius: 4px;
}
QToolButton#PanelSectionHeader:pressed {
    background: #2F3A50;
}
QWidget#ImageDocumentHost, QWidget#ImageCanvasHost {
    background: #0B0E14;
}
QToolButton#EmptyWorkspaceAddButton {
    background: #1D2330;
    border: 1px solid #2A3242;
    border-radius: 6px;
    color: #94A3B8;
    padding: 0;
}
QToolButton#EmptyWorkspaceAddButton:hover {
    background: #252E3F;
    color: #F1F5F9;
    border-color: #4F94FF;
}
QWidget#LogToolbar {
    background: #191F2B;
    border-bottom: 1px solid #262E3E;
}
QPlainTextEdit#LogView {
    background: #11151C;
    color: #CBD5E1;
    border: none;
    padding: 6px 10px;
    selection-background-color: #1B2A44;
    selection-color: #F1F5F9;
    font-family: "Cascadia Mono", "Consolas";
    font-size: 10pt;
}
QToolBar#ImageToolbar {
    background: #191F2B;
    border: none;
    border-bottom: 1px solid #262E3E;
    spacing: 2px;
    padding: 0px 6px;
}
QToolBar#ImageToolbar::separator {
    background: #2A3242;
    width: 1px;
    margin: 6px 5px;
}
QToolBar#ImageToolbar QToolButton {
    background: transparent;
    color: #94A3B8;
    border: 1px solid transparent;
    border-radius: 5px;
    min-width: 28px;
    min-height: 28px;
    padding: 0px;
}
QToolBar#ImageToolbar QToolButton:hover {
    background: #252E3F;
    border-color: #323C4F;
    color: #F1F5F9;
}
QToolBar#ImageToolbar QToolButton:pressed {
    background: #2F3A50;
}
QToolBar#ImageToolbar QToolButton:checked {
    background: #1B2A44;
    border-color: #4F94FF;
    color: #93C5FD;
}
QToolBar#ImageToolbar QToolButton:focus {
    border-color: #4F94FF;
}
QToolBar#ImageToolbar QToolButton:disabled {
    color: rgba(241, 245, 249, 0.30);
}
QLabel#ToolbarCaption {
    color: #94A3B8;
    font-size: 10pt;
    padding: 0 2px;
}
QWidget#ImageStatusBar {
    background: #12161E;
    border-top: 1px solid #262E3E;
}
QLabel#ImageInfo {
    color: #94A3B8;
    font-size: 10pt;
}
QLabel#ImageWL {
    color: #CBD5E1;
    font-family: "Cascadia Mono", "Consolas";
    font-size: 10pt;
}
QLabel#ImageZoom {
    background: #1B2A44;
    color: #93C5FD;
    border-radius: 4px;
    padding: 1px 6px;
    font-family: "Cascadia Mono", "Consolas";
    font-size: 10pt;
    font-weight: 600;
}
QLabel#ImageInfo[imageState="error"] {
    color: #FF99A4;
}
QLabel#ImageProbe {
    color: #38BDF8;
    font-family: "Cascadia Mono", "Consolas";
    font-size: 10pt;
}
QWidget#ImageScrollCorner {
    background: #0B0E14;
}
QPushButton {
    background: #222938;
    color: #F1F5F9;
    border: 1px solid #333E52;
    border-radius: 6px;
    min-height: 30px;
    padding: 4px 14px;
}
QPushButton:hover {
    background: #2B3548;
    border-color: #47556F;
}
QPushButton:pressed {
    background: #1D2330;
}
QPushButton:default, QPushButton[variant="primary"] {
    background: #4F94FF;
    color: white;
    border: 1px solid #4F94FF;
    font-weight: 600;
}
QPushButton:default:hover, QPushButton[variant="primary"]:hover {
    background: #6BA6FF;
    border-color: #6BA6FF;
}
QPushButton:default:pressed, QPushButton[variant="primary"]:pressed {
    background: #3B82F6;
    border-color: #3B82F6;
}
QPushButton:focus, QToolButton#PanelSectionHeader:focus,
QCheckBox:focus, QTableView:focus, QTreeView:focus, QListView:focus {
    border-color: #4F94FF;
}
QPushButton:disabled {
    color: rgba(241, 245, 249, 0.35);
    background: #171C26;
    border-color: #262E3E;
}
QPushButton[variant="secondary"] {
    background: transparent;
    border: 1px solid #323C4F;
    color: #CBD5E1;
}
QPushButton[variant="secondary"]:hover {
    background: #252E3F;
    border-color: #47556F;
    color: #F1F5F9;
}
QLineEdit, QComboBox, QSpinBox, QDoubleSpinBox {
    background: #141923;
    color: #F1F5F9;
    border: 1px solid #323C4F;
    border-radius: 6px;
    min-height: 30px;
    padding: 2px 10px;
    selection-background-color: #4F94FF;
    selection-color: white;
}
QLineEdit:hover, QComboBox:hover, QSpinBox:hover, QDoubleSpinBox:hover {
    border-color: #47556F;
    background: #191F2B;
}
QLineEdit:focus, QComboBox:focus, QSpinBox:focus, QDoubleSpinBox:focus {
    border-color: #4F94FF;
    background: #141923;
}
QLineEdit:disabled, QComboBox:disabled, QSpinBox:disabled,
QDoubleSpinBox:disabled {
    color: rgba(241, 245, 249, 0.35);
    background: #171C26;
    border-color: #262E3E;
}
QComboBox::drop-down {
    border: none;
    width: 22px;
}
QComboBox::down-arrow {
    image: url(:/ct/icons/chevron-down.svg);
    width: 10px;
    height: 10px;
}
QComboBox QAbstractItemView {
    background: #1D2330;
    color: #F1F5F9;
    border: 1px solid #323C4F;
    border-radius: 6px;
    padding: 4px;
    selection-background-color: #1B2A44;
    selection-color: #F1F5F9;
    outline: 0;
}
QCheckBox {
    color: #E2E8F0;
    spacing: 8px;
}
QCheckBox::indicator {
    width: 16px;
    height: 16px;
    background: #141923;
    border: 1px solid #47556F;
    border-radius: 4px;
}
QCheckBox::indicator:hover {
    border-color: #4F94FF;
}
QCheckBox::indicator:checked {
    background: #4F94FF;
    border-color: #4F94FF;
    image: url(:/ct/icons/check.svg);
}
QTableWidget, QTableView, QTreeView, QListView {
    background: #151B26;
    alternate-background-color: #181E2B;
    color: #E2E8F0;
    border: 1px solid #262E3E;
    border-radius: 6px;
    gridline-color: #222938;
    selection-background-color: #1B2A44;
    selection-color: #F1F5F9;
    outline: 0;
}
QTableWidget::item, QTableView::item {
    padding: 3px 10px;
    border: none;
    border-bottom: 1px solid #1F2736;
}
QHeaderView {
    background: transparent;
}
QHeaderView::section {
    background: #1B212D;
    color: #94A3B8;
    border: none;
    border-bottom: 1px solid #262E3E;
    border-right: 1px solid #222938;
    padding: 5px 10px;
    font-size: 10pt;
    font-weight: 600;
}
QTableCornerButton::section {
    background: #1B212D;
    border: none;
}
QScrollBar:vertical {
    background: transparent;
    width: 8px;
    margin: 2px 1px;
}
QScrollBar::handle:vertical {
    background: rgba(148, 163, 184, 0.28);
    border-radius: 4px;
    min-height: 28px;
}
QScrollBar::handle:vertical:hover {
    background: rgba(148, 163, 184, 0.55);
}
QScrollBar::handle:vertical:pressed {
    background: #4F94FF;
}
QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical {
    height: 0px;
    width: 0px;
    background: transparent;
}
QScrollBar:horizontal {
    background: transparent;
    height: 8px;
    margin: 1px 2px;
}
QScrollBar::handle:horizontal {
    background: rgba(148, 163, 184, 0.28);
    border-radius: 4px;
    min-width: 28px;
}
QScrollBar::handle:horizontal:hover {
    background: rgba(148, 163, 184, 0.55);
}
QScrollBar::handle:horizontal:pressed {
    background: #4F94FF;
}
QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal {
    width: 0px;
    height: 0px;
    background: transparent;
}
QScrollBar::add-page, QScrollBar::sub-page {
    background: transparent;
}
QSplitter::handle {
    background: #12161E;
}
QSplitter::handle:hover {
    background: #4F94FF;
}
QStatusBar, QStatusBar#WorkbenchStatusBar {
    background: #12161E;
    color: #94A3B8;
    border-top: 1px solid #262E3E;
    font-size: 10pt;
}
QStatusBar::item {
    border: none;
}
QStatusBar QLabel#WorkbenchStatus_active {
    color: #F1F5F9;
    font-weight: 500;
    padding: 0 8px;
}
QStatusBar QLabel#WorkbenchStatus_count {
    color: #93C5FD;
    padding: 0 8px;
    border-left: 1px solid #262E3E;
}
QStatusBar QLabel#WorkbenchStatus_message {
    color: #94A3B8;
    padding: 0 8px;
    border-left: 1px solid #262E3E;
}
QStatusBar QLabel#WorkbenchStatus_product {
    color: #64748B;
    padding: 0 10px;
}
QMenu {
    background: #1D2330;
    color: #F1F5F9;
    border: 1px solid #323C4F;
    border-radius: 8px;
    padding: 5px;
}
QMenu::item {
    padding: 6px 26px 6px 12px;
    border-radius: 5px;
    border-left: 2px solid transparent;
}
QMenu::item:selected {
    background: #252E3F;
    border-left-color: #4F94FF;
    color: #F1F5F9;
}
QMenu::item:disabled {
    color: rgba(241, 245, 249, 0.35);
}
QMenu::separator {
    height: 1px;
    background: #262E3E;
    margin: 4px 8px;
}
QToolTip {
    background: #1D2330;
    color: #F1F5F9;
    border: 1px solid #323C4F;
    border-radius: 6px;
    padding: 5px 9px;
}
QWidget#SettingsSidebar {
    background: #141923;
    border-right: 1px solid #262E3E;
}
QLabel#SettingsBrandTitle {
    color: #F1F5F9;
    font-size: 12pt;
    font-weight: 600;
}
QLabel#SettingsBrandSubtitle {
    color: #64748B;
    font-size: 9pt;
}
QListWidget#SettingsNav {
    background: transparent;
    border: none;
    outline: 0;
    padding: 4px 8px;
}
QListWidget#SettingsNav::item {
    color: #94A3B8;
    padding: 8px 12px;
    margin: 2px 0px;
    border-radius: 6px;
    border-left: 3px solid transparent;
}
QListWidget#SettingsNav::item:hover {
    background: #1F2736;
    color: #F1F5F9;
}
QListWidget#SettingsNav::item:selected {
    background: #1B2A44;
    color: #F1F5F9;
    border-left: 3px solid #4F94FF;
    font-weight: 600;
}
QLabel#SettingsPageTitle {
    color: #F1F5F9;
    font-size: 14pt;
    font-weight: 600;
}
QLabel#SettingsPageSubtitle {
    color: #94A3B8;
    font-size: 10pt;
}
QFrame#SettingsCard {
    background: #1C222E;
    border: 1px solid #273041;
    border-radius: 8px;
}
QLabel#SettingsCardTitle {
    color: #93C5FD;
    font-size: 10pt;
    font-weight: 600;
}
QLabel#SettingsRowTitle {
    color: #F1F5F9;
    font-size: 10pt;
    font-weight: 500;
}
QLabel#SettingsRowDesc {
    color: #64748B;
    font-size: 9pt;
}
QWidget#SettingsFooter {
    background: #141923;
    border-top: 1px solid #262E3E;
}
QTabWidget::pane {
    background: #171C26;
    border: 1px solid #262E3E;
    border-radius: 8px;
}
QGroupBox {
    background: #1C222E;
    border: 1px solid #273041;
    border-radius: 8px;
    margin-top: 10px;
    padding-top: 8px;
    font-size: 11pt;
    font-weight: 600;
}
QGroupBox::title {
    subcontrol-origin: margin;
    subcontrol-position: top left;
    left: 14px;
    padding: 0 5px;
    color: #CBD5E1;
}
QTabBar::tab {
    background: #171C26;
    color: #94A3B8;
    padding: 8px 14px;
    border: 1px solid transparent;
    border-bottom: 2px solid transparent;
    border-top-left-radius: 6px;
    border-top-right-radius: 6px;
    margin-right: 1px;
}
QTabBar::tab:hover:!selected {
    background: #252E3F;
    color: #F1F5F9;
}
QTabBar::tab:selected {
    background: #1D2330;
    color: #F1F5F9;
    border-bottom: 2px solid #4F94FF;
}
#imageTabPinButton, #workbenchPinButton {
    background: transparent;
    border: none;
    padding: 0;
}
#imageTabPinButton:hover, #workbenchPinButton:hover {
    background: rgba(241, 245, 249, 0.10);
    border-radius: 4px;
}
)QSS";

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
            if (guard) {
                applyNativeDarkFrame(guard);
            }
        });
        return QObject::eventFilter(watched, event);
    }
};

Events &Events::instance() {
    static Events events;
    return events;
}

const Tokens &tokens(bool dark) { return dark ? kDarkTokens : kLightTokens; }
const Tokens &tokens() { return tokens(effectiveDark()); }
const VisualPalette &visualPalette() {
    return effectiveContrast() ? kContrastVisual
                               : effectiveDark() ? kDarkVisual : kLightVisual;
}

Metrics metrics() {
    const auto &settings = AppSettings::instance();
    const double scale = settings.fontScale() / 100.0;
    const int density = settings.interfaceDensity();
    Metrics result;
    result.titleBarHeight = qRound(36 * scale);
    result.ribbonTabHeight = qRound(27 * scale);
    result.titleButtonWidth = qRound(35 * scale);
    result.titleControlHeight = qRound(28 * scale);
    result.imageButtonSize = qRound((density == 0 ? 26 : density == 2 ? 34 : 28) * scale);
    result.imageToolbarHeight = result.imageButtonSize +
                                2 * qRound(3 * scale) + 1;
    result.imageStatusHeight = qRound((density == 0 ? 24 : density == 2 ? 30 : 26) * scale);
    return result;
}

namespace {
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
} // namespace

bool isDark() { return effectiveDark(); }
int mode() { return g_mode; }

void applyAppearance(int mode) {
    g_mode = std::clamp(mode, 0, 2);
    const bool dark = g_mode == 2 ||
        (g_mode == 0 && QGuiApplication::styleHints()->colorScheme() != Qt::ColorScheme::Light);
    g_dark = dark;
    const bool effDark = effectiveDark();
    const bool effContrast = effectiveContrast();
    const auto &settings = AppSettings::instance();
    const int scale = settings.fontScale();
    const int density = settings.interfaceDensity();

    const bool darkChanged = !g_applied.initialized || g_applied.dark != effDark;
    const bool paletteChanged = darkChanged || g_applied.contrast != effContrast;
    const bool modeChanged = !g_applied.initialized || g_applied.mode != g_mode;
    const bool scaleChanged = !g_applied.initialized || g_applied.fontScale != scale;
    const bool densityChanged = !g_applied.initialized || g_applied.density != density;

    if (!paletteChanged && !modeChanged && !scaleChanged && !densityChanged) {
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
        if (darkChanged) {
            for (auto *widget : application->topLevelWidgets())
                applyNativeDarkFrame(widget);
        }
    }
    g_initialized = true;
    g_applied.initialized = true;
    g_applied.mode = g_mode;
    g_applied.dark = effDark;
    g_applied.contrast = effContrast;
    g_applied.fontScale = scale;
    g_applied.density = density;
    emit Events::instance().changed(effDark);
}

void setMode(int mode) {
    applyAppearance(mode);
}

void reapplyPalette() {
    if (auto *application = qobject_cast<QApplication *>(QCoreApplication::instance())) {
        applyPalette(*application);
        for (auto *widget : application->topLevelWidgets())
            applyNativeDarkFrame(widget);
    }
}

void refreshAppearance() {
    applyAppearance(g_mode);
}

namespace {
struct StyleCacheKey {
    bool dark = false;
    bool contrast = false;
    int fontScale = 100;
    int density = 1;
    bool embedDock = false;
    bool operator==(const StyleCacheKey &other) const = default;
};

StyleCacheKey currentStyleCacheKey() {
    const auto &settings = AppSettings::instance();
    return {effectiveDark(), effectiveContrast(), settings.fontScale(),
            settings.interfaceDensity(),
            ads::CDockManager::testConfigFlag(ads::CDockManager::DisableStylesheet)};
}
} // namespace

QString styleSheet() {
    static StyleCacheKey cachedKey{};
    static QString cachedSheet;
    const StyleCacheKey key = currentStyleCacheKey();
    if (!cachedSheet.isEmpty() && cachedKey == key) return cachedSheet;

    QString sheet = withRadii(themed(QString::fromLatin1(kVs2026StyleSheet)));
    const double scale = key.fontScale / 100.0;
    for (int pt : {10, 11, 12}) {
        sheet.replace(QStringLiteral("font-size: %1pt").arg(pt),
                      QStringLiteral("font-size: %1pt").arg(pt * scale, 0, 'f', 1));
    }
    const int density = key.density;
    const int height = qRound((density == 0 ? 30 : density == 2 ? 40 : 34) * scale);
    const int imageButton = metrics().imageButtonSize;
    const int horizontal = density == 0 ? 10 : density == 2 ? 18 : 14;
    sheet += QStringLiteral("\nQPushButton, QComboBox, QLineEdit, QSpinBox, "
                            "QToolButton#PanelSectionHeader { min-height: %1px; } "
                            "QTabBar::tab { padding: %2px %3px; }\n")
                 .arg(height).arg(density == 0 ? 6 : density == 2 ? 11 : 9).arg(horizontal);
    sheet += QStringLiteral("QToolBar#ImageToolbar QToolButton { min-width: %1px; max-width: %1px; "
                            "min-height: %1px; max-height: %1px; } "
                            "QWidget#ImageStatusBar { min-height: %2px; max-height: %2px; }\n")
                 .arg(imageButton).arg(metrics().imageStatusHeight);
    if (key.embedDock) {
        const QString base = adsBaseStyleSheet(key.dark);
        if (!base.isEmpty()) {
            sheet.append(QLatin1Char('\n'));
            sheet.append(base);
        }
        sheet.append(QLatin1Char('\n'));
        sheet.append(dockStyleSheet());
    }
    if (key.contrast) {
        sheet += QStringLiteral("\nQWidget { color: #FFFFFF; } QMainWindow, QDialog, QMenu { background: #000000; } "
                                "QPushButton, QComboBox, QLineEdit, QTabWidget::pane, QFrame#SettingsCard, QFrame#PanelCard { border: 1px solid #80B5FF; } "
                                "QPushButton:focus, QToolButton:focus, QLineEdit:focus { border-color: #FFFFFF; }\n");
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

    QString sheet = withRadii(themed(QStringLiteral(R"QSS(
ads--CDockContainerWidget, ads--CDockAreaWidget {
    background: #12161E;
}
ads--CDockAreaWidget {
    border-radius: 8px;
}
ads--CDockContainerWidget#ImageDockManager {
    background: #0B0E14;
}
ads--CDockContainerWidget ads--CDockSplitter::handle,
ads--CDockSplitter::handle {
    background: #12161E;
}
ads--CDockSplitter::handle:hover {
    background: #4F94FF;
}
ads--CDockAreaTitleBar {
    background: #171C26;
    border-bottom: 1px solid #262E3E;
    padding-bottom: 0px;
    border-top-left-radius: 8px;
    border-top-right-radius: 8px;
}
ads--CTitleBarButton {
    min-width: 24px;
    max-width: 24px;
    min-height: 24px;
    max-height: 24px;
    padding: 0px;
    border-radius: 5px;
}
ads--CTitleBarButton:hover {
    background: #252E3F;
}
ads--CTitleBarButton:pressed {
    background: #2F3A50;
}
ads--CDockWidgetTab {
    background: #171C26;
    border-color: #262E3E;
    border-style: solid;
    border-width: 0 1px 0 0;
    padding: 2px 6px;
    min-height: 26px;
    border-top-left-radius: 6px;
    border-top-right-radius: 6px;
}
ads--CDockWidgetTab:hover {
    background: #252E3F;
}
ads--CDockWidgetTab[activeTab="true"] {
    background: #1D2330;
    border-bottom: 0px;
}
ads--CDockWidgetTab[focused="true"] {
    background: #1D2330;
}
ads--CDockWidgetTab QLabel {
    color: #94A3B8;
    font-size: 10pt;
}
#tabCloseButton {
    min-width: 18px;
    max-width: 18px;
    min-height: 18px;
    max-height: 18px;
    margin-top: 0px;
    padding: 0px;
    border-radius: 4px;
}
#tabCloseButton:hover {
    background: #2F3A50;
}
ads--CDockWidgetTab[activeTab="true"] QLabel,
ads--CDockWidgetTab[focused="true"] QLabel {
    color: #F1F5F9;
    font-weight: 500;
}
ads--CDockWidgetTab[pinned="true"] {
    background: #1B2A44;
}
ads--CDockWidgetTab[pinned="true"] QLabel {
    color: #93C5FD;
}
ads--CDockWidget {
    background: #171C26;
    border-color: #262E3E;
    border-style: solid;
    border-width: 0;
    border-bottom-left-radius: 8px;
    border-bottom-right-radius: 8px;
}
ads--CAutoHideTab {
    background: #12161E;
    color: #94A3B8;
    border-radius: 5px;
}
ads--CAutoHideTab:hover {
    color: #F1F5F9;
    background: #252E3F;
}
ads--CDockOverlayCross {
    qproperty-iconColors: "Frame=#FF4F94FF Background=#FF1D2330 Overlay=#664F94FF Arrow=#FFFFFFFF Shadow=#60000000";
}
QScrollArea#dockWidgetScrollArea {
    padding: 0px;
    border: none;
}
)QSS")));
    const int density = AppSettings::instance().interfaceDensity();
    const double scale = AppSettings::instance().fontScale() / 100.0;
    const int tab = qRound((density == 0 ? 20 : density == 2 ? 26 : 22) * scale);
    sheet += QStringLiteral("\nads--CDockWidgetTab { min-height: %1px; }\n").arg(tab);
    cachedKey = key;
    cachedDockSheet = sheet;
    return cachedDockSheet;
}

QString ribbonStyleSheet() {
    QString sheet = withRadii(themed(QStringLiteral(R"QSS(
SARibbonBar, SARibbonCategory, SARibbonTabBar, SARibbonToolButton {
    font-size: 11pt;
}
SARibbonBar, SARibbonTabBar { background: #19191F; }
SARibbonCategory { background: #24242B; border-radius: 8px; }
SARibbonTabBar::tab {
    min-width: 62px;
    padding: 0px 12px;
    margin: 0px 2px 0px 0px;
    border-bottom: 2px solid transparent;
    border-top-left-radius: 6px;
    border-top-right-radius: 6px;
    color: #D0D0D0;
}
SARibbonTabBar::tab:hover {
    background: #34343D;
    color: #FFFFFF;
}
SARibbonTabBar::tab:selected {
    background: #24242B;
    border-bottom: 2px solid #9184EE;
    color: #FFFFFF;
}
SARibbonPanelLabel {
    background: #24242B;
    color: #D0D0D0;
    font-size: 10pt;
}
SARibbonToolButton {
    border-radius: 6px;
    padding: 4px;
}
SARibbonToolButton:hover, QToolBar#TitleQuickBar QToolButton:hover,
QToolButton#TitleSearchButton:hover {
    background: #333333;
}
SARibbonToolButton:pressed, QToolBar#TitleQuickBar QToolButton:pressed,
QToolButton#TitleSearchButton:pressed {
    background: #454545;
}
QToolBar#TitleQuickBar {
    background: transparent;
    border: none;
    spacing: 4px;
}
QToolBar#TitleQuickBar QToolButton, QToolButton#TitleSearchButton {
    border: none;
    border-radius: 6px;
    min-width: 26px;
    min-height: 26px;
    max-height: 28px;
}
QLabel#TitleContext {
    color: #D0D0D0;
    font-size: 10pt;
}
QLineEdit#CommandSearch {
    background: #333333;
    color: #FFFFFF;
    border: 1px solid #454545;
    border-radius: 8px;
    padding: 0px 10px;
    min-height: 26px;
    max-height: 26px;
    font-size: 10pt;
}
QLineEdit#CommandSearch:focus {
    border-color: #9184EE;
}
SARibbonSystemButtonBar QToolButton:hover,
#SASystemButtonGroup QToolButton:hover {
    background: #333333;
    border-radius: 6px;
}
#SACloseWindowButton:hover {
    background: #C42B1C;
    border-radius: 6px;
}
SARibbonSystemToolButton#SAMinimizeWindowButton,
SARibbonSystemToolButton#SAMaximizeWindowButton,
SARibbonSystemToolButton#SACloseWindowButton {
    border: none;
    border-radius: 6px;
    padding: 0px;
}
)QSS")));
    if (effectiveContrast()) {
        sheet += QStringLiteral(R"QSS(
SARibbonTabBar::tab, QLabel#TitleContext { color: #FFFFFF; }
QLineEdit#CommandSearch { border: 1px solid #FFFFFF; }
SARibbonPanelLabel { color: #FFFFFF; }
)QSS");
    }
    const double scale = AppSettings::instance().fontScale() / 100.0;
    for (int pt : {10, 11, 12})
        sheet.replace(QStringLiteral("font-size: %1pt").arg(pt),
                      QStringLiteral("font-size: %1pt").arg(pt * scale, 0, 'f', 1));
    sheet += QStringLiteral("\nSARibbonTabBar::tab { height: %1px; }\n")
                 .arg(metrics().ribbonTabHeight);
    return sheet;
}

QByteArray ribbonPaletteJson() {
    QString json = QStringLiteral(R"JSON(
{
  "name": "CTStudio VS2026 Dark",
  "isDark": true,
  "keyColors": {
    "accent": "#1C1C1C",
    "accent-hover": "#333333",
    "accent-pressed": "#2C2C2C",
    "accent-text": "#8B8B8B",
    "content-bg": "#282828",
    "content-hover-bg": "#333333",
    "content-pressed-bg": "#2C2C2C",
    "text-color": "#FFFFFF",
    "text-disabled": "#5D5D5D",
    "bar-border": "#333333",
    "ribbon-text": "#FFFFFF",
    "separator": "#454545",
    "subtitle": "#8B8B8B",
    "panel-border": "#333333",
    "border-color": "#454545",
    "input-border": "#454545",
    "input-focus": "#9184EE",
    "selection-bg": "#333333",
    "menu-border": "#454545",
    "close-bg": "#C42B1C",
    "close-bg-pressed": "#E81123",
    "sys-button-hover": "#333333",
    "sys-button-pressed": "#454545",
    "titlebar-icon": "#FFFFFF",
    "white": "#FFFFFF",
    "black": "#000000"
  }
}
)JSON");
    json = themed(json);
    if (!effectiveDark()) {
        json.replace(QStringLiteral("\"isDark\": true"), QStringLiteral("\"isDark\": false"));
        json.replace(QStringLiteral("CTStudio VS2026 Dark"), QStringLiteral("CTStudio Light"));
    }
    return json.toUtf8();
}

void apply(QApplication &application) {
    application.setStyle(QStyleFactory::create(QStringLiteral("Fusion")));

    QFont font;
    font.setFamilies({QStringLiteral("Segoe UI Variable Text"),
                      QStringLiteral("Segoe UI"),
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
    if (!window) {
        return;
    }
    HWND hwnd = reinterpret_cast<HWND>(window->winId());
    if (!hwnd) {
        return;
    }
    BOOL dark = effectiveDark() ? TRUE : FALSE;
    if (FAILED(::DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark)))) {
        ::DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
    }
    const COLORREF caption = effectiveDark() ? RGB(0x12, 0x16, 0x1E) : RGB(0xE9, 0xED, 0xF4);
    const COLORREF text = effectiveDark() ? RGB(0xF1, 0xF5, 0xF9) : RGB(0x0F, 0x17, 0x2A);
    const COLORREF border = effectiveDark() ? RGB(0x2A, 0x32, 0x42) : RGB(0xD0, 0xD8, 0xE4);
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


