/*
 * ClapHostTest.cpp
 *
 * A minimal CLAP host to test the Luma plugin without a DAW:
 *   - an empty rack passes audio (also in place, and blocks bigger than the graph)
 *     and midi, with the time of the events
 *   - state: save, load a session, save again; the latency of the graph (the limiter
 *     of the session below has 64 samples)
 *   - with LUMA_GUI=1 and a display: the editor in a window of the host, bigger,
 *     closed and opened again
 *
 *   g++ -std=c++17 -ITHAP/clap -ITHAP/clap/clap LumaHost/tests/ClapHostTest.cpp -o ClapHostTest -ldl -lX11
 *   g++ -std=c++17 -ILuma LumaHost/tests/MakeStateBlob.cpp -o MakeStateBlob
 *   ./MakeStateBlob <session directory> <blob>
 *   ./ClapHostTest LumaPlugin/build/Luma.clap <blob>
 *   LUMA_GUI=1 ./ClapHostTest LumaPlugin/build/Luma.clap <blob>
 *
 * The session needs "http://gareus.org/oss/lv2/dpl#stereo" (x42-plugins) with the
 * name "Limiter" connected between system:capture_1/2 and system:playback_1/2.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <clap/clap.h>
#include <dlfcn.h>
#include <X11/Xlib.h>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <unistd.h>
static const void* get_ext(const clap_host_t*, const char*) { return nullptr; }
static void noop(const clap_host_t*) {}
struct OS { std::string data; };
struct IS { const std::string* data; size_t pos = 0; };

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); ++fails; } } while (0)

// events
struct Ev { std::vector<clap_event_midi_t> in; std::vector<clap_event_midi_t> out; };
static uint32_t in_size(const clap_input_events_t* l) { return (uint32_t)((Ev*)l->ctx)->in.size(); }
static const clap_event_header_t* in_get(const clap_input_events_t* l, uint32_t i) { return &((Ev*)l->ctx)->in[i].header; }
static bool out_push(const clap_output_events_t* l, const clap_event_header_t* h) {
    if (h->type == CLAP_EVENT_MIDI) ((Ev*)l->ctx)->out.push_back(*(const clap_event_midi_t*)h);
    return true;
}

static clap_event_midi_t midi(uint32_t t, uint8_t a, uint8_t b, uint8_t c) {
    clap_event_midi_t m{}; m.header.size = sizeof(m); m.header.time = t; m.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    m.header.type = CLAP_EVENT_MIDI; m.header.flags = 0; m.port_index = 0; m.data[0]=a; m.data[1]=b; m.data[2]=c; return m;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    void* h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL); if (!h) { puts(dlerror()); return 2; }
    auto* e = (const clap_plugin_entry_t*)dlsym(h, "clap_entry"); e->init("x");
    auto* fac = (const clap_plugin_factory_t*)e->get_factory(CLAP_PLUGIN_FACTORY_ID);
    clap_host_t host{}; host.clap_version = CLAP_VERSION; host.name="t"; host.get_extension=get_ext;
    host.request_restart=noop; host.request_process=noop; host.request_callback=noop;
    auto mk = [&]() { auto* p = fac->create_plugin(fac, &host, fac->get_plugin_descriptor(fac, 0)->id); p->init(p); return p; };

    auto* p = mk();
    p->activate(p, 48000, 16, 512);
    p->start_processing(p);

    const uint32_t N = 512;
    std::vector<float> inL(N), inR(N), outL(N), outR(N);
    float* ins[2] = { inL.data(), inR.data() };
    float* outs[2] = { outL.data(), outR.data() };
    clap_audio_buffer_t ain{}; ain.data32 = ins; ain.channel_count = 2;
    clap_audio_buffer_t aout{}; aout.data32 = outs; aout.channel_count = 2;
    Ev ev;
    clap_input_events_t ie{}; ie.ctx=&ev; ie.size=in_size; ie.get=in_get;
    clap_output_events_t oe{}; oe.ctx=&ev; oe.try_push=out_push;
    clap_process_t pr{}; pr.frames_count = N; pr.audio_inputs=&ain; pr.audio_inputs_count=1;
    pr.audio_outputs=&aout; pr.audio_outputs_count=1; pr.in_events=&ie; pr.out_events=&oe;
    auto block = [&]() { for (auto& v : outL) v = 9; for (auto& v : outR) v = 9; ev.out.clear(); p->process(p, &pr); ev.in.clear(); };

    // 1. an empty rack passes the signal, and the midi
    for (uint32_t i = 0; i < N; ++i) { inL[i] = std::sin(i * 0.1f); inR[i] = 0.5f * std::cos(i * 0.07f); }
    ev.in.push_back(midi(100, 0x90, 60, 100));
    block();
    bool same = true; for (uint32_t i = 0; i < N; ++i) if (outL[i] != inL[i] || outR[i] != inR[i]) same = false;
    CHECK(same);
    CHECK(ev.out.size() == 1 && ev.out[0].data[0] == 0x90 && ev.out[0].data[1] == 60 && ev.out[0].header.time == 100);
    printf("passthrough: audio %s, midi events out: %zu\n", same ? "ok" : "BAD", ev.out.size());

    // in place
    std::vector<float> a(N), b(N);
    for (uint32_t i = 0; i < N; ++i) { a[i] = (float)i; b[i] = -(float)i; }
    float* io[2] = { a.data(), b.data() };
    clap_audio_buffer_t ai{}; ai.data32 = io; ai.channel_count = 2;
    clap_audio_buffer_t ao{}; ao.data32 = io; ao.channel_count = 2;
    clap_process_t pr2 = pr; pr2.audio_inputs = &ai; pr2.audio_outputs = &ao;
    p->process(p, &pr2);
    bool inplace = true; for (uint32_t i = 0; i < N; ++i) if (a[i] != (float)i || b[i] != -(float)i) inplace = false;
    CHECK(inplace);

    // a block that is bigger than the blocks of the graph
    {
        const uint32_t BIG = 10000;
        std::vector<float> bi(BIG), bo(BIG, 9.f), bi2(BIG), bo2(BIG, 9.f);
        for (uint32_t i = 0; i < BIG; ++i) { bi[i] = (float)(i % 977); bi2[i] = 1.f; }
        float* i2[2] = { bi.data(), bi2.data() }; float* o2[2] = { bo.data(), bo2.data() };
        clap_audio_buffer_t x{}; x.data32 = i2; x.channel_count = 2;
        clap_audio_buffer_t y{}; y.data32 = o2; y.channel_count = 2;
        clap_process_t pr3 = pr; pr3.frames_count = BIG; pr3.audio_inputs=&x; pr3.audio_outputs=&y;
        p->process(p, &pr3);
        bool ok = true; for (uint32_t i = 0; i < BIG; ++i) if (bo[i] != bi[i]) ok = false;
        CHECK(ok);
        printf("block of %u frames: %s\n", BIG, ok ? "ok" : "BAD");
    }

    // 2. the state round trip, a rack with a plugin
    auto* st = (const clap_plugin_state_t*)p->get_extension(p, CLAP_EXT_STATE);
    OS saved; clap_ostream_t os{}; os.ctx=&saved;
    os.write=[](const clap_ostream_t* s, const void* buf, uint64_t n)->int64_t{ ((OS*)s->ctx)->data.append((const char*)buf,(size_t)n); return (int64_t)n; };
    CHECK(st->save(p, &os));
    printf("state of the empty rack: %zu bytes\n", saved.data.size());
    CHECK(saved.data.rfind("LUMASESS1\n", 0) == 0);

    // a session with the limiter (it has a latency), made like the plugin makes it
    if (argc > 2) {
        std::string blob; { FILE* f = fopen(argv[2], "rb"); if (f) { char buf[4096]; size_t n; while ((n = fread(buf,1,sizeof buf,f)) > 0) blob.append(buf, n); fclose(f); } }
        CHECK(!blob.empty());
        auto* lat = (const clap_plugin_latency_t*)p->get_extension(p, CLAP_EXT_LATENCY);
        printf("latency before: %u\n", lat ? lat->get(p) : 0);
        IS in{&blob}; clap_istream_t is{}; is.ctx=&in;
        is.read=[](const clap_istream_t* s, void* buf, uint64_t n)->int64_t{ auto* i=(IS*)s->ctx; size_t m=std::min<size_t>((size_t)n, 777); m=std::min(m,i->data->size()-i->pos); memcpy(buf,i->data->data()+i->pos,m); i->pos+=m; return (int64_t)m; };
        CHECK(st->load(p, &is));
        for (int k = 0; k < 4; ++k) block();                 // let the graph settle
        usleep(300000);                                      // the watcher builds the plan for the latency
        for (int k = 0; k < 4; ++k) block();
        unsigned L = lat ? lat->get(p) : 0;
        printf("latency with the limiter: %u\n", L);
        CHECK(L == 64);
        OS again; clap_ostream_t os2{}; os2.ctx=&again; os2.write=os.write;
        CHECK(st->save(p, &os2));
        printf("state with the limiter: %zu bytes, has limiter: %d\n", again.data.size(), (int)(again.data.find("dpl#stereo") != std::string::npos));
        CHECK(again.data.find("dpl#stereo") != std::string::npos);
    }

    if (getenv("LUMA_GUI")) {
        Display* dpy = nullptr; for (int t = 0; t < 40 && !dpy; ++t) { dpy = XOpenDisplay(nullptr); if (!dpy) usleep(50000); }
        auto* gui = (const clap_plugin_gui_t*)p->get_extension(p, CLAP_EXT_GUI);
        CHECK(gui && dpy);
        CHECK(gui->is_api_supported(p, CLAP_WINDOW_API_X11, false));
        CHECK(gui->create(p, CLAP_WINDOW_API_X11, false));
        uint32_t gw = 0, gh = 0; gui->get_size(p, &gw, &gh);
        printf("gui size %u x %u\n", gw, gh);
        Window host_win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 60, 60, gw, gh, 0, 0, 0x303030);
        XMapWindow(dpy, host_win); XSync(dpy, False); printf("host_win=0x%lx\n", (unsigned long)host_win);
        clap_window_t cw{}; cw.api = CLAP_WINDOW_API_X11; cw.x11 = host_win;
        CHECK(gui->set_parent(p, &cw));
        CHECK(gui->show(p));
        for (int i = 0; i < 20; ++i) { block(); usleep(100000); }
        system("import -window root /tmp/lh/gui1.png");
        // the host makes the window bigger
        CHECK(gui->can_resize(p));
        XResizeWindow(dpy, host_win, gw + 200, gh + 100); XFlush(dpy);
        CHECK(gui->set_size(p, gw + 200, gh + 100));
        usleep(500000);
        system("import -window root /tmp/lh/gui2.png");
        printf("phase: close and reopen\n"); // the editor is closed and opened again
        CHECK(gui->hide(p));
        gui->destroy(p);
        XDestroyWindow(dpy, host_win); XSync(dpy, False);
        usleep(300000);
        CHECK(gui->create(p, CLAP_WINDOW_API_X11, false));
        Window host_win2 = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 100, 100, gw, gh, 0, 0, 0x303030);
        XMapWindow(dpy, host_win2); XSync(dpy, False); printf("host_win2=0x%lx\n", (unsigned long)host_win2);
        cw.x11 = host_win2;
        CHECK(gui->set_parent(p, &cw));
        CHECK(gui->show(p));
        usleep(800000);
        system("import -window root /tmp/lh/gui3.png");
        gui->destroy(p);
        XDestroyWindow(dpy, host_win2); XSync(dpy, False);
        XCloseDisplay(dpy);
    }
    p->stop_processing(p);
    p->deactivate(p);
    p->destroy(p);
    printf("%s\n", fails ? "SOME CHECKS FAILED" : "all checks passed");
    return fails ? 1 : 0;
}
