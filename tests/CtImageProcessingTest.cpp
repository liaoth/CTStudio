#include "CtModules.h"
#include "ImageCanvas.h"
#include "ImageToolDialogs.h"
#include "ImageWindow.h"
#include "Logging.h"
#include "processing/CvQtBridge.h"
#include "processing/ImageFilterFramework.h"
#include "processing/MetrologyFramework.h"

#include <workbench/CommandRegistry.h>
#include <workbench/WorkbenchShell.h>

#include <QApplication>
#include <QDir>
#include <QDoubleSpinBox>
#include <QImage>
#include <QSpinBox>
#include <QStandardPaths>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <memory>
#include <random>
#include <vector>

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

    // Verify 2 dedicated top-level Ribbon pages exist and NO left dock panel was added
    const QStringList pages = shell.pageTitles();
    EXPECT_TRUE(pages.contains(QStringLiteral("图像处理")));
    EXPECT_TRUE(pages.contains(QStringLiteral("测量工具")));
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

} // namespace

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    const QString logDir = QDir::tempPath() +
        QStringLiteral("/ctstudio-imgproc-tests/%1/logs")
            .arg(QCoreApplication::applicationPid());
    QDir().mkpath(logDir);
    ct::logging::initialize(std::filesystem::path(logDir.toStdWString()),
                            "ctstudio-imgproc-test", false);
    ::testing::InitGoogleTest(&argc, argv);
    const int result = RUN_ALL_TESTS();
    ct::logging::shutdown();
    return result;
}
