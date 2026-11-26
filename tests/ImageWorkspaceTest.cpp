#include "ImageCanvas.h"
#include "AppSettings.h"
#include "CommandSearch.h"
#include "DockFocusFrame.h"
#include "SettingsDialog.h"
#include "NotificationManager.h"
#include "ImageDocumentHost.h"
#include "ImageDropPolicy.h"
#include "ImageWindow.h"
#include "IconManager.h"
#include "Theme.h"
#include "ImageWorkspaceManager.h"
#include "Logging.h"
#include "StudioDockComponents.h"
#include "TestImages.h"

#include <DockAreaWidget.h>
#include <DockAreaTitleBar.h>
#include <DockAreaTabBar.h>
#include <DockManager.h>
#include <DockSplitter.h>
#include <DockWidget.h>
#include <DockWidgetTab.h>
#include <ads_globals.h>

#include <QAction>
#include <QKeySequence>
#include <QMouseEvent>
#include <QByteArray>
#include <QBoxLayout>
#include <QApplication>
#include <QColor>
#include <QPalette>
#include <QClipboard>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QCoreApplication>
#include <QCursor>
#include <QDir>
#include <QDirIterator>
#include <QEvent>
#include <QEventLoop>
#include <QFile>
#include <QGuiApplication>
#include <QImageReader>
#include <QLineEdit>
#include <QLabel>
#include <QMessageBox>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRect>
#include <QScrollBar>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QWidget>

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

namespace {

class WorkspaceTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(tempDir_.isValid());
        QString error;
        samples_ =
            ct::demo::ensureSampleImages(tempDir_.filePath(QStringLiteral("samples")),
                                         &error);
        ASSERT_EQ(samples_.size(), 4) << error.toStdString();
        ads::CDockManager::setConfigFlags(ads::CDockManager::DefaultOpaqueConfig);
        ads::CDockManager::setAutoHideConfigFlags(
            ads::CDockManager::DefaultAutoHideConfig);

        dockManager_ = std::make_unique<ct::StudioDockManager>();
        dockManager_->setComponentsFactory(
            new ct::StudioDockComponentsFactory);

        host_ = new ct::ImageDocumentHost(dockManager_.get());
        hostDock_ = dockManager_->createDockWidget(QStringLiteral("文档"));
        hostDock_->setObjectName(QStringLiteral("workspace.documentHost"));
        hostDock_->setWidget(host_, ads::CDockWidget::ForceNoScrollArea);
        hostDock_->setMinimumSizeHintMode(
            ads::CDockWidget::MinimumSizeHintFromDockWidget);
        auto *centralArea = dockManager_->setCentralWidget(hostDock_);
        ASSERT_TRUE(centralArea);
        centralArea->setAllowedAreas(ads::OuterDockAreas);

        toolDock_ = dockManager_->createDockWidget(QStringLiteral("工具面板"));
        toolDock_->setObjectName(QStringLiteral("tool.panel"));
        toolDock_->setWidget(new QWidget);
        dockManager_->addDockWidget(ads::RightDockWidgetArea, toolDock_);

        bottomDock_ = dockManager_->createDockWidget(QStringLiteral("底部工具"));
        bottomDock_->setObjectName(QStringLiteral("tool.bottom"));
        bottomDock_->setWidget(new QWidget);
        dockManager_->addDockWidget(ads::BottomDockWidgetArea, bottomDock_);

        innerDockManager_ = host_->imageDockManager();
        manager_ = std::make_unique<ct::ImageWorkspaceManager>(
            innerDockManager_);
        manager_->setShellDockStateCallbacks(
            [this]() { return dockManager_->saveState(); },
            [this](const QByteArray &state) {
                return dockManager_->restoreState(state);
            });
        dropPolicy_ = std::make_unique<ct::ImageDropPolicy>(
            innerDockManager_,
            [this](const QPoint &pos) {
                for (auto *dock : {toolDock_, bottomDock_}) {
                    auto *area = dock ? dock->dockAreaWidget() : nullptr;
                    if (area &&
                        QRect(area->mapToGlobal(QPoint(0, 0)), area->size())
                            .contains(pos)) {
                        return true;
                    }
                }
                return false;
            },
            [this](ads::CDockWidget *dock) {
                return manager_->isImageDock(dock);
            });
    }

    void TearDown() override {
        dropPolicy_.reset();
        manager_.reset();
        dockManager_.reset();
        host_ = nullptr;
        hostDock_ = nullptr;
        toolDock_ = nullptr;
        bottomDock_ = nullptr;
        innerDockManager_ = nullptr;
    }

    QString open(int index, const QString &title = QString()) {
        const auto result = manager_->openImageFile(samples_.at(index), title);
        EXPECT_TRUE(result.ok()) << result.error.toStdString();
        return result.id;
    }

    QTemporaryDir tempDir_;
    QStringList samples_;
    std::unique_ptr<ct::StudioDockManager> dockManager_;
    ct::ImageDocumentHost *host_ = nullptr;
    ads::CDockWidget *hostDock_ = nullptr;
    ads::CDockWidget *toolDock_ = nullptr;
    ads::CDockWidget *bottomDock_ = nullptr;
    ads::CDockManager *innerDockManager_ = nullptr;
    std::unique_ptr<ct::ImageWorkspaceManager> manager_;
    std::unique_ptr<ct::ImageDropPolicy> dropPolicy_;
};

TEST_F(WorkspaceTest, OpensIndependentWindowsWithUniqueIds) {
    QStringList ids;
    for (int index = 0; index < 4; ++index) {
        const QString title =
            QStringLiteral("图像 %1")
                .arg(QChar(static_cast<char16_t>('A' + index)));
        ids.append(open(index, title));
    }
    EXPECT_EQ(manager_->imageCount(), 4);
    const QSet<QString> unique(ids.begin(), ids.end());
    EXPECT_EQ(unique.size(), 4);
    for (int index = 0; index < 4; ++index) {
        ASSERT_TRUE(manager_->window(ids[index]));
        EXPECT_TRUE(manager_->window(ids[index])->hasImage());
        EXPECT_FALSE(manager_->window(ids[index])->hasError());
        EXPECT_NE(manager_->window(ids[index]),
                  manager_->window(ids[(index + 1) % 4]));
    }
    EXPECT_EQ(manager_->imageTitle(ids[0]), QStringLiteral("图像 A"));
    EXPECT_EQ(manager_->imageTitle(ids[3]), QStringLiteral("图像 D"));
}

TEST_F(WorkspaceTest, ActivationAndCloseSemantics) {
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    const QString third = open(2, QStringLiteral("图像 C"));
    ASSERT_EQ(manager_->imageCount(), 3);

    QString observed;
    int changes = 0;
    manager_->setActiveImageChanged([&](const QString &id) {
        observed = id;
        ++changes;
    });

    EXPECT_TRUE(manager_->activateImage(second));
    EXPECT_EQ(manager_->activeImageId(), second);
    EXPECT_EQ(observed, second);

    manager_->closeCurrentImage();
    EXPECT_EQ(manager_->imageCount(), 2);
    EXPECT_FALSE(manager_->dockWidget(second));
    EXPECT_FALSE(manager_->activeImageId().isEmpty());
    EXPECT_NE(manager_->activeImageId(), second);
    EXPECT_GT(changes, 0);

    manager_->closeOtherImages();
    EXPECT_EQ(manager_->imageCount(), 1);
    EXPECT_EQ(manager_->activeImageId(), first);
    EXPECT_TRUE(manager_->dockWidget(first));
    EXPECT_FALSE(manager_->dockWidget(third));

    manager_->closeAllImages();
    EXPECT_EQ(manager_->imageCount(), 0);
    EXPECT_TRUE(manager_->activeImageId().isEmpty());
    EXPECT_FALSE(manager_->dockWidget(first));
    EXPECT_FALSE(manager_->dockWidget(third));
}

TEST_F(WorkspaceTest, SplitFloatAndRedockKeepTheSameWindow) {
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    manager_->activateImage(first);

    ASSERT_TRUE(manager_->splitCurrentHorizontally());
    auto *areaFirst = manager_->dockWidget(first)->dockAreaWidget();
    auto *areaSecond = manager_->dockWidget(second)->dockAreaWidget();
    EXPECT_NE(areaFirst, areaSecond);

    ASSERT_TRUE(manager_->floatCurrentImage());
    EXPECT_TRUE(manager_->dockWidget(first)->isFloating());
    EXPECT_TRUE(manager_->window(first)->hasImage());
    ASSERT_TRUE(manager_->redockCurrentImage());
    EXPECT_FALSE(manager_->dockWidget(first)->isFloating());
    EXPECT_TRUE(manager_->window(first)->hasImage());

    ASSERT_TRUE(manager_->splitCurrentVertically());
    EXPECT_NE(manager_->dockWidget(first)->dockAreaWidget(),
              manager_->dockWidget(second)->dockAreaWidget());
}

TEST_F(WorkspaceTest, EmptyWorkspaceHasNoForcedTab) {
    dockManager_->resize(1000, 700);
    dockManager_->show();
    QCoreApplication::processEvents();

    EXPECT_EQ(manager_->imageCount(), 0);
    EXPECT_EQ(innerDockManager_->dockAreaCount(), 0);
    ASSERT_TRUE(hostDock_->dockAreaWidget());
    EXPECT_FALSE(hostDock_->dockAreaWidget()->titleBar()->isVisible());
    EXPECT_TRUE(host_->isVisible());
    EXPECT_TRUE(host_->addButton()->isVisible());
    EXPECT_EQ(dockManager_->centralWidget(), hostDock_);
}

TEST_F(WorkspaceTest, ImagesTabAndSplitInsideDocumentWell) {
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    auto *dockA = manager_->dockWidget(first);
    auto *dockB = manager_->dockWidget(second);
    ASSERT_TRUE(dockA);
    ASSERT_TRUE(dockB);
    EXPECT_EQ(dockA->dockContainer(), innerDockManager_);
    EXPECT_EQ(dockB->dockContainer(), innerDockManager_);
    EXPECT_EQ(dockA->dockAreaWidget(), dockB->dockAreaWidget());

    ASSERT_TRUE(manager_->splitImage(second, Qt::Horizontal));
    EXPECT_NE(dockA->dockAreaWidget(), dockB->dockAreaWidget());

    manager_->activateImage(second);
    ASSERT_TRUE(manager_->mergeCurrentToCentralTabs());
    EXPECT_EQ(dockA->dockAreaWidget(), dockB->dockAreaWidget());
}

TEST_F(WorkspaceTest, NewHorizontalAndVerticalSplitsStartEven) {
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    dockManager_->resize(1200, 800);
    dockManager_->show();
    QCoreApplication::processEvents();
    ASSERT_TRUE(manager_->splitImage(second, Qt::Horizontal));
    QCoreApplication::processEvents();
    auto *left = manager_->dockWidget(first)->dockAreaWidget();
    auto *right = manager_->dockWidget(second)->dockAreaWidget();
    ASSERT_TRUE(left);
    ASSERT_TRUE(right);
    ASSERT_GT(left->width(), 100);
    EXPECT_LE(qAbs(left->width() - right->width()), 1);

    manager_->activateImage(second);
    ASSERT_TRUE(manager_->mergeCurrentToCentralTabs());
    ASSERT_TRUE(manager_->splitImage(second, Qt::Vertical));
    QCoreApplication::processEvents();
    auto *top = manager_->dockWidget(first)->dockAreaWidget();
    auto *bottom = manager_->dockWidget(second)->dockAreaWidget();
    ASSERT_TRUE(top);
    ASSERT_TRUE(bottom);
    ASSERT_GT(top->height(), 100);
    EXPECT_LE(qAbs(top->height() - bottom->height()), 1);
}

TEST_F(WorkspaceTest, SplittingOneOfThreePanesPreservesOtherPaneAndSavedRatio) {
    ads::CDockManager::setConfigFlags(
        ads::CDockManager::DefaultOpaqueConfig |
        ads::CDockManager::EqualSplitOnInsertion);
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    const QString third = open(2, QStringLiteral("图像 C"));
    dockManager_->resize(1500, 800);
    dockManager_->show();
    QCoreApplication::processEvents();
    ASSERT_TRUE(manager_->splitImage(second, Qt::Horizontal));
    QCoreApplication::processEvents();
    auto *untouched = manager_->dockWidget(second)->dockAreaWidget();
    ASSERT_TRUE(untouched);
    const int untouchedBefore = untouched->width();
    ASSERT_TRUE(manager_->splitImage(third, Qt::Horizontal));
    QCoreApplication::processEvents();
    auto *target = manager_->dockWidget(first)->dockAreaWidget();
    auto *created = manager_->dockWidget(third)->dockAreaWidget();
    ASSERT_TRUE(target);
    ASSERT_TRUE(created);
    EXPECT_LE(qAbs(untouched->width() - untouchedBefore), 2)
        << "before=" << untouchedBefore << " after=" << untouched->width()
        << " target=" << target->width() << " created=" << created->width();
    EXPECT_LE(qAbs(target->width() - created->width()), 1);

    auto *splitter = target->parentSplitter();
    ASSERT_TRUE(splitter);
    auto sizes = splitter->sizes();
    sizes[splitter->indexOf(target)] = 260;
    sizes[splitter->indexOf(created)] = 140;
    splitter->setSizes(sizes);
    QCoreApplication::processEvents();
    const int expectedTarget = target->width();
    const int expectedCreated = created->width();
    const QString layout = tempDir_.filePath(QStringLiteral("manual-split.json"));
    QString message;
    ASSERT_TRUE(manager_->saveWorkspace(layout, &message)) << message.toStdString();
    ASSERT_TRUE(manager_->restoreWorkspace(layout, &message)) << message.toStdString();
    QCoreApplication::processEvents();
    target = manager_->dockWidget(first)->dockAreaWidget();
    created = manager_->dockWidget(third)->dockAreaWidget();
    ASSERT_TRUE(target);
    ASSERT_TRUE(created);
    EXPECT_LE(qAbs(target->width() - expectedTarget), 2);
    EXPECT_LE(qAbs(created->width() - expectedCreated), 2);
}

TEST_F(WorkspaceTest, DockDropSplitStartsEvenWithoutSplitCommand) {
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    const QString third = open(2, QStringLiteral("图像 C"));
    dockManager_->resize(1500, 800);
    dockManager_->show();
    QCoreApplication::processEvents();
    ASSERT_TRUE(manager_->splitImage(second, Qt::Horizontal));
    QCoreApplication::processEvents();
    auto *untouched = manager_->dockWidget(second)->dockAreaWidget();
    auto *target = manager_->dockWidget(first)->dockAreaWidget();
    ASSERT_TRUE(untouched);
    ASSERT_TRUE(target);
    const int untouchedBefore = untouched->width();
    const QPoint previousCursor = QCursor::pos();
    QCursor::setPos(target->mapToGlobal(target->rect().center()));
    innerDockManager_->addDockWidget(ads::RightDockWidgetArea,
                                     manager_->dockWidget(third), target);
    QCoreApplication::processEvents();
    QEventLoop settled;
    QTimer::singleShot(60, &settled, &QEventLoop::quit);
    settled.exec();
    QCursor::setPos(previousCursor);
    auto *created = manager_->dockWidget(third)->dockAreaWidget();
    ASSERT_TRUE(created);
    EXPECT_LE(qAbs(target->width() - created->width()), 1);
    EXPECT_LE(qAbs(untouched->width() - untouchedBefore), 2);
}

TEST_F(WorkspaceTest, FocusOutlineFollowsInnerAndOuterDockWithoutChangingGeometry) {
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    ASSERT_TRUE(manager_->splitImage(second, Qt::Horizontal));
    auto *imageArea = manager_->dockWidget(second)->dockAreaWidget();
    auto *toolArea = toolDock_->dockAreaWidget();
    ASSERT_TRUE(imageArea);
    ASSERT_TRUE(toolArea);
    ct::DockFocusFrame focus(dockManager_.get(), innerDockManager_);
    focus.setIgnoredArea(hostDock_->dockAreaWidget());
    focus.focusArea(imageArea);
    auto *imageOutline = imageArea->findChild<QWidget *>(QStringLiteral("DockFocusOutline"));
    ASSERT_TRUE(imageOutline);
    EXPECT_EQ(imageOutline->geometry(), imageArea->rect());
    EXPECT_TRUE(imageOutline->testAttribute(Qt::WA_TransparentForMouseEvents));
    focus.focusArea(hostDock_->dockAreaWidget());
    EXPECT_EQ(focus.activeArea(), imageArea);
    QWidget *toolContent = toolDock_->widget();
    QMouseEvent click(QEvent::MouseButtonPress, QPointF(4, 4), Qt::LeftButton,
                      Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(toolContent, &click);
    EXPECT_EQ(focus.activeArea(), toolArea);
    EXPECT_TRUE(imageOutline->isHidden());
    auto *toolOutline = toolArea->findChild<QWidget *>(QStringLiteral("DockFocusOutline"));
    ASSERT_TRUE(toolOutline);
    EXPECT_EQ(toolOutline->geometry(), toolArea->rect());
    focus.focusArea(imageArea);
    EXPECT_TRUE(toolOutline->isHidden());
    manager_->activateImage(second);
    ASSERT_TRUE(manager_->floatCurrentImage());
    focus.focusArea(manager_->dockWidget(second)->dockAreaWidget());
    EXPECT_EQ(focus.activeArea(), manager_->dockWidget(second)->dockAreaWidget());
    EXPECT_EQ(manager_->imageCount(), 2);
    Q_UNUSED(first);
}

TEST_F(WorkspaceTest, FocusOutlineLeavesSelectedTabContentJoinOpen) {
    const QString id = open(0, QStringLiteral("图像 A"));
    open(1, QStringLiteral("图像 B"));
    dockManager_->resize(1000, 700);
    dockManager_->show();
    QCoreApplication::processEvents();
    auto *area = manager_->dockWidget(id)->dockAreaWidget();
    ASSERT_TRUE(area);
    ct::DockFocusFrame focus(dockManager_.get(), innerDockManager_);
    focus.focusArea(area);
    QCoreApplication::processEvents();
    auto *outline = area->findChild<QWidget *>(QStringLiteral("DockFocusOutline"));
    auto *title = area->titleBar();
    ASSERT_TRUE(outline);
    ASSERT_TRUE(title);
    ASSERT_TRUE(title->isVisible());
    EXPECT_FALSE(outline->mask().contains(area->rect().center()));
    auto *tab = title->tabBar()->currentTab();
    ASSERT_TRUE(tab);
    ASSERT_TRUE(tab->isVisible());
    const QRect tabRect(tab->mapTo(area, QPoint()), tab->size());
    const int joinY = title->geometry().bottom() + 1;
    ASSERT_GT(joinY, tabRect.top());
    ASSERT_GT(area->width(), tabRect.right() + 10);
    const QImage painted = outline->grab().toImage();
    const qreal dpr = painted.devicePixelRatio();
    const auto alphaAt = [&](int x, int y) {
        return painted.pixelColor(qRound(x * dpr), qRound(y * dpr)).alpha();
    };
    EXPECT_EQ(alphaAt(tabRect.center().x(), joinY - 1), 0);
    EXPECT_GT(alphaAt(tabRect.right() + 10, joinY - 1), 0);
    EXPECT_GT(alphaAt(tabRect.center().x(), tabRect.top()), 0);
    EXPECT_EQ(alphaAt(tabRect.left(), tabRect.top()), 0);
}

TEST_F(WorkspaceTest, FocusOutlineReturnsAfterWorkspaceRestore) {
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    ASSERT_TRUE(manager_->splitImage(second, Qt::Horizontal));
    ct::DockFocusFrame focus(dockManager_.get(), innerDockManager_);
    focus.setIgnoredArea(hostDock_->dockAreaWidget());
    manager_->setImagesChanged([this, &focus]() {
        QTimer::singleShot(0, dockManager_.get(), [this, &focus]() {
            if (auto *dock = manager_->dockWidget(manager_->activeImageId()))
                focus.focusArea(dock->dockAreaWidget());
        });
    });
    focus.focusArea(manager_->dockWidget(second)->dockAreaWidget());

    const QString layout = tempDir_.filePath(QStringLiteral("focus-restore.json"));
    QString message;
    ASSERT_TRUE(manager_->saveWorkspace(layout, &message)) << message.toStdString();
    manager_->closeAllImages(true);
    QCoreApplication::processEvents();
    ASSERT_TRUE(manager_->restoreWorkspace(layout, &message)) << message.toStdString();
    QCoreApplication::processEvents();

    ASSERT_TRUE(manager_->dockWidget(first));
    ASSERT_TRUE(manager_->dockWidget(second));
    EXPECT_NE(manager_->dockWidget(first)->dockAreaWidget(),
              manager_->dockWidget(second)->dockAreaWidget());
    auto *activeArea = manager_->dockWidget(manager_->activeImageId())->dockAreaWidget();
    ASSERT_TRUE(activeArea);
    EXPECT_EQ(focus.activeArea(), activeArea);
    auto *outline = activeArea->findChild<QWidget *>(QStringLiteral("DockFocusOutline"));
    ASSERT_TRUE(outline);
    EXPECT_EQ(outline->geometry(), activeArea->rect());

    ASSERT_TRUE(manager_->activateImage(second));
    manager_->closeCurrentImage();
    QCoreApplication::processEvents();
    EXPECT_EQ(manager_->activeImageId(), first);
    EXPECT_EQ(focus.activeArea(), manager_->dockWidget(first)->dockAreaWidget());
}

TEST_F(WorkspaceTest, ImageToolbarHeightTracksDensityAndFontScale) {
    ct::ImageWindow window(QStringLiteral("toolbar-density"));
    auto *toolbar = window.findChild<QToolBar *>(QStringLiteral("ImageToolbar"));
    ASSERT_TRUE(toolbar);
    const int originalDensity = ct::AppSettings::instance().interfaceDensity();
    const int originalScale = ct::AppSettings::instance().fontScale();
    ct::AppSettings::instance().setInterfaceDensity(1);
    ct::AppSettings::instance().setFontScale(100);
    window.applyDisplaySettings();
    EXPECT_EQ(toolbar->height(), 35);
    ct::AppSettings::instance().setInterfaceDensity(0);
    window.applyDisplaySettings();
    EXPECT_EQ(toolbar->height(), 33);
    ct::AppSettings::instance().setInterfaceDensity(2);
    ct::AppSettings::instance().setFontScale(150);
    window.applyDisplaySettings();
    EXPECT_EQ(toolbar->height(), 62);
    ct::AppSettings::instance().setInterfaceDensity(originalDensity);
    ct::AppSettings::instance().setFontScale(originalScale);
}

TEST_F(WorkspaceTest, ImageStatusKeepsScrollAboveOrderedInformation) {
    ct::ImageWindow window(QStringLiteral("status-order"));
    QString error;
    ASSERT_TRUE(window.openFile(samples_.first(), QStringLiteral("图像 A"), &error))
        << error.toStdString();
    window.resize(680, 430);
    window.show();
    QCoreApplication::processEvents();
    auto *zoom = window.findChild<QLabel *>(QStringLiteral("ImageZoom"));
    auto *info = window.findChild<QLabel *>(QStringLiteral("ImageInfo"));
    auto *probe = window.findChild<QLabel *>(QStringLiteral("ImageProbe"));
    auto *scroll = window.findChild<QScrollBar *>(QStringLiteral("ImageHorizontalScrollBar"));
    auto *toolbar = window.findChild<QToolBar *>(QStringLiteral("ImageToolbar"));
    ASSERT_TRUE(zoom);
    ASSERT_TRUE(info);
    ASSERT_TRUE(probe);
    ASSERT_TRUE(scroll);
    ASSERT_TRUE(toolbar);
    EXPECT_LT(zoom->mapTo(&window, QPoint()).x(), info->mapTo(&window, QPoint()).x());
    EXPECT_LT(info->mapTo(&window, QPoint()).x(), probe->mapTo(&window, QPoint()).x());
    EXPECT_LT(scroll->mapTo(&window, QPoint()).y(), info->mapTo(&window, QPoint()).y());
    EXPECT_TRUE(info->text().contains(QStringLiteral("1280")));
    EXPECT_TRUE(info->text().contains(QStringLiteral("Mono8")));
    window.canvas()->onProbe(QStringLiteral("像素 (12, 34) · 原值 56 · 显示值 78"));
    EXPECT_TRUE(probe->text().contains(QStringLiteral("原值 56")));
    window.resize(340, 430);
    QCoreApplication::processEvents();
    EXPECT_TRUE(probe->text().contains(QStringLiteral("(12, 34)")));
    EXPECT_FALSE(probe->text().contains(QStringLiteral("原值")));
    EXPECT_TRUE(probe->toolTip().contains(QStringLiteral("显示值 78")));
    auto *button = toolbar->findChild<QToolButton *>();
    ASSERT_TRUE(button);
    EXPECT_LE(qAbs((toolbar->height() - button->height()) / 2 - button->y()), 2);
}

TEST_F(WorkspaceTest, ToolDocksAndImagesUseSeparateManagers) {
    const QString id = open(0, QStringLiteral("图像 A"));
    auto *imageDock = manager_->dockWidget(id);
    ASSERT_TRUE(imageDock);
    EXPECT_EQ(imageDock->dockContainer(), innerDockManager_);
    EXPECT_EQ(toolDock_->dockContainer(), dockManager_.get());
    EXPECT_EQ(bottomDock_->dockContainer(), dockManager_.get());

    dockManager_->resize(1000, 700);
    dockManager_->show();
    QCoreApplication::processEvents();
    auto *toolArea = toolDock_->dockAreaWidget();
    ASSERT_TRUE(toolArea);
    const QPoint toolPos = toolArea->mapToGlobal(toolArea->rect().center());
    EXPECT_EQ(innerDockManager_->dockAreaAt(toolPos), nullptr);
    auto *imageArea = imageDock->dockAreaWidget();
    ASSERT_TRUE(imageArea);
    EXPECT_NE(innerDockManager_->dockAreaAt(
                  imageArea->mapToGlobal(imageArea->rect().center())),
              nullptr);
}

TEST_F(WorkspaceTest, FloatingImageOverToolPanelAcceptsDrop) {
    dockManager_->resize(1000, 700);
    dockManager_->show();
    QCoreApplication::processEvents();

    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    manager_->activateImage(second);
    ASSERT_TRUE(manager_->floatCurrentImage());
    auto *floatingDock = manager_->dockWidget(second);
    ASSERT_TRUE(floatingDock);
    ASSERT_TRUE(floatingDock->isFloating());
    auto *floatingArea = floatingDock->dockAreaWidget();
    ASSERT_TRUE(floatingArea);
    auto *toolArea = toolDock_->dockAreaWidget();
    ASSERT_TRUE(toolArea);

    QWidget *floatingWindow = floatingDock->window();
    ASSERT_TRUE(floatingWindow);
    const QPoint toolTopLeft = toolArea->mapToGlobal(QPoint(0, 0));
    floatingWindow->move(toolTopLeft - QPoint(80, 80));
    QCoreApplication::processEvents();

    const QPoint overlapPoint =
        toolArea->mapToGlobal(toolArea->rect().center());
    // The point is geometrically inside both the tool panel and the floating
    // image window. The image manager's hit must win.
    ASSERT_TRUE(QRect(floatingArea->mapToGlobal(QPoint(0, 0)),
                      floatingArea->size())
                    .contains(overlapPoint));

    dropPolicy_->beginImageDragForTests(manager_->dockWidget(first));
    EXPECT_FALSE(dropPolicy_->handleRelease(overlapPoint));
    dropPolicy_->endImageDragSession();
    EXPECT_FALSE(manager_->dockWidget(first)->isFloating());
}

TEST_F(WorkspaceTest, ClosingSplitImageKeepsToolDockSize) {
    dockManager_->resize(1100, 760);
    dockManager_->show();
    QCoreApplication::processEvents();

    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    manager_->activateImage(first);
    ASSERT_TRUE(manager_->splitCurrentHorizontally());
    QCoreApplication::processEvents();

    auto *rightArea = toolDock_->dockAreaWidget();
    auto *bottomArea = bottomDock_->dockAreaWidget();
    auto *hostArea = hostDock_->dockAreaWidget();
    ASSERT_TRUE(rightArea);
    ASSERT_TRUE(bottomArea);
    ASSERT_TRUE(hostArea);
    const int rightBefore = rightArea->width();
    const int bottomBefore = bottomArea->height();
    const int hostWidthBefore = hostArea->width();
    const int hostHeightBefore = hostArea->height();
    const QList<int> hostSplitterBefore =
        dockManager_->splitterSizes(hostArea);

    manager_->activateImage(first);
    manager_->closeCurrentImage();
    QCoreApplication::processEvents();

    EXPECT_EQ(rightArea->width(), rightBefore);
    EXPECT_EQ(bottomArea->height(), bottomBefore);
    EXPECT_EQ(hostArea->width(), hostWidthBefore);
    EXPECT_EQ(hostArea->height(), hostHeightBefore);
    EXPECT_EQ(dockManager_->splitterSizes(hostArea), hostSplitterBefore);
    EXPECT_TRUE(manager_->window(second));

    manager_->closeAllImages(true);
    QCoreApplication::processEvents();
    const QString third = open(2, QStringLiteral("图像 C"));
    const QString fourth = open(3, QStringLiteral("图像 D"));
    manager_->activateImage(third);
    ASSERT_TRUE(manager_->splitCurrentVertically());
    QCoreApplication::processEvents();
    const int bottomBeforeV = bottomArea->height();
    const int rightBeforeV = rightArea->width();
    const int hostHeightBeforeV = hostArea->height();
    const QList<int> hostSplitterBeforeV =
        dockManager_->splitterSizes(hostArea);

    manager_->activateImage(third);
    manager_->closeCurrentImage();
    QCoreApplication::processEvents();

    EXPECT_EQ(bottomArea->height(), bottomBeforeV);
    EXPECT_EQ(rightArea->width(), rightBeforeV);
    EXPECT_EQ(hostArea->height(), hostHeightBeforeV);
    EXPECT_EQ(dockManager_->splitterSizes(hostArea), hostSplitterBeforeV);
    EXPECT_TRUE(manager_->window(fourth));
}

TEST_F(WorkspaceTest, WindowResizeOnlyChangesDocumentWell) {
    dockManager_->resize(1100, 760);
    dockManager_->show();
    QCoreApplication::processEvents();

    auto *rightArea = toolDock_->dockAreaWidget();
    auto *bottomArea = bottomDock_->dockAreaWidget();
    auto *hostArea = hostDock_->dockAreaWidget();
    ASSERT_TRUE(rightArea);
    ASSERT_TRUE(bottomArea);
    ASSERT_TRUE(hostArea);
    const int rightWidth = rightArea->width();
    const int bottomHeight = bottomArea->height();
    const int hostWidth = hostArea->width();

    dockManager_->resize(1400, 900);
    QCoreApplication::processEvents();
    EXPECT_EQ(rightArea->width(), rightWidth);
    EXPECT_EQ(bottomArea->height(), bottomHeight);
    EXPECT_GT(hostArea->width(), hostWidth);

    dockManager_->resize(1200, 800);
    QCoreApplication::processEvents();
    EXPECT_EQ(rightArea->width(), rightWidth);
    EXPECT_EQ(bottomArea->height(), bottomHeight);
}

TEST_F(WorkspaceTest, SaveRestoreKeepsImageAndToolLayout) {
    dockManager_->resize(1100, 760);
    dockManager_->show();
    QCoreApplication::processEvents();

    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    manager_->activateImage(first);
    ASSERT_TRUE(manager_->splitCurrentHorizontally());
    ASSERT_TRUE(manager_->setImagePinned(second, true));
    QCoreApplication::processEvents();

    auto *rightArea = toolDock_->dockAreaWidget();
    auto *bottomArea = bottomDock_->dockAreaWidget();
    ASSERT_TRUE(rightArea);
    ASSERT_TRUE(bottomArea);
    const int rightExtent = rightArea->width();
    const int bottomExtent = bottomArea->height();

    const QString layout = tempDir_.filePath(QStringLiteral("layout-v2.json"));
    QString message;
    ASSERT_TRUE(manager_->saveWorkspace(layout, &message))
        << message.toStdString();

    manager_->closeAllImages(true);
    QCoreApplication::processEvents();
    EXPECT_EQ(manager_->imageCount(), 0);

    ASSERT_TRUE(manager_->restoreWorkspace(layout, &message))
        << message.toStdString();
    EXPECT_EQ(manager_->imageCount(), 2);
    EXPECT_TRUE(manager_->isImagePinned(second));
    ASSERT_TRUE(manager_->dockWidget(first));
    ASSERT_TRUE(manager_->dockWidget(second));
    EXPECT_NE(manager_->dockWidget(first)->dockAreaWidget(),
              manager_->dockWidget(second)->dockAreaWidget());
    EXPECT_EQ(rightArea->width(), rightExtent);
    EXPECT_EQ(bottomArea->height(), bottomExtent);

    auto *hostArea = hostDock_->dockAreaWidget();
    ASSERT_TRUE(hostArea);
    EXPECT_EQ(hostArea->dockWidgetsCount(), 1);
    EXPECT_TRUE(hostArea->isCentralWidgetArea());
    EXPECT_FALSE(
        hostArea->allowedAreas().testFlag(ads::CenterDockWidgetArea));
    EXPECT_FALSE(hostArea->titleBar()->isVisible());
}

TEST_F(WorkspaceTest, RestoreSanitizesToolTabbedIntoDocumentWell) {
    dockManager_->resize(1000, 700);
    dockManager_->show();
    QCoreApplication::processEvents();

    const QString id = open(0, QStringLiteral("图像 A"));
    auto *hostArea = hostDock_->dockAreaWidget();
    ASSERT_TRUE(hostArea);
    dockManager_->addDockWidgetTabToArea(toolDock_, hostArea);
    QCoreApplication::processEvents();
    EXPECT_EQ(hostArea->dockWidgetsCount(), 2);
    EXPECT_FALSE(hostArea->isCentralWidgetArea());

    const QByteArray state = dockManager_->saveState();
    ASSERT_TRUE(dockManager_->restoreState(state));
    QCoreApplication::processEvents();
    hostArea = hostDock_->dockAreaWidget();
    ASSERT_TRUE(hostArea);
    EXPECT_EQ(hostArea->dockWidgetsCount(), 2);

    ct::sanitizeDocumentHostArea(dockManager_.get(), hostDock_);
    QCoreApplication::processEvents();
    EXPECT_EQ(hostArea->dockWidgetsCount(), 1);
    EXPECT_TRUE(hostArea->isCentralWidgetArea());
    EXPECT_FALSE(
        hostArea->allowedAreas().testFlag(ads::CenterDockWidgetArea));
    EXPECT_EQ(toolDock_->dockContainer(), dockManager_.get());
    EXPECT_TRUE(manager_->window(id));
}

TEST_F(WorkspaceTest, VersionOneLayoutRestoresImagesOnly) {
    const QString layout = tempDir_.filePath(QStringLiteral("layout-v1.json"));
    QJsonObject root;
    root.insert(QStringLiteral("format"),
                QStringLiteral("CTStudio.ImageWorkspace"));
    root.insert(QStringLiteral("version"), 1);
    QJsonArray images;
    QJsonObject image;
    image.insert(QStringLiteral("id"), QStringLiteral("legacy-image"));
    image.insert(QStringLiteral("title"), QStringLiteral("旧图像"));
    QJsonObject source;
    source.insert(QStringLiteral("kind"), QStringLiteral("file"));
    source.insert(QStringLiteral("path"), samples_.at(0));
    source.insert(QStringLiteral("title"), QStringLiteral("旧图像"));
    image.insert(QStringLiteral("source"), source);
    images.append(image);
    root.insert(QStringLiteral("images"), images);
    root.insert(QStringLiteral("dockState"), QString());

    QFile file(layout);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    file.close();

    QString message;
    ASSERT_TRUE(manager_->restoreWorkspace(layout, &message))
        << message.toStdString();
    EXPECT_EQ(manager_->imageCount(), 1);
    ASSERT_TRUE(manager_->window(QStringLiteral("legacy-image")));
    EXPECT_TRUE(manager_->window(QStringLiteral("legacy-image"))->hasImage());
    EXPECT_TRUE(message.contains(QStringLiteral("旧版")));
}

TEST_F(WorkspaceTest, ResetToDefaultLeavesEmptyCentral) {
    dockManager_->resize(1100, 760);
    dockManager_->show();
    QCoreApplication::processEvents();

    manager_->captureDefaultLayout();
    const int defaultRight = toolDock_->dockAreaWidget()->width();

    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    manager_->activateImage(first);
    ASSERT_TRUE(manager_->splitCurrentHorizontally());
    QCoreApplication::processEvents();

    QString message;
    ASSERT_TRUE(manager_->resetToDefaultLayout(&message))
        << message.toStdString();
    QCoreApplication::processEvents();

    EXPECT_EQ(manager_->imageCount(), 0);
    EXPECT_EQ(innerDockManager_->dockAreaCount(), 0);
    ASSERT_TRUE(hostDock_->dockAreaWidget());
    EXPECT_FALSE(hostDock_->dockAreaWidget()->titleBar()->isVisible());
    EXPECT_TRUE(host_->addButton()->isVisible());
    EXPECT_EQ(toolDock_->dockAreaWidget()->width(), defaultRight);
    EXPECT_FALSE(manager_->window(second));
}

TEST_F(WorkspaceTest, SaveAndRestoreKeepsIdsActiveAndViewState) {
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    const QString third = open(2, QStringLiteral("图像 C"));
    ASSERT_EQ(manager_->imageCount(), 3);

    ct::ImageCanvas::ViewState state;
    state.zoom = 2.5;
    state.panX = 40.0;
    state.panY = -20.0;
    state.center = 120.0;
    state.width = 200.0;
    state.gamma = 1.7;
    state.invert = true;
    manager_->window(second)->canvas()->setViewState(state);

    manager_->activateImage(second);
    ASSERT_TRUE(manager_->splitCurrentHorizontally());

    const QString layout = tempDir_.filePath(QStringLiteral("layout.json"));
    QString message;
    ASSERT_TRUE(manager_->saveWorkspace(layout, &message))
        << message.toStdString();

    manager_->closeAllImages();
    EXPECT_EQ(manager_->imageCount(), 0);

    ASSERT_TRUE(manager_->restoreWorkspace(layout, &message))
        << message.toStdString();
    EXPECT_EQ(manager_->imageCount(), 3);
    EXPECT_EQ(manager_->activeImageId(), second);

    ASSERT_TRUE(manager_->window(first));
    ASSERT_TRUE(manager_->window(second));
    ASSERT_TRUE(manager_->window(third));
    EXPECT_TRUE(manager_->window(second)->hasImage());
    EXPECT_TRUE(manager_->window(third)->hasImage());

    const auto restored = manager_->window(second)->canvas()->viewState();
    EXPECT_NEAR(restored.zoom, 2.5, 1e-6);
    EXPECT_NEAR(restored.panX, 40.0, 1e-6);
    EXPECT_NEAR(restored.panY, -20.0, 1e-6);
    EXPECT_NEAR(restored.center, 120.0, 1e-6);
    EXPECT_NEAR(restored.width, 200.0, 1e-6);
    EXPECT_NEAR(restored.gamma, 1.7, 1e-6);
    EXPECT_TRUE(restored.invert);

    EXPECT_NE(manager_->dockWidget(first)->dockAreaWidget(),
              manager_->dockWidget(second)->dockAreaWidget());
}

TEST_F(WorkspaceTest, SaveAndRestorePreservesFloatingWindows) {
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));

    manager_->activateImage(first);
    ASSERT_TRUE(manager_->floatCurrentImage());
    EXPECT_TRUE(manager_->dockWidget(first)->isFloating());
    manager_->activateImage(second);
    ASSERT_TRUE(manager_->floatCurrentImage());
    EXPECT_TRUE(manager_->dockWidget(second)->isFloating());

    ct::ImageCanvas::ViewState state = manager_->window(second)->canvas()->viewState();
    state.zoom = 1.75;
    state.invert = true;
    manager_->window(second)->canvas()->setViewState(state);

    const QString layout = tempDir_.filePath(QStringLiteral("floating.json"));
    QString message;
    ASSERT_TRUE(manager_->saveWorkspace(layout, &message))
        << message.toStdString();
    manager_->closeAllImages();
    ASSERT_TRUE(manager_->restoreWorkspace(layout, &message))
        << message.toStdString();

    EXPECT_EQ(manager_->imageCount(), 2);
    ASSERT_TRUE(manager_->dockWidget(first));
    ASSERT_TRUE(manager_->dockWidget(second));
    EXPECT_TRUE(manager_->dockWidget(first)->isFloating());
    EXPECT_TRUE(manager_->dockWidget(second)->isFloating());
    EXPECT_TRUE(manager_->window(first)->hasImage());
    EXPECT_TRUE(manager_->window(second)->hasImage());
    EXPECT_NEAR(manager_->window(second)->canvas()->viewState().zoom, 1.75, 1e-6);
    EXPECT_TRUE(manager_->window(second)->canvas()->viewState().invert);
}

TEST_F(WorkspaceTest, MissingImageResourceRestoresAsErrorWindow) {
    const QString id = open(0, QStringLiteral("缺失图像"));
    const QString layout = tempDir_.filePath(QStringLiteral("missing.json"));
    QString message;
    ASSERT_TRUE(manager_->saveWorkspace(layout, &message));
    manager_->closeAllImages();
    ASSERT_TRUE(QFile::remove(samples_.at(0)));

    ASSERT_TRUE(manager_->restoreWorkspace(layout, &message))
        << message.toStdString();
    EXPECT_EQ(manager_->imageCount(), 1);
    auto *window = manager_->window(id);
    ASSERT_TRUE(window);
    EXPECT_FALSE(window->hasImage());
    EXPECT_TRUE(window->hasError());
    EXPECT_TRUE(message.contains(QStringLiteral("缺失图像")))
        << message.toStdString();
}

TEST_F(WorkspaceTest, RepeatedOperationsDoNotLoseWindowsOrCrash) {
    for (int iteration = 0; iteration < 20; ++iteration) {
        const auto result = manager_->openImageFile(samples_.at(iteration % 4),
                                                    QStringLiteral("循环"));
        ASSERT_TRUE(result.ok()) << result.error.toStdString();
        ASSERT_EQ(manager_->imageCount(), 1);
        manager_->activateImage(result.id);
        manager_->splitCurrentHorizontally();
        manager_->floatCurrentImage();
        manager_->redockCurrentImage();
        manager_->closeCurrentImage();
        EXPECT_EQ(manager_->imageCount(), 0);
        EXPECT_TRUE(manager_->activeImageId().isEmpty());
    }
}

TEST_F(WorkspaceTest, CloseAllIsIdempotent) {
    open(0, QStringLiteral("图像 A"));
    open(1, QStringLiteral("图像 B"));
    manager_->closeAllImages();
    EXPECT_EQ(manager_->imageCount(), 0);
    manager_->closeAllImages();
    EXPECT_EQ(manager_->imageCount(), 0);
    manager_->closeCurrentImage();
    EXPECT_EQ(manager_->imageCount(), 0);
}

TEST_F(WorkspaceTest, PinTabMovesLeftAndSurvivesCloseAll) {
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    open(2, QStringLiteral("图像 C"));
    ASSERT_TRUE(manager_->setImagePinned(second, true));
    EXPECT_TRUE(manager_->isImagePinned(second));

    auto *pinnedDock = manager_->dockWidget(second);
    ASSERT_TRUE(pinnedDock);
    auto *area = pinnedDock->dockAreaWidget();
    ASSERT_TRUE(area);
    ASSERT_GT(area->dockWidgetsCount(), 1);
    EXPECT_EQ(area->dockWidget(0), pinnedDock);

    auto *tab = qobject_cast<ct::StudioDockWidgetTab *>(pinnedDock->tabWidget());
    ASSERT_TRUE(tab);
    EXPECT_TRUE(tab->isPinned());
    EXPECT_FALSE(tab->pinButton()->isHidden());

    manager_->closeAllImages();
    EXPECT_EQ(manager_->imageCount(), 1);
    EXPECT_TRUE(manager_->dockWidget(second));
    EXPECT_FALSE(manager_->dockWidget(first));

    manager_->closeAllImages(true);
    EXPECT_EQ(manager_->imageCount(), 0);
}

TEST_F(WorkspaceTest, PinStatePersistsInLayout) {
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    open(2, QStringLiteral("图像 C"));
    ASSERT_TRUE(manager_->setImagePinned(second, true));

    const QString layout = tempDir_.filePath(QStringLiteral("pinned.json"));
    QString message;
    ASSERT_TRUE(manager_->saveWorkspace(layout, &message))
        << message.toStdString();
    manager_->closeAllImages(true);
    ASSERT_EQ(manager_->imageCount(), 0);
    ASSERT_TRUE(manager_->restoreWorkspace(layout, &message))
        << message.toStdString();

    EXPECT_EQ(manager_->imageCount(), 3);
    EXPECT_TRUE(manager_->isImagePinned(second));
    auto *dock = manager_->dockWidget(second);
    ASSERT_TRUE(dock);
    auto *area = dock->dockAreaWidget();
    ASSERT_TRUE(area);
    EXPECT_EQ(area->dockWidget(0), dock);
    EXPECT_FALSE(manager_->isImagePinned(first));
}

TEST_F(WorkspaceTest, PinMultipleTabsKeepPinOrder) {
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    const QString third = open(2, QStringLiteral("图像 C"));
    ASSERT_TRUE(manager_->setImagePinned(third, true));
    ASSERT_TRUE(manager_->setImagePinned(second, true));

    auto *area = manager_->dockWidget(third)->dockAreaWidget();
    ASSERT_TRUE(area);
    ASSERT_GE(area->dockWidgetsCount(), 3);
    EXPECT_EQ(area->dockWidget(0), manager_->dockWidget(third));
    EXPECT_EQ(area->dockWidget(1), manager_->dockWidget(second));

    manager_->closeAllImages();
    EXPECT_EQ(manager_->imageCount(), 2);
    EXPECT_TRUE(manager_->dockWidget(second));
    EXPECT_TRUE(manager_->dockWidget(third));
    EXPECT_FALSE(manager_->dockWidget(first));
    EXPECT_TRUE(manager_->isImagePinned(second));
    ASSERT_TRUE(manager_->dockWidget(second));
    EXPECT_FALSE(manager_->dockWidget(second)->isClosed());

    EXPECT_FALSE(manager_->setImagePinned(second, false));
    EXPECT_FALSE(manager_->isImagePinned(second));
    manager_->closeAllImages();
    EXPECT_EQ(manager_->imageCount(), 1);
    EXPECT_TRUE(manager_->dockWidget(third));
    manager_->closeAllImages(true);
}

TEST_F(WorkspaceTest, DraggingPinnedTabsChangesTheirOrderAndRestoresIt) {
    dockManager_->resize(1200, 800);
    dockManager_->show();
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    const QString third = open(2, QStringLiteral("图像 C"));
    ASSERT_TRUE(manager_->setImagePinned(first, true));
    ASSERT_TRUE(manager_->setImagePinned(second, true));
    QCoreApplication::processEvents();
    auto *area = manager_->dockWidget(first)->dockAreaWidget();
    ASSERT_TRUE(area);
    auto *bar = area->titleBar()->tabBar();
    ASSERT_EQ(bar->count(), 3);
    ASSERT_EQ(bar->tab(0), manager_->dockWidget(first)->tabWidget());
    ASSERT_EQ(bar->tab(1), manager_->dockWidget(second)->tabWidget());

    auto *moving = bar->tab(0);
    const QPoint start = moving->rect().center();
    const QPoint targetGlobal = bar->tab(1)->mapToGlobal(
        bar->tab(1)->rect().center());
    const auto sendMouse = [moving](QEvent::Type type, const QPoint &global,
                                    Qt::MouseButtons buttons) {
        const QPoint local = moving->mapFromGlobal(global);
        QMouseEvent event(type, QPointF(local), QPointF(global),
                          Qt::LeftButton, buttons, Qt::NoModifier);
        QApplication::sendEvent(moving, &event);
    };
    const QPoint startGlobal = moving->mapToGlobal(start);
    sendMouse(QEvent::MouseButtonPress, startGlobal, Qt::LeftButton);
    sendMouse(QEvent::MouseMove, startGlobal + QPoint(18, 0), Qt::LeftButton);
    sendMouse(QEvent::MouseMove, targetGlobal, Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, targetGlobal, Qt::NoButton);
    QCoreApplication::processEvents();

    EXPECT_EQ(bar->tab(0), manager_->dockWidget(second)->tabWidget());
    EXPECT_EQ(bar->tab(1), manager_->dockWidget(first)->tabWidget());
    EXPECT_EQ(bar->tab(2), manager_->dockWidget(third)->tabWidget());
    EXPECT_EQ(manager_->pinnedImageIds(), (QStringList{second, first}));
    for (int i = 0; i < bar->count(); ++i)
        EXPECT_EQ(bar->tab(i), area->dockWidget(i)->tabWidget());

    const QString layout = tempDir_.filePath(QStringLiteral("reordered-pins.json"));
    QString message;
    ASSERT_TRUE(manager_->saveWorkspace(layout, &message))
        << message.toStdString();
    manager_->closeAllImages(true);
    ASSERT_TRUE(manager_->restoreWorkspace(layout, &message))
        << message.toStdString();
    area = manager_->dockWidget(first)->dockAreaWidget();
    ASSERT_TRUE(area);
    EXPECT_EQ(area->dockWidget(0), manager_->dockWidget(second));
    EXPECT_EQ(area->dockWidget(1), manager_->dockWidget(first));
    EXPECT_EQ(area->dockWidget(2), manager_->dockWidget(third));
    EXPECT_EQ(manager_->pinnedImageIds(), (QStringList{second, first}));
}

TEST_F(WorkspaceTest, MovingPinnedTabClearsPreviousFocusOutline) {
    dockManager_->resize(1200, 800);
    dockManager_->show();
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    ASSERT_TRUE(manager_->setImagePinned(first, true));
    ASSERT_TRUE(manager_->setImagePinned(second, true));
    QCoreApplication::processEvents();
    auto *area = manager_->dockWidget(first)->dockAreaWidget();
    ASSERT_TRUE(area);
    ct::DockFocusFrame focus(dockManager_.get(), innerDockManager_);
    focus.focusArea(area);
    QCoreApplication::processEvents();
    auto *outline = area->findChild<QWidget *>(QStringLiteral("DockFocusOutline"));
    ASSERT_TRUE(outline);
    auto *bar = area->titleBar()->tabBar();
    auto *moving = bar->tab(0);
    const QRect oldTab(moving->mapTo(area, QPoint()), moving->size());
    const QPoint targetGlobal = bar->tab(1)->mapToGlobal(
        bar->tab(1)->rect().center());
    moving->moved(targetGlobal);
    QCoreApplication::processEvents();
    ASSERT_EQ(focus.activeArea(), area);
    const QRect newTab(moving->mapTo(area, QPoint()), moving->size());
    ASSERT_NE(oldTab.center().x(), newTab.center().x());
    const QImage painted = outline->grab().toImage();
    const qreal dpr = painted.devicePixelRatio();
    const auto alphaAt = [&](int x, int y) {
        return painted.pixelColor(qRound(x * dpr), qRound(y * dpr)).alpha();
    };
    EXPECT_EQ(alphaAt(oldTab.center().x(), oldTab.top()), 0);
    EXPECT_GT(alphaAt(newTab.center().x(), newTab.top()), 0);
}

TEST_F(WorkspaceTest, RedockedUnpinnedTabStaysAfterPinnedTabs) {
    dockManager_->resize(1200, 800);
    dockManager_->show();
    QCoreApplication::processEvents();
    const QString first = open(0, QStringLiteral("图像 A"));
    const QString second = open(1, QStringLiteral("图像 B"));
    const QString third = open(2, QStringLiteral("图像 C"));
    ASSERT_TRUE(manager_->setImagePinned(first, true));
    ASSERT_TRUE(manager_->setImagePinned(second, true));
    ASSERT_TRUE(manager_->activateImage(third));
    ASSERT_TRUE(manager_->floatCurrentImage());
    auto *area = manager_->dockWidget(first)->dockAreaWidget();
    ASSERT_TRUE(area);
    // ADS can insert a floating tab at index zero during a center drop.
    innerDockManager_->addDockWidgetTabToArea(manager_->dockWidget(third), area, 0);
    QCoreApplication::processEvents();
    ASSERT_EQ(area->dockWidgetsCount(), 3);
    EXPECT_EQ(area->dockWidget(0), manager_->dockWidget(first));
    EXPECT_EQ(area->dockWidget(1), manager_->dockWidget(second));
    EXPECT_EQ(area->dockWidget(2), manager_->dockWidget(third));
    for (int i = 0; i < area->dockWidgetsCount(); ++i)
        EXPECT_EQ(area->titleBar()->tabBar()->tab(i), area->dockWidget(i)->tabWidget());

    auto *pinnedTab = qobject_cast<ct::StudioDockWidgetTab *>(
        manager_->dockWidget(first)->tabWidget());
    auto *looseTab = qobject_cast<ct::StudioDockWidgetTab *>(
        manager_->dockWidget(third)->tabWidget());
    ASSERT_TRUE(pinnedTab);
    ASSERT_TRUE(looseTab);
    EXPECT_FALSE(pinnedTab->pinButton()->icon().isNull());
    EXPECT_FALSE(looseTab->pinButton()->icon().isNull());
    EXPECT_NE(pinnedTab->pinButton()->icon().pixmap(16).toImage(),
              looseTab->pinButton()->icon().pixmap(16).toImage());
    ASSERT_TRUE(manager_->activateImage(first));
    QCoreApplication::processEvents();
    auto *label = pinnedTab->findChild<QLabel *>(QStringLiteral("dockWidgetTabLabel"));
    auto *close = pinnedTab->findChild<QWidget *>(QStringLiteral("tabCloseButton"));
    ASSERT_TRUE(label);
    ASSERT_TRUE(close);
    auto *tabLayout = qobject_cast<QBoxLayout *>(pinnedTab->layout());
    ASSERT_TRUE(tabLayout);
    EXPECT_LT(tabLayout->indexOf(label), tabLayout->indexOf(pinnedTab->pinButton()));
    EXPECT_EQ(tabLayout->indexOf(pinnedTab->pinButton()) + 1,
              tabLayout->indexOf(close));
    EXPECT_LE(label->geometry().right(), pinnedTab->pinButton()->geometry().left());

    for (int n = 0; n < 4; ++n) {
        ASSERT_TRUE(manager_->setImagePinned(third, true));
        EXPECT_FALSE(manager_->setImagePinned(third, false));
        QCoreApplication::processEvents();
        ASSERT_EQ(area->dockWidgetsCount(), 3);
        ASSERT_EQ(area->titleBar()->tabBar()->count(), 3);
        for (int i = 0; i < area->dockWidgetsCount(); ++i)
            EXPECT_EQ(area->titleBar()->tabBar()->tab(i),
                      area->dockWidget(i)->tabWidget());
    }
    int clickCount = 0;
    QObject::connect(area->titleBar()->tabBar(),
                     &ads::CDockAreaTabBar::tabBarClicked,
                     area, [&clickCount](int) { ++clickCount; });
    pinnedTab->clicked();
    EXPECT_EQ(clickCount, 1);
    auto *bar = area->titleBar()->tabBar();
    for (int i = 1; i < bar->count(); ++i) {
        auto *previous = bar->tab(i - 1);
        auto *current = bar->tab(i);
        ASSERT_TRUE(previous);
        ASSERT_TRUE(current);
        EXPECT_LE(previous->geometry().right(), current->geometry().left());
    }
}

TEST_F(WorkspaceTest, CopyImagePathUsesClipboard) {
    auto *clipboard = QGuiApplication::clipboard();
    clipboard->setText(QStringLiteral("ctstudio-clipboard-preflight"));
    QCoreApplication::processEvents();
    if (clipboard->text() != QStringLiteral("ctstudio-clipboard-preflight"))
        GTEST_SKIP() << "System clipboard is unavailable in this desktop session";
    const QString id = open(0, QStringLiteral("图像 A"));
    auto *win = manager_->window(id);
    ASSERT_TRUE(win);
    clipboard->setText(win->sourcePath());
    QCoreApplication::processEvents();
    if (clipboard->text() != win->sourcePath())
        GTEST_SKIP() << "System clipboard cannot retain the image path in this desktop session";
    ASSERT_TRUE(manager_->copyImagePath(id));
    QCoreApplication::processEvents();
    EXPECT_EQ(QGuiApplication::clipboard()->text(), win->sourcePath());
}

TEST_F(WorkspaceTest, SaveImageWritesSourceAndDisplayAndRejectsSourcePath) {
    const QString id = open(0, QStringLiteral("图像 A"));
    auto *win = manager_->window(id);
    ASSERT_TRUE(win);
    ASSERT_TRUE(win->hasImage());

    const QString rawPath = tempDir_.filePath(QStringLiteral("raw.png"));
    QString error;
    ASSERT_TRUE(win->saveImageToPath(rawPath,
                                     ct::ImageSaveContent::SourcePixels,
                                     &error))
        << error.toStdString();
    QImageReader rawReader(rawPath);
    const QImage raw = rawReader.read();
    EXPECT_FALSE(raw.isNull());
    EXPECT_EQ(raw.size(), win->canvas()->imageSize());

    ct::ImageCanvas::ViewState state = win->canvas()->viewState();
    state.gamma = 2.0;
    state.invert = true;
    win->canvas()->setViewState(state);
    const QString displayPath =
        tempDir_.filePath(QStringLiteral("display.png"));
    ASSERT_TRUE(win->saveImageToPath(displayPath,
                                     ct::ImageSaveContent::DisplayedImage,
                                     &error))
        << error.toStdString();
    QImageReader displayReader(displayPath);
    const QImage display = displayReader.read();
    EXPECT_FALSE(display.isNull());
    EXPECT_EQ(display.size(), win->canvas()->imageSize());

    EXPECT_FALSE(win->saveImageToPath(win->sourcePath(),
                                      ct::ImageSaveContent::SourcePixels,
                                      &error));
    EXPECT_FALSE(error.isEmpty());
}

TEST_F(WorkspaceTest, AreaTitleBarReleaseOverToolAreaCancels) {
    const QString id = open(0, QStringLiteral("图像 A"));
    dockManager_->resize(1000, 700);
    dockManager_->show();
    QCoreApplication::processEvents();

    auto *dock = manager_->dockWidget(id);
    ASSERT_TRUE(dock);
    auto *area = dock->dockAreaWidget();
    ASSERT_TRUE(area);
    auto *titleBar = area->titleBar();
    ASSERT_TRUE(titleBar);
    auto *toolArea = toolDock_->dockAreaWidget();
    ASSERT_TRUE(toolArea);

    const QPoint localPress(titleBar->width() - 8, titleBar->height() / 2);
    const QPoint globalPress = titleBar->mapToGlobal(localPress);
    QMouseEvent press(QEvent::MouseButtonPress, localPress, globalPress,
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(titleBar, &press);
    const QPoint localMove = localPress + QPoint(0, 40);
    const QPoint globalMove = globalPress + QPoint(0, 40);
    QMouseEvent move(QEvent::MouseMove, localMove, globalMove, Qt::NoButton,
                     Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(titleBar, &move);
    QCoreApplication::processEvents();
    // The title bar creates its drag preview while handling the first move.
    // A second move lets the application-level guard observe it.
    QMouseEvent move2(QEvent::MouseMove, localMove + QPoint(0, 5),
                      globalMove + QPoint(0, 5), Qt::NoButton,
                      Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(titleBar, &move2);
    QCoreApplication::processEvents();
    EXPECT_TRUE(dropPolicy_->isImageDragActive());

    const QPoint toolGlobal = toolArea->mapToGlobal(toolArea->rect().center());
    const QPoint localRelease = titleBar->mapFromGlobal(toolGlobal);
    QMouseEvent release(QEvent::MouseButtonRelease, localRelease, toolGlobal,
                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(titleBar, &release);
    QCoreApplication::processEvents();

    dropPolicy_->endImageDragSession();
    EXPECT_FALSE(dock->isFloating());
    EXPECT_EQ(dock->dockAreaWidget(), area);
    EXPECT_EQ(dock->dockContainer(), innerDockManager_);
}

TEST_F(WorkspaceTest, ToolAreaReleaseCancelsTabDrag) {
    const QString id = open(0, QStringLiteral("图像 A"));
    dockManager_->resize(900, 600);
    dockManager_->show();
    QCoreApplication::processEvents();

    auto *dock = manager_->dockWidget(id);
    ASSERT_TRUE(dock);
    auto *tab = dock->tabWidget();
    auto *originalArea = dock->dockAreaWidget();
    auto *toolArea = toolDock_->dockAreaWidget();
    ASSERT_TRUE(tab);
    ASSERT_TRUE(originalArea);
    ASSERT_TRUE(toolArea);
    ASSERT_NE(originalArea, toolArea);

    const QPoint tabCenter = tab->rect().center();
    const QPoint tabGlobal = tab->mapToGlobal(tabCenter);
    QMouseEvent press(QEvent::MouseButtonPress, tabCenter, tabGlobal,
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(tab, &press);
    QMouseEvent move(QEvent::MouseMove, tabCenter + QPoint(0, 40),
                     tabGlobal + QPoint(0, 40), Qt::NoButton, Qt::LeftButton,
                     Qt::NoModifier);
    QCoreApplication::sendEvent(tab, &move);
    QCoreApplication::processEvents();
    EXPECT_EQ(tab->dragState(), ads::DraggingFloatingWidget);

    const QPoint toolGlobal =
        toolArea->mapToGlobal(toolArea->rect().center());
    const QPoint localRelease = tab->mapFromGlobal(toolGlobal);
    QMouseEvent release(QEvent::MouseButtonRelease, localRelease, toolGlobal,
                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(tab, &release);
    QCoreApplication::processEvents();

    EXPECT_EQ(tab->dragState(), ads::DraggingInactive);
    EXPECT_FALSE(dock->isFloating());
    EXPECT_EQ(dock->dockAreaWidget(), originalArea);
    EXPECT_EQ(dock->dockContainer(), innerDockManager_);
}

TEST(ImageWindowTest, ScrollbarsTrackCanvasPanAndFit) {
    ct::ImageWindow window(QStringLiteral("scroll-test"));
    window.resize(460, 340);
    window.show();
    QCoreApplication::processEvents();
    QString error;
    ASSERT_TRUE(window.openSample(0, &error)) << error.toStdString();
    QCoreApplication::processEvents();
    window.canvas()->actualSize();
    QCoreApplication::processEvents();

    auto *vertical =
        window.findChild<QScrollBar *>(QStringLiteral("ImageVerticalScrollBar"));
    auto *horizontal = window.findChild<QScrollBar *>(
        QStringLiteral("ImageHorizontalScrollBar"));
    ASSERT_TRUE(vertical);
    ASSERT_TRUE(horizontal);
    EXPECT_TRUE(vertical->isVisible());
    EXPECT_TRUE(horizontal->isVisible());
    ASSERT_GT(vertical->maximum(), 0);
    ASSERT_GT(horizontal->maximum(), 0);

    vertical->setValue(vertical->minimum());
    QCoreApplication::processEvents();
    EXPECT_NEAR(window.canvas()->pan().y(),
                vertical->maximum() * 0.5, 2.0);

    window.canvas()->fitToWindow();
    QCoreApplication::processEvents();
    EXPECT_EQ(vertical->maximum(), 0);
    EXPECT_EQ(horizontal->maximum(), 0);
    window.close();
}

TEST(LoggingSinkTest, CallbackSinkReceivesFormattedEntries) {
    std::vector<ct::logging::Entry> entries;
    const auto sink = ct::logging::addSink(
        [&](const ct::logging::Entry &entry) { entries.push_back(entry); });
    ct::logging::info("unit-test", "hello {}", 42);
    ct::logging::removeSink(sink);

    bool found = false;
    for (const auto &entry : entries) {
        if (entry.category == "unit-test" && entry.message == "hello 42") {
            found = true;
        }
    }
    EXPECT_TRUE(found);
}

TEST(ImageCanvasTest, LoadsGrayscale16AndKeepsRawWindowRange) {
    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());
    QImage image(64, 32, QImage::Format_Grayscale16);
    image.fill(0);
    for (int y = 0; y < image.height(); ++y) {
        auto *line = reinterpret_cast<quint16 *>(image.scanLine(y));
        for (int x = 0; x < image.width(); ++x) {
            line[x] = static_cast<quint16>(x * 1000 + y);
        }
    }
    const QString path = tempDir.filePath(QStringLiteral("gray16.png"));
    ASSERT_TRUE(image.save(path, "PNG"));

    ct::ImageCanvas canvas;
    QString error;
    ASSERT_TRUE(canvas.loadImage(path, &error)) << error.toStdString();
    EXPECT_EQ(canvas.formatDescription(), QStringLiteral("Mono16"));
    EXPECT_DOUBLE_EQ(canvas.maximumRawValue(), 65535.0);
    EXPECT_EQ(canvas.imageSize(), QSize(64, 32));

    ct::ImageCanvas::ViewState state;
    state.zoom = 3.0;
    state.panX = 11.0;
    state.panY = -7.0;
    state.center = 20000.0;
    state.width = 30000.0;
    state.gamma = 1.8;
    state.invert = true;
    canvas.setViewState(state, false);
    const auto restored = canvas.viewState();
    EXPECT_DOUBLE_EQ(restored.zoom, 3.0);
    EXPECT_DOUBLE_EQ(restored.center, 20000.0);
    EXPECT_DOUBLE_EQ(restored.width, 30000.0);
    EXPECT_DOUBLE_EQ(restored.gamma, 1.8);
    EXPECT_TRUE(restored.invert);
}

TEST_F(WorkspaceTest, FocusModeRestoresSplitAndSavesOriginalLayout) {
    const QString first = open(0);
    const QString second = open(1);
    ASSERT_TRUE(manager_->activateImage(second));
    ASSERT_TRUE(manager_->splitCurrentHorizontally());
    const QByteArray original = innerDockManager_->saveState();
    auto *firstWindow = manager_->window(first);
    ASSERT_NE(firstWindow, nullptr);
    auto view = firstWindow->canvas()->viewState();
    view.gamma = 1.7;
    firstWindow->canvas()->setViewState(view);

    ASSERT_TRUE(manager_->activateImage(first));
    ASSERT_TRUE(manager_->toggleFocusMode());
    EXPECT_TRUE(manager_->isFocusMode());
    EXPECT_TRUE(manager_->dockWidget(second)->dockAreaWidget()->isHidden());
    const QString layoutPath = tempDir_.filePath(QStringLiteral("focus.json"));
    QString error;
    ASSERT_TRUE(manager_->saveWorkspace(layoutPath, &error)) << error.toStdString();
    QFile file(layoutPath);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto root = QJsonDocument::fromJson(file.readAll()).object();
    EXPECT_EQ(QByteArray::fromBase64(root.value(QStringLiteral("imageDockState"))
                                         .toString().toLatin1()), original);

    manager_->exitFocusMode();
    EXPECT_FALSE(manager_->isFocusMode());
    EXPECT_FALSE(manager_->dockWidget(second)->isClosed());
    EXPECT_NE(manager_->dockWidget(first)->dockAreaWidget(),
              manager_->dockWidget(second)->dockAreaWidget());
    EXPECT_EQ(manager_->activeImageId(), first);
    EXPECT_DOUBLE_EQ(firstWindow->canvas()->viewState().gamma, 1.7);
    ASSERT_TRUE(manager_->toggleFocusMode());
    manager_->dockWidget(first)->requestCloseDockWidget();
    EXPECT_FALSE(manager_->isFocusMode());
    EXPECT_EQ(manager_->imageCount(), 1);
    EXPECT_NE(manager_->dockWidget(second), nullptr);
}

TEST(IconManagerTest, CatalogueAndThemeModes) {
    auto &icons = ct::IconManager::instance();
    QDirIterator files(icons.iconDirectory(), {QStringLiteral("*.svg")},
                       QDir::Files, QDirIterator::Subdirectories);
    int svgCount = 0;
    while (files.hasNext()) { files.next(); ++svgCount; }
    EXPECT_EQ(svgCount, 21847);
    ASSERT_TRUE(icons.hasIcon(QStringLiteral("add")));
    ASSERT_FALSE(icons.hasIcon(QStringLiteral("missing_fluent_icon")));
    icons.setDark(true);
    const QIcon dark = icons.icon(QStringLiteral("add"));
    ASSERT_FALSE(dark.isNull());
    EXPECT_EQ(dark.cacheKey(), icons.icon(QStringLiteral("add")).cacheKey());
    icons.setDark(false);
    const QIcon light = icons.icon(QStringLiteral("add"));
    ASSERT_FALSE(light.isNull());
    EXPECT_NE(dark.cacheKey(), light.cacheKey());
    EXPECT_FALSE(light.pixmap(20, 20, QIcon::Disabled).isNull());
    const auto sampleColor = [](const QIcon &icon, QIcon::Mode mode) {
        const QImage image = icon.pixmap(20, 20, mode).toImage();
        for (int y = 0; y < image.height(); ++y)
            for (int x = 0; x < image.width(); ++x)
                if (image.pixelColor(x, y).alpha() > 100)
                    return image.pixelColor(x, y).rgb() & 0x00ffffff;
        return QRgb(0);
    };
    EXPECT_NE(sampleColor(light, QIcon::Normal),
              sampleColor(light, QIcon::Disabled));
    EXPECT_NE(sampleColor(light, QIcon::Normal),
              sampleColor(light, QIcon::Selected));

    ct::theme::setMode(1);
    EXPECT_FALSE(ct::theme::isDark());
    EXPECT_EQ(QApplication::palette().color(QPalette::Window), QColor("#F6F6FA"));
    EXPECT_TRUE(ct::theme::dockStyleSheet().contains(
        QStringLiteral("background: #EBE7FA;")));
    ct::theme::setMode(2);
    EXPECT_TRUE(ct::theme::isDark());
    EXPECT_EQ(QApplication::palette().color(QPalette::Window), QColor("#1C1C1C"));
    ct::theme::setMode(0);
}

TEST(AppSettingsTest, NewDefaultsAndRetentionCleanup) {
    auto &settings = ct::AppSettings::instance();
    settings.reset();
    EXPECT_EQ(settings.fontScale(), 100);
    EXPECT_EQ(settings.interfaceDensity(), 1);
    EXPECT_EQ(settings.exportFormat(), QStringLiteral("png"));
    EXPECT_EQ(settings.exportContent(), 0);
    EXPECT_EQ(settings.logRetentionDays(), 30);
    settings.setFontScale(125);
    settings.setInterfaceDensity(2);
    settings.setExportFormat(QStringLiteral("tiff"));
    settings.setLogRetentionDays(7);
    settings.save();
    EXPECT_EQ(settings.fontScale(), 125);
    EXPECT_EQ(settings.interfaceDensity(), 2);
    EXPECT_EQ(settings.exportFormat(), QStringLiteral("tiff"));
    EXPECT_EQ(settings.logRetentionDays(), 7);
    settings.reset();

    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto root = std::filesystem::path(directory.path().toStdWString());
    const auto oldLog = root / "CTStudio.log.1";
    const auto freshLog = root / "CTStudio.log";
    const auto unrelated = root / "other.log";
    for (const auto &path : {oldLog, freshLog, unrelated}) {
        QFile file(QString::fromStdWString(path.wstring()));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    }
    std::filesystem::last_write_time(oldLog,
        std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 40));
    std::filesystem::last_write_time(unrelated,
        std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 40));
    EXPECT_EQ(ct::logging::pruneOldFiles(root, "CTStudio", 30), 1u);
    EXPECT_FALSE(std::filesystem::exists(oldLog));
    EXPECT_TRUE(std::filesystem::exists(freshLog));
    EXPECT_TRUE(std::filesystem::exists(unrelated));
}

TEST(SettingsDialogTest, PreviewCancelAndInvalidDirectory) {
    auto &settings = ct::AppSettings::instance();
    settings.reset();
    settings.setThemeMode(ct::AppSettings::ThemeMode::Dark);
    ct::theme::setMode(2);
    ct::SettingsDialog dialog;
    auto *font = dialog.findChild<QComboBox *>(QStringLiteral("SettingsFontScale"));
    auto *theme = dialog.findChild<QComboBox *>(QStringLiteral("SettingsTheme"));
    auto *openDir = dialog.findChild<QLineEdit *>(QStringLiteral("SettingsOpenDirectory"));
    auto *buttons = dialog.findChild<QDialogButtonBox *>();
    ASSERT_TRUE(font && theme && openDir && buttons);
    dialog.show();
    font->setCurrentIndex(font->findData(125));
    theme->setCurrentIndex(theme->findData(1));
    EXPECT_EQ(settings.fontScale(), 125);
    EXPECT_NEAR(QApplication::font().pointSizeF(), 13.75, 0.1);
    EXPECT_FALSE(ct::theme::isDark());
    openDir->setText(QStringLiteral("Z:/CTStudio/nonexistent-directory"));
    QTimer::singleShot(0, &dialog, [] {
        if (auto *warning = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            warning->accept();
    });
    buttons->button(QDialogButtonBox::Ok)->click();
    EXPECT_TRUE(dialog.isVisible());
    static_cast<QDialog &>(dialog).reject();
    EXPECT_EQ(settings.fontScale(), 100);
    EXPECT_NEAR(QApplication::font().pointSizeF(), 11.0, 0.1);
    EXPECT_TRUE(ct::theme::isDark());
    settings.reset();
    ct::theme::setMode(0);
}

TEST(NotificationManagerTest, DisabledSettingSuppressesSystemMessage) {
    auto &settings = ct::AppSettings::instance();
    const bool previous = settings.notificationsEnabled();
    settings.setNotificationsEnabled(false);
    EXPECT_FALSE(ct::NotificationManager::instance().notify(
        QStringLiteral("测试"), QStringLiteral("不应发送")));
    settings.setNotificationsEnabled(previous);
}

TEST(ImageSettingsTest, ExportDefaultsReachSaveDialog) {
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto &settings = ct::AppSettings::instance();
    settings.reset();
    settings.setExportDirectory(directory.path());
    settings.setExportFormat(QStringLiteral("tiff"));
    settings.setExportContent(1);
    ct::ImageWindow window(QStringLiteral("export-default-test"));
    const QString path = window.suggestedSavePath();
    EXPECT_EQ(QFileInfo(path).absolutePath(), directory.path());
    EXPECT_TRUE(path.endsWith(QStringLiteral(".tif")));
    ct::ImageSaveDialog dialog(path, QString());
    EXPECT_EQ(dialog.contentMode(), ct::ImageSaveContent::DisplayedImage);
    settings.reset();
}

TEST(CommandSearchTest, MatchesTooltipShortcutAndPageAndRunsExistingAction) {
    ct::CommandSearch search;
    QAction open(QStringLiteral("打开图像"), &search);
    open.setToolTip(QStringLiteral("选择本地图像文件"));
    open.setShortcut(QKeySequence(QStringLiteral("Ctrl+O")));
    QAction disabled(QStringLiteral("关闭图像"), &search);
    disabled.setEnabled(false);
    int executions = 0;
    QObject::connect(&open, &QAction::triggered, &search, [&executions]() { ++executions; });
    search.addCommand(&open, QStringLiteral("文件"));
    search.addCommand(&disabled, QStringLiteral("图像"));
    EXPECT_TRUE(search.matches(QStringLiteral("本地")).contains(QStringLiteral("打开图像")));
    EXPECT_TRUE(search.matches(QStringLiteral("Ctrl+O")).contains(QStringLiteral("打开图像")));
    EXPECT_TRUE(search.matches(QStringLiteral("文件")).contains(QStringLiteral("打开图像")));
    search.setQuery(QStringLiteral("关闭"));
    EXPECT_FALSE(search.executeResult(0));
    search.setQuery(QStringLiteral("打开"));
    EXPECT_TRUE(search.executeResult(0));
    EXPECT_EQ(executions, 1);
}

} // namespace
