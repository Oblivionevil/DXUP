#pragma once

// The display's vertical blank and scan line, for the calls of Direct3D 9 and
// DirectDraw that older games time their frames with (WaitForVerticalBlank,
// GetRasterStatus, GetScanLine). Asked from the kernel as Windows' runtimes
// do, for the monitor a window is on.

#include <windows.h>

#include <cstdint>

namespace dxup::vblank {

  // Until the monitor's next vertical blank begins; false where it cannot be
  // waited for (no display attached to an adapter).
  bool wait(HWND window);

  // The line being shown, and whether the monitor is in its vertical blank.
  bool scanLine(HWND window, bool& inVerticalBlank, uint32_t& line);

}
