
/*
 * GTK2UiBackend.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once
#include <atomic>
#include <mutex>

#include "IUiBackend.hpp"

#include <gtk/gtk.h>
#include <functional>
#include "IHostUiBridge.hpp"


/****************************************************************
    GTK2UiBackend.hpp - this is the GTK2 UI backend for Luma LV2 host

****************************************************************/

class Gtk2UiBackend : public IUiBackend {
public:
    Gtk2UiBackend();
    ~Gtk2UiBackend() override;

    void attach_bridge(IHostUiBridge* b) override;
    const char* lv2_ui_uri() const override;
    bool create_ui(int w, int h) override;
    void close_window() override;
    void embed_native(void* widget) override;
    void resize(int w, int h) override;
    void finalize_window(const char* title) override;
    void poll_events() override;
    void set_preset_name(const std::string pname) override;
    void set_close_callback(std::function<void()> cb) override;
    void* native_window() override { return window_; }
    void set_exit_on_close(bool v) override { exit_on_close = v; }

    bool close_window_first() const override { return true; }

    // applied in poll_events(), GTK is used from one thread only
    void set_transient_for(unsigned long owner) override {
        owner_.store(owner);
        owner_dirty_.store(true);
    }

    bool set_window_visible(bool v) override {
        if (!window_) return false;
        want_visible_.store(v ? 1 : 0);     // applied in poll_events()
        visible_.store(v);
        return true;
    }
    int window_state() const override { return window_ ? (visible_.load() ? 1 : 0) : -1; }
    void set_start_hidden(bool h) override { start_hidden_ = h; if (h) visible_.store(false); }
    void set_start_geometry(const UiGeometry& g) override {
        start_geo_ = g; has_start_geo_ = true;
        std::lock_guard<std::mutex> l(geo_mtx_); geo_ = g; have_geo_ = true;
    }
    bool get_geometry(UiGeometry& g) const override {
        std::lock_guard<std::mutex> l(geo_mtx_);     // written by poll_events() (GTK thread)
        if (!have_geo_) return false;
        g = geo_;
        return true;
    }

    void patch_set(const std::string, float) override {}
    void patch_set(const std::string, int) override {}
    void patch_set(const std::string, bool) override {}
    void patch_set(const std::string, const char*) override {}
    void control_set(uint32_t, float) override {}

private:
    static void on_preset_changed(GtkComboBox*, gpointer);
    static void on_save_clicked(GtkButton*, gpointer);
    static gboolean on_delete(GtkWidget*, GdkEvent*, gpointer);
    static void on_destroy(GtkWidget*, gpointer data);
    void refreshPresets();
    void apply_owner();
    GtkWidget* window_ = nullptr;
    std::atomic<unsigned long> owner_{0};
    std::atomic<bool> owner_dirty_{false};
    std::atomic<int>  want_visible_{-1};
    std::atomic<bool> visible_{true};
    bool start_hidden_ = false;
    bool exit_on_close = false;
    UiGeometry start_geo_;
    bool has_start_geo_ = false;
    mutable std::mutex geo_mtx_;
    UiGeometry geo_;
    bool have_geo_ = false;
    GtkWidget* container_ = nullptr;
    GtkWidget* child_ = nullptr;
    GtkWidget* header_box_ = nullptr;
    GtkWidget* preset_combo_ = nullptr;
    GtkWidget* save_button_ = nullptr;

    std::vector<InfoPair> preset_list_;
    std::string presetName;


    IHostUiBridge* bridge = nullptr;

    std::function<void()> close_cb_;
};

