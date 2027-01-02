/*
 * InternalGraph.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "IDspEngine.hpp"

/****************************************************************
    InternalGraph.hpp - audio/midi graph for the Luma LV2 host

    Every plugin instance is a node (see InternalEngine.hpp). The
    graph owns the buffers, runs the nodes in signal flow order and
    connects the "system" node to a driver engine (IDspEngine), for
    example one JACK client. The graph itself doesn't know anything
    about JACK: a different driver (a plugin wrapper, a test driver)
    only has to call cycle().

    Latency compensation
      A plugin reports its latency (IDspEngine::set_latency). The graph
      delays the audio of the shorter paths, so that all signals that
      meet in an input, or in the system playback, are in step. The
      delay is a delay line per link, built with the plan. A watcher
      thread builds a new plan when a plugin reports a new latency.
      Midi is not delayed.

    Threads
      - the graph is edited from non-realtime threads (UI, loader),
        all edits are serialized by a mutex
      - after every edit a new immutable Plan is built and published
        with an atomic pointer swap
      - the realtime thread (driver callback) never locks, never
        allocates and only reads the current Plan
      - an old Plan or node is released only after the realtime
        thread has left the cycle that could have used it
****************************************************************/

class GraphNode;

static constexpr uint32_t GRAPH_CAP = 16384;        // max frames of a cycle

/****************************************************************
    DelayLine - delays one audio link by a number of samples, for
        the latency compensation. All memory is allocated here, in
        the editing thread; process() is realtime safe.
****************************************************************/
class DelayLine {
public:
    explicit DelayLine(uint32_t delay)
        : d_(delay), size_(delay + GRAPH_CAP),
          ring_(new float[delay + GRAPH_CAP]()), out_(new float[GRAPH_CAP]()) {}

    uint32_t delay() const { return d_; }

    // n <= GRAPH_CAP; the result is valid until the next call
    float* process(const float* in, uint32_t n) {
        uint32_t w = pos_;
        uint32_t r = w >= d_ ? w - d_ : w + size_ - d_;
        for (uint32_t i = 0; i < n; ++i) {
            ring_[w] = in[i];
            out_[i] = ring_[r];
            if (++w == size_) w = 0;
            if (++r == size_) r = 0;
        }
        pos_ = w;
        return out_.get();
    }

private:
    uint32_t d_, size_, pos_ = 0;
    std::unique_ptr<float[]> ring_, out_;
};

/****************************************************************
    FixedMidiBuffer - midi buffer without allocation in the
        realtime thread. Events are kept sorted by frame.
****************************************************************/
class FixedMidiBuffer final : public IMidiBuffer {
public:
    static constexpr uint32_t MAX_EVENTS = 1024;
    static constexpr uint32_t MAX_BYTES  = 64 * 1024;

    FixedMidiBuffer() {
        evs_.reserve(MAX_EVENTS);
        data_.reserve(MAX_BYTES);
    }

    void clear() override { evs_.clear(); data_.clear(); }

    uint32_t event_count() const override { return (uint32_t)evs_.size(); }

    bool get_event(uint32_t i, DspMidiEvent& ev) override {
        if (i >= evs_.size()) return false;
        const Ev& e = evs_[i];
        ev.frame = e.frame;
        ev.size  = e.size;
        ev.data  = data_.data() + e.off;
        return true;
    }

    bool write_event(uint32_t frame, const uint8_t* d, uint32_t s) override {
        if (evs_.size() >= MAX_EVENTS || data_.size() + s > MAX_BYTES) return false;
        Ev e{frame, s, (uint32_t)data_.size()};
        data_.insert(data_.end(), d, d + s);
        // stable: behind all events with the same or an earlier frame
        auto pos = std::upper_bound(evs_.begin(), evs_.end(), frame,
            [](uint32_t f, const Ev& x) { return f < x.frame; });
        evs_.insert(pos, e);
        return true;
    }

    // append all events of src
    void append(FixedMidiBuffer& src) {
        DspMidiEvent ev;
        for (uint32_t i = 0; i < src.event_count(); ++i)
            if (src.get_event(i, ev)) write_event(ev.frame, ev.data, ev.size);
    }

private:
    struct Ev { uint32_t frame; uint32_t size; uint32_t off; };
    std::vector<Ev> evs_;
    std::vector<uint8_t> data_;
};

/****************************************************************
    GraphPort - shared by the graph and the port object of the
        engine, so neither can be left with a dangling pointer.
        abuf/mbuf are bound by the graph in the realtime thread
        at the start of every node run.
****************************************************************/
struct GraphPort {
    std::string name;
    bool input = false;
    bool midi  = false;
    GraphNode* node = nullptr;

    float*       abuf = nullptr;
    IMidiBuffer* mbuf = nullptr;

    // own storage: output buffer, or mix buffer of an input with several sources
    std::unique_ptr<float[]>         own_a;
    std::unique_ptr<FixedMidiBuffer> own_m;
};

class GraphNode {
public:
    int id = 0;
    std::string name;
    bool is_system = false;
    bool active = false;                          // graph mutex
    std::atomic<uint32_t> latency{0};             // reported by the plugin, samples
    uint32_t plan_latency = 0;                    // the one the current plan was built with (graph mutex)
    uint32_t reported_latency = 0;                // the one the patchbay was told (graph mutex)
    IDspEngine::ProcessCallback cb = nullptr;
    void* ud = nullptr;
    std::vector<std::shared_ptr<GraphPort>> ports;
};

/****************************************************************
    InternalGraph
****************************************************************/
class InternalGraph {
public:
    static constexpr uint32_t CAP = GRAPH_CAP;    // max frames of a cycle
    static constexpr const char* SYSTEM = "system";

    struct PortInfo { std::string node, name; bool input, midi; };
    struct LinkInfo { std::string out, in; bool midi; };   // "node:port"
    struct Snapshot {
        std::vector<PortInfo> ports;
        std::vector<LinkInfo> links;
        std::map<std::string, uint32_t> latency;    // per plugin, samples
        uint32_t sample_rate = 0;
        uint32_t buffer_size = 0;   // frames per cycle now (the driver may change it)
        uint32_t block_limit = 0;   // the block size the plugins were told (at least)
    };

    // called after every change of the graph, never from the realtime
    // thread. Set it before the graph is used.
    std::function<void()> on_change;

    // called when latency(), the latency of the whole graph, has a new value.
    // Not from the realtime thread. Set it before the graph is started.
    std::function<void()> on_latency;

    InternalGraph() {
        silence_.reset(new float[CAP]());
        scratch_.reset(new float[CAP]());
    }

    ~InternalGraph() { stop(); }

    /************************************************************
        driver
    ************************************************************/

    // How many of the system audio ports a patchbay shows, 0: all of them. For a
    // driver whose host uses only some channels. The graph itself does not change,
    // connections to the others stay. Lock free, any thread.
    void set_shown_channels(int in, int out) { shown_in_.store(in); shown_out_.store(out); }
    int shown_inputs() const { return shown_in_.load(); }
    int shown_outputs() const { return shown_out_.load(); }

    // The driver delivers the system audio/midi ports and the callback.
    // The system node has the ports capture_N / playback_N (audio) and
    // midi_capture_1 / midi_playback_1, like the JACK system client.
    bool start(std::unique_ptr<IDspEngine> drv, const std::string& client,
               int n_in = 2, int n_out = 2) {
        if (driver_ || !drv) return false;
        driver_ = std::move(drv);
        if (!driver_->open(client)) { driver_.reset(); return false; }
        sr_ = driver_->sample_rate();
        bs_ = driver_->buffer_size();
        live_bs_.store(bs_);

        sys_ = std::make_shared<GraphNode>();
        sys_->name = SYSTEM;
        sys_->is_system = true;
        sys_->active = true;

        try {
            for (int i = 1; i <= n_in; ++i) {
                drv_ports_.push_back(driver_->create_audio_port("in_" + std::to_string(i), true));
                drv_in_.push_back(dynamic_cast<IAudioPort*>(drv_ports_.back().get()));
                new_port(sys_.get(), "capture_" + std::to_string(i), false, false);
            }
            for (int i = 1; i <= n_out; ++i) {
                drv_ports_.push_back(driver_->create_audio_port("out_" + std::to_string(i), false));
                drv_out_.push_back(dynamic_cast<IAudioPort*>(drv_ports_.back().get()));
                new_port(sys_.get(), "playback_" + std::to_string(i), true, false);
            }
            drv_ports_.push_back(driver_->create_midi_port("midi_in", true));
            drv_midi_in_ = dynamic_cast<IMidiPort*>(drv_ports_.back().get());
            new_port(sys_.get(), "midi_capture_1", false, true);
            drv_ports_.push_back(driver_->create_midi_port("midi_out", false));
            drv_midi_out_ = dynamic_cast<IMidiPort*>(drv_ports_.back().get());
            new_port(sys_.get(), "midi_playback_1", true, true);
        } catch (const std::exception& e) {
            fprintf(stderr, "InternalGraph: %s\n", e.what());
            reset_driver();
            return false;
        }

        {
            std::lock_guard<std::mutex> l(mtx_);
            nodes_.push_back(sys_);
            publish_locked(build_plan_locked());
        }
        driver_->set_process_callback(&InternalGraph::driver_cb, this);
        running_.store(true);
        if (!driver_->activate()) {
            running_.store(false);
            reset_driver();
            return false;
        }
        watch_run_.store(true);
        watch_ = std::thread([this] { watch_latency(); });
        return true;
    }

    // The latency of the whole graph: the longest path to the system playback,
    // samples. The plugin reports it to its host.
    uint32_t latency() const { return total_latency_.load(std::memory_order_relaxed); }

    // all nodes should be closed before
    void stop() {
        if (!driver_) return;
        watch_run_.store(false);
        if (watch_.joinable()) watch_.join();
        running_.store(false);
        driver_->deactivate();          // no realtime thread after this
        driver_->close();
        {
            std::lock_guard<std::mutex> l(mtx_);
            delete plan_.exchange(nullptr);
            for (auto* p : leaked_) delete p;
            leaked_.clear();
            links_.clear();
            nodes_.clear();
        }
        reset_driver();
    }

    bool running() const { return running_.load(); }
    uint32_t sample_rate() const { return sr_; }
    uint32_t buffer_size() const { return bs_; }
    // the transport of the current cycle, for the nodes
    HostTransport transport() const { return transport_; }

    /************************************************************
        nodes and ports
    ************************************************************/

    std::shared_ptr<GraphNode> add_node(const std::string& wanted) {
        auto n = std::make_shared<GraphNode>();
        {
            std::lock_guard<std::mutex> l(mtx_);
            std::string base = wanted;
            std::replace(base.begin(), base.end(), ':', '_');
            if (base.empty()) base = "node";
            std::string name = base;
            for (int i = 1; name_taken_locked(name); ++i) {
                char suffix[16];
                snprintf(suffix, sizeof(suffix), "-%02d", i);
                name = base + suffix;
            }
            n->name = name;
            n->id = next_id_++;
            nodes_.push_back(n);
        }
        notify();
        return n;
    }

    void set_node_callback(const std::shared_ptr<GraphNode>& n,
                           IDspEngine::ProcessCallback cb, void* ud) {
        std::lock_guard<std::mutex> l(mtx_);
        n->cb = cb;
        n->ud = ud;
    }

    std::shared_ptr<GraphPort> add_port(const std::shared_ptr<GraphNode>& n,
                                        const std::string& name, bool input, bool midi) {
        std::shared_ptr<GraphPort> p;
        {
            std::lock_guard<std::mutex> l(mtx_);
            p = new_port(n.get(), name, input, midi);
        }
        notify();
        return p;
    }

    // only active nodes are run
    void set_active(const std::shared_ptr<GraphNode>& n, bool a) {
        {
            std::lock_guard<std::mutex> l(mtx_);
            if (n->active == a) return;
            n->active = a;
            publish_locked(build_plan_locked());
        }
        notify();
    }

    // The node is not used by the realtime thread any more when this
    // returns, its callback will not be called again.
    void remove_node(const std::shared_ptr<GraphNode>& n) {
        {
            std::lock_guard<std::mutex> l(mtx_);
            n->active = false;
            links_.erase(std::remove_if(links_.begin(), links_.end(),
                [&](const Link& k) { return k.out->node == n.get() || k.in->node == n.get(); }),
                links_.end());
            nodes_.erase(std::remove(nodes_.begin(), nodes_.end(), n), nodes_.end());
            publish_locked(build_plan_locked());
        }
        notify();
    }

    /************************************************************
        links, ports are addressed as "node:port"
    ************************************************************/

    bool connect(const std::string& out_full, const std::string& in_full) {
        {
            std::lock_guard<std::mutex> l(mtx_);
            auto o = find_port_locked(out_full);
            auto i = find_port_locked(in_full);
            if (!o || !i || o->input || !i->input || o->midi != i->midi) return false;
            // a plugin can't feed itself, but the system node may connect its
            // capture side directly to its playback side
            if (o->node == i->node && !o->node->is_system) return false;
            for (auto& k : links_)
                if (k.out == o && k.in == i) return true;       // already connected
            // the system node is a pure source (capture) and a pure sink
            // (playback): a link from or to it can't be part of a cycle
            if (!o->node->is_system && !i->node->is_system &&
                    reaches_locked(i->node, o->node)) return false;   // would be a cycle
            links_.push_back({o, i, nullptr});
            publish_locked(build_plan_locked());
        }
        notify();
        return true;
    }

    bool disconnect(const std::string& out_full, const std::string& in_full) {
        bool found = false;
        {
            std::lock_guard<std::mutex> l(mtx_);
            auto o = find_port_locked(out_full);
            auto i = find_port_locked(in_full);
            if (!o || !i) return false;
            auto it = std::remove_if(links_.begin(), links_.end(),
                [&](const Link& k) { return k.out == o && k.in == i; });
            found = it != links_.end();
            links_.erase(it, links_.end());
            if (found) publish_locked(build_plan_locked());
        }
        if (found) notify();
        return found;
    }

    Snapshot snapshot() {
        Snapshot s;
        std::lock_guard<std::mutex> l(mtx_);
        s.sample_rate = sr_;
        s.buffer_size = live_bs_.load(std::memory_order_relaxed);
        s.block_limit = std::max(bs_, MAX_BLOCK_LENGTH);
        for (auto& n : nodes_) {
            if (!n->is_system) s.latency[n->name] = n->latency.load(std::memory_order_relaxed);
            for (auto& p : n->ports)
                s.ports.push_back({n->name, p->name, p->input, p->midi});
        }
        for (auto& k : links_)
            s.links.push_back({k.out->node->name + ":" + k.out->name,
                               k.in->node->name  + ":" + k.in->name, k.out->midi});
        return s;
    }

    /************************************************************
        realtime: one cycle. Called by the driver callback, or by
        any other host of the graph. Not reentrant.
    ************************************************************/

    void cycle(uint32_t n) {
        epoch_.fetch_add(1);                 // odd: inside a cycle
        const Plan* p = plan_.load();
        if (driver_) transport_ = driver_->transport();
        if (p && n <= CAP && running_.load(std::memory_order_relaxed))
            run(*p, n);
        else
            silence_outputs(n);
        epoch_.fetch_add(1);
    }

private:
    std::atomic<int> shown_in_{0}, shown_out_{0};
    struct Link {
        std::shared_ptr<GraphPort> out;
        std::shared_ptr<GraphPort> in;
        std::shared_ptr<DelayLine> dl;      // latency compensation of this link, or none
    };

    // immutable description of one cycle, built by the editing thread
    struct Plan {
        struct Src  { float* buf; DelayLine* dl; };        // dl: the source is delayed
        struct AIn  { GraphPort* port; std::vector<Src> srcs; };
        struct MIn  { GraphPort* port; std::vector<FixedMidiBuffer*> srcs; };
        struct AOut { GraphPort* port; float* buf; };
        struct MOut { GraphPort* port; FixedMidiBuffer* buf; };
        struct Step {
            GraphNode* node;
            std::vector<AIn> ain;
            std::vector<MIn> min;
            std::vector<AOut> aout;
            std::vector<MOut> mout;
        };
        std::vector<Step> steps;
        std::vector<float*> capture;                       // per system input channel
        FixedMidiBuffer* midi_in = nullptr;
        std::vector<std::vector<Src>> playback;            // sources per system output channel
        std::vector<std::shared_ptr<DelayLine>> keep;      // the delay lines live as long as the plan
        std::vector<FixedMidiBuffer*> midi_out;            // sources of the system midi output
    };

    std::mutex mtx_;
    std::vector<std::shared_ptr<GraphNode>> nodes_;
    std::vector<Link> links_;
    std::shared_ptr<GraphNode> sys_;
    int next_id_ = 1;

    std::unique_ptr<IDspEngine> driver_;
    HostTransport transport_;            // realtime thread
    std::vector<std::unique_ptr<IDspPort>> drv_ports_;
    std::vector<IAudioPort*> drv_in_, drv_out_;
    IMidiPort* drv_midi_in_ = nullptr;
    IMidiPort* drv_midi_out_ = nullptr;
    uint32_t sr_ = 48000, bs_ = 512;
    std::atomic<uint32_t> live_bs_{0};   // the block size of the driver now

    std::atomic<bool> running_{false};
    std::atomic<bool> watch_run_{false};
    std::atomic<uint32_t> total_latency_{0};
    std::thread watch_;
    std::atomic<const Plan*> plan_{nullptr};
    std::atomic<uint64_t> epoch_{0};
    std::vector<const Plan*> leaked_;

    std::unique_ptr<float[]> silence_;      // read only, input of unconnected ports
    std::unique_ptr<float[]> scratch_;      // output of ports that are not run
    FixedMidiBuffer empty_midi_;            // never written
    FixedMidiBuffer scratch_midi_;
    FixedMidiBuffer sys_midi_mix_;

    void notify() {
        auto cb = on_change;
        if (cb) cb();
    }

    void reset_driver() {
        drv_in_.clear();
        drv_out_.clear();
        drv_midi_in_ = drv_midi_out_ = nullptr;
        drv_ports_.clear();
        driver_.reset();
        sys_.reset();
    }

    static void driver_cb(uint32_t n, void* ud) {
        static_cast<InternalGraph*>(ud)->cycle(n);
    }

    /************************************************************
        graph editing, mutex held
    ************************************************************/

    bool name_taken_locked(const std::string& n) const {
        for (auto& x : nodes_) if (x->name == n) return true;
        return n == SYSTEM;
    }

    std::shared_ptr<GraphPort> new_port(GraphNode* n, const std::string& name,
                                        bool input, bool midi) {
        auto p = std::make_shared<GraphPort>();
        p->name = name;
        p->input = input;
        p->midi = midi;
        p->node = n;
        if (midi) p->mbuf = input ? &empty_midi_ : &scratch_midi_;
        else      p->abuf = input ? silence_.get() : scratch_.get();
        n->ports.push_back(p);
        return p;
    }

    std::shared_ptr<GraphPort> find_port_locked(const std::string& full) {
        size_t c = full.find(':');
        if (c == std::string::npos) return nullptr;
        std::string nn = full.substr(0, c), pn = full.substr(c + 1);
        for (auto& n : nodes_) {
            if (n->name != nn) continue;
            for (auto& p : n->ports) if (p->name == pn) return p;
        }
        return nullptr;
    }

    // is there a path from node 'from' to node 'to'?
    bool reaches_locked(GraphNode* from, GraphNode* to) const {
        std::set<GraphNode*> seen;
        std::vector<GraphNode*> todo{from};
        while (!todo.empty()) {
            GraphNode* n = todo.back();
            todo.pop_back();
            if (n == to) return true;
            if (!seen.insert(n).second) continue;
            for (auto& k : links_)
                if (k.out->node == n && !k.in->node->is_system) todo.push_back(k.in->node);
        }
        return false;
    }

    static bool live(const GraphNode* n) {
        return n->is_system || (n->active && n->cb);
    }

    static void ensure_storage(GraphPort& p) {
        if (p.midi) { if (!p.own_m) p.own_m.reset(new FixedMidiBuffer()); }
        else        { if (!p.own_a) p.own_a.reset(new float[CAP]()); }
    }

    Plan* build_plan_locked() {
        Plan* plan = new Plan();

        std::vector<GraphNode*> act;
        for (auto& n : nodes_)
            if (!n->is_system && live(n.get())) act.push_back(n.get());

        // topological order (Kahn), creation order where it doesn't matter
        std::map<GraphNode*, int> indeg;
        for (auto* n : act) indeg[n] = 0;
        for (auto& k : links_) {
            GraphNode* a = k.out->node;
            GraphNode* b = k.in->node;
            if (a->is_system || b->is_system || !live(a) || !live(b)) continue;
            ++indeg[b];
        }
        std::vector<GraphNode*> order;
        std::vector<GraphNode*> ready;
        for (auto* n : act) if (indeg[n] == 0) ready.push_back(n);
        while (!ready.empty()) {
            GraphNode* n = ready.front();
            ready.erase(ready.begin());
            order.push_back(n);
            for (auto& k : links_) {
                if (k.out->node != n) continue;
                GraphNode* b = k.in->node;
                if (b->is_system || !live(b)) continue;
                if (--indeg[b] == 0) ready.push_back(b);
            }
        }
        for (auto* n : act)     // cycles can't be created, but never lose a node
            if (std::find(order.begin(), order.end(), n) == order.end()) order.push_back(n);

        // Latency compensation: when does the signal leave a node (samples
        // behind the input of the system)? A link is delayed by the difference
        // between the latest signal that arrives in its target and its own.
        // The system playback is one target for all its ports, so parallel
        // paths to different outputs stay in step as well.
        std::map<GraphNode*, uint64_t> in_lat, out_lat;
        auto out_of = [&](GraphNode* a) -> uint64_t {
            if (a->is_system) return 0;
            auto it = out_lat.find(a);
            return it == out_lat.end() ? 0 : it->second;
        };
        for (GraphNode* n : order) {
            uint64_t m = 0;
            for (auto& k : links_)
                if (k.in->node == n && !k.out->midi && live(k.out->node))
                    m = (std::max)(m, out_of(k.out->node));
            uint32_t l = n->latency.load(std::memory_order_relaxed);
            n->plan_latency = l;
            in_lat[n] = m;
            out_lat[n] = m + l;
        }
        uint64_t sys_target = 0;
        for (auto& k : links_)
            if (k.in->node->is_system && !k.out->midi && live(k.out->node))
                sys_target = (std::max)(sys_target, out_of(k.out->node));
        const uint64_t max_delay = (uint64_t)sr_ * 4;
        total_latency_.store((uint32_t)(std::min)(sys_target, max_delay), std::memory_order_relaxed);

        auto link_src = [&](Link& k) -> Plan::Src {
            ensure_storage(*k.out);
            GraphNode* dst = k.in->node;
            uint64_t ref = dst->is_system ? sys_target : in_lat[dst];
            uint64_t o = out_of(k.out->node);
            uint64_t d = ref > o ? ref - o : 0;
            if (d > max_delay) d = max_delay;
            if (d == 0) { k.dl.reset(); return {k.out->own_a.get(), nullptr}; }
            if (!k.dl || k.dl->delay() != d) k.dl = std::make_shared<DelayLine>((uint32_t)d);
            plan->keep.push_back(k.dl);
            return {k.out->own_a.get(), k.dl.get()};
        };

        auto sources_audio = [&](GraphPort* in, std::vector<Plan::Src>& v) {
            for (auto& k : links_)
                if (k.in.get() == in && live(k.out->node) && !k.out->midi)
                    v.push_back(link_src(k));
        };
        auto sources_midi = [&](GraphPort* in, std::vector<FixedMidiBuffer*>& v) {
            for (auto& k : links_)
                if (k.in.get() == in && live(k.out->node)) {
                    ensure_storage(*k.out);
                    v.push_back(k.out->own_m.get());
                }
        };

        for (GraphNode* n : order) {
            Plan::Step st;
            st.node = n;
            for (auto& pp : n->ports) {
                GraphPort* p = pp.get();
                if (!p->input) {
                    ensure_storage(*p);
                    if (p->midi) st.mout.push_back({p, p->own_m.get()});
                    else         st.aout.push_back({p, p->own_a.get()});
                } else if (p->midi) {
                    Plan::MIn in{p, {}};
                    sources_midi(p, in.srcs);
                    if (in.srcs.size() > 1) ensure_storage(*p);
                    st.min.push_back(std::move(in));
                } else {
                    Plan::AIn in{p, {}};
                    sources_audio(p, in.srcs);
                    if (in.srcs.size() > 1) ensure_storage(*p);
                    st.ain.push_back(std::move(in));
                }
            }
            plan->steps.push_back(std::move(st));
        }

        // system node: capture is copied from the driver, playback is mixed to it
        if (sys_) {
            for (auto& pp : sys_->ports) {
                GraphPort* p = pp.get();
                if (!p->input) {
                    ensure_storage(*p);
                    if (p->midi) plan->midi_in = p->own_m.get();
                    else         plan->capture.push_back(p->own_a.get());
                } else if (p->midi) {
                    sources_midi(p, plan->midi_out);
                } else {
                    plan->playback.emplace_back();
                    sources_audio(p, plan->playback.back());
                }
            }
        }
        return plan;
    }

    // Swap in the new plan and release the old one as soon as the realtime
    // thread can't use it any more.
    void publish_locked(Plan* np) {
        const Plan* old = plan_.exchange(np);
        if (old) retire_locked(old);
    }

    void retire_locked(const Plan* old) {
        uint64_t e = epoch_.load();
        if (e & 1) {                        // a cycle runs, it may use 'old'
            auto t0 = std::chrono::steady_clock::now();
            while (epoch_.load() == e) {
                if (std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(500)) {
                    leaked_.push_back(old);     // stuck driver: don't risk a crash
                    return;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        delete old;
    }

    // A plugin may report a new latency at any time (a mode or a parameter
    // changed). The plan is built again for it, in this thread.
    void watch_latency() {
        uint32_t told = total_latency_.load(std::memory_order_relaxed);
        while (watch_run_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            bool reported = false;
            // The driver may change the block size (PipeWire does), the patchbay shows it.
            // The driver is closed after this thread has ended.
            const uint32_t q = driver_ ? driver_->buffer_size() : 0;
            if (q && q != live_bs_.load(std::memory_order_relaxed)) {
                live_bs_.store(q, std::memory_order_relaxed);
                reported = true;
            }
            {
                std::lock_guard<std::mutex> l(mtx_);
                if (!watch_run_.load()) break;
                bool rebuild = false;
                for (auto& n : nodes_) {
                    if (n->is_system) continue;
                    const uint32_t v = n->latency.load(std::memory_order_relaxed);
                    if (v != n->reported_latency) { n->reported_latency = v; reported = true; }
                    if (live(n.get()) && v != n->plan_latency) rebuild = true;
                }
                if (rebuild) publish_locked(build_plan_locked());
            }
            if (reported) notify();     // the patchbay shows the latency
            const uint32_t t = total_latency_.load(std::memory_order_relaxed);
            if (t != told) {
                told = t;
                auto cb = on_latency;
                if (cb) cb();           // the host of the plugin
            }
        }
    }

    /************************************************************
        realtime
    ************************************************************/

    void silence_outputs(uint32_t n) {
        n = std::min(n, CAP);
        for (auto* o : drv_out_) {
            float* b = o->audio_buffer(n);
            if (b) std::memset(b, 0, n * sizeof(float));
        }
        if (drv_midi_out_) drv_midi_out_->midi_buffer(n)->clear();
    }

    // the buffer of a source, through its delay line when it has one
    static float* fetch(const Plan::Src& s, uint32_t n) {
        return s.dl ? s.dl->process(s.buf, n) : s.buf;
    }

    void bind_audio(Plan::AIn& in, uint32_t n) {
        GraphPort* p = in.port;
        if (in.srcs.empty()) { p->abuf = silence_.get(); return; }
        if (in.srcs.size() == 1) { p->abuf = fetch(in.srcs[0], n); return; }
        float* mix = p->own_a.get();
        std::memcpy(mix, fetch(in.srcs[0], n), n * sizeof(float));
        for (size_t s = 1; s < in.srcs.size(); ++s) {
            const float* src = fetch(in.srcs[s], n);
            for (uint32_t i = 0; i < n; ++i) mix[i] += src[i];
        }
        p->abuf = mix;
    }

    void bind_midi(Plan::MIn& in) {
        GraphPort* p = in.port;
        if (in.srcs.empty()) { p->mbuf = &empty_midi_; return; }
        if (in.srcs.size() == 1) { p->mbuf = in.srcs[0]; return; }
        FixedMidiBuffer* mix = p->own_m.get();
        mix->clear();
        for (auto* s : in.srcs) mix->append(*s);
        p->mbuf = mix;
    }

    void run(const Plan& p, uint32_t n) {
        // system capture <- driver
        for (size_t i = 0; i < p.capture.size(); ++i) {
            const float* src = i < drv_in_.size() ? drv_in_[i]->audio_buffer(n) : nullptr;
            if (src) std::memcpy(p.capture[i], src, n * sizeof(float));
            else     std::memset(p.capture[i], 0, n * sizeof(float));
        }
        if (p.midi_in) {
            p.midi_in->clear();
            if (drv_midi_in_) {
                IMidiBuffer* ib = drv_midi_in_->midi_buffer(n);
                DspMidiEvent ev;
                for (uint32_t i = 0; i < ib->event_count(); ++i)
                    if (ib->get_event(i, ev)) p.midi_in->write_event(ev.frame, ev.data, ev.size);
            }
        }

        for (const Plan::Step& cst : p.steps) {
            Plan::Step& st = const_cast<Plan::Step&>(cst);   // only the ports' bound pointers change
            for (auto& o : st.aout) { std::memset(o.buf, 0, n * sizeof(float)); o.port->abuf = o.buf; }
            for (auto& o : st.mout) { o.buf->clear(); o.port->mbuf = o.buf; }
            for (auto& in : st.ain) bind_audio(in, n);
            for (auto& in : st.min) bind_midi(in);
            st.node->cb(n, st.node->ud);
        }

        // system playback -> driver
        for (size_t ch = 0; ch < drv_out_.size(); ++ch) {
            float* out = drv_out_[ch]->audio_buffer(n);
            if (!out) continue;
            if (ch >= p.playback.size() || p.playback[ch].empty()) {
                std::memset(out, 0, n * sizeof(float));
                continue;
            }
            const auto& srcs = p.playback[ch];
            std::memcpy(out, fetch(srcs[0], n), n * sizeof(float));
            for (size_t s = 1; s < srcs.size(); ++s) {
                const float* src = fetch(srcs[s], n);
                for (uint32_t i = 0; i < n; ++i) out[i] += src[i];
            }
        }
        if (drv_midi_out_) {
            IMidiBuffer* ob = drv_midi_out_->midi_buffer(n);
            ob->clear();
            if (!p.midi_out.empty()) {
                sys_midi_mix_.clear();
                for (auto* s : p.midi_out) sys_midi_mix_.append(*s);
                DspMidiEvent ev;
                for (uint32_t i = 0; i < sys_midi_mix_.event_count(); ++i)
                    if (sys_midi_mix_.get_event(i, ev)) ob->write_event(ev.frame, ev.data, ev.size);
            }
        }
    }
};
