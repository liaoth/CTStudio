#include "StationRecipeDialog.h"
#include "i18n/TranslatorLoader.h"
#include "ui/components/UiPrimitives.h"
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QLabel>
#include <QJsonArray>
#include <QSpinBox>
#include <QVBoxLayout>

namespace ct::ui {
StationRecipeDialog::StationRecipeDialog(const QJsonObject &binding,QWidget *parent) : QDialog(parent) {
    setWindowTitle(i18n::tr("Reconstruction recipe"));
    setMinimumWidth(fontMetrics().horizontalAdvance(QString(42,'M')));
    auto *layout=new QVBoxLayout(this);
    bindStandardLayout(layout);
    auto *id=new QLabel(i18n::tr("Scan recipe %1   ·   Revision %2")
        .arg(binding["scanRecipeId"].toString()).arg(binding["baseReconRecipeVersion"].toInt()),this);
    id->setTextFormat(Qt::PlainText);
    id->setWordWrap(true);
    layout->addWidget(id);
    const auto p=binding["params"].toObject();
    auto *form=new QFormLayout;
    bindStandardLayout(form,false);
    layout->addLayout(form);
    auto *history=new QComboBox(this);
    history->setObjectName("stationRecipeHistory");
    history->addItem(i18n::tr("Original scan"),p);
    for (const auto &value:binding["history"].toArray()) {
        const auto rev=value.toObject();
        const auto output=rev["output"].toString();
        history->addItem(rev["time"].toString()+"   ·   "+output.mid(7,8),rev["params"].toObject());
        history->setItemData(history->count()-1,output,Qt::ToolTipRole);
    }
    if (history->count()>1) form->addRow(i18n::tr("Parameter source"),history);
    else history->hide();
    auto *kernel=new QComboBox(this);
    kernel->addItems({"Ram-Lak","Shepp-Logan","Cosine","Hamming","Hann"});
    if (binding["helical"].toBool()) kernel->hide();
    else form->addRow(i18n::tr("FDK filter"),kernel);
    auto *ring=new QCheckBox(i18n::tr("Median stripe removal"),this);
    form->addRow(QString(),ring);
    auto *strength=new QDoubleSpinBox(this);
    strength->setRange(0.05,1);
    strength->setSingleStep(0.05);
    form->addRow(i18n::tr("Stripe correction strength"),strength);
    auto *width=new QSpinBox(this);
    width->setRange(3,51);
    width->setSingleStep(2);
    form->addRow(i18n::tr("Median window (odd px)"),width);
    auto *bhc=new QDoubleSpinBox(this);
    bhc->setRange(0,1);
    bhc->setDecimals(4);
    bhc->setSingleStep(0.01);
    form->addRow(i18n::tr("Beam hardening coefficient (p²)"),bhc);
    const bool canRecompute=binding["volumeMm"].toArray().size()==6;
    const bool canSync=!binding["syncSubmitted"].toBool();
    auto *hint=new QLabel(canRecompute
        ? i18n::tr("Recompute saves a new volume for this scan and keeps the original. Sync applies to future scans.")
        : i18n::tr("This scan has no saved reconstruction bounds. Only recipe sync is available."),this);
    if (!canSync) hint->setText(hint->text()+" "+i18n::tr("A sync request already exists for this scan."));
    hint->setWordWrap(true);
    layout->addWidget(hint);
    auto *actions=new QDialogButtonBox(QDialogButtonBox::Cancel,this);
    actions->button(QDialogButtonBox::Cancel)->setText(i18n::tr("Cancel"));
    auto *save=actions->addButton(i18n::tr("Save and sync recipe"),QDialogButtonBox::AcceptRole);
    save->setAutoDefault(false);
    auto *rerun=actions->addButton(i18n::tr("Recompute this scan"),QDialogButtonBox::ActionRole);
    rerun->setObjectName("stationRecompute");
    rerun->setAutoDefault(false);
    actions->button(QDialogButtonBox::Cancel)->setAutoDefault(false);
    layout->addWidget(actions);
    const auto refresh=[=] {
        width->setEnabled(ring->isChecked());
        strength->setEnabled(ring->isChecked());
        const bool valid=width->value()%2==1;
        save->setEnabled(valid && canSync);
        rerun->setEnabled(valid && canRecompute);
    };
    connect(ring,&QCheckBox::toggled,this,refresh);
    connect(width,&QSpinBox::valueChanged,this,refresh);
    const auto load=[=] {
        const auto values=history->currentData().toJsonObject();
        kernel->setCurrentIndex(values["filter"].toInt());
        ring->setChecked(values["ring"].toBool());
        strength->setValue(values["strength"].toDouble());
        width->setValue(values["radius"].toInt());
        bhc->setValue(values["quadratic"].toDouble());
        history->setToolTip(history->currentData(Qt::ToolTipRole).toString());
        refresh();
    };
    connect(history,&QComboBox::currentIndexChanged,this,load);
    load();
    connect(actions,&QDialogButtonBox::rejected,this,&QDialog::reject);
    const auto finish=[=,this](bool rerunOnly){
        recompute_=rerunOnly;
        result_={{"filter",kernel->currentIndex()},{"ring",ring->isChecked()},{"radius",width->value()},
                 {"strength",strength->value()},{"quadratic",bhc->value()}};
        accept();
    };
    connect(actions,&QDialogButtonBox::accepted,this,[finish]{finish(false);});
    connect(rerun,&QPushButton::clicked,this,[finish]{finish(true);});
}
} // namespace ct::ui
