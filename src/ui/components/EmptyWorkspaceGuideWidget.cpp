#include "ui/components/EmptyWorkspaceGuideWidget.h"

#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"

#include <workbench/CommandRegistry.h>
#include <workbench/WorkbenchShell.h>

#include <QBoxLayout>
#include <QCoreApplication>
#include <QEvent>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QResizeEvent>
#include <QScopedValueRollback>
#include <QScrollArea>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <utility>

namespace ct {

EmptyWorkspaceGuideWidget::EmptyWorkspaceGuideWidget(workbench::WorkbenchShell &shell,
                                                     std::weak_ptr<bool> weakAlive,
                                                     QWidget *parent)
    : QWidget(parent) {
    setObjectName(QStringLiteral("EmptyWorkspaceGuide"));
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    auto *rootLay = new QVBoxLayout(this);
    rootLay->setContentsMargins(0, 0, 0, 0);
    rootLay->setSpacing(0);

    scroll_ = new QScrollArea(this);
    scroll_->setObjectName(QStringLiteral("EmptyWorkspaceScroll"));
    scroll_->setFrameShape(QFrame::NoFrame);
    scroll_->setWidgetResizable(true);
    scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scroll_->viewport()->installEventFilter(this);
    rootLay->addWidget(scroll_);

    auto *canvas = new QWidget(scroll_);
    canvas->setObjectName(QStringLiteral("EmptyWorkspaceGuide"));
    outerLay_ = new QVBoxLayout(canvas);
    outerLay_->setContentsMargins(24, 24, 24, 24);
    outerLay_->addStretch(1);

    centerRow_ = new QHBoxLayout;
    centerRow_->setSpacing(0);
    centerRow_->addStretch(1);

    box_ = new QFrame(canvas);
    box_->setObjectName(QStringLiteral("EmptyWorkspaceBox"));
    box_->setMinimumWidth(0);
    box_->setMaximumWidth(580);
    box_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);

    boxLay_ = new QVBoxLayout(box_);
    boxLay_->setContentsMargins(28, 24, 28, 24);
    boxLay_->setSpacing(12);

    heroIcon_ = new QToolButton(box_);
    heroIcon_->setObjectName(QStringLiteral("EmptyWorkspaceHeroIcon"));
    heroIcon_->setFocusPolicy(Qt::NoFocus);
    heroIcon_->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    heroIcon_->setAutoRaise(true);
    heroIcon_->setFixedSize(48, 48);
    heroIcon_->setIconSize(QSize(32, 32));
    IconManager::instance().bind(heroIcon_, QStringLiteral("image"), 32);
    boxLay_->addWidget(heroIcon_, 0, Qt::AlignHCenter);

    guideTitle_ = new QLabel(box_);
    guideTitle_->setObjectName(QStringLiteral("EmptyWorkspaceTitle"));
    guideTitle_->setAlignment(Qt::AlignCenter);
    guideTitle_->setWordWrap(true);
    guideTitle_->setMinimumWidth(0);
    guideTitle_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
    boxLay_->addWidget(guideTitle_);

    guideHint_ = new QLabel(box_);
    guideHint_->setObjectName(QStringLiteral("EmptyWorkspaceHint"));
    guideHint_->setAlignment(Qt::AlignCenter);
    guideHint_->setWordWrap(true);
    guideHint_->setMinimumWidth(0);
    guideHint_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
    boxLay_->addWidget(guideHint_);

    btnLayout_ = new QBoxLayout(QBoxLayout::LeftToRight);
    btnLayout_->setContentsMargins(0, 0, 0, 0);
    btnLayout_->setSpacing(10);
    btnLayout_->setAlignment(Qt::AlignHCenter);

    QPointer<workbench::WorkbenchShell> shellPtr(&shell);
    auto makeActionButton = [&](const QString &objName,
                                const QString &iconName,
                                const char *variant,
                                const QString &cmdId) {
        auto *btn = new QPushButton(box_);
        btn->setObjectName(objName);
        btn->setProperty("variant", QString::fromLatin1(variant));
        btn->setMinimumWidth(0);
        btn->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
        IconManager::instance().bind(btn, iconName, 16);
        QObject::connect(btn, &QPushButton::clicked, box_, [weakAlive, shellPtr, cmdId]() {
            const auto guard = weakAlive.lock();
            if (guard && *guard && shellPtr) {
                shellPtr->commands().execute(cmdId);
            }
        });
        btnLayout_->addWidget(btn);
        return btn;
    };

    openBtn_ = makeActionButton(QStringLiteral("EmptyGuideOpenBtn"),
                                QStringLiteral("open"), "primary",
                                QStringLiteral("ct.image.open"));
    rawBtn_ = makeActionButton(QStringLiteral("EmptyGuideRawBtn"),
                               QStringLiteral("document_table"), "secondary",
                               QStringLiteral("ct.image.open_raw"));
    demoBtn_ = makeActionButton(QStringLiteral("EmptyGuideDemoBtn"),
                                QStringLiteral("image"), "secondary",
                                QStringLiteral("ct.image.demo"));
    boxLay_->addLayout(btnLayout_);

    centerRow_->addWidget(box_);
    centerRow_->addStretch(1);
    outerLay_->addLayout(centerRow_);
    outerLay_->addStretch(1);

    scroll_->setWidget(canvas);
    updateResponsiveLayout();
}

void EmptyWorkspaceGuideWidget::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    updateResponsiveLayout();
}

bool EmptyWorkspaceGuideWidget::event(QEvent *ev) {
    const bool handled = QWidget::event(ev);
    if (ev && (ev->type() == QEvent::Show ||
               ev->type() == QEvent::FontChange ||
               ev->type() == QEvent::StyleChange ||
               ev->type() == QEvent::LanguageChange)) {
        updateResponsiveLayout();
    }
    return handled;
}

bool EmptyWorkspaceGuideWidget::eventFilter(QObject *watched, QEvent *ev) {
    if (scroll_ && watched == scroll_->viewport() && ev &&
        (ev->type() == QEvent::Resize || ev->type() == QEvent::Show)) {
        updateResponsiveLayout();
    }
    return QWidget::eventFilter(watched, ev);
}

void EmptyWorkspaceGuideWidget::updateResponsiveLayout() {
    if (updating_ || !scroll_ || !box_ || !btnLayout_) return;
    QScopedValueRollback<bool> guard(updating_, true);

    const QString titleText = QCoreApplication::translate("CtStudio", "CTStudio Workspace");
    const QString hintText = QCoreApplication::translate(
        "CtStudio",
        "Drag and drop DICOM / TIFF / PNG / RAW images here to inspect and analyze");
    const QString openText = QCoreApplication::translate("CtStudio", "Open Image");
    const QString openTip = QCoreApplication::translate("CtStudio", "Open Image (Ctrl+O)");
    const QString rawText = QCoreApplication::translate("CtStudio", "Import RAW");
    const QString demoText = QCoreApplication::translate("CtStudio", "Open Samples");

    guideHint_->setToolTip(hintText);
    ui::setTextIfChanged(guideHint_, hintText);
    box_->setToolTip(hintText);
    openBtn_->setToolTip(openTip);
    rawBtn_->setToolTip(rawText);
    demoBtn_->setToolTip(demoText);
    openBtn_->setAccessibleName(openText);
    rawBtn_->setAccessibleName(rawText);
    demoBtn_->setAccessibleName(demoText);

    const int viewW = (scroll_->viewport() && scroll_->viewport()->width() > 0)
                          ? scroll_->viewport()->width()
                          : width();
    const int viewH = (scroll_->viewport() && scroll_->viewport()->height() > 0)
                          ? scroll_->viewport()->height()
                          : height();
    const int effW = viewW > 0 ? viewW : 400;
    const int effH = viewH > 0 ? viewH : 400;

    openBtn_->ensurePolished();
    rawBtn_->ensurePolished();
    demoBtn_->ensurePolished();
    const int openTxtW = openBtn_->fontMetrics().horizontalAdvance(openText);
    const int rawTxtW = rawBtn_->fontMetrics().horizontalAdvance(rawText);
    const int demoTxtW = demoBtn_->fontMetrics().horizontalAdvance(demoText);
    const int relaxedRowNeeded =
        (openTxtW + 52) + (rawTxtW + 52) + (demoTxtW + 52) + 20 + 56 + 48;
    const int snugRowNeeded =
        (openTxtW + 40) + (rawTxtW + 40) + (demoTxtW + 40) + 12 + 24 + 16 + 4;

    const bool wideHorizontal = (effW >= snugRowNeeded);
    const bool snugHorizontal = (wideHorizontal && effW < relaxedRowNeeded);
    const bool compact = (effW < 360) || snugHorizontal;
    const bool ultraCompact = (effW < 260);

    if (ultraCompact) {
        outerLay_->setContentsMargins(4, 8, 4, 8);
        boxLay_->setContentsMargins(6, 10, 6, 10);
        boxLay_->setSpacing(6);
    } else if (snugHorizontal) {
        outerLay_->setContentsMargins(8, 16, 8, 16);
        boxLay_->setContentsMargins(12, 18, 12, 18);
        boxLay_->setSpacing(10);
    } else if (compact) {
        outerLay_->setContentsMargins(10, 14, 10, 14);
        boxLay_->setContentsMargins(12, 16, 12, 16);
        boxLay_->setSpacing(8);
    } else {
        outerLay_->setContentsMargins(24, 24, 24, 24);
        boxLay_->setContentsMargins(28, 24, 28, 24);
        boxLay_->setSpacing(12);
    }

    if (box_->property("compactGuide").toBool() != compact) {
        box_->setProperty("compactGuide", compact);
        ui::repolishWidget(box_);
        ui::repolishWidget(guideTitle_);
        ui::repolishWidget(guideHint_);
        for (auto *btn : {openBtn_, rawBtn_, demoBtn_}) {
            ui::repolishWidget(btn);
        }
    }

    if (compact || effW <= 620) {
        centerRow_->setStretch(0, 0);
        centerRow_->setStretch(1, 1);
        centerRow_->setStretch(2, 0);
    } else {
        centerRow_->setStretch(0, 1);
        centerRow_->setStretch(1, 0);
        centerRow_->setStretch(2, 1);
    }

    const auto om = outerLay_->contentsMargins();
    const auto bm = boxLay_->contentsMargins();
    const int outerLR = om.left() + om.right();
    const int boxLR = bm.left() + bm.right() + 2;
    const int cardMaxW = wideHorizontal ? std::max(580, relaxedRowNeeded - 48)
                                        : std::max(60, effW - outerLR);
    const int actualBoxW = std::min(cardMaxW, std::max(60, effW - outerLR));
    box_->setMinimumWidth(wideHorizontal ? actualBoxW : 0);
    box_->setMaximumWidth(cardMaxW);
    const int innerW = std::max(36, actualBoxW - boxLR - 2);

    guideTitle_->setMaximumWidth(innerW);
    guideTitle_->setToolTip(titleText);
    QString displayTitle = titleText;
    guideTitle_->ensurePolished();
    const QFontMetrics titleFm = guideTitle_->fontMetrics();
    if (ultraCompact) {
        const QStringList tokens = titleText.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        for (const QString &tok : tokens) {
            if (titleFm.horizontalAdvance(tok) > innerW) {
                displayTitle = titleFm.elidedText(titleText, Qt::ElideRight, innerW);
                break;
            }
        }
    }
    ui::setTextIfChanged(guideTitle_, displayTitle);
    const int titleH = guideTitle_->hasHeightForWidth()
                           ? guideTitle_->heightForWidth(innerW)
                           : titleFm.height();
    guideTitle_->setMinimumHeight(titleH + 4);

    guideHint_->setMaximumWidth(innerW);
    guideHint_->ensurePolished();
    const int hintMeasureW = std::max(36, innerW - 8);
    const int hintH = guideHint_->hasHeightForWidth()
                          ? guideHint_->heightForWidth(hintMeasureW)
                          : guideHint_->fontMetrics().height();

    if (wideHorizontal) {
        btnLayout_->setDirection(QBoxLayout::LeftToRight);
        btnLayout_->setSpacing(snugHorizontal ? 6 : 10);
        btnLayout_->setAlignment(Qt::AlignHCenter);
        for (const auto &[btn, txt] : {std::pair{openBtn_, openText},
                                       std::pair{rawBtn_, rawText},
                                       std::pair{demoBtn_, demoText}}) {
            btn->setMaximumWidth(QWIDGETSIZE_MAX);
            btn->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
            ui::setTextIfChanged(btn, txt);
        }
    } else {
        btnLayout_->setDirection(QBoxLayout::TopToBottom);
        btnLayout_->setSpacing(ultraCompact ? 6 : 8);
        btnLayout_->setAlignment(Qt::AlignTop);
        const int chromeW = compact ? 38 : 52;
        const int textBudget = innerW - chromeW;
        for (const auto &[btn, txt] : {std::pair{openBtn_, openText},
                                       std::pair{rawBtn_, rawText},
                                       std::pair{demoBtn_, demoText}}) {
            btn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            btn->setMaximumWidth(innerW);
            const QFontMetrics fm = btn->fontMetrics();
            if (fm.horizontalAdvance(txt) <= textBudget) {
                ui::setTextIfChanged(btn, txt);
            } else if (textBudget >= 24) {
                ui::setTextIfChanged(btn, fm.elidedText(txt, Qt::ElideRight, textBudget));
            } else {
                ui::setTextIfChanged(btn, QString());
            }
        }
    }

    const int outerTB = om.top() + om.bottom();
    const int boxTB = bm.top() + bm.bottom() + 2;
    const int rowGap = boxLay_->spacing();
    const int oneBtnH = std::max(30, openBtn_->sizeHint().height());
    const int btnBlockH = wideHorizontal
                              ? oneBtnH
                              : (3 * oneBtnH + 2 * btnLayout_->spacing());
    int usedH = outerTB + boxTB + (titleH + 4) + btnBlockH + rowGap;
    const bool showHint = !ultraCompact && effW >= 360 && effH >= 320 &&
                          (usedH + hintH + 8 + rowGap <= effH);
    if (showHint) {
        usedH += hintH + 8 + rowGap;
    }
    const bool showIcon = !ultraCompact && effH >= 280 &&
                          (usedH + 48 + rowGap <= effH);
    guideHint_->setMinimumHeight(showHint ? (hintH + 8) : 0);
    guideHint_->setVisible(showHint);
    heroIcon_->setVisible(showIcon);
}

} // namespace ct
