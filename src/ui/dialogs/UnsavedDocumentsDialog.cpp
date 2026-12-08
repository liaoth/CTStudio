#include "ui/dialogs/UnsavedDocumentsDialog.h"

#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QCoreApplication>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QTableWidget>
#include <QVBoxLayout>

namespace ct {

UnsavedDocumentsDialog::UnsavedDocumentsDialog(
    const std::vector<UnsavedDocumentEntry> &entries,
    const QString &contextTitle,
    const QString &contextSummary,
    QWidget *parent)
    : QDialog(parent), entries_(entries) {
    setObjectName(QStringLiteral("UnsavedDocumentsDialog"));
    setWindowTitle(contextTitle.isEmpty() ? QCoreApplication::translate("CtStudio", "Save Unsaved Image Changes") : contextTitle);
    setModal(true);
    setMinimumSize(680, entries.size() <= 2 ? 270 : 350);
    resize(760, entries.size() <= 2 ? 290 : 390);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    // Header bar
    auto *headRow = new QHBoxLayout;
    headRow->setSpacing(10);
    auto *iconLabel = new QLabel(this);
    iconLabel->setPixmap(IconManager::instance().icon(QStringLiteral("warning"), 24).pixmap(24, 24));
    iconLabel->setFixedSize(26, 26);

    auto *headTextCol = new QVBoxLayout;
    headTextCol->setContentsMargins(0, 0, 0, 0);
    headTextCol->setSpacing(2);
    auto *titleLbl = new QLabel(
        entries_.size() == 1
            ? QCoreApplication::translate("CtStudio", "The following image has unsaved pixel modifications")
            : QCoreApplication::translate("CtStudio", "The following %1 images have unsaved pixel modifications or in-memory results").arg(entries_.size()),
        this);
    titleLbl->setObjectName(QStringLiteral("PanelTitle"));
    summaryLabel_ = new QLabel(
        contextSummary.isEmpty()
            ? QCoreApplication::translate("CtStudio", "Check the images to save losslessly; saving writes the working pixels without modifying source files.")
            : contextSummary,
        this);
    summaryLabel_->setObjectName(QStringLiteral("PanelNote"));
    summaryLabel_->setWordWrap(true);
    headTextCol->addWidget(titleLbl);
    headTextCol->addWidget(summaryLabel_);

    headRow->addWidget(iconLabel, 0, Qt::AlignTop);
    headRow->addLayout(headTextCol, 1);
    root->addLayout(headRow);

    // Document selection card
    auto *card = new QFrame(this);
    card->setObjectName(QStringLiteral("SettingsCard"));
    auto *cardLay = new QVBoxLayout(card);
    ui::bindStandardLayout(cardLay, false);

    table_ = new QTableWidget(static_cast<int>(entries_.size()), 3, card);
    table_->setObjectName(QStringLiteral("UnsavedDocumentsTable"));
    table_->setHorizontalHeaderLabels({
        QCoreApplication::translate("CtStudio", "Image Name"),
        QCoreApplication::translate("CtStudio", "Source Type"),
        QCoreApplication::translate("CtStudio", "Specification & Status")
    });
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSelectionMode(QAbstractItemView::SingleSelection);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->verticalHeader()->setVisible(false);
    table_->verticalHeader()->setDefaultSectionSize(28);
    table_->setAlternatingRowColors(true);
    table_->horizontalHeader()->setStretchLastSection(true);
    table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Interactive);
    table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    table_->setColumnWidth(0, 210);

    for (int i = 0; i < static_cast<int>(entries_.size()); ++i) {
        const auto &e = entries_[static_cast<std::size_t>(i)];
        auto *nameItem = new QTableWidgetItem(e.displayName);
        nameItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
        nameItem->setCheckState(e.selectedForSave ? Qt::Checked : Qt::Unchecked);
        nameItem->setData(Qt::UserRole, e.documentId);
        table_->setItem(i, 0, nameItem);

        auto *kindItem = new QTableWidgetItem(e.sourceKindText);
        kindItem->setTextAlignment(Qt::AlignCenter);
        table_->setItem(i, 1, kindItem);

        auto *detailItem = new QTableWidgetItem(e.detailText);
        table_->setItem(i, 2, detailItem);
    }
    cardLay->addWidget(table_, 1);

    if (entries_.size() > 1) {
        auto *selRow = new QHBoxLayout;
        auto *selAllBtn = new QPushButton(QCoreApplication::translate("CtStudio", "Select All"), card);
        selAllBtn->setProperty("variant", QStringLiteral("secondary"));
        auto *selNoneBtn = new QPushButton(QCoreApplication::translate("CtStudio", "Select None"), card);
        selNoneBtn->setProperty("variant", QStringLiteral("secondary"));
        selRow->addWidget(selAllBtn);
        selRow->addWidget(selNoneBtn);
        selRow->addStretch(1);
        cardLay->addLayout(selRow);

        connect(selAllBtn, &QPushButton::clicked, this, [this]() {
            for (int i = 0; i < table_->rowCount(); ++i) {
                if (auto *it = table_->item(i, 0)) it->setCheckState(Qt::Checked);
            }
        });
        connect(selNoneBtn, &QPushButton::clicked, this, [this]() {
            for (int i = 0; i < table_->rowCount(); ++i) {
                if (auto *it = table_->item(i, 0)) it->setCheckState(Qt::Unchecked);
            }
        });
    }
    root->addWidget(card, 1);

    // Bottom action buttons
    auto *btnRow = new QHBoxLayout;
    btnRow->setSpacing(8);
    btnRow->addStretch(1);

    saveBtn_ = new QPushButton(
        entries_.size() == 1 ? QCoreApplication::translate("CtStudio", "Save and Close")
                             : QCoreApplication::translate("CtStudio", "Save Selected and Close"),
        this);
    saveBtn_->setObjectName(QStringLiteral("UnsavedSaveButton"));
    saveBtn_->setProperty("variant", QStringLiteral("primary"));
    saveBtn_->setDefault(true);

    discardBtn_ = new QPushButton(
        entries_.size() == 1 ? QCoreApplication::translate("CtStudio", "Discard Changes")
                             : QCoreApplication::translate("CtStudio", "Discard All"),
        this);
    discardBtn_->setObjectName(QStringLiteral("UnsavedDiscardButton"));
    discardBtn_->setProperty("variant", QStringLiteral("secondary"));

    cancelBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Cancel"), this);
    cancelBtn_->setObjectName(QStringLiteral("UnsavedCancelButton"));
    cancelBtn_->setProperty("variant", QStringLiteral("secondary"));

    btnRow->addWidget(saveBtn_);
    btnRow->addWidget(discardBtn_);
    btnRow->addWidget(cancelBtn_);
    root->addLayout(btnRow);

    connect(table_, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *) { syncButtons(); });
    connect(saveBtn_, &QPushButton::clicked, this, [this]() {
        action_ = UnsavedPromptAction::SaveSelectedAndClose;
        accept();
    });
    connect(discardBtn_, &QPushButton::clicked, this, [this]() {
        action_ = UnsavedPromptAction::DiscardAll;
        accept();
    });
    connect(cancelBtn_, &QPushButton::clicked, this, [this]() {
        action_ = UnsavedPromptAction::Cancel;
        reject();
    });

    syncButtons();
}

void UnsavedDocumentsDialog::syncButtons() {
    int checked = 0;
    for (int i = 0; i < table_->rowCount(); ++i) {
        if (auto *it = table_->item(i, 0); it && it->checkState() == Qt::Checked) {
            ++checked;
        }
    }
    saveBtn_->setEnabled(checked > 0);
}

UnsavedPromptResult UnsavedDocumentsDialog::result() const {
    UnsavedPromptResult res;
    res.action = action_;
    if (action_ == UnsavedPromptAction::SaveSelectedAndClose && table_) {
        for (int i = 0; i < table_->rowCount(); ++i) {
            if (auto *it = table_->item(i, 0); it && it->checkState() == Qt::Checked) {
                res.selectedIdsToSave.append(it->data(Qt::UserRole).toString());
            }
        }
    }
    return res;
}

} // namespace ct
