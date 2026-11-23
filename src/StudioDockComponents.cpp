#include "StudioDockComponents.h"

#include "Theme.h"
#include "IconManager.h"

#include <DockAreaWidget.h>
#include <DockOverlay.h>
#include <DockWidget.h>

#include <QAbstractButton>
#include <QBoxLayout>
#include <QContextMenuEvent>
#include <QEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QLabel>
#include <QSpacerItem>
#include <QSignalBlocker>
#include <QStyle>
#include <QToolButton>
#include <QVariantAnimation>

namespace ct {

StudioDockManager::StudioDockManager(QWidget *parent)
    : ads::CDockManager(parent) {}

ads::CDockOverlay *StudioDockManager::areaOverlay() const {
    return dockAreaOverlay();
}

StudioDockWidgetTab::StudioDockWidgetTab(ads::CDockWidget *dockWidget)
    : ads::CDockWidgetTab(dockWidget) {
    focusAnimation_ = new QVariantAnimation(this);
    focusAnimation_->setDuration(140);
    connect(focusAnimation_, &QVariantAnimation::valueChanged, this,
            [this](const QVariant &value) {
                focusAlpha_ = value.toReal();
                update();
            });
    pinButton_ = new QToolButton(this);
    pinButton_->setObjectName(QStringLiteral("imageTabPinButton"));
    pinButton_->setCheckable(true);
    pinButton_->setAutoRaise(true);
    pinButton_->setFocusPolicy(Qt::NoFocus);
    pinButton_->setCursor(Qt::PointingHandCursor);
    pinButton_->setFixedSize(18, 18);
    pinButton_->setIconSize(QSize(14, 14));
    pinButton_->setIcon(IconManager::instance().icon(QStringLiteral("pin_16_regular.svg"), 14));
    pinButton_->setToolTip(QStringLiteral("固定标签（置顶）"));
    pinButton_->hide();

    if (auto *buttonLayout = qobject_cast<QBoxLayout *>(layout())) {
        buttonLayout->setContentsMargins(4, 0, 3, 0);
        auto *closeButton =
            findChild<QAbstractButton *>(QStringLiteral("tabCloseButton"));
        const int closeIndex =
            closeButton ? buttonLayout->indexOf(closeButton) : -1;
        if (closeIndex >= 0) {
            buttonLayout->insertWidget(closeIndex, pinButton_);
            if (closeIndex > 0) {
                if (auto *gap = buttonLayout->itemAt(closeIndex - 1)->spacerItem()) {
                    gap->changeSize(2, 0);
                }
            }
            if (auto *gap = buttonLayout->itemAt(buttonLayout->count() - 1)->spacerItem()) {
                gap->changeSize(0, 0);
            }
        } else {
            buttonLayout->addWidget(pinButton_);
        }
    }
    if (auto *label = findChild<QLabel *>(QStringLiteral("dockWidgetTabLabel"))) {
        label->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
    }

    connect(pinButton_, &QToolButton::toggled, this, [this](bool checked) {
        if (!imageDock_) {
            setPinnedState(false);
            return;
        }
        bool actual = checked;
        if (pinHandler_) {
            actual = pinHandler_(imageId(), checked);
        }
        setPinnedState(actual);
    });
    connect(&theme::Events::instance(), &theme::Events::changed, this,
            [this](bool) { updatePinAppearance(); });
}

void StudioDockWidgetTab::setImageDock(bool imageDock) {
    imageDock_ = imageDock;
    setProperty("imageTab", imageDock_);
    pinButton_->setVisible(imageDock_ && !pinned_);
    if (!imageDock_) {
        setPinnedState(false);
    }
    updatePinAppearance();
}

void StudioDockWidgetTab::setPinnedState(bool pinned) {
    pinned_ = pinned;
    {
        const QSignalBlocker blocker(pinButton_);
        pinButton_->setChecked(pinned_);
    }
    pinButton_->setVisible(imageDock_);
    updatePinAppearance();
    setProperty("pinned", pinned_);
    if (style()) {
        style()->unpolish(this);
        style()->polish(this);
    }
    update();
}

void StudioDockWidgetTab::setPinHandler(
    std::function<bool(const QString &, bool)> handler) {
    pinHandler_ = std::move(handler);
}

void StudioDockWidgetTab::setContextMenuBuilder(
    std::function<void(QMenu *, const QString &)> builder) {
    menuBuilder_ = std::move(builder);
}

void StudioDockWidgetTab::setDoubleClickHandler(std::function<void()> handler) {
    doubleClickHandler_ = std::move(handler);
}

void StudioDockWidgetTab::setDragFinishedHandler(std::function<void()> handler) {
    dragFinishedHandler_ = std::move(handler);
}

bool StudioDockWidgetTab::event(QEvent *event) {
    const bool handled = ads::CDockWidgetTab::event(event);
    if (event->type() == QEvent::DynamicPropertyChange && imageDock_) {
        auto *change = static_cast<QDynamicPropertyChangeEvent *>(event);
        if (change->propertyName() == "focused") {
            focusAnimation_->stop();
            if (dragState() != ads::DraggingInactive) {
                focusAlpha_ = property("focused").toBool() ? 1.0 : 0.0;
                update();
            } else {
                focusAnimation_->setStartValue(focusAlpha_);
                focusAnimation_->setEndValue(property("focused").toBool() ? 1.0 : 0.0);
                focusAnimation_->start();
            }
        }
    }
    return handled;
}

void StudioDockWidgetTab::paintEvent(QPaintEvent *event) {
    ads::CDockWidgetTab::paintEvent(event);
    if (!imageDock_ || focusAlpha_ <= 0.0) return;
    QColor accent = theme::tokens().accent;
    accent.setAlphaF(focusAlpha_);
    QPainter painter(this);
    painter.fillRect(QRect(0, height() - 3, width(), 3), accent);
}

void StudioDockWidgetTab::mouseDoubleClickEvent(QMouseEvent *event) {
    if (imageDock_ && event->button() == Qt::LeftButton && doubleClickHandler_) {
        doubleClickHandler_();
        event->accept();
        return;
    }
    ads::CDockWidgetTab::mouseDoubleClickEvent(event);
}

void StudioDockWidgetTab::mouseReleaseEvent(QMouseEvent *event) {
    ads::CDockWidgetTab::mouseReleaseEvent(event);
    if (imageDock_ && event->button() == Qt::LeftButton && dragFinishedHandler_) {
        dragFinishedHandler_();
    }
}

QMenu *StudioDockWidgetTab::buildContextMenu(QMenu *menu) {
    QMenu *target = menu ? menu : new QMenu(this);
    if (imageDock_ && menuBuilder_) {
        menuBuilder_(target, imageId());
        return target;
    }
    return ads::CDockWidgetTab::buildContextMenu(target);
}

void StudioDockWidgetTab::contextMenuEvent(QContextMenuEvent *event) {
    if (dragState() == ads::DraggingFloatingWidget) {
        event->ignore();
        return;
    }
    event->accept();
    QMenu menu(this);
    buildContextMenu(&menu);
    menu.exec(event->globalPos());
}

QString StudioDockWidgetTab::imageId() const {
    return dockWidget() ? dockWidget()->objectName() : QString();
}

void StudioDockWidgetTab::updatePinAppearance() {
    if (!pinButton_) {
        return;
    }
    pinButton_->setIcon(IconManager::instance().icon(
        pinned_ ? QStringLiteral("pin_16_filled.svg")
                : QStringLiteral("pin_16_regular.svg"), 14,
        pinButton_->devicePixelRatioF()));
    pinButton_->setToolTip(pinned_ ? QStringLiteral("取消固定标签")
                                   : QStringLiteral("固定标签（置顶）"));
    pinButton_->setProperty("pinned", pinned_);
    pinButton_->style()->unpolish(pinButton_);
    pinButton_->style()->polish(pinButton_);
}

ads::CDockWidgetTab *StudioDockComponentsFactory::createDockWidgetTab(
    ads::CDockWidget *dockWidget) const {
    return new StudioDockWidgetTab(dockWidget);
}

} // namespace ct
