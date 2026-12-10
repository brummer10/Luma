# Luma

<p align="center">
    <img src="https://github.com/brummer10/Luma/blob/main/luma.png?raw=true" />
</p>

### The tiny LV2 host you read to understand LV2.

**Luma** is a lightweight, multi-instance LV2 host for Linux focused on **clarity, correctness, and debugging**.

It is capable of running real-world LV2 plugins while remaining small enough to **read and understand as a reference implementation**.

---

# Highlights

- Multi-instance LV2 plugin loading
- readable  LV2 host reference implementation
- LV2 UI frontend support
- shared UI + worker threads
- preset + state support
- **patchbay**: connect the plugins (and other JACK clients) with the mouse
- **sessions**: save and restore all plugins, their state and the connections
- **internal engine**: all plugins in one JACK client, with an internal graph
- **runs as VST3 and CLAP plugin**: a whole rack in a DAW
- headless terminal mode
- debug mode with dummy engine

---

# Why Luma Exists

The LV2 ecosystem has many excellent hosts — from full DAWs to modular environments.  
However, in most of them the LV2 hosting logic is deeply embedded inside large and complex codebases.

**Luma exists for a different reason.**

It aims to provide a **small, readable, and correct LV2 host implementation** that focuses on the core mechanics of plugin hosting.

> **Luma is the tiny LV2 host you read to understand LV2.**

The project focuses on:

- clear and minimal host architecture  
- real-world LV2 compatibility  
- debugging visibility  
- readable source code  

Because of this focus, Luma is useful for:

- LV2 plugin developers
- host developers exploring the LV2 API
- debugging plugin/host interaction
- testing LV2 extensions
- running plugins headless

Luma intentionally avoids becoming a DAW.  
Instead it remains a **small LV2 laboratory** where the interaction between host, plugin, UI, and extensions can be easily understood.

---

# Features

## Core Hosting

- Multi-instance LV2 plugin hosting
- JACK audio backend
- Independent plugin engines
- Shared worker thread for all plugin instances
- Shared UI thread for all plugin UIs
- Proper LV2 feature negotiation
- Graceful shutdown handling
- Signal-safe exit: SIGINT, SIGTERM, SIGHUP and SIGQUIT are blocked in all threads
  and taken by a thread of their own (`sigwait`), which closes the plugins in order
  and ends the main loop. No work is done in a signal handler.

---

## UI Backends

Luma supports multiple LV2 UI types.

Supported systems:

- **libxputty LV2 UI frontend**
- **X11 LV2 UIs**
- **GTK2 LV2 UIs**
- **NO-GUI terminal mode**

Capabilities:

- Drag & Drop support
- Resize handling
- UI idle interface support
- Event forwarding
- Headless operation

The windows of the plugin UIs stay above the patchbay window (`WM_TRANSIENT_FOR`).
This also holds when the patchbay is embedded in the window of a DAW.

The **NO-GUI mode** allows plugins to run entirely in the terminal, which is useful for:

- SSH sessions
- accessibility workflows
- minimal desktop setups
- debugging environments
- headless systems

---

## LV2 Extension Support

Luma supports many real-world LV2 extensions:

- LV2 State extension
- **State store / restore**
- LV2 Preset discovery
- **Preset load / save**
- LV2 Worker extension
- LV2 Atom support
- LV2 `data-access` extension (required for Calf plugins)
- URID mapping and resolution
- Patch message handling
- Feature injection system

---

## Patchbay

<p align="center">
    <img src="https://github.com/brummer10/Luma/blob/main/luma-patchbay.png?raw=true" />
</p>

The patchbay shows the JACK graph (or the internal graph, see below) as nodes with
inputs on the left and outputs on the right.

- drag from a port to a compatible port to connect, right click on a cable to disconnect
- drag a node to move it, drag the background to pan, the wheel zooms
- double click on the header of a Luma node: show / hide the GUI of the plugin
- right click on the header of a Luma node: menu (show / hide GUI, close plugin)
- `A`: show all JACK clients / only Luma and the system ports
- `R`: reset the layout, `P`: show / hide the plugin dock, `Esc`: hide the window
- the dock at the bottom holds the plugin list with a search entry and the session
  buttons; a right click on the background opens the session menu (open, save, save as)

Open it with `-b`. In the standalone it is the main window: closing it ends Luma.

---

## Sessions

A session is a directory:

```
session.json          the plugins, the connections and the view of the patchbay
plugins/<name>/       the LV2 state of every plugin (state.ttl and the files it refers to)
```

It stores every running plugin with its complete LV2 state, the connections of the
graph and the view of the patchbay, including whether the GUI of a plugin was
visible and where its window was. Loading a session starts the plugins again,
restores their state and connects them. Load one at start with `-s <dir>`, or from
the patchbay.

---

## Internal Engine

With `-i` Luma opens one JACK client with an internal audio and midi graph. The
plugins are connected to each other in the patchbay, the JACK server only sees the
one client. Without `-i` every plugin is a JACK client of its own.

The internal engine is also what runs in the plugin version of Luma, with the
difference that the host runs the graph and there is no JACK.

---

## Debug Mode

Luma includes a dedicated **debug build** using a **DummyEngine**.

In debug mode:

- the JACK backend is replaced by a dummy audio engine
- DSP ↔ UI Atom events are logged
- control messages are printed
- Patch:Set messages are decoded
- URIDs are resolved to readable symbols
- LV2 feature negotiation becomes visible

This makes Luma useful as:

- an LV2 debugging tool
- a development inspection host
- a protocol analysis tool

---

# Requirements

- Linux
- JACK (not needed by the VST3 / CLAP plugin)
- X11
- Cairo
- GTK2 (optional for GTK-based UIs)
- Lilv
- libxputty (git submodule)
- THAP (git submodule, the VST3 / CLAP wrapper, only for the plugin)
- C++17 compatible compiler

Example installation (Debian / Ubuntu):

```bash
sudo apt install \
    libjack-jackd2-dev \
    liblilv-dev \
    libx11-dev \
    libcairo2-dev \
    libgtk2.0-dev \
    pkg-config
```
# Building

The repository has two submodules (libxputty and THAP). Clone it with them:

    git clone --recurse-submodules https://github.com/brummer10/Luma

or, in an existing clone:

    git submodule update --init

Luma provides several build targets.

### Default build (libxputty frontend)

    make

Builds Luma with the **libxputty based LV2 UI frontend**, and the **VST3 and CLAP
plugin** (see below).

### Plugins only

    make vst3
    make clap

### Install

    make install                   # only prints how to install what
    make install-vst3              # the VST3 plugin to ~/.vst3 (as root: /usr/lib/vst3)
    make install-clap              # the CLAP plugin to ~/.clap (as root: /usr/lib/clap)
    sudo make install-standalone   # the stand-alone, see below
    make uninstall                 # removes it again (as the same user)

Build first with `make`, the install targets only copy. The stand-alone goes to
`/usr/bin/luma`, with the two desktop entries (*Luma*, and *Luma-Patchbay*, which
starts `luma -b -i`) and the icon to `/usr/share`. `PREFIX` (default `/usr`) and
`DESTDIR` are supported, for example for a package or for `/usr/local`:

    sudo make PREFIX=/usr/local install-standalone
    make DESTDIR=/tmp/pkg install-standalone

---

### NO-GUI build

    make nogui

Builds a **terminal-only version** without graphical UI support.

Useful for:

- headless systems
- SSH sessions
- debugging
- automated testing

---

### Debug build

    make debug

Builds Luma with the **DummyEngine** and extended debug logging.

---

# Usage

Run Luma:

    ./luma

or launch a plugin directly:

    ./luma -u <plugin-uri-or-name> -p <preset-uri-or-name>

If no plugin is specified or found, the **interactive browser** opens.

Options:

| Option | |
|---|---|
| `-u, --uri <name>` | plugin URI or name to load |
| `-p, --preset <name>` | preset URI or label to load (after `-u`) |
| `-b, --patchbay` | open the patchbay window at start |
| `-s, --session <dir>` | load the session in `<dir>` at start |
| `-i, --internal` | use the internal engine: one JACK client with an internal graph |
| `--no-pw-jack` | don't start with pw-jack when no JACK server runs but PipeWire
| `-h, --help` | print the help and exit |

`-b`, `-s` and `-i` are not available in the NO-GUI build (yet).

Luma ends when the last plugin is closed (several plugins from the command line or a
session), when the window of a single plugin started with `-u` is closed, or when
the patchbay or the main window is closed. SIGINT and SIGTERM end it cleanly.

---

# Luma as a plugin (VST3 and CLAP)

Luma runs as an effect plugin in a DAW: the whole rack. The LV2 plugins are loaded
and connected in the patchbay, which is the GUI of the plugin, embedded in the window
of the host. The plugin has two audio channels and midi in and out; an empty rack
passes the signal. What is loaded and connected is the state of the plugin: a Luma
session, stored in the project of the host. The latency of the rack (the longest path)
is reported to the host.

The wrapper is [THAP](https://github.com/brummer10/THAP):

```bash
git submodule update --init   # libxputty and THAP
make                          # Luma and the plugins (Luma.vst3 and Luma.clap in ./bin)
make vst3                     # only the VST3 plugin, make clap: only the CLAP plugin
make install-vst3             # to ~/.vst3 (as root: /usr/lib/vst3)
make install-clap             # to ~/.clap (as root: /usr/lib/clap)
```

Notes:

- The GUIs of the plugins in the rack are their own windows, they stay hidden when a
  project is loaded and open from the patchbay. They stay above the patchbay.
- When the host closes or hides the window of the plugin, the GUIs of the plugins that
  were visible are hidden with it (the plugins keep running), and they come back when
  the window of the plugin is shown again.
- Several instances of Luma can run in one host, each with its own rack.
- **Latency report**: the latency of the rack is the latency of the whole graph, the
  longest path to the output, and it is what the patchbay shows. The host is told
  when it changes, when a plugin is loaded or removed, a connection is made or
  removed, or a plugin reports a new latency itself. CLAP: the plugin asks the host
  to restart it (`request_restart`), the host reads the new value in `activate()`;
  the graph keeps running. VST3: the plugin calls `restartComponent` with
  `kLatencyChanged`.
- **Parameters**: the knobs (control ports) of the plugins in the rack are parameters
  of the host, for automation. There is a fixed pool of 64, all hidden and called `-`
  until plugins are loaded: the knobs of a plugin take the next free slots (named
  `Plugin: Knob`), and the host is told. A slot is free again when its plugin is
  removed. Which knob has which slot is saved with the state, so the automation of a
  project finds its knobs again. A knob turned in the GUI of a plugin (or by a preset)
  moves its parameter in the host. CLAP hosts hide the free slots; Reaper's VST3 support
  ignores the hidden flag and lists them all. Not yet: log scales (linear).
- The files that plugins keep in a session (sound fonts, IRs) are part of the state:
  a project with big files has a big state.
- Every instance has its own rack. There is no JACK, the host runs the graph.

---

# Tests

The tests are in `tests/`. The build line of each one is in the head of its file.

| Test | |
|---|---|
| `SessionTest.cpp` | the JSON parser and the session file |
| `PluginStateTest.cpp` | a session directory as the state block of the plugin |
| `InternalGraphTest.cpp` | the internal graph and engine, headless (add `-fsanitize=address,undefined` or `-fsanitize=thread`) |
| `ClapHostTest.cpp` | the CLAP plugin in a minimal host: audio, midi, state, latency, and with `LUMA_GUI=1` the editor |
| `MakeStateBlob.cpp` | makes the state block for `ClapHostTest` from a session directory |

---

# License

BSD-3-Clause

---

# Author

Luma is a compact LV2 host created as a **reference implementation and experimentation platform**.

---

Enjoy summoning your plugins.
