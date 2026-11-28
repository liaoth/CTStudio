#pragma once

#include <QByteArray>
#include <QColor>
#include <QObject>
#include <QString>

class QApplication;
class QColor;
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
    int bodyPoint = 9;
    int secondaryPoint = 8;
    int titlePoint = 10;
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
    int panelRadius = 0;
    int tabRadius = 4;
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
};

const Tokens &tokens();
const Tokens &tokens(bool dark);
Metrics metrics();
const VisualPalette &visualPalette();

class Events final : public QObject {
    Q_OBJECT
public:
    static Events &instance();
signals:
    void changed(bool dark);
};

bool isDark();
int mode();
void setMode(int mode);
void applyAppearance(int mode);
void refreshAppearance();
void reapplyPalette();

QString styleSheet();
QString dockStyleSheet();
QString ribbonStyleSheet();
QByteArray ribbonPaletteJson();
void apply(QApplication &application);

// Native Windows 11 DWM title bar, border, and corner styling matching VS 2026.
void applyNativeDarkFrame(QWidget *window);

} // namespace ct::theme
