// SPDX-License-Identifier: Apache-2.0
#pragma GCC diagnostic ignored "-Wattributes"

#include "xstudio/utility/logging.hpp"
#include "xstudio/utility/caf_helpers.hpp"
#include "xstudio/utility/helpers.hpp"
#include "xstudio/atoms.hpp"
#include "xstudio/global/global_actor.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>

#include "py_opaque.hpp"
#include "py_config.hpp"
#include "py_context.hpp"

namespace caf::python {

struct ExitState {
    std::mutex mutex;
    std::condition_variable changed;
    bool exited = false;
    uint64_t cancellation[2] = {};

    void finish() {
        std::lock_guard lock(mutex);
        exited = true;
        changed.notify_all();
    }
};

struct CallbackState {
    explicit CallbackState(const py_config &config) : bindings(config.portable_bindings()) {}

    const std::unordered_map<std::string, cpp_binding_ptr> bindings;
    std::map<xstudio::utility::Uuid, py::function> functions;
    std::mutex mutex;
    std::condition_variable drained;
    bool running = false;
    bool closed = false;

    caf::result<bool> execute(const caf::message &msg, const xstudio::utility::Uuid &id);

    void close() {
        {
            std::lock_guard lock(mutex);
            closed = true;
        }
        decltype(functions) removed;
        removed.swap(functions);
    }

    // A callback that never returns must not hang quit.
    bool drain(std::chrono::steady_clock::time_point until) {
        py::gil_scoped_release release;
        std::unique_lock lock(mutex);
        return drained.wait_until(lock, until, [this] { return !running; });
    }
};

// Registration and shutdown run with the GIL. A detached actor owns its
// state until execute has released the GIL and signalled completion.
static std::vector<std::weak_ptr<CallbackState>> callback_states;
static bool callbacks_stopped = false;
// Every Link that exists. Changed only with the GIL held.
static std::vector<py_context *> live_contexts;

class ExitMonitor: public caf::event_based_actor {
  public:
    ExitMonitor(caf::actor_config &cfg, std::shared_ptr<ExitState> state)
    : caf::event_based_actor(cfg), state_(std::move(state)) {

        behavior_.assign(
            [=](node_down_msg &_msg) {
                state_->finish();
            });
    }

    ~ExitMonitor() override = default;

    caf::behavior behavior_;
    std::shared_ptr<ExitState> state_;

    caf::behavior make_behavior() override { return behavior_; }
};

// The listener runs callbacks serially on its detached thread.
class EventToPythonThreadLockerActor : public caf::event_based_actor {
  public:
    EventToPythonThreadLockerActor(caf::actor_config &cfg, std::shared_ptr<CallbackState> state)
        : caf::event_based_actor(cfg), state_(std::move(state)) {

        behavior_.assign(
            [=](xstudio::broadcast::broadcast_down_atom, const caf::actor_addr &actor) {
                auto p = actor_to_callback_uuid_.find(actor);
                if (p != actor_to_callback_uuid_.end()) {
                    actor_to_callback_uuid_.erase(p);
                }
            },
            [=](const xstudio::utility::Uuid &callback_id) {
                // stop watching

                // find actor that has its events forwarded to the callback with
                // the given ID
                auto p = actor_to_callback_uuid_.begin();
                while (p != actor_to_callback_uuid_.end()) {

                    auto q = p->second.begin();
                    while (q != p->second.end()) {
                        if (*q == callback_id) {
                            q = p->second.erase(q);
                        } else {
                            q++;
                        }
                    }

                    if (p->second.empty()) {
                        // don't need to get events from this actor any more
                        auto events_source = caf::actor_cast<caf::actor>(p->first);
                        if (events_source) {
                            mail(
                                xstudio::broadcast::leave_broadcast_atom_v,
                                caf::actor_cast<caf::actor>(this))
                                .send(events_source);
                        }
                        p = actor_to_callback_uuid_.erase(p);
                    } else {
                        p++;
                    }
                }
            },
            [=](caf::actor events_source, const xstudio::utility::Uuid &callback_id) {

                actor_to_callback_uuid_[caf::actor_cast<caf::actor_addr>(events_source)]
                    .push_back(callback_id);

                // generally events emitted by an event_group appear to come from the PARENT
                // of the event_group. This isn't 100% reliable, though, if an anon_send is
                // used for the event message it appears to come from the event_group itself.
                // So we will register the callback with the parent of the event_group, if 
                // we can find it as well as the event_group itself.
                mail(xstudio::utility::parent_atom_v).request(events_source, infinite).then(
                    [=](caf::actor_addr parent) {
                        if (parent) {
                           actor_to_callback_uuid_[caf::actor_cast<caf::actor_addr>(parent)].push_back(callback_id);
                        }
                    },
                    [=](const caf::error &) {
                        // ignore the error - 'events_source' may not have a parent.
                    });

                // join the events broadcast
                mail(
                    xstudio::broadcast::join_broadcast_atom_v,
                    caf::actor_cast<caf::actor>(this))
                    .send(events_source);
            },
            [=](xstudio::ui::keypress_monitor::hotkey_atom atom,
                const xstudio::utility::Uuid &callback,
                const xstudio::utility::Uuid &hotkey,
                const std::string &context) -> caf::result<bool> {
                return state_->execute(caf::make_message(atom, hotkey, context), callback);
            },
            [=](bool) {},
            [=](message &_msg) {
                auto src = caf::actor_cast<caf::actor_addr>(current_sender());
                auto p   = actor_to_callback_uuid_.find(src);
                if (p == actor_to_callback_uuid_.end()) {
                    spdlog::debug(
                        "Python event group callback - getting messages from unknown source.");
                } else {
                    for (const auto &id : p->second) {
                        state_->execute(_msg, id);
                    }
                }
            });
    }

    ~EventToPythonThreadLockerActor() override = default;

    caf::behavior behavior_;
    std::shared_ptr<CallbackState> state_;
    std::map<caf::actor_addr, std::vector<xstudio::utility::Uuid>> actor_to_callback_uuid_;

    caf::behavior make_behavior() override { return behavior_; }
};

inline void set_py_exception_fill(std::ostream &) {
    // end of recursion
}

template <class T, class... Ts>
void set_py_exception_fill(std::ostream &oss, T &&x, Ts &&...xs) {
    set_py_exception_fill(oss << std::forward<T>(x), std::forward<Ts>(xs)...);
}

template <class... Ts> void set_py_exception(Ts &&...xs) {
    std::ostringstream oss;
    set_py_exception_fill(oss, std::forward<Ts>(xs)...);
    throw std::runtime_error(oss.str().c_str());
}

struct LinkMailbox {
    using Clock = std::chrono::steady_clock;
    using Deadline = std::optional<Clock::time_point>;

    explicit LinkMailbox(actor_system &system) : self(system), handle(self) {}

    static std::shared_ptr<LinkMailbox> open(actor_system &system) {
        if (callbacks_stopped)
            throw std::runtime_error("Python links have stopped");
        return std::make_shared<LinkMailbox>(system);
    }

    const std::shared_ptr<ExitState> exit_state = std::make_shared<ExitState>();
    scoped_actor self;
    const actor handle;
    const xstudio::utility::Uuid wake = xstudio::utility::Uuid::generate();
    std::timed_mutex mutex;
    std::condition_variable_any changed;
    bool reading = false;
    bool closed = false;
    size_t writers = 0;
    uint64_t next_marker = 0;
    uint64_t seen_marker = 0;
    std::deque<mailbox_element_ptr> events;
    std::map<uint64_t, mailbox_element_ptr> replies;

    void close() {
        exit_state->finish();
        std::lock_guard lock(mutex);
        closed = true;
        if (reading)
            anon_mail(wake).send(handle);
        else
            end_actor();
        changed.notify_all();
    }

    // CAF waits at exit for every scoped actor, hidden or not. Python may never
    // free a Link that a daemon thread holds, so do not leave this to the
    // destructor. Call with the mutex held and no reader.
    void end_actor() { self->cleanup(caf::exit_reason::normal, nullptr); }

    std::unique_lock<std::timed_mutex> admit(Deadline deadline) {
        std::unique_lock lock(mutex, std::defer_lock);
        // Callers treat a lock that is not owned as a timeout.
        if (deadline) {
            if (!lock.try_lock_until(*deadline))
                return lock;
        } else
            lock.lock();
        return lock;
    }

    template <typename F> void write(F operation, Deadline deadline = {}) {
        auto lock = admit(deadline);
        if (!lock)
            throw std::runtime_error("Dequeue timeout");
        if (reading) {
            ++writers;
            anon_mail(wake).send(handle);
            auto ready = [this] { return !reading || closed; };
            if (deadline)
                changed.wait_until(lock, *deadline, ready);
            else
                changed.wait(lock, ready);
            --writers;
            changed.notify_all();
        }
        if (closed)
            throw std::runtime_error("Link disconnected");
        if (deadline && Clock::now() >= *deadline)
            throw std::runtime_error("Dequeue timeout");
        operation();
    }

    void route(mailbox_element_ptr ptr) {
        if (ptr->mid.is_response()) {
            auto entry = replies.find(ptr->mid.request_id().integer_value());
            if (entry == replies.end())
                return;
            entry->second = std::move(ptr);
        } else if (ptr->content().size() >= 1 &&
                   ptr->content().match_element<xstudio::utility::Uuid>(0) &&
                   ptr->content().get_as<xstudio::utility::Uuid>(0) == wake) {
            if (ptr->content().size() == 2 && ptr->content().match_element<uint64_t>(1))
                seen_marker = ptr->content().get_as<uint64_t>(1);
        } else {
            if (events.size() == 10000)
                events.pop_front();
            events.push_back(std::move(ptr));
        }
    }

    mailbox_element_ptr receive(std::optional<uint64_t> wanted, Deadline deadline) {
        bool first = true;
        std::optional<uint64_t> marker;
        for (;;) {
            auto lock = admit(deadline);
            if (!lock)
                return nullptr;
            if (closed)
                throw std::runtime_error("Link disconnected");
            if (wanted) {
                auto &reply = replies.at(*wanted);
                if (reply)
                    return std::move(reply);
            } else if (!events.empty()) {
                auto event = std::move(events.front());
                events.pop_front();
                return event;
            }
            if (first && !wanted && deadline && Clock::now() >= *deadline) {
                if (reading || writers || !self->has_next_message())
                    return nullptr;
                // A private message marks the end of the non-blocking poll.
                marker = ++next_marker;
                anon_mail(wake, *marker).send(handle);
            }
            if (marker) {
                if (seen_marker >= *marker || reading || writers || !self->has_next_message())
                    return nullptr;
            } else if (!first && deadline && Clock::now() >= *deadline) {
                return nullptr;
            }
            first = false;
            if (reading || writers) {
                if (deadline)
                    changed.wait_until(lock, *deadline);
                else
                    changed.wait(lock);
                continue;
            }
            if (self->has_next_message()) {
                auto ptr = self->next_message();
                if (!ptr)
                    continue;
                route(std::move(ptr));
                changed.notify_all();
                continue;
            }
            // One thread waits on CAF. A sender wakes it before using self.
            reading = true;
            lock.unlock();
            auto finished = xstudio::utility::make_scope_guard([&] {
                lock.lock();
                reading = false;
                if (closed)
                    end_actor();
                changed.notify_all();
            });
            if (deadline) {
                auto remaining = *deadline - Clock::now();
                if (remaining > Clock::duration::zero())
                    self->await_data(std::chrono::high_resolution_clock::now() + remaining);
            } else {
                self->await_data();
            }
        }
    }
};

bool py_context::shutdown_callbacks() {
    callbacks_stopped = true;
    std::vector<std::shared_ptr<CallbackState>> states;
    for (const auto &entry : callback_states)
        if (auto state = entry.lock())
            states.push_back(std::move(state));
    for (auto *context : live_contexts)
        context->retire_session();
    for (const auto &state : states)
        state->close();
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool drained     = true;
    for (const auto &state : states)
        drained = state->drain(until) && drained;
    return drained;
}

void py_context::start_callbacks() { callbacks_stopped = false; }

// The singleton borrows its fallback system. It must outlive every Link,
// including a Link whose last Python reference is held by its own listener.
static actor_system &link_system(int argc, char **argv) {
    // Never destroyed: CAF's destructor waits for actors that a live Link
    // keeps running, which would hang exit.
    static auto &config   = *new py_config(argc, argv);
    static auto &fallback = *new actor_system(config);
    return xstudio::utility::ActorSystemSingleton::actor_system_ref(fallback);
}

py_context::py_context(int argc, char **argv)
    : py_config(argc, argv),
      system_(link_system(argc, argv)),
      mailbox_(LinkMailbox::open(system_)) {
    live_contexts.push_back(this);
}

py_context::~py_context() {
    live_contexts.erase(
        std::remove(live_contexts.begin(), live_contexts.end(), this), live_contexts.end());
    if (auto callbacks = retire_session())
        callbacks->close();
}

actor py_context::py_self() { return mailbox_->handle; }

std::optional<message> py_context::py_build_message(const py::args &xs, int skip_args) {
    if (xs.size() < 2) {
        set_py_exception("Too few arguments to call build_message");
        return {};
    }
    auto i = xs.begin();
    while (skip_args--) ++i;
    message_builder mb;
    for (; i != xs.end(); ++i) {
        std::string type_name = PyEval_GetFuncName((*i).ptr());
        if (type_name == "dict") {
            // special case for dicts - we want to convert them to JsonStore
            try {
                py::object json_py_module = py::module_::import("json");
                py::object as_json_str    = json_py_module.attr("dumps")(*i);
                const xstudio::utility::JsonStore js(
                    nlohmann::json::parse(as_json_str.cast<std::string>()));
                mb.append(js);
                continue;
            } catch (const std::exception &err) {
                set_py_exception(
                    "Attempt to send a message to xSTUDIO with dict data that is not 'json' "
                    "compatible: ",
                    err.what());
                return {};
            }
        } /*else if (type_name == "list") {
            // special case for lists - can we convert to std::vector<ElemType> ?
            py::list lst = (*i).cast<py::list>();
            if (lst.size() > 0) {
                std::string elem_type_name = PyEval_GetFuncName(lst[0].ptr());
                type_name = fmt::format("list({})", elem_type_name);
            }
        }*/
        auto kvp = bindings().find(type_name);
        if (kvp == bindings().end()) {
            set_py_exception(
                R"(Unable to add element of type A ")",
                type_name,
                R"(" to message: type is unknown to CAF)");
            return {};
        }
        kvp->second->append(mb, *i);
    }
    return mb.move_to_message();
}

void py_context::py_send(const py::args &xs) {
    if (xs.size() < 2) {
        set_py_exception("Too few arguments to call CAF.send");
        return;
    }
    auto i    = xs.begin();
    auto dest = (*i).cast<actor>();
    auto msg  = py_build_message(xs);
    if (msg) {
        auto box = mailbox_;
        py::gil_scoped_release release;
        box->write([&] { box->self->mail(*msg).send(dest); });
    }
}

caf::actor py_context::py_spawn(const py::args &xs) {
    if (xs.size() < 1) {
        set_py_exception("Too few arguments to call py_spawn");
        return {};
    }
    auto i      = xs.begin();
    auto name   = (*i).cast<std::string>();
    auto msg    = py_build_message(xs);
    auto remote = system_.spawn<caf::actor>(name, *msg);
    if (remote)
        return *remote;
    set_py_exception("Failed to spawn actor.");
    return {};
}

caf::actor py_context::py_remote_spawn(const py::args &xs) {
    if (xs.size() < 1) {
        set_py_exception("Too few arguments to call py_remote_spawn");
        return {};
    }
    auto i      = xs.begin();
    auto name   = (*i).cast<std::string>();
    auto msg    = py_build_message(xs);
    auto remote = system_.middleman().remote_spawn<caf::actor>(
        remote_.node(), name, *msg, std::chrono::seconds(30));
    if (remote)
        return *remote;
    set_py_exception("Failed to spawn remote actor.");
    return {};
}

// void py_context::py_join(const py::args &xs) {
//     if (xs.size() < 1) {
//         set_py_exception("Too few arguments to call CAF.join");
//         return;
//     }
//     auto i   = xs.begin();
//     auto grp = (*i).cast<group>();

//     if (grp) {
//         self_->join(grp);
//         // spdlog::warn("{}", self_->joined_groups().size());
//     }
// }

// void py_context::py_leave(const py::args &xs) {
//     if (xs.size() < 1) {
//         set_py_exception("Too few arguments to call CAF.leave");
//         return;
//     }
//     auto i   = xs.begin();
//     auto grp = (*i).cast<group>();
//     if (grp)
//         self_->leave(grp);
// }

void py_context::erase_func(py::function &callback_func) {

    try {

        // acquire the GIL!
        py::gil_scoped_acquire gil;

        // erase
        callback_func = py::function();

    } catch (std::exception &e) {

        spdlog::warn("{} {}", __PRETTY_FUNCTION__, e.what());
    }
}

caf::result<bool> CallbackState::execute(
    const caf::message &msg, const xstudio::utility::Uuid &callback_id) {

    {
        std::lock_guard lock(mutex);
        if (closed)
            return false;
        running = true;
    }
    py_context::executing_callback = true;
    auto finished = xstudio::utility::make_scope_guard([this] {
        py_context::executing_callback = false;
        std::lock_guard lock(mutex);
        running = false;
        drained.notify_all();
    });
    py::gil_scoped_acquire gil;
    try {
        auto entry = functions.find(callback_id);
        if (entry == functions.end())
            return false;
        py::function callback_func = entry->second;

        // build our CAF message data into a python tuple
        py::tuple result(msg.size());
        for (size_t i = 0; i < msg.size(); ++i) {
            auto tid = msg.type_at(i);
            if (auto meta_obj = detail::global_meta_object(tid);
                not meta_obj.type_name.empty()) {
                auto kvp = bindings.find(std::string(meta_obj.type_name));
                if (kvp == bindings.end()) {
                    set_py_exception(
                        R"(Unable to add element of type B ")",
                        std::string(meta_obj.type_name),
                        R"(" to message: type is unknown to CAF)");
                    return false;
                }
                auto obj = kvp->second->to_object(msg, i);
                PyTuple_SetItem(result.ptr(), static_cast<int>(i), obj.release().ptr());
            } else {
                set_py_exception(
                    "Unable to extract element #",
                    i,
                    " from message: ",
                    "could not get portable name of ",
                    tid);
                return false;
            }
        }

        // run the callback
        return callback_func(result).is(py::bool_(true));

    } catch (std::exception &e) {

        spdlog::warn("{} {}", __PRETTY_FUNCTION__, e.what());
        return caf::make_error(caf::sec::runtime_error, e.what());
    }
}

#ifdef __GNUC__ // Check if GCC compiler is being used
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

py::tuple py_context::py_request(const py::args &xs) {

    if (xs.size() < 2) {
        set_py_exception("Too few arguments to call CAF.request");
        return py::tuple{};
    }
    auto i = xs.begin();
    auto deadline = py::isinstance<LinkDeadline>(*i)
                        ? (*i).cast<LinkDeadline>().end
                        : LinkDeadline((*i).cast<int64_t>()).end;
    ++i;
    auto dest = (*i).cast<actor>();
    auto msg  = py_build_message(xs, 2);

    if (!msg)
        return py::tuple{};

    auto box = mailbox_;
    mailbox_element_ptr found;
    {
        py::gil_scoped_release release;
        uint64_t wanted = 0;
        box->write([&] {
            auto request = box->self->request(dest, caf::infinite, *msg);
            wanted = request.id().request_id().integer_value();
            box->replies.emplace(wanted, nullptr);
        }, deadline);
        auto forget = xstudio::utility::make_scope_guard([&] {
            std::lock_guard lock(box->mutex);
            box->replies.erase(wanted);
        });
        found = box->receive(wanted, deadline);
    }
    if (box != mailbox_)
        throw std::runtime_error("Link disconnected");
    if (!found) {
        set_py_exception(R"(Dequeue timeout)");
        return py::tuple{};
    }
    if (found->content().match_element<caf::error>(0)) {
        set_py_exception(to_string(found->content().get_as<caf::error>(0)));
        return py::tuple{};
    }
    return tuple_from_message(found->mid, found->sender, std::move(found->content()));
}

std::function<void()> py_context::prepare_exit_wait(bool background) {
    auto state = mailbox_->exit_state;
    std::lock_guard lock(state->mutex);
    return [state, background, generation = state->cancellation[background]] {
        py::gil_scoped_release release;
        std::unique_lock lock(state->mutex);
        state->changed.wait(lock, [&] {
            return state->exited || state->cancellation[background] != generation;
        });
    };
}

void py_context::py_wait_for_xstudio_exit() { prepare_exit_wait()(); }

void py_context::cancel_exit_wait(bool background) {
    std::lock_guard lock(mailbox_->exit_state->mutex);
    ++mailbox_->exit_state->cancellation[background];
    mailbox_->exit_state->changed.notify_all();
}

#ifdef __GNUC__ // Check if GCC compiler is being used
#pragma GCC diagnostic pop
#endif

void py_context::py_send_exit(const py::args &xs) {
    if (xs.size() < 1) {
        set_py_exception("Too few arguments to call CAF.send_exit");
        return;
    }
    auto i    = xs.begin();
    auto dest = (*i).cast<actor>();
    ++i;
    auto box = mailbox_;
    py::gil_scoped_release release;
    box->write([&] { box->self->send_exit(dest, caf::exit_reason::user_shutdown); });
}

py::tuple py_context::tuple_from_message(
    const message_id mid, const strong_actor_ptr sender, const message &msg) {

    py::tuple result(msg.size() + 2);
    // spdlog::warn("is_async {}, is_request {}, is_response {} msg size {}",
    // mid.is_async(), mid.is_request(), mid.is_response(), msg.size());
    // spdlog::warn("Request id {}", std::to_string(mid.response_id().integer_value()));
    // spdlog::warn("Response answered {} id
    // {}", mid.is_answered(), std::to_string(mid.request_id().integer_value()));

    for (size_t i = 0; i < msg.size(); ++i) {
        auto tid = msg.type_at(i);
        if (auto meta_obj = detail::global_meta_object(tid); not meta_obj.type_name.empty()) {
            auto kvp = portable_bindings().find(std::string(meta_obj.type_name));
            if (kvp == portable_bindings().end()) {
                set_py_exception(
                    R"(Unable to add element of type C ")",
                    std::string(meta_obj.type_name),
                    R"(" to message: type is unknown to CAF)");
                return py::tuple{};
            }
            auto obj = kvp->second->to_object(msg, i);
            PyTuple_SetItem(result.ptr(), static_cast<int>(i), obj.release().ptr());
        } else {
            set_py_exception(
                "Unable to extract element #",
                i,
                " from message: ",
                "could not get portable name of ",
                tid);
            return py::tuple{};
        }
    }
    if (mid.is_response())
        PyTuple_SetItem(
            result.ptr(), msg.size(), PyLong_FromSize_t(mid.request_id().integer_value()));
    else if (mid.is_async())
        PyTuple_SetItem(
            result.ptr(), msg.size(), PyLong_FromSize_t(mid.response_id().integer_value()));
    else
        PyTuple_SetItem(result.ptr(), msg.size(), PyLong_FromSize_t(0));

    PyTuple_SetItem(
        result.ptr(),
        msg.size() + 1,
        py::cast(caf::actor_cast<caf::actor>(sender)).release().ptr());

    return result;
}

py::tuple py_context::py_dequeue() {
    auto box = mailbox_;
    mailbox_element_ptr ptr;
    {
        py::gil_scoped_release release;
        ptr = box->receive({}, {});
    }
    if (box != mailbox_)
        throw std::runtime_error("Link disconnected");
    return tuple_from_message(ptr->mid, ptr->sender, std::move(ptr->content()));
}

py::tuple
py_context::py_dequeue_with_timeout(xstudio::utility::absolute_receive_timeout timeout) {
    auto remaining = timeout.value() - decltype(timeout)::clock_type::now();
    LinkDeadline deadline(0);
    deadline.end += remaining;
    return dequeue_until(deadline);
}

py::tuple py_context::dequeue_until(LinkDeadline deadline) {
    auto box = mailbox_;
    mailbox_element_ptr ptr;
    {
        py::gil_scoped_release release;
        ptr = box->receive({}, deadline.end);
    }
    if (box != mailbox_)
        throw std::runtime_error("Link disconnected");
    if (!ptr) {
        set_py_exception(R"(Dequeue timeout)");
        return py::tuple{};
    }
    return tuple_from_message(ptr->mid, ptr->sender, std::move(ptr->content()));
}

xstudio::utility::Uuid py_context::py_add_message_callback(const py::args &xs) {

    // this is called from Python plugins so that event messages from some
    // actor in xstudio's system can be watched via a python callback function
    // in the plugin.

    xstudio::utility::Uuid uuid = xstudio::utility::Uuid::generate();

    if (callbacks_stopped)
        throw std::runtime_error("Python callbacks have stopped");

    if (xs.size() == 2) {

        auto i = xs.begin();
        // this is the xstudio actor that
        auto remote_actor = (*i).cast<caf::actor>();
        i++;
        auto callback_func = (*i).cast<py::function>();
        auto addr          = caf::actor_cast<caf::actor_addr>(remote_actor);

        // spawn a listener actor to receive the event messages. THis will
        // run the Python callback (after acquiring the GIL)
        if (!message_callback_handler_actor_) {
            // Keep callback delivery independent of the media reader pool.
            callbacks_ = std::make_shared<CallbackState>(*this);
            callback_states.erase(
                std::remove_if(callback_states.begin(), callback_states.end(),
                               [](const auto &entry) { return entry.expired(); }),
                callback_states.end());
            callback_states.push_back(callbacks_);
            message_callback_handler_actor_ =
                system_.spawn<EventToPythonThreadLockerActor, caf::detached>(callbacks_);
        }

        // here we store the python function object - the callback in the Python
        // code
        callbacks_->functions[uuid] = callback_func;

        // here we message our 'watcher'. It will join the event group of
        // the 'remote_actor' and when it gets event messages from that actor
        // it will run the py_callback
        anon_mail(remote_actor, uuid).send(message_callback_handler_actor_);

    } else {
        throw std::runtime_error(
            "Set message callback expecting tuple of size 2 "
            "(remote_event_group_actor, callack_func).");
    }
    return uuid;
}

void py_context::py_remove_message_callback(const xstudio::utility::Uuid &id) {

    if (message_callback_handler_actor_) {
        anon_mail(id).send(message_callback_handler_actor_);
    }
    if (!callbacks_ || !callbacks_->functions.erase(id)) {
        throw std::runtime_error(
            "py_remove_message_callback - callback handler ID not recognised.");
    }
}

std::shared_ptr<CallbackState> py_context::retire_session() {
    mailbox_->close();
    if (exit_monitor_)
        anon_send_exit(exit_monitor_, caf::exit_reason::user_shutdown);
    exit_monitor_ = actor();
    if (message_callback_handler_actor_)
        anon_send_exit(message_callback_handler_actor_, caf::exit_reason::user_shutdown);
    message_callback_handler_actor_ = actor();
    return std::move(callbacks_);
}

void py_context::disconnect() {
    host_.clear();
    port_ = 0;
    remote_ = actor();
    embedded_python_actor_ = actor();
    auto callbacks = retire_session();
    if (!callbacks_stopped)
        mailbox_ = LinkMailbox::open(system_);
    if (callbacks)
        callbacks->close();
}

bool py_context::connect_remote(std::string host, uint16_t port) {
    disconnect();
    if (callbacks_stopped)
        throw std::runtime_error("Python links have stopped");

    // This will be null in xstudio_python case, but we expect that
    embedded_python_actor_ =
        system_.registry().template get<caf::actor>(xstudio::embedded_python_registry);

    exit_monitor_ = system_.spawn<ExitMonitor>(mailbox_->exit_state);

    auto actor = system_.middleman().remote_actor(host, port);
    if (actor) {
        remote_ = *actor;
        host_   = host;
        port_   = port;
        system_.monitor(remote_.node(), caf::actor_cast<caf::actor_addr>(exit_monitor_));
    }
    return static_cast<bool>(actor);
}

bool py_context::connect_local(caf::actor actor) {

    disconnect();
    if (callbacks_stopped)
        throw std::runtime_error("Python links have stopped");

    // This will be null in xstudio_python case, but we expect that
    embedded_python_actor_ =
        system_.registry().template get<caf::actor>(xstudio::embedded_python_registry);

    remote_ = actor;
    return static_cast<bool>(actor);
}

/*xstudio::utility::JsonStore py_context::process_non_specific_message(message &msg) {

    // acquire the GIL!
    py::gil_scoped_acquire gil;

    // Is this message a request to process
    if (msg.size() >=3) {
        if (msg.match_element<xstudio::embedded_python::python_exec_plugin_method_atom>(0) &&
            msg.match_element<std::string>(1) &&
            msg.match_element<std::string>(2))
        {
            std::string plugin_name = msg.get_as<std::string>(1);
            std::string plugin_method = msg.get_as<std::string>(2);
            py::tuple args(msg.size()-3);

            // build our CAF message data into a python tuple
            for (size_t i = 3; i < msg.size(); ++i) {
                auto tid = msg.type_at(i);
                if (auto meta_obj = caf::detail::global_meta_object(tid);
                    not meta_obj.type_name.empty()) {
                    auto kvp = portable_bindings().find(std::string(meta_obj.type_name));
                    if (kvp == portable_bindings().end()) {
                        std::string err(fmt::format("Unable to extract element from message:
type {} not known to CAF.", std::string(meta_obj.type_name))); throw
std::runtime_error(err.c_str());
                    }
                    auto obj = kvp->second->to_object(msg, i);
                    PyTuple_SetItem(args.ptr(), static_cast<int>(i-3), obj.release().ptr());
                } else {
                    std::string err(fmt::format("Unable to extract element {} from message:
could not get portable name of {}", i, to_string(msg), tid)); throw
std::runtime_error(err.c_str());
                }
            }

            try {
                auto g = py::globals();
                if (g.contains(py::str("XSTUDIO"))) {

                    py::object xstudio_link = g["XSTUDIO"];
                    py::object plugin =
                        xstudio_link.attr("get_named_python_plugin_instance")(plugin_name);
                    py::object result = plugin.attr(plugin_method.c_str())(*args);
                    return result.cast<xstudio::utility::JsonStore>();
                } else {
                    throw std::runtime_error("Couldn't import XSTUDIO module.");
                }
            } catch (py::error_already_set &e) {
                e.restore();
                throw;
            }
        }
    } else {
        std::string err(fmt::format("Unrecognised message: {}", to_string(msg)));
        throw std::runtime_error(err.c_str());
    }
    return xstudio::utility::JsonStore();
}*/

} // namespace caf::python