
/*
 * Vst3ConnectionProxy.hpp
 *
 * SPDX-License-Identifier:  BSD-3-Clause
 *
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

#pragma once

#include <atomic>
#include <deque>
#include <mutex>
#include <thread>

#include "travesty/message.h"

/****************************************************************
    Vst3ConnectionProxy - sits between the component and the controller

    The controller expects notify() in the UI thread, a component sends
    its messages from any thread. The component is connected to this
    proxy: a message of the UI thread goes through at once, every other
    one is held (with a reference) until deliver() in the UI thread.
****************************************************************/

class Vst3ConnectionProxy : public v3_connection_point_cpp {
public:
    Vst3ConnectionProxy() {
        query_interface = qi;
        ref = add_ref;
        unref = release;
        point.connect = [](void*, v3_connection_point**) -> v3_result { return V3_OK; };
        point.disconnect = [](void*, v3_connection_point**) -> v3_result { return V3_OK; };
        point.notify = [](void* self, v3_message** m) -> v3_result {
            return (*static_cast<Vst3ConnectionProxy**>(self))->notify(m);
        };
    }
    ~Vst3ConnectionProxy() { close(); }

    Vst3ConnectionProxy(const Vst3ConnectionProxy&) = delete;
    Vst3ConnectionProxy& operator=(const Vst3ConnectionProxy&) = delete;

    // what the component gets as its peer
    v3_connection_point** iface() { return reinterpret_cast<v3_connection_point**>(&self_); }

    // the controller to deliver to; the calling thread is the UI thread
    void open(v3_connection_point** controller) {
        set_ui_thread();
        std::lock_guard<std::mutex> l(mtx_);
        target_ = controller;
    }

    void set_ui_thread() { ui_thread_.store(std::this_thread::get_id()); }

    // UI thread: pass on what other threads have sent
    void deliver() {
        set_ui_thread();
        // only what is here now: a controller may answer with the next message
        for (size_t n = size(); n > 0; --n) {
            v3_message** m = nullptr;
            v3_connection_point** to = nullptr;
            {
                std::lock_guard<std::mutex> l(mtx_);
                if (queue_.empty() || !target_) return;
                m = queue_.front();
                queue_.pop_front();
                to = target_;
            }
            v3_cpp_obj(to)->notify(to, m);
            v3_cpp_obj_unref(m);
        }
    }

    // drop what is left, nothing is delivered afterwards
    void close() {
        std::deque<v3_message**> left;
        {
            std::lock_guard<std::mutex> l(mtx_);
            target_ = nullptr;
            left.swap(queue_);
        }
        for (v3_message** m : left) v3_cpp_obj_unref(m);
    }

    size_t size() {
        std::lock_guard<std::mutex> l(mtx_);
        return queue_.size();
    }

private:
    static constexpr size_t MAX_QUEUED = 4096;      // when nobody delivers

    v3_result notify(v3_message** m) {
        if (!m) return V3_INVALID_ARG;
        if (std::this_thread::get_id() == ui_thread_.load()) {
            deliver();                              // keep the order
            v3_connection_point** to;
            {
                std::lock_guard<std::mutex> l(mtx_);
                to = target_;
            }
            return to ? v3_cpp_obj(to)->notify(to, m) : V3_FALSE;
        }
        std::lock_guard<std::mutex> l(mtx_);
        if (!target_ || queue_.size() >= MAX_QUEUED) return V3_FALSE;
        v3_cpp_obj_ref(m);
        queue_.push_back(m);
        return V3_OK;
    }

    static v3_result V3_API qi(void* self, const v3_tuid iid, void** obj) {
        if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_connection_point_iid)) {
            *obj = self;
            return V3_OK;
        }
        *obj = nullptr;
        return V3_NO_INTERFACE;
    }
    static uint32_t V3_API add_ref(void*) { return 1; }      // lives as long as the host
    static uint32_t V3_API release(void*) { return 1; }

    Vst3ConnectionProxy* self_ = this;
    std::mutex mtx_;
    std::deque<v3_message**> queue_;
    v3_connection_point** target_ = nullptr;
    std::atomic<std::thread::id> ui_thread_{};
};
