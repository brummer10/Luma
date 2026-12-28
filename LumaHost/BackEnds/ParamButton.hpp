
/*
 * ParamButton.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <memory>
#include <string>

// before xwidgets.h: its min/max macros break std::min/max in these
#include "IHostWindow.hpp"
#include "X11Geometry.hpp"

#include "xwidgets.h"

/****************************************************************
    ParamButton.hpp - the button in the header of a LV2 window
        which opens the list of parameters, and that list.
****************************************************************/

class ParamButton {
public:
    ~ParamButton() { destroy(); }

    void set(std::unique_ptr<IHostWindow> w) { win_ = std::move(w); }
    explicit operator bool() const { return win_ != nullptr; }

    // the list is created hidden, above the window top
    void create(Widget_t* top, Widget_t* header, const std::string& title, int x, int y, int w, int h) {
        if (!win_) return;
        const int want = win_->preferred_height();
        if (!win_->create(560, want > 0 ? want : 600, title)) { win_.reset(); return; }
        win_->set_transient_for((unsigned long)top->widget);
        Widget_t* b = add_button(header, "Param", x, y, w, h);
        b->parent_struct = this;
        b->scale.gravity = NONE;
        b->func.value_changed_callback = [](void* w_, void*) {
            Widget_t* w = (Widget_t*)w_;
            auto* self = static_cast<ParamButton*>(w->parent_struct);
            if (!(w->flags & HAS_POINTER) || adj_get_value(w->adj) || !self->win_) return;
            if (self->win_->visible()) self->win_->hide();
            else self->win_->show();
        };
    }

    void pump() { if (win_) win_->pump(); }
    void hide() { if (win_) win_->hide(); }
    void destroy() {
        if (!win_) return;
        win_->destroy();
        win_.reset();
    }

private:
    std::unique_ptr<IHostWindow> win_;
};
