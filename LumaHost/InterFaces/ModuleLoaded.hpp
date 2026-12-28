
/*
 * ModuleLoaded.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <dlfcn.h>
#include <string>

/****************************************************************
    ModuleLoaded.hpp - is a plugin library in the process already?

        Ask before dlopen(). A module which somebody else loaded
        (the DAW which runs Luma, maybe Luma itself) must not be
        shut down by us: not every module counts the calls of its
        entry and exit, the exit then takes away what the other
        one still uses.
****************************************************************/

inline bool module_loaded(const std::string& file) {
    void* l = dlopen(file.c_str(), RTLD_LAZY | RTLD_NOLOAD);
    if (l) dlclose(l);
    return l != nullptr;
}
