
/*
 * LV2HostState.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */


#pragma once

#include <lilv/lilv.h>
#include <lv2/core/lv2.h>
#include <lv2/atom/atom.h>

#include <string>
#include <vector>
#include <atomic>
#include <filesystem>
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <cstdio>

#include "LV2HostPorts.hpp"

/****************************************************************
    LV2HostState.hpp - load and save LV2 presets and default state
                    

****************************************************************/

class LV2HostState {
protected:
    LilvWorld* world = nullptr;
    const LilvPlugin* plugin = nullptr;
    LilvInstance* instance = nullptr;
    LV2_URID_Map um {};
    LV2_URID_Unmap unm {};
    std::vector<Port>* ports = nullptr;
    std::string plugin_name;
    std::atomic<bool>* ui_needs_control_update = nullptr;
    std::atomic<bool>* ui_needs_initial_update = nullptr;
    LilvState* default_state = nullptr;

public:
    LV2HostState() = default;

    virtual ~LV2HostState() {
        if (default_state)
            lilv_state_free(default_state);
    }

    void init_state(LilvWorld* w, const LilvPlugin* p, LilvInstance* inst, LV2_URID_Map map,
                    LV2_URID_Unmap unmap, std::vector<Port>* port_list, const std::string& name,
                    std::atomic<bool>* ctrl_update, std::atomic<bool>* init_update) {
        world = w;
        plugin = p;
        instance = inst;
        um = map;
        unm = unmap;
        ports = port_list;
        plugin_name = name;
        ui_needs_control_update = ctrl_update;
        ui_needs_initial_update = init_update;
    }

private:
    static void set_port_value(const char* port_symbol, void* user_data,
                               const void* value, uint32_t size, uint32_t type) {

        auto* self = static_cast<LV2HostState*>(user_data);

        for (auto& p : *self->ports) {
            if (!p.is_control) continue;

            if (strcmp(p.symbol, port_symbol) == 0) {
                self->read_value(value, size, type, p.control);
                break;
            }
        }
    }

    // presets may store port values as int, bool, long or double
    bool read_value(const void* value, uint32_t size, uint32_t type, float& out) {
        auto is = [&](const char* uri) { return type == um.map(um.handle, uri); };
        if (is(LV2_ATOM__Float) && size == sizeof(float))
            out = *static_cast<const float*>(value);
        else if ((is(LV2_ATOM__Int) || is(LV2_ATOM__Bool)) && size == sizeof(int32_t))
            out = static_cast<float>(*static_cast<const int32_t*>(value));
        else if (is(LV2_ATOM__Long) && size == sizeof(int64_t))
            out = static_cast<float>(*static_cast<const int64_t*>(value));
        else if (is(LV2_ATOM__Double) && size == sizeof(double))
            out = static_cast<float>(*static_cast<const double*>(value));
        else
            return false;
        return true;
    }

    static const void* get_port_value(const char* port_symbol, void* user_data,
                                            uint32_t* size, uint32_t* type) {

        auto* self = static_cast<LV2HostState*>(user_data);
        for (auto& p : *self->ports) {
            if (!p.is_control) continue;
            if (strcmp(p.symbol, port_symbol) == 0) {
                *size = sizeof(float);
                *type = self->um.map(self->um.handle, LV2_ATOM__Float);
                return &p.control;
            }
        }
        return nullptr;
    }

    static std::string sanitize_filename(const std::string& name) {
        std::string out;
        for (char c : name) {
            if (std::isalnum((unsigned char)c) || c == '-' || c == '_')
                out += c;
            else if (c == ' ')
                out += '_';
        }
        if (out.empty())
            out = "Preset";
        return out;
    }

    static std::string ensure_lv2_suffix(const std::string& s) {
        if (s.size() >= 4) {
            std::string tail = s.substr(s.size() - 4);
            std::transform(tail.begin(), tail.end(), tail.begin(), ::tolower);
            if (tail == ".lv2")
                return s;
        }
        return s + ".lv2";
    }

public:

/****************************************************************
                        LOAD PRESET
****************************************************************/

    void apply_preset(const std::string& preset_uri, const LV2_Feature* const* feat) {

        LilvNode* preset = lilv_new_uri(world, preset_uri.c_str());
        if (!preset) {
            fprintf(stderr, "Invalid preset URI\n");
            ui_needs_initial_update->store(true);
            return;
        }

        LilvState* state = lilv_state_new_from_world(world, &um, preset);
        if (!state) {
            char* path = lilv_file_uri_parse(preset_uri.c_str(), nullptr);
            if (!path) {
                fprintf(stderr, "Preset not found\n");
                lilv_node_free(preset);
                ui_needs_initial_update->store(true);
                return;
            }

            state = lilv_state_new_from_file(world, &um, nullptr, path);
            free(path);
            if (!state) {
                fprintf(stderr, "Failed to load preset\n");
                lilv_node_free(preset);
                ui_needs_initial_update->store(true);
                return;
            }
        }

        lilv_state_restore(state, instance, set_port_value, this, 0, feat);
        lilv_state_free(state);
        lilv_node_free(preset);
        ui_needs_control_update->store(true);
        ui_needs_initial_update->store(false);
    }

/****************************************************************
                    SAVE PRESET
****************************************************************/

    bool save_preset_bundle(const std::string& preset_name, const LV2_Feature* const* feat) {
        const char* home = getenv("HOME");
        if (!home) {
            fprintf(stderr, "HOME not set\n");
            return false;
        }

        std::string safe = sanitize_filename(preset_name);
        std::string base_dir = std::string(home) + "/.lv2";
        std::filesystem::create_directories(base_dir);
        std::string bundle_dir = base_dir + "/" + sanitize_filename(plugin_name)
                                    + "_" + ensure_lv2_suffix(safe);
        std::string abs_bundle = std::filesystem::absolute(bundle_dir).string();

        // percent encoded URIs, the bundle URI needs the trailing slash
        LilvNode* file_node = lilv_new_file_uri(world, nullptr, abs_bundle.c_str());
        LilvNode* bundle_uri = lilv_new_file_uri(world, nullptr, (abs_bundle + "/").c_str());
        std::string preset_uri = std::string(lilv_node_as_uri(file_node)) + "#preset";
        lilv_node_free(file_node);

        // forget a preset with the same name before it gets overwritten
        LilvNode* preset_node = lilv_new_uri(world, preset_uri.c_str());
        lilv_world_unload_resource(world, preset_node);
        lilv_world_unload_bundle(world, bundle_uri);
        lilv_node_free(preset_node);

        if (std::filesystem::exists(bundle_dir))
            std::filesystem::remove_all(bundle_dir);

        std::filesystem::create_directories(bundle_dir);
        std::string preset_file = safe + ".ttl";

        LilvState* state = lilv_state_new_from_instance(plugin, instance, &um,
                abs_bundle.c_str(), abs_bundle.c_str(), abs_bundle.c_str(),
                abs_bundle.c_str(), get_port_value, this, 0, feat);

        if (!state) {
            fprintf(stderr, "Failed to create state\n");
            lilv_node_free(bundle_uri);
            return false;
        }

        lilv_state_set_label(state, preset_name.c_str());

        int ok = lilv_state_save(world, &um, &unm, state, preset_uri.c_str(),
                                    abs_bundle.c_str(), preset_file.c_str());

        lilv_state_free(state);

        if (ok != 0) {
            fprintf(stderr, "Failed to save preset\n");
            lilv_node_free(bundle_uri);
            return false;
        }

        lilv_world_load_bundle(world, bundle_uri);
        lilv_node_free(bundle_uri);

        return true;
    }

/****************************************************************
                SESSION STATE save/restore

            The complete state (port values and the state of the
            plugin) in a directory. Files the plugin refers to are
            linked into the directory by lilv.
****************************************************************/

    bool save_state(const std::string& dir, const LV2_Feature* const* feat) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            fprintf(stderr, "Can't create %s: %s\n", dir.c_str(), ec.message().c_str());
            return false;
        }
        std::string abs_dir = std::filesystem::absolute(dir).string();

        LilvState* state = lilv_state_new_from_instance(plugin, instance, &um,
                abs_dir.c_str(), abs_dir.c_str(), abs_dir.c_str(),
                abs_dir.c_str(), get_port_value, this, 0, feat);
        if (!state) {
            fprintf(stderr, "Failed to create state of %s\n", plugin_name.c_str());
            return false;
        }
        // no URI: the state file uses <> as subject and the directory can be moved
        int ok = lilv_state_save(world, &um, &unm, state, nullptr,
                                 abs_dir.c_str(), "state.ttl");
        lilv_state_free(state);
        if (ok != 0) {
            fprintf(stderr, "Failed to save state of %s\n", plugin_name.c_str());
            return false;
        }
        return true;
    }

    bool restore_state(const std::string& dir, const LV2_Feature* const* feat) {
        std::string file = std::filesystem::absolute(dir).string() + "/state.ttl";
        if (!std::filesystem::exists(file)) {
            fprintf(stderr, "No state in %s\n", dir.c_str());
            return false;
        }
        LilvState* state = lilv_state_new_from_file(world, &um, nullptr, file.c_str());
        if (!state) {
            fprintf(stderr, "Failed to read state %s\n", file.c_str());
            return false;
        }
        lilv_state_restore(state, instance, set_port_value, this, 0, feat);
        lilv_state_free(state);
        ui_needs_control_update->store(true);
        ui_needs_initial_update->store(false);
        return true;
    }

/****************************************************************
                DEFAULT STATE save/load
****************************************************************/

    void store_default(const LV2_Feature* const* feat) {
        if (default_state) lilv_state_free(default_state);
        default_state = lilv_state_new_from_instance(plugin, instance, &um,
                nullptr, nullptr, nullptr, nullptr, get_port_value, this, 0, feat);
    }

    void restore_default(const LV2_Feature* const* feat) {
        if (!default_state) return;
        lilv_state_restore(default_state, instance, set_port_value, this, 0, feat);
    }
};
