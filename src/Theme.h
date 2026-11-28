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
    int bodyPoint = 11;
    int secondaryPoint = 10;
    int titlePoint = 12;
};

struct Metrics {
    int titleBarHeight = 36;
    int ribbonTabHeight = 27;
    int titleButtonWidth = 35;
    int titleControlHeight = 28;
    int imageToolbarHeight = 35;
    int imageButtonSize = 28;
    int imageStatusHeight = 26;
    int controlRadius = 6;
    int panelRadius = 8;
    int tabRadius = 6;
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

// Native title bar and border matching the current theme.
void applyNativeDarkFrame(QWidget *window);

} // namespace ct::theme
