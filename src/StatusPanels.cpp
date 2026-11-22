#include "StatusPanels.h"

#include "Logging.h"
#include "AppSettings.h"
#include "IconManager.h"
#include "Theme.h"

#include <QDateTime>
#include <QPropertyAnimation>
#include <QFormLayout>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QSizePolicy>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QToolButton>
#include <QVBoxLayout>

namespace ct {
namespace {

QWidget *makeHeader(const QString &title, const QString &subtitle,
                    const QString &badge, QWidget *parent) {
    auto *header = new QWidget(parent);
    auto *row = new QHBoxLayout(header);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(8);
    auto *column = new QVBoxLayout;
    column->setSpacing(2);
    auto *titleLabel = new QLabel(title, header);
    titleLabel->setObjectName(QStringLiteral("PanelTitle"));
    auto *subtitleLabel = new QLabel(subtitle, header);
    subtitleLabel->setObjectName(QStringLiteral("PanelSubtitle"));
    subtitleLabel->setWordWrap(true);
    column->addWidget(titleLabel);
    column->addWidget(subtitleLabel);
    row->addLayout(column, 1);
    if (!badge.isEmpty()) {
        auto *badgeLabel = new QLabel(badge, header);
        badgeLabel->setObjectName(QStringLiteral("PanelBadge"));
        badgeLabel->setAlignment(Qt::AlignCenter);
        row->addWidget(badgeLabel, 0, Qt::AlignTop);
    }
    return header;
}

QWidget *makeSection(const QString &title, QWidget *content,
                     const QString &key, QWidget *parent) {
    auto *section = new QWidget(parent);
    section->setObjectName(QStringLiteral("PanelSection"));
    auto *layout = new QVBoxLayout(section);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(4);
    auto *header = new QToolButton(section);
    header->setObjectName(QStringLiteral("PanelSectionHeader"));
    header->setText(title);
    header->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    header->setCheckable(true);
    header->setChecked(AppSettings::instance().panelExpanded(key));
    header->setIcon(IconManager::instance().icon(
        header->isChecked() ? QStringLiteral("chevron_down")
                            : QStringLiteral("chevron_right"), 16));
    layout->addWidget(header);
    content->setParent(section);
    content->setVisible(header->isChecked());
    if (!header->isChecked()) content->setMaximumHeight(0);
    layout->addWidget(content, 1);
    auto *animation = new QPropertyAnimation(content, "maximumHeight", section);
    animation->setDuration(140);
    QObject::connect(header, &QToolButton::toggled, section,
            [header, content, animation, key](bool expanded) {
        animation->stop();
        content->setVisible(true);
        animation->setStartValue(content->height());
        animation->setEndValue(expanded ? content->sizeHint().height() : 0);
        animation->start();
        header->setIcon(IconManager::instance().icon(
            expanded ? QStringLiteral("chevron_down")
                     : QStringLiteral("chevron_right"), 16));
        AppSettings::instance().setPanelExpanded(key, expanded);
        AppSettings::instance().save();
    });
    QObject::connect(animation, &QPropertyAnimation::finished, section,
            [header, content]() {
        content->setVisible(header->isChecked());
        content->setMaximumHeight(QWIDGETSIZE_MAX);
    });
    QObject::connect(&theme::Events::instance(), &theme::Events::changed, section,
            [header](bool) {
        header->setIcon(IconManager::instance().icon(
            header->isChecked() ? QStringLiteral("chevron_down")
                                : QStringLiteral("chevron_right"), 16));
    });
    return section;
}

QLabel *makeNote(const QString &text, QWidget *parent) {
    auto *label = new QLabel(text, parent);
    label->setObjectName(QStringLiteral("PanelNote"));
    label->setWordWrap(true);
    return label;
}

QTableWidget *makeTable(const QStringList &headers, QWidget *parent) {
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
    table->verticalHeader()->setDefaultSectionSize(32);
    table->horizontalHeader()->setHighlightSections(false);
    table->horizontalHeader()->setFixedHeight(32);
    table->horizontalHeader()->setStretchLastSection(true);
    table->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    return table;
}

QTableWidgetItem *readOnlyItem(const QString &text) {
    auto *item = new QTableWidgetItem(text);
    item->setFlags(item->flags() & ~Qt::ItemIsEditable);
    return item;
}

QString nowText() {
    return QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
}

} // namespace

DeviceStatusPanel::DeviceStatusPanel(const QString &title,
                                     const QString &subtitle,
                                     const QStringList &fields,
                                     QWidget *parent)
    : QWidget(parent) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 10, 12, 10);
    layout->setSpacing(8);
    layout->addWidget(
        makeHeader(title, subtitle, QStringLiteral("演示 · 未接入"), this));

    auto *form = new QFormLayout;
    form->setContentsMargins(0, 0, 0, 0);
    form->setHorizontalSpacing(10);
    form->setVerticalSpacing(9);
    for (const auto &field : fields) {
        auto *name = new QLabel(field, this);
        name->setObjectName(QStringLiteral("PanelField"));
        name->setMinimumHeight(32);
        auto *value = new QLabel(QStringLiteral("—"), this);
        value->setObjectName(QStringLiteral("PanelValue"));
        value->setMinimumHeight(32);
        value->setTextInteractionFlags(Qt::TextSelectableByMouse);
        form->addRow(name, value);
        values_.append(value);
    }
    auto *parameters = new QWidget(this);
    parameters->setLayout(form);
    layout->addWidget(makeSection(QStringLiteral("设备参数"), parameters,
        title == QStringLiteral("射线源") ? QStringLiteral("source")
                                           : QStringLiteral("detector"), this));
    lastRefresh_ = makeNote(QStringLiteral("尚未刷新 · 只读占位"), this);
    layout->addWidget(lastRefresh_);
    layout->addWidget(makeNote(
        QStringLiteral("本面板不连接真实设备，不提供出束或探测器控制。"), this));
    layout->addStretch(1);
}

void DeviceStatusPanel::setFieldValue(int index, const QString &value) {
    if (index >= 0 && index < values_.size()) {
        values_[index]->setText(value);
    }
}

void DeviceStatusPanel::refresh() {
    if (lastRefresh_) {
        lastRefresh_->setText(
            QStringLiteral("最后刷新 %1 · 未接入设备后端").arg(nowText()));
    }
    ct::logging::info("panel", "设备面板刷新（演示占位，无真实设备后端）");
}

MotionStatusPanel::MotionStatusPanel(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 10, 12, 10);
    layout->setSpacing(8);
    layout->addWidget(makeHeader(
        QStringLiteral("运动控制"),
        QStringLiteral("轴状态与位置反馈"), QStringLiteral("演示 · 未接入"),
        this));

    axes_ = makeTable(
        {QStringLiteral("轴"), QStringLiteral("位置"), QStringLiteral("状态")},
        this);
    axes_->setRowCount(4);
    const QStringList axes = {QStringLiteral("X 平移"), QStringLiteral("Y 平移"),
                              QStringLiteral("Z 升降"), QStringLiteral("R 旋转")};
    for (int row = 0; row < axes.size(); ++row) {
        axes_->setItem(row, 0, readOnlyItem(axes[row]));
        axes_->setItem(row, 1, readOnlyItem(QStringLiteral("—")));
        axes_->setItem(row, 2, readOnlyItem(QStringLiteral("未接入")));
    }
    axes_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    axes_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    axes_->setMinimumHeight(150);
    layout->addWidget(makeSection(QStringLiteral("轴状态"), axes_,
                                  QStringLiteral("motion"), this), 1);
    lastRefresh_ = makeNote(QStringLiteral("尚未刷新 · 只读占位"), this);
    layout->addWidget(lastRefresh_);
    layout->addWidget(makeNote(
        QStringLiteral("不提供点动、回零或运动计划；真实控制由设备层负责。"),
        this));
}

void MotionStatusPanel::refresh() {
    if (lastRefresh_) {
        lastRefresh_->setText(
            QStringLiteral("最后刷新 %1 · 未接入运动控制器").arg(nowText()));
    }
    ct::logging::info("panel", "运动面板刷新（演示占位，无真实控制器）");
}

AlarmPanel::AlarmPanel(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(8, 6, 8, 6);
    layout->setSpacing(4);
    auto *header = new QWidget(this);
    auto *row = new QHBoxLayout(header);
    row->setContentsMargins(4, 0, 4, 0);
    row->setSpacing(8);
    auto *title = new QLabel(QStringLiteral("设备告警"), header);
    title->setObjectName(QStringLiteral("PanelTitle"));
    countLabel_ = new QLabel(QStringLiteral("0 条"), header);
    countLabel_->setObjectName(QStringLiteral("Secondary"));
    row->addWidget(title);
    row->addWidget(countLabel_);
    row->addStretch(1);
    layout->addWidget(header);

    table_ = makeTable(
        {QStringLiteral("时间"), QStringLiteral("级别"),
         QStringLiteral("代码"), QStringLiteral("消息")},
        this);
    table_->setRowCount(0);
    emptyLabel_ = new QLabel(
        QStringLiteral("无告警记录 · 设备告警未接入（演示占位）"), this);
    emptyLabel_->setObjectName(QStringLiteral("PanelNote"));
    emptyLabel_->setAlignment(Qt::AlignCenter);
    auto *records = new QWidget(this);
    auto *recordsLayout = new QVBoxLayout(records);
    recordsLayout->setContentsMargins(0, 0, 0, 0);
    recordsLayout->addWidget(table_, 1);
    recordsLayout->addWidget(emptyLabel_);
    layout->addWidget(makeSection(QStringLiteral("告警记录"), records,
                                  QStringLiteral("alarms"), this), 1);
}

void AlarmPanel::addAlarm(const QString &time, const QString &level,
                          const QString &code, const QString &message) {
    const int row = table_->rowCount();
    table_->insertRow(row);
    table_->setItem(row, 0, readOnlyItem(time));
    table_->setItem(row, 1, readOnlyItem(level));
    table_->setItem(row, 2, readOnlyItem(code));
    table_->setItem(row, 3, readOnlyItem(message));
    emptyLabel_->hide();
    countLabel_->setText(QStringLiteral("%1 条").arg(table_->rowCount()));
}

void AlarmPanel::clearAlarms() {
    table_->setRowCount(0);
    emptyLabel_->show();
    countLabel_->setText(QStringLiteral("0 条"));
}

TaskQueuePanel::TaskQueuePanel(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("StatusPanel"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(8, 6, 8, 6);
    layout->setSpacing(4);

    auto *header = new QWidget(this);
    auto *row = new QHBoxLayout(header);
    row->setContentsMargins(4, 0, 4, 0);
    row->setSpacing(8);
    auto *title = new QLabel(QStringLiteral("任务队列"), header);
    title->setObjectName(QStringLiteral("PanelTitle"));
    auto *badge = new QLabel(QStringLiteral("演示数据"), header);
    badge->setObjectName(QStringLiteral("PanelBadge"));
    auto *note = new QLabel(
        QStringLiteral("静态占位，不驱动采集或作业状态"), header);
    note->setObjectName(QStringLiteral("PanelNote"));
    row->addWidget(title);
    row->addWidget(badge);
    row->addWidget(note);
    row->addStretch(1);
    layout->addWidget(header);

    table_ = makeTable(
        {QStringLiteral("任务 ID"), QStringLiteral("工件"),
         QStringLiteral("状态"), QStringLiteral("更新时间")},
        this);
    const QList<QStringList> rows = {
        {QStringLiteral("DEMO-001"), QStringLiteral("工件 A"),
         QStringLiteral("已完成"), QStringLiteral("—")},
        {QStringLiteral("DEMO-002"), QStringLiteral("工件 B"),
         QStringLiteral("待处理"), QStringLiteral("—")},
        {QStringLiteral("DEMO-003"), QStringLiteral("工件 C"),
         QStringLiteral("排队中"), QStringLiteral("—")}};
    table_->setRowCount(rows.size());
    for (int rowIndex = 0; rowIndex < rows.size(); ++rowIndex) {
        for (int column = 0; column < rows[rowIndex].size(); ++column) {
            table_->setItem(rowIndex, column,
                            readOnlyItem(rows[rowIndex][column]));
        }
    }
    table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    layout->addWidget(makeSection(QStringLiteral("任务列表"), table_,
                                  QStringLiteral("tasks"), this), 1);
}

} // namespace ct
