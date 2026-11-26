#include "DockFocusFrame.h"
#include "Theme.h"

namespace ct {
DockFocusFrame::DockFocusFrame(ads::CDockManager *outer,
                               ads::CDockManager *inner, QObject *parent)
    : workbench::DockFocusFrame(outer, inner, parent) {
    const auto updateTheme = [this]() {
        setAccent(theme::tokens().accent);
        setRadii(theme::metrics().panelRadius, theme::metrics().tabRadius);
    };
    updateTheme();
    connect(&theme::Events::instance(), &theme::Events::changed, this,
            [updateTheme](bool) { updateTheme(); });
}
}
