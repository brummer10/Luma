
/*
 * LV2PluginRegistry.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <lilv/lilv.h>

#include <vector>
#include <string>
#include <algorithm>
#include <iostream>

#include "LV2HostTypes.hpp"

/****************************************************************
    LV2PluginRegistry - get all plugins or by regex
                        get available presets for plugin

****************************************************************/
class LV2PluginRegistry {
public:
    LV2PluginRegistry() = default;

    void init(LilvWorld* w, const LilvPlugins* p) {
        world   = w;
        plugins = p;
    }

    std::vector<InfoPair> find_plugin_matches(const std::string& input) const {

        std::vector<InfoPair> results;
        if (!world || !plugins) return results;
        std::string needle = to_lower(input);

        LILV_FOREACH(plugins, i, plugins) {
            const LilvPlugin* plug = lilv_plugins_get(plugins, i);
            std::string uri = lilv_node_as_uri(lilv_plugin_get_uri(plug));
            const LilvNode* name_node = lilv_plugin_get_name(plug);
            std::string name = name_node ? lilv_node_as_string(name_node) : "";
            std::string lname = to_lower(name);
            bool match = false;
            if (!input.empty()) {
                if (input == uri) match = true;
                if (input == name) match = true;
                if (needle == lname) match = true;
                if (lname.find(needle) != std::string::npos) match = true;
                if (uri.find(needle) != std::string::npos) match = true;
            } else {
                match = true;
            }
            if (match) results.push_back({uri, name});
        }

        std::sort(results.begin(), results.end(),
            [](const InfoPair& a, const InfoPair& b) {
                return a.label < b.label;
            });

        return results;
    }

    std::vector<InfoPair> get_presets(const char* pluginUri) const {

        std::vector<InfoPair> result;
        if (!world || !pluginUri) return result;
        LilvNode* uri = lilv_new_uri(world, pluginUri);
        const LilvPlugin* plugin = lilv_plugins_get_by_uri(plugins, uri);

        if (!plugin) {
            lilv_node_free(uri);
            return result;
        }

        LilvNode* preset_class = lilv_new_uri(world, "http://lv2plug.in/ns/ext/presets#Preset");
        const LilvNodes* presets = lilv_plugin_get_related(plugin, preset_class);

        if (!presets || lilv_nodes_size(presets) == 0) {
            lilv_node_free(preset_class);
            lilv_node_free(uri);
            return result;
        }

        LilvNode* label_pred = lilv_new_uri(world, "http://www.w3.org/2000/01/rdf-schema#label");

        LILV_FOREACH(nodes, i, presets) {
            const LilvNode* preset = lilv_nodes_get(presets, i);
            // ensure preset data is loaded
            lilv_world_load_resource(world, preset);
            InfoPair info;
            info.uri = lilv_node_as_uri(preset);
            LilvNode* label = lilv_world_get(world, preset, label_pred, nullptr);

            if (label && lilv_node_is_string(label)) {
                info.label = lilv_node_as_string(label);
                lilv_node_free(label);
            } else {
                info.label = "(no label)";
            }

            result.push_back(info);
        }

        lilv_node_free(label_pred);
        lilv_node_free(preset_class);
        lilv_node_free(uri);

        std::sort(result.begin(), result.end(),
            [](const InfoPair& a, const InfoPair& b) {
                return a.label < b.label;
            });

        return result;
    }

    // class, author, ports and UI types of a plugin, read from its description
    PluginInfo get_plugin_info(const char* pluginUri) const {
        PluginInfo info;
        if (!world || !plugins || !pluginUri) return info;
        LilvNode* uri = lilv_new_uri(world, pluginUri);
        const LilvPlugin* plug = lilv_plugins_get_by_uri(plugins, uri);
        lilv_node_free(uri);
        if (!plug) return info;
        info.valid = true;

        if (const LilvPluginClass* c = lilv_plugin_get_class(plug)) {
            if (const LilvNode* l = lilv_plugin_class_get_label(c))
                info.klass = lilv_node_as_string(l);
        }
        if (LilvNode* a = lilv_plugin_get_author_name(plug)) {
            info.author = lilv_node_as_string(a);
            lilv_node_free(a);
        }

        LilvNode* audio  = lilv_new_uri(world, "http://lv2plug.in/ns/lv2core#AudioPort");
        LilvNode* input  = lilv_new_uri(world, "http://lv2plug.in/ns/lv2core#InputPort");
        LilvNode* output = lilv_new_uri(world, "http://lv2plug.in/ns/lv2core#OutputPort");
        LilvNode* atom   = lilv_new_uri(world, "http://lv2plug.in/ns/ext/atom#AtomPort");
        LilvNode* event  = lilv_new_uri(world, "http://lv2plug.in/ns/ext/event#EventPort");
        LilvNode* midi   = lilv_new_uri(world, "http://lv2plug.in/ns/ext/midi#MidiEvent");
        const uint32_t n = lilv_plugin_get_num_ports(plug);
        for (uint32_t i = 0; i < n; ++i) {
            const LilvPort* p = lilv_plugin_get_port_by_index(plug, i);
            const bool in  = lilv_port_is_a(plug, p, input);
            const bool out = lilv_port_is_a(plug, p, output);
            if (lilv_port_is_a(plug, p, audio)) {
                if (in) ++info.audio_in;
                if (out) ++info.audio_out;
            } else if ((lilv_port_is_a(plug, p, atom) || lilv_port_is_a(plug, p, event))
                        && lilv_port_supports_event(plug, p, midi)) {
                if (in) info.midi_in = true;
                if (out) info.midi_out = true;
            }
        }
        lilv_node_free(audio);  lilv_node_free(input); lilv_node_free(output);
        lilv_node_free(atom);   lilv_node_free(event); lilv_node_free(midi);

        struct UiType { const char* uri; const char* name; };
        static const UiType types[] = {
            { "http://lv2plug.in/ns/extensions/ui#X11UI",     "X11"      },
            { "http://lv2plug.in/ns/extensions/ui#GtkUI",     "GTK2"     },
            { "http://lv2plug.in/ns/extensions/ui#Gtk3UI",    "GTK3"     },
            { "http://lv2plug.in/ns/extensions/ui#Qt4UI",     "Qt4"      },
            { "http://lv2plug.in/ns/extensions/ui#Qt5UI",     "Qt5"      },
            { "http://lv2plug.in/ns/extensions/ui#Qt6UI",     "Qt6"      },
            { "http://kxstudio.sf.net/ns/lv2ext/external-ui#Widget", "external" },
        };
        LilvUIs* uis = lilv_plugin_get_uis(plug);
        if (uis) {
            LILV_FOREACH(uis, i, uis) {
                const LilvUI* ui = lilv_uis_get(uis, i);
                for (const UiType& t : types) {
                    LilvNode* c = lilv_new_uri(world, t.uri);
                    const bool is = lilv_ui_is_a(ui, c);
                    lilv_node_free(c);
                    if (!is) continue;
                    if (info.ui.find(t.name) == std::string::npos) {
                        if (!info.ui.empty()) info.ui += ", ";
                        info.ui += t.name;
                    }
                }
            }
            lilv_uis_free(uis);
        }
        if (info.ui.empty()) info.ui = "none";
        return info;
    }

private:
    LilvWorld* world = nullptr;
    const LilvPlugins* plugins = nullptr;

    static std::string to_lower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
            [](unsigned char c){ return std::tolower(c); });
        return s;
    }
};
