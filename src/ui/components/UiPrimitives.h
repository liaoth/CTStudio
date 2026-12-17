#pragma once

// Reusable standard desktop UI primitives and zero-churn dirty-checked updaters.
// Shared across tool panels, dialogs, and status displays so visual geometry
// and interaction feedback stay 100% uniform across the application.

#include <QColor>
#include <QObject>
#include <QPushButton>
#include <QString>
#include <QStringList>

#include <functional>

class QFrame;
class QLayout;
class QAbstractButton;
class QLabel;
class QScrollArea;
class QTableWidget;
class QTableWidgetItem;
class QVariantAnimation;
class QWidget;

namespace ct::ui {

void repolishWidget(QWidget *widget);

// Live geometry binding: panel padding and form spacing follow interface scale.
void bindStandardLayout(QLayout *layout, bool inset = true);
void styleStopButton(QAbstractButton *button);

void setTextIfChanged(QLabel *label, const QString &text);
void setTextIfChanged(QAbstractButton *button, const QString &text);
void setEnabledIfChanged(QWidget *widget, bool enabled);
void setToolTipIfChanged(QWidget *widget, const QString &tip);
void setPropertyIfChanged(QWidget *widget, const char *name, const QString &value);
void setCellTextIfChanged(QTableWidget *table, int row, int col, const QString &text);

// Standard tool-panel header row: status LED + title + subtitle + state badge.
QWidget *buildPanelHeader(const QString &title,
                          const QString &subtitle,
                          QLabel **outLed,
                          QLabel **outBadge,
                          QWidget *parent = nullptr);

// Frameless vertical scroll container for dense side dock panels.
QScrollArea *wrapScrollableBody(QWidget *content, QWidget *parent = nullptr);

// Uniform VS 2026 read-only table (row selection, no grid clutter, 26px rows).
QTableWidget *createStandardTable(const QStringList &headers, QWidget *parent = nullptr);

// Read-only QTableWidgetItem helper.
QTableWidgetItem *makeReadOnlyItem(const QString &text);

// 1px subtle horizontal divider line styled via PanelRowDivider.
QFrame *createDividerLine(QWidget *parent = nullptr);

// Smooth state transition driver (80/120 ms OutCubic; snaps immediately when reducedMotion is on).
class SmoothTransitionHelper final : public QObject {
    Q_OBJECT
public:
    explicit SmoothTransitionHelper(QObject *parent = nullptr);

    void setValue(double value) noexcept { current_ = value; }
    void animateTo(double target, bool normalDuration, std::function<void(double)> onChanged);
    double value() const noexcept { return current_; }
    bool isRunning() const;

private:
    QVariantAnimation *anim_ = nullptr;
    double current_ = 0.0;
    std::function<void(double)> onChanged_;
};

// Reusable color swatch + monospace hex button with smooth 80 ms hover transition and 8-state rendering.
class ColorSwatchButton final : public QPushButton {
    Q_OBJECT
public:
    explicit ColorSwatchButton(QWidget *parent = nullptr);

    void setColorHex(const QString &hex);
    QString colorHex() const;
    QSize sizeHint() const override;

protected:
    void enterEvent(QEnterEvent *event) override;
    void leaveEvent(QEvent *event) override;
    void paintEvent(QPaintEvent *event) override;

private:
    QString hex_ = QStringLiteral("#3CE1FF");
    QColor color_{QStringLiteral("#3CE1FF")};
    SmoothTransitionHelper *hoverAnim_ = nullptr;
};

} // namespace ct::ui
