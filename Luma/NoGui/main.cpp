
/*
 * main.cpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

/****************************************************************
        main.cpp - a minimal CLI interface for Luma

****************************************************************/

#include "MultiHost.hpp"
#include "LV2Host.hpp"
#include "ClapHost.hpp"
#include "Vst3Host.hpp"
#include "Vst2Host.hpp"
#include "JsfxHost.hpp"
#include "LadspaHost.hpp"
#include "HostConsole.h"
#include "JackEngine.hpp"
#include "../PwJack.h"
#ifndef NOGUI
#include "X11UiBackend.cpp"
#include "StubGuiBackend.cpp"
#if defined(HAVE_GTK2)
#include "GTK2UiBackend.cpp"
#endif
#endif

#include <iostream>
#include <iomanip>
#include <vector>
#include <string>
#include <algorithm>
#include <sstream>
#include <limits>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <cstdlib>
#include <atomic>
#include <sys/signalfd.h>
#include <csignal>
#include <unistd.h>
#include <sys/select.h>
#include <fcntl.h>
#include <cctype>
#include <map>

MultiHost mh;

std::atomic<bool> shutdown{false};
std::atomic<bool> plugin_closed{false};     // set by the UI thread of MultiHost
bool run = true;
int signal_fd = -1;

struct AltScreenGuard {
    AltScreenGuard() {
        std::cout << "\033[?1049h" << "\033[H" << std::flush;
    }
    ~AltScreenGuard() {
        std::cout << "\033[?1049l" << std::flush;
    }
};

enum InputKey {
    KEY_NONE,
    KEY_ENTER,
    KEY_UP,
    KEY_DOWN,
    KEY_BACKSPACE,
    KEY_QUIT,
    KEY_DIGIT,
    KEY_TAB
};

struct KeyResult {
    InputKey key = KEY_NONE;
    int digit = -1;
    char ch = 0;
};

class RawTerminal {
    termios old{};
public:
    RawTerminal() {
        tcgetattr(STDIN_FILENO, &old);
        termios raw = old;
        raw.c_lflag &= ~(ICANON | ECHO);
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    }
    ~RawTerminal() {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
    }
};


KeyResult read_key()
{
    fd_set rfds;

    for (;;) {
        FD_ZERO(&rfds);
        FD_SET(STDIN_FILENO, &rfds);
        FD_SET(signal_fd, &rfds);

        int maxfd = std::max(STDIN_FILENO, signal_fd) + 1;
        int r = select(maxfd, &rfds, nullptr, nullptr, nullptr);

        if (r < 0) {
            if (errno == EINTR) continue;
            perror("select");
            return {};
        }

        if (FD_ISSET(signal_fd, &rfds)) {
            struct signalfd_siginfo fdsi;
            ssize_t s = read(signal_fd, &fdsi, sizeof(fdsi));
            if (s == sizeof(fdsi)) {
                if (fdsi.ssi_signo == SIGINT || fdsi.ssi_signo == SIGTERM ||
                        fdsi.ssi_signo == SIGHUP || fdsi.ssi_signo == SIGQUIT) {
                    shutdown.store(true, std::memory_order_release);
                    //mh.shutdown_all();
                    //fprintf(stderr, "ctrl+c received\n");
                    return { KEY_QUIT, -1 };
                }
            }
        }

        if (FD_ISSET(STDIN_FILENO, &rfds)) {
            char c;
            if (read(STDIN_FILENO, &c, 1) != 1) return {};

            if (c == '\t') return { KEY_TAB, -1 };
            if (c == '\n') return { KEY_ENTER, -1 };
            if (c == 127 || c == '\b') return { KEY_BACKSPACE, -1 };
            if (c == 'q' || c == 'Q') return { KEY_QUIT, -1 };
            if (isdigit(c)) return { KEY_DIGIT, c - '0' };
            if (std::isprint(c)) return { KEY_NONE, -1, c };

            if (c == '\033') {
                char seq[2];
                if (read(STDIN_FILENO, &seq[0], 1) != 1) return {};
                if (read(STDIN_FILENO, &seq[1], 1) != 1) return {};

                if (seq[0] == '[') {
                    if (seq[1] == 'A') return { KEY_UP, -1 };
                    if (seq[1] == 'B') return { KEY_DOWN, -1 };
                }
            }
        }
    }
}

int get_terminal_width() {
    struct winsize w{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) != -1 && w.ws_col > 0)
        return w.ws_col;

    const char* cols = std::getenv("COLUMNS");
    if (cols) return std::atoi(cols);

    return 80;
}

std::string ellipsize_middle(const std::string& s, size_t max_len) {
    if (s.size() <= max_len) return s;
    if (max_len <= 3) return s.substr(0, max_len);

    size_t keep = max_len - 3;
    size_t left = keep / 2;
    size_t right = keep - left;

    return s.substr(0, left) + "..." +
           s.substr(s.size() - right);
}

static int last_drawn_lines = 0;

static void clear_previous_output() {
    if (last_drawn_lines <= 0) return;
    // move cursor up
    std::cout << "\033[" << last_drawn_lines << "A";
    // clear to end of screen
    std::cout << "\033[J";
    last_drawn_lines = 0;
}

static void blue() {
    std::cout << "\033[1;34m";
}

static void red() {
    std::cout << "\033[1;31m";
}

static void clear_color() {
    std::cout << "\033[0m";
}

static std::vector<InfoPair> filter_matches(
    const std::vector<InfoPair>& all, const std::string& search) {

    if (search.empty()) return all;
    std::vector<InfoPair> result;
    std::string needle = search;
    std::transform(needle.begin(), needle.end(), needle.begin(), ::tolower);
    for (auto& m : all) {
        std::string hay = m.label;
        std::transform(hay.begin(), hay.end(), hay.begin(), ::tolower);
        if (hay.find(needle) != std::string::npos)
            result.push_back(m);
    }
    return result;
}

// wait until the running plugin is closed: by "quit" in the console or by a signal
static void wait_for_plugin() {
    while (!plugin_closed.load()) {
        struct signalfd_siginfo fdsi;
        if (!shutdown.load() && read(signal_fd, &fdsi, sizeof(fdsi)) == sizeof(fdsi)) {
            shutdown.store(true);
            run = false;
            HostActions::global().close_all();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

static constexpr int PICK_QUIT = -2;
static constexpr int PICK_SWITCH = -3;     // Tab: the list of the next format

static PluginFormat next_format(PluginFormat f) {
    return f == PluginFormat::LV2 ? PluginFormat::CLAP
         : f == PluginFormat::CLAP ? PluginFormat::VST3
         : f == PluginFormat::VST3 ? PluginFormat::VST2
         : f == PluginFormat::VST2 ? PluginFormat::JSFX
         : f == PluginFormat::JSFX ? PluginFormat::LADSPA : PluginFormat::LV2;
}

// the line which shows the formats, the one of the list in brackets
static void print_formats(PluginFormat f) {
    const std::pair<PluginFormat, const char*> formats[] = {
        {PluginFormat::LV2, "LV2"}, {PluginFormat::CLAP, "CLAP"}, {PluginFormat::VST3, "VST3"},
        {PluginFormat::VST2, "VST2"}, {PluginFormat::JSFX, "JSFX"},
        {PluginFormat::LADSPA, "LADSPA"}};
    for (const auto& e : formats) {
        if (e.first == f) { blue(); std::cout << "[" << e.second << "] "; clear_color(); }
        else std::cout << " " << e.second << "  ";
    }
    std::cout << "  Tab switches\n";
}

// returns selected index, -1 if none selected, PICK_QUIT, or PICK_SWITCH when
// format is given (the list of plugins of this format) and Tab was pressed
int pager_print(const std::vector<InfoPair>& matches, bool allow_default,
                const PluginFormat* format = nullptr) {

    if (matches.empty() && !format) return -1;

    const int term_width = get_terminal_width();
    const int max_col_width = 30;
    RawTerminal raw;
    std::string number_buffer;
    int selected_index = -1;
    std::string search_buffer;
    size_t index = 0;

    while (true) {
        if (!number_buffer.empty()) {
            try {
                selected_index = std::stoi(number_buffer);
            } catch (...) {
                selected_index = -1;
            }
        } else {
            selected_index = -1;
        }
        auto filtered = filter_matches(matches, search_buffer);
        clear_previous_output();
        if (filtered.empty()) {
            red();
            std::cout << "No matches for: " << search_buffer << "\n";
            clear_color();
            last_drawn_lines = 1;
        }

        // --- layout calc ---
        size_t longest = 0;
        for (auto& m : filtered)
            longest = std::max(longest, ellipsize_middle(m.label, max_col_width).size());

        const int col_width = std::min<int>(longest + 8, max_col_width + 8);
        int cols = std::max(1, term_width / col_width);
        const int rows = 10;
        const int per_page = rows * cols;
        if (index >= filtered.size()) index = 0;
        size_t end = std::min(index + per_page, filtered.size());
        size_t count = end - index;
        size_t r = (count + cols - 1) / cols;
        int drawn = 0;
        // --- print grid ---
        for (size_t row = 0; row < r; ++row) {
            for (int col = 0; col < cols; ++col) {
                size_t i = index + row + col * r;
                if (i >= end) continue;
                std::string label = ellipsize_middle(filtered[i].label, max_col_width);
                std::ostringstream cell;
                cell << "[" << i << "] " << label;
                if ((int)i == selected_index) std::cout << "\033[7m";
                std::cout << std::left << std::setw(col_width) << cell.str();
                if ((int)i == selected_index) std::cout << "\033[0m";
            }
            std::cout << "\n";
            drawn++;
        }

        std::cout << "\n↑/↓ scroll | Number select | ENTER confirm | q quit\n";
        std::cout << "Search: /" << search_buffer << "\n";

        if (!number_buffer.empty())
            std::cout << "Selection: " << number_buffer << "\n";
        else
            std::cout << "Selection: _\n";

        drawn += 4;
        if (format) {
            print_formats(*format);
            drawn++;
        }
        last_drawn_lines = drawn;

        KeyResult k = read_key();

        // ---- quit ----
        if (k.key == KEY_QUIT) {
            clear_previous_output();
            return PICK_QUIT;
        }

        if (k.key == KEY_TAB) {
            if (!format) continue;
            clear_previous_output();
            return PICK_SWITCH;
        }

        // ---- search input ----
        if (k.ch != 0) {
            search_buffer += k.ch;
            number_buffer.clear();
            index = 0;
            continue;
        }

        if (k.key == KEY_BACKSPACE) {
            if (!search_buffer.empty()) {
                search_buffer.pop_back();
                index = 0;
                continue;
            }
            if (!number_buffer.empty()) {
                number_buffer.pop_back();
                continue;
            }
        }

        // ---- digit selection ----
        if (k.key == KEY_DIGIT) {
            number_buffer += char('0' + k.digit);
            continue;
        }

        // ---- confirm ----
        if (k.key == KEY_ENTER) {

            if (!number_buffer.empty()) {
                int n = std::stoi(number_buffer);
                if (n >= 0 && n < (int)filtered.size())
                {
                    // map back to original vector
                    auto& selected = filtered[n];
                    for (size_t i = 0; i < matches.size(); ++i)
                        if (matches[i].uri == selected.uri)
                            return i;
                }
                number_buffer.clear();
                continue;
            }

            if (allow_default && index == 0)
                return -1;

            if (index + per_page < filtered.size())
                index += per_page;

            continue;
        }

        // ---- scroll ----
        if (k.key == KEY_DOWN) {
            if (index + per_page < filtered.size())
                index += per_page;
        }

        if (k.key == KEY_UP) {
            if (index >= (size_t)per_page)
                index -= per_page;
        }
    }
}

int print_centered(const std::vector<std::string>& lines, int term_width) {
    size_t max_len = 0;
    for (const auto& l : lines)
        max_len = std::max(max_len, l.size());

    int pad = (term_width - (int)max_len) / 2;
    if (pad < 0) pad = 0;

    for (const auto& line : lines) {
        std::cout << std::string(pad, ' ') << line << "\n";
    }
    return pad;
}

// remove the "Found n Plugins" line above the list
static void clear_found_line() {
    last_drawn_lines = 1;
    clear_previous_output();
}

// CLAP, VST3, VST2, JSFX and LADSPA: pick one of the plugins matching name and run it, or switch to
// the next format. False when the user left the list or nothing was found, the
// program ends then.
static bool run_plugin(PluginFormat& format, std::string& name, int pad) {
    std::vector<InfoPair> all;
    std::map<std::string, std::string> paths;
    auto add = [&](const std::string& id, const std::string& label, const std::string& path) {
        if (paths.emplace(id, path).second) all.push_back({id, label});
    };
    if (format == PluginFormat::CLAP)
        for (const auto& c : ClapScanner().scan()) add(c.id, c.name, c.path);
    else if (format == PluginFormat::VST3)
        for (const auto& c : Vst3Scanner().scan()) add(c.id, c.name, c.path);
    else if (format == PluginFormat::VST2)
        for (const auto& c : Vst2Scanner().scan()) add(c.id, c.name, c.path);
    else if (format == PluginFormat::JSFX)
        for (const auto& c : JsfxScanner().scan()) add(c.id, c.name, c.path);
    else
        for (const auto& c : LadspaScanner().scan()) add(c.id, c.name, c.path);

    // without a name (also: back after "quit") the list is shown, even for one plugin
    const bool named = !name.empty();
    std::vector<InfoPair> matches;
    for (const auto& m : all)
        if (m.uri == name) matches.push_back(m);            // the exact id
    if (matches.empty()) matches = filter_matches(all, name);
    name.clear();
    if (named && matches.empty()) {
        red();
        std::cerr << "No plugin found\n";
        clear_color();
        return false;
    }

    blue();
    std::cout << std::string(pad, ' ') << "Found " << matches.size() << " Plugins:\n";
    clear_color();
    const int choice = named && matches.size() == 1 ? 0 : pager_print(matches, false, &format);
    if (choice == PICK_SWITCH) {
        clear_found_line();
        format = next_format(format);
        return true;
    }
    if (choice < 0) return false;
    last_drawn_lines += 1;
    clear_previous_output();
    blue();
    std::cout << std::string(pad, ' ') << "Selected: " << matches[choice].label << "\n";
    clear_color();

    const PluginRef ref{format, matches[choice].uri, paths[matches[choice].uri]};
    IPluginInstance* host = nullptr;
    if (format == PluginFormat::CLAP) {
        ClapHost* clap = mh.create_instance<ClapHost>();
        clap->set_main_thread_runner([](std::function<bool()> f) { return mh.invoke(std::move(f)); });
        host = clap;
    } else if (format == PluginFormat::VST3) {
        host = mh.create_instance<Vst3Host>();
    } else if (format == PluginFormat::LADSPA) {
        LadspaHost* ls = mh.create_instance<LadspaHost>();
        ls->set_main_thread_runner([](std::function<bool()> f) { return mh.invoke(std::move(f)); });
        host = ls;
    } else if (format == PluginFormat::JSFX) {
        JsfxHost* js = mh.create_instance<JsfxHost>();
        js->set_main_thread_runner([](std::function<bool()> f) { return mh.invoke(std::move(f)); });
        host = js;
    } else {
        Vst2Host* v2 = mh.create_instance<Vst2Host>();
        v2->set_main_thread_runner([](std::function<bool()> f) { return mh.invoke(std::move(f)); });
        host = v2;
    }
    host->set_engine(std::make_unique<JackEngine>());
    plugin_closed.store(false);
    // load in the thread which later runs the plugin
    const bool ok = mh.invoke([host, &ref]() {
        if (!host->load(ref) || !host->initUi()) return false;
        host->setRun();
        return true;
    });
    if (!ok) {
        std::cout << "ERROR: Fail to instantiate " << ref.id << "\n";
        return false;
    }
    HostConsole(HostActions::global()).run(plugin_closed, signal_fd, shutdown);
    return !shutdown.load();
}

int main(int argc, char *argv[]) {
    pwjack::maybe_restart(argc, argv, false);   // no JACK server, but PipeWire: use pw-jack
    // the JACK server went away: end like for SIGTERM
    JackEngine::on_server_shutdown = []() { kill(getpid(), SIGTERM); };

    #ifndef NOGUI
    if (0 == XInitThreads())
        std::cerr << "Warning: XInitThreads() failed\n";
    #endif
    PluginFormat format = PluginFormat::LV2;
    std::string uri;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--lv2") format = PluginFormat::LV2;
        else if (arg == "--clap") format = PluginFormat::CLAP;
        else if (arg == "--vst3") format = PluginFormat::VST3;
        else if (arg == "--vst2") format = PluginFormat::VST2;
        else if (arg == "--jsfx") format = PluginFormat::JSFX;
        else if (arg == "--ladspa") format = PluginFormat::LADSPA;
        else if (arg == "-h" || arg == "--help") {
            std::cout << "Usage: " << argv[0] << " [--lv2|--clap|--vst3|--vst2|--jsfx|--ladspa] [name or id]\n"
                      << "Tab in the plugin list switches between LV2, CLAP, VST3, VST2, JSFX and LADSPA\n";
            return 0;
        } else if (arg != "--no-pw-jack") uri = arg;
    }
    std::string preset_uri;
    std::string preset_label;

    #ifndef DEBUG
    AltScreenGuard screen;
    #endif

    sigset_t mask;
    sigemptyset(&mask);

    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGHUP);
    sigaddset(&mask, SIGQUIT);

    if (sigprocmask(SIG_BLOCK, &mask, nullptr) == -1) {
        perror("sigprocmask");
        return 1;
    }

    signal_fd = signalfd(-1, &mask, SFD_NONBLOCK);
    if (signal_fd == -1) {
        perror("signalfd");
        return 1;
    }

    std::vector<std::string> logo = {
        " ╦  ╦ ╦ ╔╦╗ ╔═╗ ",
        " ║  ║ ║ ║║║ ╠═╣ ",
        " ╚═╝╚═╝ ╝ ╚ ╝ ╚ "
    };
    int tw = get_terminal_width();
    blue();
    int pad = print_centered(logo, tw);
    clear_color();

mh.on_empty = []() { plugin_closed.store(true); };

while (run) {
    if (format != PluginFormat::LV2) {
        if (!run_plugin(format, uri, pad)) break;
        continue;
    }

    LV2Host* host = mh.create_instance<LV2Host>();
    host->set_engine(std::make_unique<JackEngine>());
    #ifndef NOGUI
    host->register_ui_backend(std::make_shared<X11UiBackend>());
    host->register_ui_backend(std::make_shared<StubGuiBackend>());
    #if defined(HAVE_GTK2)
    host->register_ui_backend(std::make_shared<Gtk2UiBackend>());
    #endif
    #endif
    
    // without a name (also: back after "quit") the list is shown, even for one plugin
    const bool named = !uri.empty();
    auto matches = host->find_plugin_matches(uri);
    if (named && matches.empty()) {
        red();
        std::cerr << "No plugin found\n"; 
        clear_color();
        host->closeHost();
        std::cout << "\033[?1049l";
        return 1;
    }

    blue();
    std::string fm =  "Found " + std::to_string(matches.size()) + " Plugins:\n";
    std::cout << std::string(pad, ' ') << fm;
    clear_color();

    const int pchoice = named && matches.size() == 1 ? 0 : pager_print(matches, false, &format);
    if (pchoice == PICK_SWITCH) {
        clear_found_line();
        // the host was only used for the list
        mh.invoke([host]() { host->closeHost(); return true; });
        uri = "";
        format = next_format(format);
        continue;
    }

    if (pchoice >= 0) {
        last_drawn_lines += 1;
        clear_previous_output();
        last_drawn_lines = 0;
        std::string sel =  "Selected: " + matches[pchoice].label ;
        blue();
        std::cout << std::string(pad, ' ') << sel;
        clear_color();
        std::cout << "\n";
        uri = matches[pchoice].uri;
    } else {
        // only request shutdown when not already removed from MultiHost (ctrl+c)
        if (!shutdown.load()) host->request_shutdown();
        break;
    }

    if (!host->load({PluginFormat::LV2, uri, ""})) {
        std::cout << "ERROR: Fail to instantiate " << uri << "\n";
        uri = "";
        continue;
    }

    auto presets = host->get_presets(uri.c_str());

    if (!presets.empty()) {
        int choice = -1;
        std::string pset = "Found " + std::to_string(presets.size()) + " presets:";
        blue();
        std::cout << std::string(pad, ' ') << pset;
        clear_color();
        std::cout << "\n";
        last_drawn_lines += 1;
        choice = pager_print(presets, true);
        if (choice >= 0 && choice < static_cast<int>(presets.size())) {
            clear_previous_output();
            preset_uri = presets[choice].uri;
            preset_label = presets[choice].label;
            std::string prset =  "Loading preset: " + presets[choice].label;
            blue();
            std::cout << std::string(pad, ' ') << prset << "\n";
            clear_color();
        } else if (choice == -2) {
            clear_previous_output();
            // only request shutdown when not already removed from MultiHost (ctrl+c)
            if (!shutdown.load()) host->request_shutdown();
            break;
        }
    }
    clear_previous_output();
    std::cout << std::flush;
    if (!preset_uri.empty()) host->applyPreset(preset_uri, preset_label);
    if (!host->initUi()) return 1;

    // ask before setRun(): from then on the UI thread may close and delete the host
    const bool nogui = host->is_nogui();
    plugin_closed.store(false);
    host->setRun();
    uri = "";
    preset_uri = "";
    preset_label = "";
    if (nogui) wait_for_plugin();

    //host.run_ui_loop();
}
    mh.shutdown_all();
    if (signal_fd != -1) close(signal_fd);
    std::cout << "Exit" << std::endl;
    return 0;
}
