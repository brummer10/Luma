# LumaHost

LumaHost is the plugin host library behind [Luma](../ReadMe.md): **LV2**, **CLAP** and **VST3**
plugins behind one small interface, with the audio engines, the GUI handling and the
registry the patchbay and the sessions are built on. It is C++17, mostly header only,
and does not depend on Luma: the dependency goes one way, the application uses the host.

The parts do not depend on each other more than they have to. A program that hosts CLAP
and VST3 plugins needs no Lilv, no JACK and no toolkit.

---

## Overview

```
                 your application (Luma, a rack, a test tool ...)
                                   |
                        MultiHost  (the instances, one UI thread)
                                   |
                       IPluginInstance  (one plugin, any format)
                      /            |              \
                LV2Host        ClapHost        Vst3Host
               (Lilv)        (CLAP headers)  (VST3 headers, "travesty")
                      \            |              /
                       IDspEngine  (the ports, the process callback)
                      /            |              \
              JackEngine     InternalEngine     DummyEngine

              HostActions   what the application can do with a running plugin:
                            GUI, state, parameters, session data
              IHostWindow   the window a CLAP or VST3 GUI is embedded into
```

- **`IPluginInstance`** is what an application sees of a hosted plugin: `load()`, the engine,
  the GUI, the run state and `closeHost()`. The format of an instance is `PluginFormat::LV2`,
  `CLAP` or `VST3`. A plugin is addressed by a `PluginRef`: the format, an `id` (LV2: the
  URI, CLAP: the plugin id, VST3: the class id as 32 hex digits) and for CLAP and VST3 the
  `path` of the file or bundle.
- **`IDspEngine`** (`InterFaces/IDspEngine.hpp`) is the audio side: it opens a client with the
  name of the plugin, makes the audio and midi ports, calls the process callback of the
  instance and takes the latency. `JackEngine` makes a JACK client of every plugin,
  `InternalEngine` runs the plugins in one graph (`InternalGraph`), which is how Luma runs as
  a plugin itself, `DummyEngine` has no audio at all (debugging, and every test).
- **`HostActions`** is a registry. Every running instance registers what the application
  may do with it: show or hide the GUI, where the GUI window is, save and restore the
  state to a directory, the parameters (list, get, set), the `format` and `path` that
  a session needs, and `close_host`. The patchbay, the sessions and the parameter slots
  of Luma use only this, never a plugin class.
- **`MultiHost`** owns the instances and runs their `runUi()` about 60 times a second in a
  thread of its own. An instance that reports `isDown()` is removed, `on_empty` is called
  when the last one is gone, `shutdown_all()` ends everything.

---

## Layout

```
LumaHost/
  MultiHost.hpp
  InterFaces/   IPluginInstance   IDspEngine     HostActions
                IHostWindow       UiGeometry       ParamModel
                IHostUiBridge     IUiBackend       (the GUI of LV2, see below)
  Engines/      JackEngine   InternalEngine   InternalGraph   PluginDriver   DummyEngine
  LV2Host/      LV2Host   LV2PluginRegistry   LV2HostContext / Ports / State / Types /
                Worker / Debug   URIDs   lv2_ringbuffer
  ClapHost/     ClapHost   ClapScanner
  Vst3Host/     Vst3Host   Vst3Scanner
  BackEnds/     the GUI of LV2: X11, GTK2, libxputty, Internal, Stub, Silent, NoGui
                XputtyHostWindow   (the window for CLAP and VST3, libxputty)
                XputtyParamWindow  (parameter list for plugins without GUI, libxputty)
                X11Geometry        (position and transient hints of a window)
  tests/        the tests and the test plugins, run_tests.sh
```

The `.cpp` files are the GUI backends of LV2 in `BackEnds`, the rest is header only.

---

## The formats

### LV2Host

Everything Luma says in its ReadMe about LV2: Lilv, the state, preset and worker
extension, atom and patch messages, URID mapping, `data-access` and the feature
negotiation. The GUI is one of several UI backends (`BackEnds`): a plugin brings a
GTK2, X11 or libxputty UI, or none, and `register_ui_backend()` decides which are
tried. They talk to the host through `IHostUiBridge`.

The LV2 part is the only one with presets, and the only one that needs Lilv.

### ClapHost

- **Scanner:** `ClapScanner` looks in `$CLAP_PATH`, else `~/.clap`, `/usr/lib/clap`,
  `/usr/local/lib/clap`, below the folders too. It reads the descriptors without an
  instance. A file that is no plugin, or a link loop, is skipped.
- **Ports:** every channel of a CLAP audio port is a port of the engine (`in_L`, `in_R`,
  `out_L` ..., further ports with their name), every note port with the MIDI or CLAP
  dialect is a midi port. A plugin never gets input and output in the same memory: when
  the engine hands out one buffer for both, the input is copied.
- **Parameters:** the visible, writable ones, the id is the port. The audio thread reads
  tables made at load time and takes no lock: what the host sets goes into the next block
  as an event, what the plugin tells (its GUI) comes out of `process()`.
- **State:** `state.clap` in the directory of the plugin.
- **GUI:** the plugin embeds (`CLAP_WINDOW_API_X11`) into an `IHostWindow`. The host gives
  `timer-support`, `posix-fd-support`, `gui` (resize requests), `thread-check`, `latency`,
  `params`, `state` and `log`. A plugin with a floating GUI only runs without one.

### Vst3Host

- **Scanner:** `Vst3Scanner` finds the bundles (`Foo.vst3/Contents/<arch>-linux/Foo.so`, or a
  single `.so`) in `$VST3_PATH`, else `~/.vst3`, `/usr/lib/vst3`, `/usr/local/lib/vst3`.
- **The interfaces** come from "travesty", a plain C description of VST3 (in `THAP`). The
  objects the host gives the plugin (application, component handler, event lists, parameter
  changes, messages, frame, run loop, streams) are COM objects in that form. The function
  table has to be at the start of such an object, and the interface pointer is a pointer
  to a pointer to it: read the head of `Vst3Host.hpp` before writing one.
- **Component and controller** in one object or in two, connected through the connection
  points, the controller starts with the state of the processor.
- **Ports:** the main bus and the aux buses (a sidechain is `in_<name>`), the event buses
  as midi. The default bus arrangement of the plugin is used, 32 bit samples.
- **Parameters:** the id is the port, the value the normalized one (0..1), a stepped
  parameter is set to a step. A midi controller reaches the plugin through its
  `IMidiMapping`, when it has one.
- **State:** `state.vst3` holds the state of the processor and of the controller.
- **GUI:** `IPlugView` with `X11EmbedWindowID`, into an `IHostWindow`. The `IPlugFrame` the
  host gives is asked for the run loop: the host runs its timers and file descriptors.
  `checkSizeConstraint` and `onSize` follow the window.
- **Process context:** a fixed tempo of 120 BPM, not playing.

### The window of CLAP and VST3

`IHostWindow` is a top level window with a client area the plugin embeds into: create,
resize, whether the GUI can be resized at all (`is_resizeable`), show / hide, the
transient window it stays above, start position, and two callbacks (the user resized
it, the user closed it). `XputtyHostWindow` does this with
libxputty. A host with another toolkit writes one class of this size.

---

## Threads

- **audio thread:** `process()` of the instance, called by the engine. No allocation, no lock.
- **main thread of the plugin:** loading, the GUI, the state, the controller of a VST3 plugin,
  `runUi()` and `closeHost()`. Luma has no main thread of its own in a plugin: what other
  threads ask for (show, hide, a new size) is only noted and done in `runUi()`.
- **other threads** (the patchbay, the parameter slots) call through `HostActions`, which
  waits for a running call when an instance is removed.

---

## Using it

```cpp
#include "MultiHost.hpp"
#include "ClapHost.hpp"
#include "Vst3Host.hpp"
#include "JackEngine.hpp"             // or DummyEngine.hpp

MultiHost mh;

auto found = Vst3Scanner().scan();    // or ClapScanner
Vst3Host* host = mh.create_instance<Vst3Host>();
host->set_engine(std::make_unique<JackEngine>());

PluginRef ref;
ref.format = PluginFormat::VST3;
ref.id   = found[0].id;
ref.path = found[0].path;

if (host->load(ref) && host->initUi())
    host->setRun();                   // the plugin runs, MultiHost serves its GUI

// ... later
mh.shutdown_all();
```

For a GUI give the instance a window before `initUi()`:

```cpp
host->set_window_factory([app]() { return std::make_unique<XputtyHostWindow>(app); });
```

A CLAP, VST3 or VST2 plugin without (usable) GUI gets a list of its parameters when
there is a factory for it too:

```cpp
host->set_param_window_factory([app](ParamModel m) -> std::unique_ptr<IHostWindow> {
    return std::make_unique<XputtyParamWindow>(app, std::move(m));
});
```

(both factories are set on the class of the format, not on `IPluginInstance`)

With both factories set, the window of a plugin GUI has a header with a button that
opens the list of parameters (`IHostWindow::attach_param_window`).

A VST3 plugin with more than one channel layout gets an I/O button there
(`IHostWindow::set_layouts`) when the application sets `HostActions::request_layout`.
The application reloads the plugin with `PluginRef::layout`, after the call returned.

MIDI learn (all formats) is done by `MidiLearn`: every plugin with parameters gets
a MIDI input, mapped controllers don't reach the plugin, and the assignments are saved
as `midimap` beside its state. `runUi()` applies them, they are not sample accurate.
For LV2 the button is in the header of the Xputty and the internal UI backend, not in GTK2.

`HostActions::global()` is where the instance registers. Put your own `HostActions`
into `setHostActions()` for a registry of your own.

What to compile and link:

| part | needs |
|---|---|
| `ClapHost`, `Vst3Host`, the scanners, `MultiHost`, `DummyEngine`, `InternalEngine` | the headers of CLAP and VST3 (`THAP/clap`, `THAP/vst3`), `-ldl -pthread` |
| `JackEngine` | JACK |
| `LV2Host` | Lilv, the LV2 headers |
| `XputtyHostWindow`, `XputtyParamWindow`, the Xputty backends | libxputty, X11 |
| the GTK2 backends | GTK2 |

Include path: `LumaHost`, `LumaHost/InterFaces`, `LumaHost/Engines`, the folder of the
format, and `LumaHost/BackEnds` for the backends.

---

## Adding a format

1. Write a class that implements `IPluginInstance`. `Vst3Host` is the one to read.
2. Add the format to `PluginFormat`, with a `PluginRef` that finds the plugin.
3. Register the instance in `HostActions` with its `format` and `path`, so that a session
   can load it again, and give it a `save_state` / `restore_state`.
4. Write a scanner that lists the plugins of the format for the browser.
5. In Luma: the lists of `LumaApp` (`plugin_list`, `plugin_ref`, `loadPlugin`) and the entry
   of the format in the ComboBox.

---

## Tests

```
LumaHost/tests/run_tests.sh
```

builds and runs everything: the graph, the sessions, the state and the parameter slots of Luma,
both scanners, and a host test for CLAP and one for VST3. These two work with a small test
plugin of their own (`ClapTestPlugin.cpp`, `Vst3TestPlugin.cpp`) that has a GUI, a timer and a
file descriptor, parameters, notes, a state and a latency, and with an engine the test drives
by hand (`TestEngine.hpp`): audio, midi, parameters set from another thread while the
audio runs, state, GUI, run loop, resizing, closing and wrong input. They run well under the address, undefined and
thread sanitizers (add them to the flags in the script).

`ClapHostTest.cpp` runs Luma as a CLAP plugin in a minimal host and has to be built by
hand, the header of the file says how.

---

## Third party headers

The headers of CLAP (MIT) and the VST3 description "travesty" (ISC) are not part of this
folder, Luma takes them from the `THAP` submodule. LumaHost itself is BSD-3-Clause.

## JSFX

`JsfxHost/` runs JSFX effects with ysfx. Link `bin/ysfx-gfx1/libysfx.a` (see `ysfx.mk` in
the root of the repository) and add `ysfx/include` to the include path.
`set_window_factory()` provides the window for `@gfx`, `set_param_window_factory()` the
parameters. The `@gfx` view is plain X11 (`JsfxGfxViewX11`) unless `set_view_factory()`
gives another one, like `BackEnds/JsfxGfxViewXputty.hpp`. With `NOGUI` defined, build with `YSFX_GFX=0`.

## LADSPA

`LadspaHost/` runs LADSPA plugins. It needs `ladspa.h`, a copy in that folder wins over
the one of the system, and `-ldl`. `set_param_window_factory()` provides the editor.
