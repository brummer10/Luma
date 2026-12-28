
/*
 * IUiBackend.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once
#include <memory>
#include <string>
#include <functional>

#include "UiGeometry.hpp"
#include "IHostWindow.hpp"

/****************************************************************
        IUiBackend.hpp - define a UI backend for Luma LV2 host

****************************************************************/

class IHostUiBridge; 

class IUiBackend {
public:
    virtual ~IUiBackend() = default;

    virtual void attach_bridge(IHostUiBridge* bridge) = 0;

    virtual const char* lv2_ui_uri() const = 0;
    virtual bool create_ui(int w, int h) = 0;
    virtual void close_window() = 0;
    virtual void embed_native(void* child) = 0;
    virtual void resize(int w, int h) = 0;
    virtual void finalize_window(const char* title) = 0;
    virtual void poll_events() = 0;
    virtual void set_close_callback(std::function<void()> cb) = 0;

    // A list of the parameters beside the window, for backends with a header of
    // their own. Set before create_ui(); pump_params() in the thread of the host.
    virtual void set_param_window(std::unique_ptr<IHostWindow>) {}
    virtual void pump_params() {}
    virtual void set_preset_name(const std::string pname) = 0;

    virtual void patch_set(const std::string property, float v) = 0;
    virtual void patch_set(const std::string property, int v) = 0;
    virtual void patch_set(const std::string property, bool v) = 0;
    virtual void patch_set(const std::string property, const char* path) = 0;
    virtual void control_set(uint32_t port, float value) = 0;

    virtual void* native_window() = 0;

    // destroy plugin when close the window
    virtual void set_exit_on_close(bool v) = 0;

    // true when the window has to be destroyed before the plugin UI is cleaned
    // up and its library is unloaded (GTK would call into the unloaded code)
    virtual bool close_window_first() const { return false; }

    // show/hide the plugin window without destroying it.
    // returns false when the backend can't do that.
    virtual bool set_window_visible(bool) { return false; }
    // -1 not supported, 0 hidden, 1 visible
    virtual int window_state() const { return -1; }

    // Create the window without ever showing it (session load of a plugin whose
    // GUI was hidden). Must be called before create_ui(). Mapping the window and
    // unmapping it again is not the same: the window manager maps it after our
    // unmap, and the window stays on screen without content.
    virtual void set_start_hidden(bool) {}

    // The window the plugin window stays above (WM_TRANSIENT_FOR): the top level
    // window the patchbay is in. 0: none. May be called before create_ui() and
    // again when the patchbay has moved to another window.
    virtual void set_transient_for(unsigned long /*x11 window*/) {}

    // position and size of the window, false when it is not known (or the
    // backend can't tell)
    virtual bool get_geometry(UiGeometry&) const { return false; }
    // position and size for the first time the window is shown (session load).
    // Must be called before create_ui().
    virtual void set_start_geometry(const UiGeometry&) {}
};

