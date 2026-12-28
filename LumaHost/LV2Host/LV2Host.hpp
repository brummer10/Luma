
/*
 * LV2Host.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include "ParamModel.hpp"
#include "lv2_ringbuffer.h"

#include <lilv/lilv.h>

#include <lv2/ui/ui.h>
#include <lv2/urid/urid.h>
#include <lv2/atom/atom.h>
#include <lv2/atom/util.h>
#include <lv2/atom/forge.h>
#include <lv2/midi/midi.h>
#include <lv2/options/options.h>
#include <lv2/parameters/parameters.h>
#include <lv2/buf-size/buf-size.h>
#include <lv2/patch/patch.h>
#include <lv2/worker/worker.h>
#include <lv2/state/state.h>
#include <lv2/resize-port/resize-port.h>
#include <lv2/instance-access/instance-access.h>
#include <lv2/data-access/data-access.h>
#include <lv2/port-props/port-props.h>

#include <algorithm>
#include <dlfcn.h>
#include <unistd.h>

#include <vector>
#include <string>
#include <atomic>
#include <unordered_map>
#include <cstring>
#include <cstdlib>
#include <thread>
#include <cassert>
#include <ctime>
#include <algorithm>
#include <iostream>
#include <memory>
#include <mutex>
#include <filesystem>
#include <cctype>

#include "URIDs.h"
#include "LV2HostTypes.hpp"
#include "LV2HostPorts.hpp"
#include "LV2HostState.hpp"
#include "LV2HostWorker.hpp"
#include "LV2HostContext.hpp"

#include "IDspEngine.hpp"
#include "IPluginInstance.hpp"
#include "HostActions.hpp"
#include "IHostUiBridge.hpp"
#include "IUiBackend.hpp"
#include "NoGuiBackend.hpp"
#include "DummyEngine.hpp"

class LV2Host;

static thread_local LV2Host* current_host = nullptr;
/****************************************************************
        LV2Host - class to host LV2 plugins

****************************************************************/

class LV2Host : public IPluginInstance, public IHostUiBridge, public LV2HostState {
public:
    std::atomic<bool> close_ui{false};
    explicit LV2Host() 
        : ctx(LV2HostContext::acquire())
        , world(ctx->world())
        , plugs(ctx->plugs()) {
        engine = std::make_unique<DummyEngine>();
        auto noGui = std::make_shared<NoGuiBackend>();
        register_ui_backend(noGui);
        backend = noGui;
    }

    ~LV2Host() {
        stopUi();
        closeHost();
    }

    void set_engine(std::unique_ptr<IDspEngine> e) override {
        #ifndef DEBUG
        engine = std::move(e);
        #else
        (void) e;
        #endif
    }

    void register_ui_backend(std::shared_ptr<IUiBackend> b) {
        if (b) available_backends.push_back(b);
    }

    void replaceNoGuiBackend(std::shared_ptr<IUiBackend> b) {
        if (b) available_backends[0] = b;
    }

    bool is_nogui() override {
        return !backend || backend->lv2_ui_uri() == nullptr ? true : false;
    }

    PluginFormat format() const override { return PluginFormat::LV2; }

    bool load(const PluginRef& ref) override {
        return ref.format == PluginFormat::LV2 && init(ref.id.c_str());
    }

    bool init(const char* uri) {
        plugin_uri = uri;
        if (!world) return false;
        bool set = init_lilv() && init_engine() && init_ports() && init_instance();
        if (set) {
            init_state(world, plugin, instance, um, unm, &ports, plugin_name,
                &ui_needs_control_update, &ui_needs_initial_update);
            load_defaults();
            store_default(feat_);
            init_midi_learn();
            request_params();
        } else {
            closeHost();
        }
        return set;
    }

    void set_exit_on_close(bool v) override {
        if (!backend) return;
        backend->set_exit_on_close(v);
    }
    // the GUI is created but not shown (session load, GUI was hidden when saved)
    void setStartHidden(bool h) override { start_hidden = h; }
    // position and size of the GUI window the first time it is shown (session load)
    void setStartGeometry(int x, int y, int w, int h) override {
        start_geo = {x, y, w, h};
        has_start_geo = true;
    }

    bool initUi() override {
        select_backend_for_plugin();
        {
            const unsigned long owner = actions_->owner();   // stay above the patchbay
            for (auto& b : available_backends) b->set_transient_for(owner);
        }
        if (start_hidden)
            for (auto& b : available_backends) b->set_start_hidden(true);
        if (has_start_geo)
            for (auto& b : available_backends) b->set_start_geometry(start_geo);
        if (init_ui()) {
            register_host_actions();
            return engine->activate();
        }
        return false;
    }

    // The registry the host lists itself in (before init()). The default is the
    // one of the process; an application that can run several times in a
    // process gives each its own. It has to outlive the host.
    void setHostActions(HostActions* a) override { actions_ = a ? a : &HostActions::global(); }

    // the editor for the parameters, set before initUi()
    void set_param_window_factory(ParamWindowFactory f) { param_window_factory = std::move(f); }

    void list_controls(std::vector<HostActions::CtrlInfo>& out) const {
        for (const auto& p : ports) {
            if (!p.is_control || !p.is_input || p.df == dtp_no_gui) continue;
            // not the ones that only show something, fire or have no meaning
            if (p.dt == tp_display || p.dt == tp_none || p.dt == tp_trigger || p.dt == tp_atom) continue;
            if (!(p.fmax > p.fmin)) continue;
            HostActions::CtrlInfo c;
            c.port = p.index;
            c.symbol = p.symbol ? p.symbol : "";
            c.name = p.name ? p.name : c.symbol;
            c.group = p.group_name;
            c.min = p.fmin;
            c.max = p.fmax;
            c.def = p.defvalue;
            c.stepped = (p.dt == tp_toggle || p.dt == tp_enum || p.dt == tp_int || p.dt == tp_enabled);
            if (p.dt == tp_toggle || p.dt == tp_enabled) c.steps = 1;
            else if (p.dt == tp_int) c.steps = (uint32_t)std::lround(p.fmax - p.fmin);
            else if (p.dt == tp_enum && p.enumdict.size() > 1) {
                c.list = true;
                c.steps = (uint32_t)p.enumdict.size() - 1;
                for (const auto& e : p.enumdict) c.points.push_back(e.val);
            }
            c.log = p.dt == tp_scale_log;
            out.push_back(std::move(c));
        }
        for (const auto& p : ports) {
            if (!p.is_param()) continue;
            HostActions::CtrlInfo c;
            c.port = p.index;
            c.symbol = p.uri;
            c.name = p.name ? p.name : p.uri.substr(p.uri.find_last_of("#/") + 1);
            c.group = p.group_name;
            c.min = p.fmin;
            c.max = p.fmax;
            c.def = p.defvalue;
            c.stepped = p.dt == tp_toggle || p.dt == tp_int;
            if (p.dt == tp_toggle) c.steps = 1;
            else if (p.dt == tp_int) c.steps = (uint32_t)std::lround(p.fmax - p.fmin);
            out.push_back(std::move(c));
        }
    }

    // a value as the list shows it
    std::string param_text(uint32_t index, float v) const {
        for (const auto& p : ports) {
            if (p.index != index) continue;
            if (p.dt == tp_toggle || p.dt == tp_enabled) return v > 0.5f ? "on" : "off";
            for (const auto& e : p.enumdict)
                if (std::fabs(e.val - v) < 1e-4f) return e.label;
            break;
        }
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.5g", v);
        return buf;
    }

    // MIDI learn works without a MIDI input of the plugin too
    void init_midi_learn() {
        std::vector<HostActions::CtrlInfo> list;
        list_controls(list);
        midi_learn.set_params(list);
        if (list.empty()) return;
        for (const auto& p : ports)
            if (p.is_midi && p.is_input) return;
        ctrl_port = engine->create_midi_port("midi_in", true);
        ctrl_in = dynamic_cast<IMidiPort*>(ctrl_port.get());
    }

    // the window of the UI gets the list of the parameters beside it
    bool create_backend_window() {
        if (param_window_factory) {
            ParamModel m;
            list_controls(m.params);
            m.get = [this](uint32_t port) { return get_control(port); };
            m.set = [this](uint32_t port, float v) { set_control(port, v); };
            m.text = [this](uint32_t port, float v) { return param_text(port, v); };
            m.midi = &midi_learn;
            if (!m.params.empty()) backend->set_param_window(param_window_factory(std::move(m)));
        }
        return backend->create_ui(640, 480);
    }

    // let other parts of the application (patchbay) show/hide our GUI
    void register_host_actions() {
        std::string n = engine ? engine->instance_name() : std::string();
        if (n.empty() || !backend) return;
        action_name = n;
        HostActions::Entry e;
        e.toggle_ui = [this]() {
            if (!backend) return;
            set_gui_visible(backend->window_state() != 1);
        };
        e.show_ui = [this](bool v) { set_gui_visible(v); };
        e.ui_state = [this]() { return backend ? backend->window_state() : -1; };
        e.ui_geometry = [this](int& x, int& y, int& w, int& h) {
            UiGeometry g;
            if (!backend || !backend->get_geometry(g)) return false;
            x = g.x; y = g.y; w = g.w; h = g.h;
            return true;
        };
        e.close_host = [this]() { request_shutdown(); };
        e.uri = plugin_uri;
        e.save_state = [this](const std::string& dir) {
            const bool ok = save_state(dir, feat_);
            midi_learn.save(dir);
            return ok;
        };
        e.restore_state = [this](const std::string& dir) {
            midi_learn.load(dir);
            const bool ok = restore_state(dir, feat_);
            request_params();
            return ok;
        };
        e.list_controls = [this](std::vector<HostActions::CtrlInfo>& out) { list_controls(out); };
        e.set_control = [this](uint32_t port, float v) { set_control(port, v); };
        e.get_control = [this](uint32_t port) { return get_control(port); };
        actions_->add(action_name, std::move(e));
    }

    // The patchbay may have moved to another window since the GUI was made:
    // look again where it is before the GUI is shown.
    void set_gui_visible(bool v) {
        if (!backend) return;
        if (v) backend->set_transient_for(actions_->owner());
        backend->set_window_visible(v);
    }

    void unregister_host_actions() {
        if (action_name.empty()) return;
        actions_->remove(action_name);   // waits for a running call
        action_name.clear();
    }

    void closeHost() override {
        unregister_host_actions();
        if (instance) {
            lilv_instance_deactivate(instance);
        }
        ctx->unregister_worker(&host_worker);
        host_worker.stop_worker();
        // GTK UIs: destroy the window while the UI library is still loaded
        if (backend && backend->close_window_first()) backend->close_window();
        destroy_ui();
        if (ui_dl) {
            dlclose(ui_dl);
            ui_dl = nullptr;
        }

        engine->deactivate();
        ctrl_port.reset();
        ctrl_in = nullptr;
        engine->close();

        if (instance) {
            lilv_instance_free(instance);
            instance = nullptr;
        }

        for (auto& p : ports) {
            if (p.atom)
                free(p.atom);
            delete p.atom_state;
        }
        ports.clear();
        if(backend) backend->close_window();
        //stopUi();
        if (world) {
            freeNodes();
            world = nullptr;
        }
        is_down.store(true);
    }

/****************************************************************
                        UI LOOP

****************************************************************/

    void startUi() {
        if (!ui_is_running.load()) {
            ui_is_running.store(true);
            setRun();
            ui_thread = std::thread(&LV2Host::run_ui_loop, this);
            if (!backend->lv2_ui_uri()) {
                while (!shutdown_requestet.load())
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
    }

    void setRun() override {
        run.store(true, std::memory_order_release); 
    }

    bool getRun() override {
        return run.load(); 
    }

    // unique name of this instance (the JACK client or graph node name)
    std::string getInstanceName() const override {
        return engine ? engine->instance_name() : std::string();
    }

    bool isDown() override {
        return is_down.load(); 
    }

    void run_ui_loop() {
        while (run.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(16)); // ~60 FPS
            runUi();
        }
    }

    void stopUi() {
        if (!ui_is_running.exchange(false)) return;
        if (ui_thread.joinable() && std::this_thread::get_id() != ui_thread.get_id()) {
                ui_thread.join();
            }
    }

    void runUi() override {
        if (run.load()) {
            if (shutdown_requestet.load()) {
                //fprintf(stderr, "Exit\n");
                shutdown.store(true, std::memory_order_release);
                run.store(false, std::memory_order_release);
                close_ui.store(true, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                closeHost();
                return;
            }
            // run the host window
            backend->poll_events();
            midi_learn.poll([this](uint32_t port, float v) { set_control(port, v); });
            send_changed_params();
            backend->pump_params();

            if (ui_dirty.exchange(false)) send_control_outputs();
            if (ui_needs_initial_update.exchange(false))
                send_initial_ui_values();
            if (ui_needs_control_update.exchange(false))
                send_control_values();

            for (auto& p : ports) {
                if (!p.is_atom || p.is_input) continue;

                auto* rb = p.atom_state->dsp_to_ui;
                while (lv2_ringbuffer_read_space(rb) >= sizeof(LV2_Atom)) {
                    LV2_Atom hdr;
                    lv2_ringbuffer_peek(rb, (char*)&hdr, sizeof(LV2_Atom));
                    const uint32_t total = sizeof(LV2_Atom) + hdr.size;
                    if (lv2_ringbuffer_read_space(rb) < total) break;
                    std::vector<uint8_t> buf(total);
                    lv2_ringbuffer_read(rb, (char*)buf.data(), total);
                    handle_atom((LV2_Atom*)buf.data());
                    if (ui_desc) {
                        ui_desc->port_event(ui_handle, p.index, total,
                                urids.atom_eventTransfer, buf.data());
                    }
                }
            }
            // run plugin UI idle loop
            if (idle && idle->idle && ui_handle) {
                idle->idle(ui_handle);
            }
        }
    }

    void request_shutdown() override {
        shutdown_requestet.store(true, std::memory_order_release);
    }

/****************************************************************
            FIND - list available plugin
                   return a vector with plugin uri and name

****************************************************************/

    std::vector<InfoPair> find_plugin_matches(const std::string& input) {
        return ctx->registry.find_plugin_matches(input);
    }

/****************************************************************
            Preset - find available presets for plugin
                     return a list with preset uri and name
****************************************************************/

    std::vector<InfoPair> get_presets(const char* pluginUri) {
        return ctx->registry.get_presets(pluginUri);
    }

    PluginInfo get_plugin_info(const char* pluginUri) {
        return ctx->registry.get_plugin_info(pluginUri);
    }

/****************************************************************
        IHostUiBridge - Interface from host to UI

****************************************************************/

    void list_controls() const override {
        for (const auto& p : ports) {
            if (p.is_control) {
                printf("[%d] %s = %f\n",
                    p.index,
                    p.symbol ? p.symbol : "?",
                    p.control);
            }
        }
    }

    const std::vector<Port>& get_ports() const override {
        return ports;
    }

    const std::vector<PortGroup>& get_groups()  const override {
        return groups;
    }

    const std::vector<EnumPair>& get_enum_pair(uint32_t index) const override {
        return ports[index].enumdict;
    }

    void patch_set(const std::string& uri, float value) override {
        patch_set_value(uri, value);
    }

    void patch_set(const std::string& uri, int value) override {
        patch_set_value(uri, value);
    }

    void patch_set(const std::string& uri, bool value) override {
        patch_set_value(uri, value);
    }

    void patch_set(const std::string& uri, const char* value) override {
        patch_set_value(uri, value);
    }

    void patch_set(const std::string& uri, std::string value) override {
        patch_set_value(uri, value);
    }

    void patch_get(const std::string& uri) override {
        send_patch_get(uri);
    }

    uint32_t meter_count() const override {
        uint32_t count = 0;
        for (const auto& p : ports)
            if (p.is_control && !p.is_input)
                count++;
        return count;
    }

    uint32_t get_meter_port_index(uint32_t index) const override {
        uint32_t count = 0;
        for (const auto& p : ports) {
            if (p.is_control && !p.is_input) {
                if (index == count) return p.index;
                count++;
            }
        }
        return count;
    }

    const char* meter_name(uint32_t index) const override {
        uint32_t current = 0;
        for (const auto& p : ports) {
            if (p.is_control && !p.is_input) {
                if (current == index) return p.symbol ? p.symbol : "?";
                current++;
            }
        }
        return "?";
    }

    float get_meter(uint32_t index) const override {
        uint32_t current = 0;
        for (const auto& p : ports) {
            if (p.is_control && !p.is_input) {
                if (current == index) {
                    float min = p.fmin;
                    float max = p.fmax;
                    if (max <= min) return 0.0f;
                    float norm = (p.control - min) / (max - min);
                    return std::clamp(norm, 0.0f, 1.0f);
                }
                current++;
            }
        }
        return 0.0f;
    }

    uint32_t control_port_count() const override {
        uint32_t count = 0;
        for (const auto& p : ports)
            if (p.is_control && p.is_input)
                count++;
        return count;
    }

    uint32_t get_control_port_index(uint32_t index) const override {
        uint32_t count = 0;
        for (const auto& p : ports) {
            if (p.is_control && p.is_input) {
                if (index == count) return p.index;
                count++;
            }
        }
        return count;
    }

    void set_control(uint32_t index, float value) override {
        for (auto& p : ports) {
            if (p.index == (size_t)index && p.is_control) {
                p.control = value;
                ui_needs_control_update.store(true);
                ui_dirty.store(true);
                return;
            }
            if (p.index == (size_t)index && p.is_param()) {
                // a patch:Set to the plugin, the GUI hears of it in runUi()
                if (p.dt == tp_toggle)   patch_set_value(p.uri, value > 0.5f);
                else if (p.dt == tp_int) patch_set_value(p.uri, (int)std::lround(value));
                else                     patch_set_value(p.uri, value);
                std::lock_guard<std::mutex> l(patch_mtx);
                if (std::find(patch_changed.begin(), patch_changed.end(), index) == patch_changed.end())
                    patch_changed.push_back(index);
                return;
            }
        }
    }

    float get_control(uint32_t index) const override {
        for (const auto& p : ports) {
            if (p.index == (size_t)index && (p.is_control || p.is_param()))
                return p.control;
        }

        return 0.0f;
    }

    float get_control_min(uint32_t index) const override {
        for (const auto& p : ports) {
            if (p.index == (size_t)index && p.is_control)
                return p.fmin;
        }

        return 0.0f;
    }

    float get_control_max(uint32_t index) const override {
        for (const auto& p : ports) {
            if (p.index == (size_t)index && p.is_control)
                return p.fmax;
        }

        return 0.0f;
    }

    void send_atom_to_plugin(uint32_t port, uint32_t size,
                            uint32_t /*type*/,const void* data) override {

        auto& p = ports[port];
        if (!p.is_atom || !p.atom_state) return;
        std::lock_guard<std::mutex> l(ui_ring_mtx);
        if (lv2_ringbuffer_write_space(p.atom_state->ui_to_dsp) >= size) {
            lv2_ringbuffer_write(p.atom_state->ui_to_dsp, (const char*)data, size);
        }
    }

    const char* port_name(uint32_t port) const override {
        return ports[port].symbol;
    }

    bool port_is_input(uint32_t port) const override {
        return ports[port].is_input;
    }

    bool port_is_control(uint32_t port) const override {
        return ports[port].is_control;
    }

    void set_resource(void* res) override {
        hres = res;
    }

    void* get_resource() const override {
        return hres;
    }

    const std::vector<InfoPair> get_presets() override {
        return get_presets(plugin_uri.c_str());
    }

    void applyPreset(const std::string& uri, const std::string& label) override {
        host_worker.wait_until_idle();
        host_worker.clear_responses();
        apply_preset(uri, feat_);
        request_params();
        preset_label = label;
        if (backend) backend->set_preset_name(preset_label);
    }

    bool savePresetBundle(const std::string& preset_name) override {
        return save_preset_bundle(preset_name, feat_);
    }

    void restoreDefaults() override {
        host_worker.wait_until_idle();
        host_worker.clear_responses();
        restore_default(feat_);
        ui_needs_initial_update.store(true);
        request_params();
    }

    const std::string& getPluginName() const override {
        return plugin_name;
    }

private:

/****************************************************************
                        URIDs

****************************************************************/

    void init_urids() {
        urids.atom_eventTransfer = map_uri(this, LV2_ATOM__eventTransfer);
        urids.atom_Sequence    = map_uri(this, LV2_ATOM__Sequence);
        urids.atom_Blank       = map_uri(this, LV2_ATOM__Blank);
        urids.atom_Chunk       = map_uri(this, LV2_ATOM__Chunk);
        urids.atom_Object      = map_uri(this, LV2_ATOM__Object);
        urids.atom_Float       = map_uri(this, LV2_ATOM__Float);
        urids.atom_Int         = map_uri(this, LV2_ATOM__Int);
        urids.atom_Double      = map_uri(this, LV2_ATOM__Double);
        urids.atom_Bool        = map_uri(this, LV2_ATOM__Bool);
        urids.midi_Event       = map_uri(this, LV2_MIDI__MidiEvent);
        urids.buf_maxBlock     = map_uri(this, LV2_BUF_SIZE__maxBlockLength);
        urids.atom_Path        = map_uri(this, LV2_ATOM__Path);
        urids.atom_String      = map_uri(this, LV2_ATOM__String);

        urids.patch_Get        = map_uri(this, LV2_PATCH__Get);
        urids.patch_Set        = map_uri(this, LV2_PATCH__Set);
        urids.patch_property   = map_uri(this, LV2_PATCH__property);
        urids.patch_value      = map_uri(this, LV2_PATCH__value);
        urids.atom_URID        = map_uri(this, LV2_ATOM__URID);
        urids.param_sampleRate = map_uri(this, LV2_PARAMETERS__sampleRate);
    }

    static LV2_URID map_uri(LV2_URID_Map_Handle h, const char* uri) {
        auto* self = static_cast<LV2Host*>(h);
        auto it = self->urid_map.find(uri);
        if (it != self->urid_map.end())
            return it->second;

        LV2_URID id = self->urid_map.size() + 1;
        self->urid_map[uri] = id;
        self->urid_unmap[id]  = uri;
        return id;
    }

    static const char* unmap_uri(LV2_URID_Unmap_Handle h, LV2_URID urid) {
        auto* self = static_cast<LV2Host*>(h);

        auto it = self->urid_unmap.find(urid);
        if (it == self->urid_unmap.end())
            return nullptr;

        return it->second.c_str();
    }

    std::unordered_map<std::string, LV2_URID> urid_map;
    std::unordered_map<LV2_URID, std::string> urid_unmap;

    LV2_URID_Map um;
    LV2_URID_Unmap unm;

/****************************************************************
                        FEATURES

****************************************************************/

    static char* make_path_func(LV2_State_Make_Path_Handle, const char* path) {
        return strdup(path); // this is just a stub, 
    }

    static char* abstract_path_func(LV2_State_Map_Path_Handle, const char* abstract_path) {
        return strdup(abstract_path); // this is just a stub, 
    }

    static char* absolute_path_func(LV2_State_Map_Path_Handle, const char* abstract_path) {
        return strdup(abstract_path); // this is just a stub, 
    }

    static void free_path_func(LV2_State_Free_Path_Handle, char* path) {
        free(path);
    }

    LV2_State_Map_Path map_path;
    LV2_State_Make_Path make_path;
    LV2_State_Free_Path free_path;

    struct {
        LV2_Feature um_f;
        LV2_Feature unm_f;

        LV2_Feature map_path_feature;
        LV2_Feature make_path_feature;
        LV2_Feature free_path_feature;
        LV2_Feature bbl_feature;

        LV2_Extension_Data_Feature data_access;
        LV2_Feature data_access_feature;
    } features;

    void init_features() {
        um.handle = this;
        um.map = map_uri;
        unm.handle = this;
        unm.unmap = unmap_uri;

        map_path.handle      = this;
        map_path.abstract_path = abstract_path_func;
        map_path.absolute_path = absolute_path_func;
        make_path.handle = this;
        make_path.path   = make_path_func;
        free_path.handle = this;
        free_path.free_path = free_path_func;
        
        features.bbl_feature.URI  = LV2_BUF_SIZE__boundedBlockLength;
        features.bbl_feature.data = NULL;

        features.um_f.URI = LV2_URID__map;
        features.um_f.data = &um;

        features.unm_f.URI = LV2_URID__unmap;
        features.unm_f.data = &unm;

        features.map_path_feature.URI = LV2_STATE__mapPath;
        features.map_path_feature.data = &map_path;

        features.make_path_feature.URI = LV2_STATE__makePath;
        features.make_path_feature.data = &make_path;

        features.free_path_feature.URI = LV2_STATE__freePath;
        features.free_path_feature.data = &free_path;

        host_worker.schedule.handle = &host_worker;
        host_worker.schedule.schedule_work = host_worker.host_schedule_work;
        host_worker.feature.URI  = LV2_WORKER__schedule;
        host_worker.feature.data = &host_worker.schedule;

        features.data_access.data_access = data_access_cb;
        features.data_access_feature.URI  = LV2_DATA_ACCESS_URI;
        features.data_access_feature.data = &features.data_access;
    }

    const LV2_Feature* feat_[4] = {
        &features.um_f,
        &features.unm_f,
       // &features.map_path_feature,
       // &features.make_path_feature,
       // &features.free_path_feature,
        &host_worker.feature,
        nullptr
    };

/****************************************************************
        LILV - init world and check if plugin is supported

****************************************************************/

    bool feature_is_supported(const char* uri, const LV2_Feature*const* f) {
        for (; *f; ++f)
            if (!strcmp(uri, (*f)->URI)) return true;
        return false;
    }

    bool check_resize_port_requirements(const LilvPlugin* plugin) {
        uint32_t n = lilv_plugin_get_num_ports(plugin);
        LilvNode* min_size =
            lilv_new_uri(world, LV2_RESIZE_PORT__minimumSize);
        bool ok = true;

        for (uint32_t i = 0; i < n; ++i) {
            const LilvPort* port = lilv_plugin_get_port_by_index(plugin, i);
            if (!lilv_port_is_a(plugin, port, atom_class)) continue;
            LilvNodes* sizes = lilv_port_get_value(plugin, port, min_size);
            if (!sizes || lilv_nodes_size(sizes) == 0) continue;
            const LilvNode* n = lilv_nodes_get_first(sizes);
            uint32_t required = lilv_node_as_int(n);

            //fprintf(stderr, "Atom port %s requires minimumSize = %u\n",
            //    lilv_node_as_string(lilv_port_get_symbol(plugin, port)),required);

            if (required > required_atom_size) {
                required_atom_size = required;
                //ok = false; // in case we don't want support resize
            }
            lilv_nodes_free(sizes);
        }
        lilv_node_free(min_size);
        return ok;
    }

    bool checkFeatures(const LilvPlugin* plugin, const LV2_Feature*const* feat) {
        LilvNodes* requests = lilv_plugin_get_required_features(plugin);
        LILV_FOREACH(nodes, f, requests) {
            const char* uri = lilv_node_as_uri(lilv_nodes_get(requests, f));
            if (!feature_is_supported(uri, feat)) {
                //fprintf(stderr, "Plugin %s \n", lilv_node_as_string(lilv_plugin_get_uri(plugin)));
                fprintf(stderr, "Feature %s is not supported\n", uri);
                lilv_nodes_free(requests);
                return false;
            }
        }
        lilv_nodes_free(requests);
        return true;
    }

    bool init_lilv() {

        plugin = lilv_plugins_get_by_uri(plugs, lilv_new_uri(world, plugin_uri.c_str()));
        if (!plugin) return false;
        plugin_name = "lv2-x11-host";
        const LilvNode* nd = nullptr;
        nd = lilv_plugin_get_name(plugin);
        plugin_name = lilv_node_as_string(nd);

        audio_class     = lilv_new_uri(world, LV2_CORE__AudioPort);
        control_class   = lilv_new_uri(world, LV2_CORE__ControlPort);
        atom_class      = lilv_new_uri(world, LV2_ATOM__AtomPort);
        input_class     = lilv_new_uri(world, LV2_CORE__InputPort);
        x11_class       = lilv_new_uri(world, LV2_UI__X11UI);
        internal_class  = lilv_new_uri(world, LV2_UI__INTERNAL);
        rsz_minimumSize = lilv_new_uri (world, LV2_RESIZE_PORT__minimumSize);
        init_urids();
        init_features();
        lilv_is_inited.store(true);
        if (!check_resize_port_requirements(plugin)) {
            fprintf(stderr,"%s requires resize-port support – not supported\n", plugin_name.data());
            return false;
        }

        return true;
    }

    void freeNodes() {
        if (!lilv_is_inited.load()) return;
        lilv_node_free (audio_class);
        lilv_node_free (control_class);
        lilv_node_free (atom_class);
        lilv_node_free (input_class);
        lilv_node_free (x11_class);
        lilv_node_free (internal_class);
        lilv_node_free (rsz_minimumSize);
    }

/****************************************************************
        IDspEngine - setup audio/midi back-end

****************************************************************/

    static void process_wrapper(uint32_t nframes,void* userdata) {
        auto* self = static_cast<LV2Host*>(userdata);
        self->process(nframes);
    }

    bool init_engine() {
        if (!engine->open(plugin_name)) return false;

        max_block_length = std::max(engine->buffer_size(), MAX_BLOCK_LENGTH);
        engine->set_process_callback(&LV2Host::process_wrapper,this);
        return true;
    }

/****************************************************************
                PORTS - init plugin ports

****************************************************************/

    bool init_ports() {
        hports.init(world, plugin, engine.get(), required_atom_size, audio_class,
                    control_class, atom_class, input_class, urids);

        bool ok = hports.init_ports(ports, groups);
        // the port that reports the latency of the plugin (designation or the
        // old reportsLatency property)
        latency_port = -1;
        latency_reported = 0;
        if (ok && plugin) {
            uint32_t li = lilv_plugin_get_latency_port_index(plugin);
            for (size_t i = 0; li != UINT32_MAX && i < ports.size(); ++i)
                if (ports[i].index == li && ports[i].is_control && !ports[i].is_input)
                    latency_port = (int)i;
        }
        return ok;
    }

/****************************************************************
                DSP - init plugin instance

****************************************************************/

    bool init_instance() {

        LV2_Options_Option options[] = {
            {LV2_OPTIONS_INSTANCE, 0, urids.buf_maxBlock,
                sizeof(uint32_t), urids.atom_Int, &max_block_length},
            { LV2_OPTIONS_INSTANCE, 0, 0, 0, 0, nullptr }
        };

        LV2_Feature opt_f { LV2_OPTIONS__options, options };

        LV2_Feature* feats[] = { &features.um_f, &features.unm_f, &opt_f,
                            &features.bbl_feature, &host_worker.feature, nullptr };

        if (!checkFeatures(plugin, feats)) return false;
        // instantiate the plugin dsp instance 
        instance = lilv_plugin_instantiate(plugin, engine->sample_rate(), feats);
        if (!instance) return false;
        // The same for the library of the plugin: lilv closes it with the last
        // instance, keep it loaded.
        if (const LilvNode* lib = lilv_plugin_get_library_uri(plugin)) {
            char* path = lilv_node_get_path(lib, nullptr);
            if (path) {
                dlopen(path, RTLD_LAZY | RTLD_NODELETE);
                free(path);
            }
        }
        // check if plugin require a worker thread 
        const LV2_Worker_Interface* iface = (const LV2_Worker_Interface*)
            lilv_instance_get_extension_data( instance, LV2_WORKER__interface);
        // start worker when plugin wants it
        if (iface) {
            host_worker.iface = iface;
            host_worker.dsp_handle = lilv_instance_get_handle(instance);
            host_worker.requests  = lv2_ringbuffer_create(8192);
            host_worker.responses = lv2_ringbuffer_create(8192);
            host_worker.running.store(true);
            ctx->register_worker(&host_worker);
        }
        // connect control and atom ports
        for (auto& p : ports) {
            if (p.is_audio) continue;
            if (p.is_control)
                lilv_instance_connect_port(instance, p.index, &p.control);
            if (p.is_atom)
                lilv_instance_connect_port(instance, p.index, p.atom);
        }
        lilv_instance_activate(instance);
        return true;
    }

/****************************************************************
            PROCESS - run the audio/midi process
                      deliver and read atom ports

****************************************************************/

#if defined (DEBUG)
#include "LV2HostDebug.hpp"
#endif

    int process(uint32_t nframes) {
        if (shutdown.load()) return 0;
        midi_learn.read(ctrl_in, nframes);
        for (Port& p : ports) {
            // connect all audio ports
            if (p.is_audio) {
                auto* ap = dynamic_cast<IAudioPort*>(p.engine_port.get());
                void* buf = ap->audio_buffer(nframes);
                lilv_instance_connect_port(instance, p.index, buf);
            }
            // prepare atom output buffers for plugin write  
            if (p.is_atom && !p.is_input) {
                p.atom->atom.type = 0;
                p.atom->atom.size = p.atom_buf_size - sizeof(LV2_Atom);
            }
            // handle atom input ports
            if (p.is_atom && p.is_input) {
                p.atom->atom.type = urids.atom_Sequence;
                p.atom->atom.size = sizeof(LV2_Atom_Sequence_Body);
                p.atom->body.unit = 0;
                p.atom->body.pad = 0;
                // handle midi input
                if (p.is_midi) {
                    IMidiPort* mp = dynamic_cast<IMidiPort*>(p.engine_port.get());
                    IMidiBuffer* mb = mp->midi_buffer(nframes);
                    uint32_t event_count = mb->event_count();
                    lv2_atom_sequence_clear(p.atom);
                    p.atom->atom.type = urids.atom_Sequence;
                    p.atom->atom.size = sizeof(LV2_Atom_Sequence_Body);
                    for (uint32_t i = 0; i < event_count; ++i) {
                        DspMidiEvent ev;
                        mb->get_event(i, ev);
                        if (midi_learn.midi(ev.data, ev.size)) continue;   // ours, not the plugin's
                        uint8_t evbuf[sizeof(LV2_Atom_Event) + required_atom_size];
                        LV2_Atom_Event* aev = (LV2_Atom_Event*)evbuf;
                        aev->time.frames = ev.frame;
                        aev->body.type  = urids.midi_Event;
                        aev->body.size  = ev.size;
                        memcpy(LV2_ATOM_BODY(&aev->body), ev.data, ev.size);
                        lv2_atom_sequence_append_event(p.atom, p.atom_buf_size, aev);
                        #if defined(DEBUG)
                        dump_atom_event(aev, "midi input");
                        #endif
                    }
                }
                // handle atom messages from GUI to dsp
                auto* rb = p.atom_state->ui_to_dsp;
                while (lv2_ringbuffer_read_space(rb) >= sizeof(LV2_Atom)) {
                    LV2_Atom atom;
                    if (lv2_ringbuffer_peek(rb, (char*)&atom, sizeof(LV2_Atom)) != sizeof(LV2_Atom)) break;
                    if (atom.size > required_atom_size) break;
                    const uint32_t total = sizeof(LV2_Atom) + atom.size;
                    if (lv2_ringbuffer_read_space(rb) < total) break;

                    LV2_Atom inner_atom;
                    if (lv2_ringbuffer_read(rb, (char*)&inner_atom, sizeof(LV2_Atom)) != sizeof(LV2_Atom)) break;
                    if (inner_atom.size > required_atom_size) break;
                    if (lv2_ringbuffer_read_space(rb) < inner_atom.size) break;

                    LV2_Atom_Event* ev = (LV2_Atom_Event*)p.atom_state->ui_to_dsp_event.data();
                    ev->time.frames = 0;
                    ev->body.type = inner_atom.type;
                    ev->body.size = inner_atom.size;

                    if (lv2_ringbuffer_read(rb, (char*)LV2_ATOM_BODY(&ev->body), inner_atom.size) != inner_atom.size) break;
                    if (!lv2_atom_sequence_append_event(p.atom, p.atom_buf_size, ev)) break;

                    #if defined(DEBUG)
                    dump_atom_event(ev, "UI => DSP");
                    #endif
                }
            }
        }
        // run the plugin
        lilv_instance_run(instance, nframes);
        // the plugin reports its latency in a control output port
        if (latency_port >= 0) {
            float lv = ports[latency_port].control;
            uint32_t ls = (lv > 0.0f && lv < 1.0e7f) ? (uint32_t)(lv + 0.5f) : 0;
            if (ls != latency_reported) {
                latency_reported = ls;
                engine->set_latency(ls);
            }
        }
        // deliver worker response (work done)
        if (host_worker.iface ) host_worker.deliver_worker_responses();
        // handle atom output ports (dsp to GUI)
        for (Port& p : ports) {
            // send control output port values to the UI
            if (p.is_control && !p.is_input) ui_dirty.store(true);
            // reset atom input port buffer after dsp have read it
            if (p.is_atom && p.is_input) p.atom->atom.size = 0;
            // handle atom messages from dsp to UI (using a ringbuffer)
            if (p.is_atom && !p.is_input) {
                // a midi output starts empty in every cycle (clearing it for
                // every event would keep only the last one)
                if (p.is_midi) {
                    if (IMidiPort* mp = dynamic_cast<IMidiPort*>(p.engine_port.get()))
                        mp->midi_buffer(nframes)->clear();
                }
                LV2_Atom_Sequence* seq = p.atom;
                LV2_ATOM_SEQUENCE_FOREACH(seq, ev) {
                    if (ev->body.size == 0)break;
                    if (p.atom->atom.type == 0) break;
                    #if defined(DEBUG)
                    dump_atom_event(ev, "DSP => UI", true);
                    #endif
                    const uint32_t total = sizeof(LV2_Atom) + ev->body.size;
                    if (lv2_ringbuffer_write_space(p.atom_state->dsp_to_ui) >= total) {
                        lv2_ringbuffer_write(p.atom_state->dsp_to_ui, (const char*)&ev->body, total);
                    }
                    // forward midi output to IMidiPort
                    if (ev->body.type == urids.midi_Event && p.is_midi) {
                        const uint8_t* midi = (const uint8_t*)LV2_ATOM_BODY(&ev->body);
                        const uint32_t size = ev->body.size;
                        const uint32_t frame = ev->time.frames;

                        IMidiPort* mp = dynamic_cast<IMidiPort*>(p.engine_port.get());
                        if (!mp) continue;
                        mp->midi_buffer(nframes)->write_event(frame, midi, size);
                        
                    }
                }
                p.atom->atom.type = 0;
                p.atom->atom.size = required_atom_size;
            }
        }
        return 0;
    }

/****************************************************************
                INTERNAL UI - Atom parameter Helper functions 

****************************************************************/

    template<typename T>
    LV2_Atom* forge_patch_set(uint8_t* buf, size_t cap, const std::string& uri, const T& value) {
        LV2_Atom_Forge forge;
        lv2_atom_forge_init(&forge, &um);
        lv2_atom_forge_set_buffer(&forge, buf, cap);
        LV2_Atom_Forge_Frame frame;
        LV2_Atom* msg = (LV2_Atom*)lv2_atom_forge_object(&forge, &frame, 0, urids.patch_Set);
        lv2_atom_forge_key(&forge, urids.patch_property);
        lv2_atom_forge_urid(&forge, um.map(um.handle, uri.c_str()));
        lv2_atom_forge_key(&forge, urids.patch_value);

        if constexpr (std::is_same_v<T, float>) {
            lv2_atom_forge_float(&forge, value);
        } else if constexpr (std::is_same_v<T, int>) {
            lv2_atom_forge_int(&forge, value);
        } else if constexpr (std::is_same_v<T, bool>) {
            lv2_atom_forge_bool(&forge, value);
        } else if constexpr (std::is_same_v<T, std::string>) {
            lv2_atom_forge_path(&forge, value.c_str(), value.size());
        } else if constexpr (std::is_same_v<T, const char*>) {
            lv2_atom_forge_path(&forge, value, strlen(value));
        }

        lv2_atom_forge_pop(&forge, &frame);
        return msg;
    }

    // remember the value of a numeric parameter which passes by
    void note_patch(const LV2_Atom* atom) {
        if (atom->type != urids.atom_Object) return;
        const LV2_Atom_Object* obj = (const LV2_Atom_Object*)atom;
        if (obj->body.otype != urids.patch_Set) return;
        const LV2_Atom* property = nullptr;
        const LV2_Atom* value = nullptr;
        lv2_atom_object_get(obj, urids.patch_property, &property, urids.patch_value, &value, 0);
        if (!property || !value || property->type != urids.atom_URID) return;
        float v;
        if (value->type == urids.atom_Float)     v = ((const LV2_Atom_Float*)value)->body;
        else if (value->type == urids.atom_Int)  v = (float)((const LV2_Atom_Int*)value)->body;
        else if (value->type == urids.atom_Bool) v = ((const LV2_Atom_Bool*)value)->body ? 1.0f : 0.0f;
        else return;
        const char* uri = unmap_uri(this, ((const LV2_Atom_URID*)property)->body);
        if (!uri) return;
        for (Port& p : ports)
            if (p.is_param() && p.uri == uri) p.control = v;
    }

    // parameters changed by the list or MIDI: the GUI doesn't know yet,
    // thread of the host
    void send_changed_params() {
        std::vector<uint32_t> changed;
        {
            std::lock_guard<std::mutex> l(patch_mtx);
            changed.swap(patch_changed);
        }
        if (changed.empty()) return;
        int notify = -1;
        for (const Port& p : ports)
            if (p.is_atom && !p.is_input && !p.is_midi) { notify = (int)p.index; break; }
        for (uint32_t i : changed) {
            const Port& p = ports[i];
            const float v = p.control;
            uint8_t buf[512];
            LV2_Atom* msg;
            if (p.dt == tp_toggle) {
                msg = forge_patch_set(buf, sizeof(buf), p.uri, v > 0.5f);
                if (backend) backend->patch_set(p.uri, v > 0.5f);
            } else if (p.dt == tp_int) {
                msg = forge_patch_set(buf, sizeof(buf), p.uri, (int)std::lround(v));
                if (backend) backend->patch_set(p.uri, (int)std::lround(v));
            } else {
                msg = forge_patch_set(buf, sizeof(buf), p.uri, v);
                if (backend) backend->patch_set(p.uri, v);
            }
            if (ui_desc && ui_handle && notify >= 0)
                ui_desc->port_event(ui_handle, notify, lv2_atom_total_size(msg),
                                    urids.atom_eventTransfer, msg);
        }
    }

    // ask the plugin for the values of its parameters
    void request_params() {
        for (const Port& p : ports)
            if (p.is_param()) { send_patch_get(""); return; }
    }

    template<typename T>
    void patch_set_value(const std::string& uri, const T& value) {
        int patch_atom_in = -1;
        for (size_t i = 0; i < ports.size(); ++i) {
            if (ports[i].is_atom && ports[i].is_input) {
                patch_atom_in = i;
                break;
            }
        }
        if (patch_atom_in < 0) return;
        Port& atom = ports[patch_atom_in];
        AtomState* st = atom.atom_state;
        if (!st) return;

        uint8_t obj_buf[512];
        LV2_Atom* msg = forge_patch_set(obj_buf, sizeof(obj_buf), uri, value);
        note_patch(msg);

        size_t size = lv2_atom_total_size(msg);
        std::lock_guard<std::mutex> l(ui_ring_mtx);
        if (lv2_ringbuffer_write_space(atom.atom_state->ui_to_dsp) >= size) {
            lv2_ringbuffer_write(atom.atom_state->ui_to_dsp, (const char*)msg, size);
        }
    }

    void send_patch_get(const std::string& uri) {
        int patch_atom_in = -1;
        for (size_t i = 0; i < ports.size(); ++i) {
            if (ports[i].is_atom && ports[i].is_input) {
                patch_atom_in = i;
                break;
            }
        }
        if (patch_atom_in < 0) return;
        Port& atom = ports[patch_atom_in];
        AtomState* st = atom.atom_state;
        if (!st) return;

        uint8_t obj_buf[128];
        LV2_Atom_Forge forge;
        lv2_atom_forge_init(&forge, &um);
        lv2_atom_forge_set_buffer(&forge, obj_buf, sizeof(obj_buf));
        LV2_Atom_Forge_Frame frame;
        LV2_Atom* msg = (LV2_Atom*)lv2_atom_forge_object(&forge, &frame, 0, urids.patch_Get);

        if (!uri.empty()) {
            lv2_atom_forge_key(&forge, urids.patch_property);
            lv2_atom_forge_urid(&forge, um.map(um.handle, uri.c_str()));
        }
        lv2_atom_forge_pop(&forge, &frame);

        size_t size = lv2_atom_total_size(msg);
        std::lock_guard<std::mutex> l(ui_ring_mtx);
        if (lv2_ringbuffer_write_space(atom.atom_state->ui_to_dsp) >= size) {
            lv2_ringbuffer_write(atom.atom_state->ui_to_dsp, (const char*)msg, size);
        }
    }

    void handle_atom(const LV2_Atom* atom) {
        note_patch(atom);
        if (!backend) return;
        if (atom->type != urids.atom_Object) return;
        const LV2_Atom_Object* obj = (const LV2_Atom_Object*)atom;
        if (obj->body.otype != urids.patch_Set) return;
        const LV2_Atom* property = nullptr;
        const LV2_Atom* value = nullptr;
        lv2_atom_object_get(obj, urids.patch_property, &property,
                                    urids.patch_value, &value, 0);

        if (!property || !value) return;
        if (property->type != urids.atom_URID) return;
        LV2_URID prop = ((LV2_Atom_URID*)property)->body;
        const char* uri = unmap_uri(this, prop);

        if (value->type == urids.atom_Float) {
            float v = ((LV2_Atom_Float*)value)->body;
            backend->patch_set(uri, v);
        } else if (value->type == urids.atom_Int) {
            int v = ((LV2_Atom_Int*)value)->body;
            backend->patch_set(uri, v);
        } else if (value->type == urids.atom_Bool) {
            bool v = ((LV2_Atom_Bool*)value)->body;
            backend->patch_set(uri, v);
        } else if (value->type == urids.atom_Path) {
            const char* path = (const char*)(value + 1);
            backend->patch_set(uri, path);
        }
    }

/****************************************************************
                UI - Helper functions 

****************************************************************/

    static void ui_write(LV2UI_Controller c, uint32_t port,
                uint32_t size, uint32_t /*type*/, const void* buf) {

        auto* self = static_cast<LV2Host*>(c);
        auto& p = self->ports[port];

        if (p.is_control && size == sizeof(float)) {
            p.control = *(const float*)buf;
            #if defined(DEBUG)
            fprintf(stderr, "ui_write %i %s -> %f\n", p.index, p.symbol ? p.symbol : "?", p.control);
            #endif
            return;
        }

        if (p.is_atom) {
            if (size >= sizeof(LV2_Atom)) self->note_patch((const LV2_Atom*)buf);
            std::lock_guard<std::mutex> l(self->ui_ring_mtx);
            if (lv2_ringbuffer_write_space(p.atom_state->ui_to_dsp) >= size) {
                lv2_ringbuffer_write(p.atom_state->ui_to_dsp, (const char*)buf, size);
            }
        }
    }

    static uint32_t ui_port_map(LV2UI_Feature_Handle h, const char* uri) {
        auto* self = static_cast<LV2Host*>(h);
        for (auto& p : self->ports)
            if (p.uri == uri) return p.index;
        return LV2UI_INVALID_PORT_INDEX;
    }

    static int ui_resize(LV2UI_Feature_Handle h, int w, int hgt) {
        auto* self = static_cast<LV2Host*>(h);
        self->backend->resize(w, hgt);
        return 0;
    }

    void load_defaults() {
        for (auto& p : ports)
            if (p.is_control && p.is_input) {
                p.control = p.defvalue;
            }
    }

    void send_initial_ui_values() {
        if (!ui_handle) return;
        for (auto& p : ports)
            if (p.is_control && p.is_input) {
                p.control = p.defvalue;
                ui_desc->port_event(
                    ui_handle, p.index, sizeof(float), 0, &p.defvalue);
            }
    }

    void send_control_values() {
        if (!ui_handle) {                   // the internal UI has no LV2 UI instance
            for (auto& p : ports)
                if (p.is_control && p.is_input) backend->control_set(p.index, p.control);
            return;
        }
        for (auto& p : ports)
            if (p.is_control && p.is_input) {
                ui_desc->port_event(
                    ui_handle, p.index, sizeof(float), 0, &p.control);
            }
    }

    void send_control_outputs() {
        //if (!ui_handle) return;
        for (auto& p : ports)
            if (p.is_control && !p.is_input) {
                if (ui_handle) {
                    ui_desc->port_event(
                        ui_handle, p.index, sizeof(float), 0, &p.control);
                }/* else if (backend) {
                    backend->control_set(p.index, p.control);
                }*/
            }
    }

    void destroy_ui() {
        if (!ui_handle) return;
        if (ui_desc && ui_handle) {
            ui_desc->cleanup(ui_handle);
            ui_handle = nullptr;
        }
    }

    static unsigned int host_ui_supported(const char* ui_type, const char* host_type) {
        if (!ui_type || !host_type) return 0;
        return strcmp(ui_type, host_type) == 0;
    }

    bool is_bridge_ui(const LilvUI* ui) {
        if (!ui) return false;
        char* bundle = lilv_node_get_path(lilv_ui_get_bundle_uri(ui), nullptr);
        bool is_bridge = false;
        if (bundle) {
            if (strstr(bundle, "lv2-gtk2-ui-bridge") || strstr(bundle, "lv2-gtk-ui-bridge")) {
                is_bridge = true;
            }
            free(bundle);
        }
        return is_bridge;
    }

    void select_backend_for_plugin() {
        //backend.reset();
        const LilvUIs* uis = lilv_plugin_get_uis(plugin);
        for (auto& b : available_backends) {
            if (!b->lv2_ui_uri()) continue;
            if (!uis) continue;
            LilvNode* backend_uri = lilv_new_uri(world, b->lv2_ui_uri());
            LILV_FOREACH(uis, i, uis) {
                const LilvUI* cand = lilv_uis_get(uis, i);
                if (is_bridge_ui(cand)) continue;
                const LilvNode* ui_type = nullptr;
                if (lilv_ui_is_supported(cand, host_ui_supported,
                                         backend_uri, &ui_type)) {
                    backend = b;
                    backend->attach_bridge(this);
                    backend->set_close_callback([this]() {request_shutdown();});
                    lilv_node_free(backend_uri);
                    return;
                }
            }
            lilv_node_free(backend_uri);
        }
        if (!available_backends.empty()) {
            backend = available_backends.front();
            backend->attach_bridge(this);
            backend->set_close_callback([this]() {request_shutdown();});
        }
    }

    static const void* data_access_cb(const char* uri) {
        extern LV2Host* current_host;
        if (!current_host || !current_host->instance) return nullptr;
        return lilv_instance_get_extension_data(
            current_host->instance, uri);
    }

/****************************************************************
            UI -init the UI (Host and Plugin)

****************************************************************/

    bool init_ui() {
        if (backend && !backend->lv2_ui_uri()) { // non gui mode
            if (!ui_needs_control_update.load()) load_defaults();
            return true;
        }
        // Find supported LV2 UI
        const LilvUIs* uis = lilv_plugin_get_uis(plugin);
        const LilvUI* ui = nullptr;
        const LilvNode* ui_type = nullptr;
        char* gui_uri = nullptr;

        // get supported ui type from backend
        LilvNode* backend_uri = lilv_new_uri(world, backend->lv2_ui_uri());
        // check if backend support plugin ui
        LILV_FOREACH(uis, i, uis) {
            const LilvUI* cand = lilv_uis_get(uis, i);
            if (is_bridge_ui(cand)) continue;
            if (lilv_ui_is_supported(cand, host_ui_supported, backend_uri, &ui_type)) {
                ui = cand;
                gui_uri = strdup (lilv_node_as_uri (lilv_ui_get_uri(ui)));
                break;
            }
        }

        lilv_node_free(backend_uri);
        // should never happen, as we've checked that already 
        // in select_backend_for_plugin()
        if (!ui) {
            backend = available_backends.front();
            backend->attach_bridge(this);
            backend->set_close_callback([this]() {request_shutdown();});
            if (!ui_needs_control_update.load()) load_defaults();
            if (!create_backend_window()) {
                return false;
            }
            return true;
        }

        // Load UI binary
        char* so = lilv_node_get_path(lilv_ui_get_binary_uri(ui), nullptr);
        char* bundle = lilv_node_get_path(lilv_ui_get_bundle_uri(ui), nullptr);
        // The UI library is never unloaded. A GL UI (and the libraries it loads) leaves
        // data in the threads, with functions that run when the thread ends. When the
        // library is gone by then, the thread crashes.
        ui_dl = dlopen(so, RTLD_NOW | RTLD_NODELETE);
        free(so);

        if (!ui_dl) {
            fprintf(stderr, "dlopen failed\n");
            free(bundle);
            free(gui_uri);
            backend = available_backends.front();
            backend->attach_bridge(this);
            backend->set_close_callback([this]() {request_shutdown();});
            if (!ui_needs_control_update.load()) load_defaults();
            return true;
        }

        auto fn = (const LV2UI_Descriptor* (*)(uint32_t)) dlsym(ui_dl, "lv2ui_descriptor");
        const LV2UI_Descriptor* plugin_gui = nullptr;
        uint32_t index = 0;

        while (fn) {
            plugin_gui = fn(index);
            if (!plugin_gui) break;
            if (!strcmp(plugin_gui->URI, gui_uri)) break;
            ++index;
        }
        free(gui_uri);

        if (!plugin_gui) {
            free(bundle);
            backend = available_backends.front();
            backend->attach_bridge(this);
            backend->set_close_callback([this]() {request_shutdown();});
            if (!ui_needs_control_update.load()) load_defaults();
            return true;
        }
        ui_desc = plugin_gui;
        // Create backend window
        if (!create_backend_window()) {
            free(bundle);
            return false;
        }

        // LV2 instantiate
        float ui_sample_rate = (float)engine->sample_rate();

        LV2_Options_Option ui_options[] = {
            {LV2_OPTIONS_INSTANCE, 0, urids.param_sampleRate,
                sizeof(float), urids.atom_Float, &ui_sample_rate},
            { LV2_OPTIONS_INSTANCE, 0, 0, 0, 0, nullptr }
        };

        LV2_Feature ui_options_feature = {LV2_OPTIONS__options, ui_options };

        resize.handle = this;
        resize.ui_resize = ui_resize;

        LV2UI_Port_Map pm { this, ui_port_map };

        LV2_Feature pm_f { LV2_UI__portMap, &pm };
        LV2_Feature parent {
            LV2_UI__parent,
            (void*)backend->native_window()
        };
        LV2_Feature resize_f { LV2_UI__resize, &resize };

        LV2_Handle plugin_instance =
            lilv_instance_get_handle(instance);

        LV2_Feature instance_access_feature;
        instance_access_feature.URI  = LV2_INSTANCE_ACCESS_URI;
        instance_access_feature.data = plugin_instance;

        LV2_Feature* feats[] = {&parent, &resize_f, &pm_f, &ui_options_feature, &features.um_f,
             &features.unm_f, &instance_access_feature, &features.data_access_feature, nullptr};
        current_host = this;
        ui_handle = ui_desc->instantiate(ui_desc, plugin_uri.c_str(), bundle, ui_write,
                                                        this, &ui_widget, feats);
        current_host = nullptr;
        free(bundle);
        if (!ui_handle) return false;

        // Embed UI + finalize window
        backend->embed_native(ui_widget);
        std::string name = plugin_name;
        if (!preset_label.empty()) name += " - " + preset_label;
        backend->finalize_window(name.c_str());
        if (!ui_needs_control_update.load()) {
            load_defaults();
            ui_needs_initial_update.store(true);
        }

        if (ui_desc && ui_desc->extension_data) {
            const void* ext = ui_desc->extension_data(LV2_UI__idleInterface);
            idle = static_cast<const LV2UI_Idle_Interface*>(ext);
        }

        return true;
    }


/****************************************************************
        HOST DATA - private host data members

****************************************************************/

    LV2HostWorker host_worker;
    LV2HostPorts hports;
    URIDs urids;

    std::shared_ptr<LV2HostContext> ctx;
    std::string plugin_uri;
    std::string preset_uri;
    std::string preset_label;
    std::string plugin_name;
    std::string action_name;
    bool start_hidden = false;
    std::mutex ui_ring_mtx;                 // more than one thread writes to the plugin
    std::mutex patch_mtx;
    std::vector<uint32_t> patch_changed;    // parameters the GUI has to hear of
    ParamWindowFactory param_window_factory;
    MidiLearn midi_learn;
    std::unique_ptr<IDspPort> ctrl_port;    // MIDI learn of a plugin without MIDI input
    IMidiPort* ctrl_in = nullptr;
    HostActions* actions_ = &HostActions::global();
    UiGeometry start_geo;
    bool has_start_geo = false;

    LilvWorld* world = nullptr;
    const LilvPlugins* plugs =  nullptr;
    const LilvPlugin* plugin = nullptr;
    LilvInstance* instance = nullptr;
    const LV2UI_Idle_Interface* idle = nullptr;
    LilvState* default_state = nullptr;

    LilvNode *audio_class, *control_class, *atom_class,
             *input_class, *x11_class, *internal_class, *rsz_minimumSize;

    std::unique_ptr<IDspEngine> engine;
    std::vector<std::shared_ptr<IUiBackend>> available_backends;
    std::shared_ptr<IUiBackend> backend = nullptr; 

    std::vector<Port> ports;
    std::vector<PortGroup> groups;
    int latency_port = -1;                  // index into ports, -1: the plugin reports none
    uint32_t latency_reported = 0;          // last value given to the engine

    LV2UI_Resize resize;
    void* ui_dl = nullptr;
    const LV2UI_Descriptor* ui_desc = nullptr;
    LV2UI_Handle ui_handle = nullptr;
    LV2UI_Widget ui_widget = nullptr;

    //resource to share via IHostUiBridge
    void* hres = nullptr;

    int wx = 640;
    int wy = 480;

    uint32_t max_block_length = 4096;
    uint32_t required_atom_size = 8192;

    std::thread ui_thread;
    std::atomic<bool> ui_is_running{false};
    std::atomic<bool> lilv_is_inited{false};
    std::atomic<bool> ui_dirty{false};
    std::atomic<bool> ui_needs_initial_update{false};
    std::atomic<bool> ui_needs_control_update{false};
    std::atomic<bool> run{false};
    std::atomic<bool> is_down{false};
    std::atomic<bool> shutdown{false};
    std::atomic<bool> shutdown_requestet{false};
};

