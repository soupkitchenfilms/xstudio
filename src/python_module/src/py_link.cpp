// SPDX-License-Identifier: Apache-2.0
#ifdef __GNUC__ // Check if GCC compiler is being used
#pragma GCC diagnostic ignored "-Wattributes"
#endif

#include "py_opaque.hpp"

// CAF_PUSH_WARNINGS
#include "pybind11_json/pybind11_json.hpp"
#include <pybind11/operators.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/stl_bind.h>
#include <pybind11/complex.h>
#include <pybind11/functional.h>
#include <pybind11/chrono.h>
// CAF_POP_WARNINGS

#include "py_config.hpp"
#include "py_context.hpp"
#include "xstudio/ui/keyboard.hpp"
#include "xstudio/utility/helpers.hpp"

using namespace xstudio;
namespace py = pybind11;

void py_link(py::module_ &m) {
    py::class_<caf::python::LinkDeadline>(m, "LinkDeadline")
        .def(py::init<int64_t>())
        .def("remaining", &caf::python::LinkDeadline::remaining);
    caf::python::py_context::start_callbacks();
    py::class_<caf::python::py_context>(m, "Link")
        .def(py::init<>())
        .def("connect_remote", &caf::python::py_context::connect_remote)
        .def("connect_local", &caf::python::py_context::connect_local)
        .def_static("_shutdown_callbacks", &caf::python::py_context::shutdown_callbacks)
        .def(
            "trigger_hotkey",
            [](caf::python::py_context &link,
               caf::actor remote,
               const std::string &name,
               int timeout_ms) {
                if (!remote)
                    throw std::runtime_error("Link disconnected");
                if (link.executing_callback || link.system_.registry().get<caf::actor>(
                        ui::studio_ui_thread_registry_key()))
                    throw std::runtime_error(
                        "Use trigger_hotkey_async from an xStudio GUI or message callback");
                const auto timeout = std::chrono::milliseconds(timeout_ms);
                caf::scoped_actor caller(link.system_);
                auto keyboard = utility::request_receive_wait<caf::actor>(
                    *caller, remote, timeout, global::get_actor_from_registry_atom_v,
                    keyboard_events);
                return utility::request_receive_wait<bool>(
                    *caller, keyboard, timeout, ui::keypress_monitor::hotkey_atom_v, name, true);
            },
            py::call_guard<py::gil_scoped_release>())
        .def("disconnect", &caf::python::py_context::disconnect)
        .def("dequeue_until", &caf::python::py_context::dequeue_until)
        .def("send", &caf::python::py_context::py_send, "Sends a message to an actor")    
        .def(
            "wait_for_xstudio_exit",
            &caf::python::py_context::py_wait_for_xstudio_exit,
            "Blocks until xSTUDIO exits or the wait is cancelled.")
        .def("prepare_exit_wait", &caf::python::py_context::prepare_exit_wait,
             py::arg("background") = false)
        .def("cancel_exit_wait", &caf::python::py_context::cancel_exit_wait,
             py::arg("background") = false)
        .def(
            "request",
            &caf::python::py_context::py_request,
            "Sends a message to an actor, tracks response")
        .def(
            "send_exit",
            &caf::python::py_context::py_send_exit,
            "Sends exit message to an actor")
        .def(
            "dequeue_message",
            &caf::python::py_context::py_dequeue,
            "Receives the next message")
        .def(
            "dequeue_message_with_timeout",
            &caf::python::py_context::py_dequeue_with_timeout,
            "Receives the next message")
        .def(
            "add_message_callback",
            &caf::python::py_context::py_add_message_callback,
            "Add a python callback function, called every time the given Actor's event group "
            "generates a message. ")
        .def(
            "remove_message_callback",
            &caf::python::py_context::py_remove_message_callback,
            "Remove a python callback function. ")
        .def("callback_actor", [](caf::python::py_context &link) {
            return link.message_callback_handler_actor_;
        })
        .def("spawn", &caf::python::py_context::py_spawn, "Spawn actor")
        .def("remote_spawn", &caf::python::py_context::py_remote_spawn, "Spawn remote actor")
        // .def("join", &caf::python::py_context::py_join, "Join event group")
        // .def("leave", &caf::python::py_context::py_leave, "Leave event group")
        .def("self", &caf::python::py_context::py_self, "Returns the global self handle")
        .def("remote", &caf::python::py_context::py_remote, "Returns the remote handle")
        .def("set_remote", &caf::python::py_context::py_set_remote, "Set the remote handle")
        .def("host", &caf::python::py_context::host, "Remote host")
        .def("port", &caf::python::py_context::port, "Remote port");
    py::module_::import("atexit").attr("register")(m.attr("Link").attr("_shutdown_callbacks"));
}