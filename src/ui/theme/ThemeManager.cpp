#include "ui/theme/ThemeManager.h"

#include "AppSettings.h"
#include "ui/theme/IconManager.h"

#include <DockManager.h>

#include <QApplication>
#include <QColor>
#include <QCoreApplication>
#include <QDialog>
#include <QMenu>
#include <QAction>
#include <QAbstractButton>
#include <QRegularExpression>
#include <QEvent>
#include <QFile>
#include <QFont>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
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

static void initCtUiThemeResources() {
    Q_INIT_RESOURCE(resources);
    Q_INIT_RESOURCE(ct_design_tokens);
}

namespace ct::theme {
Events &Events::instance() {
    static Events events;
    return events;
}
} // namespace ct::theme

namespace ct::ui {
namespace {

struct ThemePalette {
    QString key;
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
    QString controlReadOnlyBg, controlReadOnlyFg, controlReadOnlyBorder;
    QString controlErrorBg, controlErrorBorder, controlErrorFg;
    QString borderHover, borderPressed, borderFocus, borderChecked, borderDisabled;
    QString rowHoverBg, rowSelectedBg, rowSelectedHoverBg;
    QString tabHoverBg, tabActiveBg, tabPressedBg;
    QString splitterIdle, splitterHover, splitterPressed;
    QString actionBg, actionHover, actionPressed, actionText, stopBg, stopHoverBg, stopPressedBg, bannerWarnBg, focus, commandBg, floatingBg;
    QString iconPrimary, iconMuted, iconDisabled, iconAccent;
};

struct DesignSystemSpec {
    bool loadedFromJson = false;
    int motionFastMs = 80;
    int motionNormalMs = 120;
    int motionReducedMs = 0;
    QStringList uiFamilies{QStringLiteral("Segoe UI"), QStringLiteral("Microsoft YaHei UI")};
    double bodyPt = 11.0;
    double smallPt = 10.0;
    double titlePt = 12.0;
    double pageTitlePt = 16.0;
    int panelPadding = 12, formGap = 8, groupGap = 16;
    int dockTabH[3] = {30, 30, 34};
    int radiusMenu = 6, radiusBadge = 3, radiusPill = 10, iconTextGap = 6;
    int radiusControl = 4;
    int radiusTab = 4;
    int radiusPanel = 4;
    int titleBarHeight = 34;
    int ribbonTabHeight = 26;
    int titleButtonWidth = 36;
    int titleControlHeight = 26;
    int ctrlH[3] = {28, 32, 36};
    int tabPadV[3] = {4, 6, 8};
    int tabPadH[3] = {10, 12, 16};
    int imgBtn[3] = {28, 28, 32};
    int imgStat[3] = {26, 28, 32};

    ThemePalette dark{
        QStringLiteral("dark"),
        QStringLiteral("#181818"), QStringLiteral("#1F1F1F"), QStringLiteral("#141414"),
        QStringLiteral("#252526"), QStringLiteral("#2B2B2B"), QStringLiteral("#343434"),
        QStringLiteral("#232323"), QStringLiteral("#222222"), QStringLiteral("#3D3D3D"),
        QStringLiteral("#525252"), QStringLiteral("#2C2C2C"), QStringLiteral("#F0F0F0"),
        QStringLiteral("#D0D0D0"), QStringLiteral("#8E8E8E"), QStringLiteral("#9184EE"),
        QStringLiteral("#A397F2"), QStringLiteral("#7D6FDF"), QStringLiteral("#312D4B"),
        QStringLiteral("#F14C4C"), QStringLiteral("#CCA700"), QStringLiteral("#4EC9B0"),
        QStringLiteral("rgba(240, 240, 240, 0.30)"), QStringLiteral("rgba(240, 240, 240, 0.52)"),
        true
    };
    ThemePalette light{
        QStringLiteral("light"),
        QStringLiteral("#F3F3F3"), QStringLiteral("#FFFFFF"), QStringLiteral("#202020"),
        QStringLiteral("#F8F8F8"), QStringLiteral("#FFFFFF"), QStringLiteral("#F5F5F5"),
        QStringLiteral("#EAEAEA"), QStringLiteral("#F5F5F5"), QStringLiteral("#E1DFDD"),
        QStringLiteral("#C8C6C4"), QStringLiteral("#EDECEA"), QStringLiteral("#1F1F1F"),
        QStringLiteral("#4A4A4A"), QStringLiteral("#848280"), QStringLiteral("#5649B0"),
        QStringLiteral("#6658C4"), QStringLiteral("#473B99"), QStringLiteral("#ECEAF8"),
        QStringLiteral("#C42B1C"), QStringLiteral("#9D5D00"), QStringLiteral("#107C10"),
        QStringLiteral("rgba(31, 31, 31, 0.36)"), QStringLiteral("rgba(31, 31, 31, 0.58)"),
        false
    };
    ThemePalette coolBreeze{
        QStringLiteral("cool_breeze"),
        QStringLiteral("#1A1F26"), QStringLiteral("#212730"), QStringLiteral("#14171C"),
        QStringLiteral("#272E38"), QStringLiteral("#2D3542"), QStringLiteral("#36404F"),
        QStringLiteral("#252C36"), QStringLiteral("#242932"), QStringLiteral("#3A4352"),
        QStringLiteral("#4F5B6E"), QStringLiteral("#2E3643"), QStringLiteral("#EDF2F7"),
        QStringLiteral("#C6D2E0"), QStringLiteral("#8291A3"), QStringLiteral("#4CA3E8"),
        QStringLiteral("#64B2EE"), QStringLiteral("#3A8FD4"), QStringLiteral("#24384D"),
        QStringLiteral("#F14C4C"), QStringLiteral("#CCA700"), QStringLiteral("#4EC9B0"),
        QStringLiteral("rgba(237, 242, 247, 0.30)"), QStringLiteral("rgba(237, 242, 247, 0.52)"),
        true
    };
    ThemePalette highContrast{
        QStringLiteral("high_contrast"),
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
};

void loadPaletteFromJson(const QJsonObject &obj, ThemePalette &out) {
    if (obj.isEmpty()) return;
    auto str = [&](const char *k, QString &dst) {
        const auto v = obj.value(QLatin1String(k));
        if (v.isString() && !v.toString().isEmpty()) dst = v.toString();
    };
    if (obj.contains(QStringLiteral("isDark"))) out.dark = obj.value(QStringLiteral("isDark")).toBool(out.dark);
    str("shellBg", out.shellBg);
    str("panelBg", out.panelBg);
    str("canvasBg", out.canvasBg);
    str("surfaceSubtle", out.surfaceSubtle);
    str("controlBg", out.controlBg);
    str("controlHover", out.controlHover);
    str("controlPressed", out.controlPressed);
    str("controlDisabled", out.controlDisabled);
    str("controlReadOnlyBg", out.controlReadOnlyBg);
    str("controlReadOnlyFg", out.controlReadOnlyFg);
    str("controlReadOnlyBorder", out.controlReadOnlyBorder);
    str("controlErrorBg", out.controlErrorBg);
    str("controlErrorBorder", out.controlErrorBorder);
    str("controlErrorFg", out.controlErrorFg);
    str("borderDefault", out.borderDefault);
    str("borderStrong", out.borderStrong);
    str("borderSubtle", out.borderSubtle);
    str("borderHover", out.borderHover);
    str("borderPressed", out.borderPressed);
    str("borderFocus", out.borderFocus);
    str("borderChecked", out.borderChecked);
    str("borderDisabled", out.borderDisabled);
    str("textPrimary", out.textPrimary);
    str("textSecondary", out.textSecondary);
    str("textDisabled", out.textDisabled);
    str("accent", out.accent);
    str("accentHover", out.accentHover);
    str("accentPressed", out.accentPressed);
    str("selectionBg", out.selectionBg);
    str("rowHoverBg", out.rowHoverBg);
    str("rowSelectedBg", out.rowSelectedBg);
    str("rowSelectedHoverBg", out.rowSelectedHoverBg);
    str("tabHoverBg", out.tabHoverBg);
    str("tabActiveBg", out.tabActiveBg);
    str("tabPressedBg", out.tabPressedBg);
    str("splitterIdle", out.splitterIdle);
    str("splitterHover", out.splitterHover);
    str("splitterPressed", out.splitterPressed);
    str("danger", out.danger);
    str("warn", out.warn);
    str("ok", out.ok);
    str("scrollHandle", out.scrollHandle);
    str("scrollHandleHover", out.scrollHandleHover);
    str("actionBg", out.actionBg);
    str("actionHover", out.actionHover);
    str("actionPressed", out.actionPressed);
    str("actionText", out.actionText);
    str("stopBg", out.stopBg);
    str("stopHoverBg", out.stopHoverBg);
    str("stopPressedBg", out.stopPressedBg);
    str("bannerWarnBg", out.bannerWarnBg);
    str("focus", out.focus);
    str("commandBg", out.commandBg);
    str("floatingBg", out.floatingBg);
    str("iconPrimary", out.iconPrimary);
    str("iconMuted", out.iconMuted);
    str("iconDisabled", out.iconDisabled);
    str("iconAccent", out.iconAccent);
}

void loadDensityTriple(const QJsonObject &obj, int out[3]) {
    if (obj.isEmpty()) return;
    out[0] = obj.value(QStringLiteral("compact")).toInt(out[0]);
    out[1] = obj.value(QStringLiteral("balanced")).toInt(out[1]);
    out[2] = obj.value(QStringLiteral("comfortable")).toInt(out[2]);
}

DesignSystemSpec loadDesignSystem() {
    ThemeManager::ensureResourcesLoaded();
    DesignSystemSpec spec;
    for (auto *p : {&spec.dark, &spec.light, &spec.coolBreeze, &spec.highContrast}) {
        p->actionBg = p->accentPressed; p->actionHover = p->accent; p->actionPressed = p->accentPressed;
        p->actionText = p == &spec.highContrast ? QStringLiteral("#000000") : QStringLiteral("#FFFFFF");
        p->stopBg = p->controlBg; p->stopHoverBg = p->controlHover; p->stopPressedBg = p->controlPressed;
        p->bannerWarnBg = p->stopBg; p->focus = p->accent;
        p->commandBg = p->panelBg; p->floatingBg = p->panelBg;
        p->controlReadOnlyBg = p->surfaceSubtle; p->controlReadOnlyFg = p->textSecondary; p->controlReadOnlyBorder = p->borderSubtle;
        p->controlErrorBg = p->stopBg; p->controlErrorBorder = p->danger; p->controlErrorFg = p->textPrimary;
        p->borderHover = p->borderStrong; p->borderPressed = p->borderStrong;
        p->borderFocus = p->accent; p->borderChecked = p->accent; p->borderDisabled = p->borderSubtle;
        p->rowHoverBg = p->controlHover; p->rowSelectedBg = p->selectionBg; p->rowSelectedHoverBg = p->selectionBg;
        p->tabHoverBg = p->controlHover; p->tabActiveBg = p->panelBg; p->tabPressedBg = p->controlPressed;
        p->splitterIdle = p->borderSubtle; p->splitterHover = p->accent; p->splitterPressed = p->accentPressed;
        p->iconPrimary = p->textPrimary; p->iconMuted = p->textSecondary;
        p->iconDisabled = p->textDisabled; p->iconAccent = p->accent;
    }
    QFile file(QStringLiteral(":/ct/design/design-tokens.json"));
    if (!file.open(QIODevice::ReadOnly)) return spec;

    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) return spec;

    const QJsonObject root = doc.object();
    const QJsonObject motion = root.value(QStringLiteral("motion")).toObject();
    if (!motion.isEmpty()) {
        spec.motionFastMs = qMax(0, motion.value(QStringLiteral("fastMs")).toInt(spec.motionFastMs));
        spec.motionNormalMs = qMax(0, motion.value(QStringLiteral("normalMs")).toInt(spec.motionNormalMs));
        spec.motionReducedMs = qMax(0, motion.value(QStringLiteral("reducedMs")).toInt(spec.motionReducedMs));
    }
    const QJsonObject typo = root.value(QStringLiteral("typography")).toObject();
    if (!typo.isEmpty()) {
        const QJsonArray fams = typo.value(QStringLiteral("uiFamilies")).toArray();
        if (!fams.isEmpty()) {
            QStringList parsed;
            for (const auto &v : fams) {
                if (v.isString() && !v.toString().isEmpty()) parsed.append(v.toString());
            }
            if (!parsed.isEmpty()) spec.uiFamilies = parsed;
        }
        spec.bodyPt = typo.value(QStringLiteral("bodyPt")).toDouble(spec.bodyPt);
        spec.smallPt = typo.value(QStringLiteral("smallPt")).toDouble(spec.smallPt);
        spec.titlePt = typo.value(QStringLiteral("titlePt")).toDouble(spec.titlePt);
        spec.pageTitlePt = typo.value(QStringLiteral("pageTitlePt")).toDouble(spec.pageTitlePt);
    }

    const QJsonObject radii = root.value(QStringLiteral("radii")).toObject();
    if (!radii.isEmpty()) {
        spec.radiusControl = radii.value(QStringLiteral("control")).toInt(spec.radiusControl);
        spec.radiusTab = radii.value(QStringLiteral("tab")).toInt(spec.radiusTab);
        spec.radiusMenu = radii.value(QStringLiteral("menu")).toInt(spec.radiusMenu);
        spec.radiusBadge = radii.value(QStringLiteral("badge")).toInt(spec.radiusBadge);
        spec.radiusPill = radii.value(QStringLiteral("pill")).toInt(spec.radiusPill);
        spec.radiusPanel = radii.value(QStringLiteral("panel")).toInt(spec.radiusPanel);
    }

    spec.iconTextGap = root.value(QStringLiteral("spacing")).toObject().value(QStringLiteral("iconText")).toInt(6);
    const QJsonObject met = root.value(QStringLiteral("metrics")).toObject();
    if (!met.isEmpty()) {
        spec.titleBarHeight = met.value(QStringLiteral("titleBarHeight")).toInt(spec.titleBarHeight);
        spec.ribbonTabHeight = met.value(QStringLiteral("ribbonTabHeight")).toInt(spec.ribbonTabHeight);
        spec.titleButtonWidth = met.value(QStringLiteral("titleButtonWidth")).toInt(spec.titleButtonWidth);
        spec.titleControlHeight = met.value(QStringLiteral("titleControlHeight")).toInt(spec.titleControlHeight);
        spec.panelPadding = met.value(QStringLiteral("panelPadding")).toInt(12);
        spec.formGap = met.value(QStringLiteral("formGap")).toInt(8);
        spec.groupGap = met.value(QStringLiteral("groupGap")).toInt(16);
        loadDensityTriple(met.value(QStringLiteral("dockTabHeight")).toObject(), spec.dockTabH);
        loadDensityTriple(met.value(QStringLiteral("controlHeight")).toObject(), spec.ctrlH);
        loadDensityTriple(met.value(QStringLiteral("tabPaddingV")).toObject(), spec.tabPadV);
        loadDensityTriple(met.value(QStringLiteral("tabPaddingH")).toObject(), spec.tabPadH);
        loadDensityTriple(met.value(QStringLiteral("imageButtonSize")).toObject(), spec.imgBtn);
        loadDensityTriple(met.value(QStringLiteral("imageStatusHeight")).toObject(), spec.imgStat);
    }

    const QJsonObject themes = root.value(QStringLiteral("themes")).toObject();
    loadPaletteFromJson(themes.value(QStringLiteral("dark")).toObject(), spec.dark);
    loadPaletteFromJson(themes.value(QStringLiteral("light")).toObject(), spec.light);
    loadPaletteFromJson(themes.value(QStringLiteral("cool_breeze")).toObject(), spec.coolBreeze);
    loadPaletteFromJson(themes.value(QStringLiteral("high_contrast")).toObject(), spec.highContrast);

    spec.loadedFromJson = true;
    return spec;
}

const DesignSystemSpec &designSpec() {
    static const DesignSystemSpec spec = loadDesignSystem();
    return spec;
}

QString loadResourceText(const QString &path) {
    ThemeManager::ensureResourcesLoaded();
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(file.readAll());
}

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

const ThemePalette &activePalette() {
    const auto &spec = designSpec();
    if (effectiveContrast()) return spec.highContrast;
    if (g_mode == 3) return spec.coolBreeze;
    if (g_mode == 1) return spec.light;
    if (g_mode == 2) return spec.dark;
    return g_dark ? spec.dark : spec.light;
}

bool effectiveDark() { return activePalette().dark; }

ct::theme::Tokens makeTokens(const ThemePalette &p) {
    const auto &spec = designSpec();
    return {QColor(p.shellBg), QColor(p.panelBg), QColor(p.borderDefault),
            QColor(p.textPrimary), QColor(p.textSecondary), QColor(p.accent),
            QColor(p.textDisabled), qRound(spec.bodyPt), qRound(spec.smallPt),
            qRound(spec.titlePt), QColor(p.actionBg), QColor(p.actionHover), QColor(p.actionPressed),
            QColor(p.actionText), QColor(p.stopBg), QColor(p.danger), QColor(p.focus), QColor(p.warn), QColor(p.ok)};
}

ct::theme::VisualPalette makeVisual(const ThemePalette &p) {
    return {QColor(p.shellBg), QColor(p.panelBg), QColor(p.canvasBg),
            QColor(p.panelBg), QColor(p.shellBg), QColor(p.borderDefault),
            QColor(p.controlHover), QColor(p.controlPressed)};
}

QString substituteTokens(QString tpl, const ThemePalette &p, double fontScale, int density) {
    const auto &spec = designSpec();
    const int d = std::clamp(density, 0, 2);
    const auto metrics = ThemeManager::instance().metrics();
    const int ctrlH = metrics.controlHeight - 2; // QSS content height excludes two border pixels.
    const int tabPadV = qRound(spec.tabPadV[d] * fontScale);
    const int tabPadH = qRound(spec.tabPadH[d] * fontScale);
    const int imgBtn = metrics.imageButtonSize - 2;
    const int imgStat = qRound(spec.imgStat[d] * fontScale);
    const double ptBody = spec.bodyPt * fontScale;
    const double ptSmall = spec.smallPt * fontScale;
    const double ptTitle = spec.titlePt * fontScale;
    const double ptPageTitle = spec.pageTitlePt * fontScale;
    const int pillH = qMax(22, qRound(22 * fontScale));
    const int capsuleH = qMax(24, qRound(24 * fontScale));
    const int compactCtrlH = qMax(20, qRound(20 * fontScale));

    // Theme-aware ADS dock overlay & high-contrast checkbox checkmark tokens (P1-25)
    const QColor accentCol(p.accent);
    const QString dockOverlay = QStringLiteral("#%1%2")
                                    .arg(p.key == QStringLiteral("high_contrast") ? QStringLiteral("66") : QStringLiteral("55"))
                                    .arg(accentCol.name(QColor::HexRgb).mid(1).toUpper());
    const QString dockArrow = p.dark ? QStringLiteral("#FFFFFFFF") : QStringLiteral("#FF1F1F1F");
    const QString dockShadow = p.dark ? QStringLiteral("#60000000") : QStringLiteral("#40000000");
    // Choose dark checkmark SVG when accent background is bright (e.g. High Contrast #1AEBFF)
    const double accentLuma = 0.2126 * accentCol.redF() + 0.7152 * accentCol.greenF() + 0.0722 * accentCol.blueF();
    const QString checkIcon = (accentLuma > 0.55)
                                  ? QStringLiteral(":/ct/icons/check_dark.svg")
                                  : QStringLiteral(":/ct/icons/check.svg");
    const QString chevronUpIcon = p.dark
                                      ? QStringLiteral(":/ct/icons/chevron-up-light.svg")
                                      : QStringLiteral(":/ct/icons/chevron-up-dark.svg");
    const QString chevronDownIcon = p.dark
                                        ? QStringLiteral(":/ct/icons/chevron-down-light.svg")
                                        : QStringLiteral(":/ct/icons/chevron-down-dark.svg");

    tpl.replace(QStringLiteral("@DOCK_OVERLAY"), dockOverlay);
    tpl.replace(QStringLiteral("@DOCK_ARROW"), dockArrow);
    tpl.replace(QStringLiteral("@DOCK_SHADOW"), dockShadow);
    tpl.replace(QStringLiteral("@CHECK_ICON"), checkIcon);
    tpl.replace(QStringLiteral("@CHEVRON_UP_ICON"), chevronUpIcon);
    tpl.replace(QStringLiteral("@CHEVRON_DOWN_ICON"), chevronDownIcon);
    tpl.replace(QStringLiteral("@PILL_H"), QString::number(pillH));
    tpl.replace(QStringLiteral("@CAPSULE_H"), QString::number(capsuleH));
    tpl.replace(QStringLiteral("@COMPACT_CTRL"), QString::number(compactCtrlH));
    tpl.replace(QStringLiteral("@ACTION_HOVER"), p.actionHover);
    tpl.replace(QStringLiteral("@ACTION_PRESS"), p.actionPressed);
    tpl.replace(QStringLiteral("@ACTION_BG"), p.actionBg);
    tpl.replace(QStringLiteral("@ACTION_TEXT"), p.actionText);
    tpl.replace(QStringLiteral("@STOP_PRESSED"), p.stopPressedBg);
    tpl.replace(QStringLiteral("@STOP_HOVER"), p.stopHoverBg);
    tpl.replace(QStringLiteral("@STOP_BG"), p.stopBg);
    tpl.replace(QStringLiteral("@BANNER_WARN_BG"), p.bannerWarnBg);
    tpl.replace(QStringLiteral("@FOCUS"), p.focus);
    tpl.replace(QStringLiteral("@COMMAND_BG"), p.commandBg);
    tpl.replace(QStringLiteral("@FLOATING_BG"), p.floatingBg);
    tpl.replace(QStringLiteral("@R_MENU"), QString::number(spec.radiusMenu));
    tpl.replace(QStringLiteral("@R_BADGE"), QString::number(spec.radiusBadge));
    tpl.replace(QStringLiteral("@R_PILL"), QString::number(spec.radiusPill));
    tpl.replace(QStringLiteral("@ICON_GAP"), QString::number(qRound(spec.iconTextGap * fontScale)));
    tpl.replace(QStringLiteral("@R_CONTROL"), QString::number(spec.radiusControl));
    tpl.replace(QStringLiteral("@R_PANEL"), QString::number(spec.radiusPanel));
    tpl.replace(QStringLiteral("@R_TAB"), QString::number(spec.radiusTab));
    tpl.replace(QStringLiteral("@DOCK_TAB"), QString::number(metrics.dockTabHeight - 6));
    tpl.replace(QStringLiteral("@HIT"), QString::number(qRound(22 * fontScale)));
    tpl.replace(QStringLiteral("@SHELL_BG"), p.shellBg);
    tpl.replace(QStringLiteral("@PANEL_BG"), p.panelBg);
    tpl.replace(QStringLiteral("@CANVAS_BG"), p.canvasBg);
    tpl.replace(QStringLiteral("@SUBTLE_BG"), p.surfaceSubtle);
    tpl.replace(QStringLiteral("@CTRL_RO_BORDER"), p.controlReadOnlyBorder);
    tpl.replace(QStringLiteral("@CTRL_RO_BG"), p.controlReadOnlyBg);
    tpl.replace(QStringLiteral("@CTRL_RO_FG"), p.controlReadOnlyFg);
    tpl.replace(QStringLiteral("@CTRL_ERR_BORDER"), p.controlErrorBorder);
    tpl.replace(QStringLiteral("@CTRL_ERR_BG"), p.controlErrorBg);
    tpl.replace(QStringLiteral("@CTRL_ERR_FG"), p.controlErrorFg);
    tpl.replace(QStringLiteral("@CTRL_BG"), p.controlBg);
    tpl.replace(QStringLiteral("@CTRL_HOVER"), p.controlHover);
    tpl.replace(QStringLiteral("@CTRL_PRESS"), p.controlPressed);
    tpl.replace(QStringLiteral("@CTRL_DIS"), p.controlDisabled);
    tpl.replace(QStringLiteral("@BORDER_PRESSED"), p.borderPressed);
    tpl.replace(QStringLiteral("@BORDER_DISABLED"), p.borderDisabled);
    tpl.replace(QStringLiteral("@BORDER_CHECKED"), p.borderChecked);
    tpl.replace(QStringLiteral("@BORDER_HOVER"), p.borderHover);
    tpl.replace(QStringLiteral("@BORDER_FOCUS"), p.borderFocus);
    tpl.replace(QStringLiteral("@BORDER_DEF"), p.borderDefault);
    tpl.replace(QStringLiteral("@BORDER_STRONG"), p.borderStrong);
    tpl.replace(QStringLiteral("@BORDER_SUB"), p.borderSubtle);
    tpl.replace(QStringLiteral("@ROW_SEL_HOVER"), p.rowSelectedHoverBg);
    tpl.replace(QStringLiteral("@ROW_SEL"), p.rowSelectedBg);
    tpl.replace(QStringLiteral("@ROW_HOVER"), p.rowHoverBg);
    tpl.replace(QStringLiteral("@TAB_PRESSED"), p.tabPressedBg);
    tpl.replace(QStringLiteral("@TAB_ACTIVE"), p.tabActiveBg);
    tpl.replace(QStringLiteral("@TAB_HOVER"), p.tabHoverBg);
    tpl.replace(QStringLiteral("@SPLITTER_PRESSED"), p.splitterPressed);
    tpl.replace(QStringLiteral("@SPLITTER_HOVER"), p.splitterHover);
    tpl.replace(QStringLiteral("@SPLITTER_IDLE"), p.splitterIdle);
    tpl.replace(QStringLiteral("@ICON_DISABLED"), p.iconDisabled);
    tpl.replace(QStringLiteral("@ICON_PRIMARY"), p.iconPrimary);
    tpl.replace(QStringLiteral("@ICON_ACCENT"), p.iconAccent);
    tpl.replace(QStringLiteral("@ICON_MUTED"), p.iconMuted);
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
            // Legacy ADS QSS assigns white bitmap-style icons to focused flyouts,
            // overriding IconManager even in the light theme. Keep its geometry.
            cached.remove(QRegularExpression(QStringLiteral("qproperty-icon\\s*:[^;{}]*;?")));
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
    pal.setColor(QPalette::Highlight, QColor(p.actionBg));
    pal.setColor(QPalette::HighlightedText, QColor(p.actionText));
    pal.setColor(QPalette::Link, QColor(p.accent));
    const QColor dis(p.textDisabled);
    for (auto role : {QPalette::Text, QPalette::ButtonText, QPalette::WindowText}) {
        pal.setColor(QPalette::Disabled, role, dis);
    }
    application.setPalette(pal);
}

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

class NativeFrameFilter final : public QObject {
public:
    explicit NativeFrameFilter(QObject *parent) : QObject(parent) {}

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (event->type() != QEvent::Show) {
            return QObject::eventFilter(watched, event);
        }
        if (auto *button = qobject_cast<QAbstractButton *>(watched)) {
            static const QHash<QString,QString> icons{
                {QStringLiteral("dockAreaCloseButton"),QStringLiteral("dismiss")},
                {QStringLiteral("tabCloseButton"),QStringLiteral("dismiss")},
                {QStringLiteral("dockAreaMinimizeButton"),QStringLiteral("subtract")},
                {QStringLiteral("dockAreaAutoHideButton"),QStringLiteral("pin")},
                {QStringLiteral("detachGroupButton"),QStringLiteral("open")},
                {QStringLiteral("tabsMenuButton"),QStringLiteral("chevron_down")}};
            if (icons.contains(button->objectName()) && !button->property("ctDockIconBound").toBool()) {
                button->setProperty("ctDockIconBound",true);
                IconManager::instance().bind(button,icons.value(button->objectName()),16);
            }
        }
        // Localize only ADS-owned menus; framework applications retain their own language.
        if (auto *menu = qobject_cast<QMenu *>(watched)) {
            bool adsOwned = false;
            for (auto *parent=menu->parent(); parent; parent=parent->parent())
                if (QByteArray(parent->metaObject()->className()).startsWith("ads::")) { adsOwned=true; break; }
            if (adsOwned) {
                static const QHash<QString, const char *> labels{
                    {QStringLiteral("Detach"), "Detach"},
                    {QStringLiteral("Pin"), "Pin"},
                    {QStringLiteral("Pin To..."), "Pin To..."},
                    {QStringLiteral("Unpin (Dock)"), "Unpin (Dock)"},
                    {QStringLiteral("Close"), "Close"},
                    {QStringLiteral("Close Others"), "Close Others"},
                    {QStringLiteral("Top"), "Top"},
                    {QStringLiteral("Bottom"), "Bottom"},
                    {QStringLiteral("Left"), "Left"},
                    {QStringLiteral("Right"), "Right"}};
                for (auto *action : menu->actions()) {
                    const auto it = labels.constFind(action->text());
                    if (it != labels.constEnd()) {
                        action->setText(QCoreApplication::translate("CtStudio", it.value()));
                    }
                }
            }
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
            if (guard) ThemeManager::instance().applyNativeDarkFrame(guard);
        });
        return QObject::eventFilter(watched, event);
    }
};

} // namespace

ThemeManager::ThemeManager() {
    ensureResourcesLoaded();
}

void ThemeManager::ensureResourcesLoaded() {
    static const bool initialized = []() {
        initCtUiThemeResources();
        return true;
    }();
    (void)initialized;
}

ThemeManager &ThemeManager::instance() {
    static ThemeManager manager;
    return manager;
}

bool ThemeManager::tokensLoadedFromJson() const {
    return designSpec().loadedFromJson;
}

QString ThemeManager::activeThemeKey() const {
    return activePalette().key;
}

int ThemeManager::motionDurationMs(bool normal) const {
    const auto &spec = designSpec();
    if (AppSettings::instance().reducedMotion()) {
        return spec.motionReducedMs;
    }
    return normal ? spec.motionNormalMs : spec.motionFastMs;
}

const ct::theme::Tokens &ThemeManager::tokens(bool dark) const {
    const auto &spec = designSpec();
    static const ct::theme::Tokens darkTok = makeTokens(spec.dark);
    static const ct::theme::Tokens lightTok = makeTokens(spec.light);
    static const ct::theme::Tokens coolTok = makeTokens(spec.coolBreeze);
    static const ct::theme::Tokens contrastTok = makeTokens(spec.highContrast);
    if (effectiveContrast()) return contrastTok;
    if (g_mode == 3 && dark) return coolTok;
    return dark ? darkTok : lightTok;
}

const ct::theme::Tokens &ThemeManager::tokens() const {
    return tokens(effectiveDark());
}

const ct::theme::VisualPalette &ThemeManager::visualPalette() const {
    const auto &spec = designSpec();
    static const ct::theme::VisualPalette darkV = makeVisual(spec.dark);
    static const ct::theme::VisualPalette lightV = makeVisual(spec.light);
    static const ct::theme::VisualPalette coolV = makeVisual(spec.coolBreeze);
    static const ct::theme::VisualPalette contrastV = makeVisual(spec.highContrast);
    if (effectiveContrast()) return contrastV;
    if (g_mode == 3) return coolV;
    return effectiveDark() ? darkV : lightV;
}

ct::theme::Metrics ThemeManager::metrics() const {
    const auto &spec = designSpec();
    const auto &settings = AppSettings::instance();
    const double scale = settings.fontScale() / 100.0;
    const int d = std::clamp(settings.interfaceDensity(), 0, 2);
    ct::theme::Metrics result;
    QFont measureFont;
    measureFont.setFamilies(spec.uiFamilies);
    measureFont.setPointSizeF(spec.bodyPt * scale);
    measureFont.setStyleStrategy(static_cast<QFont::StyleStrategy>(
        QFont::PreferAntialias | QFont::PreferQuality));
    measureFont.setHintingPreference(QFont::PreferNoHinting);
    const int textHeight = QFontMetrics(measureFont).height();
    result.controlHeight = qMax(qRound(spec.ctrlH[d] * scale), textHeight + qRound(8 * scale));
    result.tableRowHeight = result.controlHeight;
    result.dockTabHeight = qMax(qRound(spec.dockTabH[d] * scale), textHeight + qRound(6 * scale));
    result.panelPadding = qRound(spec.panelPadding * scale);
    result.formGap = qRound(spec.formGap * scale);
    result.groupGap = qRound(spec.groupGap * scale);
    result.titleBarHeight = qRound(spec.titleBarHeight * scale);
    result.ribbonTabHeight = qRound(spec.ribbonTabHeight * scale);
    result.titleButtonWidth = qRound(spec.titleButtonWidth * scale);
    result.titleControlHeight = qRound(spec.titleControlHeight * scale);
    result.imageButtonSize = qRound(spec.imgBtn[d] * scale);
    result.imageToolbarHeight = result.imageButtonSize + 2 * qRound(3 * scale);
    result.imageStatusHeight = qRound(spec.imgStat[d] * scale);
    result.controlRadius = spec.radiusControl;
    result.panelRadius = spec.radiusPanel;
    result.tabRadius = spec.radiusTab;
    return result;
}

bool ThemeManager::isDark() const { return effectiveDark(); }
int ThemeManager::mode() const { return g_mode; }

void ThemeManager::applyAppearance(int mode) {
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

    // Emit iconsChanged() at most once per theme transition (P2).
    IconManager::instance().syncTheme(effDark, paletteChanged);
    if (application) {
        const qreal targetPt = designSpec().bodyPt * scale / 100.0;
        if (scaleChanged || qAbs(application->font().pointSizeF() - targetPt) > 0.01) {
            QFont font = application->font();
            font.setPointSizeF(targetPt);
            font.setStyleStrategy(static_cast<QFont::StyleStrategy>(
                QFont::PreferAntialias | QFont::PreferQuality));
            font.setHintingPreference(QFont::PreferNoHinting);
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
    emit ct::theme::Events::instance().changed(effDark);
}

void ThemeManager::setMode(int mode) { applyAppearance(mode); }

void ThemeManager::reapplyPalette() {
    if (auto *application = qobject_cast<QApplication *>(QCoreApplication::instance())) {
        applyPalette(*application);
        for (auto *widget : application->topLevelWidgets())
            applyNativeDarkFrame(widget);
    }
}

void ThemeManager::refreshAppearance() { applyAppearance(g_mode); }

QString ThemeManager::styleSheet() const {
    static StyleCacheKey cachedKey{};
    static QString cachedSheet;
    const StyleCacheKey key = currentStyleCacheKey();
    if (!cachedSheet.isEmpty() && cachedKey == key) return cachedSheet;

    static const QString mainTpl = loadResourceText(QStringLiteral(":/ct/themes/main.qss"));
    const auto &p = activePalette();
    const double scale = key.fontScale / 100.0;
    QString sheet = substituteTokens(mainTpl, p, scale, key.density);

    const QString themeOverride =
        loadResourceText(QStringLiteral(":/ct/themes/%1.qss").arg(p.key));
    if (!themeOverride.isEmpty()) {
        sheet.append(QLatin1Char('\n'));
        sheet.append(substituteTokens(themeOverride, p, scale, key.density));
    }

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

QString ThemeManager::dockStyleSheet() const {
    static StyleCacheKey cachedKey{};
    static QString cachedDockSheet;
    const StyleCacheKey key = currentStyleCacheKey();
    if (!cachedDockSheet.isEmpty() && cachedKey == key) return cachedDockSheet;

    static const QString dockTpl = loadResourceText(QStringLiteral(":/ct/themes/dock.qss"));
    const auto &p = activePalette();
    const double scale = key.fontScale / 100.0;
    QString sheet = substituteTokens(dockTpl, p, scale, key.density);

    cachedKey = key;
    cachedDockSheet = sheet;
    return cachedDockSheet;
}

QString ThemeManager::ribbonStyleSheet() const {
    static const QString ribbonTpl = loadResourceText(QStringLiteral(":/ct/themes/ribbon.qss"));
    const auto &p = activePalette();
    const auto &s = AppSettings::instance();
    const double scale = s.fontScale() / 100.0;
    QString sheet = substituteTokens(ribbonTpl, p, scale, s.interfaceDensity());
    sheet += QStringLiteral("\nSARibbonTabBar::tab { height: %1px; }\n")
                 .arg(metrics().ribbonTabHeight);
    return sheet;
}

QByteArray ThemeManager::ribbonPaletteJson() const {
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

void ThemeManager::apply(QApplication &application) {
    ensureResourcesLoaded();
    application.setStyle(QStyleFactory::create(QStringLiteral("Fusion")));
    QFont font;
    font.setFamilies(designSpec().uiFamilies);
    font.setPointSizeF(designSpec().bodyPt);
    font.setStyleStrategy(static_cast<QFont::StyleStrategy>(
        QFont::PreferAntialias | QFont::PreferQuality));
    font.setHintingPreference(QFont::PreferNoHinting);
    application.setFont(font);
    application.installEventFilter(new NativeFrameFilter(&application));
    QObject::connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged,
                     &application, [](Qt::ColorScheme) {
                         if (g_mode == 0) ThemeManager::instance().setMode(0);
                     });
    applyAppearance(static_cast<int>(AppSettings::instance().themeMode()));
}

void ThemeManager::applyNativeDarkFrame(QWidget *window) const {
#ifdef _WIN32
    if (!window) return;
    const Qt::WindowFlags flags = window->windowFlags();
    const Qt::WindowType type = window->windowType();
    // Never call winId() on hidden, uncreated, frameless, or popup/tooltip windows (P2).
    if (!window->isVisible() || !window->testAttribute(Qt::WA_WState_Created) ||
        window->objectName() == QStringLiteral("CTStudioSplashScreen") ||
        (flags & Qt::FramelessWindowHint) ||
        type == Qt::Popup || type == Qt::ToolTip || type == Qt::SubWindow) {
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
    const COLORREF capRef = RGB(capC.red(), capC.green(), capC.blue());
    ::DwmSetWindowAttribute(hwnd, 35, &capRef, sizeof(capRef));

    const QColor bdrC(p.borderDefault);
    const COLORREF bdrRef = RGB(bdrC.red(), bdrC.green(), bdrC.blue());
    ::DwmSetWindowAttribute(hwnd, 34, &bdrRef, sizeof(bdrRef));

    const DWORD cornerPref = 2; // DWMWCP_ROUND
    ::DwmSetWindowAttribute(hwnd, 33, &cornerPref, sizeof(cornerPref));
#else
    Q_UNUSED(window);
#endif
}

} // namespace ct::ui
