#include "WorkbenchShellImpl.h"

#include <QMouseEvent>

namespace workbench {
namespace {

class StatusPillClickFilter final : public QObject {
public:
    StatusPillClickFilter(std::function<void()> cb, QObject *parent)
        : QObject(parent), callback_(std::move(cb)) {}

    void setCallback(std::function<void()> cb) { callback_ = std::move(cb); }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (event && event->type() == QEvent::MouseButtonRelease) {
            auto *me = static_cast<QMouseEvent *>(event);
            if (me->button() == Qt::LeftButton && callback_) {
                callback_();
                return true;
            }
        }
        return QObject::eventFilter(watched, event);
    }

private:
    std::function<void()> callback_;
};

} // namespace

void WorkbenchShell::addStatusPill(const QString &id, bool permanent, bool withDot) {
    if (id.isEmpty() || d_->statusPills.contains(id)) return;
    auto *status = d_->window ? d_->window->statusBar() : nullptr;
    if (!status) return;
    auto *pill = new QFrame(status);
    pill->setObjectName(QStringLiteral("WorkbenchStatusPill"));
    auto *lay = new QHBoxLayout(pill);
    lay->setContentsMargins(7, 0, 7, 0);
    lay->setSpacing(5);
    QLabel *dot = nullptr;
    if (withDot) {
        dot = new QLabel(pill);
        dot->setObjectName(QStringLiteral("WorkbenchStatusDot"));
        dot->setProperty("statusState", QStringLiteral("idle"));
        lay->addWidget(dot);
    }
    auto *label = new QLabel(pill);
    label->setObjectName(QStringLiteral("WorkbenchStatus_%1").arg(id));
    lay->addWidget(label);
    if (permanent) {
        status->addPermanentWidget(pill);
    } else if (d_->statusFields.contains(QStringLiteral("message"))) {
        // Keep module-added left pills on the bottom-left before the stretching status message.
        status->insertWidget(d_->leftStatusPillCount, pill, 0);
        ++d_->leftStatusPillCount;
    } else {
        status->addWidget(pill, 0);
        ++d_->leftStatusPillCount;
    }
    d_->statusPills.insert(id, {pill, dot, label, nullptr});
    d_->statusFields.insert(id, label);
}

void WorkbenchShell::setStatusPillClickHandler(const QString &id,
                                               std::function<void()> onClick) {
    if (!d_->statusPills.contains(id)) return;
    auto &pill = d_->statusPills[id];
    if (!pill.container) return;
    if (!onClick) {
        if (pill.clickFilter) {
            pill.container->removeEventFilter(pill.clickFilter);
            if (pill.label) pill.label->removeEventFilter(pill.clickFilter);
            if (pill.dot) pill.dot->removeEventFilter(pill.clickFilter);
            delete pill.clickFilter;
            pill.clickFilter = nullptr;
        }
        pill.container->unsetCursor();
        pill.container->setProperty("clickable", false);
        pill.container->style()->unpolish(pill.container);
        pill.container->style()->polish(pill.container);
        return;
    }
    if (auto *existing = dynamic_cast<StatusPillClickFilter *>(pill.clickFilter)) {
        existing->setCallback(std::move(onClick));
    } else {
        auto *filter = new StatusPillClickFilter(std::move(onClick), pill.container);
        pill.container->installEventFilter(filter);
        if (pill.label) pill.label->installEventFilter(filter);
        if (pill.dot) pill.dot->installEventFilter(filter);
        pill.clickFilter = filter;
    }
    pill.container->setCursor(Qt::PointingHandCursor);
    pill.container->setProperty("clickable", true);
    pill.container->style()->unpolish(pill.container);
    pill.container->style()->polish(pill.container);
}

void WorkbenchShell::setStatusField(const QString &id, const QString &text) {
    auto *label = d_->statusFields.value(id, nullptr);
    if (!label) return;
    if (label->text() == text) return;
    label->setText(text);
    if (d_->statusPills.contains(id)) {
        auto &pill = d_->statusPills[id];
        if (pill.container) pill.container->setToolTip(text);
    }
    label->setToolTip(text);
}

void WorkbenchShell::setStatusFieldRich(const QString &id, const QString &text,
                                        const QString &tooltip,
                                        const QString &statusState) {
    auto *label = d_->statusFields.value(id, nullptr);
    if (!label) return;
    const QString tip = tooltip.isEmpty() ? text : tooltip;
    if (label->text() != text) label->setText(text);
    if (label->toolTip() != tip) label->setToolTip(tip);
    if (d_->statusPills.contains(id)) {
        auto &pill = d_->statusPills[id];
        if (pill.container && pill.container->toolTip() != tip) {
            pill.container->setToolTip(tip);
        }
        if (pill.container && !statusState.isEmpty() &&
            pill.container->property("statusState").toString() != statusState) {
            pill.container->setProperty("statusState", statusState);
            pill.container->style()->unpolish(pill.container);
            pill.container->style()->polish(pill.container);
        }
        if (pill.dot && !statusState.isEmpty() &&
            pill.dot->property("statusState").toString() != statusState) {
            pill.dot->setProperty("statusState", statusState);
            pill.dot->style()->unpolish(pill.dot);
            pill.dot->style()->polish(pill.dot);
        }
    }
}

void WorkbenchShell::setStatusFieldVisible(const QString &id, bool visible) {
    if (d_->statusPills.contains(id)) {
        if (auto *c = d_->statusPills[id].container) c->setVisible(visible);
        return;
    }
    if (auto *label = d_->statusFields.value(id, nullptr)) {
        label->setVisible(visible);
    }
}

quint64 WorkbenchShell::beginTask(const QString &title, int initialPercent,
                                  TaskCancelCallback onCancel) {
    const quint64 id = ++d_->nextTaskId;
    d_->activeTasks.append({id, title, QString(), initialPercent, std::move(onCancel), false});
    refreshProgressUi();
    return id;
}

void WorkbenchShell::updateTask(quint64 taskId, int percent, const QString &detail) {
    for (auto &t : d_->activeTasks) {
        if (t.id == taskId) {
            t.percent = percent;
            if (!detail.isEmpty()) t.detail = detail;
            refreshProgressUi();
            return;
        }
    }
}

void WorkbenchShell::finishTask(quint64 taskId) {
    for (int i = 0; i < d_->activeTasks.size(); ++i) {
        if (d_->activeTasks[i].id == taskId) {
            d_->activeTasks.removeAt(i);
            refreshProgressUi();
            return;
        }
    }
}

bool WorkbenchShell::cancelTask(quint64 taskId) {
    for (int i = 0; i < d_->activeTasks.size(); ++i) {
        if (d_->activeTasks[i].id == taskId) {
            if (d_->activeTasks[i].canceling) return false;
            auto cb = d_->activeTasks[i].onCancel;
            if (cb) {
                d_->activeTasks[i].canceling = true;
                d_->activeTasks[i].detail = tr("Canceling...");
                refreshProgressUi();
                cb();
                return true;
            }
            return false;
        }
    }
    return false;
}

int WorkbenchShell::activeTaskCount() const {
    return d_->activeTasks.size();
}

void WorkbenchShell::refreshProgressUi() {
    if (!d_->progressCapsule) return;
    if (d_->activeTasks.isEmpty()) {
        d_->progressCapsule->setVisible(false);
        if (d_->progressPopup) {
            d_->progressPopup->close();
        }
        return;
    }
    const auto &primary = d_->activeTasks.first();
    const QString label = primary.detail.isEmpty()
                              ? primary.title
                              : QStringLiteral("%1 · %2").arg(primary.title, primary.detail);
    d_->progressTitle->setText(
        d_->progressTitle->fontMetrics().elidedText(label, Qt::ElideRight, 176));
    if (primary.percent < 0) {
        d_->progressBar->setRange(0, 0);
        d_->progressPercent->setText(QStringLiteral("…"));
    } else {
        d_->progressBar->setRange(0, 100);
        d_->progressBar->setValue(qBound(0, primary.percent, 100));
        d_->progressPercent->setText(QStringLiteral("%1%").arg(qBound(0, primary.percent, 100)));
    }
    d_->progressCancel->setVisible(static_cast<bool>(primary.onCancel));
    d_->progressCancel->setEnabled(!primary.canceling);
    if (d_->activeTasks.size() > 1) {
        d_->progressCount->setText(QStringLiteral("+%1").arg(d_->activeTasks.size() - 1));
        d_->progressCount->setVisible(true);
    } else {
        d_->progressCount->setVisible(false);
    }
    d_->progressCapsule->setVisible(true);

    // Update visible task popup IN-PLACE instead of destroying & recreating on every progress tick
    if (d_->progressPopup && d_->progressPopup->isVisible() && d_->progressPopupListLayout) {
        if (d_->progressPopupHeader) {
            d_->progressPopupHeader->setText(
                tr("Running tasks (%1)").arg(d_->activeTasks.size()));
        }
        while (auto *item = d_->progressPopupListLayout->takeAt(0)) {
            if (auto *w = item->widget()) w->deleteLater();
            delete item;
        }
        for (const auto &task : d_->activeTasks) {
            auto *rowWidget = new QWidget(d_->progressPopupList);
            auto *row = new QHBoxLayout(rowWidget);
            row->setContentsMargins(0, 0, 0, 0);
            row->setSpacing(6);
            const QString title = task.detail.isEmpty()
                                      ? task.title
                                      : QStringLiteral("%1 · %2").arg(task.title, task.detail);
            auto *lbl = new QLabel(title, rowWidget);
            lbl->setObjectName(QStringLiteral("WorkbenchProgressTitle"));
            auto *bar = new QProgressBar(rowWidget);
            bar->setObjectName(QStringLiteral("WorkbenchProgressBar"));
            bar->setTextVisible(false);
            bar->setFixedWidth(96);
            if (task.percent < 0) {
                bar->setRange(0, 0);
            } else {
                bar->setRange(0, 100);
                bar->setValue(qBound(0, task.percent, 100));
            }
            auto *pct = new QLabel(task.percent < 0
                                       ? QStringLiteral("…")
                                       : QStringLiteral("%1%").arg(qBound(0, task.percent, 100)),
                                   rowWidget);
            pct->setObjectName(QStringLiteral("WorkbenchProgressPercent"));
            row->addWidget(lbl, 1);
            row->addWidget(bar);
            row->addWidget(pct);
            if (task.onCancel) {
                auto *btn = new QToolButton(rowWidget);
                btn->setObjectName(QStringLiteral("WorkbenchProgressCancelBtn"));
                btn->setText(QStringLiteral("×"));
                btn->setToolTip(tr("Cancel task"));
                btn->setEnabled(!task.canceling);
                const quint64 tid = task.id;
                connect(btn, &QToolButton::clicked, this, [this, tid]() { cancelTask(tid); });
                row->addWidget(btn);
            }
            d_->progressPopupListLayout->addWidget(rowWidget);
        }
        d_->progressPopup->adjustSize();
    }
}

void WorkbenchShell::toggleProgressPopup() {
    if (d_->progressPopup && d_->progressPopup->isVisible()) {
        d_->progressPopup->close();
        return;
    }
    if (d_->activeTasks.isEmpty() || !d_->progressCapsule) return;
    auto *popup = new QFrame(d_->window, Qt::Popup | Qt::FramelessWindowHint);
    popup->setAttribute(Qt::WA_DeleteOnClose, true);
    popup->setAttribute(Qt::WA_NoMouseReplay, true);
    popup->setObjectName(QStringLiteral("WorkbenchProgressPopup"));
    popup->setMinimumWidth(340);
    popup->setMaximumHeight(320);
    auto *lay = new QVBoxLayout(popup);
    lay->setContentsMargins(10, 8, 10, 8);
    lay->setSpacing(6);
    auto *hdr = new QLabel(tr("Running tasks (%1)").arg(d_->activeTasks.size()), popup);
    hdr->setObjectName(QStringLiteral("PanelTitle"));
    lay->addWidget(hdr);

    auto *scroll = new QScrollArea(popup);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setMaximumHeight(260);
    auto *listWidget = new QWidget(scroll);
    auto *listLay = new QVBoxLayout(listWidget);
    listLay->setContentsMargins(0, 0, 0, 0);
    listLay->setSpacing(6);
    scroll->setWidget(listWidget);
    lay->addWidget(scroll);

    d_->progressPopup = popup;
    d_->progressPopupHeader = hdr;
    d_->progressPopupList = listWidget;
    d_->progressPopupListLayout = listLay;

    popup->show();
    refreshProgressUi();
    popup->adjustSize();

    const QPoint anchor = d_->progressCapsule->mapToGlobal(QPoint(0, 0));
    QPoint target(anchor.x() + d_->progressCapsule->width() - popup->width(),
                  anchor.y() - popup->height() - 6);
    if (auto *screen = d_->window && d_->window->screen()
                           ? d_->window->screen()
                           : QGuiApplication::primaryScreen()) {
        const QRect avail = screen->availableGeometry();
        target.setX(qBound(avail.left() + 8, target.x(),
                           qMax(avail.left() + 8, avail.right() - popup->width() - 8)));
        target.setY(qBound(avail.top() + 8, target.y(),
                           qMax(avail.top() + 8, avail.bottom() - popup->height() - 8)));
    }
    popup->move(target);
}

void WorkbenchShell::showStatusMessage(const QString &message, bool error,
                                       int timeoutMs) {
    auto *label = d_->statusFields.value(QStringLiteral("message"), nullptr);
    if (!label) return;
    setStatusField(QStringLiteral("message"), message);
    const QString desiredState = error ? QStringLiteral("error") : QString();
    if (label->property("statusState").toString() != desiredState) {
        label->setProperty("statusState", desiredState);
        if (label->style()) {
            label->style()->unpolish(label);
            label->style()->polish(label);
        }
        label->update();
    }
    if (d_->statusReset) {
        d_->statusReset->stop();
        if (timeoutMs > 0) d_->statusReset->start(timeoutMs);
    }
}

} // namespace workbench
