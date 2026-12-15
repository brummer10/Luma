/*
 * InternalGraphTest.cpp - headless test of InternalGraph / InternalEngine
 *
 * build (from the repository root):
 *   g++ -std=c++17 -O1 -g -pthread -ILumaHost/InterFaces -ILumaHost/Engines \
 *       LumaHost/tests/InternalGraphTest.cpp -o /tmp/graph_test && /tmp/graph_test
 * add -fsanitize=address,undefined or -fsanitize=thread to look for errors.
 */

#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <thread>

#include "InternalEngine.hpp"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { ++failures; \
    fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

/*---------------------------------------------------------------
    test driver: plain buffers, process by hand or in a thread
---------------------------------------------------------------*/
class TAudioPort : public IAudioPort {
public:
    std::vector<float> buf = std::vector<float>(InternalGraph::CAP, 0.0f);
    float* audio_buffer(uint32_t) override { return buf.data(); }
};
class TMidiPort : public IMidiPort {
public:
    FixedMidiBuffer buf;
    IMidiBuffer* midi_buffer(uint32_t) override { return &buf; }
};

class TestDriver : public IDspEngine {
public:
    std::vector<TAudioPort*> in, out;
    TMidiPort *midi_in = nullptr, *midi_out = nullptr;
    ProcessCallback cb = nullptr;
    void* ud = nullptr;
    std::atomic<bool> run{false};
    std::thread th;

    bool open(const std::string&) override { return true; }
    bool activate() override { return true; }
    void deactivate() override { stop_thread(); }
    void close() override { stop_thread(); }
    uint32_t sample_rate() const override { return 48000; }
    std::atomic<uint32_t> bs{256};     // a driver may change the block size
    uint32_t buffer_size() const override { return bs.load(); }
    void set_process_callback(ProcessCallback c, void* u) override { cb = c; ud = u; }
    std::unique_ptr<IDspPort> create_audio_port(const std::string&, bool input) override {
        auto p = std::make_unique<TAudioPort>();
        (input ? in : out).push_back(p.get());
        return p;
    }
    std::unique_ptr<IDspPort> create_midi_port(const std::string&, bool input) override {
        auto p = std::make_unique<TMidiPort>();
        (input ? midi_in : midi_out) = p.get();
        return p;
    }
    void step(uint32_t n) { cb(n, ud); }
    void start_thread(uint32_t n) {
        run = true;
        th = std::thread([this, n] { while (run) { cb(n, ud); std::this_thread::yield(); } });
    }
    void stop_thread() { run = false; if (th.joinable()) th.join(); }
};

/*---------------------------------------------------------------
    a fake plugin: out = in * gain (+ optional midi pass through)
---------------------------------------------------------------*/
struct FakeHost {
    InternalEngine eng;
    std::unique_ptr<IDspPort> in, out, min, mout;
    float gain;
    std::atomic<long> runs{0};
    int order_slot = -1;
    static inline std::vector<std::string>* order_log = nullptr;
    std::string name;

    FakeHost(std::shared_ptr<InternalGraph> g, const std::string& n, float gn, bool midi = false)
        : eng(g), gain(gn), name(n) {
        eng.open(n);
        eng.set_process_callback(&FakeHost::cb, this);
        in  = eng.create_audio_port("in", true);
        out = eng.create_audio_port("out", false);
        if (midi) {
            min  = eng.create_midi_port("midi_in", true);
            mout = eng.create_midi_port("midi_out", false);
        }
        eng.activate();
    }
    // like LV2Host::closeHost(): close the engine before the ports go away
    ~FakeHost() { eng.close(); }
    static void cb(uint32_t n, void* ud) {
        auto* h = static_cast<FakeHost*>(ud);
        const float* i = static_cast<IAudioPort*>(h->in.get())->audio_buffer(n);
        float* o = static_cast<IAudioPort*>(h->out.get())->audio_buffer(n);
        for (uint32_t k = 0; k < n; ++k) o[k] = i[k] * h->gain;
        if (h->min) {
            IMidiBuffer* mi = static_cast<IMidiPort*>(h->min.get())->midi_buffer(n);
            IMidiBuffer* mo = static_cast<IMidiPort*>(h->mout.get())->midi_buffer(n);
            DspMidiEvent ev;
            for (uint32_t k = 0; k < mi->event_count(); ++k)
                if (mi->get_event(k, ev)) mo->write_event(ev.frame, ev.data, ev.size);
        }
        if (order_log) order_log->push_back(h->name);
        ++h->runs;
    }
    std::string instance() const { return eng.instance_name(); }
};

static std::shared_ptr<InternalGraph> make_graph(TestDriver*& drv) {
    auto g = std::make_shared<InternalGraph>();
    auto d = std::make_unique<TestDriver>();
    drv = d.get();
    if (!g->start(std::move(d), "test", 2, 2)) { fprintf(stderr, "start failed\n"); exit(2); }
    return g;
}


/*---------------------------------------------------------------
    a fake plugin with latency: out = in delayed by 'lat' samples
---------------------------------------------------------------*/
struct DelayHost {
    InternalEngine eng;
    std::unique_ptr<IDspPort> in, out;
    std::vector<float> hist;
    uint32_t lat;

    DelayHost(std::shared_ptr<InternalGraph> g, const std::string& n, uint32_t l)
        : eng(g), hist(l, 0.0f), lat(l) {
        eng.open(n);
        eng.set_process_callback(&DelayHost::cb, this);
        in  = eng.create_audio_port("in", true);
        out = eng.create_audio_port("out", false);
        eng.set_latency(l);
        eng.activate();
    }
    ~DelayHost() { eng.close(); }
    static void cb(uint32_t n, void* ud) {
        auto* h = static_cast<DelayHost*>(ud);
        const float* i = static_cast<IAudioPort*>(h->in.get())->audio_buffer(n);
        float* o = static_cast<IAudioPort*>(h->out.get())->audio_buffer(n);
        // the plugin sees the whole signal: history + input
        std::vector<float> all(h->hist);
        all.insert(all.end(), i, i + n);
        for (uint32_t k = 0; k < n; ++k) o[k] = all[k];
        h->hist.assign(all.end() - h->lat, all.end());
    }
};

static void impulse(TAudioPort* p, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) p->buf[i] = 0.0f;
    p->buf[0] = 1.0f;
}
static void silence(TAudioPort* p, uint32_t n) { for (uint32_t i = 0; i < n; ++i) p->buf[i] = 0.0f; }

static void fill(TAudioPort* p, float v, uint32_t n = 64) { for (uint32_t i = 0; i < n; ++i) p->buf[i] = v; }
static bool all_eq(TAudioPort* p, float v, uint32_t n = 64) {
    for (uint32_t i = 0; i < n; ++i) if (std::fabs(p->buf[i] - v) > 1e-6f) return false;
    return true;
}

int main() {
    /*--- the block size of the driver changes: the patchbay is told ----------*/
    {
        TestDriver* d; auto g = make_graph(d);
        std::atomic<int> changes{0};
        g->on_change = [&] { ++changes; };
        InternalGraph::Snapshot s0 = g->snapshot();
        CHECK(s0.buffer_size == 256 && s0.block_limit == MAX_BLOCK_LENGTH);
        d->bs.store(1024);
        for (int i = 0; i < 40 && changes.load() == 0; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        CHECK(changes.load() > 0);
        InternalGraph::Snapshot s1 = g->snapshot();
        CHECK(s1.buffer_size == 1024);
        CHECK(s1.block_limit == MAX_BLOCK_LENGTH);   // the plugins are told this at load
    }

    /*--- chain: capture_1 -> A(x2) -> B(x3) -> playback_1 ------------------*/
    {
        TestDriver* d; auto g = make_graph(d);
        std::vector<std::string> order; FakeHost::order_log = &order;
        // create B first so creation order is not the signal order
        FakeHost B(g, "B", 3.0f), A(g, "A", 2.0f);
        CHECK(A.instance() == "A" && B.instance() == "B");
        CHECK(g->connect("system:capture_1", "A:in"));
        CHECK(g->connect("A:out", "B:in"));
        CHECK(g->connect("B:out", "system:playback_1"));
        fill(d->in[0], 1.0f);
        d->step(64);
        CHECK(all_eq(d->out[0], 6.0f));
        CHECK(all_eq(d->out[1], 0.0f));                  // nothing connected
        CHECK(order.size() == 2 && order[0] == "A" && order[1] == "B");
        FakeHost::order_log = nullptr;

        // unconnected input sees silence
        CHECK(g->disconnect("system:capture_1", "A:in"));
        d->step(64);
        CHECK(all_eq(d->out[0], 0.0f));
        CHECK(!g->disconnect("system:capture_1", "A:in"));   // not connected any more
    }

    /*--- fan-out and fan-in -------------------------------------------------*/
    {
        TestDriver* d; auto g = make_graph(d);
        FakeHost A(g, "A", 2.0f), B(g, "B", 10.0f);
        g->connect("system:capture_1", "A:in");
        g->connect("system:capture_1", "B:in");          // fan-out
        g->connect("A:out", "system:playback_1");
        g->connect("B:out", "system:playback_1");        // fan-in: sum
        g->connect("B:out", "system:playback_2");
        fill(d->in[0], 1.0f);
        d->step(64);
        CHECK(all_eq(d->out[0], 12.0f));
        CHECK(all_eq(d->out[1], 10.0f));
        // the input buffer of the driver must not be changed
        CHECK(all_eq(d->in[0], 1.0f));
    }

    /*--- system capture straight to system playback -------------------------*/
    {
        TestDriver* d; auto g = make_graph(d);
        FakeHost A(g, "A", 2.0f);
        CHECK(g->connect("system:capture_1", "system:playback_1"));
        CHECK(g->connect("system:capture_1", "A:in"));
        CHECK(g->connect("A:out", "system:playback_1"));
        fill(d->in[0], 1.0f);
        d->step(64);
        CHECK(all_eq(d->out[0], 3.0f));                  // direct (1) + through A (2)
        CHECK(g->disconnect("system:capture_1", "system:playback_1"));
        d->step(64);
        CHECK(all_eq(d->out[0], 2.0f));
    }

    /*--- rejected connections ----------------------------------------------*/
    {
        TestDriver* d; auto g = make_graph(d);
        FakeHost A(g, "A", 1.0f), B(g, "B", 1.0f), C(g, "C", 1.0f);
        CHECK(g->connect("A:out", "B:in"));
        CHECK(g->connect("B:out", "C:in"));
        CHECK(!g->connect("C:out", "A:in"));             // cycle
        CHECK(!g->connect("B:out", "A:in"));             // cycle
        CHECK(!g->connect("A:out", "A:in"));             // self
        CHECK(!g->connect("A:in", "B:in"));              // input as source
        CHECK(!g->connect("A:out", "B:out"));            // output as target
        CHECK(!g->connect("A:out", "nope:in"));
        CHECK(g->connect("A:out", "B:in"));              // already connected: ok
        CHECK(g->snapshot().links.size() == 2);
        FakeHost M(g, "M", 1.0f, true);
        CHECK(!g->connect("A:out", "M:midi_in"));        // audio -> midi
    }

    /*--- unique names, snapshot --------------------------------------------*/
    {
        TestDriver* d; auto g = make_graph(d);
        FakeHost A1(g, "Plug", 1.0f), A2(g, "Plug", 1.0f), A3(g, "Pl:ug", 1.0f);
        CHECK(A1.instance() == "Plug" && A2.instance() == "Plug-01" && A3.instance() == "Pl_ug");
        auto s = g->snapshot();
        int sys = 0; for (auto& p : s.ports) if (p.node == "system") ++sys;
        CHECK(sys == 2 + 2 + 2);                         // 2 in, 2 out, midi in/out
        FakeHost S(g, "system", 1.0f);
        CHECK(S.instance() != "system");                 // name is reserved
    }

    /*--- midi: merge sorted by frame, pass through --------------------------*/
    {
        TestDriver* d; auto g = make_graph(d);
        FakeHost M1(g, "M1", 1.0f, true), M2(g, "M2", 1.0f, true);
        g->connect("system:midi_capture_1", "M1:midi_in");
        g->connect("system:midi_capture_1", "M2:midi_in");
        g->connect("M1:midi_out", "system:midi_playback_1");
        g->connect("M2:midi_out", "system:midi_playback_1");
        d->midi_in->buf.clear();
        uint8_t on[3] = {0x90, 60, 100}, off[3] = {0x80, 60, 0};
        d->midi_in->buf.write_event(10, on, 3);
        d->midi_in->buf.write_event(5, off, 3);          // written out of order
        d->step(64);
        // each event arrives twice (two paths), sorted by frame
        auto& ob = d->midi_out->buf;
        CHECK(ob.event_count() == 4);
        DspMidiEvent ev; uint32_t last = 0; bool sorted = true;
        for (uint32_t i = 0; i < ob.event_count(); ++i) {
            ob.get_event(i, ev);
            if (ev.frame < last) sorted = false;
            last = ev.frame;
        }
        CHECK(sorted);
        ob.get_event(0, ev); CHECK(ev.frame == 5 && ev.data[0] == 0x80);
        ob.get_event(3, ev); CHECK(ev.frame == 10 && ev.data[0] == 0x90);
        // no event in the next cycle: nothing is repeated
        d->midi_in->buf.clear();
        d->step(64);
        CHECK(d->midi_out->buf.event_count() == 0);
    }

    /*--- inactive and removed nodes ----------------------------------------*/
    {
        TestDriver* d; auto g = make_graph(d);
        auto A = std::make_unique<FakeHost>(g, "A", 2.0f);
        FakeHost B(g, "B", 5.0f);
        g->connect("system:capture_1", "A:in");
        g->connect("A:out", "B:in");
        g->connect("B:out", "system:playback_1");
        fill(d->in[0], 1.0f);
        d->step(64); CHECK(all_eq(d->out[0], 10.0f));
        long ra = A->runs;
        A->eng.deactivate();                             // A is skipped, B sees silence
        d->step(64); CHECK(all_eq(d->out[0], 0.0f) && A->runs == ra);
        A->eng.activate();
        d->step(64); CHECK(all_eq(d->out[0], 10.0f));
        A.reset();                                       // closes the node, links are gone
        d->step(64); CHECK(all_eq(d->out[0], 0.0f));
        CHECK(g->snapshot().links.size() == 1);          // B -> playback remains
    }

    /*--- big cycle is not run, outputs are silent ---------------------------*/
    {
        TestDriver* d; auto g = make_graph(d);
        FakeHost A(g, "A", 2.0f);
        g->connect("system:capture_1", "A:in");
        g->connect("A:out", "system:playback_1");
        fill(d->in[0], 1.0f);
        d->step(InternalGraph::CAP + 1);
        CHECK(A.runs == 0);
        d->step(64); CHECK(all_eq(d->out[0], 2.0f));
    }

    /*--- stress: realtime thread runs while the graph is edited -------------*/
    {
        TestDriver* d; auto g = make_graph(d);
        std::atomic<int> changes{0};
        g->on_change = [&] { ++changes; };
        fill(d->in[0], 1.0f, 256);
        d->start_thread(128);
        std::vector<std::unique_ptr<FakeHost>> hosts;
        for (int round = 0; round < 300; ++round) {
            auto h = std::make_unique<FakeHost>(g, "H", 1.0f + (round % 3), round % 2 == 0);
            std::string n = h->instance();
            g->connect("system:capture_1", n + ":in");
            g->connect(n + ":out", "system:playback_1");
            if (!hosts.empty()) {
                const std::string prev = hosts.back()->instance();
                g->connect(prev + ":out", n + ":in");
                g->disconnect(prev + ":out", n + ":in");
            }
            hosts.push_back(std::move(h));
            if (hosts.size() > 6) hosts.erase(hosts.begin() + (round % 3));   // close a node while running
        }
        // give the realtime thread time to reach the nodes that remain
        long total = 0;
        for (int w = 0; w < 200 && total == 0; ++w) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            for (auto& h : hosts) total += h->runs;
        }
        hosts.clear();
        d->stop_thread();
        CHECK(total > 0);
        CHECK(changes > 1000);
        g->stop();
    }


    /*--- latency compensation -------------------------------------------*/
    {
        TestDriver* d; auto g = make_graph(d);
        const uint32_t N = 256;
        DelayHost D(g, "D", 100);
        CHECK(g->connect("system:capture_1", "D:in"));
        CHECK(g->connect("D:out", "system:playback_1"));
        CHECK(g->connect("system:capture_1", "system:playback_2"));   // dry, no latency

        impulse(d->in[0], N);
        d->step(N);
        // the plugin delays by 100, the dry path is held back by the same
        CHECK(d->out[0]->buf[100] == 1.0f && d->out[0]->buf[0] == 0.0f);
        CHECK(d->out[1]->buf[100] == 1.0f && d->out[1]->buf[0] == 0.0f);

        // the impulse of an earlier cycle comes out in the next one
        impulse(d->in[0], N);
        d->in[0]->buf[N - 10] = 1.0f;
        d->step(N);
        silence(d->in[0], N);
        d->step(N);
        CHECK(d->out[0]->buf[N - 10 + 100 - N] == 1.0f);     // sample 90 of this cycle
        CHECK(d->out[1]->buf[N - 10 + 100 - N] == 1.0f);

        // parallel paths into one input are aligned: dry + wet in the same sample
        g->disconnect("system:capture_1", "system:playback_2");
        g->disconnect("D:out", "system:playback_1");
        FakeHost M(g, "M", 1.0f);
        CHECK(g->connect("D:out", "M:in"));
        CHECK(g->connect("system:capture_1", "M:in"));
        CHECK(g->connect("M:out", "system:playback_1"));
        silence(d->in[0], N); d->step(N);                    // flush
        d->step(N);
        impulse(d->in[0], N);
        d->step(N);
        CHECK(d->out[0]->buf[100] == 2.0f);                  // both in one sample
        CHECK(d->out[0]->buf[0] == 0.0f);
    }
    {
        // a new latency is picked up while running, without a call from the editing thread
        TestDriver* d; auto g = make_graph(d);
        const uint32_t N = 256;
        DelayHost D(g, "D", 100);
        CHECK(g->connect("system:capture_1", "D:in"));
        CHECK(g->connect("D:out", "system:playback_1"));
        CHECK(g->connect("system:capture_1", "system:playback_2"));
        D.eng.set_latency(40);
        D.hist.assign(40, 0.0f); D.lat = 40;
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        impulse(d->in[0], N);
        d->step(N);
        CHECK(d->out[0]->buf[40] == 1.0f && d->out[1]->buf[40] == 1.0f);
        CHECK(d->out[0]->buf[100] == 0.0f);
    }
    {
        // no compensation without latency, and a chain adds up
        TestDriver* d; auto g = make_graph(d);
        const uint32_t N = 256;
        DelayHost A(g, "A", 30), B(g, "B", 20);
        CHECK(g->connect("system:capture_1", "A:in"));
        CHECK(g->connect("A:out", "B:in"));
        CHECK(g->connect("B:out", "system:playback_1"));
        CHECK(g->connect("system:capture_1", "system:playback_2"));
        impulse(d->in[0], N);
        d->step(N);
        CHECK(d->out[0]->buf[50] == 1.0f);                   // 30 + 20
        CHECK(d->out[1]->buf[50] == 1.0f);                   // dry path matched
    }

    {
        // the latency of a plugin is in the snapshot, and the patchbay is told when it changes
        TestDriver* d; auto g = make_graph(d);
        std::atomic<int> changes{0};
        g->on_change = [&] { ++changes; };
        DelayHost D(g, "D", 100);
        CHECK(g->connect("system:capture_1", "D:in"));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        auto snap = g->snapshot();
        CHECK(snap.latency.count("D") && snap.latency["D"] == 100);
        CHECK(!snap.latency.count("system"));
        CHECK(snap.sample_rate != 0);
        int before = changes.load();
        D.eng.set_latency(25);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(g->snapshot().latency["D"] == 25);
        CHECK(changes.load() > before);
        // nothing changes, nobody is told again
        int quiet = changes.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(changes.load() == quiet);
    }

    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    printf("all graph tests passed\n");
    return 0;
}
