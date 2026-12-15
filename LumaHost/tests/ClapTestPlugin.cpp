/*
 * ClapTestPlugin.cpp - a small CLAP plugin for the tests of ClapHost
 *
 *   g++ -std=c++17 -shared -fPIC -ITHAP/clap LumaHost/tests/ClapTestPlugin.cpp -o /tmp/clapt/test.clap
 *
 * Stereo in/out (gain 0.5), a mono sidechain input, a note input and a note
 * output (the input is echoed), a latency of 64 samples, a state of one value.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <clap/clap.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

extern "C" {
// what the plugin saw, read by the test with dlsym
int test_note_ons = 0, test_midi_events = 0, test_process_calls = 0, test_max_frames = 0;
int test_main_thread_calls = 0, test_state_value = 7;
int test_thread_ok = 0, test_thread_bad = 0;
// the GUI
int test_gui_created = 0, test_gui_destroyed = 0, test_gui_shown = 0, test_gui_hidden = 0;
unsigned long test_gui_parent = 0;
int test_gui_w = 0, test_gui_h = 0, test_gui_set_size_calls = 0;
int test_timer_ticks = 0, test_fd_events = 0, test_resize_accepted = -1;
int test_fd_write_end = -1;
// the parameters: 100 Gain (0..1), 101 Mode (stepped 0..3), 102 hidden, 103 read only
double test_gain = 0.5, test_mode = 0.0;
int test_gui_changed = 0;           // the "GUI" changed the gain: sent to the host with the next block
}

static const char* features[] = { CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, nullptr };
static const clap_plugin_descriptor_t desc = {
    CLAP_VERSION, "test.gain", "Test Gain", "test", "", "", "", "1.0", "a test plugin", features };

static const clap_host_t* host_ = nullptr;
static void pa_event(const clap_event_header_t* h);

static uint32_t ap_count(const clap_plugin_t*, bool) { return 2; }
static bool ap_get(const clap_plugin_t*, uint32_t i, bool is_input, clap_audio_port_info_t* info) {
    if (i > 1 || (!is_input && i > 0)) return false;
    std::memset(info, 0, sizeof(*info));
    info->id = i;
    info->channel_count = i == 0 ? 2 : 1;
    info->flags = i == 0 ? CLAP_AUDIO_PORT_IS_MAIN : 0;
    info->port_type = i == 0 ? CLAP_PORT_STEREO : CLAP_PORT_MONO;
    std::snprintf(info->name, sizeof(info->name), "%s", i == 0 ? "Main" : "Sidechain");
    return true;
}
static const clap_plugin_audio_ports_t audio_ports = { ap_count, ap_get };

// outputs: only the main port
static uint32_t ap_count2(const clap_plugin_t* p, bool is_input) { return is_input ? ap_count(p, true) : 1; }
static const clap_plugin_audio_ports_t audio_ports2 = { ap_count2, ap_get };

static uint32_t np_count(const clap_plugin_t*, bool) { return 1; }
static bool np_get(const clap_plugin_t*, uint32_t i, bool, clap_note_port_info_t* info) {
    if (i) return false;
    info->id = 0;
    info->supported_dialects = CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_CLAP;
    info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI;
    std::snprintf(info->name, sizeof(info->name), "Notes");
    return true;
}
static const clap_plugin_note_ports_t note_ports = { np_count, np_get };

static uint32_t lat_get(const clap_plugin_t*) { return 64; }
static const clap_plugin_latency_t latency = { lat_get };

static bool st_save(const clap_plugin_t*, const clap_ostream_t* s) {
    char b[32];
    int n = std::snprintf(b, sizeof(b), "%d", test_state_value);
    return s->write(s, b, n) == n;
}
static bool st_load(const clap_plugin_t*, const clap_istream_t* s) {
    char b[32] = {0};
    int64_t n = s->read(s, b, sizeof(b) - 1);
    if (n <= 0) return false;
    test_state_value = std::atoi(b);
    return true;
}
static const clap_plugin_state_t state = { st_save, st_load };

static bool p_init(const clap_plugin_t*) { return true; }
static void p_destroy(const clap_plugin_t* p) { delete p; }
static bool p_activate(const clap_plugin_t*, double, uint32_t, uint32_t maxf) {
    test_max_frames = (int)maxf;
    host_->request_callback(host_);       // the host calls on_main_thread() from its main loop
    return true;
}
static void p_deactivate(const clap_plugin_t*) {}
static bool p_start(const clap_plugin_t*) { return true; }
static void p_stop(const clap_plugin_t*) {}
static void p_reset(const clap_plugin_t*) {}
static const clap_host_thread_check_t* tc() {
    return (const clap_host_thread_check_t*)host_->get_extension(host_, CLAP_EXT_THREAD_CHECK);
}
static void p_main(const clap_plugin_t*) {
    ++test_main_thread_calls;
    if (tc() && tc()->is_main_thread(host_) && !tc()->is_audio_thread(host_)) ++test_thread_ok;
    else ++test_thread_bad;
}

static clap_process_status p_process(const clap_plugin_t*, const clap_process_t* pr) {
    ++test_process_calls;
    if (tc() && tc()->is_audio_thread(host_) && !tc()->is_main_thread(host_)) ++test_thread_ok;
    else ++test_thread_bad;
    // the events first: the parameters of the host and the notes
    const uint32_t n = pr->in_events->size(pr->in_events);
    for (uint32_t i = 0; i < n; ++i) pa_event(pr->in_events->get(pr->in_events, i));
    // the GUI changed the gain: tell the host
    if (test_gui_changed) {
        test_gui_changed = 0;
        clap_event_param_value_t e;
        std::memset(&e, 0, sizeof(e));
        e.header.size = sizeof(e); e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        e.header.type = CLAP_EVENT_PARAM_VALUE;
        e.param_id = 100; e.note_id = -1; e.port_index = -1; e.channel = -1; e.key = -1;
        e.value = test_gain;
        pr->out_events->try_push(pr->out_events, &e.header);
    }
    // the main ports in/out: the gain
    for (uint32_t c = 0; c < pr->audio_outputs[0].channel_count; ++c)
        for (uint32_t i = 0; i < pr->frames_count; ++i)
            pr->audio_outputs[0].data32[c][i] = pr->audio_inputs[0].data32[c][i] * (float)test_gain;
    // the notes: count them and echo them as MIDI
    for (uint32_t i = 0; i < n; ++i) {
        const clap_event_header_t* h = pr->in_events->get(pr->in_events, i);
        if (h->type == CLAP_EVENT_MIDI) {
            ++test_midi_events;
            if ((((const clap_event_midi_t*)h)->data[0] & 0xF0) == 0x90) ++test_note_ons;
            pr->out_events->try_push(pr->out_events, h);
        } else if (h->type == CLAP_EVENT_NOTE_ON) {
            ++test_note_ons;
            pr->out_events->try_push(pr->out_events, h);
        } else if (h->type == CLAP_EVENT_NOTE_OFF) {
            pr->out_events->try_push(pr->out_events, h);
        }
    }
    return CLAP_PROCESS_CONTINUE;
}

static const clap_host_gui_t* host_gui() {
    return (const clap_host_gui_t*)host_->get_extension(host_, CLAP_EXT_GUI);
}
static const clap_host_timer_support_t* host_timer() {
    return (const clap_host_timer_support_t*)host_->get_extension(host_, CLAP_EXT_TIMER_SUPPORT);
}
static const clap_host_posix_fd_support_t* host_fd() {
    return (const clap_host_posix_fd_support_t*)host_->get_extension(host_, CLAP_EXT_POSIX_FD_SUPPORT);
}

static clap_id timer_id = 0;
static int fd_pipe[2] = {-1, -1};

static bool g_supported(const clap_plugin_t*, const char* api, bool floating) {
    return !floating && !std::strcmp(api, CLAP_WINDOW_API_X11);
}
static bool g_create(const clap_plugin_t*, const char*, bool) {
    ++test_gui_created;
    host_timer()->register_timer(host_, 20, &timer_id);
    if (pipe(fd_pipe) == 0) {
        host_fd()->register_fd(host_, fd_pipe[0], CLAP_POSIX_FD_READ);
        test_fd_write_end = fd_pipe[1];
    }
    test_gui_w = 320; test_gui_h = 200;
    return true;
}
static void g_destroy(const clap_plugin_t*) {
    ++test_gui_destroyed;
    host_timer()->unregister_timer(host_, timer_id);
    if (fd_pipe[0] >= 0) {
        host_fd()->unregister_fd(host_, fd_pipe[0]);
        close(fd_pipe[0]); close(fd_pipe[1]);
        fd_pipe[0] = fd_pipe[1] = -1;
        test_fd_write_end = -1;
    }
}
static bool g_scale(const clap_plugin_t*, double) { return true; }
static bool g_get_size(const clap_plugin_t*, uint32_t* w, uint32_t* h) { *w = test_gui_w; *h = test_gui_h; return true; }
static bool g_can_resize(const clap_plugin_t*) { return true; }
static bool g_hints(const clap_plugin_t*, clap_gui_resize_hints_t*) { return false; }
static bool g_adjust(const clap_plugin_t*, uint32_t* w, uint32_t* h) { *w -= *w % 10; *h -= *h % 10; return true; }
static bool g_set_size(const clap_plugin_t*, uint32_t w, uint32_t h) {
    ++test_gui_set_size_calls; test_gui_w = (int)w; test_gui_h = (int)h; return true;
}
static bool g_set_parent(const clap_plugin_t*, const clap_window_t* w) {
    if (std::strcmp(w->api, CLAP_WINDOW_API_X11)) return false;
    test_gui_parent = w->x11;
    return true;
}
static bool g_transient(const clap_plugin_t*, const clap_window_t*) { return false; }
static void g_title(const clap_plugin_t*, const char*) {}
static bool g_show(const clap_plugin_t*) { ++test_gui_shown; return true; }
static bool g_hide(const clap_plugin_t*) { ++test_gui_hidden; return true; }
static const clap_plugin_gui_t gui_ext = { g_supported, nullptr, g_create, g_destroy, g_scale, g_get_size,
    g_can_resize, g_hints, g_adjust, g_set_size, g_set_parent, g_transient, g_title, g_show, g_hide };

static void t_on_timer(const clap_plugin_t*, clap_id) {
    ++test_timer_ticks;
    if (test_timer_ticks == 3)                          // the plugin wants a bigger GUI
        test_resize_accepted = host_gui()->request_resize(host_, 500, 400) ? 1 : 0;
}
static const clap_plugin_timer_support_t timer_ext = { t_on_timer };

static void t_on_fd(const clap_plugin_t*, int fd, clap_posix_fd_flags_t) {
    char b[16];
    if (read(fd, b, sizeof(b)) > 0) ++test_fd_events;
}
static const clap_plugin_posix_fd_support_t fd_ext = { t_on_fd };

static uint32_t pa_count(const clap_plugin_t*) { return 4; }
static bool pa_info(const clap_plugin_t*, uint32_t i, clap_param_info_t* info) {
    std::memset(info, 0, sizeof(*info));
    switch (i) {
    case 0:
        info->id = 100; info->flags = CLAP_PARAM_IS_AUTOMATABLE;
        std::snprintf(info->name, sizeof(info->name), "Gain");
        std::snprintf(info->module, sizeof(info->module), "Main");
        info->min_value = 0; info->max_value = 1; info->default_value = 0.5;
        return true;
    case 1:
        info->id = 101; info->flags = CLAP_PARAM_IS_AUTOMATABLE | CLAP_PARAM_IS_STEPPED;
        std::snprintf(info->name, sizeof(info->name), "Mode");
        info->min_value = 0; info->max_value = 3; info->default_value = 0;
        return true;
    case 2:
        info->id = 102; info->flags = CLAP_PARAM_IS_HIDDEN;
        std::snprintf(info->name, sizeof(info->name), "Internal");
        info->min_value = 0; info->max_value = 1;
        return true;
    case 3:
        info->id = 103; info->flags = CLAP_PARAM_IS_READONLY;
        std::snprintf(info->name, sizeof(info->name), "Meter");
        info->min_value = 0; info->max_value = 1;
        return true;
    }
    return false;
}
static bool pa_get(const clap_plugin_t*, clap_id id, double* v) {
    if (id == 100) { *v = test_gain; return true; }
    if (id == 101) { *v = test_mode; return true; }
    return false;
}
static bool pa_text(const clap_plugin_t*, clap_id, double v, char* out, uint32_t n) {
    std::snprintf(out, n, "%g", v); return true;
}
static bool pa_value(const clap_plugin_t*, clap_id, const char* t, double* v) { *v = std::atof(t); return true; }
static void pa_event(const clap_event_header_t* h) {
    if (h->type != CLAP_EVENT_PARAM_VALUE) return;
    auto* e = (const clap_event_param_value_t*)h;
    if (e->param_id == 100) test_gain = e->value;
    if (e->param_id == 101) test_mode = e->value;
}
static void pa_flush(const clap_plugin_t*, const clap_input_events_t* in, const clap_output_events_t*) {
    for (uint32_t i = 0; i < in->size(in); ++i) pa_event(in->get(in, i));
}
static const clap_plugin_params_t params_ext = { pa_count, pa_info, pa_get, pa_text, pa_value, pa_flush };

// what the "GUI" does: change the gain, the host learns it with the next block
extern "C" void test_gui_set_gain(double v) { test_gain = v; test_gui_changed = 1; }
// a change the plugin tells only by rescan (values), as after loading a state
extern "C" void test_rescan_gain(double v) {
    test_gain = v;
    auto* hp = (const clap_host_params_t*)host_->get_extension(host_, CLAP_EXT_PARAMS);
    hp->rescan(host_, CLAP_PARAM_RESCAN_VALUES);
}

static const void* p_ext(const clap_plugin_t*, const char* id) {
    if (!std::strcmp(id, CLAP_EXT_PARAMS)) return &params_ext;
    if (!std::strcmp(id, CLAP_EXT_GUI)) return &gui_ext;
    if (!std::strcmp(id, CLAP_EXT_TIMER_SUPPORT)) return &timer_ext;
    if (!std::strcmp(id, CLAP_EXT_POSIX_FD_SUPPORT)) return &fd_ext;
    if (!std::strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &audio_ports2;
    if (!std::strcmp(id, CLAP_EXT_NOTE_PORTS)) return &note_ports;
    if (!std::strcmp(id, CLAP_EXT_LATENCY)) return &latency;
    if (!std::strcmp(id, CLAP_EXT_STATE)) return &state;
    return nullptr;
}

static uint32_t f_count(const clap_plugin_factory_t*) { return 1; }
static const clap_plugin_descriptor_t* f_desc(const clap_plugin_factory_t*, uint32_t i) { return i ? nullptr : &desc; }
static const clap_plugin_t* f_create(const clap_plugin_factory_t*, const clap_host_t* host, const char* id) {
    if (std::strcmp(id, desc.id)) return nullptr;
    host_ = host;
    auto* p = new clap_plugin_t{ &desc, nullptr, p_init, p_destroy, p_activate, p_deactivate,
                                 p_start, p_stop, p_reset, p_process, p_ext, p_main };
    return p;
}
static const clap_plugin_factory_t factory = { f_count, f_desc, f_create };

static bool e_init(const char*) { return true; }
static void e_deinit() {}
static const void* e_factory(const char* id) { return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) ? nullptr : &factory; }

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry = { CLAP_VERSION, e_init, e_deinit, e_factory };
