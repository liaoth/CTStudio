#pragma once

#include "ui/dialogs/BatchStudio.h"

class QWidget;

namespace ct {

// Creates an embeddable CT Reconstruction Studio widget (for WorkbenchShell DocumentHost docking).
QWidget *createHelicalReconStudioWidget(QWidget *parent, BatchTaskHooks hooks = {});

// Opens (or raises) a standalone CT Reconstruction Studio window when hosted outside WorkbenchShell.
void showHelicalReconStudio(QWidget *parent, BatchTaskHooks hooks = {});

// Returns the existing CT Reconstruction Studio widget if open (docked, floating, or standalone).
QWidget *findHelicalReconStudio(QWidget *parent);

// Close-guard helpers for docked DocumentHost integration.
bool isHelicalReconStudioBusy(const QWidget *studioWidget);
bool confirmCloseHelicalReconStudio(QWidget *studioWidget, QWidget *dialogParent);
void stopHelicalReconStudioActiveWork(QWidget *studioWidget);

} // namespace ct
