
/*
 * SilentUiBackend.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include "IUiBackend.hpp"
#include "IHostUiBridge.hpp"

/****************************************************************
    SilentUiBackend.hpp - no UI at all, and no console either.

        For a Luma that runs inside another program (the plugin) when
        there is no display: the NoGuiBackend would read the stdin of
        the host.
****************************************************************/

class SilentUiBackend : public IUiBackend {
public:
    const char* lv2_ui_uri() const override { return nullptr; }

    bool create_ui(int, int) override { return true; }
    void close_window() override {}
    void embed_native(void*) override {}
    void resize(int, int) override {}
    void finalize_window(const char*) override {}
    void set_preset_name(const std::string) override {}
    void* native_window() override { return nullptr; }
    void set_exit_on_close(bool) override {}

    void set_close_callback(std::function<void()>) override {}
    void attach_bridge(IHostUiBridge*) override {}

    void poll_events() override {}

    void patch_set(const std::string, float) override {}
    void patch_set(const std::string, int) override {}
    void patch_set(const std::string, bool) override {}
    void patch_set(const std::string, const char*) override {}
    void control_set(uint32_t, float) override {}
};
