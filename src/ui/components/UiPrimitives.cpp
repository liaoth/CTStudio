#include "ui/components/UiPrimitives.h"

#include "ui/theme/IconManager.h"
#include "ui/theme/ThemeManager.h"
#include <QAbstractButton>
#include <QCoreApplication>
#include <QEasingCurve>
#include <QEnterEvent>
#include <QFont>
#include <QFontMetrics>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QPaintEvent>
#include <QPainter>
#include <QScrollArea>
#include <QStyle>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QVBoxLayout>
#include <QVariantAnimation>
#include <QWidget>

#include <algorithm>
#include <cmath>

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
    IconManager::instance().bind(button, QStringLiteral("error_circle"), 16);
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

void setTextIfChanged(QAbstractButton *button, const QString &text) {
    if (button && button->text() != text) {
        button->setText(text);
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

void setPropertyIfChanged(QWidget *widget, const char *name, const QString &value) {
    if (!widget || !name) return;
    if (widget->property(name).toString() != value) {
        widget->setProperty(name, value);
        repolishWidget(widget);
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

    auto *badge = new QLabel(QCoreApplication::translate("CtStudio", "SIM"), header);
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

namespace {
QColor blendColors(const QColor &a, const QColor &b, double t) {
    const double clamped = std::clamp(t, 0.0, 1.0);
    return QColor::fromRgbF(
        a.redF() + (b.redF() - a.redF()) * clamped,
        a.greenF() + (b.greenF() - a.greenF()) * clamped,
        a.blueF() + (b.blueF() - a.blueF()) * clamped,
        a.alphaF() + (b.alphaF() - a.alphaF()) * clamped);
}
} // namespace

SmoothTransitionHelper::SmoothTransitionHelper(QObject *parent)
    : QObject(parent), anim_(new QVariantAnimation(this)) {
    anim_->setEasingCurve(QEasingCurve::OutCubic);
    connect(anim_, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
        current_ = v.toDouble();
        if (onChanged_) onChanged_(current_);
    });
}

void SmoothTransitionHelper::animateTo(double target, bool normalDuration,
                                       std::function<void(double)> onChanged) {
    onChanged_ = std::move(onChanged);
    const int dur = ThemeManager::instance().motionDurationMs(normalDuration);
    if (dur <= 0 || std::abs(target - current_) < 1e-4) {
        anim_->stop();
        current_ = target;
        if (onChanged_) onChanged_(current_);
        return;
    }
    anim_->stop();
    anim_->setStartValue(current_);
    anim_->setEndValue(target);
    anim_->setDuration(dur);
    anim_->start();
}

bool SmoothTransitionHelper::isRunning() const {
    return anim_ && anim_->state() == QAbstractAnimation::Running;
}

ColorSwatchButton::ColorSwatchButton(QWidget *parent)
    : QPushButton(parent), hoverAnim_(new SmoothTransitionHelper(this)) {
    setObjectName(QStringLiteral("ColorSwatchButton"));
    setCursor(Qt::PointingHandCursor);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    setColorHex(hex_);
}

void ColorSwatchButton::setColorHex(const QString &hex) {
    const QColor c(hex);
    hex_ = c.isValid() ? c.name().toUpper() : QStringLiteral("#3CE1FF");
    color_ = QColor(hex_);
    setProperty("colorHex", hex_);
    setText(hex_);
    update();
}

QString ColorSwatchButton::colorHex() const {
    return hex_;
}

QSize ColorSwatchButton::sizeHint() const {
    const auto m = theme::metrics();
    return QSize(qMax(120, m.controlHeight * 3 + 32), m.controlHeight);
}

void ColorSwatchButton::enterEvent(QEnterEvent *event) {
    QPushButton::enterEvent(event);
    if (isEnabled() && hoverAnim_) {
        hoverAnim_->animateTo(1.0, false, [this](double) { update(); });
    }
}

void ColorSwatchButton::leaveEvent(QEvent *event) {
    QPushButton::leaveEvent(event);
    if (hoverAnim_) {
        hoverAnim_->animateTo(0.0, false, [this](double) { update(); });
    }
}

void ColorSwatchButton::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const auto &tok = theme::tokens();
    const auto &pal = theme::visualPalette();
    const bool disabled = !isEnabled();
    const bool pressed = isDown();
    const bool focused = hasFocus();
    const bool error = property("validationState").toString() == QStringLiteral("error");
    const bool readOnly = property("readOnly").toBool();
    const bool checked = isChecked();
    const double hoverT = (!disabled && !pressed && hoverAnim_) ? hoverAnim_->value() : (underMouse() && !disabled ? 1.0 : 0.0);

    QColor bg = pal.panel;
    if (disabled) bg = tok.background;
    else if (readOnly) bg = pal.chrome;
    else if (error) bg = tok.stopBackground;
    else if (pressed) bg = pal.pressed;
    else if (checked) bg = tok.action;
    else bg = blendColors(pal.command, pal.hover, hoverT);

    QColor border = tok.border;
    Qt::PenStyle penStyle = Qt::SolidLine;
    if (disabled) border = pal.divider;
    else if (error) border = tok.danger;
    else if (focused) { border = tok.focus; penStyle = Qt::DashLine; }
    else if (checked) border = tok.accent;
    else if (pressed || hoverT > 0.1) border = tok.accent;

    const qreal radius = static_cast<qreal>(theme::metrics().controlRadius);
    const QRectF frame = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    p.setPen(QPen(border, 1.0, penStyle));
    p.setBrush(bg);
    p.drawRoundedRect(frame, radius, radius);

    const qreal pad = 6.0;
    const qreal chipSize = std::max(10.0, frame.height() - 10.0);
    const QRectF chipRect(frame.left() + pad, frame.center().y() - chipSize * 0.5,
                          chipSize, chipSize);
    p.setPen(QPen(disabled ? tok.disabledText : tok.border, 1.0));
    p.setBrush(disabled ? color_.darker(150) : color_);
    p.drawRoundedRect(chipRect, 2.5, 2.5);

    QFont mono(QStringLiteral("Cascadia Mono"));
    mono.setFamilies({QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas")});
    mono.setPointSize(qMax(8, tok.secondaryPoint));
    p.setFont(mono);
    p.setPen(disabled ? tok.disabledText : (checked ? tok.actionText : tok.text));
    const QRectF textRect(chipRect.right() + 7.0, frame.top(),
                          std::max(10.0, frame.right() - chipRect.right() - 10.0),
                          frame.height());
    p.drawText(textRect, Qt::AlignLeft | Qt::AlignVCenter, hex_);
}

} // namespace ct::ui
