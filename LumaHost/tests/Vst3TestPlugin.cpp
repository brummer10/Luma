/*
 * Vst3TestPlugin.cpp - a small VST3 plugin for the tests of Vst3Host
 *
 *   mkdir -p /tmp/vst3t/Test.vst3/Contents/x86_64-linux
 *   g++ -std=c++17 -shared -fPIC -ITHAP/vst3 LumaHost/tests/Vst3TestPlugin.cpp \
 *       -o /tmp/vst3t/Test.vst3/Contents/x86_64-linux/Test.so
 *
 * Two classes: "Test Gain" (processor and controller in one component) and
 * "Test Gain Split" (the controller is a class of its own, the two talk through
 * a message). Stereo in/out, a note input and output (the input is echoed), a
 * latency of 64 samples, four parameters:
 *   100 Gain (the output is input * gain), 101 Mode (4 steps),
 *   102 hidden, 103 read only
 * and a MIDI mapping: CC 7 -> Gain, pitch bend -> Mode.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "travesty/factory.h"
#include "travesty/component.h"
#include "travesty/audio_processor.h"
#include "travesty/edit_controller.h"
#include "travesty/events.h"
#include "travesty/host.h"
#include "travesty/message.h"
#include "travesty/view.h"

#include <atomic>
#include <cstring>
#include <cstdio>
#include <new>
#include <string>
#include <unistd.h>

extern "C" {
// what the plugin saw, read by the tests with dlsym
int test_note_ons = 0, test_note_offs = 0, test_process_calls = 0, test_max_block = 0;
double test_sample_rate = 0;
int test_set_processing_on = 0, test_set_processing_off = 0;
int test_messages = 0, test_message_value = 0;          // the controller got a message
int test_active_buses_in = 0;
int test_cc_params = 0;
// the view
int test_view_attached = 0, test_view_removed = 0, test_view_frame_set = 0, test_view_on_size_calls = 0;
unsigned long test_view_parent = 0;
int test_view_w = 0, test_view_h = 0;
int test_timer_ticks = 0, test_fd_events = 0, test_resize_accepted = -1;
int test_view_fd_write_end = -1;
double test_gain = 0.5, test_mode = 0.0;
int test_controller_gain_set = 0;                       // the host told the controller
int test_state_value = 7;
int test_ctrl_state_loaded = 0;
}

static const v3_tuid CID_SINGLE = V3_ID(0x54535447, 0x41494E31, 0x00000000, 0x00000001);
static const v3_tuid CID_SPLIT  = V3_ID(0x54535447, 0x41494E32, 0x00000000, 0x00000002);
static const v3_tuid CID_CTRL   = V3_ID(0x54535447, 0x41494E43, 0x00000000, 0x00000003);

template <class T> static T* obj(void* self) { return *static_cast<T**>(self); }

static v3_host_application** g_host = nullptr;
static v3_plugin_frame** g_frame = nullptr;
static v3_component_handler** g_handler = nullptr;
static bool g_gui_changed = false;

struct Comp;
static Comp* g_comp = nullptr;

// a plugin object: the shared counter of the component
// (not polymorphic: a vptr at the start of the object would be taken for the function table)
struct Shared {
    std::atomic<int> refs{1};
    void (*destroy)(Shared*) = nullptr;
};

/***************************** the processor *****************************/
struct Proc : v3_audio_processor_cpp {
    Proc* box = this;
    Shared* owner = nullptr;
    void init(Shared* o);
    void* iface() { return &box; }
};

/***************************** the controller ****************************/
struct Ctrl : v3_edit_controller_cpp {
    Ctrl* box = this;
    Shared* owner = nullptr;
    bool separate = false;
    void init(Shared* o, bool sep);
    void* iface() { return &box; }
};

/***************************** the connection point ***********************/
struct Conn : v3_connection_point_cpp {
    Conn* box = this;
    Shared* owner = nullptr;
    bool is_component = true;
    v3_connection_point** other = nullptr;
    void init(Shared* o, bool comp);
    void* iface() { return &box; }
};

struct MidiMap : v3_midi_mapping_cpp {
    MidiMap* box = this;
    Shared* owner = nullptr;
    void init(Shared* o);
    void* iface() { return &box; }
};

/***************************** the component *****************************/
struct Comp : v3_component_cpp, Shared {      // the function table has to be at the start of the object
    Comp* box = this;
    Proc proc;
    Ctrl ctrl;
    Conn conn;
    MidiMap map;
    bool split;
    bool processing = false;
    explicit Comp(bool sp) : split(sp) {
        proc.init(this);
        ctrl.init(this, false);
        conn.init(this, true);
        map.init(this);
        query_interface = qi; ref = add_ref; unref = release;
        base.initialize = initialize; base.terminate = terminate;
        comp.get_controller_class_id = get_controller_class_id; comp.set_io_mode = set_io_mode;
        comp.get_bus_count = get_bus_count; comp.get_bus_info = get_bus_info;
        comp.get_routing_info = get_routing_info; comp.activate_bus = activate_bus;
        comp.set_active = set_active; comp.set_state = set_state; comp.get_state = get_state;
        destroy = [](Shared* s) { delete static_cast<Comp*>(s); };
        g_comp = this;
    }
    ~Comp() { if (g_comp == this) g_comp = nullptr; }
    void* iface() { return &box; }

    static v3_result V3_API qi(void* self, const v3_tuid iid, void** o);
    static uint32_t V3_API add_ref(void* self) { return (uint32_t)++obj<Comp>(self)->refs; }
    static uint32_t V3_API release(void* self) {
        Comp* c = obj<Comp>(self);
        const int n = --c->refs;
        if (n == 0) c->destroy(c);
        return (uint32_t)n;
    }
    static v3_result V3_API initialize(void* self, v3_funknown** ctx) {
        (void)self;
        v3_host_application** h = nullptr;
        if (ctx && (*ctx)->query_interface(ctx, v3_host_application_iid, (void**)&h) == V3_OK) g_host = h;
        return V3_OK;
    }
    static v3_result V3_API terminate(void*) { return V3_OK; }
    static v3_result V3_API get_controller_class_id(void* self, v3_tuid id) {
        if (!obj<Comp>(self)->split) return V3_NOT_IMPLEMENTED;
        std::memcpy(id, CID_CTRL, 16);
        return V3_OK;
    }
    static v3_result V3_API set_io_mode(void*, int32_t) { return V3_OK; }
    static int32_t V3_API get_bus_count(void*, int32_t media, int32_t dir) {
        if (media == V3_AUDIO) return dir == V3_INPUT ? 2 : 1;      // in: main + an aux
        return 1;                                                    // one event bus each way
    }
    static v3_result V3_API get_bus_info(void*, int32_t media, int32_t dir, int32_t idx, v3_bus_info* info) {
        std::memset(info, 0, sizeof(*info));
        info->media_type = media; info->direction = dir;
        const char* name = media == V3_AUDIO ? (idx == 0 ? "Main" : "Sidechain") : "Notes";
        for (int i = 0; name[i]; ++i) info->bus_name[i] = name[i];
        if (media == V3_AUDIO) {
            if (idx > 1 || (dir == V3_OUTPUT && idx > 0)) return V3_INVALID_ARG;
            info->channel_count = idx == 0 ? 2 : 1;
            info->bus_type = idx == 0 ? V3_MAIN : V3_AUX;
            info->flags = idx == 0 ? V3_DEFAULT_ACTIVE : 0;           // the aux is not active by default, the host activates it
        } else {
            if (idx > 0) return V3_INVALID_ARG;
            info->channel_count = 1;
            info->bus_type = V3_MAIN;
            info->flags = V3_DEFAULT_ACTIVE;
        }
        return V3_OK;
    }
    static v3_result V3_API get_routing_info(void*, v3_routing_info*, v3_routing_info*) { return V3_NOT_IMPLEMENTED; }
    static v3_result V3_API activate_bus(void*, int32_t media, int32_t dir, int32_t, v3_bool state) {
        if (media == V3_AUDIO && dir == V3_INPUT && state) ++test_active_buses_in;
        return V3_OK;
    }
    static v3_result V3_API set_active(void*, v3_bool) { return V3_OK; }
    static v3_result V3_API set_state(void*, v3_bstream** s) {
        double v[2] = {0, 0};
        int32_t got = 0;
        if (obj<void>(s) == nullptr) return V3_INVALID_ARG;
        v3_cpp_obj(s)->read(s, v, sizeof(v), &got);
        if (got != (int32_t)sizeof(v)) return V3_INVALID_ARG;
        test_gain = v[0]; test_mode = v[1];
        return V3_OK;
    }
    static v3_result V3_API get_state(void*, v3_bstream** s) {
        double v[2] = {test_gain, test_mode};
        int32_t put = 0;
        return v3_cpp_obj(s)->write(s, v, sizeof(v), &put);
    }
};

/***************************** processor methods *************************/
static uint32_t shared_ref(Shared* s) { return (uint32_t)++s->refs; }
static uint32_t shared_unref(Shared* s) {
    const int n = --s->refs;
    if (n == 0) s->destroy(s);
    return (uint32_t)n;
}


void Proc::init(Shared* ow) {
    owner = ow;
    query_interface = [](void* self, const v3_tuid iid, void** o) -> v3_result {
        Proc* p = obj<Proc>(self);
        if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_audio_processor_iid)) {
            shared_ref(p->owner);
            *o = self;
            return V3_OK;
        }
        return static_cast<Comp*>(p->owner)->query_interface(static_cast<Comp*>(p->owner)->iface(), iid, o);
    };
    ref = [](void* self) -> uint32_t { return shared_ref(obj<Proc>(self)->owner); };
    unref = [](void* self) -> uint32_t { return shared_unref(obj<Proc>(self)->owner); };
    proc.set_bus_arrangements = [](void*, v3_speaker_arrangement*, int32_t, v3_speaker_arrangement*, int32_t) -> v3_result { return V3_OK; };
    proc.get_bus_arrangement = [](void*, int32_t dir, int32_t idx, v3_speaker_arrangement* a) -> v3_result {
        *a = (idx == 0 && !(dir == V3_INPUT && idx == 1)) ? (V3_SPEAKER_L | V3_SPEAKER_R) : V3_SPEAKER_M;
        return V3_OK;
    };
    proc.can_process_sample_size = [](void*, int32_t s) -> v3_result { return s == V3_SAMPLE_32 ? V3_OK : V3_NOT_IMPLEMENTED; };
    proc.get_latency_samples = [](void*) -> uint32_t { return 64; };
    proc.setup_processing = [](void*, v3_process_setup* s) -> v3_result {
        test_max_block = s->max_block_size; test_sample_rate = s->sample_rate; return V3_OK;
    };
    proc.set_processing = [](void*, v3_bool on) -> v3_result {
        if (on) ++test_set_processing_on; else ++test_set_processing_off;
        return V3_OK;
    };
    proc.get_tail_samples = [](void*) -> uint32_t { return 0; };
    proc.process = [](void*, v3_process_data* d) -> v3_result {
        ++test_process_calls;
        // the parameters of the host
        if (d->input_params) {
            auto* pc = d->input_params;
            const int32_t n = v3_cpp_obj(pc)->get_param_count(pc);
            for (int32_t i = 0; i < n; ++i) {
                auto* q = v3_cpp_obj(pc)->get_param_data(pc, i);
                const v3_param_id id = v3_cpp_obj(q)->get_param_id(q);
                const int32_t pn = v3_cpp_obj(q)->get_point_count(q);
                if (!pn) continue;
                int32_t off; double v;
                v3_cpp_obj(q)->get_point(q, pn - 1, &off, &v);
                if (id == 100) test_gain = v;
                if (id == 101) { test_mode = v; ++test_cc_params; }
            }
        }
        // the GUI changed the gain: tell the host
        if (g_gui_changed && d->output_params) {
            g_gui_changed = false;
            auto* pc = d->output_params;
            const v3_param_id id = 100;
            int32_t idx = 0;
            auto* q = v3_cpp_obj(pc)->add_param_data(pc, &id, &idx);
            int32_t pidx = 0;
            if (q) v3_cpp_obj(q)->add_point(q, 0, test_gain, &pidx);
        }
        // audio: the main bus, gain
        if (d->num_input_buses > 0 && d->num_output_buses > 0) {
            for (int32_t c = 0; c < d->outputs[0].num_channels; ++c)
                for (int32_t i = 0; i < d->nframes; ++i)
                    d->outputs[0].channel_buffers_32[c][i] = d->inputs[0].channel_buffers_32[c][i] * (float)test_gain;
        }
        // the notes: count them and echo them
        if (d->input_events) {
            auto* l = d->input_events;
            const uint32_t n = v3_cpp_obj(l)->get_event_count(l);
            for (uint32_t i = 0; i < n; ++i) {
                v3_event e;
                if (v3_cpp_obj(l)->get_event(l, (int32_t)i, &e) != V3_OK) continue;
                if (e.type == V3_EVENT_NOTE_ON) ++test_note_ons;
                if (e.type == V3_EVENT_NOTE_OFF) ++test_note_offs;
                if (d->output_events && (e.type == V3_EVENT_NOTE_ON || e.type == V3_EVENT_NOTE_OFF ||
                                         e.type == V3_EVENT_POLY_PRESSURE))
                    v3_cpp_obj(d->output_events)->add_event(d->output_events, &e);
            }
        }
        return V3_OK;
    };
}

/***************************** the view **********************************/
struct View : v3_plugin_view_cpp {
    View* box = this;
    std::atomic<int> refs{1};
    v3_run_loop** loop = nullptr;
    int pipefd[2] = {-1, -1};
    int w = 320, h = 200;

    struct TimerH : v3_timer_handler_cpp {
        TimerH* box = this;
        TimerH() {
            query_interface = [](void* self, const v3_tuid iid, void** o) -> v3_result {
                if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_timer_handler_iid)) { *o = self; return V3_OK; }
                *o = nullptr; return V3_NO_INTERFACE;
            };
            ref = [](void*) -> uint32_t { return 1; };
            unref = [](void*) -> uint32_t { return 1; };
            timer.on_timer = [](void*) {
                ++test_timer_ticks;
                if (test_timer_ticks == 3 && g_frame) {            // the plugin wants a bigger GUI
                    v3_view_rect r{0, 0, 500, 400};
                    test_resize_accepted = v3_cpp_obj(g_frame)->resize_view(g_frame, nullptr, &r) == V3_OK ? 1 : 0;
                }
            };
        }
    } timer_h;

    struct FdH : v3_event_handler_cpp {
        FdH* box = this;
        FdH() {
            query_interface = [](void* self, const v3_tuid iid, void** o) -> v3_result {
                if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_event_handler_iid)) { *o = self; return V3_OK; }
                *o = nullptr; return V3_NO_INTERFACE;
            };
            ref = [](void*) -> uint32_t { return 1; };
            unref = [](void*) -> uint32_t { return 1; };
            handler.on_fd_is_set = [](void*, int fd) {
                char b[16];
                if (read(fd, b, sizeof(b)) > 0) ++test_fd_events;
            };
        }
    } fd_h;

    View() {
        query_interface = [](void* self, const v3_tuid iid, void** o) -> v3_result {
            View* v = obj<View>(self);
            if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_plugin_view_iid)) { ++v->refs; *o = self; return V3_OK; }
            *o = nullptr; return V3_NO_INTERFACE;
        };
        ref = [](void* self) -> uint32_t { return (uint32_t)++obj<View>(self)->refs; };
        unref = [](void* self) -> uint32_t {
            View* v = obj<View>(self);
            const int n = --v->refs;
            if (n == 0) delete v;
            return (uint32_t)n;
        };
        view.is_platform_type_supported = [](void*, const char* t) -> v3_result {
            return std::strcmp(t, V3_VIEW_PLATFORM_TYPE_X11) == 0 ? V3_OK : V3_NOT_IMPLEMENTED;
        };
        view.attached = [](void* self, void* parent, const char* t) -> v3_result {
            View* v = obj<View>(self);
            if (std::strcmp(t, V3_VIEW_PLATFORM_TYPE_X11) != 0) return V3_INVALID_ARG;
            ++test_view_attached;
            test_view_parent = (unsigned long)parent;
            // the run loop of the host: a timer and a file descriptor
            if (g_frame && v3_cpp_obj_query_interface(g_frame, v3_run_loop_iid, &v->loop) == V3_OK && v->loop) {
                v3_cpp_obj(v->loop)->register_timer(v->loop, reinterpret_cast<v3_timer_handler**>(&v->timer_h.box), 20);
                if (pipe(v->pipefd) == 0) {
                    v3_cpp_obj(v->loop)->register_event_handler(v->loop, reinterpret_cast<v3_event_handler**>(&v->fd_h.box), v->pipefd[0]);
                    test_view_fd_write_end = v->pipefd[1];
                }
            }
            return V3_OK;
        };
        view.removed = [](void* self) -> v3_result {
            View* v = obj<View>(self);
            ++test_view_removed;
            if (v->loop) {
                v3_cpp_obj(v->loop)->unregister_timer(v->loop, reinterpret_cast<v3_timer_handler**>(&v->timer_h.box));
                v3_cpp_obj(v->loop)->unregister_event_handler(v->loop, reinterpret_cast<v3_event_handler**>(&v->fd_h.box));
                v->loop = nullptr;
            }
            if (v->pipefd[0] >= 0) { close(v->pipefd[0]); close(v->pipefd[1]); v->pipefd[0] = v->pipefd[1] = -1; test_view_fd_write_end = -1; }
            return V3_OK;
        };
        view.on_wheel = [](void*, float) -> v3_result { return V3_NOT_IMPLEMENTED; };
        view.on_key_down = [](void*, int16_t, int16_t, int16_t) -> v3_result { return V3_NOT_IMPLEMENTED; };
        view.on_key_up = [](void*, int16_t, int16_t, int16_t) -> v3_result { return V3_NOT_IMPLEMENTED; };
        view.get_size = [](void* self, v3_view_rect* r) -> v3_result {
            View* v = obj<View>(self);
            *r = v3_view_rect{0, 0, v->w, v->h};
            return V3_OK;
        };
        view.on_size = [](void* self, v3_view_rect* r) -> v3_result {
            View* v = obj<View>(self);
            v->w = r->right - r->left; v->h = r->bottom - r->top;
            test_view_w = v->w; test_view_h = v->h;
            ++test_view_on_size_calls;
            return V3_OK;
        };
        view.on_focus = [](void*, v3_bool) -> v3_result { return V3_OK; };
        view.set_frame = [](void*, v3_plugin_frame** f) -> v3_result {
            g_frame = f;
            if (f) ++test_view_frame_set;
            return V3_OK;
        };
        view.can_resize = [](void*) -> v3_result { return V3_OK; };
        view.check_size_constraint = [](void*, v3_view_rect* r) -> v3_result {
            r->right -= (r->right - r->left) % 10;           // multiples of 10
            r->bottom -= (r->bottom - r->top) % 10;
            return V3_OK;
        };
    }
};

/***************************** controller methods ************************/
static const struct { v3_param_id id; const char* name; int32_t flags; int32_t steps; double def; } kParams[] = {
    {100, "Gain",     V3_PARAM_CAN_AUTOMATE, 0, 0.5},
    {101, "Mode",     V3_PARAM_CAN_AUTOMATE, 3, 0.0},
    {102, "Internal", V3_PARAM_IS_HIDDEN, 0, 0.0},
    {103, "Meter",    V3_PARAM_READ_ONLY, 0, 0.0},
};

void Ctrl::init(Shared* ow, bool sep) {
    owner = ow;
    separate = sep;
    query_interface = [](void* self, const v3_tuid iid, void** o) -> v3_result {
        Ctrl* c = obj<Ctrl>(self);
        if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_edit_controller_iid) ||
            v3_tuid_match(iid, v3_plugin_base_iid)) {
            shared_ref(c->owner);
            *o = self;
            return V3_OK;
        }
        if (c->separate) {                                    // a controller of its own: only itself
            if (v3_tuid_match(iid, v3_connection_point_iid)) {
                shared_ref(c->owner);
                *o = static_cast<Comp*>(c->owner)->conn.iface();
                return V3_OK;
            }
            *o = nullptr;
            return V3_NO_INTERFACE;
        }
        return static_cast<Comp*>(c->owner)->query_interface(static_cast<Comp*>(c->owner)->iface(), iid, o);
    };
    ref = [](void* self) -> uint32_t { return shared_ref(obj<Ctrl>(self)->owner); };
    unref = [](void* self) -> uint32_t { return shared_unref(obj<Ctrl>(self)->owner); };
    base.initialize = [](void*, v3_funknown**) -> v3_result { return V3_OK; };
    base.terminate = [](void*) -> v3_result { return V3_OK; };
    ctrl.set_component_state = [](void*, v3_bstream**) -> v3_result { return V3_OK; };
    ctrl.set_state = [](void*, v3_bstream** s) -> v3_result {
        int32_t v = 0, got = 0;
        v3_cpp_obj(s)->read(s, &v, 4, &got);
        if (got == 4 && v == 4711) ++test_ctrl_state_loaded;
        return V3_OK;
    };
    ctrl.get_state = [](void*, v3_bstream** s) -> v3_result {
        int32_t v = 4711, put = 0;
        return v3_cpp_obj(s)->write(s, &v, 4, &put);
    };
    ctrl.get_parameter_count = [](void*) -> int32_t { return 4; };
    ctrl.get_parameter_info = [](void*, int32_t i, v3_param_info* info) -> v3_result {
        if (i < 0 || i > 3) return V3_INVALID_ARG;
        std::memset(info, 0, sizeof(*info));
        info->param_id = kParams[i].id;
        for (int k = 0; kParams[i].name[k]; ++k) info->title[k] = kParams[i].name[k];
        info->step_count = kParams[i].steps;
        info->default_normalised_value = kParams[i].def;
        info->flags = kParams[i].flags;
        return V3_OK;
    };
    ctrl.get_parameter_string_for_value = [](void*, v3_param_id, double, v3_str_128 out) -> v3_result { out[0] = 0; return V3_OK; };
    ctrl.get_parameter_value_for_string = [](void*, v3_param_id, int16_t*, double* o) -> v3_result { *o = 0; return V3_OK; };
    ctrl.normalised_parameter_to_plain = [](void*, v3_param_id, double n) -> double { return n; };
    ctrl.plain_parameter_to_normalised = [](void*, v3_param_id, double p) -> double { return p; };
    ctrl.get_parameter_normalised = [](void*, v3_param_id id) -> double {
        return id == 100 ? test_gain : id == 101 ? test_mode : 0.0;
    };
    ctrl.set_parameter_normalised = [](void*, v3_param_id id, double v) -> v3_result {
        if (id == 100) { test_gain = v; ++test_controller_gain_set; }
        if (id == 101) test_mode = v;
        return V3_OK;
    };
    ctrl.set_component_handler = [](void*, v3_component_handler** h) -> v3_result { g_handler = h; return V3_OK; };
    ctrl.create_view = [](void*, const char* name) -> v3_plugin_view** {
        if (std::strcmp(name, "editor") != 0) return nullptr;
        View* v = new View;
        return reinterpret_cast<v3_plugin_view**>(&v->box);
    };
}

/***************************** connection point **************************/
void Conn::init(Shared* ow, bool comp) {
    owner = ow;
    is_component = comp;
    query_interface = [](void* self, const v3_tuid iid, void** o) -> v3_result {
        Conn* c = obj<Conn>(self);
        if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_connection_point_iid)) {
            shared_ref(c->owner);
            *o = self;
            return V3_OK;
        }
        *o = nullptr;
        return V3_NO_INTERFACE;
    };
    ref = [](void* self) -> uint32_t { return shared_ref(obj<Conn>(self)->owner); };
    unref = [](void* self) -> uint32_t { return shared_unref(obj<Conn>(self)->owner); };
    point.connect = [](void* self, v3_connection_point** other) -> v3_result {
        Conn* c = obj<Conn>(self);
        c->other = other;
        // the component says hello to the controller, with a message made by the host
        if (c->is_component && g_host) {
            v3_message** msg = nullptr;
            v3_tuid mid;
            std::memcpy(mid, v3_message_iid, 16);
            if (v3_cpp_obj(g_host)->create_instance(g_host, mid, mid, (void**)&msg) == V3_OK && msg) {
                v3_cpp_obj(msg)->set_message_id(msg, "hello");
                auto* a = v3_cpp_obj(msg)->get_attributes(msg);
                v3_cpp_obj(a)->set_int(a, "value", 42);
                v3_cpp_obj(other)->notify(other, msg);
                v3_cpp_obj_unref(msg);
            }
        }
        return V3_OK;
    };
    point.disconnect = [](void*, v3_connection_point**) -> v3_result { return V3_OK; };
    point.notify = [](void*, v3_message** m) -> v3_result {
        if (!m || std::strcmp(v3_cpp_obj(m)->get_message_id(m), "hello") != 0) return V3_INVALID_ARG;
        auto* a = v3_cpp_obj(m)->get_attributes(m);
        int64_t v = 0;
        if (v3_cpp_obj(a)->get_int(a, "value", &v) == V3_OK) { test_message_value = (int)v; ++test_messages; }
        return V3_OK;
    };
}

/***************************** midi mapping ******************************/
void MidiMap::init(Shared* ow) {
    owner = ow;
    query_interface = [](void* self, const v3_tuid iid, void** o) -> v3_result {
        MidiMap* m = obj<MidiMap>(self);
        if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_midi_mapping_iid)) {
            shared_ref(m->owner);
            *o = self;
            return V3_OK;
        }
        *o = nullptr;
        return V3_NO_INTERFACE;
    };
    ref = [](void* self) -> uint32_t { return shared_ref(obj<MidiMap>(self)->owner); };
    unref = [](void* self) -> uint32_t { return shared_unref(obj<MidiMap>(self)->owner); };
    map.get_midi_controller_assignment = [](void*, int32_t bus, int16_t, int16_t cc, v3_param_id* id) -> v3_result {
        if (bus != 0) return V3_INVALID_ARG;
        if (cc == 7) { *id = 100; return V3_OK; }
        if (cc == 129) { *id = 101; return V3_OK; }
        return V3_INVALID_ARG;
    };
}

v3_result V3_API Comp::qi(void* self, const v3_tuid iid, void** o) {
    Comp* c = obj<Comp>(self);
    if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_plugin_base_iid) ||
        v3_tuid_match(iid, v3_component_iid)) {
        ++c->refs;
        *o = self;
        return V3_OK;
    }
    if (v3_tuid_match(iid, v3_audio_processor_iid)) { ++c->refs; *o = c->proc.iface(); return V3_OK; }
    if (v3_tuid_match(iid, v3_edit_controller_iid) && !c->split) { ++c->refs; *o = c->ctrl.iface(); return V3_OK; }
    if (v3_tuid_match(iid, v3_connection_point_iid)) { ++c->refs; *o = c->conn.iface(); return V3_OK; }
    if (v3_tuid_match(iid, v3_midi_mapping_iid) && !c->split) { ++c->refs; *o = c->map.iface(); return V3_OK; }
    *o = nullptr;
    return V3_NO_INTERFACE;
}

// the controller class of "Test Gain Split": a component object that only is a controller
struct CtrlObj : Comp {
    CtrlObj() : Comp(true) {
        ctrl.separate = true;
        conn.is_component = false;
        destroy = [](Shared* s) { delete static_cast<CtrlObj*>(static_cast<Comp*>(s)); };
    }
};

/***************************** exports for the test ***********************/
extern "C" {
// what the GUI does: the user moves the gain
void test_gui_perform_edit(double v) {
    test_gain = v;
    g_gui_changed = true;
    if (g_handler) {
        v3_cpp_obj(g_handler)->begin_edit(g_handler, 100);
        v3_cpp_obj(g_handler)->perform_edit(g_handler, 100, v);
        v3_cpp_obj(g_handler)->end_edit(g_handler, 100);
    }
}
// the plugin says that its values changed (a state was loaded)
void test_restart_values() {
    if (g_handler) v3_cpp_obj(g_handler)->restart_component(g_handler, V3_RESTART_PARAM_VALUES_CHANGED);
}
}

/***************************** the factory *******************************/
struct Factory : v3_plugin_factory_cpp {
    Factory() {
        query_interface = [](void* self, const v3_tuid iid, void** o) -> v3_result {
            if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_plugin_factory_iid) ||
                v3_tuid_match(iid, v3_plugin_factory_2_iid)) { *o = self; return V3_OK; }
            *o = nullptr;
            return V3_NO_INTERFACE;
        };
        ref = [](void*) -> uint32_t { return 1; };
        unref = [](void*) -> uint32_t { return 1; };
        v1.get_factory_info = [](void*, v3_factory_info* i) -> v3_result {
            std::memset(i, 0, sizeof(*i));
            std::snprintf(i->vendor, sizeof(i->vendor), "test");
            return V3_OK;
        };
        v1.num_classes = [](void*) -> int32_t { return 3; };
        v1.get_class_info = [](void*, int32_t i, v3_class_info* ci) -> v3_result {
            std::memset(ci, 0, sizeof(*ci));
            ci->cardinality = 0x7FFFFFFF;
            if (i == 0) { std::memcpy(ci->class_id, CID_SINGLE, 16); std::snprintf(ci->category, 32, "Audio Module Class"); std::snprintf(ci->name, 64, "Test Gain"); }
            else if (i == 1) { std::memcpy(ci->class_id, CID_SPLIT, 16); std::snprintf(ci->category, 32, "Audio Module Class"); std::snprintf(ci->name, 64, "Test Gain Split"); }
            else if (i == 2) { std::memcpy(ci->class_id, CID_CTRL, 16); std::snprintf(ci->category, 32, "Component Controller Class"); std::snprintf(ci->name, 64, "Test Gain Controller"); }
            else return V3_INVALID_ARG;
            return V3_OK;
        };
        v1.create_instance = [](void*, const v3_tuid cid, const v3_tuid iid, void** o) -> v3_result {
            Comp* c = nullptr;
            if (v3_tuid_match(cid, CID_SINGLE)) c = new Comp(false);
            else if (v3_tuid_match(cid, CID_SPLIT)) c = new Comp(true);
            else if (v3_tuid_match(cid, CID_CTRL)) {
                // the controller object: asked for as an edit controller
                CtrlObj* k = new CtrlObj;
                *o = k->ctrl.iface();
                (void)iid;
                return V3_OK;
            } else return V3_NO_INTERFACE;
            if (!v3_tuid_match(iid, v3_component_iid) && !v3_tuid_match(iid, v3_funknown_iid)) { delete c; return V3_NO_INTERFACE; }
            *o = c->iface();
            return V3_OK;
        };
        v2.get_class_info_2 = [](void* self, int32_t i, v3_class_info_2* c2) -> v3_result {
            v3_class_info c1;
            Factory* f = *static_cast<Factory**>(self);    // self is the box
            if (f->v1.get_class_info(self, i, &c1) != V3_OK) return V3_INVALID_ARG;
            std::memset(c2, 0, sizeof(*c2));
            std::memcpy(c2->class_id, c1.class_id, 16);
            c2->cardinality = c1.cardinality;
            std::memcpy(c2->category, c1.category, 32);
            std::memcpy(c2->name, c1.name, 64);
            std::snprintf(c2->sub_categories, sizeof(c2->sub_categories), "Fx");
            std::snprintf(c2->vendor, sizeof(c2->vendor), "test");
            std::snprintf(c2->version, sizeof(c2->version), "1.0");
            return V3_OK;
        };
    }
};

static Factory* gFactory = nullptr;

extern "C" {
__attribute__((visibility("default"))) bool ModuleEntry(void*) { if (!gFactory) gFactory = new Factory; return true; }
__attribute__((visibility("default"))) bool ModuleExit() { delete gFactory; gFactory = nullptr; return true; }
__attribute__((visibility("default"))) void* GetPluginFactory() {
    if (!gFactory) gFactory = new Factory;
    static v3_funknown* factoryPtr;
    factoryPtr = gFactory;
    return &factoryPtr;
}
}
