
/*
 * IHostWindow.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <functional>
#include <string>

#include "UiGeometry.hpp"

/****************************************************************
    IHostWindow.hpp - the top level window Clap/VST3-Host embeds the GUI of a
                      plugin into. The Host knows nothing about the
                      toolkit, X11HostWindow is the plain Xlib one,
                      XputtyHostWindow the libxputty one.

    Sizes are the size of the client area, the plugin gets all of it.
****************************************************************/

class IHostWindow {
public:
    virtual ~IHostWindow() = default;

    // create the window (not shown) with a client area of w x h
    virtual bool create(int w, int h, const std::string& title) = 0;
    // the X11 window the plugin embeds into (clap_window.x11)
    virtual unsigned long native() = 0;
    // change the size of the client area
    virtual void resize(int w, int h) = 0;
    // disable resizing when needed
    virtual void is_resizeable(bool v) = 0;

    virtual void show() = 0;
    virtual void hide() = 0;
    virtual bool visible() const = 0;

    virtual void set_title(const std::string& title) = 0;
    // the window stays above this one (WM_TRANSIENT_FOR), 0: none
    virtual void set_transient_for(unsigned long x11_window) = 0;
    // where the window goes when it is shown the first time
    virtual void set_start_geometry(const UiGeometry& g) = 0;
    // position and size now, false when not known
    virtual bool get_geometry(UiGeometry& g) const = 0;

    // the user resized the window: the new size of the client area
    virtual void set_resize_callback(std::function<void(int, int)> cb) = 0;
    // the window was hidden from outside (the X of the window manager)
    virtual void set_hidden_callback(std::function<void()> cb) = 0;

    // handle the events of the window, called by the host in the UI thread.
    // Not needed when the toolkit has its own event loop.
    virtual void pump() {}

    virtual void destroy() = 0;
};
