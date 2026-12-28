
/*
 * Vst2Api.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <cstddef>

#include "vestige.h"        // from THAP/vst2, GPL-2.0-or-later

/****************************************************************
    Vst2Api.hpp - vestige.h and what a host needs on top of it
****************************************************************/

namespace vst2 {

constexpr int effGetParamLabelOp = 6;
constexpr int effGetParamDisplayOp = 7;
constexpr int effGetChunkOp = 23;
constexpr int effSetChunkOp = 24;
constexpr int flagsProgramChunks = 1 << 5;

struct EditorRect { short top, left, bottom, right; };

// "main" of the plugin
using Entry = AEffect* (*)(audioMasterCallback);

} // namespace vst2
