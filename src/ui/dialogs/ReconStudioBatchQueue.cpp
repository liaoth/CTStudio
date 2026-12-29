#include "ui/dialogs/HelicalReconStudioInternal.h"

#include "i18n/TranslatorLoader.h"
#include "io/CtImageCodec.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconRouter.h"
#include "processing/recon/ReconSessionExportBridge.h"
#include "ui/components/ImageCanvas.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QMetaObject>
#include <QPointer>
#include <QSignalBlocker>
#include <QThreadPool>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

namespace ct::detail {
namespace {

QString localizedQueueState(recon::BatchQueueItemState st) {
    switch (st) {
        case recon::BatchQueueItemState::Pending: return ct::i18n::tr("Pending");
        case recon::BatchQueueItemState::Scanning: return ct::i18n::tr("Scanning...");
        case recon::BatchQueueItemState::CalibratingCor: return ct::i18n::tr("Auto COR...");
        case recon::BatchQueueItemState::Reconstructing: return ct::i18n::tr("Reconstructing...");
        case recon::BatchQueueItemState::Completed: return ct::i18n::tr("Completed");
        case recon::BatchQueueItemState::Skipped: return ct::i18n::tr("Skipped");
        case recon::BatchQueueItemState::Failed: return ct::i18n::tr("Failed");
        case recon::BatchQueueItemState::Canceled: return ct::i18n::tr("Canceled");
    }
    return ct::i18n::tr("Pending");
}

QString localizedModalityShort(recon::ReconModality m) {
    switch (m) {
        case recon::ReconModality::Helical: return ct::i18n::tr("Helical");
        case recon::ReconModality::ConeBeam: return ct::i18n::tr("CBCT");
        case recon::ReconModality::FanBeam: return ct::i18n::tr("Fan-Beam");
        case recon::ReconModality::Laminography: return ct::i18n::tr("CL");
    }
    return QStringLiteral("—");
}

} // namespace

void HelicalReconStudioDialog::buildBatchQueueTab() {
    auto *page = new QWidget(viewTabs_);
    page->setObjectName(QStringLiteral("ReconBatchQueuePage"));
    auto *col = new QVBoxLayout(page);
    col->setContentsMargins(6, 6, 6, 6);
    col->setSpacing(6);

    // Row 1: Queue input management toolbar
    auto *topBar = new QHBoxLayout;
    topBar->setSpacing(6);

    batchAddDirBtn_ = new QPushButton(ct::i18n::tr("Add Scan Folder"), page);
    batchAddDirBtn_->setObjectName(QStringLiteral("BatchQueueAddDirBtn"));
    batchAddDirBtn_->setAutoDefault(false);
    IconManager::instance().bind(batchAddDirBtn_, QStringLiteral("folder_open"), 16);

    batchScanParentBtn_ = new QPushButton(ct::i18n::tr("Scan Parent Dir"), page);
    batchScanParentBtn_->setObjectName(QStringLiteral("BatchQueueScanParentBtn"));
    batchScanParentBtn_->setAutoDefault(false);
    IconManager::instance().bind(batchScanParentBtn_, QStringLiteral("search"), 16);

    batchMoveUpBtn_ = new QPushButton(ct::i18n::tr("Up"), page);
    batchMoveUpBtn_->setAutoDefault(false);
    batchMoveDownBtn_ = new QPushButton(ct::i18n::tr("Down"), page);
    batchMoveDownBtn_->setAutoDefault(false);

    batchRemoveBtn_ = new QPushButton(ct::i18n::tr("Remove"), page);
    batchRemoveBtn_->setAutoDefault(false);
    IconManager::instance().bind(batchRemoveBtn_, QStringLiteral("dismiss"), 16);

    batchClearBtn_ = new QPushButton(ct::i18n::tr("Clear"), page);
    batchClearBtn_->setAutoDefault(false);

    topBar->addWidget(batchAddDirBtn_);
    topBar->addWidget(batchScanParentBtn_);
    topBar->addWidget(batchMoveUpBtn_);
    topBar->addWidget(batchMoveDownBtn_);
    topBar->addWidget(batchRemoveBtn_);
    topBar->addWidget(batchClearBtn_);
    topBar->addStretch(1);
    col->addLayout(topBar);

    // Row 2: Output organization & auto-COR policy bar
    auto *cfgBar = new QHBoxLayout;
    cfgBar->setSpacing(8);

    auto *outModeLbl = new QLabel(ct::i18n::tr("Output Mode"), page);
    outModeLbl->setObjectName(QStringLiteral("PanelField"));
    batchOutputModeCombo_ = new QComboBox(page);
    batchOutputModeCombo_->setObjectName(QStringLiteral("BatchQueueOutputModeCombo"));
    batchOutputModeCombo_->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    batchOutputModeCombo_->addItem(ct::i18n::tr("Unified Output Root"),
                                   static_cast<int>(recon::BatchQueueOutputMode::UnifiedRoot));
    batchOutputModeCombo_->addItem(ct::i18n::tr("Sibling Folder (_recon)"),
                                   static_cast<int>(recon::BatchQueueOutputMode::SiblingDirectory));

    batchOutputRootEdit_ = new QLineEdit(page);
    batchOutputRootEdit_->setObjectName(QStringLiteral("BatchQueueOutputRootEdit"));
    batchOutputRootEdit_->setPlaceholderText(ct::i18n::tr("Select unified output root directory..."));
    batchOutputRootBrowseBtn_ = new QPushButton(ct::i18n::tr("Browse"), page);
    batchOutputRootBrowseBtn_->setAutoDefault(false);
    IconManager::instance().bind(batchOutputRootBrowseBtn_, QStringLiteral("folder_open"), 16);

    auto *zExpLbl = new QLabel(ct::i18n::tr("Auto Z Expand"), page);
    zExpLbl->setObjectName(QStringLiteral("PanelField"));
    batchExpandZSpin_ = new QDoubleSpinBox(page);
    batchExpandZSpin_->setObjectName(QStringLiteral("BatchQueueExpandZSpin"));
    batchExpandZSpin_->setRange(0.0, 30.0);
    batchExpandZSpin_->setDecimals(0);
    batchExpandZSpin_->setSingleStep(2.0);
    batchExpandZSpin_->setValue(10.0);
    batchExpandZSpin_->setSuffix(QStringLiteral(" %"));
    batchExpandZSpin_->setToolTip(
        ct::i18n::tr("Z-axis silhouette margin (+10% default, with extra bottom cushion to include the part-platform interface)."));

    cfgBar->addWidget(outModeLbl);
    cfgBar->addWidget(batchOutputModeCombo_);
    cfgBar->addWidget(batchOutputRootEdit_, 1);
    cfgBar->addWidget(batchOutputRootBrowseBtn_);
    cfgBar->addWidget(zExpLbl);
    cfgBar->addWidget(batchExpandZSpin_);
    col->addLayout(cfgBar);

    auto *policyRow = new QHBoxLayout;
    policyRow->setSpacing(10);
    batchFallbackCorCheck_ = new QCheckBox(ct::i18n::tr("Fallback to Header COR on Calibration Failure"), page);
    batchFallbackCorCheck_->setObjectName(QStringLiteral("BatchQueueFallbackCorCheck"));
    batchFallbackCorCheck_->setChecked(false);
    auto *policyHint = new QLabel(
        ct::i18n::tr("Double-click a scan to edit params/COR/ROI in Studio; uncheck Auto COR or Auto ROI to lock manual values."),
        page);
    policyHint->setObjectName(QStringLiteral("PanelNote"));
    policyHint->setWordWrap(true);
    policyRow->addWidget(batchFallbackCorCheck_);
    policyRow->addWidget(policyHint, 1);
    col->addLayout(policyRow);

    // Queue table (per-item enable, params mode, Auto COR, Auto ROI, frames, COR, status, details)
    batchQueueTable_ = ui::createStandardTable(
        {ct::i18n::tr("Scan"),
         ct::i18n::tr("Modality"),
         ct::i18n::tr("Params"),
         ct::i18n::tr("Auto COR"),
         ct::i18n::tr("Auto ROI"),
         ct::i18n::tr("Frames"),
         ct::i18n::tr("COR"),
         ct::i18n::tr("Status"),
         ct::i18n::tr("Details")},
        page);
    batchQueueTable_->setObjectName(QStringLiteral("BatchReconQueueTable"));
    batchQueueTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    batchQueueTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    batchQueueTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Interactive);
    for (int c = 1; c <= 7; ++c) {
        batchQueueTable_->horizontalHeader()->setSectionResizeMode(c, QHeaderView::ResizeToContents);
    }
    batchQueueTable_->horizontalHeader()->setSectionResizeMode(8, QHeaderView::Stretch);
    batchQueueTable_->setColumnWidth(0, 165);
    col->addWidget(batchQueueTable_, 1);

    // Row 3: Per-item Studio editing & template sync bar
    auto *editBar = new QHBoxLayout;
    editBar->setSpacing(6);

    batchLoadSelectedBtn_ = new QPushButton(ct::i18n::tr("Load to Edit"), page);
    batchLoadSelectedBtn_->setObjectName(QStringLiteral("BatchQueueLoadEditBtn"));
    batchLoadSelectedBtn_->setAutoDefault(false);
    IconManager::instance().bind(batchLoadSelectedBtn_, QStringLiteral("open"), 16);

    batchSaveEditingBtn_ = new QPushButton(ct::i18n::tr("Save Config to Row"), page);
    batchSaveEditingBtn_->setObjectName(QStringLiteral("BatchQueueSaveConfigBtn"));
    batchSaveEditingBtn_->setAutoDefault(false);
    IconManager::instance().bind(batchSaveEditingBtn_, QStringLiteral("save"), 16);

    batchApplyParamsAllBtn_ = new QPushButton(ct::i18n::tr("Apply Params to All"), page);
    batchApplyParamsAllBtn_->setObjectName(QStringLiteral("BatchQueueApplyAllBtn"));
    batchApplyParamsAllBtn_->setAutoDefault(false);
    batchApplyParamsAllBtn_->setToolTip(
        ct::i18n::tr("Apply current Studio geometry and RAW format settings to all queued scans without overriding per-row Auto COR/ROI."));

    batchOpenOutBtn_ = new QPushButton(ct::i18n::tr("Open Output Folder"), page);
    batchOpenOutBtn_->setAutoDefault(false);
    IconManager::instance().bind(batchOpenOutBtn_, QStringLiteral("folder_open"), 16);

    batchEditingLabel_ = new QLabel(QString(), page);
    batchEditingLabel_->setObjectName(QStringLiteral("PanelNote"));
    batchEditingLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);

    editBar->addWidget(batchLoadSelectedBtn_);
    editBar->addWidget(batchSaveEditingBtn_);
    editBar->addWidget(batchApplyParamsAllBtn_);
    editBar->addWidget(batchOpenOutBtn_);
    editBar->addWidget(batchEditingLabel_, 1);
    col->addLayout(editBar);

    // Row 4: Execution bar
    auto *runBar = new QHBoxLayout;
    runBar->setSpacing(6);

    batchStartBtn_ = new QPushButton(ct::i18n::tr("Start Batch Queue"), page);
    batchStartBtn_->setObjectName(QStringLiteral("BatchQueueStartBtn"));
    batchStartBtn_->setProperty("primary", true);
    batchStartBtn_->setAutoDefault(false);
    IconManager::instance().bind(batchStartBtn_, QStringLiteral("play"), 16);

    batchRetryFailedBtn_ = new QPushButton(ct::i18n::tr("Retry Failed"), page);
    batchRetryFailedBtn_->setObjectName(QStringLiteral("BatchQueueRetryBtn"));
    batchRetryFailedBtn_->setAutoDefault(false);
    IconManager::instance().bind(batchRetryFailedBtn_, QStringLiteral("arrow_sync"), 16);

    batchSummaryLabel_ = new QLabel(ct::i18n::tr("0 scans queued"), page);
    batchSummaryLabel_->setObjectName(QStringLiteral("PanelNote"));
    batchSummaryLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);

    runBar->addWidget(batchStartBtn_);
    runBar->addWidget(batchRetryFailedBtn_);
    runBar->addWidget(batchSummaryLabel_, 1);
    col->addLayout(runBar);

    viewTabs_->addTab(page, ct::i18n::tr("Batch Queue"));

    connect(batchAddDirBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBatchAddScanDir);
    connect(batchScanParentBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBatchScanParentDir);
    connect(batchMoveUpBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBatchMoveUp);
    connect(batchMoveDownBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBatchMoveDown);
    connect(batchRemoveBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBatchRemoveSelected);
    connect(batchClearBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBatchClearAll);
    connect(batchOutputRootBrowseBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBatchBrowseOutputRoot);
    connect(batchOutputModeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &HelicalReconStudioDialog::updateBatchQueueControls);
    connect(batchStartBtn_, &QPushButton::clicked, this, [this]() { startBatchQueueExecution(/*retryFailedOnly=*/false); });
    connect(batchRetryFailedBtn_, &QPushButton::clicked, this, [this]() { startBatchQueueExecution(/*retryFailedOnly=*/true); });
    connect(batchOpenOutBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBatchOpenSelectedOutput);
    connect(batchLoadSelectedBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBatchLoadSelectedInStudio);
    connect(batchSaveEditingBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBatchSaveConfigToRow);
    connect(batchApplyParamsAllBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBatchApplyGeometryToAll);
    connect(batchQueueTable_, &QTableWidget::cellDoubleClicked, this, [this](int row, int colIdx) {
        if (busy_ || colIdx == 0 || colIdx == 3 || colIdx == 4) return;
        loadBatchItemForEditing(row);
    });
    connect(batchQueueTable_, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *it) {
        if (!it || syncingBatchTable_) return;
        const int c = it->column();
        if (c != 0 && c != 3 && c != 4) return;
        const int row = it->row();
        if (row < 0 || row >= static_cast<int>(batchQueueItems_.size())) return;
        auto &entry = batchQueueItems_[static_cast<std::size_t>(row)];
        if (busy_) {
            syncingBatchTable_ = true;
            const QSignalBlocker blk(batchQueueTable_);
            const bool cur = (c == 0) ? entry.enabled : (c == 3 ? entry.autoCor : entry.autoRoi);
            it->setCheckState(cur ? Qt::Checked : Qt::Unchecked);
            syncingBatchTable_ = false;
            return;
        }
        const bool checked = (it->checkState() == Qt::Checked);
        if (c == 0) {
            entry.enabled = checked;
        } else if (c == 3) {
            entry.autoCor = checked;
            entry.centerPolicy = checked ? recon::ReconCenterPolicy::AutoCalibrate
                                         : recon::ReconCenterPolicy::ManualFixed;
            if (!checked && entry.manualCorPx <= 0.01) {
                entry.manualCorPx = (entry.calibratedCorPx > 0.01) ? entry.calibratedCorPx
                                                                   : ((entry.initialCorPx > 0.01) ? entry.initialCorPx : corSpin_->value());
            }
            updateBatchQueueRow(row);
        } else if (c == 4) {
            entry.autoRoi = checked;
            if (!checked && entry.manualRoi.widthMm() <= 1e-4) {
                entry.manualRoi = readRoiFromUi();
            }
            updateBatchQueueRow(row);
        }
        updateBatchQueueControls();
    });
    connect(batchQueueTable_, &QTableWidget::itemSelectionChanged, this,
            &HelicalReconStudioDialog::updateBatchQueueControls);
    updateBatchQueueControls();
}

void HelicalReconStudioDialog::addScanDirectoriesToBatchQueue(const QStringList &dirs) {
    QStringList existingLower;
    for (const auto &it : batchQueueItems_) {
        existingLower.push_back(QDir::cleanPath(it.inputDir).toLower());
    }
    int added = 0;
    for (const QString &rawDir : dirs) {
        const QString clean = QDir::cleanPath(rawDir.trimmed());
        if (clean.isEmpty() || !QDir(clean).exists()) continue;
        if (existingLower.contains(clean.toLower())) continue;

        recon::BatchQueueItem item;
        item.inputDir = clean;
        const QFileInfo cfi(clean);
        const QString leafLower = cfi.fileName().toLower();
        if ((leafLower == QStringLiteral("projection data") || leafLower == QStringLiteral("projections") ||
             leafLower == QStringLiteral("projection_data") || leafLower == QStringLiteral("raw")) &&
            !cfi.dir().dirName().isEmpty() && !cfi.dir().dirName().endsWith(QLatin1Char(':'))) {
            item.displayName = cfi.dir().dirName();
        } else {
            item.displayName = cfi.fileName();
        }
        item.enabled = true;
        const bool uiForceRaw = rawForceBinaryCheck_ && rawForceBinaryCheck_->isChecked();
        recon::ReconDatasetInfo probe = recon::scanReconDataset(clean, false);
        if (!probe.valid && uiForceRaw) {
            probe = recon::scanReconDataset(clean, true);
            if (probe.valid) {
                item.useCustomGeometry = true;
                item.customGeometry = readGeometryFromUi();
                item.customGeometry.totalFrames = static_cast<int>(probe.framePaths.size());
            }
        }
        if (probe.valid) {
            item.hasMetadataFile = probe.hasMetadataFile;
            item.inferredModality = item.useCustomGeometry ? item.customGeometry.modality : probe.inferredModality;
            item.frameCount = static_cast<int>(probe.framePaths.size());
            item.initialCorPx = item.useCustomGeometry ? item.customGeometry.uCorPx : probe.detectedGeometry.uCorPx;
            item.manualCorPx = item.initialCorPx;
            item.manualRoi = probe.suggestedRoi;
            item.summaryText = probe.metadataSourceSummary;
            if (probe.isSessionV1Archive) {
                item.expectedDatasetKind = recon::ExpectedDatasetKind::ConfirmedSessionV1;
                item.expectedSessionV1RunId = probe.sessionV1RunId;
                item.expectedSessionV1Sha256 = probe.sessionV1Sha256;
            } else {
                item.expectedDatasetKind = recon::ExpectedDatasetKind::ConfirmedNonV1;
                item.expectedSessionV1RunId.clear();
                item.expectedSessionV1Sha256.clear();
            }
        } else {
            item.state = recon::BatchQueueItemState::Failed;
            item.errorText = probe.errorText;
        }
        batchQueueItems_.push_back(std::move(item));
        existingLower.push_back(clean.toLower());
        ++added;
    }
    if (added > 0) {
        refreshBatchQueueTable();
        if (telemetryLabel_) {
            telemetryLabel_->setText(ct::i18n::tr("Added %1 scan(s) to batch queue").arg(added));
        }
    }
}

void HelicalReconStudioDialog::refreshBatchQueueTable() {
    if (!batchQueueTable_) return;
    syncingBatchTable_ = true;
    const QSignalBlocker blk(batchQueueTable_);
    batchQueueTable_->setRowCount(static_cast<int>(batchQueueItems_.size()));
    for (int r = 0; r < static_cast<int>(batchQueueItems_.size()); ++r) {
        updateBatchQueueRow(r);
    }
    syncingBatchTable_ = false;
    updateBatchQueueControls();
}

void HelicalReconStudioDialog::updateBatchQueueRow(int row) {
    if (!batchQueueTable_ || row < 0 || row >= static_cast<int>(batchQueueItems_.size())) return;
    syncingBatchTable_ = true;
    const QSignalBlocker blk(batchQueueTable_);
    const auto &it = batchQueueItems_[static_cast<std::size_t>(row)];

    const QString label = (row == editingBatchRow_)
                              ? QStringLiteral("* %1").arg(it.displayName)
                              : it.displayName;
    auto *nameItem = new QTableWidgetItem(label);
    nameItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
    nameItem->setCheckState(it.enabled ? Qt::Checked : Qt::Unchecked);
    nameItem->setToolTip(it.inputDir);
    batchQueueTable_->setItem(row, 0, nameItem);

    batchQueueTable_->setItem(row, 1, ui::makeReadOnlyItem(localizedModalityShort(it.inferredModality)));

    const QString paramText = it.useCustomGeometry
                                  ? ct::i18n::tr("Manual")
                                  : (it.hasMetadataFile ? ct::i18n::tr("Auto") : ct::i18n::tr("Needs Params"));
    batchQueueTable_->setItem(row, 2, ui::makeReadOnlyItem(paramText));

    const QString corModeText =
        (it.centerPolicy == recon::ReconCenterPolicy::AcquisitionGeometryDirect)
            ? ct::i18n::tr("AcqGeom")
            : (it.autoCor ? ct::i18n::tr("Auto") : ct::i18n::tr("Manual"));
    auto *autoCorItem = new QTableWidgetItem(corModeText);
    autoCorItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
    autoCorItem->setCheckState(it.autoCor && it.centerPolicy != recon::ReconCenterPolicy::AcquisitionGeometryDirect
                                   ? Qt::Checked : Qt::Unchecked);
    batchQueueTable_->setItem(row, 3, autoCorItem);

    QString roiCellText = it.autoRoi ? ct::i18n::tr("Auto") : ct::i18n::tr("Manual");
    if (!it.volumeDimsText.isEmpty()) roiCellText = it.volumeDimsText;
    auto *autoRoiItem = new QTableWidgetItem(roiCellText);
    autoRoiItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
    autoRoiItem->setCheckState(it.autoRoi ? Qt::Checked : Qt::Unchecked);
    batchQueueTable_->setItem(row, 4, autoRoiItem);

    batchQueueTable_->setItem(row, 5, ui::makeReadOnlyItem(it.frameCount > 0 ? QString::number(it.frameCount) : QStringLiteral("—")));

    QString corText = QStringLiteral("—");
    if (!it.autoCor && it.manualCorPx > 0.01) {
        corText = QStringLiteral("%1 px (M)").arg(it.manualCorPx, 0, 'f', 2);
    } else if (it.calibratedCorPx > 0.01) {
        corText = QStringLiteral("%1 px%2")
                      .arg(it.calibratedCorPx, 0, 'f', 2)
                      .arg(it.usedFallbackCor ? ct::i18n::tr(" (hdr)") : QString());
    } else if (it.initialCorPx > 0.01) {
        corText = QStringLiteral("~%1 px").arg(it.initialCorPx, 0, 'f', 1);
    }
    batchQueueTable_->setItem(row, 6, ui::makeReadOnlyItem(corText));
    batchQueueTable_->setItem(row, 7, ui::makeReadOnlyItem(localizedQueueState(it.state)));

    const QString detail = !it.errorText.isEmpty() ? it.errorText
                                                   : (!it.summaryText.isEmpty() ? it.summaryText : it.outputDir);
    auto *detItem = ui::makeReadOnlyItem(detail);
    detItem->setToolTip(detail);
    batchQueueTable_->setItem(row, 8, detItem);
    syncingBatchTable_ = false;
}

void HelicalReconStudioDialog::updateBatchQueueControls() {
    if (!batchQueueTable_) return;
    const bool unified = batchOutputModeCombo_ &&
                         static_cast<recon::BatchQueueOutputMode>(batchOutputModeCombo_->currentData().toInt()) ==
                             recon::BatchQueueOutputMode::UnifiedRoot;
    if (batchOutputRootEdit_) batchOutputRootEdit_->setEnabled(!busy_ && unified);
    if (batchOutputRootBrowseBtn_) batchOutputRootBrowseBtn_->setEnabled(!busy_ && unified);
    if (batchOutputModeCombo_) batchOutputModeCombo_->setEnabled(!busy_);
    if (batchExpandZSpin_) batchExpandZSpin_->setEnabled(!busy_);
    if (batchFallbackCorCheck_) batchFallbackCorCheck_->setEnabled(!busy_);

    int enabledCnt = 0, failedCnt = 0, doneCnt = 0;
    for (const auto &it : batchQueueItems_) {
        if (it.enabled) {
            ++enabledCnt;
            if (it.state == recon::BatchQueueItemState::Failed || it.state == recon::BatchQueueItemState::Canceled) {
                ++failedCnt;
            }
        }
        if (it.state == recon::BatchQueueItemState::Completed) ++doneCnt;
    }
    const int selRow = batchQueueTable_->currentRow();
    const bool hasSel = (selRow >= 0 && selRow < static_cast<int>(batchQueueItems_.size()));
    const bool hasEditTarget =
        (editingBatchRow_ >= 0 && editingBatchRow_ < static_cast<int>(batchQueueItems_.size())) || hasSel;

    if (batchAddDirBtn_) batchAddDirBtn_->setEnabled(!busy_);
    if (batchScanParentBtn_) batchScanParentBtn_->setEnabled(!busy_);
    if (batchMoveUpBtn_) batchMoveUpBtn_->setEnabled(!busy_ && hasSel && selRow > 0);
    if (batchMoveDownBtn_) batchMoveDownBtn_->setEnabled(!busy_ && hasSel && selRow + 1 < static_cast<int>(batchQueueItems_.size()));
    if (batchRemoveBtn_) batchRemoveBtn_->setEnabled(!busy_ && hasSel);
    if (batchClearBtn_) batchClearBtn_->setEnabled(!busy_ && !batchQueueItems_.empty());
    if (batchStartBtn_) batchStartBtn_->setEnabled(!busy_ && enabledCnt > 0);
    if (batchRetryFailedBtn_) batchRetryFailedBtn_->setEnabled(!busy_ && failedCnt > 0);
    if (batchOpenOutBtn_) {
        const bool hasOut = hasSel && !batchQueueItems_[static_cast<std::size_t>(selRow)].outputDir.isEmpty() &&
                            QDir(batchQueueItems_[static_cast<std::size_t>(selRow)].outputDir).exists();
        batchOpenOutBtn_->setEnabled(hasOut);
    }
    if (batchLoadSelectedBtn_) batchLoadSelectedBtn_->setEnabled(!busy_ && hasSel);
    if (batchSaveEditingBtn_) batchSaveEditingBtn_->setEnabled(!busy_ && hasEditTarget);
    if (batchApplyParamsAllBtn_) batchApplyParamsAllBtn_->setEnabled(!busy_ && !batchQueueItems_.empty());
    if (batchEditingLabel_) {
        if (editingBatchRow_ >= 0 && editingBatchRow_ < static_cast<int>(batchQueueItems_.size())) {
            batchEditingLabel_->setText(
                ct::i18n::tr("Editing #%1: %2")
                    .arg(editingBatchRow_ + 1)
                    .arg(batchQueueItems_[static_cast<std::size_t>(editingBatchRow_)].displayName));
        } else {
            batchEditingLabel_->setText(QString());
        }
    }

    if (batchSummaryLabel_) {
        batchSummaryLabel_->setText(
            ct::i18n::tr("%1 queued (%2 enabled) · %3 done · %4 failed")
                .arg(batchQueueItems_.size()).arg(enabledCnt).arg(doneCnt).arg(failedCnt));
    }
}

void HelicalReconStudioDialog::onBatchAddScanDir() {
    const QString init = !batchQueueItems_.empty()
                             ? QFileInfo(batchQueueItems_.back().inputDir).dir().absolutePath()
                             : inputDirEdit_->text();
    const QString dir = QFileDialog::getExistingDirectory(this, ct::i18n::tr("Add CT Scan Directory to Batch Queue"), init);
    if (!dir.isEmpty()) addScanDirectoriesToBatchQueue({dir});
}

void HelicalReconStudioDialog::onBatchScanParentDir() {
    const QString init = !batchQueueItems_.empty()
                             ? QFileInfo(batchQueueItems_.back().inputDir).dir().absolutePath()
                             : inputDirEdit_->text();
    const QString parent = QFileDialog::getExistingDirectory(
        this, ct::i18n::tr("Select Parent Folder to Discover CT Scans"), init);
    if (parent.isEmpty()) return;
    const QStringList found = recon::discoverScanDirectories(parent, 3);
    if (found.isEmpty()) {
        if (telemetryLabel_) telemetryLabel_->setText(ct::i18n::tr("No CT scan folders found under selected directory."));
        return;
    }
    addScanDirectoriesToBatchQueue(found);
}

void HelicalReconStudioDialog::onBatchBrowseOutputRoot() {
    const QString init = batchOutputRootEdit_->text().isEmpty() ? outputDirEdit_->text() : batchOutputRootEdit_->text();
    const QString dir = QFileDialog::getExistingDirectory(this, ct::i18n::tr("Select Batch Output Root Directory"), init);
    if (!dir.isEmpty()) batchOutputRootEdit_->setText(dir);
}

void HelicalReconStudioDialog::onBatchMoveUp() {
    const int r = batchQueueTable_ ? batchQueueTable_->currentRow() : -1;
    if (r <= 0 || r >= static_cast<int>(batchQueueItems_.size())) return;
    std::swap(batchQueueItems_[static_cast<std::size_t>(r)], batchQueueItems_[static_cast<std::size_t>(r - 1)]);
    if (editingBatchRow_ == r) editingBatchRow_ = r - 1;
    else if (editingBatchRow_ == r - 1) editingBatchRow_ = r;
    refreshBatchQueueTable();
    batchQueueTable_->selectRow(r - 1);
}

void HelicalReconStudioDialog::onBatchMoveDown() {
    const int r = batchQueueTable_ ? batchQueueTable_->currentRow() : -1;
    if (r < 0 || r + 1 >= static_cast<int>(batchQueueItems_.size())) return;
    std::swap(batchQueueItems_[static_cast<std::size_t>(r)], batchQueueItems_[static_cast<std::size_t>(r + 1)]);
    if (editingBatchRow_ == r) editingBatchRow_ = r + 1;
    else if (editingBatchRow_ == r + 1) editingBatchRow_ = r;
    refreshBatchQueueTable();
    batchQueueTable_->selectRow(r + 1);
}

void HelicalReconStudioDialog::onBatchRemoveSelected() {
    const int r = batchQueueTable_ ? batchQueueTable_->currentRow() : -1;
    if (r < 0 || r >= static_cast<int>(batchQueueItems_.size())) return;
    batchQueueItems_.erase(batchQueueItems_.begin() + r);
    // Detach queue-row binding only; keep baseGeometry_ intact for whatever projection
    // dataset remains loaded in the Studio (onBatchSaveConfigToRow isolates target TX).
    if (editingBatchRow_ == r) editingBatchRow_ = -1;
    else if (editingBatchRow_ > r) --editingBatchRow_;
    refreshBatchQueueTable();
}

void HelicalReconStudioDialog::onBatchClearAll() {
    batchQueueItems_.clear();
    editingBatchRow_ = -1;
    refreshBatchQueueTable();
}

void HelicalReconStudioDialog::onBatchOpenSelectedOutput() {
    const int r = batchQueueTable_ ? batchQueueTable_->currentRow() : -1;
    if (r < 0 || r >= static_cast<int>(batchQueueItems_.size())) return;
    const QString outDir = batchQueueItems_[static_cast<std::size_t>(r)].outputDir;
    if (!outDir.isEmpty() && QDir(outDir).exists()) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(outDir));
    }
}

void HelicalReconStudioDialog::onBatchLoadSelectedInStudio() {
    const int r = batchQueueTable_ ? batchQueueTable_->currentRow() : -1;
    loadBatchItemForEditing(r);
}

void HelicalReconStudioDialog::loadBatchItemForEditing(int row) {
    if (busy_ || row < 0 || row >= static_cast<int>(batchQueueItems_.size())) return;
    editingBatchRow_ = row;
    const auto &it = batchQueueItems_[static_cast<std::size_t>(row)];
    if (it.useCustomGeometry) {
        recon::ReconGeometry g = it.customGeometry;
        g.centerPolicy = it.centerPolicy;
        applyGeometryToUi(g);
        if (it.centerPolicy == recon::ReconCenterPolicy::ManualFixed && it.manualCorPx > 0.01) {
            corSpin_->setValue(it.manualCorPx);
        }
        if (!it.autoRoi && it.manualRoi.widthMm() > 1e-4 && it.manualRoi.heightMm() > 1e-4 &&
            it.manualRoi.depthMm() > 1e-4) {
            applyRoiToUi(it.manualRoi);
        }
        keepUiParamsOnNextLoad_ = true;
    } else {
        if (centerPolicyCombo_) {
            const int idx = centerPolicyCombo_->findData(static_cast<int>(it.centerPolicy));
            if (idx >= 0) centerPolicyCombo_->setCurrentIndex(idx);
        }
        keepUiParamsOnNextLoad_ = false;
    }
    pendingBatchEditApply_ = true;
    refreshBatchQueueTable();
    batchQueueTable_->selectRow(row);
    loadDirectory(it.inputDir);
}

void HelicalReconStudioDialog::onBatchSaveConfigToRow() {
    if (busy_) return;
    int row = (editingBatchRow_ >= 0 && editingBatchRow_ < static_cast<int>(batchQueueItems_.size()))
                  ? editingBatchRow_
                  : (batchQueueTable_ ? batchQueueTable_->currentRow() : -1);
    if (row < 0 || row >= static_cast<int>(batchQueueItems_.size())) return;

    auto &it = batchQueueItems_[static_cast<std::size_t>(row)];
    recon::ReconGeometry g = readGeometryFromUi();
    // Always restore authoritative per-scan TX stage offset & scan-kind from the target row's own archive
    // so an earlier "Apply to All" or another scan's UI state can NEVER erase or cross-contaminate TX!
    const auto probe = recon::scanReconDataset(it.inputDir, g.forceRawBinary);
    if (probe.valid && (probe.isSessionV1Archive || probe.detectedGeometry.txOffset.enabled ||
                        std::abs(probe.detectedGeometry.txOffset.mechanicalOffsetMm()) > 1e-6)) {
        recon::applySharedTemplatePreservingScanHardware(g, probe, &g, /*preserveVoxelAndManualCenter=*/true);
    } else if (probe.valid && probe.hasMetadataFile &&
               (g.txOffset.enabled || std::abs(g.txOffset.mechanicalOffsetMm()) > 1e-6)) {
        g.txOffset = recon::TxOffsetConfig{};
        g.offsetScan = probe.detectedGeometry.offsetScan;
    } else if (!probe.valid) {
        if (it.useCustomGeometry) {
            g.txOffset = it.customGeometry.txOffset;
        } else if (row != editingBatchRow_) {
            g.txOffset = recon::TxOffsetConfig{};
        }
    }
    // Bind confirmed archive identity to the queue row: when saving the row actively loaded in
    // Studio, adopt the loaded scanInfo_ identity (clearing stale v1 binding if the operator
    // explicitly reloaded this row as a non-v1 dataset such as plain TIFF and re-confirmed it);
    // otherwise preserve any previously confirmed identity (initializing from probe only if unset).
    const bool matchesLoadedStudioRow =
        scanInfo_.valid && isLoadedInputMatchingCurrentDir() &&
        (QDir::cleanPath(it.inputDir) == QDir::cleanPath(scanInputRootDir_) ||
         QDir::cleanPath(it.inputDir) == QDir::cleanPath(scanInfo_.directory) ||
         (scanInfo_.isSessionV1Archive && !scanInfo_.sessionV1RootDir.isEmpty() &&
          QDir::cleanPath(it.inputDir) == QDir::cleanPath(scanInfo_.sessionV1RootDir)));
    if (matchesLoadedStudioRow) {
        if (scanInfo_.isSessionV1Archive) {
            it.expectedDatasetKind = recon::ExpectedDatasetKind::ConfirmedSessionV1;
            it.expectedSessionV1RunId = scanInfo_.sessionV1RunId;
            it.expectedSessionV1Sha256 = scanInfo_.sessionV1Sha256;
        } else {
            it.expectedDatasetKind = recon::ExpectedDatasetKind::ConfirmedNonV1;
            it.expectedSessionV1RunId.clear();
            it.expectedSessionV1Sha256.clear();
        }
    } else if (!it.expectedIdentity().hasExpectation() && probe.valid) {
        if (probe.isSessionV1Archive) {
            it.expectedDatasetKind = recon::ExpectedDatasetKind::ConfirmedSessionV1;
            it.expectedSessionV1RunId = probe.sessionV1RunId;
            it.expectedSessionV1Sha256 = probe.sessionV1Sha256;
        } else {
            it.expectedDatasetKind = recon::ExpectedDatasetKind::ConfirmedNonV1;
            it.expectedSessionV1RunId.clear();
            it.expectedSessionV1Sha256.clear();
        }
    }
    const double curCor = corSpin_->value();
    const recon::ReconRoiBox curRoi = readRoiFromUi();

    // Single source of truth for centerPolicy <-> autoCor round-trip synchronization:
    // strictly honor the operator's selected Center Mode dropdown (Auto / Direct / Manual).
    const recon::ReconCenterPolicy effPolicy = g.centerPolicy;
    g.centerPolicy = effPolicy;

    it.useCustomGeometry = true;
    it.customGeometry = g;
    it.centerPolicy = effPolicy;
    it.autoCor = (effPolicy == recon::ReconCenterPolicy::AutoCalibrate);
    it.inferredModality = g.modality;
    it.manualCorPx = curCor;
    it.manualRoi = curRoi;

    if (row == editingBatchRow_) {
        const bool roiChanged =
            std::abs(curRoi.xMinMm - editingLoadedRoi_.xMinMm) > 1e-3 ||
            std::abs(curRoi.xMaxMm - editingLoadedRoi_.xMaxMm) > 1e-3 ||
            std::abs(curRoi.yMinMm - editingLoadedRoi_.yMinMm) > 1e-3 ||
            std::abs(curRoi.yMaxMm - editingLoadedRoi_.yMaxMm) > 1e-3 ||
            std::abs(curRoi.zMinMm - editingLoadedRoi_.zMinMm) > 1e-3 ||
            std::abs(curRoi.zMaxMm - editingLoadedRoi_.zMaxMm) > 1e-3;
        if (roiChanged) it.autoRoi = false;
        editingLoadedCorPx_ = curCor;
        editingLoadedRoi_ = curRoi;
    }
    if (!it.autoRoi) {
        it.volumeDimsText = QStringLiteral("%1×%2×%3")
                                .arg(curRoi.nx(g.voxelWidthMm))
                                .arg(curRoi.ny(g.voxelWidthMm))
                                .arg(curRoi.nz(g.voxelHeightMm));
    } else {
        it.volumeDimsText.clear();
    }
    if (it.state == recon::BatchQueueItemState::Failed && probe.valid) {
        it.frameCount = static_cast<int>(probe.framePaths.size());
        it.state = recon::BatchQueueItemState::Pending;
        it.errorText.clear();
    }
    updateBatchQueueRow(row);
    updateBatchQueueControls();
    if (telemetryLabel_) {
        const QString corModeStr =
            (it.centerPolicy == recon::ReconCenterPolicy::AcquisitionGeometryDirect)
                ? ct::i18n::tr("AcqGeom")
                : (it.autoCor ? ct::i18n::tr("Auto") : QStringLiteral("%1 px").arg(it.manualCorPx, 0, 'f', 2));
        telemetryLabel_->setText(
            ct::i18n::tr("Saved Studio config to queue item #%1 (%2): COR=%3 · ROI=%4")
                .arg(row + 1)
                .arg(it.displayName)
                .arg(corModeStr)
                .arg(it.autoRoi ? ct::i18n::tr("Auto") : it.volumeDimsText));
    }
}

void HelicalReconStudioDialog::onBatchApplyGeometryToAll() {
    if (busy_ || batchQueueItems_.empty()) return;
    const recon::ReconGeometry tpl = readGeometryFromUi();
    for (auto &it : batchQueueItems_) {
        const auto probe = recon::scanReconDataset(it.inputDir, tpl.forceRawBinary);
        recon::ReconGeometry g;
        recon::applySharedTemplatePreservingScanHardware(tpl, probe, &g);
        if (!probe.valid && it.useCustomGeometry) {
            g.txOffset = it.customGeometry.txOffset;
            g.offsetScan = it.customGeometry.offsetScan;
        }
        g.centerPolicy = tpl.centerPolicy;
        it.useCustomGeometry = true;
        it.customGeometry = g;
        it.centerPolicy = tpl.centerPolicy;
        it.autoCor = (tpl.centerPolicy == recon::ReconCenterPolicy::AutoCalibrate);
        it.inferredModality = g.modality;
        if (probe.valid) {
            it.frameCount = static_cast<int>(probe.framePaths.size());
            it.initialCorPx = g.uCorPx;
            it.initialVCenterPx = g.vCenterPx;
            if (!it.expectedIdentity().hasExpectation()) {
                if (probe.isSessionV1Archive) {
                    it.expectedDatasetKind = recon::ExpectedDatasetKind::ConfirmedSessionV1;
                    it.expectedSessionV1RunId = probe.sessionV1RunId;
                    it.expectedSessionV1Sha256 = probe.sessionV1Sha256;
                } else {
                    it.expectedDatasetKind = recon::ExpectedDatasetKind::ConfirmedNonV1;
                    it.expectedSessionV1RunId.clear();
                    it.expectedSessionV1Sha256.clear();
                }
            }
            if (it.state == recon::BatchQueueItemState::Failed) {
                it.state = recon::BatchQueueItemState::Pending;
                it.errorText.clear();
            }
        }
    }
    refreshBatchQueueTable();
    if (telemetryLabel_) {
        telemetryLabel_->setText(
            ct::i18n::tr("Applied current Studio geometry and RAW parameters to %1 queued scan(s).")
                .arg(batchQueueItems_.size()));
    }
}

} // namespace ct::detail
