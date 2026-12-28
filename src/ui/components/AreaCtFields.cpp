#include "AreaCtFields.h"
#include "ImageCanvas.h"
#include "i18n/TranslatorLoader.h"
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>
#include <workbench/SettingsStore.h>

namespace ct {
using Pattern = acq::CtScanPattern;
namespace {
workbench::SettingsStore &roiHistory() {
    static workbench::SettingsStore store({QStringLiteral("ctstudio"), QStringLiteral("CTStudioPreferences"),
        QStringLiteral("CTStudio"), QStringLiteral("1.0"), QStringLiteral("image")});
    return store;
}
QString roiKey(const acq::PreviewImagePacket &frame, int mode) {
    const auto &m = frame.imageMap;
    QString key = QStringLiteral("v1");
    for (int v : {int(frame.pair), mode, frame.width, frame.height, m.rawW, m.rawH,
                  m.turns, int(m.flipX), int(m.flipY), m.x, m.y, m.w, m.h})
        key += QLatin1Char('_') + QString::number(v);
    return key;
}
} // namespace
AreaCtFields::AreaCtFields(QWidget *parent) : QWidget(parent) {
    auto *form = new QFormLayout(this);
    form->setContentsMargins(0,0,0,0);
    form->setHorizontalSpacing(8);
    form->setVerticalSpacing(4);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    trajectory_ = new QComboBox(this);
    trajectory_->setObjectName(QStringLiteral("StepTrajectory"));
    trajectory_->addItem(i18n::tr("Circular"), int(Pattern::StandardCircular));
    trajectory_->addItem(i18n::tr("TX offset"), int(Pattern::TxOffset));
    trajectory_->addItem(i18n::tr("Helical"), int(Pattern::Helical));
    form->addRow(i18n::tr("Trajectory"), trajectory_);
    auto field = [this, form](const QString &title, const QString &unit, double min, double value) {
        auto *box = new QDoubleSpinBox(this);
        box->setDecimals(3);
        box->setRange(min, 1000);
        box->setValue(value);
        box->setSuffix(unit);
        form->addRow(title, box);
        connect(box, &QDoubleSpinBox::valueChanged, this, [this] { if (changed) changed(); });
        return box;
    };
    offset_ = field(i18n::tr("TX offset"), QStringLiteral(" mm"), -1000, 0);
    offset_->setObjectName("AreaTxOffset");
    offset_->setToolTip(i18n::tr("Position TX manually at -201.53 mm plus the signed offset."));
    pitch_ = field(i18n::tr("Lift per turn"), QStringLiteral(" mm"), -1000, 0);
    pitch_->setObjectName("AreaPitch");
    speed_ = field(i18n::tr("Lift speed"), QStringLiteral(" mm/s"), 0.01, 0.5);
    review_ = new QPushButton(this);
    review_->setObjectName(QStringLiteral("ReviewProjectionRoi"));
    review_->setAutoDefault(false);
    updateReviewText();
    form->addRow(review_);
    connect(review_, &QPushButton::clicked, this, &AreaCtFields::review);
    const auto update = [this, form] {
        const auto p = Pattern(trajectory_->currentData().toInt());
        form->setRowVisible(offset_, p == Pattern::TxOffset);
        form->setRowVisible(pitch_, p == Pattern::Helical);
        form->setRowVisible(speed_, p == Pattern::Helical);
        if (changed) changed();
    };
    connect(trajectory_, &QComboBox::currentIndexChanged, this, update);
    update();
}

void AreaCtFields::apply(acq::ScanRecipe &r) const {
    r.scanPattern = Pattern(trajectory_->currentData().toInt());
    if (r.scanPattern == Pattern::TxOffset) r.trajectory.txOffsetMm = offset_->value();
    if (r.scanPattern == Pattern::Helical) {
        r.trajectory.pitchMm = pitch_->value();
        r.trajectory.liftSpeedMmPerSec = speed_->value();
    }
    if (reviewed_ && r.pair == frame_.pair && r.detectorModeId == mode_) r.areaRoi = roi_;
}

void AreaCtFields::remember(const acq::PreviewImagePacket &p, const acq::DetectorSnapshot &d) {
    if (!p.valid || !p.pixels || p.width <= 0 || p.height <= 0 ||
        p.pixels->size() != size_t(p.width)*p.height) return;
    const bool same = frame_.pair == p.pair && mode_ == d.selectedModeId &&
        frame_.width == p.width && frame_.height == p.height && frame_.imageMap == p.imageMap;
    if (!same) {
        const auto rect = roiHistory().value(QStringLiteral("projectionRoi"),roiKey(p,d.selectedModeId)).toRect();
        roi_ = {true,rect.x(),rect.y(),rect.width(),rect.height()};
        if (!roi_.fitsIn(p.width,p.height)) roi_ = {};
    }
    if (!same || revision_ != d.contextRevision || p.runId != frame_.runId) reviewed_ = false;
    frame_ = p;
    frame_.previewSource.reset();
    mode_ = d.selectedModeId;
    revision_ = d.contextRevision;
    updateReviewText();
}

void AreaCtFields::updateReviewText() {
    review_->setText(reviewed_ ? i18n::tr("Review ROI · %1 × %2").arg(roi_.width).arg(roi_.height)
                               : i18n::tr("Review projection ROI…"));
}

void AreaCtFields::review() {
    const auto p = frame_;
    const auto revision = revision_;
    const auto mode = mode_;
    if (!p.pixels) {
        QMessageBox::information(this, review_->text(), i18n::tr("Acquire a panel preview before reviewing the ROI."));
        return;
    }
    QDialog dialog(this);
    dialog.setWindowTitle(i18n::tr("Projection ROI"));
    dialog.resize(820,650);
    auto *layout = new QVBoxLayout(&dialog);
    auto *hint = new QLabel(i18n::tr("Drag a rectangle around the workpiece. Only the last rectangle will be saved."), &dialog);
    hint->setWordWrap(true);
    layout->addWidget(hint);
    auto *canvas = new ImageCanvas(&dialog);
    layout->addWidget(canvas,1);
    canvas->setImage(QImage(reinterpret_cast<const uchar *>(p.pixels->data()), p.width, p.height,
                            qsizetype(p.width)*2, QImage::Format_Grayscale16).copy());
    canvas->setToolMode(ImageCanvas::ToolMode::Rectangle);
    if (roi_.fitsIn(p.width,p.height)) {
        proc::MeasurementItem item;
        item.id = canvas->document()->allocateMeasurementId();
        item.kind = proc::MeasurementKind::Rectangle;
        item.label = QStringLiteral("ROI");
        item.points = {QPointF(roi_.x,roi_.y), QPointF(roi_.x+roi_.width,roi_.y+roi_.height)};
        canvas->document()->addMeasurementDirect(item);
        canvas->invalidateOverlay();
    }
    QTimer::singleShot(0,canvas,[canvas] { canvas->fitToWindow(); });
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    auto *accept = buttons->button(QDialogButtonBox::Ok);
    accept->setText(i18n::tr("Use this ROI"));
    buttons->button(QDialogButtonBox::Cancel)->setText(i18n::tr("Cancel"));
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        const auto &items = canvas->measurements();
        if (items.empty() || items.back().kind != proc::MeasurementKind::Rectangle ||
            items.back().points.size() < 2) {
            hint->setText(i18n::tr("Draw a rectangle before confirming the ROI."));
            return;
        }
        const auto &pts = items.back().points;
        const auto rect = QRectF(pts.front(),pts.back()).normalized().toAlignedRect()
                              .intersected(QRect(0,0,p.width,p.height));
        if (rect.isEmpty()) return;
        if (revision != revision_ || mode != mode_ || p.runId != frame_.runId || p.imageMap != frame_.imageMap || p.pair != frame_.pair ||
            p.width != frame_.width || p.height != frame_.height) {
            dialog.reject();
            return;
        }
        roi_ = {true,rect.x(),rect.y(),rect.width(),rect.height()};
        roiHistory().setValue(QStringLiteral("projectionRoi"),roiKey(p,mode),rect);
        reviewed_ = true;
        dialog.accept();
    });
    if (dialog.exec() == QDialog::Accepted) {
        updateReviewText();
        if (changed) changed();
    }
}

bool AreaCtFields::confirm(const acq::ScanRecipe &r, const acq::IDetector &detector) {
    const auto d = detector.snapshot();
    const auto title = i18n::tr("Projection ROI");
    if (!reviewed_ || !r.areaRoi.isValid() || r.areaRoi != roi_ || frame_.pair != r.pair ||
        mode_ != d.selectedModeId || mode_ != r.detectorModeId || revision_ != d.contextRevision) {
        QMessageBox::warning(this,title,i18n::tr("Acquire a panel preview and review the ROI for this detector mode."));
        return false;
    }
    const auto confirmed = QMessageBox::question(this,title,
        i18n::tr("Confirm the workpiece is inside the ROI at every angle. Save only (%1, %2), %3 × %4 px?")
            .arg(roi_.x).arg(roi_.y).arg(roi_.width).arg(roi_.height),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
    if (!confirmed) return false;
    const auto after = detector.snapshot();
    if (!reviewed_ || after.selectedModeId != mode_ || after.contextRevision != revision_ ||
        after.contextRevision != d.contextRevision || r.areaRoi != roi_) {
        QMessageBox::warning(this,title,i18n::tr("Acquire a panel preview and review the ROI for this detector mode."));
        return false;
    }
    return true;
}
} // namespace ct
