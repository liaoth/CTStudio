#pragma once

#include "ui/dialogs/BatchStudio.h"

class QDialog;
class QWidget;

namespace ct {

// Opens (or raises) the modeless native C++/CUDA Helical Katsevich CT Reconstruction Studio.
void showHelicalReconStudio(QWidget *parent, BatchTaskHooks hooks = {});

// Returns the existing HelicalReconStudio dialog if open (for testing / UI snapshots).
QDialog *findHelicalReconStudio(QWidget *parent);

} // namespace ct
