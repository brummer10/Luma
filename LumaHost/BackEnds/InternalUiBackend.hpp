
/*
 * InternalUiBackend.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include "ParamButton.hpp"
#include "XThreadQueue.hpp"
#include "IUiBackend.hpp"
#include "X11Geometry.hpp"
#include "IHostUiBridge.hpp"

#include "xwidgets.h"
#include "SaveBox.h"
#include "FileButton.h"
#include <cstring>
#include <functional>

/****************************************************************
    InternalUiBackend.hpp - this is the Xputty UI backend for Luma LV2 host

****************************************************************/

class InternalUiBackend : public IUiBackend {
public:
    InternalUiBackend();
    ~InternalUiBackend() override;
    SaveBox sb;

    void attach_bridge(IHostUiBridge* b) override;
    const char* lv2_ui_uri() const override;
    bool create_ui(int w, int h) override;
    void close_window() override;
    void embed_native(void* child) override;
    void resize(int w, int h) override;
    void finalize_window(const char* title) override;
    void set_close_callback(std::function<void()> cb) override;
    void set_param_window(std::unique_ptr<IHostWindow> w) override { params_.set(std::move(w)); }
    void pump_params() override { params_.pump(); }
    void poll_events() override;
    void set_preset_name(const std::string pname) override;
    void* native_window() override {return (void*)container_->widget; }
    void set_exit_on_close(bool v) override { exit_on_close = v; }

    void set_transient_for(unsigned long owner) override {
        owner_ = owner;
        if (!window_ || !app) return;
        XLockDisplay(app->dpy);
        x11geo::set_transient(app->dpy, window_->widget, owner_);
        XFlush(app->dpy);
        XUnlockDisplay(app->dpy);
    }

    bool set_window_visible(bool v) override {
        if (!window_ || !app) return false;
        XLockDisplay(app->dpy);
        if (v) {
            if (!visible_ && have_geo_) x11geo::restore_position(app->dpy, window_->widget, geo_);
            widget_show_all(window_);
        } else {
            UiGeometry l;                           // where to show it again
            if (visible_ && x11geo::query(app->dpy, window_->widget, l)) { geo_ = l; have_geo_ = true; }
            widget_hide(window_);
        }
        XFlush(app->dpy);
        XUnlockDisplay(app->dpy);
        visible_ = v;
        return true;
    }
    int window_state() const override { return window_ ? (visible_ ? 1 : 0) : -1; }
    void set_start_hidden(bool h) override { start_hidden_ = h; if (h) visible_ = false; }
    void set_start_geometry(const UiGeometry& g) override {
        start_geo_ = g; has_start_geo_ = true; geo_ = g; have_geo_ = true;
    }
    bool get_geometry(UiGeometry& g) const override {
        if (window_ && app && visible_) {
            UiGeometry l;
            XLockDisplay(app->dpy);
            bool ok = x11geo::query(app->dpy, window_->widget, l);
            XUnlockDisplay(app->dpy);
            if (ok) { g = l; return true; }
        }
        if (!have_geo_) return false;
        g = geo_;
        return true;
    }

    void patch_set(const std::string property, float v) override;
    void patch_set(const std::string property, int v) override;
    void patch_set(const std::string property, bool v) override;
    void patch_set(const std::string property, const char* path) override;
    void control_set(uint32_t port, float value) override;

private:
    void calcSize(int &w, int &h);
    Widget_t *get_widget_from_urid(const std::string urid);
    char* utf8crop(char* dst, const char* src, size_t sizeDest );
    void utf8crop_middle(char* dst, const char* src, size_t maxLen);
    void createController();
    void setCtrlValues();
    void refreshPresets();
    std::function<void()> close_cb_;
    ParamButton params_;
    XThreadQueue queue_;                    // changes from the thread of the host
    Atom wm_delete_ = None;
    Atom wm_protocols = None;
    Xputty* app = nullptr;
    Widget_t* window_ = nullptr;
    bool visible_ = true;
    unsigned long owner_ = 0;
    bool start_hidden_ = false;
    bool exit_on_close = false;
    UiGeometry start_geo_, geo_;       // geo_: last known while the window is visible
    bool has_start_geo_ = false, have_geo_ = false;
    Widget_t* container_ = nullptr;
    Widget_t* header_ = nullptr;
    Widget_t* presets_ = nullptr;
    Widget_t* save_presets_ = nullptr;
    std::vector<Widget_t*> contr;
    std::vector<Widget_t*> patch_contr;
    std::string presetName = "";
    std::vector<InfoPair> preset_list_;
    std::vector<int> group_sizes;
    Window plugin_window = 0;
    IHostUiBridge* bridge = nullptr;
    int idle_counter = 0;
    bool resize_enabled = false;
    int width_ = 0;
    int height_ = 0;
};


