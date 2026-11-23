#include "Theme.h"
#include "AppSettings.h"
#include "IconManager.h"

#include <QApplication>
#include <QColor>
#include <QDialog>
#include <QGuiApplication>
#include <QStyleHints>
#include <QEvent>
#include <QFont>
#include <QFontDatabase>
#include <QObject>
#include <QPalette>
#include <QPointer>
#include <QStyleFactory>
#include <QTimer>
#include <QRegularExpression>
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

const Tokens kDarkTokens{QColor("#1C1C1C"), QColor("#282828"),
                         QColor("#333333"), QColor("#FFFFFF"),
                         QColor("#B8B8C0"), QColor("#9184EE"),
                         QColor("#777780")};
const Tokens kLightTokens{QColor("#F6F6FA"), QColor("#FFFFFF"),
                          QColor("#DADAE5"), QColor("#20202A"),
                          QColor("#686875"), QColor("#6757CE"),
                          QColor("#9B9BA4")};
const VisualPalette kDarkVisual{QColor("#19191F"), QColor("#24242B"),
                                QColor("#111116"), QColor("#292932"),
                                QColor("#1D1D24"), QColor("#393943"),
                                QColor("#34343D"), QColor("#393943")};
const VisualPalette kLightVisual{QColor("#F2F2F7"), QColor("#E9E9F0"),
                                 QColor("#FFFFFF"), QColor("#F7F7FB"),
                                 QColor("#F0F0F6"), QColor("#C8C8D4"),
                                 QColor("#E0E0EA"), QColor("#C8C8D4")};
const VisualPalette kContrastVisual{QColor("#000000"), QColor("#15151B"),
                                    QColor("#000000"), QColor("#24242B"),
                                    QColor("#101014"), QColor("#C0B8FF"),
                                    QColor("#34343D"), QColor("#393943")};

QString themed(const QString &base) {
    if (effectiveDark()) return base;
    QString result = base;
    const QList<QPair<QString, QString>> colors = {
        {"#1C1C1C", "#F6F6FA"}, {"#1E1E1E", "#FFFFFF"},
        {"#141414", "#ECECF3"}, {"#202020", "#F0F0F5"},
        {"#282828", "#EAEAF1"}, {"#2C2C2C", "#FFFFFF"},
        {"#333333", "#DADAE5"}, {"#454545", "#C4C4D0"},
        {"#5A5A5A", "#AAAABA"}, {"#FFFFFF", "#20202A"},
        {"#E8E8E8", "#33333C"}, {"#D0D0D0", "#42424B"},
        {"#9184EE", "#6757CE"}, {"#A79CF5", "#7E70DC"},
        {"#2C2A37", "#EBE7FA"},
        {"#D2CCF8", "#6254C8"}, {"#FF99A4", "#B72F42"},
        {"#99EBFF", "#006B8A"}, {"#FCE100", "#745D00"}};
    // Distinct but adjacent surface tones for the editor, tools and log well.
    const QList<QPair<QString, QString>> surfaces = {
        {kDarkVisual.chrome.name(), kLightVisual.chrome.name()},
        {kDarkVisual.command.name(), kLightVisual.command.name()},
        {kDarkVisual.panel.name(), kLightVisual.panel.name()},
        {kDarkVisual.canvas.name(), kLightVisual.canvas.name()},
        {kDarkVisual.log.name(), kLightVisual.log.name()},
        {kDarkVisual.divider.name(), kLightVisual.divider.name()},
        {kDarkVisual.hover.name(), kLightVisual.hover.name()}};
    for (int i = 0; i < surfaces.size(); ++i) {
        result.replace(surfaces[i].first, QStringLiteral("@CTS%1@").arg(i),
                       Qt::CaseInsensitive);
    }
    for (int i = 0; i < colors.size(); ++i) {
        result.replace(colors[i].first, QStringLiteral("@CT%1@").arg(i),
                       Qt::CaseInsensitive);
    }
    for (int i = 0; i < colors.size(); ++i) {
        result.replace(QStringLiteral("@CT%1@").arg(i), colors[i].second);
    }
    for (int i = 0; i < surfaces.size(); ++i)
        result.replace(QStringLiteral("@CTS%1@").arg(i), surfaces[i].second);
    result.replace(QRegularExpression(QStringLiteral("rgba\\(255,\\s*255,\\s*255,")),
                   QStringLiteral("rgba(32, 32, 42,"));
    return result;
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
    palette.setColor(QPalette::Base, color("#1C1C1C", "#FFFFFF"));
    palette.setColor(QPalette::AlternateBase, color("#282828", "#F0F0F5"));
    palette.setColor(QPalette::ToolTipBase, color("#2C2C2C", "#FFFFFF"));
    palette.setColor(QPalette::ToolTipText, color("#FFFFFF", "#20202A"));
    palette.setColor(QPalette::Text, t.text);
    palette.setColor(QPalette::Button, color("#2C2C2C", "#FFFFFF"));
    palette.setColor(QPalette::ButtonText, t.text);
    palette.setColor(QPalette::Dark, color("#141414", "#DADAE5"));
    palette.setColor(QPalette::Light, color("#454545", "#FFFFFF"));
    palette.setColor(QPalette::Mid, color("#333333", "#C4C4D0"));
    palette.setColor(QPalette::Shadow, color("#000000", "#8B8B9B"));
    palette.setColor(QPalette::BrightText, color("#FF99A4", "#B72F42"));
    palette.setColor(QPalette::PlaceholderText, color("#8B8B8B", "#777783"));
    palette.setColor(QPalette::Highlight, t.accent);
    palette.setColor(QPalette::HighlightedText, QColor("#FFFFFF"));
    palette.setColor(QPalette::Link, color("#99EBFF", "#006B8A"));
    const QColor disabled = t.disabledText;
    for (auto role : {QPalette::Text, QPalette::ButtonText, QPalette::WindowText})
        palette.setColor(QPalette::Disabled, role, disabled);
    if (effectiveContrast()) {
        palette.setColor(QPalette::Window, QColor("#000000"));
        palette.setColor(QPalette::Base, QColor("#000000"));
        palette.setColor(QPalette::AlternateBase, QColor("#151515"));
        palette.setColor(QPalette::Text, Qt::white);
        palette.setColor(QPalette::WindowText, Qt::white);
        palette.setColor(QPalette::ButtonText, Qt::white);
    }
    application.setPalette(palette);
}

// Shared dark base; light colors are derived from the same selectors.
const char *kVs2026StyleSheet = R"QSS(
QWidget {
    color: #FFFFFF;
    font-family: "Microsoft YaHei UI", "Segoe UI Variable Text", "Segoe UI";
    font-size: 11pt;
}
QMainWindow, QDialog {
    background: #19191F;
    border-radius: 8px;
}
QLabel#Secondary {
    color: rgba(255, 255, 255, 0.72);
    font-size: 10pt;
}
QLabel#PanelTitle {
    color: #FFFFFF;
    font-size: 12pt;
    font-weight: 600;
}
QLabel#PanelSubtitle, QLabel#PanelField {
    color: rgba(255, 255, 255, 0.72);
    font-size: 10pt;
}
QLabel#PanelValue {
    color: #E8E8E8;
    font-family: "Cascadia Mono", "Consolas";
    font-size: 10pt;
}
QLabel#PanelNote {
    color: rgba(255, 255, 255, 0.62);
    font-size: 10pt;
}
QLabel#PanelBadge {
    background: rgba(252, 225, 0, 0.10);
    color: #FCE100;
    border: 1px solid rgba(252, 225, 0, 0.35);
    border-radius: 6px;
    padding: 1px 6px;
    font-size: 10pt;
}
QWidget#StatusPanel {
    background: #292932;
    border-radius: 8px;
}
QWidget#PanelSection {
    background: transparent;
}
QToolButton#PanelSectionHeader {
    background: #282828;
    color: #E8E8E8;
    border: 1px solid #333333;
    border-radius: 6px;
    min-height: 32px;
    padding: 2px 8px;
    text-align: left;
}
QToolButton#PanelSectionHeader:hover {
    background: #333333;
    border-color: #5A5A5A;
}
QToolButton#PanelSectionHeader:pressed {
    background: #2C2C2C;
}
QWidget#ImageDocumentHost, QWidget#ImageCanvasHost {
    background: #111116;
}
QToolButton#EmptyWorkspaceAddButton {
    background: transparent;
    border: 1px solid transparent;
    border-radius: 6px;
    color: rgba(255, 255, 255, 0.72);
    padding: 0;
}
QToolButton#EmptyWorkspaceAddButton:hover {
    background: #333333;
    color: #FFFFFF;
    border-color: #454545;
}
QWidget#LogToolbar {
    background: #24242B;
    border-bottom: 1px solid #393943;
    border-top-left-radius: 8px;
    border-top-right-radius: 8px;
}
QPlainTextEdit#LogView {
    background: #1D1D24;
    color: #D0D0D0;
    border: none;
    border-bottom-left-radius: 8px;
    border-bottom-right-radius: 8px;
    padding: 5px 7px;
    selection-background-color: #005FB7;
    selection-color: #FFFFFF;
    font-family: "Cascadia Mono", "Consolas";
    font-size: 10pt;
}
QToolBar#ImageToolbar {
    background: #24242B;
    border: none;
    border-bottom: 1px solid #393943;
    spacing: 3px;
    padding: 0px 6px;
}
QToolBar#ImageToolbar QToolButton {
    background: transparent;
    color: rgba(255, 255, 255, 0.78);
    border: 1px solid transparent;
    border-radius: 6px;
    min-width: 28px;
    min-height: 28px;
    padding: 0px;
}
QToolBar#ImageToolbar QToolButton:hover {
    background: #34343D;
    border-color: #393943;
    color: #FFFFFF;
}
QToolBar#ImageToolbar QToolButton:pressed {
    background: #393943;
}
QToolBar#ImageToolbar QToolButton:checked {
    background: #34343D;
    border-color: #9184EE;
}
QToolBar#ImageToolbar QToolButton:focus {
    border-color: #9184EE;
}
QToolBar#ImageToolbar QToolButton:disabled {
    color: rgba(255, 255, 255, 0.36);
}
QLabel#ToolbarCaption {
    color: rgba(255, 255, 255, 0.62);
    font-size: 10pt;
    padding: 0 2px;
}
QWidget#ImageStatusBar {
    background: #19191F;
    border-top: 1px solid #393943;
    border-bottom-left-radius: 8px;
    border-bottom-right-radius: 8px;
}
QLabel#ImageInfo {
    color: rgba(255, 255, 255, 0.72);
    font-size: 10pt;
}
QLabel#ImageZoom {
    color: #D2CCF8;
    font-size: 10pt;
}
QLabel#ImageInfo[imageState="error"] {
    color: #FF99A4;
}
QLabel#ImageProbe {
    color: #99EBFF;
    font-family: "Cascadia Mono", "Consolas";
    font-size: 10pt;
}
QWidget#ImageScrollCorner {
    background: #1C1C1C;
}
QPushButton {
    background: #2C2C2C;
    color: #FFFFFF;
    border: 1px solid #454545;
    border-radius: 6px;
    min-height: 32px;
    padding: 3px 12px;
}
QPushButton:hover {
    background: #333333;
    border-color: #5A5A5A;
}
QPushButton:pressed {
    background: #282828;
}
QPushButton:default {
    border-color: #9184EE;
}
QPushButton:focus, QToolButton#PanelSectionHeader:focus,
QCheckBox:focus, QTableView:focus, QTreeView:focus, QListView:focus {
    border-color: #9184EE;
}
QPushButton:disabled {
    color: rgba(255, 255, 255, 0.36);
    background: #202020;
    border-color: #333333;
}
QPushButton[variant="secondary"] {
    background: transparent;
}
QPushButton[variant="primary"] {
    background: #9184EE;
    color: #FFFFFF;
    border-color: #9184EE;
    font-weight: 600;
}
QPushButton[variant="primary"]:hover {
    background: #A79CF5;
    border-color: #A79CF5;
}
QLineEdit, QComboBox, QSpinBox, QDoubleSpinBox {
    background: #1C1C1C;
    color: #FFFFFF;
    border: 1px solid #454545;
    border-radius: 6px;
    min-height: 32px;
    padding: 1px 6px;
    selection-background-color: #005FB7;
    selection-color: #FFFFFF;
}
QLineEdit:hover, QComboBox:hover, QSpinBox:hover, QDoubleSpinBox:hover {
    border-color: #5A5A5A;
}
QLineEdit:focus, QComboBox:focus, QSpinBox:focus, QDoubleSpinBox:focus {
    border-color: #9184EE;
}
QLineEdit:disabled, QComboBox:disabled, QSpinBox:disabled,
QDoubleSpinBox:disabled {
    color: rgba(255, 255, 255, 0.36);
    background: #202020;
    border-color: #333333;
}
QComboBox::drop-down {
    border: none;
    width: 18px;
}
QComboBox::down-arrow {
    image: url(:/ct/icons/chevron-down.svg);
    width: 10px;
    height: 10px;
}
QComboBox QAbstractItemView {
    background: #2C2C2C;
    color: #FFFFFF;
    border: 1px solid #454545;
    selection-background-color: #333333;
    selection-color: #FFFFFF;
    outline: 0;
}
QCheckBox {
    color: rgba(255, 255, 255, 0.78);
    spacing: 6px;
}
QCheckBox::indicator {
    width: 14px;
    height: 14px;
    background: #1C1C1C;
    border: 1px solid #454545;
    border-radius: 4px;
}
QCheckBox::indicator:hover {
    border-color: #9184EE;
}
QCheckBox::indicator:checked {
    background: #9184EE;
    border-color: #9184EE;
    image: url(:/ct/icons/check.svg);
}
QTableWidget, QTableView, QTreeView, QListView {
    background: #1C1C1C;
    alternate-background-color: #202020;
    color: rgba(255, 255, 255, 0.85);
    border: 1px solid #333333;
    border-radius: 8px;
    gridline-color: #2A2A2A;
    selection-background-color: #333333;
    selection-color: #FFFFFF;
    outline: 0;
}
QTableWidget::item, QTableView::item {
    padding: 2px 7px;
    border: none;
}
QHeaderView {
    background: transparent;
}
QHeaderView::section {
    background: #282828;
    color: rgba(255, 255, 255, 0.72);
    border: none;
    border-bottom: 1px solid #333333;
    border-right: 1px solid #333333;
    padding: 4px 7px;
    font-size: 10pt;
    font-weight: 600;
}
QTableCornerButton::section {
    background: #282828;
    border: none;
}
QScrollBar:vertical {
    background: #1C1C1C;
    width: 12px;
    margin: 0;
}
QScrollBar::handle:vertical {
    background: #454545;
    border-radius: 6px;
    min-height: 32px;
    margin: 2px 2px;
}
QScrollBar::handle:vertical:hover {
    background: #5A5A5A;
}
QScrollBar::handle:vertical:pressed {
    background: #9184EE;
}
QScrollBar::add-line:vertical {
    height: 12px;
    background: transparent;
    subcontrol-origin: margin;
    subcontrol-position: bottom;
}
QScrollBar::sub-line:vertical {
    height: 12px;
    background: transparent;
    subcontrol-origin: margin;
    subcontrol-position: top;
}
QScrollBar::up-arrow:vertical {
    image: url(:/ct/icons/chevron-up.svg);
    width: 10px;
    height: 10px;
}
QScrollBar::down-arrow:vertical {
    image: url(:/ct/icons/chevron-down.svg);
    width: 10px;
    height: 10px;
}
QScrollBar:horizontal {
    background: #1C1C1C;
    height: 12px;
    margin: 0;
}
QScrollBar::handle:horizontal {
    background: #454545;
    border-radius: 6px;
    min-width: 24px;
    margin: 2px 2px;
}
QScrollBar::handle:horizontal:hover {
    background: #5A5A5A;
}
QScrollBar::handle:horizontal:pressed {
    background: #9184EE;
}
QScrollBar::add-line:horizontal {
    width: 12px;
    background: transparent;
    subcontrol-origin: margin;
    subcontrol-position: right;
}
QScrollBar::sub-line:horizontal {
    width: 12px;
    background: transparent;
    subcontrol-origin: margin;
    subcontrol-position: left;
}
QScrollBar::left-arrow:horizontal {
    image: url(:/ct/icons/chevron-left.svg);
    width: 10px;
    height: 10px;
}
QScrollBar::right-arrow:horizontal {
    image: url(:/ct/icons/chevron-right.svg);
    width: 10px;
    height: 10px;
}
QScrollBar::add-page, QScrollBar::sub-page {
    background: transparent;
}
QSplitter::handle {
    background: #1C1C1C;
}
QSplitter::handle:hover {
    background: #9184EE;
}
QStatusBar {
    background: #141414;
    color: rgba(255, 255, 255, 0.72);
    border-top: 1px solid #333333;
    font-size: 10pt;
}
QStatusBar::item {
    border: none;
}
QMenu {
    background: #2C2C2C;
    color: #FFFFFF;
    border: 1px solid #454545;
    border-radius: 8px;
    padding: 4px;
}
QMenu::item {
    padding: 6px 26px 6px 14px;
    border-radius: 6px;
    border-left: 2px solid transparent;
}
QMenu::item:selected {
    background: #34343D;
    border-left-color: #9184EE;
}
QMenu::item:disabled {
    color: rgba(255, 255, 255, 0.36);
}
QMenu::separator {
    height: 1px;
    background: #454545;
    margin: 4px 8px;
}
QToolTip {
    background: #2C2C2C;
    color: #FFFFFF;
    border: 1px solid #454545;
    border-radius: 6px;
    padding: 4px 8px;
}
QTabWidget::pane {
    background: #1C1C1C;
    border: 1px solid #333333;
    border-radius: 8px;
}
QGroupBox {
    background: #202020;
    border: 1px solid #333333;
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
    color: #E8E8E8;
}
QTabBar::tab {
    background: #282828;
    color: rgba(255, 255, 255, 0.72);
    padding: 9px 14px;
    border: 1px solid transparent;
    border-bottom: 2px solid transparent;
    border-top-left-radius: 6px;
    border-top-right-radius: 6px;
    margin-right: 1px;
}
QTabBar::tab:hover:!selected {
    background: #333333;
    color: #FFFFFF;
}
QTabBar::tab:selected {
    background: #1C1C1C;
    color: #FFFFFF;
    border-bottom: 2px solid #9184EE;
}
#imageTabPinButton {
    background: transparent;
    border: none;
    padding: 0;
}
#imageTabPinButton:hover {
    background: rgba(255, 255, 255, 0.10);
    border-radius: 6px;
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

bool isDark() { return effectiveDark(); }

void setMode(int mode) {
    g_mode = std::clamp(mode, 0, 2);
    const bool dark = g_mode == 2 ||
        (g_mode == 0 && QGuiApplication::styleHints()->colorScheme() != Qt::ColorScheme::Light);
    if (g_initialized && dark == g_dark) return;
    g_dark = dark;
    IconManager::instance().setDark(effectiveDark());
    if (auto *application = qobject_cast<QApplication *>(QCoreApplication::instance())) {
        applyPalette(*application);
        application->setStyleSheet(styleSheet());
        for (auto *widget : application->topLevelWidgets())
            applyNativeDarkFrame(widget);
    }
    g_initialized = true;
    emit Events::instance().changed(dark);
}

void refreshAppearance() {
    if (auto *application = qobject_cast<QApplication *>(QCoreApplication::instance())) {
        IconManager::instance().setDark(effectiveDark());
        QFont font = application->font();
        font.setPointSizeF(tokens().bodyPoint * AppSettings::instance().fontScale() / 100.0);
        application->setFont(font);
        applyPalette(*application);
        application->setStyleSheet(styleSheet());
        for (auto *widget : application->topLevelWidgets())
            applyNativeDarkFrame(widget);
        emit Events::instance().changed(effectiveDark());
    }
}

QString styleSheet() {
    QString sheet = withRadii(themed(QString::fromLatin1(kVs2026StyleSheet)));
    const double scale = AppSettings::instance().fontScale() / 100.0;
    for (int pt : {10, 11, 12}) {
        sheet.replace(QStringLiteral("font-size: %1pt").arg(pt),
                      QStringLiteral("font-size: %1pt").arg(pt * scale, 0, 'f', 1));
    }
    const int density = AppSettings::instance().interfaceDensity();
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
    if (effectiveContrast()) {
        sheet += QStringLiteral("\nQWidget { color: #FFFFFF; } QMainWindow, QDialog, QMenu { background: #000000; } "
                                "QPushButton, QComboBox, QLineEdit, QTabWidget::pane { border: 1px solid #C0B8FF; } "
                                "QPushButton:focus, QToolButton:focus, QLineEdit:focus { border-color: #FFFFFF; }\n");
    }
    return sheet;
}

QString dockStyleSheet() {
    QString sheet = withRadii(themed(QStringLiteral(R"QSS(
ads--CDockContainerWidget, ads--CDockAreaWidget {
    background: #19191F;
}
ads--CDockAreaWidget {
    border-radius: 8px;
}
ads--CDockContainerWidget#ImageDockManager {
    background: #111116;
}
ads--CDockContainerWidget ads--CDockSplitter::handle,
ads--CDockSplitter::handle {
    background: #333333;
}
ads--CDockSplitter::handle:hover {
    background: #9184EE;
}
ads--CDockAreaTitleBar {
    background: #24242B;
    border-bottom: 1px solid #393943;
    padding-bottom: 0px;
    border-top-left-radius: 8px;
    border-top-right-radius: 8px;
}
ads--CTitleBarButton {
    min-width: 26px;
    max-width: 26px;
    min-height: 26px;
    max-height: 26px;
    padding: 0px;
    border-radius: 6px;
}
ads--CTitleBarButton:hover {
    background: #34343D;
}
ads--CTitleBarButton:pressed {
    background: #393943;
}
ads--CDockWidgetTab {
    background: #24242B;
    border-color: #393943;
    border-style: solid;
    border-width: 0 1px 0 0;
    padding: 1px 4px;
    min-height: 22px;
    border-top-left-radius: 6px;
    border-top-right-radius: 6px;
}
ads--CDockWidgetTab:hover {
    background: #34343D;
}
ads--CDockWidgetTab[activeTab="true"] {
    background: #292932;
    border-bottom: 0px;
}
ads--CDockWidgetTab[focused="true"] {
    background: #292932;
}
ads--CDockWidgetTab QLabel {
    color: rgba(255, 255, 255, 0.72);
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
    background: #34343D;
}
ads--CDockWidgetTab[activeTab="true"] QLabel,
ads--CDockWidgetTab[focused="true"] QLabel {
    color: #FFFFFF;
}
ads--CDockWidgetTab[pinned="true"] {
    background: #2C2A37;
}
ads--CDockWidgetTab[pinned="true"] QLabel {
    color: #D2CCF8;
}
ads--CDockWidget {
    background: #292932;
    border-color: #393943;
    border-style: solid;
    border-width: 0;
    border-bottom-left-radius: 8px;
    border-bottom-right-radius: 8px;
}
ads--CAutoHideTab {
    background: #19191F;
    color: rgba(255, 255, 255, 0.72);
    border-radius: 6px;
}
ads--CAutoHideTab:hover {
    color: #FFFFFF;
}
ads--CDockOverlayCross {
    qproperty-iconColors: "Frame=#FF9184EE Background=#FF282828 Overlay=#779184EE Arrow=#FFFFFFFF Shadow=#50000000";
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
    return sheet;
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

    const QStringList families = QFontDatabase::families();
    QString family = QStringLiteral("Segoe UI Variable Text");
    if (!families.contains(family)) {
        family = QStringLiteral("Segoe UI");
    }
    if (!families.contains(family)) {
        family = QStringLiteral("Microsoft YaHei UI");
    }
    QFont font(family);
    font.setPointSize(tokens().bodyPoint);
    font.setStyleStrategy(QFont::PreferAntialias);
    application.setFont(font);
    application.installEventFilter(new NativeFrameFilter(&application));
    QObject::connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged,
                     &application, [](Qt::ColorScheme) { if (g_mode == 0) setMode(0); });
    setMode(static_cast<int>(AppSettings::instance().themeMode()));
    refreshAppearance();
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
    const COLORREF caption = effectiveDark() ? RGB(0x1C, 0x1C, 0x1C) : RGB(0xF6, 0xF6, 0xFA);
    const COLORREF text = effectiveDark() ? RGB(0xFF, 0xFF, 0xFF) : RGB(0x20, 0x20, 0x2A);
    const COLORREF border = effectiveDark() ? RGB(0x33, 0x33, 0x33) : RGB(0xDA, 0xDA, 0xE5);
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


