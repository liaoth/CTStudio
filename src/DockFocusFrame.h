#pragma once
#include <workbench/DockFocusFrame.h>

namespace ct {
class DockFocusFrame final : public workbench::DockFocusFrame {
public:
    DockFocusFrame(ads::CDockManager *outer, ads::CDockManager *inner,
                   QObject *parent = nullptr);
};
}
