
/*
 * HostConsole.h
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <atomic>
#include <cctype>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include "HostActions.hpp"

/****************************************************************
    HostConsole.h - the console for CLAP and VST3 plugins without GUI.

    The counterpart of NoGuiBackend (which is the one of LV2), it
    talks to the running plugin over HostActions. The parameters are
    numbered in the order of the list, the port ids of CLAP and VST3
    are no numbers a person wants to type.
****************************************************************/

class HostConsole {
public:
    explicit HostConsole(HostActions& a) : actions(a) {}

    // until the plugin is closed: by "quit" or by a signal (then signalled is set)
    void run(const std::atomic<bool>& closed, int signal_fd, std::atomic<bool>& signalled) {
        help();
        bool read_stdin = true;
        std::string buffer;
        while (!closed.load()) {
            fd_set set;
            FD_ZERO(&set);
            FD_SET(signal_fd, &set);
            if (read_stdin) FD_SET(STDIN_FILENO, &set);
            timeval tv{0, 50000};
            const int max_fd = signal_fd > STDIN_FILENO ? signal_fd : STDIN_FILENO;
            if (select(max_fd + 1, &set, nullptr, nullptr, &tv) <= 0) continue;

            signalfd_siginfo info;
            if (FD_ISSET(signal_fd, &set) && read(signal_fd, &info, sizeof(info)) == sizeof(info)) {
                signalled.store(true);
                actions.close_all();
            }
            if (read_stdin && FD_ISSET(STDIN_FILENO, &set)) {
                char chunk[256];
                const ssize_t n = read(STDIN_FILENO, chunk, sizeof(chunk));
                if (n <= 0) { read_stdin = false; continue; }   // no console: run until a signal
                buffer.append(chunk, n);
                for (size_t end; (end = buffer.find('\n')) != std::string::npos; buffer.erase(0, end + 1))
                    command(buffer.substr(0, end));
            }
        }
    }

private:
    HostActions& actions;

    static void help() {
        std::cout <<
        "\nNoGui Console Commands:\n"
        "  list [text]       - show parameters (only those with text in the name)\n"
        "  set <i> <value>   - set parameter\n"
        "  quit              - exit\n\n" << std::flush;
    }

    static std::string lower(std::string s) {
        for (char& c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    }

    static void print(size_t i, const HostActions::CtrlInfo& c, float value) {
        std::cout << i << ": " << (c.group.empty() ? "" : c.group + "/") << c.name
                  << " = " << value << " min " << c.min << " / max " << c.max << "\n";
    }

    void command(const std::string& line) {
        std::istringstream in(line);
        std::string cmd;
        in >> cmd;
        if (cmd.empty()) return;
        if (cmd == "quit") { actions.close_all(); return; }

        const auto plugins = actions.controls();
        if (plugins.empty()) return;
        const auto& p = plugins.front();        // the console runs one plugin

        if (cmd == "list") {
            std::string text;
            std::getline(in >> std::ws, text);
            text = lower(text);
            for (size_t i = 0; i < p.controls.size(); ++i) {
                const auto& c = p.controls[i];
                if (!text.empty() && lower(c.group + "/" + c.name).find(text) == std::string::npos)
                    continue;
                print(i, c, actions.get_control(p.name, c.port));
            }
        } else if (cmd == "set") {
            size_t i;
            float value;
            if (in >> i >> value && i < p.controls.size()) {
                const auto& c = p.controls[i];
                actions.set_control(p.name, c.port, value);
                print(i, c, actions.get_control(p.name, c.port));
            } else {
                std::cout << "usage: set <i> <value>\n";
            }
        } else {
            help();
        }
        std::cout << std::flush;
    }
};
