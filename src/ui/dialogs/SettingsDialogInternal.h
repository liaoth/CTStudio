#pragma once

#include "ui/components/UiPrimitives.h"
#include "ui/dialogs/SettingsDialog.h"

#include <QColorDialog>
#include <QCoreApplication>
#include <QDir>
#include <QFileDialog>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>
#include <QVariant>

#include <functional>

namespace ct::settings_detail {

inline QLabel *noteLabel(const QString &text, QWidget *parent) {
    auto *label = new QLabel(text, parent);
    label->setObjectName(QStringLiteral("PanelNote"));
    label->setWordWrap(true);
    return label;
}

class CardBuilder final {
public:
    CardBuilder(QVBoxLayout *page, const QString &title, QWidget *parent) {
        auto *card = new QFrame(parent);
        card->setObjectName(QStringLiteral("SettingsCard"));
        layout_ = new QVBoxLayout(card);
        ui::bindStandardLayout(layout_);
        layout_->setSpacing(0);
        if (!title.isEmpty()) {
            auto *caption = new QLabel(title, card);
            caption->setObjectName(QStringLiteral("SettingsCardTitle"));
            layout_->addWidget(caption);
            layout_->addSpacing(8);
        }
        page->addWidget(card);
        card_ = card;
    }

    void addRow(const QString &title, const QString &desc, QWidget *control) {
        addDividerIfNeeded();
        auto *rowWidget = new QWidget(card_);
        auto *row = new QHBoxLayout(rowWidget);
        row->setContentsMargins(0, 10, 0, 10);
        row->setSpacing(16);
        auto *left = new QVBoxLayout;
        left->setContentsMargins(0, 0, 0, 0);
        left->setSpacing(2);
        auto *t = new QLabel(title, rowWidget);
        t->setWordWrap(true);
        t->setObjectName(QStringLiteral("SettingsRowTitle"));
        left->addWidget(t);
        if (!desc.isEmpty()) {
            auto *d = new QLabel(desc, rowWidget);
            d->setObjectName(QStringLiteral("SettingsRowDesc"));
            d->setWordWrap(true);
            left->addWidget(d);
        }
        row->addLayout(left, 1);
        if (control) {
            row->addWidget(control, 0, Qt::AlignVCenter);
        }
        layout_->addWidget(rowWidget);
    }

    void addFullWidthRow(const QString &title, const QString &desc, QWidget *widget) {
        addDividerIfNeeded();
        auto *block = new QWidget(card_);
        auto *col = new QVBoxLayout(block);
        col->setContentsMargins(0, 10, 0, 10);
        col->setSpacing(6);
        if (!title.isEmpty()) {
            auto *t = new QLabel(title, block);
            t->setWordWrap(true);
            t->setObjectName(QStringLiteral("SettingsRowTitle"));
            col->addWidget(t);
        }
        if (!desc.isEmpty()) {
            auto *d = new QLabel(desc, block);
            d->setObjectName(QStringLiteral("SettingsRowDesc"));
            d->setWordWrap(true);
            col->addWidget(d);
        }
        if (widget) col->addWidget(widget);
        layout_->addWidget(block);
    }

private:
    void addDividerIfNeeded() {
        if (rowCount_++ > 0) {
            auto *line = new QFrame(card_);
            line->setObjectName(QStringLiteral("PanelRowDivider"));
            layout_->addWidget(line);
        }
    }

    QFrame *card_ = nullptr;
    QVBoxLayout *layout_ = nullptr;
    int rowCount_ = 0;
};

inline QString normalizeDirectoryPath(const QString &raw) {
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty()) return {};
    return QDir::cleanPath(QDir::fromNativeSeparators(trimmed));
}

inline void updateDirectoryFieldValidity(QLineEdit *edit) {
    if (!edit) return;
    const QString path = edit->text().trimmed();
    const bool missing = !path.isEmpty() && !QDir(path).exists();
    const QVariant targetState = missing ? QVariant(QStringLiteral("error")) : QVariant();
    if (edit->property("validationState") != targetState) {
        edit->setProperty("validationState", targetState);
        ui::repolishWidget(edit);
    }
    if (missing) {
        edit->setToolTip(
            QCoreApplication::translate("CtStudio", "Directory currently does not exist: %1")
                .arg(path));
    } else {
        edit->setToolTip(QString());
    }
}

inline QWidget *directoryField(QWidget *parent, QLineEdit **edit, const QString &title,
                               bool bindLiveValidity = false) {
    auto *row = new QWidget(parent);
    auto *layout = new QHBoxLayout(row);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(8);
    *edit = new QLineEdit(row);
    (*edit)->setPlaceholderText(
        QCoreApplication::translate("CtStudio", "Leave blank to use the last location"));
    auto *browse = new QPushButton(QCoreApplication::translate("CtStudio", "Browse..."), row);
    browse->setProperty("variant", QStringLiteral("secondary"));
    layout->addWidget(*edit, 1);
    layout->addWidget(browse);
    QLineEdit *lineEdit = *edit;
    if (bindLiveValidity) {
        QObject::connect(lineEdit, &QLineEdit::textChanged, lineEdit,
                         [lineEdit](const QString &) { updateDirectoryFieldValidity(lineEdit); });
    }
    QObject::connect(browse, &QPushButton::clicked, row, [parent, lineEdit, title]() {
        const QString path = QFileDialog::getExistingDirectory(
            parent, title, lineEdit->text(), QFileDialog::ShowDirsOnly);
        if (!path.isEmpty()) lineEdit->setText(path);
    });
    return row;
}

inline ui::ColorSwatchButton *makeColorPicker(
    QWidget *parent, const QString &title,
    const std::function<void(QPushButton *, const QString &)> &applyHex) {
    auto *btn = new ui::ColorSwatchButton(parent);
    QObject::connect(btn, &QPushButton::clicked, parent, [parent, btn, title, applyHex]() {
        const QColor cur(btn->property("colorHex").toString());
        const QColor picked = QColorDialog::getColor(cur.isValid() ? cur : Qt::cyan, parent, title);
        if (picked.isValid()) applyHex(btn, picked.name());
    });
    return btn;
}

} // namespace ct::settings_detail
