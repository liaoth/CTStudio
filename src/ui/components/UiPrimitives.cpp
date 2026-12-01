#include "ui/components/UiPrimitives.h"

#include "ui/theme/ThemeManager.h"
#include "ui/theme/IconManager.h"
#include <QAbstractButton>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QScrollArea>
#include <QStyle>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QVBoxLayout>
#include <QWidget>

namespace ct::ui {

void bindStandardLayout(QLayout *layout, bool inset) {
    const auto update = [layout, inset]() {
        const auto m = theme::metrics();
        const int pad = inset ? m.panelPadding : 0;
        layout->setContentsMargins(pad, pad, pad, pad);
        layout->setSpacing(m.formGap);
        if (auto *form = qobject_cast<QFormLayout *>(layout)) {
            form->setRowWrapPolicy(QFormLayout::WrapLongRows);
            form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
            form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        }
    };
    update();
    QObject::connect(&theme::Events::instance(), &theme::Events::changed, layout, update);
}

void styleStopButton(QAbstractButton *button) {
    button->setProperty("variant", QStringLiteral("stop"));
    IconManager::instance().bind(button, QStringLiteral("stop"), 16);
}

void repolishWidget(QWidget *widget) {
    if (widget && widget->style()) {
        widget->style()->unpolish(widget);
        widget->style()->polish(widget);
        widget->update();
    }
}

void setTextIfChanged(QLabel *label, const QString &text) {
    if (label && label->text() != text) {
        label->setText(text);
    }
}

void setEnabledIfChanged(QWidget *widget, bool enabled) {
    if (widget && widget->isEnabled() != enabled) {
        widget->setEnabled(enabled);
    }
}

void setToolTipIfChanged(QWidget *widget, const QString &tip) {
    if (widget && widget->toolTip() != tip) {
        widget->setToolTip(tip);
    }
}

void setCellTextIfChanged(QTableWidget *table, int row, int col, const QString &text) {
    if (!table) return;
    if (auto *existing = table->item(row, col)) {
        if (existing->text() != text) {
            existing->setText(text);
            existing->setToolTip(text);
        }
    } else {
        table->setItem(row, col, makeReadOnlyItem(text));
    }
}

QWidget *buildPanelHeader(const QString &title,
                          const QString &subtitle,
                          QLabel **outLed,
                          QLabel **outBadge,
                          QWidget *parent) {
    auto *header = new QWidget(parent);
    auto *row = new QHBoxLayout(header);
    row->setContentsMargins(0, 0, 0, 2);
    row->setSpacing(8);

    auto *col = new QVBoxLayout;
    col->setSpacing(2);
    auto *titleRow = new QHBoxLayout;
    titleRow->setContentsMargins(0, 0, 0, 0);
    titleRow->setSpacing(6);

    auto *led = new QLabel(header);
    led->setObjectName(QStringLiteral("StatusLed"));
    led->setProperty("status", QStringLiteral("ready"));

    auto *titleLbl = new QLabel(title, header);
    titleLbl->setObjectName(QStringLiteral("PanelTitle"));

    titleRow->addWidget(led, 0, Qt::AlignVCenter);
    titleRow->addWidget(titleLbl, 0, Qt::AlignVCenter);
    titleRow->addStretch(1);

    col->addLayout(titleRow);
    if (!subtitle.isEmpty()) {
        auto *subLbl = new QLabel(subtitle, header);
        subLbl->setObjectName(QStringLiteral("PanelSubtitle"));
        subLbl->setWordWrap(true);
        col->addWidget(subLbl);
    }
    row->addLayout(col, 1);

    auto *badge = new QLabel(QStringLiteral("模拟"), header);
    badge->setObjectName(QStringLiteral("PanelBadge"));
    badge->setAlignment(Qt::AlignCenter);
    row->addWidget(badge, 0, subtitle.isEmpty() ? Qt::AlignVCenter : Qt::AlignTop);

    if (outLed) *outLed = led;
    if (outBadge) *outBadge = badge;
    return header;
}

QScrollArea *wrapScrollableBody(QWidget *content, QWidget *parent) {
    auto *scroll = new QScrollArea(parent);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scroll->setWidget(content);
    return scroll;
}

QTableWidget *createStandardTable(const QStringList &headers, QWidget *parent) {
    auto *table = new QTableWidget(parent);
    table->setColumnCount(headers.size());
    table->setHorizontalHeaderLabels(headers);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setAlternatingRowColors(true);
    table->setShowGrid(false);
    table->setWordWrap(false);
    table->setTextElideMode(Qt::ElideRight);
    table->verticalHeader()->setVisible(false);
    const auto updateMetrics = [table]() {
        const auto m = theme::metrics();
        table->verticalHeader()->setMinimumSectionSize(m.tableRowHeight);
        table->verticalHeader()->setDefaultSectionSize(m.tableRowHeight);
        table->horizontalHeader()->setFixedHeight(m.tableRowHeight);
    };
    updateMetrics();
    QObject::connect(&theme::Events::instance(), &theme::Events::changed, table, updateMetrics);
    table->horizontalHeader()->setHighlightSections(false);

    table->horizontalHeader()->setStretchLastSection(true);
    table->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    return table;
}

QTableWidgetItem *makeReadOnlyItem(const QString &text) {
    auto *item = new QTableWidgetItem(text);
    item->setFlags(item->flags() & ~Qt::ItemIsEditable);
    item->setToolTip(text);
    return item;
}

QFrame *createDividerLine(QWidget *parent) {
    auto *line = new QFrame(parent);
    line->setObjectName(QStringLiteral("PanelRowDivider"));
    line->setFrameShape(QFrame::HLine);
    return line;
}

} // namespace ct::ui
