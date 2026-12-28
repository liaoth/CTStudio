#include "WorkstationSettingsPage.h"
#include "i18n/TranslatorLoader.h"
#include "modules/StationReceiver.h"
#include "ui/components/UiPrimitives.h"
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QVBoxLayout>

namespace ct::ui {
WorkstationSettingsPage::WorkstationSettingsPage(const WorkstationSettings &current,QWidget *parent)
    : QDialog(parent),settings_(current) {
    setWindowTitle(i18n::tr("Workstation settings"));
    setMinimumWidth(fontMetrics().horizontalAdvance(QString(49,'M')));
    auto *layout=new QVBoxLayout(this);
    bindStandardLayout(layout);
    auto *form=new QFormLayout;
    bindStandardLayout(form,false);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    layout->addLayout(form);
    auto *mode=new QComboBox(this);
    mode->setObjectName("stationMode");
    mode->addItems({i18n::tr("Single computer"),i18n::tr("Acquisition workstation"),
                    i18n::tr("Reconstruction workstation")});
    mode->setCurrentIndex(int(current.mode));
    form->addRow(i18n::tr("Start in"),mode);
    auto *row=new QHBoxLayout;
    bindStandardLayout(row,false);
    auto *path=new QLineEdit(this);
    path->setObjectName("stationPath");
    path->setClearButtonEnabled(true);
    auto *label=new QLabel(this);
    label->setBuddy(path);
    auto *browse=new QPushButton(i18n::tr("Browse..."),this);
    browse->setAutoDefault(false);
    row->addWidget(path,1);
    row->addWidget(browse);
    form->addRow(label,row);
    auto *hint=new QLabel(this);
    hint->setWordWrap(true);
    layout->addWidget(hint);
    auto *restart=new QLabel(i18n::tr("Changes take effect after restarting CTStudio."),this);
    restart->setWordWrap(true);
    layout->addWidget(restart);
    auto *actions=new QDialogButtonBox(QDialogButtonBox::Save|QDialogButtonBox::Cancel,this);
    actions->button(QDialogButtonBox::Save)->setText(i18n::tr("Save"));
    actions->button(QDialogButtonBox::Cancel)->setText(i18n::tr("Cancel"));
    layout->addWidget(actions);
    auto refresh=[=,this](int index) {
        if (!station::validDeployment(settings_)) {
            if (settings_.mode==WorkstationMode::Acquisition) settings_.progressRoot=current.progressRoot;
            else if (settings_.mode==WorkstationMode::Single) settings_.localConfig=current.localConfig;
            else settings_.receiverConfig=current.receiverConfig;
        }
        settings_.mode=WorkstationMode(index);
        const bool acquisition=settings_.mode==WorkstationMode::Acquisition;
        const bool single=settings_.mode==WorkstationMode::Single;
        label->setText(acquisition?i18n::tr("Shared archive"):i18n::tr("Receiver file"));
        path->setPlaceholderText(acquisition?i18n::tr("Optional shared archive folder"):
            i18n::tr("Optional local JSON file"));
        path->setText(QDir::toNativeSeparators(acquisition?settings_.progressRoot:
            single?settings_.localConfig:settings_.receiverConfig));
        path->setCursorPosition(0);
        actions->button(QDialogButtonBox::Save)->setEnabled(station::validDeployment(settings_));
        hint->setText(acquisition?
            i18n::tr("Leave blank to collect scans locally. Select a shared archive to see remote progress."):
            single?i18n::tr("Leave blank for manual reconstruction. A receiver file enables automatic archiving from the local capture folder."):
            i18n::tr("Leave blank for offline CT reconstruction. A receiver file enables automatic reception. This workstation does not start devices."));
    };
    connect(mode,&QComboBox::currentIndexChanged,this,refresh);
    connect(path,&QLineEdit::textChanged,this,[=,this](const QString &value) {
        auto &field=settings_.mode==WorkstationMode::Acquisition?settings_.progressRoot:
            settings_.mode==WorkstationMode::Single?settings_.localConfig:settings_.receiverConfig;
        field=QDir::fromNativeSeparators(value.trimmed());
        const bool valid=station::validDeployment(settings_);
        actions->button(QDialogButtonBox::Save)->setEnabled(valid);
        path->setToolTip(valid?field:i18n::tr("Enter an absolute folder path or a local JSON file for this mode."));
    });
    connect(browse,&QPushButton::clicked,this,[=,this]{
        const auto chosen=settings_.mode==WorkstationMode::Acquisition?
            QFileDialog::getExistingDirectory(this,i18n::tr("Shared archive")):
            QFileDialog::getOpenFileName(this,i18n::tr("Receiver file"),{},i18n::tr("JSON files (*.json)"));
        if (!chosen.isEmpty()) path->setText(QDir::toNativeSeparators(chosen));
    });
    connect(actions,&QDialogButtonBox::accepted,this,[this]{if (station::validDeployment(settings_)) accept();});
    connect(actions,&QDialogButtonBox::rejected,this,&QDialog::reject);
    refresh(mode->currentIndex());
}
} // namespace ct::ui
