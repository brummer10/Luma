
/*
 * IPluginInstance.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <memory>
#include <string>

#include "IDspEngine.hpp"

class HostActions;

/****************************************************************
    IPluginInstance.hpp - what MultiHost and the code that loads a
                          plugin need from a hosted plugin,
                          independent of the plugin format.

    LV2Host is the LV2 implementation. A CLAP (or VST3) host
    implements the same interface: it owns the plugin, its engine
    (the ports and the process callback), its state and its GUI.

    Everything that is specific to a format (the presets of LV2,
    the UI backends) stays in the class of that format.
****************************************************************/

enum class PluginFormat { LV2, CLAP, VST3, VST2, JSFX, LADSPA };

// which plugin to load
struct PluginRef {
    PluginFormat format = PluginFormat::LV2;
    std::string id;     // LV2: the plugin URI, CLAP: the plugin id, VST3: the class id (32 hex digits), VST2: see Vst2Scanner, JSFX: path below the root, LADSPA: "file.so:label"
    std::string path;   // CLAP: the .clap file, VST3: the bundle, VST2: the .so file, JSFX: the script, LADSPA: the .so file, empty for LV2
    std::string layout{};     // channels "in/out" ("4/2"), empty: what the plugin starts with (VST3)
};

class IPluginInstance {
public:
    virtual ~IPluginInstance() = default;

    virtual PluginFormat format() const = 0;

    // load the plugin, false when it can not be loaded
    virtual bool load(const PluginRef& ref) = 0;

    // the engine provides the ports and calls the plugin, set before load()
    virtual void set_engine(std::unique_ptr<IDspEngine> e) = 0;
    virtual void setHostActions(HostActions* a) = 0;

    // the GUI of the plugin
    virtual void setStartHidden(bool hidden) = 0;
    virtual void setStartGeometry(int x, int y, int w, int h) = 0;
    virtual void set_exit_on_close(bool v) = 0;
    virtual bool initUi() = 0;
    virtual bool is_nogui() = 0;

    // run state; the UI thread of MultiHost calls runUi() about 60 times a second
    virtual void setRun() = 0;
    virtual bool getRun() = 0;
    virtual void runUi() = 0;
    virtual bool isDown() = 0;

    // ask the instance to end, closeHost() releases everything
    virtual void request_shutdown() = 0;
    virtual void closeHost() = 0;

    // name of the instance in the engine (the JACK client name)
    virtual std::string getInstanceName() const = 0;
};
