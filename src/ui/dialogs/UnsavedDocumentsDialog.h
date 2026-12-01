#pragma once

// Unified commercial-grade batch prompt dialog for unsaved pixel modifications
// and transient in-memory / frozen-snapshot documents.
// Styled strictly via ThemeManager + UiPrimitives (no hardcoded colors).

#include <QDialog>
#include <QStringList>

#include <vector>

class QLabel;
class QPushButton;
class QTableWidget;

namespace ct {

struct UnsavedDocumentEntry {
    QString documentId;
    QString displayName;
    QString sourceKindText;
    QString detailText;
    bool selectedForSave = true;
};

enum class UnsavedPromptAction {
    Cancel = 0,
    SaveSelectedAndClose = 1,
    DiscardAll = 2
};

struct UnsavedPromptResult {
    UnsavedPromptAction action = UnsavedPromptAction::Cancel;
    QStringList selectedIdsToSave;
};

class UnsavedDocumentsDialog final : public QDialog {
    Q_OBJECT
public:
    explicit UnsavedDocumentsDialog(const std::vector<UnsavedDocumentEntry> &entries,
                                    const QString &contextTitle,
                                    const QString &contextSummary,
                                    QWidget *parent = nullptr);

    UnsavedPromptResult result() const;

private:
    void syncButtons();

    std::vector<UnsavedDocumentEntry> entries_;
    UnsavedPromptAction action_ = UnsavedPromptAction::Cancel;
    QTableWidget *table_ = nullptr;
    QLabel *summaryLabel_ = nullptr;
    QPushButton *saveBtn_ = nullptr;
    QPushButton *discardBtn_ = nullptr;
    QPushButton *cancelBtn_ = nullptr;
};

} // namespace ct
