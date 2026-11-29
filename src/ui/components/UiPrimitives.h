#pragma once

// Reusable standard desktop UI primitives and zero-churn dirty-checked updaters.
// Shared across tool panels, dialogs, and status displays so visual geometry
// and interaction feedback stay 100% uniform across the application.

#include <QString>
#include <QStringList>

class QFrame;
class QLayout;
class QAbstractButton;
class QLabel;
class QScrollArea;
class QTableWidget;
class QTableWidgetItem;
class QWidget;

namespace ct::ui {

void repolishWidget(QWidget *widget);

// Live geometry binding: panel padding and form spacing follow interface scale.
void bindStandardLayout(QLayout *layout, bool inset = true);
void styleStopButton(QAbstractButton *button);

void setTextIfChanged(QLabel *label, const QString &text);
void setEnabledIfChanged(QWidget *widget, bool enabled);
void setToolTipIfChanged(QWidget *widget, const QString &tip);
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

} // namespace ct::ui
