#include "AppSettings.h"
#include "CtModules.h"
#include "i18n/TranslatorLoader.h"
#include "ui/components/FileExplorerPanel.h"
#include "ui/components/ImageCanvas.h"
#include "ui/dialogs/AdvancedImageDialogs.h"
#include "ui/dialogs/DisplayAnalysisDialogs.h"
#include "ui/dialogs/ImageToolDialogs.h"
#include "ui/dialogs/SettingsDialog.h"
#include "ui/windows/ImageWindow.h"
#include "Logging.h"
#include "ui/windows/SplashScreen.h"
#include "ui/theme/ThemeManager.h"
#include "io/CtImageCodec.h"
#include "processing/CalibrationAlgorithms.h"
#include "processing/CvQtBridge.h"
#include "processing/FrequencyAndMultiImage.h"
#include "processing/ImageFilterFramework.h"
#include "processing/ItkAlgorithms.h"
#include "processing/MetrologyFramework.h"
#include "processing/ProcessingPresetStore.h"
#include "imaging/ImageProcessingRuntime.h"

#include <DockManager.h>
#include <DockWidget.h>
#include <workbench/CommandRegistry.h>
#include <workbench/WorkbenchShell.h>

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QThread>
#include <QFile>
#include <QFileSystemModel>
#include <QImage>
#include <QMouseEvent>
#include <QScopeGuard>
#include <QSpinBox>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTreeView>
#include <QPushButton>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <memory>
#include <random>
#include <vector>
#include <atomic>
#include <future>
#include <thread>

namespace {

constexpr double kPi = 3.14159265358979323846;

workbench::ApplicationInfo testAppInfo(const QString &id) {
    return {QStringLiteral("ct-imgproc-tests"), id,
            QStringLiteral("CTStudio ImgProc Test"), QStringLiteral("1.0"), {},
            QStringLiteral("#4F94FF")};
}

// Synthetic 16-bit CT phantom: uniform dark background (10000), bright metal bar
// [x0, x1] x [y0, y1] (50000), optional Gaussian noise sigma.
cv::Mat makeStepPhantom16(int w, int h, int x0, int x1, int y0, int y1,
                          double noiseSigma, std::uint32_t seed = 42) {
    cv::Mat img(h, w, CV_16UC1, cv::Scalar(10000));
    cv::rectangle(img, cv::Rect(x0, y0, x1 - x0, y1 - y0), cv::Scalar(50000), cv::FILLED);
    if (noiseSigma > 0.0) {
        std::mt19937 rng(seed);
        std::normal_distribution<double> dist(0.0, noiseSigma);
        for (int y = 0; y < h; ++y) {
            auto *row = img.ptr<std::uint16_t>(y);
            for (int x = 0; x < w; ++x) {
                const double v = std::clamp(static_cast<double>(row[x]) + dist(rng), 0.0, 65535.0);
                row[x] = static_cast<std::uint16_t>(std::lround(v));
            }
        }
    }
    return img;
}

cv::Mat makeStepPhantom8(int w, int h, int x0, int x1, int y0, int y1,
                         double noiseSigma, std::uint32_t seed = 99) {
    cv::Mat img(h, w, CV_8UC1, cv::Scalar(40));
    cv::rectangle(img, cv::Rect(x0, y0, x1 - x0, y1 - y0), cv::Scalar(210), cv::FILLED);
    if (noiseSigma > 0.0) {
        std::mt19937 rng(seed);
        std::normal_distribution<double> dist(0.0, noiseSigma);
        for (int y = 0; y < h; ++y) {
            auto *row = img.ptr<std::uint8_t>(y);
            for (int x = 0; x < w; ++x) {
                const double v = std::clamp(static_cast<double>(row[x]) + dist(rng), 0.0, 255.0);
                row[x] = static_cast<std::uint8_t>(std::lround(v));
            }
        }
    }
    return img;
}

double roiStdDev(const cv::Mat &img, const cv::Rect &r) {
    cv::Scalar mean, stddev;
    cv::meanStdDev(img(r), mean, stddev);
    return stddev[0];
}

// ============================================================================
// 1. Sub-pixel Auto-Edge Line Measurement (1D Caliper + Steger EdgesSubPix)
// ============================================================================
TEST(CtImageProcessing, LineAutoEdgeSubpixelAccuracy16BitAndModes) {
    // True object spans x in [60, 140) -> true width = 80.0 px, noisy 16-bit sigma = 1200
    const cv::Mat img16 = makeStepPhantom16(200, 140, 60, 140, 30, 110, 1200.0, 123);

    // Mode 1: OpenCV 1D rotated-strip sub-pixel caliper
    {
        ct::proc::EdgeDetectOptions opts;
        opts.enabled = true;
        opts.mode = ct::proc::EdgeDetectorMode::Caliper1D;
        opts.bandWidthPx = 9;
        opts.smoothSigma = 1.5;
        opts.gradientThresholdRatio = 0.25;
        opts.polarity = ct::proc::EdgePolarity::Any;

        QPointF e1, e2;
        ASSERT_TRUE(ct::proc::detectLineSubpixelEdges(
            img16, QPointF(25.0, 70.0), QPointF(175.0, 70.0), opts, &e1, &e2));
        const double dist = std::hypot(e2.x() - e1.x(), e2.y() - e1.y());
        EXPECT_NEAR(dist, 80.0, 1.0) << "e1=" << e1.x() << ", e2=" << e2.x();
    }

    // Mode 2: Steger EdgesSubPix (GitHub songyuncen/EdgesSubPix BSD-3-Clause)
    {
        ct::proc::EdgeDetectOptions opts;
        opts.enabled = true;
        opts.mode = ct::proc::EdgeDetectorMode::StegerEdgesSubPix;
        opts.bandWidthPx = 9;
        opts.smoothSigma = 1.5;
        opts.gradientThresholdRatio = 0.25;
        opts.polarity = ct::proc::EdgePolarity::Any;

        QPointF e1, e2;
        ASSERT_TRUE(ct::proc::detectLineSubpixelEdges(
            img16, QPointF(25.0, 70.0), QPointF(175.0, 70.0), opts, &e1, &e2));
        const double dist = std::hypot(e2.x() - e1.x(), e2.y() - e1.y());
        EXPECT_NEAR(dist, 80.0, 1.2) << "Steger e1=" << e1.x() << ", e2=" << e2.x();
    }

    // Uniform image must safely report edgeDetected == false without crashing
    {
        cv::Mat uniform(120, 120, CV_16UC1, cv::Scalar(20000));
        ct::proc::EdgeDetectOptions opts;
        opts.enabled = true;
        QPointF e1, e2;
        EXPECT_FALSE(ct::proc::detectLineSubpixelEdges(
            uniform, QPointF(10.0, 60.0), QPointF(110.0, 60.0), opts, &e1, &e2));
    }
}

// ============================================================================
// 2. Angle & 4 Area Shapes (Circle, Ellipse, Rectangle, Polygon) + ROI + CSV
// ============================================================================
TEST(CtImageProcessing, MetrologyAngleAreasRoiStatsAndCsvExport) {
    const cv::Mat img16 = makeStepPhantom16(240, 240, 40, 200, 40, 200, 0.0);
    const ct::proc::EdgeDetectOptions opts{};

    // Angle: exact 90 degrees (plus 270 reflex)
    ct::proc::MeasurementItem angleItem;
    angleItem.id = 1;
    angleItem.kind = ct::proc::MeasurementKind::Angle;
    angleItem.points = {QPointF(120.0, 40.0), QPointF(120.0, 120.0), QPointF(200.0, 120.0)};
    ct::proc::recomputeMeasurement(angleItem, img16, opts);
    EXPECT_NEAR(angleItem.angleDeg, 90.0, 1e-4);
    EXPECT_NEAR(angleItem.reflexAngleDeg, 270.0, 1e-4);

    // Circle: center (120, 120), radius 30 -> area = pi*900, all interior pixels == 50000
    ct::proc::MeasurementItem circleItem;
    circleItem.id = 2;
    circleItem.kind = ct::proc::MeasurementKind::Circle;
    circleItem.points = {QPointF(120.0, 120.0), QPointF(150.0, 120.0)};
    ct::proc::recomputeMeasurement(circleItem, img16, opts);
    EXPECT_NEAR(circleItem.radiusPx, 30.0, 1e-6);
    EXPECT_NEAR(circleItem.areaPx2, kPi * 900.0, 1e-3);
    EXPECT_TRUE(circleItem.roiStats.valid);
    EXPECT_NEAR(circleItem.roiStats.meanVal, 50000.0, 1e-2);
    EXPECT_NEAR(circleItem.roiStats.stdDev, 0.0, 1e-2);

    // Ellipse: bounding box 80x40 -> a=40, b=20 -> area = pi*800
    ct::proc::MeasurementItem ellipseItem;
    ellipseItem.id = 3;
    ellipseItem.kind = ct::proc::MeasurementKind::Ellipse;
    ellipseItem.points = {QPointF(80.0, 100.0), QPointF(160.0, 140.0)};
    ct::proc::recomputeMeasurement(ellipseItem, img16, opts);
    EXPECT_NEAR(ellipseItem.areaPx2, kPi * 40.0 * 20.0, 1e-3);
    EXPECT_TRUE(ellipseItem.roiStats.valid);
    EXPECT_NEAR(ellipseItem.roiStats.meanVal, 50000.0, 1e-2);

    // Rectangle: 60x40 -> area = 2400, perimeter = 200
    ct::proc::MeasurementItem rectItem;
    rectItem.id = 4;
    rectItem.kind = ct::proc::MeasurementKind::Rectangle;
    rectItem.points = {QPointF(60.0, 60.0), QPointF(120.0, 100.0)};
    ct::proc::recomputeMeasurement(rectItem, img16, opts);
    EXPECT_NEAR(rectItem.areaPx2, 2400.0, 1e-6);
    EXPECT_NEAR(rectItem.perimeterPx, 200.0, 1e-6);
    EXPECT_TRUE(rectItem.roiStats.valid);
    EXPECT_NEAR(rectItem.roiStats.meanVal, 50000.0, 1e-2);

    // Polygon: right triangle with legs 60 & 80 -> area = 2400, perimeter = 240
    ct::proc::MeasurementItem polyItem;
    polyItem.id = 5;
    polyItem.kind = ct::proc::MeasurementKind::Polygon;
    polyItem.points = {QPointF(60.0, 60.0), QPointF(120.0, 60.0), QPointF(60.0, 140.0)};
    ct::proc::recomputeMeasurement(polyItem, img16, opts);
    EXPECT_NEAR(polyItem.areaPx2, 2400.0, 1e-3);
    EXPECT_NEAR(polyItem.perimeterPx, 240.0, 1e-3);
    EXPECT_TRUE(polyItem.roiStats.valid);
    EXPECT_NEAR(polyItem.roiStats.meanVal, 50000.0, 1e-2);

    // Physical unit calibration (0.1 mm/px) & CSV export
    const QString csv = ct::proc::exportMeasurementsCsv(
        {angleItem, circleItem, ellipseItem, rectItem, polyItem}, 0.1);
    EXPECT_TRUE(csv.contains(QStringLiteral("mm")));
    EXPECT_TRUE(csv.contains(QStringLiteral("角度")));
    EXPECT_TRUE(csv.contains(QStringLiteral("圆形")));
    EXPECT_TRUE(csv.contains(QStringLiteral("椭圆")));
    EXPECT_TRUE(csv.contains(QStringLiteral("矩形")));
    EXPECT_TRUE(csv.contains(QStringLiteral("多边形")));
}

// ============================================================================
// 3. All 12 Built-in Denoising Algorithms on 16-bit & 8-bit Images
// ============================================================================
TEST(CtImageProcessing, All12DenoisingAlgorithmsPreserveDepthAndReduceNoise) {
    auto &reg = ct::proc::ImageFilterRegistry::instance();
    const auto allAlgos = reg.all();
    ASSERT_GE(allAlgos.size(), 12u);

    const QStringList requiredIds{
        QStringLiteral("denoise.mean"),
        QStringLiteral("denoise.gaussian"),
        QStringLiteral("denoise.median"),
        QStringLiteral("denoise.bilateral"),
        QStringLiteral("denoise.guided"),
        QStringLiteral("denoise.nlm"),
        QStringLiteral("denoise.anisotropic"),
        QStringLiteral("denoise.wiener"),
        QStringLiteral("denoise.wavelet"),
        QStringLiteral("denoise.bm3d"),
        QStringLiteral("denoise.tv"),
        QStringLiteral("denoise.recursive"),
    };
    for (const auto &id : requiredIds) {
        EXPECT_NE(reg.find(id), nullptr) << "Missing algorithm: " << id.toStdString();
    }

    const cv::Mat noisy16 = makeStepPhantom16(128, 128, 32, 96, 32, 96, 2200.0, 77);
    const cv::Mat noisy8 = makeStepPhantom8(128, 128, 32, 96, 32, 96, 16.0, 88);
    const cv::Rect flatRoi(42, 42, 44, 44);
    const double rawStd16 = roiStdDev(noisy16, flatRoi);
    const double rawStd8 = roiStdDev(noisy8, flatRoi);

    for (const auto &id : requiredIds) {
        auto algo = reg.find(id);
        ASSERT_NE(algo, nullptr);
        const auto params = algo->defaultParameters();
        ct::proc::FilterExecutionContext ctx;

        // 16-bit Mono16 test
        const auto res16 = algo->execute(noisy16, params, ctx);
        ASSERT_TRUE(res16.ok) << id.toStdString() << " (16-bit): "
                              << res16.errorMessage.toStdString();
        EXPECT_EQ(res16.outputMat.size(), noisy16.size()) << id.toStdString();
        EXPECT_EQ(res16.outputMat.type(), CV_16UC1) << id.toStdString();
        EXPECT_EQ(res16.outputImage.format(), QImage::Format_Grayscale16) << id.toStdString();
        if (!algo->isTemporalMultiFrame()) {
            const double outStd16 = roiStdDev(res16.outputMat, flatRoi);
            EXPECT_LT(outStd16, rawStd16 * 0.85)
                << id.toStdString() << " 16-bit failed to reduce noise: "
                << rawStd16 << " -> " << outStd16;
        }

        // 8-bit Mono8 test
        const auto res8 = algo->execute(noisy8, params, ctx);
        ASSERT_TRUE(res8.ok) << id.toStdString() << " (8-bit): "
                             << res8.errorMessage.toStdString();
        EXPECT_EQ(res8.outputMat.size(), noisy8.size()) << id.toStdString();
        EXPECT_EQ(res8.outputMat.type(), CV_8UC1) << id.toStdString();
        EXPECT_EQ(res8.outputImage.format(), QImage::Format_Grayscale8) << id.toStdString();
        if (!algo->isTemporalMultiFrame()) {
            const double outStd8 = roiStdDev(res8.outputMat, flatRoi);
            EXPECT_LT(outStd8, rawStd8 * 0.85)
                << id.toStdString() << " 8-bit failed to reduce noise: "
                << rawStd8 << " -> " << outStd8;
        }
    }
}

// ============================================================================
// 4. Temporal Multi-Frame Recursive Filter (Noise Reduction + Anti-Ghosting)
// ============================================================================
TEST(CtImageProcessing, TemporalRecursiveFilterReducesNoiseAndSuppressesGhosting) {
    std::vector<cv::Mat> frames;
    frames.reserve(10);
    for (int i = 0; i < 10; ++i) {
        frames.push_back(makeStepPhantom16(128, 128, 32, 96, 32, 96, 2500.0, 1000u + i));
    }
    const cv::Rect flatRoi(42, 42, 44, 44);
    const double singleFrameStd = roiStdDev(frames.back(), flatRoi);

    ct::proc::TemporalRecursiveFilter::Options opts;
    opts.alpha = 0.20;
    opts.adaptiveMotion = true;
    opts.motionThresholdNorm = 0.08;
    opts.motionBoostFactor = 4.0;

    const auto stackRes = ct::proc::TemporalRecursiveFilter::processStack(frames, opts);
    ASSERT_TRUE(stackRes.ok);
    EXPECT_EQ(stackRes.outputMat.type(), CV_16UC1);
    const double stackedStd = roiStdDev(stackRes.outputMat, flatRoi);
    EXPECT_LT(stackedStd, singleFrameStd * 0.55)
        << "10-frame recursive stack std=" << stackedStd << " vs single=" << singleFrameStd;

    // Anti-ghosting check: suddenly shift object to right side and verify adaptive
    // mode tracks the new position faster than non-adaptive mode.
    ct::proc::TemporalRecursiveFilter adaptive(opts);
    auto fixedOpts = opts;
    fixedOpts.adaptiveMotion = false;
    ct::proc::TemporalRecursiveFilter fixed(fixedOpts);

    for (int i = 0; i < 6; ++i) {
        cv::Mat f = makeStepPhantom16(128, 128, 16, 56, 32, 96, 150.0, 200u + i);
        adaptive.pushFrame(f);
        fixed.pushFrame(f);
    }
    cv::Mat moved = makeStepPhantom16(128, 128, 72, 112, 32, 96, 150.0, 999u);
    cv::Mat outAdapt = adaptive.pushFrame(moved);
    cv::Mat outFixed = fixed.pushFrame(moved);
    // At old position (36, 64), moved frame is dark (10000); adaptive should drop closer to 10000
    EXPECT_LT(outAdapt.at<std::uint16_t>(64, 36), outFixed.at<std::uint16_t>(64, 36));
}

// ============================================================================
// 5. Per-Window Independent Undo/Redo + Ribbon Pages + Floating Dialogs
// ============================================================================
TEST(CtImageProcessing, PerWindowIndependentUndoRedoAndRibbonArchitecture) {
    workbench::WorkbenchShell shell(testAppInfo(QStringLiteral("undo-ribbon")));
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    EXPECT_TRUE(images.registered());

    // Verify dedicated top-level Ribbon pages exist (8-page layout) and NO left dock panel was added
    const QStringList pages = shell.pageTitles();
    EXPECT_TRUE(pages.contains(QStringLiteral("增强与校准")));
    EXPECT_TRUE(pages.contains(QStringLiteral("复原与融合")));
    EXPECT_TRUE(pages.contains(QStringLiteral("测量")));
    EXPECT_FALSE(shell.isPanelVisible(QStringLiteral("panel.imageproc")));

    // Open two independent ImageWindow instances
    QString idA, idB;
    ASSERT_TRUE(images.openSample(0, &idA));
    ASSERT_TRUE(images.openSample(1, &idB));
    auto *winA = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(idA));
    auto *winB = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(idB));
    ASSERT_NE(winA, nullptr);
    ASSERT_NE(winB, nullptr);

    const QImage rawA = winA->canvas()->rawSourceImage();
    const QImage rawB = winB->canvas()->rawSourceImage();
    EXPECT_FALSE(winA->canUndo());
    EXPECT_FALSE(winB->canUndo());

    // 1) Apply Gaussian denoising on Window A ONLY
    ct::proc::FilterExecutionResult resA;
    ASSERT_TRUE(winA->applyFilterSyncForTest(
        QStringLiteral("denoise.gaussian"),
        {{QStringLiteral("radius"), 2}, {QStringLiteral("sigma"), 1.5}}, true, &resA));
    EXPECT_TRUE(winA->canUndo());
    EXPECT_FALSE(winB->canUndo());
    EXPECT_TRUE(winA->canvas()->hasProcessedImage());
    EXPECT_FALSE(winB->canvas()->hasProcessedImage());
    EXPECT_EQ(winB->canvas()->workingImage(), rawB);

    // 2) Add a measurement on Window A via canvas hook (undoable)
    ct::proc::MeasurementItem m;
    m.id = winA->canvas()->allocateMeasurementId();
    m.kind = ct::proc::MeasurementKind::Rectangle;
    m.points = {QPointF(20.0, 20.0), QPointF(80.0, 70.0)};
    ASSERT_TRUE(static_cast<bool>(winA->canvas()->onMeasurementCommitted));
    winA->canvas()->onMeasurementCommitted(m);
    ASSERT_EQ(winA->canvas()->measurements().size(), 1u);
    EXPECT_EQ(winB->canvas()->measurements().size(), 0u);

    // 3) Change physical pixel spacing on Window A (undoable)
    winA->setPixelSpacingUndoable(0.25);
    EXPECT_DOUBLE_EQ(winA->canvas()->pixelSpacingMm(), 0.25);
    EXPECT_DOUBLE_EQ(winB->canvas()->pixelSpacingMm(), 0.0);

    // 4) Clear measurements on Window A (undoable)
    winA->clearMeasurementsUndoable();
    EXPECT_TRUE(winA->canvas()->measurements().empty());

    // 5) Undo step-by-step on Window A and verify exact rollback while Window B stays untouched
    ASSERT_TRUE(winA->undo()); // undo clear measurements
    EXPECT_EQ(winA->canvas()->measurements().size(), 1u);
    ASSERT_TRUE(winA->undo()); // undo pixel spacing
    EXPECT_DOUBLE_EQ(winA->canvas()->pixelSpacingMm(), 0.0);
    ASSERT_TRUE(winA->undo()); // undo add measurement
    EXPECT_TRUE(winA->canvas()->measurements().empty());
    ASSERT_TRUE(winA->undo()); // undo Gaussian filter
    EXPECT_FALSE(winA->canvas()->hasProcessedImage());
    EXPECT_EQ(winA->canvas()->workingImage(), rawA);
    EXPECT_FALSE(winA->canUndo());
    EXPECT_TRUE(winA->canRedo());

    // 6) Redo step-by-step on Window A
    ASSERT_TRUE(winA->redo()); // redo Gaussian filter
    EXPECT_TRUE(winA->canvas()->hasProcessedImage());
    ASSERT_TRUE(winA->redo()); // redo add measurement
    EXPECT_EQ(winA->canvas()->measurements().size(), 1u);
    ASSERT_TRUE(winA->redo()); // redo pixel spacing
    EXPECT_DOUBLE_EQ(winA->canvas()->pixelSpacingMm(), 0.25);
    EXPECT_FALSE(winB->canUndo());
    EXPECT_FALSE(winB->canRedo());

    // 7) Reset-to-raw is ALSO undoable!
    winA->resetToRawUndoable();
    EXPECT_FALSE(winA->canvas()->hasProcessedImage());
    ASSERT_TRUE(winA->undo());
    EXPECT_TRUE(winA->canvas()->hasProcessedImage());

    // 8) Verify on-demand floating dialogs open cleanly and sync active window
    shell.activateDocument(idA);
    QApplication::processEvents();
    images.openFilterDialog(QStringLiteral("denoise.bilateral"));
    ASSERT_NE(images.filterDialog(), nullptr);
    EXPECT_TRUE(images.filterDialog()->isVisible());
    images.openMetrologySettingsDialog();
    ASSERT_NE(images.metrologyDialog(), nullptr);
    EXPECT_TRUE(images.metrologyDialog()->isVisible());
    images.openMeasurementListDialog();
    ASSERT_NE(images.measureListDialog(), nullptr);
    EXPECT_TRUE(images.measureListDialog()->isVisible());
}

// ============================================================================
// 6. Extensibility: Registering a Custom 13th Algorithm Auto-Builds UI & Undo
// ============================================================================
class CustomInvertTestAlgo final : public ct::proc::IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("custom.test_gain"); }
    QString displayName() const override { return QStringLiteral("自定义增益扩展"); }
    QString ribbonGroup() const override { return QStringLiteral("自定义扩展"); }
    QString iconName() const override { return QStringLiteral("sparkle"); }
    QString description() const override {
        return QStringLiteral("验证图像处理框架对未来新算法的开放封闭扩展能力");
    }
    std::vector<ct::proc::ParameterDescriptor> parameterSchema() const override {
        return {{QStringLiteral("gain"), QStringLiteral("增益系数"),
                 QStringLiteral("线性乘法增益"),
                 ct::proc::ParameterKind::Double, 1.25, 0.5, 4.0, 0.05, 2,
                 QStringLiteral("×"), {}, {}}};
    }
    ct::proc::FilterExecutionResult execute(
        const cv::Mat &input,
        const ct::proc::FilterParameterMap &params,
        const ct::proc::FilterExecutionContext &) const override {
        ct::proc::FilterExecutionResult res;
        res.algorithmId = id();
        res.algorithmName = displayName();
        const double gain = params.value(QStringLiteral("gain"), 1.25).toDouble();
        input.convertTo(res.outputMat, input.type(), gain, 0.0);
        res.outputImage = ct::proc::cvMatToQImageCopy(res.outputMat);
        res.ok = !res.outputMat.empty();
        res.summary = QStringLiteral("自定义增益 ×%1").arg(gain, 0, 'f', 2);
        return res;
    }
};

TEST(CtImageProcessing, ExtensibleRegistrySupportsCustom13thAlgorithmAndDynamicDialog) {
    auto &reg = ct::proc::ImageFilterRegistry::instance();
    reg.registerAlgorithm(std::make_shared<CustomInvertTestAlgo>());
    ASSERT_NE(reg.find(QStringLiteral("custom.test_gain")), nullptr);

    ct::ImageWindow win(QStringLiteral("ext-test"));
    QString err;
    ASSERT_TRUE(win.openSample(0, &err)) << err.toStdString();

    // Dynamic FilterParameterDialog must build spinbox for "gain" without any code changes!
    ct::FilterParameterDialog dlg([&win]() { return &win; });
    dlg.openForAlgorithm(QStringLiteral("custom.test_gain"));
    auto *spin = dlg.findChild<QDoubleSpinBox *>();
    ASSERT_NE(spin, nullptr);
    EXPECT_NEAR(spin->value(), 1.25, 1e-6);

    // Executing the custom 13th algorithm through ImageWindow is automatically undoable!
    ASSERT_TRUE(win.applyFilterSyncForTest(
        QStringLiteral("custom.test_gain"), {{QStringLiteral("gain"), 1.5}}, true));
    EXPECT_TRUE(win.canUndo());
    ASSERT_TRUE(win.undo());
    EXPECT_FALSE(win.canvas()->hasProcessedImage());
}

// ============================================================================
// 7. Bug 1 & Bug 2: Active Window Switching (Tab/Split) & Auto-Hide Enabled
// ============================================================================
TEST(CtImageProcessing, ActiveWindowSwitchingSyncsToolModeAndAutoHideEnabled) {
    workbench::WorkbenchShell shell(testAppInfo(QStringLiteral("bug1-bug2")));
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    shell.window()->resize(1280, 800);
    shell.window()->show();
    QApplication::processEvents();

    // Bug 2: Auto-Hide must be enabled globally and File Explorer panel visible
    EXPECT_TRUE(ads::CDockManager::testAutoHideConfigFlag(
        ads::CDockManager::AutoHideFeatureEnabled));
    EXPECT_TRUE(ads::CDockManager::testAutoHideConfigFlag(
        ads::CDockManager::DockAreaHasAutoHideButton));
    EXPECT_TRUE(shell.isPanelVisible(QStringLiteral("panel.files")));

    // Open two split windows A and B
    QString idA, idB;
    ASSERT_TRUE(images.openSample(0, &idA));
    ASSERT_TRUE(images.openSample(1, &idB));
    ASSERT_TRUE(shell.splitDocumentRelative(idB, idA, Qt::Horizontal));
    QApplication::processEvents();
    ASSERT_EQ(shell.activeDocumentId(), idB);

    auto *winA = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(idA));
    auto *winB = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(idB));
    ASSERT_NE(winA, nullptr);
    ASSERT_NE(winB, nullptr);

    // Select Line measurement tool while B is active
    ASSERT_TRUE(shell.commands().execute(QStringLiteral("ct.measure.line")));
    EXPECT_EQ(winB->canvas()->toolMode(), ct::ImageCanvas::ToolMode::Line);

    // Click inside Window A's ImageCanvas -> active document MUST switch from B to A,
    // AND Window A must receive the active measurement tool mode so user can draw!
    QPointF centerA(winA->canvas()->width() * 0.5, winA->canvas()->height() * 0.5);
    QMouseEvent pressA(QEvent::MouseButtonPress, centerA, winA->canvas()->mapToGlobal(centerA),
                       Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(winA->canvas(), &pressA);
    QMouseEvent relA(QEvent::MouseButtonRelease, centerA, winA->canvas()->mapToGlobal(centerA),
                     Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(winA->canvas(), &relA);
    QApplication::processEvents();

    EXPECT_EQ(shell.activeDocumentId(), idA);
    EXPECT_EQ(images.activeImage(), winA);
    EXPECT_EQ(winA->canvas()->toolMode(), ct::ImageCanvas::ToolMode::Line);

    // Now click inside Window B's ImageCanvas -> active document MUST switch back to B!
    QPointF centerB(winB->canvas()->width() * 0.5, winB->canvas()->height() * 0.5);
    QMouseEvent pressB(QEvent::MouseButtonPress, centerB, winB->canvas()->mapToGlobal(centerB),
                       Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(winB->canvas(), &pressB);
    QMouseEvent relB(QEvent::MouseButtonRelease, centerB, winB->canvas()->mapToGlobal(centerB),
                     Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(winB->canvas(), &relB);
    QApplication::processEvents();

    EXPECT_EQ(shell.activeDocumentId(), idB);
    EXPECT_EQ(images.activeImage(), winB);
}

// ============================================================================
// 8. Bug 3 & Item 4a/4b: Minimal Splash, Shift-Circle Merge & Pixel Spacing Persistence
// ============================================================================
TEST(CtImageProcessing, SplashScreenShiftCircleMergeAndPixelSpacingPersistence) {
    // Bug 3: SplashScreen has no translucent layered border and closes synchronously
    ct::SplashScreen splash(QStringLiteral("1.0.0"));
    EXPECT_FALSE(splash.testAttribute(Qt::WA_TranslucentBackground));
    EXPECT_EQ(splash.width(), 520);
    EXPECT_EQ(splash.height(), 304);
    splash.show();
    splash.setProgress(60, QStringLiteral("加载中…"));
    EXPECT_TRUE(splash.isVisible());
    splash.finish(nullptr, true);
    EXPECT_FALSE(splash.isVisible());

    // Item 4a: Circle & Ellipse merged into one tool; Shift constrains drag to a circle
    auto &toolReg = ct::proc::MeasurementToolRegistry::instance();
    EXPECT_EQ(toolReg.findById(QStringLiteral("measure.circle")), nullptr);
    ASSERT_NE(toolReg.findById(QStringLiteral("measure.ellipse")), nullptr);

    ct::ImageCanvas canvas;
    canvas.resize(300, 300);
    QImage blank(200, 200, QImage::Format_Grayscale16);
    blank.fill(20000);
    canvas.setImage(blank);
    canvas.actualSize();
    canvas.setToolMode(ct::ImageCanvas::ToolMode::Ellipse);

    const QPointF p0(100.0, 100.0);
    const QPointF p1(180.0, 130.0); // non-square drag (dx=80, dy=30) with Shift -> 80x80 circle!
    QMouseEvent down(QEvent::MouseButtonPress, p0, p0, Qt::LeftButton, Qt::LeftButton, Qt::ShiftModifier);
    QMouseEvent move(QEvent::MouseMove, p1, p1, Qt::NoButton, Qt::LeftButton, Qt::ShiftModifier);
    QMouseEvent up(QEvent::MouseButtonRelease, p1, p1, Qt::LeftButton, Qt::NoButton, Qt::ShiftModifier);
    QApplication::sendEvent(&canvas, &down);
    QApplication::sendEvent(&canvas, &move);
    QApplication::sendEvent(&canvas, &up);
    ASSERT_EQ(canvas.measurements().size(), 1u);
    const auto &m = canvas.measurements().front();
    EXPECT_EQ(m.kind, ct::proc::MeasurementKind::Ellipse);
    EXPECT_NEAR(m.widthPx, m.heightPx, 1e-3);
    EXPECT_GT(m.radiusPx, 30.0);

    // Item 4b: Physical pixel spacing persistence (AppSettings + ImageWindow viewStateJson)
    auto &settings = ct::AppSettings::instance();
    const double oldSpacing = settings.defaultPixelSpacingMm();
    auto restore = qScopeGuard([&]() {
        settings.setDefaultPixelSpacingMm(oldSpacing);
        settings.save();
    });
    settings.setDefaultPixelSpacingMm(0.085);
    settings.save();

    ct::ImageWindow win1(QStringLiteral("persist-1"));
    EXPECT_NEAR(win1.canvas()->pixelSpacingMm(), 0.085, 1e-6);
    win1.setPixelSpacingUndoable(0.12345);
    const QJsonObject savedView = win1.viewStateJson();
    EXPECT_NEAR(savedView.value(QStringLiteral("pixelSpacingMm")).toDouble(), 0.12345, 1e-6);

    ct::ImageWindow win2(QStringLiteral("persist-2"));
    win2.restoreViewState(savedView);
    EXPECT_NEAR(win2.canvas()->pixelSpacingMm(), 0.12345, 1e-6);
}

// ============================================================================
// 9. Item 6 & 7: Extended CT Codecs (CTIMG/DICOM/NIfTI/MHD/32F-TIFF/RAW),
//                FileExplorerPanel, and VS 2026 Theme Tokens
// ============================================================================
TEST(CtImageProcessing, ExtendedCtCodecsFileExplorerAndVs2026Themes) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    // 1) Lossless 16-bit TIFF save, lossless reload & metadata restore (no .ctimg!)
    QImage src16(32, 24, QImage::Format_Grayscale16);
    for (int y = 0; y < 24; ++y) {
        auto *row = reinterpret_cast<quint16 *>(src16.scanLine(y));
        for (int x = 0; x < 32; ++x) row[x] = static_cast<quint16>(1000 + y * 500 + x * 17);
    }
    const QString tifPath = dir.filePath(QStringLiteral("sample.tif"));
    ct::io::SaveLosslessTiffOptions saveOpts;
    saveOpts.validBits = 16;
    saveOpts.pixelSpacingMm = 0.075;
    saveOpts.windowCenter = 12000.0;
    saveOpts.windowWidth = 24000.0;
    QString err;
    ASSERT_TRUE(ct::io::saveLosslessTiffFile(tifPath, src16, saveOpts, &err)) << err.toStdString();

    ct::io::LoadedCtImage loaded;
    ASSERT_TRUE(ct::io::loadCtImageFile(tifPath, &loaded, &err)) << err.toStdString();
    EXPECT_EQ(loaded.image.size(), QSize(32, 24));
    EXPECT_EQ(loaded.image.format(), QImage::Format_Grayscale16);
    EXPECT_NEAR(loaded.pixelSpacingMm, 0.075, 1e-6);
    EXPECT_TRUE(loaded.hasWindowPreset);
    EXPECT_EQ(reinterpret_cast<const quint16 *>(loaded.image.constScanLine(5))[7],
              static_cast<quint16>(1000 + 5 * 500 + 7 * 17));

    // Verify .ctimg is no longer in supported extensions
    EXPECT_FALSE(ct::io::supportedImageExtensions().contains(QStringLiteral("ctimg")));

    // 1b) Custom customer binary format header dimension guessing (binary uint32 + ASCII header)
    {
        const QString customBin = dir.filePath(QStringLiteral("client_scan.cus"));
        QFile cf(customBin);
        ASSERT_TRUE(cf.open(QIODevice::WriteOnly));
        QByteArray hdr(64, '\0');
        // Embed uint32 LE width=128, height=96 at offset +8
        const quint32 w = 128, h = 96;
        std::memcpy(hdr.data() + 8, &w, 4);
        std::memcpy(hdr.data() + 12, &h, 4);
        QByteArray payload(128 * 96 * 2, '\x2A');
        cf.write(hdr);
        cf.write(payload);
        cf.close();
        const auto cands = ct::io::guessRawImageDimensions(
            customBin, 64, ct::io::RawPixelType::UInt16, false);
        ASSERT_FALSE(cands.empty());
        EXPECT_EQ(cands.front().width, 128);
        EXPECT_EQ(cands.front().height, 96);
    }
    {
        const QString asciiBin = dir.filePath(QStringLiteral("client_ascii.dat"));
        QFile af(asciiBin);
        ASSERT_TRUE(af.open(QIODevice::WriteOnly));
        QByteArray hdr(128, ' ');
        const QByteArray txt("VENDOR=ACME\nWIDTH=80\nHEIGHT=60\n");
        std::memcpy(hdr.data(), txt.constData(), static_cast<std::size_t>(txt.size()));
        QByteArray payload(80 * 60 * 2, '\x11');
        af.write(hdr);
        af.write(payload);
        af.close();
        const auto cands = ct::io::guessRawImageDimensions(
            asciiBin, 128, ct::io::RawPixelType::UInt16, false);
        ASSERT_FALSE(cands.empty());
        EXPECT_EQ(cands.front().width, 80);
        EXPECT_EQ(cands.front().height, 60);
    }

    // 2) Synthetic minimal uncompressed Explicit VR LE 16-bit DICOM (.dcm)
    const QString dcmPath = dir.filePath(QStringLiteral("phantom.dcm"));
    {
        QByteArray dcm(128, '\0');
        dcm.append("DICM", 4);
        auto addTag16 = [&](quint16 g, quint16 e, const char vr[2], quint16 v) {
            char b[10];
            b[0] = g & 0xFF; b[1] = (g >> 8) & 0xFF;
            b[2] = e & 0xFF; b[3] = (e >> 8) & 0xFF;
            b[4] = vr[0]; b[5] = vr[1];
            b[6] = 2; b[7] = 0;
            b[8] = v & 0xFF; b[9] = (v >> 8) & 0xFF;
            dcm.append(b, 10);
        };
        auto addTagStr = [&](quint16 g, quint16 e, const char vr[2], QByteArray val) {
            if (val.size() & 1) val.append(' ');
            char b[8];
            b[0] = g & 0xFF; b[1] = (g >> 8) & 0xFF;
            b[2] = e & 0xFF; b[3] = (e >> 8) & 0xFF;
            b[4] = vr[0]; b[5] = vr[1];
            b[6] = static_cast<char>(val.size() & 0xFF);
            b[7] = static_cast<char>((val.size() >> 8) & 0xFF);
            dcm.append(b, 8);
            dcm.append(val);
        };
        addTag16(0x0028, 0x0002, "US", 1);
        addTag16(0x0028, 0x0010, "US", 16);
        addTag16(0x0028, 0x0011, "US", 20);
        addTag16(0x0028, 0x0100, "US", 16);
        addTag16(0x0028, 0x0101, "US", 16);
        addTag16(0x0028, 0x0103, "US", 0);
        addTagStr(0x0028, 0x0030, "DS", "0.125\\0.125");
        // Pixel data tag (7FE0, 0010) OW long VR
        char pxHdr[12] = {static_cast<char>(0xE0), 0x7F, 0x10, 0x00, 'O', 'W', 0, 0, 0, 0, 0, 0};
        const quint32 pxLen = 20 * 16 * 2;
        pxHdr[8] = pxLen & 0xFF; pxHdr[9] = (pxLen >> 8) & 0xFF;
        pxHdr[10] = (pxLen >> 16) & 0xFF; pxHdr[11] = (pxLen >> 24) & 0xFF;
        dcm.append(pxHdr, 12);
        for (int i = 0; i < 20 * 16; ++i) {
            const quint16 v = static_cast<quint16>(2000 + i * 10);
            char b[2] = {static_cast<char>(v & 0xFF), static_cast<char>((v >> 8) & 0xFF)};
            dcm.append(b, 2);
        }
        QFile f(dcmPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(dcm);
    }
    ASSERT_TRUE(ct::io::loadCtImageFile(dcmPath, &loaded, &err)) << err.toStdString();
    EXPECT_EQ(loaded.image.size(), QSize(20, 16));
    EXPECT_NEAR(loaded.pixelSpacingMm, 0.125, 1e-6);
    EXPECT_EQ(reinterpret_cast<const quint16 *>(loaded.image.constScanLine(0))[3], 2030);

    // 3) Synthetic NIfTI-1 (.nii) 16x12x3 Float32 volume with pixdim[1]=0.25
    const QString niiPath = dir.filePath(QStringLiteral("vol.nii"));
    {
        QByteArray nii(352, '\0');
        auto *h = reinterpret_cast<std::uint8_t *>(nii.data());
        const std::int32_t hdrSz = 348;
        std::memcpy(h + 0, &hdrSz, 4);
        const std::int16_t dims[4] = {3, 16, 12, 3};
        std::memcpy(h + 40, dims, 8);
        const std::int16_t dt = 16; // DT_FLOAT32
        std::memcpy(h + 70, &dt, 2);
        const float px1 = 0.25f;
        std::memcpy(h + 80, &px1, 4);
        const float voxOff = 352.0f;
        std::memcpy(h + 108, &voxOff, 4);
        for (int i = 0; i < 16 * 12 * 3; ++i) {
            const float fv = static_cast<float>(i);
            nii.append(reinterpret_cast<const char *>(&fv), 4);
        }
        QFile f(niiPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(nii);
    }
    ASSERT_TRUE(ct::io::loadCtImageFile(niiPath, &loaded, &err)) << err.toStdString();
    EXPECT_EQ(loaded.image.size(), QSize(16, 12));
    EXPECT_EQ(loaded.sliceCount, 3);
    EXPECT_NEAR(loaded.pixelSpacingMm, 0.25, 1e-6);

    // 4) Synthetic MetaImage (.mhd + .raw) & direct loadRawBinaryImage
    const QString rawPath = dir.filePath(QStringLiteral("slice.raw"));
    const QString mhdPath = dir.filePath(QStringLiteral("slice.mhd"));
    {
        QFile rf(rawPath);
        ASSERT_TRUE(rf.open(QIODevice::WriteOnly));
        for (int i = 0; i < 24 * 16; ++i) {
            const quint16 v = static_cast<quint16>(500 + i * 5);
            rf.write(reinterpret_cast<const char *>(&v), 2);
        }
        QFile mf(mhdPath);
        ASSERT_TRUE(mf.open(QIODevice::WriteOnly | QIODevice::Text));
        mf.write("ObjectType = Image\nNDims = 2\nDimSize = 24 16\n"
                 "ElementSpacing = 0.08 0.08\nElementType = MET_USHORT\n"
                 "ElementDataFile = slice.raw\n");
    }
    ASSERT_TRUE(ct::io::loadCtImageFile(mhdPath, &loaded, &err)) << err.toStdString();
    EXPECT_EQ(loaded.image.size(), QSize(24, 16));
    EXPECT_NEAR(loaded.pixelSpacingMm, 0.08, 1e-6);

    ct::io::RawImportOptions rawOpts;
    rawOpts.width = 24;
    rawOpts.height = 16;
    rawOpts.pixelType = ct::io::RawPixelType::UInt16;
    ASSERT_TRUE(ct::io::loadRawBinaryImage(rawPath, rawOpts, &loaded, &err)) << err.toStdString();
    EXPECT_EQ(loaded.image.size(), QSize(24, 16));

    // 5) FileExplorerPanel navigates directory cleanly
    ct::FileExplorerPanel explorer;
    explorer.setRootDirectory(dir.path());
    EXPECT_EQ(QDir::cleanPath(explorer.currentRootDirectory()), QDir::cleanPath(dir.path()));

    // 6) VS 2026 Dark / Light / Cool Breeze themes produce distinct authentic tokens
    const int prevMode = ct::theme::mode();
    auto restoreTheme = qScopeGuard([prevMode]() { ct::theme::applyAppearance(prevMode); });
    ct::theme::applyAppearance(2); // VS 2026 Dark
    EXPECT_EQ(ct::theme::tokens().background.name().toUpper(), QStringLiteral("#181818"));
    EXPECT_EQ(ct::theme::tokens().accent.name().toUpper(), QStringLiteral("#9184EE"));
    ct::theme::applyAppearance(1); // VS 2026 Light
    EXPECT_EQ(ct::theme::tokens().background.name().toUpper(), QStringLiteral("#F3F3F3"));
    EXPECT_EQ(ct::theme::tokens().accent.name().toUpper(), QStringLiteral("#5649B0"));
    ct::theme::applyAppearance(3); // VS 2026 Cool Breeze
    EXPECT_EQ(ct::theme::tokens().background.name().toUpper(), QStringLiteral("#1A1F26"));
    EXPECT_EQ(ct::theme::tokens().accent.name().toUpper(), QStringLiteral("#4CA3E8"));
}

// ============================================================================
// 10. Calibration (Dark, Flat, Bad-Pixel/Bad-Line BPM) & Multi-Frame Averaging
// ============================================================================
TEST(CtImageProcessing, CalibrationDarkFlatDefectBadLinesAndMultiFrameAverage) {
    const int w = 128, h = 128;
    cv::Mat dark16(h, w, CV_16UC1, cv::Scalar(2000));
    cv::Mat flat16(h, w, CV_16UC1);
    cv::Mat raw16(h, w, CV_16UC1);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const double dx = (x - w * 0.5) / (w * 0.5);
            const double dy = (y - h * 0.5) / (h * 0.5);
            const double vig = std::max(0.45, 1.0 - 0.35 * (dx * dx + dy * dy));
            const double air = 42000.0 * vig;
            flat16.at<std::uint16_t>(y, x) = static_cast<std::uint16_t>(std::lround(2000.0 + air));
            raw16.at<std::uint16_t>(y, x) = static_cast<std::uint16_t>(std::lround(2000.0 + air * 0.6));
        }
    }
    raw16.at<std::uint16_t>(40, 40) = 0;
    raw16.at<std::uint16_t>(60, 60) = 65535;
    flat16.row(90).setTo(0);
    raw16.row(90).setTo(0);

    ct::proc::CalibrationMapSet maps;
    ASSERT_TRUE(ct::proc::buildMasterReference32F({dark16, dark16}, ct::proc::FrameAverageMode::Mean, &maps.darkMap32F));
    ASSERT_TRUE(ct::proc::buildMasterReference32F({flat16, flat16}, ct::proc::FrameAverageMode::Median, &maps.flatMap32F));
    maps.rebuildGainMap();
    ASSERT_TRUE(maps.hasDark());
    ASSERT_TRUE(maps.hasFlat());

    int badRows = 0, badCols = 0;
    ct::proc::DefectDetectOptions dopt;
    maps.defectMask8U = ct::proc::detectDefectMap(maps.darkMap32F, maps.flatMap32F, raw16, dopt, &badRows, &badCols);
    EXPECT_GE(badRows, 1);
    EXPECT_NE(maps.defectMask8U.at<std::uint8_t>(40, 40), 0);
    EXPECT_NE(maps.defectMask8U.at<std::uint8_t>(60, 60), 0);
    EXPECT_NE(maps.defectMask8U.at<std::uint8_t>(90, 64), 0);

    ct::proc::LiveCalibrationOptions lopt;
    lopt.enableDark = true;
    lopt.enableFlat = true;
    lopt.enableDefect = true;
    lopt.defectRepairMode = ct::proc::DefectRepairMode::DirectionalLineAware;
    const cv::Mat corr = ct::proc::applyCalibrationPipeline(raw16, maps, lopt);
    ASSERT_EQ(corr.type(), CV_16UC1);
    const cv::Rect interior(10, 10, 108, 108);
    const double rawStd = roiStdDev(raw16, interior);
    const double corrStd = roiStdDev(corr, interior);
    EXPECT_LT(corrStd, rawStd * 0.25) << "Flat+defect correction failed to flatten vignette: " << rawStd << " -> " << corrStd;
    EXPECT_NEAR(static_cast<double>(corr.at<std::uint16_t>(90, 64)),
                static_cast<double>(corr.at<std::uint16_t>(89, 64)), 600.0);

    std::vector<cv::Mat> noisyFrames;
    for (int i = 0; i < 8; ++i) {
        noisyFrames.push_back(makeStepPhantom16(96, 96, 20, 76, 20, 76, 2400.0, 500u + i));
    }
    const cv::Rect flatRoi(30, 30, 36, 36);
    const double oneStd = roiStdDev(noisyFrames.front(), flatRoi);
    for (auto mode : {ct::proc::FrameAverageMode::Mean,
                      ct::proc::FrameAverageMode::Median,
                      ct::proc::FrameAverageMode::TrimmedMean}) {
        const auto avgRes = ct::proc::computeMultiFrameAverage(noisyFrames, {mode, 0.15});
        ASSERT_TRUE(avgRes.ok);
        EXPECT_EQ(avgRes.outputMat.type(), CV_16UC1);
        EXPECT_LT(roiStdDev(avgRes.outputMat, flatRoi), oneStd * 0.55);
    }

    ct::proc::LiveSlidingAverageFilter liveAvg(4);
    cv::Mat liveOut;
    for (int i = 0; i < 6; ++i) liveOut = liveAvg.pushFrame(noisyFrames[static_cast<std::size_t>(i)]);
    EXPECT_EQ(liveAvg.currentCount(), 4);
    EXPECT_LT(roiStdDev(liveOut, flatRoi), oneStd * 0.65);
}

// ============================================================================
// 11. Enhancement, Morphology, Background Subtraction & Scatter Correction
// ============================================================================
TEST(CtImageProcessing, EnhancementMorphologyBackgroundAndScatterAlgorithms) {
    auto &reg = ct::proc::ImageFilterRegistry::instance();
    const QStringList algoIds{
        QStringLiteral("enhance.hist_eq"),
        QStringLiteral("enhance.clahe"),
        QStringLiteral("enhance.invert"),
        QStringLiteral("enhance.usm"),
        QStringLiteral("enhance.multiband"),
        QStringLiteral("enhance.homomorphic"),
        QStringLiteral("enhance.bg_subtract"),
        QStringLiteral("morph.ops"),
        QStringLiteral("calib.scatter"),
    };

    const cv::Mat img16 = makeStepPhantom16(128, 128, 32, 96, 32, 96, 600.0, 301);
    const cv::Mat img8 = makeStepPhantom8(128, 128, 32, 96, 32, 96, 8.0, 302);

    for (const auto &id : algoIds) {
        auto algo = reg.find(id);
        ASSERT_NE(algo, nullptr) << "Missing algorithm: " << id.toStdString();
        const auto params = algo->defaultParameters();
        const auto r16 = algo->execute(img16, params, {});
        ASSERT_TRUE(r16.ok) << id.toStdString() << " (16-bit): " << r16.errorMessage.toStdString();
        EXPECT_EQ(r16.outputMat.size(), img16.size());
        EXPECT_EQ(r16.outputMat.type(), CV_16UC1);

        const auto r8 = algo->execute(img8, params, {});
        ASSERT_TRUE(r8.ok) << id.toStdString() << " (8-bit): " << r8.errorMessage.toStdString();
        EXPECT_EQ(r8.outputMat.size(), img8.size());
        EXPECT_EQ(r8.outputMat.type(), CV_8UC1);
    }

    const auto invRes = reg.find(QStringLiteral("enhance.invert"))->execute(img16, {}, {});
    ASSERT_TRUE(invRes.ok);
    EXPECT_EQ(invRes.outputMat.at<std::uint16_t>(10, 10),
              static_cast<std::uint16_t>(65535 - img16.at<std::uint16_t>(10, 10)));

    cv::Mat sloped16(128, 128, CV_16UC1);
    for (int y = 0; y < 128; ++y) {
        for (int x = 0; x < 128; ++x) {
            sloped16.at<std::uint16_t>(y, x) = static_cast<std::uint16_t>(15000 + x * 180 + y * 90);
        }
    }
    const auto bgRes = reg.find(QStringLiteral("enhance.bg_subtract"))->execute(
        sloped16, {{QStringLiteral("mode"), QStringLiteral("poly2")},
                   {QStringLiteral("polyOrder"), 2},
                   {QStringLiteral("preserveMean"), true}}, {});
    ASSERT_TRUE(bgRes.ok);
    EXPECT_LT(roiStdDev(bgRes.outputMat, cv::Rect(8, 8, 112, 112)),
              roiStdDev(sloped16, cv::Rect(8, 8, 112, 112)) * 0.10);
}

// ============================================================================
// 12. FFT Frequency-Domain Filtering & Conjugate-Symmetric Notch Removal
// ============================================================================
TEST(CtImageProcessing, FftSpectrumAndSymmetricNotchRemovesPeriodicStripes) {
    const int sz = 128;
    cv::Mat striped(sz, sz, CV_16UC1);
    constexpr double kFreqCycles = 16.0;
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            const double base = 30000.0;
            const double wave = 6000.0 * std::sin(2.0 * kPi * kFreqCycles * x / sz);
            striped.at<std::uint16_t>(y, x) = static_cast<std::uint16_t>(std::lround(base + wave));
        }
    }
    const auto spec = ct::proc::computeFftSpectrumPreview(striped);
    EXPECT_FALSE(spec.magnitudeImage.isNull());
    EXPECT_GE(spec.paddedWidth, sz);

    ct::proc::FftFilterOptions opts;
    opts.type = ct::proc::FftFilterType::NotchOnly;
    opts.profile = ct::proc::FftFilterProfile::Butterworth;
    opts.butterworthOrder = 2;
    opts.preserveDc = true;
    opts.notches = {{16.0 / static_cast<double>(spec.paddedWidth), 0.0, 0.05}};

    const auto res = ct::proc::applyFftFilter(striped, opts);
    ASSERT_TRUE(res.ok);
    EXPECT_EQ(res.outputMat.type(), CV_16UC1);
    const double rawStd = roiStdDev(striped, cv::Rect(16, 16, 96, 96));
    const double cleanStd = roiStdDev(res.outputMat, cv::Rect(16, 16, 96, 96));
    EXPECT_LT(cleanStd, rawStd * 0.20) << "FFT notch failed to remove periodic striping: " << rawStd << " -> " << cleanStd;
}

TEST(CtImageProcessing, P2_FftShiftCoversOddDimensionsAndExactSymmetricPeaks) {
    // 15x15 has cv::getOptimalDFTSize(15) == 15 (odd!).
    // A 1-cycle horizontal sine wave has unshifted DFT peaks at (1,0) and (14,0);
    // after exact circular fftShift by (floor(15/2)=7, 7), DC is at (7,7),
    // positive peak at (8,7), and negative peak MUST be at (6,7) — NOT stranded at (14,0)!
    const int n = 15;
    ASSERT_EQ(cv::getOptimalDFTSize(n), n);
    cv::Mat sine15(n, n, CV_16UC1);
    for (int y = 0; y < n; ++y) {
        for (int x = 0; x < n; ++x) {
            const double v = 30000.0 + 12000.0 * std::sin(2.0 * kPi * x / n);
            sine15.at<std::uint16_t>(y, x) = static_cast<std::uint16_t>(std::lround(v));
        }
    }

    const auto spec = ct::proc::computeFftSpectrumPreview(sine15);
    ASSERT_FALSE(spec.magnitudeImage.isNull());
    ASSERT_EQ(spec.paddedWidth, n);
    ASSERT_EQ(spec.paddedHeight, n);

    const auto pxAt = [&](int x, int y) -> int {
        return spec.magnitudeImage.constScanLine(y)[x];
    };
    const int dcVal = pxAt(7, 7);
    const int posPeak = pxAt(8, 7);
    const int negPeak = pxAt(6, 7);
    const int strandedCorner = pxAt(14, 0);

    EXPECT_EQ(dcVal, 255) << "DC must be centered at (7, 7) for 15x15 odd spectrum";
    EXPECT_GT(posPeak, 150) << "Positive frequency peak must be at (8, 7)";
    EXPECT_GT(negPeak, 150) << "Negative frequency peak must be at (6, 7), not stranded at (14, 0)";
    EXPECT_LE(std::abs(posPeak - negPeak), 2) << "Conjugate peaks (6,7) and (8,7) must match symmetrically";
    EXPECT_LT(strandedCorner, 20) << "Unshifted bin (14,0) must not remain stranded after fftShift";
    // Verify no other non-DC pixel in the entire 15x15 spectrum exceeds the symmetric (6,7)/(8,7) peaks
    for (int y = 0; y < n; ++y) {
        for (int x = 0; x < n; ++x) {
            if ((x == 7 && y == 7) || (x == 8 && y == 7) || (x == 6 && y == 7)) continue;
            EXPECT_LT(pxAt(x, y), negPeak - 100) << "Unexpected peak at (" << x << "," << y << ")";
        }
    }

    // Clicking the (6,7) peak corresponds to uNorm = (6 - 7) / 15 = -1/15, vNorm = 0
    ct::proc::FftFilterOptions opts;
    opts.type = ct::proc::FftFilterType::NotchOnly;
    opts.profile = ct::proc::FftFilterProfile::Ideal;
    opts.preserveDc = true;
    opts.notches = {{-1.0 / static_cast<double>(n), 0.0, 0.09}};

    const auto filtered = ct::proc::applyFftFilter(sine15, opts);
    ASSERT_TRUE(filtered.ok);
    const double beforeStd = roiStdDev(sine15, cv::Rect(0, 0, n, n));
    const double afterStd = roiStdDev(filtered.outputMat, cv::Rect(0, 0, n, n));
    EXPECT_LT(afterStd, beforeStd * 0.05)
        << "Notch at odd-size shifted peak (6,7) must suppress 15x15 sine wave: "
        << beforeStd << " -> " << afterStd;

    // Odd x Even (15x16), Even x Odd (16x15), 15x1, and 1x15 must all shift cleanly
    for (const cv::Size sz : {cv::Size(15, 16), cv::Size(16, 15), cv::Size(15, 1), cv::Size(1, 15)}) {
        cv::Mat m(sz.height, sz.width, CV_16UC1);
        for (int y = 0; y < sz.height; ++y) {
            auto *row = m.ptr<std::uint16_t>(y);
            for (int x = 0; x < sz.width; ++x) {
                const double s = std::sin(2.0 * kPi * (x + y) / std::max(2, std::max(sz.width, sz.height)));
                row[x] = static_cast<std::uint16_t>(std::round(30000.0 + 10000.0 * s));
            }
        }
        const auto sp = ct::proc::computeFftSpectrumPreview(m, true);
        EXPECT_FALSE(sp.magnitudeImage.isNull());
        EXPECT_EQ(sp.magnitudeImage.width(), cv::getOptimalDFTSize(sz.width));
        EXPECT_EQ(sp.magnitudeImage.height(), cv::getOptimalDFTSize(sz.height));
        const auto spLin = ct::proc::computeFftSpectrumPreview(m, false);
        EXPECT_FALSE(spLin.magnitudeImage.isNull());
        EXPECT_EQ(spLin.magnitudeImage.size(), sp.magnitudeImage.size());
    }
}

// ============================================================================
// 13. Percentile Auto W/L, Detailed Histogram, Line Profile & ROI CNR
// ============================================================================
TEST(CtImageProcessing, PercentileAutoWlDetailedHistogramLineProfileAndCnr) {
    cv::Mat img16 = makeStepPhantom16(160, 160, 40, 120, 40, 120, 300.0, 777);
    img16.at<std::uint16_t>(2, 2) = 0;
    img16.at<std::uint16_t>(2, 3) = 65535;

    ct::ImageCanvas canvas;
    canvas.resize(300, 300);
    canvas.setImage(ct::proc::cvMatToQImageCopy(img16));

    canvas.autoWindowLevelMinMax();
    const double minMaxWidth = canvas.viewState().width;
    canvas.autoWindowLevel(0.01, 0.99);
    const double pctWidth = canvas.viewState().width;
    EXPECT_LT(pctWidth, minMaxWidth * 0.80) << "Percentile auto W/L should reject single-pixel outliers";

    const auto hist = canvas.computeDetailedHistogram(256, false);
    ASSERT_TRUE(hist.valid);
    EXPECT_EQ(hist.bins.size(), 256u);
    EXPECT_GT(hist.p95Val, hist.p05Val);

    const auto prof = ct::proc::extractLineProfile(img16, QPointF(10, 80), QPointF(150, 80), 5, 0.1);
    ASSERT_TRUE(prof.valid);
    EXPECT_GT(prof.samples.size(), 100u);
    EXPECT_GT(prof.maxVal - prof.minVal, 30000.0);
    EXPECT_GT(prof.maxAbsGrad, 5000.0);
    const QString profCsv = ct::proc::exportLineProfileCsv(prof);
    EXPECT_TRUE(profCsv.contains(QStringLiteral("DistanceMm")));

    ct::proc::MeasurementItem roiTarget, roiBg;
    roiTarget.id = 10;
    roiTarget.kind = ct::proc::MeasurementKind::Rectangle;
    roiTarget.points = {QPointF(55, 55), QPointF(105, 105)};
    roiBg.id = 11;
    roiBg.kind = ct::proc::MeasurementKind::Rectangle;
    roiBg.points = {QPointF(5, 5), QPointF(30, 30)};
    canvas.addMeasurementDirect(roiTarget);
    canvas.addMeasurementDirect(roiBg);
    canvas.setCnrReferenceMeasurementId(11);
    ASSERT_EQ(canvas.measurements().size(), 2u);
    EXPECT_GT(canvas.measurements()[0].roiStats.cnr, 50.0);
    EXPECT_NEAR(canvas.measurements()[0].roiStats.medianVal, 50000.0, 1500.0);
    EXPECT_TRUE(canvas.autoWindowLevelFromSelectedRoi(0.01, 0.99));
}

// ============================================================================
// 14. Dual-Layer Processing Presets, Corrupt JSON Rejection & Multi-Step Recipe
// ============================================================================
TEST(CtImageProcessing, DualLayerPresetStoreCorruptRejectionAndRecipeExecution) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString storePath = dir.filePath(QStringLiteral("presets.json"));

    ct::proc::ProcessingPresetStore store(storePath);
    EXPECT_GE(store.allRecipes().size(), 3u);

    ct::proc::AlgorithmPreset ap;
    ap.name = QStringLiteral("测试高斯预设");
    ap.algorithmId = QStringLiteral("denoise.gaussian");
    ap.params = {{QStringLiteral("sigma"), 2.4}};
    QString err;
    ASSERT_TRUE(store.saveAlgorithmPreset(ap, &err)) << err.toStdString();

    ct::proc::ProcessingRecipePreset rp;
    rp.name = QStringLiteral("单元测试两步配方");
    rp.description = QStringLiteral("高斯降噪 + USM 锐化");
    rp.steps = {
        {QStringLiteral("denoise.gaussian"), QStringLiteral("高斯滤波"), {{QStringLiteral("sigma"), 1.2}}, true},
        {QStringLiteral("enhance.usm"), QStringLiteral("USM 锐化"), {{QStringLiteral("sigma"), 1.5}, {QStringLiteral("amount"), 1.0}, {QStringLiteral("thresholdNorm"), 0.01}}, true}
    };
    ASSERT_TRUE(store.saveRecipe(rp, &err)) << err.toStdString();

    ct::proc::ProcessingPresetStore reloaded(storePath);
    bool foundAlgo = false, foundRec = false;
    for (const auto &p : reloaded.algorithmPresets(QStringLiteral("denoise.gaussian"))) {
        if (p.name == QStringLiteral("测试高斯预设")) foundAlgo = true;
    }
    for (const auto &r : reloaded.allRecipes()) {
        if (r.name == QStringLiteral("单元测试两步配方")) foundRec = true;
    }
    EXPECT_TRUE(foundAlgo);
    EXPECT_TRUE(foundRec);

    const std::size_t prevCount = reloaded.allRecipes().size();
    {
        QFile bad(storePath);
        ASSERT_TRUE(bad.open(QIODevice::WriteOnly | QIODevice::Truncate));
        bad.write("{corrupt_json");
    }
    EXPECT_FALSE(reloaded.load(&err));
    EXPECT_EQ(reloaded.allRecipes().size(), prevCount);

    const cv::Mat phantom = makeStepPhantom16(96, 96, 24, 72, 24, 72, 1200.0, 404);
    const auto execRes = ct::proc::ProcessingPresetStore::executeRecipe(phantom, rp);
    ASSERT_TRUE(execRes.ok) << execRes.errorMessage.toStdString();
    EXPECT_EQ(execRes.stepsExecuted, 2);
    EXPECT_EQ(execRes.outputMat.type(), CV_16UC1);
}

// ============================================================================
// 15. HDR Image Fusion & 16-bit Planar / OpenCV Stitching
// ============================================================================
TEST(CtImageProcessing, HdrFusionAnd16BitPlanarStitching) {
    cv::Mat lowExp(96, 96, CV_16UC1, cv::Scalar(4000));
    cv::rectangle(lowExp, cv::Rect(48, 0, 48, 96), cv::Scalar(32000), cv::FILLED);
    cv::Mat highExp(96, 96, CV_16UC1, cv::Scalar(24000));
    cv::rectangle(highExp, cv::Rect(48, 0, 48, 96), cv::Scalar(65000), cv::FILLED);

    ct::proc::HdrFusionOptions hdrOpt;
    hdrOpt.mode = ct::proc::HdrFusionMode::IndustrialLinear16Bit;
    hdrOpt.toneCurve = ct::proc::HdrToneCurve::LogCompress;
    const auto hdr16 = ct::proc::fuseHdrImages({lowExp, highExp}, hdrOpt);
    ASSERT_TRUE(hdr16.ok) << hdr16.errorMessage.toStdString();
    EXPECT_EQ(hdr16.outputMat.type(), CV_16UC1);

    hdrOpt.mode = ct::proc::HdrFusionMode::MertensExposureFusion;
    const auto hdrMertens = ct::proc::fuseHdrImages({lowExp, highExp}, hdrOpt);
    ASSERT_TRUE(hdrMertens.ok) << hdrMertens.errorMessage.toStdString();
    EXPECT_EQ(hdrMertens.outputMat.type(), CV_16UC1);

    cv::Mat fullScene(128, 220, CV_16UC1, cv::Scalar(12000));
    cv::rectangle(fullScene, cv::Rect(20, 20, 60, 88), cv::Scalar(42000), cv::FILLED);
    cv::circle(fullScene, cv::Point(110, 64), 26, cv::Scalar(52000), cv::FILLED);
    cv::rectangle(fullScene, cv::Rect(145, 30, 50, 70), cv::Scalar(36000), cv::FILLED);
    cv::Mat tileL = fullScene(cv::Rect(0, 0, 140, 128)).clone();
    cv::Mat tileR = fullScene(cv::Rect(80, 0, 140, 128)).clone();

    ct::proc::StitchOptions stOpt;
    stOpt.mode = ct::proc::StitchMode::Planar16BitHorizontal;
    stOpt.blendMode = ct::proc::StitchBlendMode::MultiBandLaplacian;
    stOpt.overlapHintRatio = 0.43;
    const auto stRes = ct::proc::stitchImages({tileL, tileR}, stOpt);
    ASSERT_TRUE(stRes.ok) << stRes.errorMessage.toStdString();
    EXPECT_EQ(stRes.outputMat.type(), CV_16UC1);
    EXPECT_NEAR(stRes.outputMat.cols, 220, 4);
    EXPECT_NEAR(stRes.outputMat.rows, 128, 4);
}

// ============================================================================
// 16. ITK 5.4 Deconvolution Restoration & 2D Multi-Resolution Registration
// ============================================================================
TEST(CtImageProcessing, ItkDeconvolutionAnd2DRegistration) {
    if (!ct::proc::isItkBackendAvailable()) {
        GTEST_SKIP() << "ITK 5.4 backend not enabled in this configure pass";
    }
    const cv::Mat sharp16 = makeStepPhantom16(128, 128, 36, 92, 36, 92, 0.0);
    cv::Mat blurred16;
    cv::GaussianBlur(sharp16, blurred16, cv::Size(0, 0), 1.8, 1.8);

    for (auto method : {ct::proc::DeconvMethod::Wiener,
                        ct::proc::DeconvMethod::RichardsonLucy,
                        ct::proc::DeconvMethod::Tikhonov}) {
        ct::proc::DeconvolutionOptions dopt;
        dopt.method = method;
        dopt.psfKind = ct::proc::PsfKind::GaussianFocalSpot;
        dopt.psfSigma = 1.8;
        dopt.rlIterations = 8;
        dopt.noiseVariance = 0.005;
        dopt.tikhonovLambda = 0.01;
        const auto dres = ct::proc::deconvolveImageItk(blurred16, dopt);
        ASSERT_TRUE(dres.ok) << dres.errorMessage.toStdString();
        EXPECT_EQ(dres.outputMat.type(), CV_16UC1);
        EXPECT_EQ(dres.outputMat.size(), sharp16.size());
    }

    cv::Mat fixed16(128, 128, CV_16UC1, cv::Scalar(10000));
    cv::circle(fixed16, cv::Point(64, 64), 28, cv::Scalar(48000), cv::FILLED);
    cv::rectangle(fixed16, cv::Rect(50, 26, 28, 14), cv::Scalar(34000), cv::FILLED);
    cv::GaussianBlur(fixed16, fixed16, cv::Size(0, 0), 2.0);

    cv::Mat M = (cv::Mat_<double>(2, 3) << 1.0, 0.0, 6.0, 0.0, 1.0, -4.0);
    cv::Mat moving16;
    cv::warpAffine(fixed16, moving16, M, fixed16.size(), cv::INTER_LINEAR, cv::BORDER_REPLICATE);

    ct::proc::RegistrationOptions ropt;
    ropt.transform = ct::proc::RegistrationTransformKind::Translation;
    ropt.metric = ct::proc::RegistrationMetricKind::MeanSquares;
    ropt.maxIterations = 120;
    ropt.pyramidLevels = 3;
    const auto rres = ct::proc::registerImagesItk(fixed16, moving16, ropt);
    ASSERT_TRUE(rres.ok) << rres.errorMessage.toStdString();
    EXPECT_EQ(rres.alignedMat.type(), CV_16UC1);

    cv::Mat diffBefore, diffAfter;
    cv::absdiff(fixed16, moving16, diffBefore);
    cv::absdiff(fixed16, rres.alignedMat, diffAfter);
    EXPECT_LT(cv::mean(diffAfter)[0], cv::mean(diffBefore)[0] * 0.20);

    // Also verify ITK Euler2D rigid (rotation + translation) with Mattes Mutual Information
    cv::Mat rotM = cv::getRotationMatrix2D(cv::Point2f(64.0f, 64.0f), 4.0, 1.0);
    rotM.at<double>(0, 2) += 3.0;
    rotM.at<double>(1, 2) -= 2.0;
    cv::Mat rigidMoving16;
    cv::warpAffine(fixed16, rigidMoving16, rotM, fixed16.size(), cv::INTER_LINEAR, cv::BORDER_REPLICATE);
    ct::proc::RegistrationOptions rigidOpt;
    rigidOpt.transform = ct::proc::RegistrationTransformKind::RigidEuler2D;
    rigidOpt.metric = ct::proc::RegistrationMetricKind::MattesMutualInformation;
    rigidOpt.maxIterations = 120;
    rigidOpt.pyramidLevels = 3;
    const auto rigidRes = ct::proc::registerImagesItk(fixed16, rigidMoving16, rigidOpt);
    ASSERT_TRUE(rigidRes.ok) << rigidRes.errorMessage.toStdString();
    cv::Mat rBefore, rAfter;
    cv::absdiff(fixed16, rigidMoving16, rBefore);
    cv::absdiff(fixed16, rigidRes.alignedMat, rAfter);
    EXPECT_LT(cv::mean(rAfter)[0], cv::mean(rBefore)[0] * 0.35);

    const QImage cmpOverlay = ct::proc::buildRegistrationComparison(
        fixed16, rres.alignedMat, ct::proc::RegistrationComparisonKind::RedCyanOverlay);
    EXPECT_EQ(cmpOverlay.size(), QSize(128, 128));
}

// ============================================================================
// 17. All 6 New Modeless Studio Dialogs Open, Sync & Close Cleanly
// ============================================================================
TEST(CtImageProcessing, AllNewFloatingStudioDialogsOpenAndSyncCleanly) {
    workbench::WorkbenchShell shell(testAppInfo(QStringLiteral("all-dialogs")));
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    QString idA;
    ASSERT_TRUE(images.openSample(0, &idA));
    shell.activateDocument(idA);
    QApplication::processEvents();

    images.openWindowLevelHistogramDialog();
    ASSERT_NE(images.windowLevelDialog(), nullptr);
    EXPECT_TRUE(images.windowLevelDialog()->isVisible());

    images.openLineProfileDialog();
    ASSERT_NE(images.lineProfileDialog(), nullptr);
    EXPECT_TRUE(images.lineProfileDialog()->isVisible());

    images.openCalibrationDialog(0);
    ASSERT_NE(images.calibrationDialog(), nullptr);
    EXPECT_TRUE(images.calibrationDialog()->isVisible());

    images.openFftFilterDialog();
    ASSERT_NE(images.fftDialog(), nullptr);
    EXPECT_TRUE(images.fftDialog()->isVisible());

    images.openPresetRecipeDialog();
    ASSERT_NE(images.presetRecipeDialog(), nullptr);
    EXPECT_TRUE(images.presetRecipeDialog()->isVisible());

    images.openMultiImageStudioDialog(0);
    ASSERT_NE(images.multiImageDialog(), nullptr);
    EXPECT_TRUE(images.multiImageDialog()->isVisible());

    // Verify unified progress bar begin/update/cancel/finish + crosshair + shortcut customization
    bool cancelCalled = false;
    const quint64 tid = shell.beginTask(QStringLiteral("测试任务"), 25, [&cancelCalled]() { cancelCalled = true; });
    EXPECT_EQ(shell.activeTaskCount(), 1);
    shell.updateTask(tid, 60, QStringLiteral("处理中"));
    EXPECT_TRUE(shell.cancelTask(tid));
    EXPECT_TRUE(cancelCalled);
    shell.finishTask(tid);
    EXPECT_EQ(shell.activeTaskCount(), 0);

    if (auto *win = images.activeImage(); win && win->canvas()) {
        win->canvas()->setCrosshairEnabled(true);
        win->canvas()->setCrosshairPosition(QPointF(42.0, 77.0));
        EXPECT_TRUE(win->canvas()->crosshairConfig().enabled);
        EXPECT_DOUBLE_EQ(win->canvas()->crosshairConfig().position.x(), 42.0);
        EXPECT_DOUBLE_EQ(win->canvas()->crosshairConfig().position.y(), 77.0);
    }

    EXPECT_TRUE(shell.commands().setShortcut(QStringLiteral("ct.image.fit"), QKeySequence(QStringLiteral("Ctrl+Alt+0"))));
    EXPECT_EQ(shell.commands().action(QStringLiteral("ct.image.fit"))->shortcut(),
              QKeySequence(QStringLiteral("Ctrl+Alt+0")));
    shell.commands().resetAllShortcuts();
    EXPECT_EQ(shell.commands().action(QStringLiteral("ct.image.fit"))->shortcut(),
              QKeySequence(QStringLiteral("Ctrl+0")));
}

TEST(CtImageProcessing, P2_UncalibratedMeasurementNeverFabricatesMicrometerValues) {
    auto &s = ct::AppSettings::instance();
    const int savedUnit = s.measurementUnit();
    const int savedDecimals = s.measurementDecimals();
    const auto restore = qScopeGuard([&]() {
        s.setMeasurementUnit(savedUnit);
        s.setMeasurementDecimals(savedDecimals);
    });

    s.setMeasurementDecimals(2);
    ct::proc::MeasurementItem line;
    line.id = 1;
    line.kind = ct::proc::MeasurementKind::Line;
    line.points = {QPointF(10.0, 20.0), QPointF(20.0, 20.0)};
    line.fullLengthPx = 10.0;

    ct::proc::MeasurementItem rect;
    rect.id = 2;
    rect.kind = ct::proc::MeasurementKind::Rectangle;
    rect.points = {QPointF(10.0, 10.0), QPointF(20.0, 20.0)};
    rect.widthPx = 10.0;
    rect.heightPx = 10.0;
    rect.areaPx2 = 100.0;
    rect.perimeterPx = 40.0;

    // Uncalibrated (pixelSpacingMm == 0.0) in Auto/mm/um/px MUST stay in px / px^2
    for (int unitMode : {0, 1, 2, 3}) {
        s.setMeasurementUnit(unitMode);
        const QString lineCallout = ct::ImageCanvas::formatMeasurementCallout(line, 0.0);
        const QString rectCallout = ct::ImageCanvas::formatMeasurementCallout(rect, 0.0);
        EXPECT_TRUE(lineCallout.contains(QStringLiteral("10.00 px")))
            << "unitMode=" << unitMode << " got: " << lineCallout.toStdString();
        EXPECT_FALSE(lineCallout.contains(QStringLiteral("µm")));
        EXPECT_FALSE(lineCallout.contains(QStringLiteral("mm")));
        EXPECT_TRUE(rectCallout.contains(QStringLiteral("px")))
            << "unitMode=" << unitMode << " got: " << rectCallout.toStdString();
        EXPECT_FALSE(rectCallout.contains(QStringLiteral("µm")));
        EXPECT_FALSE(rectCallout.contains(QStringLiteral("mm")));
    }

    EXPECT_TRUE(line.primaryDisplayText(0.0).contains(QStringLiteral("px")));
    EXPECT_FALSE(line.primaryDisplayText(0.0).contains(QStringLiteral("mm")));
    const QString csvUncal = ct::proc::exportMeasurementsCsv({line, rect}, 0.0);
    EXPECT_TRUE(csvUncal.contains(QStringLiteral("px")));
    EXPECT_FALSE(csvUncal.contains(QStringLiteral("µm")));

    // Calibrated (0.05 mm/px) formats accurately across um/mm/px
    s.setMeasurementUnit(2);
    EXPECT_TRUE(ct::ImageCanvas::formatMeasurementCallout(line, 0.05).contains(QStringLiteral("500.00 µm")));
    EXPECT_TRUE(ct::ImageCanvas::formatMeasurementCallout(rect, 0.05).contains(QStringLiteral("250000.00 µm²")));
    s.setMeasurementUnit(1);
    EXPECT_TRUE(ct::ImageCanvas::formatMeasurementCallout(line, 0.05).contains(QStringLiteral("0.50 mm")));
    s.setMeasurementUnit(3);
    EXPECT_TRUE(ct::ImageCanvas::formatMeasurementCallout(line, 0.05).contains(QStringLiteral("10.00 px")));
}

TEST(CtImageProcessing, P2_ProcessingSettingsDriveRuntimeConsumersAndCancelReverts) {
    auto &s = ct::AppSettings::instance();
    const double savedGamma = s.defaultGamma();
    const int savedBins = s.histogramBins();
    const bool savedLivePrev = s.filterLivePreview();
    const bool savedFftLog = s.fftLogScaleDefault();
    const int savedAlign = s.multiImageAlignMode();
    const auto restore = qScopeGuard([&]() {
        s.setDefaultGamma(savedGamma);
        s.setHistogramBins(savedBins);
        s.setFilterLivePreview(savedLivePrev);
        s.setFftLogScaleDefault(savedFftLog);
        s.setMultiImageAlignMode(savedAlign);
        s.save();
    });

    s.setDefaultGamma(2.2);
    s.setHistogramBins(128);
    s.setFilterLivePreview(false);
    s.setFftLogScaleDefault(false);
    s.setMultiImageAlignMode(2); // Affine

    workbench::WorkbenchShell shell(testAppInfo(QStringLiteral("i09-settings-consumers")));
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    QString docId;
    ASSERT_TRUE(images.openSample(0, &docId));
    shell.activateDocument(docId);
    QApplication::processEvents();

    auto *win = images.activeImage();
    ASSERT_NE(win, nullptr);
    ASSERT_NE(win->canvas(), nullptr);

    // 1. defaultGamma = 2.2 drives new image & fresh load
    EXPECT_NEAR(win->canvas()->viewState().gamma, 2.2, 1e-3);
    win->canvas()->applyWindowLevel(win->canvas()->viewState().center,
                                    win->canvas()->viewState().width, 1.0, false);
    EXPECT_NEAR(win->canvas()->viewState().gamma, 1.0, 1e-3);
    QImage freshImg(32, 32, QImage::Format_Grayscale16);
    freshImg.fill(10000);
    win->canvas()->setImage(freshImg);
    EXPECT_NEAR(win->canvas()->viewState().gamma, 2.2, 1e-3);

    // 2. histogramBins = 128 drives WindowLevelHistogramDialog
    images.openWindowLevelHistogramDialog();
    ASSERT_NE(images.windowLevelDialog(), nullptr);
    QElapsedTimer histTimer;
    histTimer.start();
    int observedBins = 0;
    while (histTimer.elapsed() < 3000) {
        QApplication::processEvents();
        for (auto *child : images.windowLevelDialog()->findChildren<QWidget *>()) {
            const QVariant v = child->property("histogramBinCount");
            if (v.isValid() && v.toInt() > 0) {
                observedBins = v.toInt();
                break;
            }
        }
        if (observedBins > 0) break;
    }
    EXPECT_EQ(observedBins, 128);

    // 3. filterLivePreview = false initializes FilterParameterDialog checkbox
    images.openFilterDialog(QStringLiteral("denoise.gaussian"));
    ASSERT_NE(images.filterDialog(), nullptr);
    auto *livePrevChk = images.filterDialog()->findChild<QCheckBox *>(QStringLiteral("FilterLivePreviewCheck"));
    ASSERT_NE(livePrevChk, nullptr);
    EXPECT_FALSE(livePrevChk->isChecked());

    // 4. fftLogScaleDefault = false initializes FftFilterDialog checkbox & alters preview
    images.openFftFilterDialog();
    ASSERT_NE(images.fftDialog(), nullptr);
    auto *fftLogChk = images.fftDialog()->findChild<QCheckBox *>(QStringLiteral("FftLogScaleCheck"));
    ASSERT_NE(fftLogChk, nullptr);
    EXPECT_FALSE(fftLogChk->isChecked());
    cv::Mat ramp(32, 32, CV_16UC1);
    for (int y = 0; y < 32; ++y) {
        auto *row = ramp.ptr<std::uint16_t>(y);
        for (int x = 0; x < 32; ++x) row[x] = static_cast<std::uint16_t>((x * 700 + y * 300) % 65535);
    }
    const auto specLog = ct::proc::computeFftSpectrumPreview(ramp, true);
    const auto specLin = ct::proc::computeFftSpectrumPreview(ramp, false);
    ASSERT_FALSE(specLog.magnitudeImage.isNull());
    ASSERT_FALSE(specLin.magnitudeImage.isNull());
    EXPECT_NE(specLog.magnitudeImage, specLin.magnitudeImage);

    // 5. multiImageAlignMode = 2 (Affine) initializes MultiImageStudioDialog transform combo
    images.openMultiImageStudioDialog(0);
    ASSERT_NE(images.multiImageDialog(), nullptr);
    auto *alignCombo = images.multiImageDialog()->findChild<QComboBox *>(
        QStringLiteral("MultiImageRegTransformCombo"));
    ASSERT_NE(alignCombo, nullptr);
    EXPECT_EQ(alignCombo->currentData().toInt(),
              static_cast<int>(ct::proc::RegistrationTransformKind::Affine));

    // 6. Cancelling SettingsDialog does NOT apply modified processing settings
    {
        ct::SettingsDialog dlg(shell.window(), nullptr, &shell.commands());
        for (auto *sp : dlg.findChildren<QDoubleSpinBox *>()) {
            if (qAbs(sp->value() - 2.2) < 1e-3 && sp->maximum() == 5.0) {
                sp->setValue(3.5);
                break;
            }
        }
        static_cast<QDialog &>(dlg).reject();
    }
    EXPECT_NEAR(s.defaultGamma(), 2.2, 1e-3);
    EXPECT_EQ(s.histogramBins(), 128);
    EXPECT_EQ(s.multiImageAlignMode(), 2);
}

TEST(CtImageProcessing, P1_Float32NaNSafetyItkCancelAndPresetAtomicity) {
    // --- P1-19: Float32 (CV_32FC1) with NaN & +-Inf handled safely across operators, stats & histogram ---
    cv::Mat f32(48, 48, CV_32FC1, cv::Scalar(1200.0f));
    cv::rectangle(f32, cv::Rect(12, 12, 24, 24), cv::Scalar(4200.0f), cv::FILLED);
    f32.at<float>(0, 0) = std::numeric_limits<float>::quiet_NaN();
    f32.at<float>(0, 1) = std::numeric_limits<float>::infinity();
    f32.at<float>(0, 2) = -std::numeric_limits<float>::infinity();

    for (const QString &algoId : {QStringLiteral("enhance.hist_eq"),
                                  QStringLiteral("enhance.clahe"),
                                  QStringLiteral("enhance.invert"),
                                  QStringLiteral("denoise.median"),
                                  QStringLiteral("denoise.nlm")}) {
        auto algo = ct::proc::ImageFilterRegistry::instance().find(algoId);
        ASSERT_NE(algo, nullptr) << algoId.toStdString();
        auto params = algo->defaultParameters();
        if (algoId == QStringLiteral("denoise.median")) params.insert(QStringLiteral("ksize"), 7);
        const auto res = algo->execute(f32, params, {});
        ASSERT_TRUE(res.ok) << algoId.toStdString() << ": " << res.errorMessage.toStdString();
        EXPECT_FALSE(res.outputMat.empty());
        EXPECT_EQ(res.outputMat.size(), f32.size());
    }

    // Float32 NaN-safe ImageBuffer stats & ROI mask stats
    const auto fBuf = ct::imaging::ImageBuffer::fromCvMatCopy(f32, 16);
    const auto bStats = ct::imaging::computeBufferStats(fBuf, 64);
    EXPECT_TRUE(bStats.valid);
    EXPECT_TRUE(std::isfinite(bStats.meanVal));
    EXPECT_TRUE(std::isfinite(bStats.minVal));
    EXPECT_TRUE(std::isfinite(bStats.maxVal));

    ct::proc::MeasurementItem rect;
    rect.id = 1;
    rect.kind = ct::proc::MeasurementKind::Rectangle;
    rect.points = {QPointF(0, 0), QPointF(40, 40)};
    ct::proc::recomputeMeasurement(rect, f32, {});
    EXPECT_TRUE(rect.roiStats.valid);
    EXPECT_TRUE(std::isfinite(rect.roiStats.meanVal));
    EXPECT_TRUE(std::isfinite(rect.roiStats.stdDev));
    EXPECT_TRUE(std::isfinite(rect.roiStats.minVal));
    EXPECT_TRUE(std::isfinite(rect.roiStats.maxVal));

    // --- P1-18: ITK 2D registration honors cancellation token cleanly ---
    if (ct::proc::isItkBackendAvailable()) {
        cv::Mat fixed16(96, 96, CV_16UC1, cv::Scalar(10000));
        cv::circle(fixed16, cv::Point(48, 48), 22, cv::Scalar(46000), cv::FILLED);
        cv::Mat moving16;
        cv::Mat M = (cv::Mat_<double>(2, 3) << 1.0, 0.0, 5.0, 0.0, 1.0, -3.0);
        cv::warpAffine(fixed16, moving16, M, fixed16.size());
        ct::proc::RegistrationOptions ropt;
        ropt.maxIterations = 200;
        ropt.pyramidLevels = 3;
        std::atomic<bool> cancelFlag{true};
        ct::proc::FilterExecutionContext fctx;
        fctx.cancel = &cancelFlag;
        const auto canceledRes = ct::proc::registerImagesItk(fixed16, moving16, ropt, fctx);
        EXPECT_TRUE(canceledRes.canceled);
        EXPECT_FALSE(canceledRes.ok);
    }

    // --- R10: Preset store write failure preserves existing in-memory recipes ---
    {
        QTemporaryDir tmp;
        ASSERT_TRUE(tmp.isValid());
        // Create a directory at the exact target file path so QSaveFile::open/commit fails deterministically!
        const QString dirAsFile = tmp.filePath(QStringLiteral("recipes_dir_collision"));
        ASSERT_TRUE(QDir().mkpath(dirAsFile));
        ct::proc::ProcessingPresetStore store(dirAsFile);
        const auto beforeCount = store.allRecipes().size();
        ct::proc::ProcessingRecipePreset bad;
        bad.id = QStringLiteral("r10.must.not.persist");
        bad.name = QStringLiteral("R10 Failure Test");
        QString err;
        EXPECT_FALSE(store.saveRecipe(bad, &err));
        EXPECT_EQ(store.allRecipes().size(), beforeCount);
        ct::proc::ProcessingRecipePreset probe;
        EXPECT_FALSE(store.findRecipe(bad.id, &probe));
    }
}

TEST(CtImageProcessing, CalibrationReferencesMergeBothOrdersWithoutMutatingOldSnapshots) {
    auto &workspace = ct::proc::CalibrationWorkspace::instance();
    const auto original = workspace.maps();
    const auto restore = qScopeGuard([&]() { workspace.setMaps(original); });
    using Kind = ct::proc::CalibrationReferenceKind;
    const ct::proc::CalibrationReference dark{cv::Mat(32, 32, CV_32FC1, cv::Scalar(1000)), CV_16U, 2, QStringLiteral("dark")};
    const ct::proc::CalibrationReference flat{cv::Mat(32, 32, CV_32FC1, cv::Scalar(50000)), CV_16U, 3, QStringLiteral("flat")};
    for (bool flatFirst : {false, true}) {
        workspace.clear();
        const auto darkRequest = workspace.beginReferenceUpdate(Kind::Dark);
        const auto flatRequest = workspace.beginReferenceUpdate(Kind::Flat);
        ASSERT_TRUE(workspace.commitReferenceUpdate(flatFirst ? flatRequest : darkRequest,
                                                   flatFirst ? flat : dark, 10000));
        const auto before = workspace.snapshot();
        cv::Mat previousGain = before.maps->gainMap32F.clone();
        ASSERT_TRUE(workspace.commitReferenceUpdate(flatFirst ? darkRequest : flatRequest,
                                                   flatFirst ? dark : flat, 10000));
        const auto result = workspace.snapshot();
        ASSERT_TRUE(result.maps->hasDark());
        ASSERT_TRUE(result.maps->hasFlat());
        EXPECT_FLOAT_EQ(result.maps->darkMap32F.at<float>(0, 0), 1000.0f);
        EXPECT_FLOAT_EQ(result.maps->flatMap32F.at<float>(0, 0), 50000.0f);
        EXPECT_NEAR(result.maps->gainMap32F.at<float>(0, 0), 10000.0 / 49000.0, 1e-6);
        EXPECT_EQ(result.maps->darkFrameCount, 2);
        EXPECT_EQ(result.maps->flatFrameCount, 3);
        if (!previousGain.empty()) {
            EXPECT_EQ(cv::norm(before.maps->gainMap32F, previousGain, cv::NORM_INF), 0.0);
            EXPECT_FALSE(before.maps->hasDark());
        }
    }
    workspace.clear();
    const auto d = workspace.beginReferenceUpdate(Kind::Dark);
    const auto f = workspace.beginReferenceUpdate(Kind::Flat);
    auto darkWork = std::async(std::launch::async, [&]() { return workspace.commitReferenceUpdate(d, dark, 10000); });
    auto flatWork = std::async(std::launch::async, [&]() { return workspace.commitReferenceUpdate(f, flat, 10000); });
    EXPECT_TRUE(darkWork.get());
    EXPECT_TRUE(flatWork.get());
    const auto merged = workspace.snapshot();
    EXPECT_TRUE(merged.maps->hasDark());
    EXPECT_TRUE(merged.maps->hasFlat());
    EXPECT_NEAR(merged.maps->gainMap32F.at<float>(0, 0), 10000.0 / 49000.0, 1e-6);
}

TEST(CtImageProcessing, CalibrationReferenceRejectsSupersededCancelledClearAndImport) {
    auto &workspace = ct::proc::CalibrationWorkspace::instance();
    const auto original = workspace.maps();
    const auto restore = qScopeGuard([&]() { workspace.setMaps(original); });
    workspace.clear();
    using Kind = ct::proc::CalibrationReferenceKind;
    const ct::proc::CalibrationReference reference{cv::Mat(16, 16, CV_32FC1, cv::Scalar(1000)), CV_16U, 1, {}};
    const auto obsolete = workspace.beginReferenceUpdate(Kind::Dark);
    const auto latest = workspace.beginReferenceUpdate(Kind::Dark);
    EXPECT_FALSE(workspace.commitReferenceUpdate(obsolete, reference, 0));
    EXPECT_TRUE(workspace.commitReferenceUpdate(latest, reference, 0));
    const auto staleVersion = workspace.version();
    const auto cleared = workspace.beginReferenceUpdate(Kind::Flat);
    workspace.clear();
    EXPECT_FALSE(workspace.commitReferenceUpdate(cleared, reference, 0));
    EXPECT_FALSE(workspace.setMapsIfVersion(original, staleVersion));
    const auto imported = workspace.beginReferenceUpdate(Kind::Dark);
    ct::proc::CalibrationMapSet importedMaps;
    importedMaps.darkMap32F = cv::Mat(16, 16, CV_32FC1, cv::Scalar(777));
    workspace.setMaps(importedMaps);
    EXPECT_FALSE(workspace.commitReferenceUpdate(imported, reference, 0));
    std::atomic<bool> cancel{true};
    ct::proc::FilterExecutionContext ctx;
    ctx.cancel = &cancel;
    const auto cancelled = workspace.beginReferenceUpdate(Kind::Dark);
    EXPECT_FALSE(workspace.commitReferenceUpdate(cancelled, reference, 0, ctx));
    EXPECT_FLOAT_EQ(workspace.snapshot().maps->darkMap32F.at<float>(0, 0), 777.0f);
}

TEST(CtImageProcessing, CalibrationDialogQueuedReferencesPreserveEachOtherAndRespectReplacement) {
    auto &workspace = ct::proc::CalibrationWorkspace::instance();
    const auto original = workspace.maps();
    const auto restore = qScopeGuard([&]() { workspace.setMaps(original); });
    auto &runtime = ct::imaging::ImageProcessingRuntime::instance();
    auto pump = [](const std::function<bool()> &ready) {
        QElapsedTimer timer;
        timer.start();
        while (!ready() && timer.elapsed() < 5000) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        QApplication::processEvents();
        return ready();
    };
    ct::ImageWindow dark(QStringLiteral("dark")), flat(QStringLiteral("flat"));
    dark.openInMemoryImage(ct::proc::cvMatToQImageCopy(cv::Mat(32, 32, CV_16UC1, cv::Scalar(1000))), QStringLiteral("暗场"));
    flat.openInMemoryImage(ct::proc::cvMatToQImageCopy(cv::Mat(32, 32, CV_16UC1, cv::Scalar(50000))), QStringLiteral("平场"));
    ct::ImageWindow *active = &dark;
    for (int scenario = 0; scenario < 4; ++scenario) {
        SCOPED_TRACE(scenario);
        workspace.clear();
        auto entered = std::make_shared<std::atomic<bool>>(false);
        auto release = std::make_shared<std::atomic<bool>>(false);
        const auto unblock = qScopeGuard([&]() { release->store(true); });
        ct::imaging::JobSubmission gate;
        gate.lane = ct::imaging::JobLane::InteractiveAnalysis;
        gate.work = [entered, release](const auto &, auto &out) {
            entered->store(true);
            while (!release->load()) std::this_thread::yield();
            out.ok = true;
        };
        ASSERT_TRUE(runtime.submit(std::move(gate)).valid());
        ASSERT_TRUE(pump([&]() { return entered->load(); }));
        ct::CalibrationDialog panel([&]() { return active; }, []() { return std::vector<ct::OpenWindowEntry>{}; }, {});
        QList<QPushButton *> buttons;
        for (auto *button : panel.findChildren<QPushButton *>()) {
            if (button->text() == QStringLiteral("设为当前图像")) buttons.append(button);
        }
        ASSERT_EQ(buttons.size(), 2);
        active = scenario == 1 ? &flat : &dark;
        buttons[scenario == 1 ? 1 : 0]->click();
        active = scenario == 1 ? &dark : &flat;
        buttons[scenario == 1 ? 0 : 1]->click();
        if (scenario == 2) workspace.clear();
        if (scenario == 3) {
            ct::proc::CalibrationMapSet imported;
            imported.darkMap32F = cv::Mat(32, 32, CV_32FC1, cv::Scalar(777));
            workspace.setMaps(std::move(imported));
        }
        release->store(true);
        ASSERT_TRUE(pump([&]() { return !runtime.hasActiveJobs(); }));
        const auto result = workspace.snapshot();
        if (scenario < 2) {
            ASSERT_TRUE(result.maps->hasDark());
            ASSERT_TRUE(result.maps->hasFlat());
            EXPECT_FLOAT_EQ(result.maps->darkMap32F.at<float>(0, 0), 1000.0f);
            EXPECT_FLOAT_EQ(result.maps->flatMap32F.at<float>(0, 0), 50000.0f);
            EXPECT_NEAR(result.maps->gainMap32F.at<float>(0, 0), 1.0, 1e-6);
            const QString captures = qEnvironmentVariable("CTSTUDIO_CALIB_CAPTURE_DIR");
            if (scenario == 0 && !captures.isEmpty()) {
                QDir().mkpath(captures);
                panel.resize(650, 720);
                panel.show();
                QApplication::processEvents();
                EXPECT_TRUE(panel.grab().save(captures + QStringLiteral("/merged-calibration.png")));
            }
        } else if (scenario == 2) {
            EXPECT_FALSE(result.maps->hasDark());
            EXPECT_FALSE(result.maps->hasFlat());
        } else {
            ASSERT_TRUE(result.maps->hasDark());
            EXPECT_FLOAT_EQ(result.maps->darkMap32F.at<float>(0, 0), 777.0f);
            EXPECT_FALSE(result.maps->hasFlat());
        }
    }
}

TEST(CtImageProcessing, CalibrationDefectUpdatesPreserveReferencesAndQueuedDarkSynthesis) {
    auto &workspace = ct::proc::CalibrationWorkspace::instance();
    const auto original = workspace.maps();
    const auto restore = qScopeGuard([&]() { workspace.setMaps(original); });
    using Kind = ct::proc::CalibrationReferenceKind;

    // 1) Workspace API: BPM import and commitDefectUpdate never drop newer dark/flat
    //    and never bump epoch_ to invalidate queued dark/flat requests.
    {
        workspace.clear();
        const ct::proc::CalibrationReference dark1{
            cv::Mat(32, 32, CV_32FC1, cv::Scalar(1000)), CV_16U, 1, QStringLiteral("dark1")};
        const ct::proc::CalibrationReference dark2{
            cv::Mat(32, 32, CV_32FC1, cv::Scalar(2000)), CV_16U, 2, QStringLiteral("dark2")};
        const ct::proc::CalibrationReference flat{
            cv::Mat(32, 32, CV_32FC1, cv::Scalar(50000)), CV_16U, 1, QStringLiteral("flat")};
        cv::Mat bpm1 = cv::Mat::zeros(32, 32, CV_8UC1);
        bpm1.at<std::uint8_t>(4, 4) = 255;
        bpm1.at<std::uint8_t>(5, 5) = 255;
        cv::Mat bpm2 = cv::Mat::zeros(32, 32, CV_8UC1);
        bpm2.at<std::uint8_t>(6, 6) = 255;

        const auto queuedDark = workspace.beginReferenceUpdate(Kind::Dark);
        const auto queuedFlat = workspace.beginReferenceUpdate(Kind::Flat);
        ASSERT_TRUE(workspace.setDefectMap(bpm1, QStringLiteral("imported.png")));
        EXPECT_TRUE(workspace.commitReferenceUpdate(queuedDark, dark1, 10000));
        EXPECT_TRUE(workspace.commitReferenceUpdate(queuedFlat, flat, 10000));
        auto snap = workspace.snapshot();
        ASSERT_TRUE(snap.maps->hasDark());
        ASSERT_TRUE(snap.maps->hasFlat());
        ASSERT_TRUE(snap.maps->hasDefectMap());
        EXPECT_FLOAT_EQ(snap.maps->darkMap32F.at<float>(0, 0), 1000.0f);
        EXPECT_EQ(snap.maps->defectPixelCount, 2);

        // Concurrent defect update started before a new dark commits: must preserve
        // the new dark AND keep a later queued dark valid!
        const auto defectReq = workspace.beginDefectUpdate();
        const auto newerDarkReq = workspace.beginReferenceUpdate(Kind::Dark);
        ASSERT_TRUE(workspace.commitReferenceUpdate(newerDarkReq, dark2, 10000));
        const auto laterDarkReq = workspace.beginReferenceUpdate(Kind::Dark);
        ASSERT_TRUE(workspace.commitDefectUpdate(defectReq, bpm2, QStringLiteral("auto")));
        snap = workspace.snapshot();
        ASSERT_TRUE(snap.maps->hasDark());
        ASSERT_TRUE(snap.maps->hasFlat());
        ASSERT_TRUE(snap.maps->hasDefectMap());
        EXPECT_FLOAT_EQ(snap.maps->darkMap32F.at<float>(0, 0), 2000.0f);
        EXPECT_EQ(snap.maps->defectPixelCount, 1);
        EXPECT_TRUE(workspace.commitReferenceUpdate(laterDarkReq, dark1, 10000));
        EXPECT_FLOAT_EQ(workspace.snapshot().maps->darkMap32F.at<float>(0, 0), 1000.0f);
        EXPECT_TRUE(workspace.snapshot().maps->hasDefectMap());

        // Clear / setMaps / newer defect update still invalidate stale defect requests.
        const auto staleByNewerBpm = workspace.beginDefectUpdate();
        ASSERT_TRUE(workspace.setDefectMap(bpm1, QStringLiteral("override.png")));
        EXPECT_FALSE(workspace.commitDefectUpdate(staleByNewerBpm, bpm2, QStringLiteral("stale")));
        const auto staleByClear = workspace.beginDefectUpdate();
        workspace.clear();
        EXPECT_FALSE(workspace.commitDefectUpdate(staleByClear, bpm2, QStringLiteral("stale")));
    }

    // 2) Real CalibrationDialog UI: Auto-detect BPM queued BEFORE Dark (must not cancel
    //    later Dark), Dark queued BEFORE Auto-detect BPM (must not drop new Dark), and
    //    BPM import while Dark is queued (must preserve both).
    {
        auto &runtime = ct::imaging::ImageProcessingRuntime::instance();
        auto pump = [](const std::function<bool()> &ready) {
            QElapsedTimer timer;
            timer.start();
            while (!ready() && timer.elapsed() < 5000) {
                QApplication::processEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            QApplication::processEvents();
            return ready();
        };

        cv::Mat darkMat(32, 32, CV_16UC1, cv::Scalar(1000));
        darkMat.at<std::uint16_t>(10, 10) = 65535; // hot pixel for auto-detect
        ct::ImageWindow win(QStringLiteral("dark-with-hot"));
        win.openInMemoryImage(ct::proc::cvMatToQImageCopy(darkMat), QStringLiteral("暗场"));
        ct::ImageWindow *active = &win;

        for (int mode = 0; mode < 3; ++mode) {
            SCOPED_TRACE(mode);
            workspace.clear();
            auto entered = std::make_shared<std::atomic<bool>>(false);
            auto release = std::make_shared<std::atomic<bool>>(false);
            const auto unblock = qScopeGuard([&]() { release->store(true); });
            ct::imaging::JobSubmission gate;
            gate.lane = ct::imaging::JobLane::InteractiveAnalysis;
            gate.work = [entered, release](const auto &, auto &out) {
                entered->store(true);
                while (!release->load()) std::this_thread::yield();
                out.ok = true;
            };
            ASSERT_TRUE(runtime.submit(std::move(gate)).valid());
            ASSERT_TRUE(pump([&]() { return entered->load(); }));

            ct::CalibrationDialog panel(
                [&]() { return active; },
                []() { return std::vector<ct::OpenWindowEntry>{}; },
                {});
            QPushButton *darkFromWinBtn = nullptr;
            QPushButton *detectBtn = nullptr;
            for (auto *btn : panel.findChildren<QPushButton *>()) {
                if (btn->text() == QStringLiteral("设为当前图像") && !darkFromWinBtn) {
                    darkFromWinBtn = btn;
                } else if (btn->text() == QStringLiteral("自动检测生成坏点图")) {
                    detectBtn = btn;
                }
            }
            ASSERT_NE(darkFromWinBtn, nullptr);
            ASSERT_NE(detectBtn, nullptr);

            if (mode == 0) {
                // Auto-detect queued FIRST, Dark queued SECOND: must NOT invalidate Dark!
                detectBtn->click();
                darkFromWinBtn->click();
            } else if (mode == 1) {
                // Dark queued FIRST, Auto-detect queued SECOND: must NOT drop Dark!
                darkFromWinBtn->click();
                detectBtn->click();
            } else {
                // Dark queued FIRST, then BPM import runs before Dark commits: keep both!
                darkFromWinBtn->click();
                cv::Mat bpm = cv::Mat::zeros(32, 32, CV_8UC1);
                bpm.at<std::uint8_t>(3, 3) = 255;
                ASSERT_TRUE(workspace.setDefectMap(bpm, QStringLiteral("manual_bpm.png")));
            }
            release->store(true);
            ASSERT_TRUE(pump([&]() { return !runtime.hasActiveJobs(); }));

            const auto result = workspace.snapshot();
            ASSERT_TRUE(result.maps->hasDark()) << "New dark reference must be preserved";
            ASSERT_TRUE(result.maps->hasDefectMap()) << "Defect map must be preserved";
            EXPECT_FLOAT_EQ(result.maps->darkMap32F.at<float>(0, 0), 1000.0f);
            EXPECT_GT(result.maps->defectPixelCount, 0);
        }
    }
}

TEST(CtImageProcessing, CalibrationCancelOldTaskHandlePreservesQueuedNewDarkTask) {
    auto &runtime = ct::imaging::ImageProcessingRuntime::instance();
    auto pump = [](const std::function<bool()> &ready) {
        QElapsedTimer timer;
        timer.start();
        while (!ready() && timer.elapsed() < 5000) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        QApplication::processEvents();
        return ready();
    };

    // 1) Runtime cancelJob(handle): running job1 + queued job2 on same coalesceKey.
    //    Canceling job1 must NOT cancel queued job2; canceling queued job2 must
    //    immediately deliver canceled completion without canceling running job1.
    {
        auto entered1 = std::make_shared<std::atomic<bool>>(false);
        auto release1 = std::make_shared<std::atomic<bool>>(false);
        const auto unblock1 = qScopeGuard([&]() { release1->store(true); });
        std::atomic<int> job1State{0}; // 1=ok, 2=canceled
        std::atomic<int> job2State{0};

        ct::imaging::JobSubmission s1;
        s1.lane = ct::imaging::JobLane::BackgroundBatch;
        s1.coalesceKey = QStringLiteral("calib.dark");
        s1.work = [entered1, release1](const ct::imaging::JobExecutionContext &ctx,
                                       ct::imaging::JobOutcome &out) {
            entered1->store(true);
            while (!release1->load()) std::this_thread::yield();
            out.canceled = ctx.isCanceled();
            out.ok = !out.canceled;
        };
        s1.onCompleted = [&](const ct::imaging::JobOutcome &out) {
            job1State.store(out.canceled ? 2 : (out.ok ? 1 : -1));
        };
        const auto h1 = runtime.submit(std::move(s1));
        ASSERT_TRUE(h1.valid());
        ASSERT_TRUE(pump([&]() { return entered1->load(); }));

        ct::imaging::JobSubmission s2;
        s2.lane = ct::imaging::JobLane::BackgroundBatch;
        s2.coalesceKey = QStringLiteral("calib.dark");
        s2.work = [](const ct::imaging::JobExecutionContext &ctx,
                     ct::imaging::JobOutcome &out) {
            out.canceled = ctx.isCanceled();
            out.ok = !out.canceled;
        };
        s2.onCompleted = [&](const ct::imaging::JobOutcome &out) {
            job2State.store(out.canceled ? 2 : (out.ok ? 1 : -1));
        };
        const auto h2 = runtime.submit(std::move(s2));
        ASSERT_TRUE(h2.valid());

        runtime.cancelJob(h1);
        release1->store(true);
        ASSERT_TRUE(pump([&]() { return job1State.load() != 0 && job2State.load() != 0; }));
        EXPECT_EQ(job1State.load(), 2);
        EXPECT_EQ(job2State.load(), 1) << "Canceling running handle1 must not cancel queued handle2";
    }
    {
        auto entered3 = std::make_shared<std::atomic<bool>>(false);
        auto release3 = std::make_shared<std::atomic<bool>>(false);
        const auto unblock3 = qScopeGuard([&]() { release3->store(true); });
        std::atomic<int> job3State{0};
        std::atomic<int> job4State{0};

        ct::imaging::JobSubmission s3;
        s3.lane = ct::imaging::JobLane::BackgroundBatch;
        s3.coalesceKey = QStringLiteral("calib.dark");
        s3.work = [entered3, release3](const ct::imaging::JobExecutionContext &ctx,
                                       ct::imaging::JobOutcome &out) {
            entered3->store(true);
            while (!release3->load()) std::this_thread::yield();
            out.canceled = ctx.isCanceled();
            out.ok = !out.canceled;
        };
        s3.onCompleted = [&](const ct::imaging::JobOutcome &out) {
            job3State.store(out.canceled ? 2 : (out.ok ? 1 : -1));
        };
        const auto h3 = runtime.submit(std::move(s3));
        ASSERT_TRUE(h3.valid());
        ASSERT_TRUE(pump([&]() { return entered3->load(); }));

        ct::imaging::JobSubmission s4;
        s4.lane = ct::imaging::JobLane::BackgroundBatch;
        s4.coalesceKey = QStringLiteral("calib.dark");
        s4.work = [](const ct::imaging::JobExecutionContext &ctx,
                     ct::imaging::JobOutcome &out) {
            out.canceled = ctx.isCanceled();
            out.ok = !out.canceled;
        };
        s4.onCompleted = [&](const ct::imaging::JobOutcome &out) {
            job4State.store(out.canceled ? 2 : (out.ok ? 1 : -1));
        };
        const auto h4 = runtime.submit(std::move(s4));
        ASSERT_TRUE(h4.valid());

        runtime.cancelJob(h4);
        ASSERT_TRUE(pump([&]() { return job4State.load() != 0; }));
        EXPECT_EQ(job4State.load(), 2) << "Canceling queued handle4 must immediately deliver canceled completion";
        release3->store(true);
        ASSERT_TRUE(pump([&]() { return job3State.load() != 0; }));
        EXPECT_EQ(job3State.load(), 1) << "Canceling queued handle4 must not cancel running handle3";
    }

    // 2) Real CalibrationDialog: invoking old dark capsule's cancel callback must NOT
    //    cancel a newer dark task queued on the same coalesceKey ("calib.dark").
    {
        auto &workspace = ct::proc::CalibrationWorkspace::instance();
        const auto original = workspace.maps();
        const auto restore = qScopeGuard([&]() { workspace.setMaps(original); });
        workspace.clear();

        ct::ImageWindow dark1(QStringLiteral("dark1")), dark2(QStringLiteral("dark2"));
        dark1.openInMemoryImage(ct::proc::cvMatToQImageCopy(cv::Mat(32, 32, CV_16UC1, cv::Scalar(1000))), QStringLiteral("暗场1"));
        dark2.openInMemoryImage(ct::proc::cvMatToQImageCopy(cv::Mat(32, 32, CV_16UC1, cv::Scalar(2500))), QStringLiteral("暗场2"));
        ct::ImageWindow *active = &dark1;

        auto entered = std::make_shared<std::atomic<bool>>(false);
        auto release = std::make_shared<std::atomic<bool>>(false);
        const auto unblock = qScopeGuard([&]() { release->store(true); });
        ct::imaging::JobSubmission gate;
        gate.lane = ct::imaging::JobLane::InteractiveAnalysis;
        gate.work = [entered, release](const auto &, auto &out) {
            entered->store(true);
            while (!release->load()) std::this_thread::yield();
            out.ok = true;
        };
        ASSERT_TRUE(runtime.submit(std::move(gate)).valid());
        ASSERT_TRUE(pump([&]() { return entered->load(); }));

        ct::CalibrationDialog panel(
            [&]() { return active; },
            []() { return std::vector<ct::OpenWindowEntry>{}; },
            {});
        quint64 nextTaskId = 1;
        QVector<std::pair<quint64, std::function<void()>>> started;
        QVector<quint64> finished;
        panel.onTaskBegin = [&](const QString &, int, std::function<void()> cancelFn) {
            const quint64 id = nextTaskId++;
            started.append({id, std::move(cancelFn)});
            return id;
        };
        panel.onTaskFinish = [&](quint64 id) {
            finished.append(id);
        };

        QPushButton *darkFromWinBtn = nullptr;
        for (auto *btn : panel.findChildren<QPushButton *>()) {
            if (btn->text() == QStringLiteral("设为当前图像")) {
                darkFromWinBtn = btn;
                break;
            }
        }
        ASSERT_NE(darkFromWinBtn, nullptr);

        active = &dark1;
        darkFromWinBtn->click();
        active = &dark2;
        darkFromWinBtn->click();
        ASSERT_EQ(started.size(), 2);

        // Cancel the OLD capsule (started[0]); must NOT cancel newer dark2 (started[1])!
        ASSERT_TRUE(static_cast<bool>(started[0].second));
        started[0].second();

        release->store(true);
        ASSERT_TRUE(pump([&]() { return !runtime.hasActiveJobs(); }));
        const auto snap = workspace.snapshot();
        ASSERT_TRUE(snap.maps->hasDark()) << "Newer dark2 must survive canceling older dark1 capsule";
        EXPECT_FLOAT_EQ(snap.maps->darkMap32F.at<float>(0, 0), 2500.0f);
        EXPECT_TRUE(finished.contains(started[0].first));
        EXPECT_TRUE(finished.contains(started[1].first));
    }
}

TEST(CtImageProcessing, CancelJobNeverDropsCompletionUnderDispatchRace) {
    auto &runtime = ct::imaging::ImageProcessingRuntime::instance();
    auto pump = [](const std::function<bool()> &ready) {
        QElapsedTimer timer;
        timer.start();
        while (!ready() && timer.elapsed() < 5000) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        QApplication::processEvents();
        return ready();
    };

    // Subtest A (80-iteration tight race): canceling a queued job right as the preceding
    // worker completes must NEVER skip it in the dispatcher without delivering onCompleted.
    for (int iter = 0; iter < 80; ++iter) {
        SCOPED_TRACE(iter);
        std::atomic<int> s1Done{0};
        std::atomic<int> s2CompletedCount{0};
        std::promise<void> s1Entered;

        ct::imaging::JobSubmission s1;
        s1.lane = ct::imaging::JobLane::BackgroundBatch;
        s1.work = [&s1Entered](const ct::imaging::JobExecutionContext &, ct::imaging::JobOutcome &out) {
            s1Entered.set_value();
            out.ok = true;
        };
        s1.onCompleted = [&s1Done](const ct::imaging::JobOutcome &) {
            ++s1Done;
        };
        const auto h1 = runtime.submit(std::move(s1));
        ASSERT_TRUE(h1.valid());
        ASSERT_EQ(s1Entered.get_future().wait_for(std::chrono::seconds(2)), std::future_status::ready);

        ct::imaging::JobSubmission s2;
        s2.lane = ct::imaging::JobLane::BackgroundBatch;
        s2.work = [](const ct::imaging::JobExecutionContext &ctx, ct::imaging::JobOutcome &out) {
            out.canceled = ctx.isCanceled();
            out.ok = !out.canceled;
        };
        s2.onCompleted = [&s2CompletedCount](const ct::imaging::JobOutcome &) {
            ++s2CompletedCount;
        };
        const auto h2 = runtime.submit(std::move(s2));
        ASSERT_TRUE(h2.valid());

        runtime.cancelJob(h2);
        ASSERT_TRUE(pump([&]() { return s1Done.load() == 1 && s2CompletedCount.load() == 1 && !runtime.hasActiveJobs(); }))
            << "iter=" << iter << " s1Done=" << s1Done.load() << " s2Completed=" << s2CompletedCount.load();
        EXPECT_EQ(s2CompletedCount.load(), 1);
    }

    // Subtest B (defense-in-depth): direct handle.cancel() while queued still delivers
    // canceled completion exactly once when the dispatcher skips it.
    {
        auto entered = std::make_shared<std::atomic<bool>>(false);
        auto release = std::make_shared<std::atomic<bool>>(false);
        const auto unblock = qScopeGuard([&]() { release->store(true); });
        std::atomic<int> s1Done{0};
        std::atomic<int> s2CompletedCount{0};
        std::atomic<bool> s2WasCanceled{false};

        ct::imaging::JobSubmission s1;
        s1.lane = ct::imaging::JobLane::BackgroundBatch;
        s1.work = [entered, release](const ct::imaging::JobExecutionContext &, ct::imaging::JobOutcome &out) {
            entered->store(true);
            while (!release->load()) std::this_thread::yield();
            out.ok = true;
        };
        s1.onCompleted = [&s1Done](const ct::imaging::JobOutcome &) { ++s1Done; };
        ASSERT_TRUE(runtime.submit(std::move(s1)).valid());
        ASSERT_TRUE(pump([&]() { return entered->load(); }));

        ct::imaging::JobSubmission s2;
        s2.lane = ct::imaging::JobLane::BackgroundBatch;
        s2.work = [](const ct::imaging::JobExecutionContext &, ct::imaging::JobOutcome &out) { out.ok = true; };
        s2.onCompleted = [&](const ct::imaging::JobOutcome &out) {
            s2WasCanceled.store(out.canceled);
            ++s2CompletedCount;
        };
        const auto h2 = runtime.submit(std::move(s2));
        ASSERT_TRUE(h2.valid());

        // Direct token cancel without cancelJob() -> dispatcher skips it and must still notify once.
        auto mutableHandle = h2;
        mutableHandle.cancel();
        release->store(true);

        ASSERT_TRUE(pump([&]() { return s1Done.load() == 1 && s2CompletedCount.load() == 1 && !runtime.hasActiveJobs(); }));
        EXPECT_EQ(s2CompletedCount.load(), 1);
        EXPECT_TRUE(s2WasCanceled.load());
    }
}

} // namespace

int main(int argc, char **argv) {
    QGuiApplication::setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);
    ct::ui::ViewportRenderSettings::configureApplicationOpenGL(argc, argv);
    QApplication app(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    const QString logDir = QDir::tempPath() +
        QStringLiteral("/ctstudio-imgproc-tests/%1/logs")
            .arg(QCoreApplication::applicationPid());
    QDir().mkpath(logDir);
    ct::i18n::installTranslators(app, QStringLiteral("zh_CN"));
    ct::logging::initialize(std::filesystem::path(logDir.toStdWString()),
                            "ctstudio-imgproc-test", false);
    ::testing::InitGoogleTest(&argc, argv);
    const int result = RUN_ALL_TESTS();
    ct::logging::shutdown();
    return result;
}

TEST(CtImageProcessing, BrowseLargeDirectory) {
    const QString path = qEnvironmentVariable("CT_BROWSE_TEST");
    if (path.isEmpty())
        return;
    const int count = qEnvironmentVariableIntValue("CT_BROWSE_COUNT");
    ct::FileExplorerPanel panel;
    panel.resize(350, 670);
    panel.show();
    QApplication::processEvents();
    auto *tree = panel.treeView();
    for (int i = 0; i < qMax(1, qEnvironmentVariableIntValue("CT_BROWSE_REPEAT")); ++i) {
        QElapsedTimer clock;
        clock.start();
        panel.setRootDirectory(path);
        auto feedback = clock.elapsed(), last = feedback, worst = feedback;
        qint64 first = -1;
        int n = 0;
        while (clock.elapsed() < 60000) {
            QApplication::processEvents(QEventLoop::AllEvents, 5);
            const auto now = clock.elapsed();
            worst = qMax(worst, now - last);
            last = now;
            n = tree->model()->rowCount(tree->rootIndex());
            if (n > 0 && first < 0)
                first = now;
            if (n >= count)
                break;
            QThread::msleep(1);
        }
        fprintf(stderr, "browse rows=%d feedback=%lld first=%lld total=%lld worst=%lld\n", n, feedback, first,
                clock.elapsed(), worst);
        ASSERT_EQ(n, count);
        if (count == 3001) {
            EXPECT_LT(first, 501);
            EXPECT_LE(clock.elapsed(), 2000);
            EXPECT_LE(worst, 100);
        }
        panel.setRootDirectory({});
        QApplication::processEvents();
    }
}

TEST(CtImageProcessing, NativeRawNineFormatsAndOrders) {
    using namespace ct::io;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    for (int id = 0; id < 9; ++id)
        for (bool be : {false, true}) {
            RawImportOptions o;
            o.width = 4;
            o.height = 1;
            o.bigEndian = be;
            o.pixelType = RawPixelType(id);
            const auto info = pixelInfo(o.pixelType);
            ImageDataDescriptor d;
            d.type = o.pixelType;
            d.bits = info.bytes * 8;
            const bool floating = o.pixelType == RawPixelType::Float32;
            const double values[] = {d.minimum(), floating ? -0.5 : d.maximum() - 1, d.maximum(),
                                     floating ? qQNaN() : 0};
            QByteArray bytes;
            for (auto v : values) {
                auto u = floating ? std::bit_cast<quint32>(float(v)) : quint32(qint64(v));
                for (int k = 0; k < info.bytes; ++k)
                    bytes.append(char(u >> (8 * (be ? info.bytes - k - 1 : k))));
            }
            QFile file(dir.filePath("plane.raw"));
            ASSERT_TRUE(file.open(QIODevice::WriteOnly));
            ASSERT_EQ(file.write(bytes), bytes.size());
            file.close();
            LoadedCtImage a;
            ASSERT_TRUE(loadRawBinaryImage(file.fileName(), o, &a));
            ASSERT_TRUE(a.native);
            EXPECT_EQ(a.native->invalid, int(floating));
            EXPECT_EQ(a.native->low, d.minimum());
            EXPECT_EQ(a.native->high, d.maximum());
            for (int i = 0; i < 3; ++i)
                EXPECT_EQ(a.native->value(i, 0), values[i]);
        }
}

#include "io/ImageCodecRegistry.h"
TEST(CtImageProcessing, NativeLosslessFormats) {
    using namespace ct::io;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    for (auto e : ImageCodecRegistry::extensions()) {
        if (e == "jpg" || e == "jpeg" || e == "webp" || e == "bmp" || e == "pgm" || isRawBinaryPath("x." + e))
            continue;
        for (int i = 0; i < 9; ++i) {
            auto t = RawPixelType(i);
            if (!ImageCodecRegistry::supports(e, t))
                continue;
            SCOPED_TRACE((e + "/" + pixelInfo(t).name).toStdString());
            EncodedImage a;
            a.studyUid = ImageCodecRegistry::uid();
            a.seriesUid = ImageCodecRegistry::uid();
            auto &g = a.geometry;
            g.width = 16;
            g.height = 8;
            g.type = t;
            g.bits = pixelInfo(t).bytes * 8;
            g.positioned = true;
            g.spacing = {.25, .5, 1.25};
            g.origin = {5, 3, -2};
            const bool hasExtendedTiff =
                ImageCodecRegistry::supports(QStringLiteral("tif"), RawPixelType::Float32);
            a.depth = (e == "mha" || e == "mhd" || e.startsWith("nii") ||
                       (e.startsWith("tif") && hasExtendedTiff))
                          ? 3
                          : 1;
            for (int k = 0; k < a.depth * 128; ++k) {
                quint32 u = t == RawPixelType::Float32 ? std::bit_cast<quint32>(float(k) * .25f - 64)
                                                       : quint32(k - 90);
                for (int j = 0; j < g.bits / 8; ++j)
                    a.bytes.append(char(u >> (8 * j)));
            }
            const auto path = dir.filePath(QString::number(i) + "." + e);
            QString error;
            if (!ImageCodecRegistry::write(path, a, error)) {
                ADD_FAILURE() << error.toStdString();
                continue;
            }
            LoadedCtImage out;
            if (!loadCtImageFile(path, &out, &error, a.depth - 1) || !out.native) {
                ADD_FAILURE() << error.toStdString();
                continue;
            }
            EXPECT_EQ(out.sliceCount, a.depth);
            EXPECT_EQ(out.native->type, t);
            if (e == "mha" || e == "mhd" || e.startsWith("nii") || e == "dcm" ||
                (e.startsWith("tif") && hasExtendedTiff)) {
                EXPECT_TRUE(out.native->positioned);
                EXPECT_NEAR(out.native->origin[0], 5, 1e-5);
                EXPECT_NEAR(out.native->origin[1], 3, 1e-5);
                EXPECT_NEAR(out.native->origin[2], -2 + 1.25 * (a.depth - 1), 1e-5);
                EXPECT_NEAR(out.native->spacing[0], .25, 1e-5);
                EXPECT_NEAR(out.native->spacing[1], .5, 1e-5);
            }
            auto ref =
                unpack(reinterpret_cast<const uchar *>(a.bytes.constData()), 16, 8 * a.depth, t, false);
            for (int k = 0; k < 128; ++k)
                if (out.native->value(k % 16, k / 16) != ref->value(k % 16, k / 16 + 8 * (a.depth - 1))) {
                    ADD_FAILURE() << "pixel " << k;
                    break;
                }
        }
    }
}

#include "processing/BatchProcessing.h"
#include <thread>
TEST(CtImageProcessing, BatchStudioMapping) {
    using namespace ct::proc;
    QTemporaryDir dir;
    BatchProcessingPlan p;
    p.directory = dir.filePath("results");
    p.raw = {4, 2, ct::io::RawPixelType::UInt32};
    p.roi = {1, 0, 2, 2};
    p.target = 1;
    p.extension = "raw";
    for (int i : {10, 2}) {
        QFile file(dir.filePath(QString::number(i) + ".raw"));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        for (int k = 0; k < 8; ++k) {
            quint32 v = k % 4 == 0 ? 0 : 4000000000u + i + k;
            file.write(reinterpret_cast<const char *>(&v), 4);
        }
        p.inputs << file.fileName();
    }
    for (int workers : {1, 4}) {
        p.workers = workers;
        BatchControl c;
        auto report = BatchProcessingEngine::run(BatchProcessingPlan::fromJson(p.toJson()), c);
        ASSERT_TRUE(report.ok()) << report.error.toStdString()
                                 << QJsonDocument(report.entries).toJson().constData();
        ASSERT_EQ(report.written, 2);
        for (int i = 0; i < 2; ++i) {
            auto item = report.entries.at(i).toObject();
            EXPECT_EQ(item["low"].toDouble(), 4000000003.);
            EXPECT_EQ(item["high"].toDouble(), 4000000016.);
            QFile file(report.folder + "/" + item["output"].toString());
            ASSERT_TRUE(file.open(QIODevice::ReadOnly));
            const auto bytes = file.readAll();
            ASSERT_EQ(bytes.size(), 8);
            for (int j = 0; j < 4; ++j)
                EXPECT_EQ(qFromLittleEndian<quint16>(bytes.constData() + j * 2),
                          std::round((i * 8 + j % 2 + 4 * (j / 2)) / 13. * 65535));
        }
    }
    p.roi = {3, 0, 2, 1};
    BatchControl c;
    auto r = BatchProcessingEngine::run(p, c);
    EXPECT_EQ(r.failed, 2);
    EXPECT_EQ(r.written, 0);
    c.cancel = true;
    EXPECT_TRUE(BatchProcessingEngine::run(p, c).canceled);
}
TEST(CtImageProcessing, BatchStudioDirectory) {
    auto path = qEnvironmentVariable("CT_BATCH_SOURCE");
    if (path.isEmpty())
        return;
    using namespace ct::proc;
    BatchProcessingPlan p;
    p.directory = qEnvironmentVariable("CT_BATCH_RESULTS");
    for (auto &item : QDir(path).entryInfoList({"*.dcm"}, QDir::Files))
        p.inputs << item.absoluteFilePath();
    ASSERT_EQ(p.inputs.size(), 3001);
    p.extension = "tif";
    p.backend = ProcessingBackend::Cpu;
    BatchControl control;
    auto report = BatchProcessingEngine::run(p, control);
    fprintf(stderr, "full batch: %s %d files %lld ms\n", qPrintable(report.folder), report.written,
            report.ms);
    ASSERT_TRUE(report.ok()) << report.error.toStdString()
                             << QJsonDocument(report.entries.first().toObject()).toJson().constData();
    EXPECT_EQ(report.written, 3001);
}

#include "ui/dialogs/BatchStudio.h"
#include "ui/windows/ImageWindow.h"
#include <QTabWidget>
TEST(CtImageProcessing, BatchStudioUi) {
    const auto root = qEnvironmentVariable("CT_BATCH_CAPTURES");
    if (root.isEmpty())
        return;
    ASSERT_TRUE(QDir().mkpath(root));
    QTemporaryDir temp;
    const auto path = temp.filePath("calibration.tif");
    QImage data(640, 480, QImage::Format_Grayscale16);
    for (int j = 0; j < data.height(); ++j) {
        auto row = reinterpret_cast<quint16 *>(data.scanLine(j));
        for (int i = 0; i < data.width(); ++i) {
            const auto radius = std::hypot(i - 320., j - 240.);
            row[i] = quint16(250 + std::max(0., 205. - radius) * 8 + (int(radius) % 42 < 4 ? 1200 : 0) + i);
        }
    }
    ASSERT_TRUE(ct::io::saveLosslessTiffFile(path, data));
    for (auto lang : {"zh_CN", "en_US"}) {
        ct::i18n::installTranslators(*qApp, QString::fromLatin1(lang));
        for (int mode : {1, 2, 3, 4}) {
            ct::AppSettings::instance().setHighContrast(mode == 4);
            ct::theme::applyAppearance(mode == 4 ? 2 : mode);
            QWidget owner;
            ct::showBatchStudio(&owner, 0, {path});
            auto *studio = owner.findChild<QDialog *>("BatchStudio");
            ASSERT_NE(studio, nullptr);
            ct::showBatchStudio(&owner, 0, {}, QRect(85, 74, 312, 241));
            auto *tabs = studio->findChild<QTabWidget *>();
            ASSERT_TRUE(tabs);
            auto prefix = root + "/" + QString::fromLatin1(lang) + "-" + QString::number(mode) + "-";
            QElapsedTimer clock;
            clock.start();
            while (clock.elapsed() < 380) {
                QApplication::processEvents();
                QThread::msleep(5);
            }
            for (int i = 0; i < 5; ++i) {
                tabs->setCurrentIndex(i);
                QApplication::processEvents();
                ASSERT_TRUE(studio->grab().save(prefix + QString::number(i) + ".png"));
            }
            studio->hide();
            ct::ImageWindow win("test");
            ASSERT_TRUE(win.openFile(path));
            win.resize(1024, 610);
            win.show();
            QApplication::processEvents();
            EXPECT_TRUE(win.statusText().contains("UInt16"));
            ASSERT_TRUE(win.grab().save(prefix + "image.png"));
        }
    }
    ct::AppSettings::instance().setHighContrast(false);
    ct::i18n::installTranslators(*qApp, QStringLiteral("zh_CN"));
}
TEST(CtImageProcessing, BatchStudioBackendParity) {
    using namespace ct::proc;
    QTemporaryDir dir;
    BatchProcessingPlan p;
    p.directory = dir.filePath("results");
    p.raw = {1280, 960, ct::io::RawPixelType::Float32};
    p.target = 1;
    p.extension = "raw";
    for (int i = 0; i < 6; ++i) {
        QFile file(dir.filePath(QString::number(i) + ".raw"));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        std::vector<float> values(1280 * 960);
        for (size_t k = 0; k < values.size(); ++k)
            values[k] = float(int((k * 317 + i) % 3000000) - 500000) * .125f;
        ASSERT_EQ(file.write(reinterpret_cast<const char *>(values.data()), values.size() * 4),
                  values.size() * 4);
        p.inputs << file.fileName();
    }
    QList<QByteArray> results;
    for (int mode = 0; mode < 3; ++mode) {
        p.workers = mode == 0 ? 1 : 6;
        p.backend = mode == 2 ? ProcessingBackend::PreferCuda : ProcessingBackend::Cpu;
        BatchControl c;
        auto report = BatchProcessingEngine::run(p, c);
        ASSERT_TRUE(report.ok()) << report.error.toStdString();
        fprintf(stderr, "benchmark workers=%d backend=%s ms=%lld\n", p.workers,
                qPrintable(report.entries.first().toObject()["backend"].toString()), report.ms);
        ASSERT_EQ(report.written, 6);
        for (int i = 0; i < 6; ++i) {
            auto entry = report.entries.at(i).toObject();
            QFile file(report.folder + "/" + entry["output"].toString());
            ASSERT_TRUE(file.open(QIODevice::ReadOnly));
            if (!mode)
                results.append(file.readAll());
            else
                EXPECT_TRUE(results.at(i) == file.readAll());
            if (mode == 2 && qEnvironmentVariableIsSet("CT_REQUIRE_CUDA"))
                EXPECT_TRUE(entry["backend"].toString().startsWith("CUDA"));
        }
    }
}

TEST(CtImageProcessing, BatchStudioRecipeVolumeAndPause) {
    using namespace ct::proc;
    QTemporaryDir dir;
    BatchProcessingPlan p;
    p.directory = dir.filePath("results");
    p.extension = "png";
    p.roi = {2, 3, 20, 16};
    auto gaussian = ImageFilterRegistry::instance().find("denoise.gaussian");
    ASSERT_TRUE(gaussian);
    p.recipe.name = "Blur";
    p.recipe.steps.push_back({gaussian->id(), gaussian->displayName(), gaussian->defaultParameters()});
    QList<QImage> expected;
    for (int i = 0; i < 4; ++i) {
        auto name = dir.filePath(QString::number(i) + ".tif");
        QImage img(32, 24, QImage::Format_Grayscale16);
        for (int y = 0; y < 24; ++y)
            for (int x = 0; x < 32; ++x)
                reinterpret_cast<quint16 *>(img.scanLine(y))[x] = quint16(i * 100 + x * y * 13);
        ASSERT_TRUE(ct::io::saveLosslessTiffFile(name, img));
        auto crop = img.copy(p.roi);
        auto result = ProcessingPresetStore::executeRecipe(
            cv::Mat(16, 20, CV_16U, crop.bits(), crop.bytesPerLine()), p.recipe);
        ASSERT_TRUE(result.ok);
        expected.append(result.outputImage);
        p.inputs << name;
    }
    BatchControl c;
    c.pause = true;
    BatchJobReport report;
    const auto restored = BatchProcessingPlan::fromJson(p.toJson());
    std::jthread worker([&] { report = BatchProcessingEngine::run(restored, c); });
    QThread::msleep(50);
    EXPECT_LT(c.stage, 3);
    c.pause = false;
    worker.join();
    ASSERT_TRUE(report.ok()) << report.error.toStdString()
                             << QJsonDocument(report.entries).toJson().constData();
    for (int i = 0; i < 4; ++i) {
        QImage img(report.folder + "/" + report.entries.at(i).toObject()["output"].toString());
        EXPECT_TRUE(img == expected.at(i));
    }
    p.recoverFrom = report.folder;
    const auto resumed = BatchProcessingEngine::run(p, c);
    ASSERT_TRUE(resumed.ok()) << resumed.error.toStdString();
    EXPECT_NE(resumed.folder, report.folder);
    for (auto entry : resumed.entries)
        EXPECT_FALSE(entry.toObject()["recoveredFrom"].toString().isEmpty());
    p.recoverFrom.clear();
    p.recipe = {};
    p.combine = Combine::Average;
    p.groupSize = 2;
    report = BatchProcessingEngine::run(p, c);
    ASSERT_TRUE(report.ok());
    EXPECT_EQ(report.written, 2);
    if (!ct::io::ImageCodecRegistry::extensions().contains("mha"))
        return;
    p.combine = Combine::Volume;
    p.groupSize = 0;
    p.manualGeometry = true;
    p.spacing = {.25, .5, 2.5};
    p.extension = "mha";
    report = BatchProcessingEngine::run(p, c);
    ASSERT_TRUE(report.ok()) << report.error.toStdString()
                             << QJsonDocument(report.entries).toJson().constData();
    ASSERT_EQ(report.written, 1);
    auto volume = report.folder + "/" + report.entries.at(0).toObject()["output"].toString();
    ct::io::LoadedCtImage image;
    ASSERT_TRUE(ct::io::loadCtImageFile(volume, &image, nullptr, 2));
    ASSERT_TRUE(image.native);
    EXPECT_EQ(image.sliceCount, 4);
    EXPECT_EQ(image.native->value(0, 0), 278);
    EXPECT_DOUBLE_EQ(image.native->origin[0], .5);
    EXPECT_DOUBLE_EQ(image.native->origin[1], 1.5);
    EXPECT_DOUBLE_EQ(image.native->origin[2], 5);
    p.inputs = {volume};
    p.extension = "tif";
    p.split = true;
    p.combine = Combine::Separate;
    p.manualGeometry = false;
    p.roi = {};
    p.firstZ = 1;
    p.lastZ = 2;
    report = BatchProcessingEngine::run(p, c);
    ASSERT_TRUE(report.ok()) << QJsonDocument(report.entries).toJson().constData();
    EXPECT_EQ(report.written, 2);
    p.inputs << dir.filePath("missing.tif");
    report = BatchProcessingEngine::run(p, c);
    EXPECT_FALSE(report.ok());
    EXPECT_EQ(report.written, 2);
    EXPECT_EQ(report.failed, 1);
}


#include "imaging/DisplayPreparationService.h"
#include "imaging/ImageBuffer.h"
#include "imaging/ImageDocument.h"
#include "ui/components/DirectoryModel.h"

TEST(CtImageProcessing, NativeNineFormatsPipelineAndDisplay) {
    using namespace ct::io;
    using namespace ct::imaging;

    const RawPixelType allTypes[] = {
        RawPixelType::UInt8,  RawPixelType::Int8,  RawPixelType::UInt16,
        RawPixelType::Int16,  RawPixelType::UInt24, RawPixelType::Int24,
        RawPixelType::UInt32, RawPixelType::Int32, RawPixelType::Float32
    };

    for (RawPixelType t : allTypes) {
        const auto info = pixelInfo(t);
        constexpr int W = 16, H = 16;
        QByteArray raw(W * H * info.bytes, Qt::Uninitialized);
        auto *dst = raw.data();
        double expectedMin = std::numeric_limits<double>::infinity();
        double expectedMax = -std::numeric_limits<double>::infinity();
        int expectedInvalid = 0;

        for (int i = 0; i < W * H; ++i) {
            quint32 bits = 0;
            if (t == RawPixelType::Float32) {
                float fv = (i == 0) ? std::numeric_limits<float>::quiet_NaN()
                           : (i == 1) ? std::numeric_limits<float>::infinity()
                           : (i == 2) ? -std::numeric_limits<float>::infinity()
                                      : static_cast<float>(i - 128) * 1.25f;
                bits = std::bit_cast<quint32>(fv);
                if (std::isfinite(fv)) {
                    expectedMin = std::min(expectedMin, double(fv));
                    expectedMax = std::max(expectedMax, double(fv));
                } else {
                    ++expectedInvalid;
                }
            } else {
                qint64 sv = 0;
                if (t == RawPixelType::UInt8) sv = i;
                else if (t == RawPixelType::Int8) sv = (i % 256) - 128;
                else if (t == RawPixelType::UInt16) sv = i * 200;
                else if (t == RawPixelType::Int16) sv = (i - 128) * 200;
                else if (t == RawPixelType::UInt24) sv = i * 50000;
                else if (t == RawPixelType::Int24) sv = (i - 128) * 50000;
                else if (t == RawPixelType::UInt32) sv = 4000000000LL + i * 1000LL;
                else if (t == RawPixelType::Int32) sv = -1500000000LL + i * 10000000LL;
                expectedMin = std::min(expectedMin, double(sv));
                expectedMax = std::max(expectedMax, double(sv));
                bits = static_cast<quint32>(sv);
            }
            for (int k = 0; k < info.bytes; ++k)
                *dst++ = static_cast<char>(bits >> (k * 8));
        }

        auto plane = unpack(reinterpret_cast<const uchar *>(raw.constData()), W, H, t, false);
        ASSERT_TRUE(plane) << info.name;
        if (t == RawPixelType::UInt16) {
            auto mut = std::make_shared<ImageDataDescriptor>(*plane);
            mut->bits = 12; // Verify validBits preserved distinctly from container bits
            plane = mut;
        }

        ImageBuffer buf = ImageBuffer::fromNativePlane(plane);
        ASSERT_FALSE(buf.isNull()) << info.name;
        EXPECT_EQ(buf.width(), W);
        EXPECT_EQ(buf.height(), H);
        EXPECT_EQ(ImageBuffer::toRawPixelType(buf.format()), t) << info.name;

        const auto stats = computeBufferStats(buf);
        ASSERT_TRUE(stats.valid) << info.name;
        EXPECT_NEAR(stats.minVal, expectedMin, 1e-4) << info.name;
        EXPECT_NEAR(stats.maxVal, expectedMax, 1e-4) << info.name;
        EXPECT_EQ(stats.invalidCount, expectedInvalid) << info.name;
        EXPECT_EQ(stats.finiteCount, W * H - expectedInvalid) << info.name;

        const auto wl = DisplayPreparationService::computeAutoWindowLevel(buf, 0.0, 1.0, 1.0, false);
        EXPECT_GT(wl.width, 0.0) << info.name;
        const QImage rendered = DisplayPreparationService::renderDisplayImage(buf, wl);
        ASSERT_EQ(rendered.width(), W) << info.name;
        ASSERT_EQ(rendered.height(), H) << info.name;
        EXPECT_EQ(rendered.format(), QImage::Format_Grayscale8);
    }
}

TEST(CtImageProcessing, ExtendedCodecsDicomDeidNiftiQformAnd24Bit) {
    using namespace ct::io;
    QTemporaryDir dir;

    // 1. DICOM de-identification & WindowCenter/Width preservation
    QString err;
    if (ImageCodecRegistry::supports(QStringLiteral("dcm"), RawPixelType::Int16)) {
        EncodedImage dcm;
        dcm.geometry.width = 16;
        dcm.geometry.height = 12;
        dcm.geometry.type = RawPixelType::Int16;
        dcm.geometry.bits = 16;
        dcm.geometry.positioned = true;
        dcm.geometry.origin = {10.0, -5.0, 2.5};
        dcm.geometry.spacing = {0.2, 0.2, 1.0};
        dcm.geometry.slope = 1.0;
        dcm.geometry.intercept = -1024.0;
        dcm.deidentify = true;
        dcm.hasWindowPreset = true;
        dcm.windowCenter = 40.0;
        dcm.windowWidth = 400.0;
        dcm.studyUid = ImageCodecRegistry::uid();
        dcm.seriesUid = ImageCodecRegistry::uid();
        dcm.bytes.resize(16 * 12 * 2);
        for (int i = 0; i < 16 * 12; ++i) {
            qint16 v = static_cast<qint16>(i * 10 - 500);
            dcm.bytes[i * 2] = static_cast<char>(v & 0xFF);
            dcm.bytes[i * 2 + 1] = static_cast<char>((v >> 8) & 0xFF);
        }
        const QString dcmPath = dir.filePath(QStringLiteral("deid.dcm"));
        ASSERT_TRUE(ImageCodecRegistry::write(dcmPath, dcm, err)) << err.toStdString();
        QFile rawDcm(dcmPath);
        ASSERT_TRUE(rawDcm.open(QIODevice::ReadOnly));
        const QByteArray rawDcmBytes = rawDcm.readAll();
        EXPECT_TRUE(rawDcmBytes.contains("ANONYMOUS"));
        EXPECT_TRUE(rawDcmBytes.contains("YES"));

        LoadedCtImage loadedDcm;
        ASSERT_TRUE(loadCtImageFile(dcmPath, &loadedDcm, &err)) << err.toStdString();
        ASSERT_TRUE(loadedDcm.native);
        EXPECT_EQ(loadedDcm.native->type, RawPixelType::Int16);
        EXPECT_NEAR(loadedDcm.native->value(0, 0), -500.0, 1e-6);
        EXPECT_NEAR(loadedDcm.native->calibrated(-500.0), -1524.0, 1e-6);
        EXPECT_TRUE(loadedDcm.native->positioned);
    }

    // 2. 24-bit big-endian & little-endian RAW round-trip
    for (RawPixelType t24 : {RawPixelType::UInt24, RawPixelType::Int24}) {
        for (bool be : {false, true}) {
            EncodedImage r24;
            r24.geometry.width = 8;
            r24.geometry.height = 6;
            r24.geometry.type = t24;
            r24.geometry.bits = 24;
            r24.bigEndian = be;
            r24.bytes.resize(8 * 6 * 3);
            for (int i = 0; i < 48; ++i) {
                qint32 v = (t24 == RawPixelType::Int24) ? (i - 24) * 300000 : i * 300000;
                quint32 u = static_cast<quint32>(v);
                r24.bytes[i * 3] = static_cast<char>(u & 0xFF);
                r24.bytes[i * 3 + 1] = static_cast<char>((u >> 8) & 0xFF);
                r24.bytes[i * 3 + 2] = static_cast<char>((u >> 16) & 0xFF);
            }
            const QString p24 = dir.filePath(QStringLiteral("test_%1_%2.raw").arg(int(t24)).arg(int(be)));
            ASSERT_TRUE(ImageCodecRegistry::write(p24, r24, err)) << err.toStdString();
            LoadedCtImage out24;
            RawImportOptions opts{8, 6, t24, be, 0, 0, 0.0};
            ASSERT_TRUE(loadRawBinaryImage(p24, opts, &out24, &err)) << err.toStdString();
            ASSERT_TRUE(out24.native);
            EXPECT_EQ(out24.native->type, t24);
            EXPECT_DOUBLE_EQ(out24.native->value(5, 3), (t24 == RawPixelType::Int24) ? (29 - 24) * 300000.0 : 29 * 300000.0);
        }
    }

    // 3. NIfTI-1 qform fallback (sform_code == 0, qform_code == 1)
    QByteArray nii(352 + 8 * 8 * 2, 0);
    auto putI32 = [&](int off, qint32 v) { std::memcpy(nii.data() + off, &v, 4); };
    auto putI16 = [&](int off, qint16 v) { std::memcpy(nii.data() + off, &v, 2); };
    auto putF32 = [&](int off, float v) { std::memcpy(nii.data() + off, &v, 4); };
    putI32(0, 348);      // sizeof_hdr
    putI16(40, 2);       // dim[0] = 2D
    putI16(42, 8);       // dim[1] = 8
    putI16(44, 8);       // dim[2] = 8
    putI16(46, 1);       // dim[3] = 1
    putI16(70, 512);     // datatype = DT_UINT16
    putI16(72, 16);      // bitpix = 16
    putF32(76, 1.0f);    // pixdim[0] = qfac = +1
    putF32(80, 0.5f);    // pixdim[1]
    putF32(84, 0.75f);   // pixdim[2]
    putF32(88, 1.25f);   // pixdim[3]
    putF32(108, 352.0f); // vox_offset
    putI16(252, 1);      // qform_code = 1
    putI16(254, 0);      // sform_code = 0 (forces qform fallback!)
    putF32(268, 12.5f);  // qoffset_x
    putF32(272, -3.5f);  // qoffset_y
    putF32(276, 7.0f);   // qoffset_z
    std::memcpy(nii.data() + 344, "n+1\0", 4);
    for (int i = 0; i < 64; ++i)
        putI16(352 + i * 2, static_cast<qint16>(i * 100));
    const QString niiPath = dir.filePath(QStringLiteral("qform_only.nii"));
    QFile nf(niiPath);
    ASSERT_TRUE(nf.open(QIODevice::WriteOnly));
    ASSERT_EQ(nf.write(nii), nii.size());
    nf.close();

    LoadedCtImage loadedNii;
    ASSERT_TRUE(loadCtImageFile(niiPath, &loadedNii, &err)) << err.toStdString();
    ASSERT_TRUE(loadedNii.native);
    EXPECT_TRUE(loadedNii.native->positioned);
    EXPECT_NEAR(loadedNii.native->spacing[0], 0.5, 1e-5);
    EXPECT_NEAR(loadedNii.native->spacing[1], 0.75, 1e-5);
    EXPECT_NEAR(loadedNii.native->origin[0], -12.5, 1e-4);
    EXPECT_NEAR(loadedNii.native->origin[1], 3.5, 1e-4);
    EXPECT_NEAR(loadedNii.native->origin[2], 7.0, 1e-4);
}

TEST(CtImageProcessing, BatchLayoutFastPathOobDisplayMapAndSignedPolicy) {
    using namespace ct::proc;
    using namespace ct::io;
    QTemporaryDir dir;
    ASSERT_TRUE(QDir(dir.path()).mkpath(QStringLiteral("src/subA")));
    ASSERT_TRUE(QDir(dir.path()).mkpath(QStringLiteral("src/subB")));

    // Create 2 UInt16 TIFFs (different sizes: 32x24 and 16x16)
    auto writeTif = [&](const QString &rel, int w, int h, quint16 base) {
        QImage img(w, h, QImage::Format_Grayscale16);
        for (int y = 0; y < h; ++y) {
            auto *row = reinterpret_cast<quint16 *>(img.scanLine(y));
            for (int x = 0; x < w; ++x)
                row[x] = quint16(base + x * 10 + y * 20);
        }
        const QString full = dir.filePath(rel);
        EXPECT_TRUE(saveLosslessTiffFile(full, img));
        return full;
    };
    const QString f1 = writeTif(QStringLiteral("src/subA/frame01.tif"), 32, 24, 100);
    const QString f2 = writeTif(QStringLiteral("src/subB/frame02.tif"), 16, 16, 200);

    // 1. Flat output layout (no 000001/ subfolder!) + preserveDirectoryStructure
    BatchProcessingPlan p;
    p.inputs = {f1, f2};
    p.directory = dir.filePath(QStringLiteral("out_flat"));
    p.extension = QStringLiteral("tif");
    p.target = -1;
    p.backend = ProcessingBackend::Cpu;
    BatchControl c;
    auto r = BatchProcessingEngine::run(p, c);
    ASSERT_TRUE(r.ok()) << r.error.toStdString();
    EXPECT_EQ(r.written, 2);
    EXPECT_TRUE(QFileInfo::exists(r.folder + QStringLiteral("/frame01.tif")));
    EXPECT_TRUE(QFileInfo::exists(r.folder + QStringLiteral("/frame02.tif")));
    EXPECT_FALSE(QFileInfo::exists(r.folder + QStringLiteral("/000001")));

    p.preserveDirectoryStructure = true;
    p.directory = dir.filePath(QStringLiteral("out_tree"));
    r = BatchProcessingEngine::run(p, c);
    ASSERT_TRUE(r.ok()) << r.error.toStdString();
    EXPECT_TRUE(QFileInfo::exists(r.folder + QStringLiteral("/subA/frame01.tif")));
    EXPECT_TRUE(QFileInfo::exists(r.folder + QStringLiteral("/subB/frame02.tif")));

    // 2. OutOfBoundsMode::Skip + inspectOutOfBounds
    p.preserveDirectoryStructure = false;
    p.roi = QRect(4, 4, 20, 16); // fits 32x24, exceeds 16x16!
    const auto oobItems = BatchProcessingEngine::inspectOutOfBounds(p);
    ASSERT_EQ(oobItems.size(), 2u);
    EXPECT_FALSE(oobItems[0].outOfBounds);
    EXPECT_TRUE(oobItems[1].outOfBounds);

    p.outOfBounds = OutOfBoundsMode::Skip;
    p.directory = dir.filePath(QStringLiteral("out_skip"));
    r = BatchProcessingEngine::run(p, c);
    ASSERT_TRUE(r.ok()) << r.error.toStdString();
    EXPECT_EQ(r.written, 1);
    EXPECT_EQ(r.skipped, 1);
    EXPECT_EQ(r.failed, 0);

    // 3. Display Mapping Export (Pseudocolor RGB24 PNG)
    BatchProcessingPlan dp;
    dp.inputs = {f1};
    dp.directory = dir.filePath(QStringLiteral("out_pseudo"));
    dp.extension = QStringLiteral("png");
    dp.backend = ProcessingBackend::Cpu;
    dp.recipe.steps.push_back({QStringLiteral("display.map"), QStringLiteral("Display Map"),
                               {{QStringLiteral("autoRange"), true},
                                {QStringLiteral("gamma"), 1.2},
                                {QStringLiteral("invert"), false},
                                {QStringLiteral("pseudocolor"), QStringLiteral("hot")}},
                               true});
    auto dr = BatchProcessingEngine::run(dp, c);
    ASSERT_TRUE(dr.ok()) << dr.error.toStdString();
    QImage pseudoOut(dr.folder + QStringLiteral("/frame01.png"));
    ASSERT_FALSE(pseudoOut.isNull());
    EXPECT_FALSE(pseudoOut.isGrayscale());

    // 4. Signed Int16 filter policy: Gaussian succeeds without clipping negatives; CLAHE explicitly rejected
    const QString signedPath = dir.filePath(QStringLiteral("signed_in.raw"));
    {
        QFile sf(signedPath);
        ASSERT_TRUE(sf.open(QIODevice::WriteOnly));
        for (int i = 0; i < 32 * 32; ++i) {
            qint16 v = static_cast<qint16>((i % 64) * 50 - 1600);
            sf.write(reinterpret_cast<const char *>(&v), 2);
        }
    }
    const bool tiffSupportsF32 = ImageCodecRegistry::supports(QStringLiteral("tif"), RawPixelType::Float32);
    BatchProcessingPlan sp;
    sp.inputs = {signedPath};
    sp.raw = {32, 32, RawPixelType::Int16, false, 0};
    sp.directory = dir.filePath(QStringLiteral("out_signed"));
    sp.extension = tiffSupportsF32 ? QStringLiteral("tif") : QStringLiteral("raw");
    sp.target = int(RawPixelType::Float32);
    sp.backend = ProcessingBackend::Cpu;
    auto gauss = ImageFilterRegistry::instance().find(QStringLiteral("denoise.gaussian"));
    ASSERT_TRUE(gauss);
    sp.recipe.steps.push_back({gauss->id(), gauss->displayName(), gauss->defaultParameters(), true});
    auto sr = BatchProcessingEngine::run(sp, c);
    ASSERT_TRUE(sr.ok()) << sr.error.toStdString();
    LoadedCtImage signedOut;
    if (tiffSupportsF32) {
        ASSERT_TRUE(loadCtImageFile(sr.folder + QStringLiteral("/signed_in.tif"), &signedOut));
    } else {
        ASSERT_TRUE(loadRawBinaryImage(sr.folder + QStringLiteral("/signed_in.raw"),
                                       {32, 32, RawPixelType::Float32, false, 0, 0, 0.0}, &signedOut));
    }
    ASSERT_TRUE(signedOut.native);
    EXPECT_LT(signedOut.native->low, -100.0); // Negative values preserved without clamping to 0!

    sp.recipe.steps.clear();
    auto clahe = ImageFilterRegistry::instance().find(QStringLiteral("enhance.clahe"));
    ASSERT_TRUE(clahe);
    sp.recipe.steps.push_back({clahe->id(), clahe->displayName(), clahe->defaultParameters(), true});
    auto cr = BatchProcessingEngine::run(sp, c);
    EXPECT_FALSE(cr.ok());
    EXPECT_EQ(cr.failed, 1);

    // 5. Conversion Preview Stats (32->16 histogram + quantization error)
    BatchProcessingPlan cp;
    cp.inputs = {f1};
    cp.target = int(RawPixelType::UInt8);
    cp.mapping = Mapping::Custom;
    cp.low = 150.0;
    cp.high = 500.0;
    const auto stats = BatchProcessingEngine::analyzeConversionPreview(cp, f1);
    ASSERT_TRUE(stats.ok) << stats.error.toStdString();
    EXPECT_GT(stats.clippedLow + stats.clippedHigh, 0);
    EXPECT_GT(stats.clippedPercent, 0.0);
    EXPECT_GE(stats.rmsQuantError, 0.0);
    EXPECT_FALSE(stats.previewImage.isNull());
}

TEST(CtImageProcessing, CustomRawRvctBatchProcessing) {
    using namespace ct::proc;
    using namespace ct::io;
    QTemporaryDir dir;
    ASSERT_TRUE(QDir(dir.path()).mkpath(QStringLiteral("rvct_src")));

    // Write sibling config.txt mimicking F:\CT\切割件铝\config.txt
    {
        QFile cfg(dir.filePath(QStringLiteral("config.txt")));
        ASSERT_TRUE(cfg.open(QIODevice::WriteOnly));
        cfg.write("size0.099\n128*96\n");
    }

    constexpr int W = 128, H = 96, HDR = 256;
    QStringList rvctFiles;
    for (int f = 0; f < 4; ++f) {
        const QString path = dir.filePath(QStringLiteral("rvct_src/proj_%1.rvct").arg(f, 4, 10, QLatin1Char('0')));
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        QByteArray header(HDR, 0);
        qint32 w32 = W, h32 = H;
        std::memcpy(header.data() + 80, &w32, 4);
        std::memcpy(header.data() + 84, &h32, 4);
        ASSERT_EQ(file.write(header), HDR);
        std::vector<float> payload(W * H);
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x)
                payload[static_cast<std::size_t>(y) * W + x] = 1000.0f + float(f * 500 + x * 4 + y * 3);
        }
        ASSERT_EQ(file.write(reinterpret_cast<const char *>(payload.data()), payload.size() * 4),
                  static_cast<qint64>(payload.size() * 4));
        rvctFiles << path;
    }

    // Verify smart RAW header dimension detection on .rvct
    const auto cands = guessRawImageDimensions(rvctFiles.first(), HDR, RawPixelType::Float32, false);
    ASSERT_FALSE(cands.empty());
    EXPECT_EQ(cands.front().width, W);
    EXPECT_EQ(cands.front().height, H);

    // Run full batch Float32 .rvct -> UInt16 TIFF with shared range mapping
    BatchProcessingPlan p;
    p.inputs = rvctFiles;
    p.directory = dir.filePath(QStringLiteral("rvct_out"));
    p.extension = QStringLiteral("tif");
    p.target = int(RawPixelType::UInt16);
    p.mapping = Mapping::Batch;
    p.forceRawInput = true;
    p.raw = {W, H, RawPixelType::Float32, false, HDR};
    p.backend = ProcessingBackend::Auto;

    BatchControl ctrl;
    const auto report = BatchProcessingEngine::run(p, ctrl);
    ASSERT_TRUE(report.ok()) << report.error.toStdString();
    EXPECT_EQ(report.written, 4);
    EXPECT_TRUE(QFileInfo::exists(report.folder + QStringLiteral("/proj_0000.tif")));
    EXPECT_TRUE(QFileInfo::exists(report.folder + QStringLiteral("/proj_0003.tif")));

    // Verify exact shared-range min/max and mapped pixel accuracy
    const double expLow = 1000.0;
    const double expHigh = 1000.0 + 3 * 500 + (W - 1) * 4 + (H - 1) * 3;
    LoadedCtImage checkImg;
    ASSERT_TRUE(loadCtImageFile(report.folder + QStringLiteral("/proj_0000.tif"), &checkImg));
    ASSERT_TRUE(checkImg.native);
    EXPECT_EQ(checkImg.native->type, RawPixelType::UInt16);
    EXPECT_DOUBLE_EQ(checkImg.native->value(0, 0), 0.0);
    const double vEnd = 1000.0 + (W - 1) * 4 + (H - 1) * 3;
    EXPECT_NEAR(checkImg.native->value(W - 1, H - 1),
                std::round((vEnd - expLow) / (expHigh - expLow) * 65535.0), 1.0);
}

TEST(CtImageProcessing, CudaResidentMultiOpParityAndBenchmark) {
    using namespace ct::proc;
    using namespace ct::io;
    const auto gpu = BatchProcessingEngine::queryCudaDevice();
    if (!gpu.available) {
        if (qEnvironmentVariableIsSet("CT_REQUIRE_CUDA"))
            FAIL() << "CT_REQUIRE_CUDA set but no CUDA device available";
        GTEST_SKIP() << "CUDA GPU not available";
    }

    QTemporaryDir dir;
    constexpr int W = 1024, H = 1024;
    QStringList inputs;
    for (int i = 0; i < 4; ++i) {
        QImage img(W, H, QImage::Format_Grayscale16);
        for (int y = 0; y < H; ++y) {
            auto *row = reinterpret_cast<quint16 *>(img.scanLine(y));
            for (int x = 0; x < W; ++x) {
                const double r = std::hypot(x - W * 0.5, y - H * 0.5);
                row[x] = static_cast<quint16>(
                    std::clamp(12000.0 + 20000.0 * std::exp(-r * r / 60000.0) + ((x * 37 + y * 17 + i * 53) % 800),
                               0.0, 65535.0));
            }
        }
        const QString p = dir.filePath(QStringLiteral("img_%1.tif").arg(i));
        ASSERT_TRUE(saveLosslessTiffFile(p, img));
        inputs << p;
    }

    struct CaseSpec {
        const char *label;
        QString algId;
        QVariantMap params;
        double maxDiffTol;
    };
    const std::vector<CaseSpec> cases = {
        {"denoise.mean", QStringLiteral("denoise.mean"), {{QStringLiteral("radius"), 2}}, 2.0},
        {"denoise.gaussian", QStringLiteral("denoise.gaussian"), {{QStringLiteral("sigma"), 2.0}}, 2.0},
        {"denoise.bilateral", QStringLiteral("denoise.bilateral"),
         {{QStringLiteral("diameter"), 9}, {QStringLiteral("sigmaSpace"), 3.0}, {QStringLiteral("sigmaColorNorm"), 0.08}}, 120.0},
        {"morph.open", QStringLiteral("morph.ops"),
         {{QStringLiteral("op"), QStringLiteral("open")}, {QStringLiteral("shape"), QStringLiteral("rect")}, {QStringLiteral("kernelSize"), 5}}, 2.0},
        {"enhance.invert", QStringLiteral("enhance.invert"), {}, 1.0},
        {"enhance.usm", QStringLiteral("enhance.usm"),
         {{QStringLiteral("sigma"), 1.5}, {QStringLiteral("amount"), 1.2}, {QStringLiteral("thresholdNorm"), 0.01}}, 40.0},
        {"freq.fft", QStringLiteral("freq.fft"),
         {{QStringLiteral("type"), QStringLiteral("lowpass")}, {QStringLiteral("profile"), QStringLiteral("gaussian")}, {QStringLiteral("d0Norm"), 0.25}}, 2500.0},
        {"restore.deconv.wiener", QStringLiteral("restore.deconv"),
         {{QStringLiteral("method"), QStringLiteral("wiener")}, {QStringLiteral("psfKind"), QStringLiteral("gaussian")}, {QStringLiteral("psfSigma"), 1.5}, {QStringLiteral("noiseVariance"), 0.01}}, 4000.0}
    };

    for (const auto &cs : cases) {
        BatchProcessingPlan planCpu;
        planCpu.inputs = inputs;
        planCpu.directory = dir.filePath(QStringLiteral("cpu_") + QLatin1String(cs.label));
        planCpu.extension = QStringLiteral("tif");
        planCpu.target = int(RawPixelType::UInt16);
        planCpu.workers = 8;
        planCpu.backend = ProcessingBackend::Cpu;
        planCpu.recipe.steps.push_back({cs.algId, QLatin1String(cs.label), cs.params, true});

        BatchProcessingPlan planGpu = planCpu;
        planGpu.directory = dir.filePath(QStringLiteral("gpu_") + QLatin1String(cs.label));
        planGpu.backend = ProcessingBackend::PreferCuda;

        BatchControl cCpu, cGpu;
        const auto rCpu = BatchProcessingEngine::run(planCpu, cCpu);
        const auto rGpu = BatchProcessingEngine::run(planGpu, cGpu);
        ASSERT_TRUE(rCpu.ok()) << cs.label << " CPU: " << rCpu.error.toStdString();
        ASSERT_TRUE(rGpu.ok()) << cs.label << " GPU: " << rGpu.error.toStdString();
        EXPECT_TRUE(rGpu.entries.first().toObject()[QStringLiteral("backend")].toString().startsWith(QStringLiteral("CUDA")))
            << cs.label << " backend=" << rGpu.entries.first().toObject()[QStringLiteral("backend")].toString().toStdString();

        LoadedCtImage a, b;
        ASSERT_TRUE(loadCtImageFile(rCpu.folder + QStringLiteral("/img_0.tif"), &a));
        ASSERT_TRUE(loadCtImageFile(rGpu.folder + QStringLiteral("/img_0.tif"), &b));
        double maxAbs = 0.0, sumSq = 0.0;
        // Compare interior pixels (excluding border padding variations on FFT/deconv)
        const int margin = 16;
        int n = 0;
        for (int y = margin; y < H - margin; ++y) {
            for (int x = margin; x < W - margin; ++x) {
                const double d = std::abs(a.native->value(x, y) - b.native->value(x, y));
                maxAbs = std::max(maxAbs, d);
                sumSq += d * d;
                ++n;
            }
        }
        const double rms = std::sqrt(sumSq / std::max(1, n));
        fprintf(stderr, "CUDA_PARITY %-22s CPU=%4lldms  GPU=%4lldms  RMS=%7.2f  MaxDiff=%7.2f\n",
                cs.label, rCpu.ms, rGpu.ms, rms, maxAbs);
        EXPECT_LE(rms, cs.maxDiffTol) << cs.label;
    }
}

TEST(CtImageProcessing, DirectoryModelInMemoryResort) {
    QTemporaryDir dir;
    for (int i = 0; i < 600; ++i) {
        QFile f(dir.filePath(QStringLiteral("slice_%1.dcm").arg(i, 4, 10, QLatin1Char('0'))));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(i % 50 + 1, 'x'));
    }
    ct::DirectoryModel model(nullptr);
    bool busy = true;
    model.status = [&](bool b, bool) { busy = b; };
    model.open(dir.path(), false);
    QElapsedTimer t;
    t.start();
    while (busy && t.elapsed() < 5000) {
        QApplication::processEvents();
        QThread::msleep(5);
    }
    ASSERT_EQ(model.rowCount(), 600);
    EXPECT_EQ(model.data(model.index(0, 0), Qt::DisplayRole).toString(), QStringLiteral("slice_0000.dcm"));

    model.sort(0, Qt::DescendingOrder);
    t.restart();
    while (model.data(model.index(0, 0), Qt::DisplayRole).toString() != QStringLiteral("slice_0599.dcm") &&
           t.elapsed() < 3000) {
        QApplication::processEvents();
        QThread::msleep(5);
    }
    EXPECT_EQ(model.data(model.index(0, 0), Qt::DisplayRole).toString(), QStringLiteral("slice_0599.dcm"));
}

TEST(CtImageProcessing, RealDatasetsReadOnlyBenchmarks) {
    using namespace ct::proc;
    using namespace ct::io;
    const QString resultsRoot = qEnvironmentVariable("CT_BATCH_RESULTS");
    if (resultsRoot.isEmpty())
        return;

    // 1. Real ELCB dataset: 1,440 LZW-compressed UInt16 TIFFs (3079x3132)
    const QString elcbDir = qEnvironmentVariable("CT_BATCH_ELCB_SOURCE");
    if (!elcbDir.isEmpty()) {
        BatchProcessingPlan p;
        p.directory = QDir(resultsRoot).filePath(QStringLiteral("elcb"));
        for (const auto &fi : QDir(elcbDir).entryInfoList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files))
            p.inputs << fi.absoluteFilePath();
        ASSERT_GT(p.inputs.size(), 0);
        const int limit = qEnvironmentVariableIntValue("CT_BATCH_LIMIT");
        if (limit > 0 && p.inputs.size() > limit)
            p.inputs = p.inputs.mid(0, limit);
        p.extension = QStringLiteral("tif");
        p.target = -1;
        p.roi = QRect(400, 400, 1200, 1200);
        p.backend = ProcessingBackend::Auto;
        BatchControl c;
        const auto r = BatchProcessingEngine::run(p, c);
        fprintf(stderr, "REAL_ELCB count=%d written=%d failed=%d ms=%lld folder=%s\n",
                int(p.inputs.size()), r.written, r.failed, r.ms, qPrintable(r.folder));
        ASSERT_TRUE(r.ok()) << r.error.toStdString();
        EXPECT_EQ(r.written, int(p.inputs.size()));
    }

    // 2. Real Aluminum Cutout dataset: 720 custom .rvct RAW files (1263x1112 Float32 LE, 256B header)
    const QString rvctDir = qEnvironmentVariable("CT_BATCH_RVCT_SOURCE");
    if (!rvctDir.isEmpty()) {
        BatchProcessingPlan p;
        p.directory = QDir(resultsRoot).filePath(QStringLiteral("rvct"));
        for (const auto &fi : QDir(rvctDir).entryInfoList({QStringLiteral("*.rvct")}, QDir::Files))
            p.inputs << fi.absoluteFilePath();
        ASSERT_GT(p.inputs.size(), 0);
        const int limit = qEnvironmentVariableIntValue("CT_BATCH_LIMIT");
        if (limit > 0 && p.inputs.size() > limit)
            p.inputs = p.inputs.mid(0, limit);
        p.forceRawInput = true;
        p.raw = {1263, 1112, RawPixelType::Float32, false, 256};
        p.extension = QStringLiteral("tif");
        p.target = int(RawPixelType::UInt16);
        p.mapping = Mapping::Batch;
        for (int mode = 0; mode < 2; ++mode) {
            p.backend = (mode == 0) ? ProcessingBackend::Cpu : ProcessingBackend::PreferCuda;
            p.workers = 8;
            BatchControl c;
            const auto r = BatchProcessingEngine::run(p, c);
            fprintf(stderr, "REAL_RVCT mode=%s count=%d written=%d failed=%d ms=%lld backend=%s folder=%s\n",
                    mode == 0 ? "CPU" : "CUDA", int(p.inputs.size()), r.written, r.failed, r.ms,
                    qPrintable(r.entries.first().toObject()[QStringLiteral("backend")].toString()),
                    qPrintable(r.folder));
            ASSERT_TRUE(r.ok()) << r.error.toStdString();
            EXPECT_EQ(r.written, int(p.inputs.size()));
        }
    }
}


#include <QLabel>
#include <QToolButton>

TEST(CtImageProcessing, ImageWindowStatusBarCompactToggle) {
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("compact_test.tif"));
    QImage img(320, 240, QImage::Format_Grayscale16);
    for (int y = 0; y < 240; ++y) {
        auto *row = reinterpret_cast<quint16 *>(img.scanLine(y));
        for (int x = 0; x < 320; ++x) row[x] = quint16(1000 + x * 5 + y * 3);
    }
    ASSERT_TRUE(ct::io::saveLosslessTiffFile(path, img));

    const bool prevPref = ct::AppSettings::instance().showFullImageStatus();
    auto restore = qScopeGuard([prevPref] {
        ct::AppSettings::instance().setShowFullImageStatus(prevPref);
    });
    ct::AppSettings::instance().setShowFullImageStatus(false);

    ct::ImageWindow win(QStringLiteral("compact_win"));
    ASSERT_TRUE(win.openFile(path));
    win.resize(1024, 600);
    win.show();
    QApplication::processEvents();

    // Default compact mode: only zoom + resolution + raw probe; W/L label hidden
    EXPECT_FALSE(win.isFullStatusVisible());
    auto *infoLbl = win.findChild<QLabel *>(QStringLiteral("ImageInfo"));
    auto *wlLbl = win.findChild<QLabel *>(QStringLiteral("ImageWL"));
    auto *toggleBtn = win.findChild<QToolButton *>(QStringLiteral("ImageStatusDetailToggle"));
    ASSERT_NE(infoLbl, nullptr);
    ASSERT_NE(wlLbl, nullptr);
    ASSERT_NE(toggleBtn, nullptr);
    EXPECT_EQ(infoLbl->text(), QStringLiteral("320 × 240"));
    EXPECT_FALSE(wlLbl->isVisible());
    EXPECT_TRUE(win.canvas()->compactProbeReadout());
    // Full metadata API still accessible even in compact UI mode
    EXPECT_TRUE(win.statusText().contains(QStringLiteral("UInt16")));

    // Toggle Details ON -> persists preference and shows full metadata & W/L
    toggleBtn->click();
    QApplication::processEvents();
    EXPECT_TRUE(win.isFullStatusVisible());
    EXPECT_TRUE(ct::AppSettings::instance().showFullImageStatus());
    EXPECT_FALSE(win.canvas()->compactProbeReadout());
    EXPECT_TRUE(wlLbl->isVisible());
    EXPECT_TRUE(infoLbl->text().contains(QStringLiteral("UInt16")));

    // Toggle back to Compact
    toggleBtn->click();
    QApplication::processEvents();
    EXPECT_FALSE(win.isFullStatusVisible());
    EXPECT_FALSE(ct::AppSettings::instance().showFullImageStatus());
    EXPECT_EQ(infoLbl->text(), QStringLiteral("320 × 240"));
    EXPECT_FALSE(wlLbl->isVisible());
}

TEST(CtImageProcessing, AutoRawDetectAndCustomFileCandidates) {
    using namespace ct::io;
    QTemporaryDir dir;
    ASSERT_TRUE(QDir(dir.path()).mkpath(QStringLiteral("Projection Data")));
    {
        QFile cfg(dir.filePath(QStringLiteral("config.txt")));
        ASSERT_TRUE(cfg.open(QIODevice::WriteOnly));
        cfg.write("size0.099\n160*120\n");
    }
    const QString rvctPath = dir.filePath(QStringLiteral("Projection Data/slice_0001.rvct"));
    {
        QFile f(rvctPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        QByteArray hdr(256, 0);
        qint32 w = 160, h = 120;
        std::memcpy(hdr.data() + 80, &w, 4);
        std::memcpy(hdr.data() + 84, &h, 4);
        ASSERT_EQ(f.write(hdr), 256);
        std::vector<float> pix(160 * 120, 42.5f);
        ASSERT_EQ(f.write(reinterpret_cast<const char *>(pix.data()), pix.size() * 4),
                  static_cast<qint64>(pix.size() * 4));
    }

    EXPECT_TRUE(isCustomRawCandidatePath(rvctPath));
    EXPECT_FALSE(isCustomRawCandidatePath(dir.filePath(QStringLiteral("config.txt"))));
    EXPECT_FALSE(isCustomRawCandidatePath(dir.filePath(QStringLiteral("notes.json"))));

    const auto det = detectCustomRawFormat(rvctPath);
    ASSERT_TRUE(det.found);
    EXPECT_TRUE(det.highConfidence);
    EXPECT_EQ(det.options.width, 160);
    EXPECT_EQ(det.options.height, 120);
    EXPECT_EQ(det.options.headerBytes, 256);
    EXPECT_EQ(det.options.pixelType, RawPixelType::Float32);
    EXPECT_NEAR(det.options.pixelSpacingMm, 0.099, 1e-6);

    LoadedCtImage loaded;
    QString err;
    ASSERT_TRUE(loadRawBinaryImage(rvctPath, det.options, &loaded, &err)) << err.toStdString();
    ASSERT_TRUE(loaded.native);
    EXPECT_NEAR(loaded.native->value(10, 10), 42.5, 1e-5);
}

TEST(CtImageProcessing, BatchRegistrationStitchAndHdrFullOptions) {
    using namespace ct::proc;
    using namespace ct::io;
    QTemporaryDir dir;

    auto makePattern = [&](const QString &name, int dx, int dy, double gain) {
        QImage img(96, 96, QImage::Format_Grayscale16);
        for (int y = 0; y < 96; ++y) {
            auto *row = reinterpret_cast<quint16 *>(img.scanLine(y));
            for (int x = 0; x < 96; ++x) {
                const double r1 = std::hypot(x - (48 + dx), y - (48 + dy));
                const double r2 = std::hypot(x - (28 + dx), y - (34 + dy));
                const double v = (5000.0 + 30000.0 * std::exp(-r1 * r1 / 180.0) +
                                  18000.0 * std::exp(-r2 * r2 / 60.0)) * gain;
                row[x] = static_cast<quint16>(std::clamp(v, 0.0, 65535.0));
            }
        }
        const QString full = dir.filePath(name);
        EXPECT_TRUE(saveLosslessTiffFile(full, img));
        return full;
    };

    BatchControl c;
    if (ct::proc::isItkBackendAvailable()) {
        // 1. Batch Registration with external fixed reference
        const QString refPath = makePattern(QStringLiteral("fixed_ref.tif"), 0, 0, 1.0);
        const QString mov1 = makePattern(QStringLiteral("mov_1.tif"), 3, -2, 1.0);
        const QString mov2 = makePattern(QStringLiteral("mov_2.tif"), -2, 3, 1.0);

        BatchProcessingPlan regPlan;
        regPlan.inputs = {mov1, mov2};
        regPlan.directory = dir.filePath(QStringLiteral("out_reg"));
        regPlan.extension = QStringLiteral("png");
        regPlan.combine = Combine::Register;
        regPlan.fixedReferencePath = refPath;
        regPlan.regTransform = int(RegistrationTransformKind::Translation);
        regPlan.regMetric = int(RegistrationMetricKind::MeanSquares);
        regPlan.regMaxIterations = 40;
        regPlan.regPyramidLevels = 2;
        regPlan.regOutputMode = int(RegistrationComparisonKind::AlignedMoving);
        auto regRep = BatchProcessingEngine::run(BatchProcessingPlan::fromJson(regPlan.toJson()), c);
        ASSERT_TRUE(regRep.ok()) << regRep.error.toStdString();
        EXPECT_EQ(regRep.written, 2);
    }

    // 2. Batch Stitching with full options (2 groups of 2 tiles -> 2 stitched outputs)
    const QString s1 = makePattern(QStringLiteral("st_1.tif"), -8, 0, 1.0);
    const QString s2 = makePattern(QStringLiteral("st_2.tif"), 8, 0, 1.0);
    const QString s3 = makePattern(QStringLiteral("st_3.tif"), -8, 4, 1.0);
    const QString s4 = makePattern(QStringLiteral("st_4.tif"), 8, 4, 1.0);
    BatchProcessingPlan stPlan;
    stPlan.inputs = {s1, s2, s3, s4};
    stPlan.directory = dir.filePath(QStringLiteral("out_stitch"));
    stPlan.extension = QStringLiteral("tif");
    stPlan.combine = Combine::Stitch;
    stPlan.groupSize = 2;
    stPlan.stitchMode = int(StitchMode::Planar16BitHorizontal);
    stPlan.stitchBlendMode = int(StitchBlendMode::MultiBandLaplacian);
    stPlan.stitchOverlapRatio = 0.25;
    stPlan.stitchGainComp = true;
    auto stRep = BatchProcessingEngine::run(BatchProcessingPlan::fromJson(stPlan.toJson()), c);
    ASSERT_TRUE(stRep.ok()) << stRep.error.toStdString();
    EXPECT_EQ(stRep.written, 2);

    // 3. Batch HDR Fusion with auto geometric weights & full tone curve options (2 groups of 3 -> 2 HDR outputs)
    QStringList hdrInputs;
    for (int g = 0; g < 2; ++g) {
        hdrInputs << makePattern(QStringLiteral("hdr_%1_a.tif").arg(g), 0, 0, 0.35);
        hdrInputs << makePattern(QStringLiteral("hdr_%1_b.tif").arg(g), 0, 0, 0.85);
        hdrInputs << makePattern(QStringLiteral("hdr_%1_c.tif").arg(g), 0, 0, 1.60);
    }
    BatchProcessingPlan hdrPlan;
    hdrPlan.inputs = hdrInputs;
    hdrPlan.directory = dir.filePath(QStringLiteral("out_hdr"));
    hdrPlan.extension = QStringLiteral("tif");
    hdrPlan.combine = Combine::Hdr;
    hdrPlan.groupSize = 3;
    hdrPlan.hdrMode = int(HdrFusionMode::IndustrialLinear16Bit);
    hdrPlan.hdrToneCurve = int(HdrToneCurve::LogCompress);
    hdrPlan.hdrDarkFloor = 0.02;
    hdrPlan.hdrSatCeil = 0.96;
    hdrPlan.hdrToneGamma = 1.1;
    auto hdrRep = BatchProcessingEngine::run(BatchProcessingPlan::fromJson(hdrPlan.toJson()), c);
    ASSERT_TRUE(hdrRep.ok()) << hdrRep.error.toStdString();
    EXPECT_EQ(hdrRep.written, 2);

    // 4. Native group preview buffer works cleanly for HDR
    LoadedCtImage prevLoaded;
    QString prevErr;
    ASSERT_TRUE(BatchProcessingEngine::previewGroupBuffer(hdrPlan, hdrInputs.mid(0, 3), &prevLoaded, prevErr))
        << prevErr.toStdString();
    ASSERT_TRUE(prevLoaded.native);
    EXPECT_EQ(prevLoaded.native->width, 96);
    EXPECT_EQ(prevLoaded.native->height, 96);
}

TEST(CtImageProcessing, BatchStudioEmbeddedImageWindowAndPlanTransfer) {
    using namespace ct::proc;
    QTemporaryDir dir;
    const QString imgPath = dir.filePath(QStringLiteral("sample_embed.tif"));
    QImage img(256, 192, QImage::Format_Grayscale16);
    for (int y = 0; y < 192; ++y) {
        auto *row = reinterpret_cast<quint16 *>(img.scanLine(y));
        for (int x = 0; x < 256; ++x) row[x] = quint16(500 + x * 100 + y * 50);
    }
    ASSERT_TRUE(ct::io::saveLosslessTiffFile(imgPath, img));

    QWidget owner;
    BatchProcessingPlan preset;
    preset.inputs = {imgPath};
    preset.combine = Combine::Hdr;
    preset.hdrMode = 1;
    preset.hdrToneCurve = 2;
    preset.roi = QRect(20, 30, 100, 80);

    ct::showBatchStudioWithPlan(&owner, 3, preset);
    auto *studio = owner.findChild<QDialog *>(QStringLiteral("BatchStudio"));
    ASSERT_NE(studio, nullptr);
    auto *previewWin = dynamic_cast<ct::ImageWindow *>(
        studio->findChild<QWidget *>(QStringLiteral("BatchPreviewImageWindow")));
    ASSERT_NE(previewWin, nullptr);

    QElapsedTimer t;
    t.start();
    while (!previewWin->hasImage() && t.elapsed() < 3000) {
        QApplication::processEvents();
        QThread::msleep(10);
    }
    ASSERT_TRUE(previewWin->hasImage());
    EXPECT_EQ(previewWin->canvas()->imageSize(), QSize(256, 192));
    // Native 16-bit precision preserved inside BatchStudio preview!
    ASSERT_TRUE(previewWin->canvas()->activeBuffer().native);
    EXPECT_EQ(previewWin->canvas()->activeBuffer().native->type, ct::io::RawPixelType::UInt16);
}

TEST(CtImageProcessing, Pr8ReviewP0P1Regressions) {
    using namespace ct::io;
    using namespace ct::imaging;
    using namespace ct::proc;

    // 1. P0 #1: Float32 unpack must ignore validBits<32 and never apply integer bitmask/sign-extension
    {
        std::array<float, 4> vals = {-1234.5f, 0.25f, 42.75f, 99999.5f};
        auto plane = unpack(reinterpret_cast<const uchar *>(vals.data()), 2, 2,
                            RawPixelType::Float32, false, /*valid=*/16);
        ASSERT_TRUE(plane);
        EXPECT_EQ(plane->bits, 32);
        EXPECT_NEAR(plane->value(0, 0), -1234.5, 1e-4);
        EXPECT_NEAR(plane->value(1, 0), 0.25, 1e-6);
        EXPECT_NEAR(plane->value(0, 1), 42.75, 1e-6);
        EXPECT_NEAR(plane->value(1, 1), 99999.5, 1e-2);
        cv::Mat f32(2, 2, CV_32FC1, vals.data());
        auto buf = ImageBuffer::fromCvMatCopy(f32);
        EXPECT_EQ(buf.validBits(), 32);
    }

    // 2. P0 #2: withNativeMetadata on >65,536 px Float32 produces valid non-black toQImage() & safe OOB value()
    {
        cv::Mat bigF32(300, 300, CV_32FC1);
        for (int y = 0; y < 300; ++y)
            for (int x = 0; x < 300; ++x)
                bigF32.at<float>(y, x) = -1.0f + 2.0f * static_cast<float>(x) / 299.0f;
        auto buf = ImageBuffer::fromCvMatCopy(bigF32).withNativeMetadata();
        ASSERT_TRUE(buf.native);
        EXPECT_DOUBLE_EQ(buf.native->value(-1, 0), 0.0);
        EXPECT_DOUBLE_EQ(buf.native->value(9999, 9999), 0.0);
        const QImage disp = buf.toQImage();
        ASSERT_FALSE(disp.isNull());
        const auto *row = reinterpret_cast<const quint16 *>(disp.constScanLine(150));
        EXPECT_EQ(row[0], 0);
        EXPECT_GT(row[299], 60000);
    }

    // 3. P0 #3: computeDetailedHistogramSync without native descriptor handles Int8/Int16 safely & preserves rangeMin
    {
        cv::Mat s16(16, 16, CV_16SC1);
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x)
                s16.at<qint16>(y, x) = static_cast<qint16>(-2000 + (y * 16 + x) * 20);
        auto buf = ImageBuffer::fromCvMatCopy(s16);
        ASSERT_FALSE(buf.native);
        const auto h = DisplayPreparationService::computeDetailedHistogramSync(buf, 64, std::nullopt);
        ASSERT_TRUE(h.valid);
        EXPECT_LT(h.minVal, -1900.0);
        EXPECT_LT(h.rangeMin, -1900.0);
        EXPECT_GT(h.maxVal, 3000.0);

        cv::Mat s8(8, 8, CV_8SC1);
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x)
                s8.at<qint8>(y, x) = static_cast<qint8>(-60 + (y * 8 + x) * 2);
        auto buf8 = ImageBuffer::fromCvMatCopy(s8);
        const auto h8 = DisplayPreparationService::computeDetailedHistogramSync(buf8, 32, std::nullopt);
        ASSERT_TRUE(h8.valid);
        EXPECT_NEAR(h8.minVal, -60.0, 1e-6);
        EXPECT_NEAR(h8.rangeMin, -60.0, 1e-6);
    }

    // 4. P0 #8: Destroying DirectoryModel immediately after async sort() must not crash (no UAF)
    {
        QTemporaryDir d;
        ASSERT_TRUE(d.isValid());
        for (int i = 0; i < 64; ++i) {
            QFile f(d.filePath(QStringLiteral("file_%1.raw").arg(i)));
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            f.write("ab");
        }
        {
            ct::DirectoryModel model(nullptr);
            model.open(d.path(), false);
            QElapsedTimer t;
            t.start();
            while (model.rowCount() < 64 && t.elapsed() < 3000) {
                QApplication::processEvents();
                QThread::msleep(5);
            }
            model.sort(0, Qt::DescendingOrder);
            // Destroy immediately while QThreadPool sort may still be in flight
        }
        QThreadPool::globalInstance()->waitForDone(3000);
        QApplication::processEvents();
    }

    // 5. P1 #6: Duplicate basenames including pre-existing _000001 suffix must not collide
    {
        QTemporaryDir d;
        ASSERT_TRUE(QDir(d.path()).mkpath(QStringLiteral("a")));
        ASSERT_TRUE(QDir(d.path()).mkpath(QStringLiteral("b")));
        auto mk = [&](const QString &rel) {
            QImage im(16, 16, QImage::Format_Grayscale8);
            im.fill(42);
            const QString full = d.filePath(rel);
            EXPECT_TRUE(im.save(full, "PNG"));
            return full;
        };
        const QString p1 = mk(QStringLiteral("a/img.png"));
        const QString p2 = mk(QStringLiteral("b/img.png"));
        const QString p3 = mk(QStringLiteral("a/img_000002.png"));
        BatchProcessingPlan plan;
        plan.inputs = {p1, p2, p3};
        plan.directory = d.filePath(QStringLiteral("out_dedup"));
        plan.extension = QStringLiteral("png");
        plan.backend = ProcessingBackend::Cpu;
        BatchControl ctrl;
        const auto rep = BatchProcessingEngine::run(plan, ctrl);
        ASSERT_TRUE(rep.ok()) << rep.error.toStdString();
        EXPECT_EQ(rep.written, 3);
        const QStringList outs = QDir(rep.folder).entryList({QStringLiteral("*.png")}, QDir::Files);
        EXPECT_EQ(outs.size(), 3);
    }

    // 6. P1 #8: Unknown headerless binary file must NOT be marked highConfidence by detectCustomRawFormat
    {
        QTemporaryDir d;
        const QString binPath = d.filePath(QStringLiteral("mystery.bin"));
        QFile f(binPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        QByteArray payload(64 * 64 * 4, '\x5a'); // square 64x64 Float32 size, no header, no config.txt
        ASSERT_EQ(f.write(payload), payload.size());
        f.close();
        const auto det = detectCustomRawFormat(binPath);
        EXPECT_FALSE(det.highConfidence);
    }

    // 7. Round-2 P2 #2: All-NaN Float32 descriptor still produces a valid display QImage (does not refuse to open)
    {
        std::array<float, 4> nans = {
            std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
            -std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()
        };
        auto plane = unpack(reinterpret_cast<const uchar *>(nans.data()), 2, 2, RawPixelType::Float32, false);
        ASSERT_TRUE(plane);
        EXPECT_EQ(plane->finite, 0);
        EXPECT_EQ(plane->invalid, 4);
        EXPECT_FALSE(plane->display().isNull());
    }

    // 8. Round-2 P2 #1: extractLineProfile normalizes mean/stdDev by validSamples and sets valid=false on all-NaN
    {
        cv::Mat m(8, 16, CV_32FC1, cv::Scalar(100.0f));
        for (int x = 0; x < 8; ++x) m.at<float>(4, x) = std::numeric_limits<float>::quiet_NaN();
        const auto prof = extractLineProfile(m, QPointF(0.0, 4.0), QPointF(15.0, 4.0), 1, 0.0);
        ASSERT_TRUE(prof.valid);
        EXPECT_NEAR(prof.meanVal, 100.0, 1e-6);
        EXPECT_NEAR(prof.stdDev, 0.0, 1e-6);

        cv::Mat allNan(8, 8, CV_32FC1, cv::Scalar(std::numeric_limits<float>::quiet_NaN()));
        const auto badProf = extractLineProfile(allNan, QPointF(0.0, 4.0), QPointF(7.0, 4.0), 1, 0.0);
        EXPECT_FALSE(badProf.valid);
    }

    // 9. Round-2 P1 #2: Mixed pixel types (UInt16 + Float32) under Mapping::Batch must use shared batch range
    {
        QTemporaryDir d;
        const QString f0 = d.filePath(QStringLiteral("00_u16.tif"));
        const QString f1 = d.filePath(QStringLiteral("01_f32.raw"));
        QImage u16(16, 16, QImage::Format_Grayscale16);
        u16.fill(1000);
        ASSERT_TRUE(saveLosslessTiffFile(f0, u16));
        QFile rf(f1);
        ASSERT_TRUE(rf.open(QIODevice::WriteOnly));
        for (int i = 0; i < 16 * 16; ++i) {
            float v = (i < 128) ? 2000.0f : 3000.0f;
            rf.write(reinterpret_cast<const char *>(&v), 4);
        }
        rf.close();

        BatchProcessingPlan bp;
        bp.inputs = {f0, f1};
        bp.raw = {16, 16, RawPixelType::Float32, false, 0};
        bp.directory = d.filePath(QStringLiteral("out_mixed"));
        bp.extension = QStringLiteral("png");
        bp.target = int(RawPixelType::UInt16);
        bp.mapping = Mapping::Batch;
        bp.backend = ProcessingBackend::Cpu;
        BatchControl ctrl;
        const auto rep = BatchProcessingEngine::run(bp, ctrl);
        ASSERT_TRUE(rep.ok()) << rep.error.toStdString();
        EXPECT_EQ(rep.written, 2);
        // Shared range must cover [1000, 3000] across both files (not per-slice [2000, 3000] for f1!)
        LoadedCtImage out1;
        ASSERT_TRUE(loadCtImageFile(rep.folder + QStringLiteral("/01_f32.png"), &out1));
        ASSERT_TRUE(out1.native);
        // Under shared [1000, 3000], value 2000 maps to ~32768 (mid-gray); under per-slice [2000, 3000] it would be 0!
        EXPECT_GT(out1.native->value(0, 0), 25000.0);
    }
}

TEST(CtImageProcessing, UncompressedOutputFastVerifyAndHighMemoryBudget) {
    using namespace ct::io;
    using namespace ct::proc;

    // Helper: parse Compression tag (259) directly from TIFF IFD (supports little-endian classic TIFF)
    auto readTiffCompressionTag = [](const QString &path) -> int {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) return -1;
        const QByteArray b = f.readAll();
        if (b.size() < 8 || b[0] != 'I' || b[1] != 'I') return -1;
        auto u16 = [&](qsizetype off) -> quint16 {
            return static_cast<quint16>(static_cast<uchar>(b[off]) | (static_cast<uchar>(b[off + 1]) << 8));
        };
        auto u32 = [&](qsizetype off) -> quint32 {
            return static_cast<quint32>(static_cast<uchar>(b[off])) |
                   (static_cast<quint32>(static_cast<uchar>(b[off + 1])) << 8) |
                   (static_cast<quint32>(static_cast<uchar>(b[off + 2])) << 16) |
                   (static_cast<quint32>(static_cast<uchar>(b[off + 3])) << 24);
        };
        if (u16(2) != 42) return -1;
        const qsizetype ifd = static_cast<qsizetype>(u32(4));
        if (ifd + 2 > b.size()) return -1;
        const int count = u16(ifd);
        for (int i = 0; i < count; ++i) {
            const qsizetype e = ifd + 2 + i * 12;
            if (e + 12 > b.size()) break;
            if (u16(e) == 259) return u16(e + 8); // TIFFTAG_COMPRESSION
        }
        return 1; // Default per TIFF spec is uncompressed (1)
    };

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    // 1. Uncompressed UInt16 TIFF with spatial metadata round-trip + fast verifyHeader
    {
        constexpr int W = 64, H = 48;
        QByteArray pix(W * H * 2, Qt::Uninitialized);
        for (int i = 0; i < W * H; ++i) {
            const quint16 v = static_cast<quint16>((i * 37) % 4096);
            pix[2 * i] = static_cast<char>(v & 0xFF);
            pix[2 * i + 1] = static_cast<char>((v >> 8) & 0xFF);
        }
        EncodedImage enc;
        enc.geometry.width = W;
        enc.geometry.height = H;
        enc.geometry.type = RawPixelType::UInt16;
        enc.geometry.bits = 12;
        enc.geometry.spacing = {0.25, 0.25, 0.5};
        enc.geometry.origin = {10.5, -20.25, 3.0};
        enc.geometry.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        enc.geometry.positioned = true;
        enc.geometry.slope = 1.5;
        enc.geometry.intercept = -1024.0;
        enc.bytes = pix;
        enc.depth = 1;

        const QString tifPath = dir.filePath(QStringLiteral("uncomp_u16.tif"));
        QString err;
        ASSERT_TRUE(ImageCodecRegistry::write(tifPath, enc, err)) << err.toStdString();
        EXPECT_EQ(readTiffCompressionTag(tifPath), 1); // COMPRESSION_NONE
        EXPECT_GE(QFileInfo(tifPath).size(), pix.size());
        EXPECT_TRUE(ImageCodecRegistry::verifyHeader(tifPath, enc, err)) << err.toStdString();

        // Reload and confirm pixel-exact & spatial metadata round-trip
        LoadedCtImage loaded;
        ASSERT_TRUE(loadCtImageFile(tifPath, &loaded, &err)) << err.toStdString();
        ASSERT_TRUE(loaded.native);
        EXPECT_EQ(loaded.native->width, W);
        EXPECT_EQ(loaded.native->height, H);
        EXPECT_EQ(loaded.native->type, RawPixelType::UInt16);
        EXPECT_EQ(loaded.native->bits, 12);
        EXPECT_DOUBLE_EQ(loaded.native->value(5, 3), static_cast<double>(((3 * W + 5) * 37) % 4096));
        if (ImageCodecRegistry::supports(QStringLiteral("tif"), RawPixelType::Float32)) {
            EXPECT_TRUE(loaded.native->positioned);
            EXPECT_NEAR(loaded.native->origin[0], 10.5, 1e-5);
            EXPECT_NEAR(loaded.native->origin[1], -20.25, 1e-5);
            EXPECT_NEAR(loaded.native->slope, 1.5, 1e-5);
            EXPECT_NEAR(loaded.native->intercept, -1024.0, 1e-5);
        }

        // Truncated file MUST fail verifyHeader
        const QString badPath = dir.filePath(QStringLiteral("trunc.tif"));
        {
            QFile src(tifPath), dst(badPath);
            ASSERT_TRUE(src.open(QIODevice::ReadOnly) && dst.open(QIODevice::WriteOnly));
            dst.write(src.read(128));
        }
        EXPECT_FALSE(ImageCodecRegistry::verifyHeader(badPath, enc, err));
    }

    // 2. Uncompressed MHA & NII volumes (when extended ITK IO is enabled)
    if (ImageCodecRegistry::extensions().contains(QStringLiteral("mha"))) {
        constexpr int W = 16, H = 16, D = 3;
        EncodedImage enc;
        enc.geometry.width = W;
        enc.geometry.height = H;
        enc.geometry.type = RawPixelType::UInt16;
        enc.geometry.bits = 16;
        enc.geometry.spacing = {0.5, 0.5, 1.0};
        enc.geometry.origin = {0, 0, 0};
        enc.geometry.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        enc.geometry.positioned = true;
        enc.depth = D;
        enc.bytes = QByteArray(W * H * D * 2, '\x2a');

        const QString mhaPath = dir.filePath(QStringLiteral("vol_uncomp.mha"));
        QString err;
        ASSERT_TRUE(ImageCodecRegistry::write(mhaPath, enc, err)) << err.toStdString();
        EXPECT_GE(QFileInfo(mhaPath).size(), enc.bytes.size());
        EXPECT_TRUE(ImageCodecRegistry::verifyHeader(mhaPath, enc, err)) << err.toStdString();
        QFile mf(mhaPath);
        ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
        const QByteArray hdr = mf.read(1024);
        EXPECT_FALSE(hdr.contains("CompressedData = True"));

        const QString niiPath = dir.filePath(QStringLiteral("vol_uncomp.nii"));
        ASSERT_TRUE(ImageCodecRegistry::write(niiPath, enc, err)) << err.toStdString();
        EXPECT_GE(QFileInfo(niiPath).size(), enc.bytes.size() + 348);
        EXPECT_TRUE(ImageCodecRegistry::verifyHeader(niiPath, enc, err)) << err.toStdString();
    }

    // 3. BatchProcessingPlan serialization & validation for memoryBudgetPercent (up to 90%) & verifyPixels
    {
        BatchProcessingPlan p;
        p.inputs = {dir.filePath(QStringLiteral("uncomp_u16.tif"))};
        p.directory = dir.filePath(QStringLiteral("out_fast"));
        p.extension = QStringLiteral("tif");
        p.memoryBudgetPercent = 90;
        p.verifyPixels = false;
        p.workers = 8;
        const auto rt = BatchProcessingPlan::fromJson(p.toJson());
        EXPECT_EQ(rt.memoryBudgetPercent, 90);
        EXPECT_FALSE(rt.verifyPixels);

        BatchControl ctrl;
        const auto fastRep = BatchProcessingEngine::run(rt, ctrl);
        ASSERT_TRUE(fastRep.ok()) << fastRep.error.toStdString();
        EXPECT_EQ(fastRep.written, 1);
        EXPECT_EQ(readTiffCompressionTag(fastRep.folder + QStringLiteral("/uncomp_u16.tif")), 1);

        // Strict pixel readback verification mode
        BatchProcessingPlan strictP = rt;
        strictP.directory = dir.filePath(QStringLiteral("out_strict"));
        strictP.verifyPixels = true;
        const auto strictRt = BatchProcessingPlan::fromJson(strictP.toJson());
        EXPECT_TRUE(strictRt.verifyPixels);
        const auto strictRep = BatchProcessingEngine::run(strictRt, ctrl);
        ASSERT_TRUE(strictRep.ok()) << strictRep.error.toStdString();
        EXPECT_EQ(strictRep.written, 1);
        EXPECT_EQ(readTiffCompressionTag(strictRep.folder + QStringLiteral("/uncomp_u16.tif")), 1);

        // Out-of-range memoryBudgetPercent (> 90 or < 10) must be rejected cleanly
        BatchProcessingPlan badP = rt;
        badP.directory = dir.filePath(QStringLiteral("out_bad_mem"));
        badP.memoryBudgetPercent = 95;
        const auto badRep = BatchProcessingEngine::run(badP, ctrl);
        EXPECT_FALSE(badRep.ok());
        EXPECT_FALSE(badRep.error.isEmpty());
    }
}

TEST(CtImageProcessing, HighThroughputPrefetchInMemoryTwoStageAndPartialRoiParity) {
    using namespace ct::io;
    using namespace ct::proc;

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    constexpr int W = 96, H = 80;
    const QRect roi(17, 13, 41, 35);

    // 1. Partial-ROI decode & in-memory prefetched decode parity for RAW Float32, TIFF UInt16, and DICOM UInt16
    {
        // 1a. RAW Float32 (with 64-byte header)
        const QString rawPath = dir.filePath(QStringLiteral("roi_src.raw"));
        QByteArray rawFile(64 + W * H * 4, '\0');
        auto *fPtr = reinterpret_cast<float *>(rawFile.data() + 64);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                fPtr[y * W + x] = float(x * 1.25 - y * 0.75 + 10.0);
        {
            QFile f(rawPath);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            ASSERT_EQ(f.write(rawFile), rawFile.size());
        }
        RawImportOptions rawOpts{W, H, RawPixelType::Float32, false, 64, 0, 0.2};
        BatchDecodeOptions batchOpts;
        batchOpts.buildDisplayImage = false;
        batchOpts.computeStats = false;
        batchOpts.roi = roi;

        LoadedCtImage fromDiskRoi, fromMemRoi, fullRef;
        bool diskApplied = false, memApplied = false;
        QString err;
        ASSERT_TRUE(loadRawBinaryImage(rawPath, rawOpts, &fullRef, &err)) << err.toStdString();
        ASSERT_TRUE(loadRawBinaryForBatch(rawPath, rawOpts, &fromDiskRoi, &err, batchOpts, &diskApplied, nullptr))
            << err.toStdString();
        ASSERT_TRUE(loadRawBinaryForBatch(rawPath, rawOpts, &fromMemRoi, &err, batchOpts, &memApplied, &rawFile))
            << err.toStdString();
        EXPECT_TRUE(diskApplied);
        EXPECT_TRUE(memApplied);
        EXPECT_TRUE(fromDiskRoi.image.isNull()); // Skipped useless display() in batch decode
        EXPECT_TRUE(fromMemRoi.image.isNull());
        ASSERT_TRUE(fromDiskRoi.native && fromMemRoi.native && fullRef.native);
        EXPECT_EQ(fromDiskRoi.native->width, roi.width());
        EXPECT_EQ(fromDiskRoi.native->height, roi.height());
        for (int y = 0; y < roi.height(); ++y) {
            for (int x = 0; x < roi.width(); ++x) {
                const double refV = fullRef.native->value(roi.x() + x, roi.y() + y);
                EXPECT_DOUBLE_EQ(fromDiskRoi.native->value(x, y), refV);
                EXPECT_DOUBLE_EQ(fromMemRoi.native->value(x, y), refV);
            }
        }

        // 1b. Uncompressed TIFF UInt16 with spatial metadata
        QByteArray u16Bytes(W * H * 2, Qt::Uninitialized);
        auto *u16Ptr = reinterpret_cast<quint16 *>(u16Bytes.data());
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                u16Ptr[y * W + x] = static_cast<quint16>((y * 131 + x * 17) & 0xFFFF);
        EncodedImage encTif;
        encTif.geometry.width = W;
        encTif.geometry.height = H;
        encTif.geometry.type = RawPixelType::UInt16;
        encTif.geometry.bits = 16;
        encTif.geometry.spacing = {0.5, 0.25, 1.0};
        encTif.geometry.origin = {10.0, 20.0, 30.0};
        encTif.geometry.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        encTif.geometry.positioned = true;
        encTif.bytes = u16Bytes;
        const QString tifPath = dir.filePath(QStringLiteral("roi_src.tif"));
        ASSERT_TRUE(ImageCodecRegistry::write(tifPath, encTif, err)) << err.toStdString();
        QByteArray tifFileBytes;
        {
            QFile tf(tifPath);
            ASSERT_TRUE(tf.open(QIODevice::ReadOnly));
            tifFileBytes = tf.readAll();
        }
        LoadedCtImage tifDiskRoi, tifMemRoi;
        bool tifDiskApplied = false, tifMemApplied = false;
        ASSERT_TRUE(loadCtImageForBatch(tifPath, &tifDiskRoi, &err, 0, batchOpts, &tifDiskApplied, nullptr))
            << err.toStdString();
        ASSERT_TRUE(loadCtImageForBatch(tifPath, &tifMemRoi, &err, 0, batchOpts, &tifMemApplied, &tifFileBytes))
            << err.toStdString();
        if (ImageCodecRegistry::supports(QStringLiteral("tif"), RawPixelType::Float32)) {
            EXPECT_TRUE(tifDiskApplied);
            EXPECT_TRUE(tifMemApplied);
            EXPECT_EQ(tifDiskRoi.native->width, roi.width());
            EXPECT_EQ(tifMemRoi.native->height, roi.height());
            EXPECT_NEAR(tifMemRoi.native->origin[0], 10.0 + roi.x() * 0.5, 1e-5);
            EXPECT_NEAR(tifMemRoi.native->origin[1], 20.0 + roi.y() * 0.25, 1e-5);
            for (int y = 0; y < roi.height(); ++y) {
                for (int x = 0; x < roi.width(); ++x) {
                    const double expV = double(((roi.y() + y) * 131 + (roi.x() + x) * 17) & 0xFFFF);
                    EXPECT_DOUBLE_EQ(tifDiskRoi.native->value(x, y), expV);
                    EXPECT_DOUBLE_EQ(tifMemRoi.native->value(x, y), expV);
                }
            }
        }

        // 1c. DICOM UInt16 partial-ROI decode (disk & prefetched memory)
        if (ImageCodecRegistry::supports(QStringLiteral("dcm"), RawPixelType::UInt16)) {
            const QString dcmPath = dir.filePath(QStringLiteral("roi_src.dcm"));
            ASSERT_TRUE(ImageCodecRegistry::write(dcmPath, encTif, err)) << err.toStdString();
            QByteArray dcmBytes;
            {
                QFile df(dcmPath);
                ASSERT_TRUE(df.open(QIODevice::ReadOnly));
                dcmBytes = df.readAll();
            }
            LoadedCtImage dcmDiskRoi, dcmMemRoi;
            bool dcmDiskApplied = false, dcmMemApplied = false;
            ASSERT_TRUE(loadCtImageForBatch(dcmPath, &dcmDiskRoi, &err, 0, batchOpts, &dcmDiskApplied, nullptr))
                << err.toStdString();
            ASSERT_TRUE(loadCtImageForBatch(dcmPath, &dcmMemRoi, &err, 0, batchOpts, &dcmMemApplied, &dcmBytes))
                << err.toStdString();
            EXPECT_TRUE(dcmDiskApplied);
            EXPECT_TRUE(dcmMemApplied);
            EXPECT_EQ(dcmDiskRoi.native->width, roi.width());
            EXPECT_EQ(dcmMemRoi.native->height, roi.height());
            EXPECT_NEAR(dcmMemRoi.native->origin[0], 10.0 + roi.x() * 0.5, 1e-4);
            EXPECT_NEAR(dcmMemRoi.native->origin[1], 20.0 + roi.y() * 0.25, 1e-4);
            EXPECT_DOUBLE_EQ(dcmDiskRoi.native->value(7, 5), double(((roi.y() + 5) * 131 + (roi.x() + 7) * 17) & 0xFFFF));
            EXPECT_DOUBLE_EQ(dcmMemRoi.native->value(7, 5), double(((roi.y() + 5) * 131 + (roi.x() + 7) * 17) & 0xFFFF));
        }
    }

    // 2. Zero-copy direct native convert + ROI crop for Int16 (with negatives) & homogeneous RAW UInt16->UInt16
    {
        QStringList rawInputs;
        for (int idx = 0; idx < 3; ++idx) {
            const QString p = dir.filePath(QStringLiteral("homog_%1.raw").arg(idx));
            QByteArray buf(W * H * 2, Qt::Uninitialized);
            auto *dst = reinterpret_cast<quint16 *>(buf.data());
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x)
                    dst[y * W + x] = static_cast<quint16>(1000 + idx * 500 + y * 5 + x);
            QFile f(p);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            ASSERT_EQ(f.write(buf), buf.size());
            rawInputs << p;
        }
        BatchProcessingPlan plan;
        plan.inputs = rawInputs;
        plan.forceRawInput = true;
        plan.raw = {W, H, RawPixelType::UInt16, false, 0};
        plan.directory = dir.filePath(QStringLiteral("out_homog_roi"));
        plan.extension = QStringLiteral("tif");
        plan.target = int(RawPixelType::UInt16); // Explicit same target on homogeneous RAW must stay single-stage!
        plan.mapping = Mapping::Batch;
        plan.roi = roi;
        plan.backend = ProcessingBackend::Cpu;
        BatchControl ctrl;
        const auto rep = BatchProcessingEngine::run(plan, ctrl);
        ASSERT_TRUE(rep.ok()) << rep.error.toStdString();
        EXPECT_EQ(rep.written, 3);
        EXPECT_EQ(rep.entries.first().toObject()[QStringLiteral("backend")].toString(),
                  QStringLiteral("CPU (zero-copy)"));
        LoadedCtImage out0;
        ASSERT_TRUE(loadCtImageFile(rep.folder + QStringLiteral("/homog_0.tif"), &out0));
        ASSERT_TRUE(out0.native);
        EXPECT_EQ(out0.native->width, roi.width());
        EXPECT_EQ(out0.native->height, roi.height());
        EXPECT_DOUBLE_EQ(out0.native->value(3, 4), double(1000 + (roi.y() + 4) * 5 + (roi.x() + 3)));
    }

    // 3. Two-stage full in-memory residence (Float32 -> UInt16 shared batch range) CPU vs CUDA exact parity
    {
        QStringList f32Inputs;
        for (int idx = 0; idx < 4; ++idx) {
            const QString p = dir.filePath(QStringLiteral("f32_%1.raw").arg(idx));
            QByteArray buf(W * H * 4, Qt::Uninitialized);
            auto *dst = reinterpret_cast<float *>(buf.data());
            for (int i = 0; i < W * H; ++i)
                dst[i] = float(idx * 25.0 + (i % 100) * 0.5);
            QFile f(p);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            ASSERT_EQ(f.write(buf), buf.size());
            f32Inputs << p;
        }
        BatchProcessingPlan basePlan;
        basePlan.inputs = f32Inputs;
        basePlan.forceRawInput = true;
        basePlan.raw = {W, H, RawPixelType::Float32, false, 0};
        basePlan.extension = QStringLiteral("tif");
        basePlan.target = int(RawPixelType::UInt16);
        basePlan.mapping = Mapping::Batch;
        basePlan.roi = roi;
        basePlan.memoryBudgetPercent = 90;
        basePlan.workers = 4;

        BatchProcessingPlan cpuPlan = basePlan;
        cpuPlan.directory = dir.filePath(QStringLiteral("out_mem2s_cpu"));
        cpuPlan.backend = ProcessingBackend::Cpu;
        BatchControl ctrl;
        const auto cpuRep = BatchProcessingEngine::run(cpuPlan, ctrl);
        ASSERT_TRUE(cpuRep.ok()) << cpuRep.error.toStdString();
        EXPECT_EQ(cpuRep.written, 4);
        // No .cache-* directory should exist under in-memory residence
        EXPECT_TRUE(QDir(cpuRep.folder).entryList({QStringLiteral(".cache-*")}, QDir::Dirs | QDir::Hidden).isEmpty());

        if (BatchProcessingEngine::queryCudaDevice().available) {
            BatchProcessingPlan gpuPlan = basePlan;
            gpuPlan.directory = dir.filePath(QStringLiteral("out_mem2s_gpu"));
            gpuPlan.backend = ProcessingBackend::PreferCuda;
            const auto gpuRep = BatchProcessingEngine::run(gpuPlan, ctrl);
            ASSERT_TRUE(gpuRep.ok()) << gpuRep.error.toStdString();
            EXPECT_EQ(gpuRep.written, 4);
            EXPECT_TRUE(gpuRep.entries.first().toObject()[QStringLiteral("backend")].toString().startsWith(QStringLiteral("CUDA")));
            for (int idx = 0; idx < 4; ++idx) {
                LoadedCtImage cImg, gImg;
                ASSERT_TRUE(loadCtImageFile(cpuRep.folder + QStringLiteral("/f32_%1.tif").arg(idx), &cImg));
                ASSERT_TRUE(loadCtImageFile(gpuRep.folder + QStringLiteral("/f32_%1.tif").arg(idx), &gImg));
                ASSERT_TRUE(cImg.native && gImg.native);
                EXPECT_EQ(cImg.native->width, gImg.native->width);
                EXPECT_EQ(cImg.native->height, gImg.native->height);
                EXPECT_EQ(cImg.native->counts, gImg.native->counts);
            }
        }
    }
}

#ifdef _WIN32
#include <qt_windows.h>
#endif

TEST(CtImageProcessing, CrossCodePageUnicodePathsAndLiveRgbPreviewResize) {
    using namespace ct::io;
    using namespace ct::proc;

    // 1. Cross-codepage Unicode directory (Chinese + Japanese + Korean + Greek + Cyrillic)
    QTemporaryDir root;
    ASSERT_TRUE(root.isValid());
#ifdef _WIN32
    EXPECT_EQ(GetACP(), static_cast<UINT>(CP_UTF8));
#endif
    const QString uniSub = QString::fromUtf8("测试_日本語_한국어_Ελληνικά_Кириллица");
    const QString uniDir = root.filePath(uniSub);
    ASSERT_TRUE(QDir().mkpath(uniDir));

    constexpr int W = 32, H = 24;
    QByteArray pix(W * H * 2, Qt::Uninitialized);
    auto *p16 = reinterpret_cast<quint16 *>(pix.data());
    for (int i = 0; i < W * H; ++i)
        p16[i] = static_cast<quint16>(1000 + i * 31);

    EncodedImage enc;
    enc.geometry.width = W;
    enc.geometry.height = H;
    enc.geometry.type = RawPixelType::UInt16;
    enc.geometry.bits = 16;
    enc.geometry.spacing = {0.5, 0.5, 1.0};
    enc.geometry.origin = {1.0, 2.0, 3.0};
    enc.geometry.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    enc.geometry.positioned = true;
    enc.bytes = pix;
    enc.depth = 1;

    QString err;
    const QString tifPath = QDir(uniDir).filePath(QString::fromUtf8("切片_画像.tif"));
    ASSERT_TRUE(ImageCodecRegistry::write(tifPath, enc, err)) << err.toStdString();
    ASSERT_TRUE(ImageCodecRegistry::verifyHeader(tifPath, enc, err)) << err.toStdString();
    {
        LoadedCtImage loaded;
        ASSERT_TRUE(loadCtImageFile(tifPath, &loaded, &err)) << err.toStdString();
        ASSERT_TRUE(loaded.native);
        EXPECT_DOUBLE_EQ(loaded.native->value(5, 3), double(1000 + (3 * W + 5) * 31));
    }

    if (ImageCodecRegistry::supports(QStringLiteral("dcm"), RawPixelType::UInt16)) {
        const QString dcmPath = QDir(uniDir).filePath(QString::fromUtf8("断层_데이터_Δ.dcm"));
        ASSERT_TRUE(ImageCodecRegistry::write(dcmPath, enc, err)) << err.toStdString();
        ASSERT_TRUE(ImageCodecRegistry::verifyHeader(dcmPath, enc, err)) << err.toStdString();
        LoadedCtImage loaded;
        ASSERT_TRUE(loadCtImageFile(dcmPath, &loaded, &err)) << err.toStdString();
        ASSERT_TRUE(loaded.native);
        EXPECT_DOUBLE_EQ(loaded.native->value(5, 3), double(1000 + (3 * W + 5) * 31));
    }

    if (ImageCodecRegistry::extensions().contains(QStringLiteral("mha"))) {
        const QString mhaPath = QDir(uniDir).filePath(QString::fromUtf8("体数据_ボリューム_Ω.mha"));
        ASSERT_TRUE(ImageCodecRegistry::write(mhaPath, enc, err)) << err.toStdString();
        ASSERT_TRUE(ImageCodecRegistry::verifyHeader(mhaPath, enc, err)) << err.toStdString();
        LoadedCtImage loaded;
        ASSERT_TRUE(loadCtImageFile(mhaPath, &loaded, &err)) << err.toStdString();
        ASSERT_TRUE(loaded.native);
        EXPECT_DOUBLE_EQ(loaded.native->value(5, 3), double(1000 + (3 * W + 5) * 31));

        const QString niiPath = QDir(uniDir).filePath(QString::fromUtf8("体数据_데이터_Φ.nii"));
        ASSERT_TRUE(ImageCodecRegistry::write(niiPath, enc, err)) << err.toStdString();
        ASSERT_TRUE(ImageCodecRegistry::verifyHeader(niiPath, enc, err)) << err.toStdString();
        LoadedCtImage loadedNii;
        ASSERT_TRUE(loadCtImageFile(niiPath, &loadedNii, &err)) << err.toStdString();
        ASSERT_TRUE(loadedNii.native);
        EXPECT_DOUBLE_EQ(loadedNii.native->value(5, 3), double(1000 + (3 * W + 5) * 31));
    }

    // 2. BatchStudio ScaledRgbPreviewWidget live resize repaints smoothly at enlarged dimensions
    {
        QWidget owner;
        BatchProcessingPlan plan;
        plan.inputs = {tifPath};
        plan.recipe.steps.push_back(
            {QStringLiteral("display.map"), QStringLiteral("Display Map"),
             FilterParameterMap{{QStringLiteral("pseudocolor"), QStringLiteral("hot")},
                                {QStringLiteral("autoRange"), true}},
             true});
        ct::showBatchStudioWithPlan(&owner, 2, plan);
        auto *studio = owner.findChild<QDialog *>(QStringLiteral("BatchStudio"));
        ASSERT_NE(studio, nullptr);
        studio->resize(920, 620);
        studio->show();
        auto *rgbWidget = studio->findChild<QWidget *>(QStringLiteral("BatchRgbPreviewWidget"));
        ASSERT_NE(rgbWidget, nullptr);

        // Switch preview combo to "Result" (index 1)
        for (auto *cb : studio->findChildren<QComboBox *>()) {
            if (cb->count() == 3 &&
                (cb->itemText(0).contains(QStringLiteral("Original")) ||
                 cb->itemText(0).contains(QStringLiteral("原图")))) {
                cb->setCurrentIndex(1);
                break;
            }
        }
        QElapsedTimer waitTimer;
        waitTimer.start();
        while (waitTimer.elapsed() < 2000 && !rgbWidget->isVisible()) {
            QApplication::processEvents();
            QThread::msleep(10);
        }
        ASSERT_TRUE(rgbWidget->isVisible());
        const QSize smallSize = rgbWidget->size();
        const QImage smallGrab = rgbWidget->grab().toImage();
        ASSERT_FALSE(smallGrab.isNull());

        // Drag/enlarge BatchStudio window -> ScaledRgbPreviewWidget must repaint live at larger size
        studio->resize(1380, 880);
        QApplication::processEvents();
        QThread::msleep(20);
        QApplication::processEvents();
        const QSize largeSize = rgbWidget->size();
        EXPECT_GT(largeSize.width(), smallSize.width());
        EXPECT_GT(largeSize.height(), smallSize.height());
        const QImage largeGrab = rgbWidget->grab().toImage();
        ASSERT_FALSE(largeGrab.isNull());
        EXPECT_GT(largeGrab.width(), smallGrab.width());

        // Verify hot-pseudocolor RGB pixels actually painted (non-grayscale colored pixels exist in center)
        bool hasColoredPixel = false;
        const int cy = largeGrab.height() / 2;
        for (int x = largeGrab.width() / 4; x < (largeGrab.width() * 3) / 4; ++x) {
            const QRgb c = largeGrab.pixel(x, cy);
            if (qRed(c) != qGreen(c) || qGreen(c) != qBlue(c)) {
                hasColoredPixel = true;
                break;
            }
        }
        EXPECT_TRUE(hasColoredPixel);
        studio->hide();
    }
}
