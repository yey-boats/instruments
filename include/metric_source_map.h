#pragma once

// SignalK path -> compiled MetricSource bridge used by the MIDL render
// mapping (midl_render.cpp). Pure string-to-enum, host-testable.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include "ui_layouts_types.h"

namespace ui::metric_map {

// Map a SignalK path string to the device's compiled MetricSource.
// Returns MetricSource::None for unknown paths; the MIDL mapper then keeps
// the raw path for the dynamic PathStore.
ui::layouts::MetricSource path_to_source(const char *sk_path);

// Extra SignalK paths to subscribe for a typed source, besides its canonical
// path (ui::layouts::source_to_path). A binding resolved to a typed source
// keeps no raw path, so a screen bound to an alias path would otherwise
// subscribe only the canonical one and never receive the value. NULL-
// terminated; never NULL itself (an empty list for sources without aliases).
const char *const *alias_paths(ui::layouts::MetricSource s);

}  // namespace ui::metric_map
