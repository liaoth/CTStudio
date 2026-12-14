#pragma once

#include <SARibbonCategory.h>
#include <SARibbonPanel.h>
#include <QMenu>
#include <QTimer>
#include <QPainter>
#include <QStyleOptionToolButton>
#include <QToolButton>

namespace workbench {

// Let the style paint interaction states, but share one logical rectangle
// calculation between measuring, painting and accessibility checks.
class CommandButton final : public QToolButton {
public:
    CommandButton(QWidget *parent, bool large, bool launcher = false)
        : QToolButton(parent), large_(large), launcher_(launcher) {
        setObjectName(launcher ? QStringLiteral("groupOptions") : QStringLiteral("ribbonCommand"));
        setFocusPolicy(Qt::StrongFocus);
        setAutoRaise(true);
        setToolButtonStyle(large ? Qt::ToolButtonTextUnderIcon : Qt::ToolButtonTextBesideIcon);
    }
    bool large() const { return large_; }
    QString label() const { return text().replace(QStringLiteral("&&"), QStringLiteral("&")).simplified(); }
    bool hasPopup() const { return menu() || (defaultAction() && defaultAction()->menu()); }
    int preferred() const {
        return qMax(large_ ? 44 : 28, fontMetrics().horizontalAdvance(label())
                    + (large_ ? 12 : 34) + (hasPopup() ? 12 : 0));
    }
protected:
    void resizeEvent(QResizeEvent *event) override {
        QToolButton::resizeEvent(event);
        updateRects();
    }
    void changeEvent(QEvent *event) override {
        QToolButton::changeEvent(event);
        if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange
            || event->type() == QEvent::LanguageChange) updateRects();
    }
    void actionEvent(QActionEvent *event) override {
        QToolButton::actionEvent(event);
        updateRects();
    }
    void updateRects() {
        if (launcher_) {
            setProperty("glyphRect", QRect(width()-15, height()-15, 12, 12));
            return;
        }
        const int fh = fontMetrics().height();
        const int side = qMax(0, large_ ? qMin(28, height()-fh-8) : qMin(16, height()));
        const int y = large_ ? (height()-fh-side-4)/2 : (height()-side)/2;
        const int end = hasPopup() ? 12 : 0;
        const QRect glyph(large_ ? (width()-side)/2 : 6, y, side, side);
        const QRect caption = large_ ? QRect(3, y+side+4, qMax(0, width()-6-end), fh)
                                     : QRect(27, 0, qMax(0, width()-30-end), height());
        setProperty("glyphRect", glyph);
        setProperty("labelRect", caption);
    }
    void paintEvent(QPaintEvent *) override {
        QStyleOptionToolButton opt;
        initStyleOption(&opt);
        opt.icon = {};
        opt.text.clear();
        opt.features = QStyleOptionToolButton::None;
        opt.subControls = QStyle::SC_ToolButton;
        QPainter p(this);
        style()->drawComplexControl(QStyle::CC_ToolButton, &opt, &p, this);
        const QColor ink = opt.palette.color(QPalette::ButtonText);
        if (launcher_) {
            const QRect box = property("glyphRect").toRect();
            QPixmap mask = icon().pixmap(box.size(), devicePixelRatioF());
            if (!mask.isNull()) {
                QPainter tint(&mask);
                tint.setCompositionMode(QPainter::CompositionMode_SourceIn);
                const QColor color = isEnabled() && (underMouse() || (hasFocus() && property("uiKeyboardFocus").toBool()))
                    ? opt.palette.color(QPalette::Link) : ink;
                tint.fillRect(QRectF(QPointF(), mask.deviceIndependentSize()), color);
                tint.end();
                p.drawPixmap(box, mask);
            }

            return;
        }
        const QRect glyph = property("glyphRect").toRect();
        const QRect caption = property("labelRect").toRect();
        icon().paint(&p, glyph, Qt::AlignCenter, !isEnabled() ? QIcon::Disabled :
                     underMouse() ? QIcon::Active : QIcon::Normal, isChecked() ? QIcon::On : QIcon::Off);
        p.setPen(ink);
        p.drawText(caption, large_ ? Qt::AlignCenter : Qt::AlignLeft | Qt::AlignVCenter, label());
        if (hasPopup()) {
            QStyleOption arrow;
            arrow.initFrom(this);
            arrow.rect = QRect(width()-12, caption.center().y()-4, 9, 9);
            style()->drawPrimitive(QStyle::PE_IndicatorArrowDown, &arrow, &p, this);
        }
    }
private:
    bool large_, launcher_;
};

class CommandPanel final : public SARibbonPanel {
    struct Column {
        CommandButton *top;
        CommandButton *bottom = nullptr;
        int width() const { return qMax(top->preferred(), bottom ? bottom->preferred() : 0); }
    };
public:
    CommandPanel(const QString &name, SARibbonCategory *category)
        : SARibbonPanel(name, category), category_(category), more_(new CommandButton(this, true)),
          overflow_(new QMenu(this)) {
        more_->setText(QCoreApplication::translate("WorkbenchShell", "More"));
        more_->setAccessibleName(name);
        more_->setToolTip(name);
        more_->setMenu(overflow_);
        more_->setPopupMode(QToolButton::InstantPopup);
        more_->hide();
    }
    void append(QAction *action, bool large) {
        auto *button = new CommandButton(this, large);
        // A menu action is already a popup. Setting the same menu again removes the default action.
        button->setDefaultAction(action);
        if (action->menu()) {
            button->setPopupMode(QToolButton::InstantPopup);
        }
        buttons_.append(button);
        connect(action, &QAction::changed, this, [this] { updateGeometry(); arrange(); });
        updateGeometry();
    }
    void setLauncher(QAction *action) {
        if (!launcher_) launcher_ = new CommandButton(this, false, true);
        launcher_->setDefaultAction(action);
        launcher_->setAccessibleName(action->text());
        launcher_->show();
        arrange();
    }
    QSize sizeHint() const override {
        // Redistribute spare width from short panels before folding any column.
        int available = category_->width()-12;
        QList<int> needs;
        for (auto *panel : category_->panelList()) {
            auto *peer = dynamic_cast<CommandPanel *>(panel);
            if (!peer || peer->isHidden()) continue;
            available -= 8 + peer->minimumCaption();
            needs.append(peer->natural()-peer->minimumCaption());
        }
        std::sort(needs.begin(), needs.end());
        int count = needs.size();
        for (int need : needs) {
            const int share = qMax(0, available / count--);
            if (need > share) return QSize(qMin(natural(), minimumCaption()+share), height());
            available -= need;
        }
        return QSize(natural(), height());
    }
protected:
    void changeEvent(QEvent *event) override {
        SARibbonPanel::changeEvent(event);
        if (event->type() != QEvent::FontChange && event->type() != QEvent::StyleChange
            && event->type() != QEvent::LanguageChange) return;
        // Child font propagation finishes after the panel receives FontChange.
        QTimer::singleShot(0, this, [this] { updateGeometry(); arrange(); });
    }
    void resizeEvent(QResizeEvent *event) override { SARibbonPanel::resizeEvent(event); arrange(); }
    void showEvent(QShowEvent *event) override { SARibbonPanel::showEvent(event); arrange(); }
private:
    int minimumCaption() const {
        return qMax(more_->preferred()+8, titleLabel()->fontMetrics().horizontalAdvance(panelName()) + (launcher_ ? 42 : 14));
    }
    QList<Column> columns() const {
        QList<Column> result;
        for (auto *b : buttons_) {
            if (!b->defaultAction() || !b->defaultAction()->isVisible()) continue;
            if (!b->large() && !result.isEmpty() && !result.last().top->large() && !result.last().bottom)
                result.last().bottom = b;
            else result.append(Column{b});
        }
        return result;
    }
    int natural() const {
        int w = 8;
        for (const auto &col : columns()) w += col.width();
        return qMax(minimumCaption(), w);
    }
    void arrange() {
        if (buttons_.isEmpty()) return;
        const auto cols = columns();
        int used = 8;
        for (const auto &col : cols) used += col.width();
        int visible = cols.size();
        const bool fold = used > width() && !cols.isEmpty();
        const int moreWidth = qMax(0, qMin(width()-8, more_->preferred()));
        if (fold) {
            used += moreWidth;
            while (visible && used > width()) used -= cols.at(--visible).width();
        }
        int x = 4 + qMax(0, (width()-used)/2);
        const int h = qMax(0, height()-(isEnableShowTitle() ? titleHeight() : 0)-6);
        QList<QAction *> hidden;
        for (int i = 0; i < cols.size(); ++i) {
            const auto &col = cols.at(i);
            const int w = col.width();
            for (auto *b : {col.top, col.bottom}) {
                if (!b) continue;
                if (i >= visible) hidden.append(b->defaultAction());
                else b->setGeometry(x, 3+(b == col.bottom ? h/2 : 0), w, col.bottom ? h/2 : h);
                b->setVisible(i < visible);
            }
            if (i < visible) x += w;
        }
        for (auto *b : buttons_) if (!b->defaultAction() || !b->defaultAction()->isVisible()) b->hide();
        if (hidden != overflow_->actions()) {
            overflow_->clear();
            overflow_->addActions(hidden);
        }
        if (fold) {
            more_->setIcon(hidden.first()->icon());
            more_->setGeometry(x, 3, moreWidth, h);
        }
        more_->setVisible(fold);
        if (launcher_) {
            launcher_->setGeometry(width()-19, height()-18, 18, 18);
            launcher_->raise();
        }
    }
    SARibbonCategory *category_;
    QList<CommandButton *> buttons_;
    CommandButton *more_;
    QMenu *overflow_;
    CommandButton *launcher_ = nullptr;
};
} // namespace workbench
