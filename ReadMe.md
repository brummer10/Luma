# Luma

<p align="center">
    <img src="https://github.com/brummer10/Luma/blob/main/luma.png?raw=true" />
</p>

**Luma** is a multi-instance plugin host for Linux. It loads **LV2**, **CLAP**, 
**VST3**, **VST2**, **JSFX** and **LADSPA** plugins, connects them in a patchbay, saves them in sessions, and it runs
as a VST3 / CLAP plugin itself. The host library behind it, [LumaHost](LumaHost/ReadMe.md),
is small and readable, and can be used without Luma.

---

# Highlights

- Multi-instance **LV2 / CLAP / VST3 / VST2 / JSFX / LADSPA** plugin loading, the format is chosen in the browser
- the GUIs of all formats in windows of their own, above the patchbay
- shared UI + worker threads
- preset + state support (state for all formats, presets for LV2)
- MIDI learn to control Parameters 
- **patchbay**: connect the plugins (and other JACK clients) with the mouse
- **sessions**: save and restore all plugins, their state and the connections
- **internal engine**: all plugins in one JACK client, with an internal graph
- **runs as VST3 and CLAP plugin**: a whole rack in a DAW
- headless terminal mode
- debug mode with dummy engine

---

# Features

## Core Hosting

- Multi-instance LV2 / CLAP / VST3 / VST2 / JSFX / LADSPA plugin hosting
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

## Plugin Formats

| | LV2 | CLAP | VST3 |
|---|---|---|---|
| found in | `LV2_PATH` (Lilv) | `CLAP_PATH`, else `~/.clap`, `/usr/lib/clap`, `/usr/local/lib/clap` | `VST3_PATH`, else `~/.vst3`, `/usr/lib/vst3`, `/usr/local/lib/vst3` |
| GUI | X11, GTK2, libxputty | embedded X11 | embedded X11 |
| parameters | control ports | parameters (value) | parameters (normalized 0..1) |
| state | `state.ttl` and its files | `state.clap` | `state.vst3` (processor and controller) |
| presets | yes | - | - |

The folders of CLAP and VST3 are searched below too (vendor folders), a plugin that
is found twice is listed once. A format is scanned when it is chosen the first time.

In the plugin browser (main window and the dock of the patchbay) a **ComboBox** next
to the search entry chooses the format of the list. The info field of the dock shows
class, audio and midi ports, UI type and author for LV2, and class, version, author
and id for CLAP and VST3 (the ports of those exist only in a running instance).

On the command line `-u` takes the URI or name of an LV2 plugin. When no LV2 plugin
has that name, the **id or the name of a CLAP plugin** is tried, then of a **VST3
plugin** (its id is the class id, 32 hex digits, shown in the info field of the dock). The name
has to be unique.

CLAP and VST3 plugins appear in the patchbay like the others: their audio channels
are ports (`in_L`, `in_R`, `out_L` ... , an aux input of VST3 as `in_<name>`), the
event buses are `midi_in` / `midi_out`, and the latency of the plugin is reported to
the graph. Their parameters are the controls Luma offers for automation (see the
plugin version below).

Not supported: CLAP plugins with a floating GUI only, VST3 plugins that change their
buses while running, content scaling of the GUI, transport information (a VST3 plugin
gets a fixed 120 BPM, not playing). The NO-GUI build loads LV2 plugins only.

## LADSPA

LADSPA plugins are searched in `~/.ladspa` and the `ladspa` folders below `/usr/local/lib`
and `/usr/lib`, or in the folders of `LADSPA_PATH`. Their controls are shown in the
parameter window. `ladspa.h` comes from `LumaHost/LadspaHost/` or from the system.

## JSFX

Luma runs JSFX effects through [ysfx](https://github.com/JoepVanlier/ysfx) (Apache-2.0,
submodule `ysfx`, built by `ysfx.mk`, no CMake needed). Effects are searched in
`~/.config/REAPER/Effects`, `~/.jsfx`, `/usr/local/share/jsfx` and `/usr/share/jsfx`,
or in the folders given by `LUMA_JSFX_PATH` (`:` separated). The `Data` folder of an
effect library is expected beside its `Effects` folder.

Effects with `@gfx` show their own interface, the sliders are in the parameter window.
`LUMA_JSFX_VIEW=x11` shows `@gfx` in a plain X11 window instead of a libxputty widget.
`@gfx` needs no GTK, FreeType or Fontconfig: text is drawn with stb_truetype, fonts are
searched by file name in `/usr/share/fonts` (`.ttf`, `.otf`).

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

The GUIs of **CLAP and VST3** plugins are embedded (X11) into a window of Luma, which
works like the one of an LV2 UI: it is shown and hidden with the double click on the
node, it starts hidden or where it was when a session is loaded, and closing the
window of a single plugin started with `-u` ends Luma. The host runs the timers and
file descriptors these GUIs ask for (CLAP: `timer-support`, `posix-fd-support`; VST3:
the run loop of the frame). A plugin that can be resized follows the window, one with
a fixed size keeps it.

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
- the dock at the bottom holds the plugin list with a search entry and the choice of
  the format (LV2, CLAP, VST3), an info field about the selected plugin, and the
  session buttons; a right click on the background opens the session menu (open, save,
  save as)

Open it with `-b`. In the standalone it is the main window: closing it ends Luma.

---

## Sessions

A session is a directory:

```
session.json          the plugins, the connections and the view of the patchbay
plugins/<name>/       the state of every plugin (LV2: state.ttl and the files it refers
                      to; CLAP: state.clap; VST3: state.vst3)
```

It stores every running plugin with its complete state, the connections of the
graph and the view of the patchbay, including whether the GUI of a plugin was
visible and where its window was. A plugin has a `format` (`lv2`, `clap`, `vst3`) and,
for CLAP and VST3, the `path` of its file. A session without a `format` holds LV2
plugins, so sessions from before the other formats load as they did. When the file of
a CLAP or VST3 plugin has moved, the plugin is searched by its id in the folders above. Loading a session starts the plugins again,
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
- THAP (git submodule): the headers of CLAP and VST3 that host and plugin are built
  with (they need no library), and the VST3 / CLAP wrapper of the plugin version
- C++17 compatible compiler

CLAP and VST3 hosting need nothing beyond that. Lilv is needed for LV2 only.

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

`-u` also takes the id or name of a CLAP or VST3 plugin (see Plugin Formats).

If no plugin is specified or found, the **interactive browser** opens.

Options:

| Option | |
|---|---|
| `-u, --uri <name>` | plugin to load: LV2 URI or name, else id or name of a CLAP / VST3 plugin |
| `-p, --preset <name>` | preset URI or label to load (after `-u`, LV2 only) |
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

Luma runs as an effect plugin in a DAW: the whole rack. The plugins are loaded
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

- LV2, CLAP and VST3 plugins can be in the rack, they are loaded as in the standalone.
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
- **Parameters**: the knobs (control ports of LV2, parameters of CLAP and VST3) of the
  plugins in the rack are parameters of the host, for automation. There is a fixed pool of 64, all hidden and called `-`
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

# License

BSD-3-Clause

---

# Author

Luma is a compact LV2 / CLAP / VST3 host created as a **reference implementation and experimentation platform**.

---

Enjoy summoning your plugins.
