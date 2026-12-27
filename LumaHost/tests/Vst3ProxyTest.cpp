// Vst3ConnectionProxy: the controller gets every message in the UI thread, in order.

#include <cstdio>
#include <thread>
#include <vector>

#include "Vst3ConnectionProxy.hpp"

static int failed = 0;
#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); ++failed; } } while (0)

struct Message : v3_message_cpp {
    Message* self = this;
    int refs = 1, value = 0;
    explicit Message(int v) : value(v) {
        query_interface = nullptr;
        ref = [](void* s) -> uint32_t { return ++(*static_cast<Message**>(s))->refs; };
        unref = [](void* s) -> uint32_t { return --(*static_cast<Message**>(s))->refs; };
    }
    v3_message** iface() { return reinterpret_cast<v3_message**>(&self); }
};

struct Controller : v3_connection_point_cpp {
    Controller* self = this;
    std::vector<int> got;
    std::thread::id ui = std::this_thread::get_id();
    bool wrong_thread = false;
    Controller() {
        point.notify = [](void* s, v3_message** m) -> v3_result {
            Controller* c = *static_cast<Controller**>(s);
            c->wrong_thread |= std::this_thread::get_id() != c->ui;
            c->got.push_back((*reinterpret_cast<Message**>(m))->value);
            return V3_OK;
        };
    }
    v3_connection_point** iface() { return reinterpret_cast<v3_connection_point**>(&self); }
};

int main() {
    Controller controller;
    Vst3ConnectionProxy proxy;
    proxy.open(controller.iface());
    auto send = [&](Message& m) { return v3_cpp_obj(proxy.iface())->notify(proxy.iface(), m.iface()); };

    Message a(1), b(2), c(3), d(4);
    std::thread([&] { CHECK(send(a) == V3_OK); CHECK(send(b) == V3_OK); }).join();
    CHECK(controller.got.empty());
    CHECK(a.refs == 2);                          // held by the proxy
    CHECK(send(c) == V3_OK);                     // UI thread: after the waiting ones
    CHECK((controller.got == std::vector<int>{1, 2, 3}));
    CHECK(a.refs == 1 && b.refs == 1 && c.refs == 1);
    CHECK(!controller.wrong_thread);

    std::thread([&] { send(d); }).join();
    proxy.close();                               // dropped, not delivered
    CHECK(d.refs == 1);
    proxy.deliver();
    CHECK(controller.got.size() == 3);
    CHECK(send(d) == V3_FALSE);

    printf("%s\n", failed ? "vst3 proxy: FAILED" : "vst3 proxy: ok");
    return failed ? 1 : 0;
}
