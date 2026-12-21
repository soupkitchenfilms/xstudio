// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <vector>
#include <caf/all.hpp>
#include <caf/config.hpp>
#include <caf/io/all.hpp>

CAF_PUSH_WARNINGS
#include "pybind11_json/pybind11_json.hpp"
#include <pybind11/operators.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/stl_bind.h>
#include <pybind11/complex.h>
#include <pybind11/functional.h>
#include <pybind11/chrono.h>
CAF_POP_WARNINGS

#include "xstudio/utility/caf_helpers.hpp"
#include "xstudio/utility/uuid.hpp"
#include "xstudio/utility/json_store.hpp"

namespace caf::python {

namespace py = pybind11;

class py_config;
struct CallbackState;
struct LinkMailbox;

struct LinkDeadline {
    using Clock = std::chrono::steady_clock;
    explicit LinkDeadline(int64_t ms) : end(Clock::now() + std::chrono::milliseconds(ms)) {}
    double remaining() const {
        return std::chrono::duration<double>(end - Clock::now()).count();
    }
    Clock::time_point end;
};

class py_context : public py_config {
  public:
    py_context(int argc = 0, char **argv = nullptr);

    virtual ~py_context();

    inline static thread_local bool executing_callback = false;

    std::optional<message> py_build_message(const py::args &xs, int skip_args=1);
    void py_send(const py::args &xs);
    void py_join(const py::args &xs);
    void py_leave(const py::args &xs);
    py::tuple py_request(const py::args &xs);
    void py_send_exit(const py::args &xs);
    py::tuple
    tuple_from_message(const message_id mid, const strong_actor_ptr sender, const message &msg);

    // xstudio::utility::JsonStore process_non_specific_message(message &msg);

    void erase_func(py::function &callback_func);

    void py_wait_for_xstudio_exit();
    void cancel_exit_wait(bool background = false);
    std::function<void()> prepare_exit_wait(bool background = false);
    py::tuple py_dequeue();
    py::tuple dequeue_until(LinkDeadline deadline);
    py::tuple py_dequeue_with_timeout(xstudio::utility::absolute_receive_timeout timeout);
    xstudio::utility::Uuid py_add_message_callback(const py::args &xs);
    void py_remove_message_callback(const xstudio::utility::Uuid &id);

    actor py_self();
    actor py_remote() { return remote_; }
    actor py_spawn(const py::args &xs);
    actor py_remote_spawn(const py::args &xs);

    void py_set_remote(actor act) { remote_ = act; }
    void disconnect();
    // xstudio::utility::version_atom version_atom() { return
    // xstudio::utility::version_atom_v;
    // }

    bool connect_remote(std::string host, uint16_t port);
    bool connect_local(caf::actor actor);
    std::string host() { return host_; }
    uint16_t port() { return port_; }

  public:
    std::string host_;
    uint16_t port_{0};

    void call_func();

    actor_system &system_;

    scoped_actor control_;
    std::shared_ptr<LinkMailbox> mailbox_;
    actor remote_;
    actor embedded_python_actor_;
    actor exit_monitor_;
    py::function my_func;

    caf::actor message_callback_handler_actor_;
    std::shared_ptr<CallbackState> callbacks_;
    static bool shutdown_callbacks();
    static void start_callbacks();
    std::shared_ptr<CallbackState> retire_session();
    std::map<xstudio::utility::Uuid, py::object> plugin_registry_;
};
} // namespace caf::python
