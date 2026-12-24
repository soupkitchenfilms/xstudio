# SPDX-License-Identifier: Apache-2.0
"""xStudio Connection API.

Controls xStudio connections.
"""

from xstudio.core import LinkDeadline
from xstudio.core import version_atom, authenticate_atom
from xstudio.core import get_application_mode_atom, broadcast_down_atom
from xstudio.core import join_broadcast_atom, exit_atom, api_exit_atom, leave_broadcast_atom, get_event_group_atom
from xstudio.core import error, Link, JsonStore, LogLevel
from xstudio.core import XSTUDIO_LOCAL_PLUGIN_PATH
from xstudio.api import API
from xstudio.core import RemoteSessionManager, remote_session_path
import uuid
import os
import traceback
from collections import deque
from pathlib import Path
from threading import Thread, Lock, Event, current_thread, get_ident, local


class _FairLock(object):
    """Serve link callers in arrival order while allowing nested calls."""

    def __init__(self):
        self._mutex = Lock()
        self._waiters = deque()
        self._owner = None
        self._depth = 0

    def acquire(self, deadline=None):
        me = get_ident()
        ticket = None
        timeout = -1 if deadline is None else max(0, deadline.remaining())
        try:
            if not self._mutex.acquire(timeout=timeout):
                return False
            try:
                if self._owner == me:
                    self._depth += 1
                    return True
                if self._owner is None:
                    self._owner = me
                    self._depth = 1
                    return True
                ticket = (me, Event())
                self._waiters.append(ticket)
            finally:
                self._mutex.release()
            if ticket[1].wait(None if deadline is None else max(0, deadline.remaining())):
                return True
            with self._mutex:
                if self._owner == me:
                    self._handoff()
                else:
                    self._waiters.remove(ticket)
            return False
        except BaseException:
            if ticket is not None:
                with self._mutex:
                    if self._owner == me:
                        self._handoff()
                    elif ticket in self._waiters:
                        self._waiters.remove(ticket)
            raise

    def _handoff(self):
        if self._waiters:
            self._owner, event = self._waiters.popleft()
            self._depth = 1
            event.set()
        else:
            self._owner = None
            self._depth = 0

    def release(self):
        with self._mutex:
            if self._owner != get_ident():
                return
            self._depth -= 1
            if self._depth:
                return
            self._handoff()

    def __enter__(self):
        self.acquire()
        return self

    def __exit__(self, *exc):
        self.release()

class Connection(object):
    """Handle connection to xstudio."""
    APP_TYPE_XSTUDIO = "XSTUDIO"
    APP_TYPE_XSTUDIO_GUI = "XSTUDIO_GUI"

    def __init__(self, auto_connect=False, background_processing=False, debug=False, load_python_plugins=False):
        """Create connection object.

        Kwargs:
           auto_connect (bool): Connect on creation.
           background_processing (bool): Spawn thread on connection to monitor queue..
           debug (bool): Output debug information.
        """
        self.link = Link()
        # Serialises all mailbox traffic across threads
        self.link_lock = _FairLock()
        self._dispatcher = Lock()
        self._dispatching = local()
        self.connected = False
        self.app_type = None
        self.app_version = None
        self._api = None
        self.default_timeout_ms = 10000
        self.debug = debug

        self.responses = {}

        self.broadcast_handlers = {}
        self.broadcast_channel = {}
        self.keep_processing = True
        self.background_processing = background_processing

        self.queue_thread = None
        self._processing_lock = Lock()

        self.plugins = {}
        self.hud_plugins = {}
        self.__last_hud_data_media_items = None
        self.__last_hud_data = None

        if auto_connect:
            self.connect_remote_auto()

        if load_python_plugins:
            self.load_python_plugins()


    def enable_background_processing(self, state=True):
        """Enable auto background processing of queue.

        Kwargs:
           state (bool): set active or not.
        """

        self.background_processing = state
        if self.background_processing:
            self.start_background_processing()
        else:
           self.stop_background_processing()

    def api_handler(self, sender, req_id, event):
        """Handler for API exit.

        Args:
           sender (Actor): Sender of broadcast message.
           req_id (int): Message id.
           event (tuple): Message.

        """
        if len(event) == 1 and (
            (type(event[0]) == type(broadcast_down_atom())) or
            (type(event[0]) == type(api_exit_atom())) or
            (type(event[0]) == type(exit_atom()))):
            self.disconnect()

    def add_event_callback(self, remote, handler):
        """Add a callback function to recieve event broadcasts from some actor

        Args:
           remote (Actor): Owner of broadcast actor.
           handler (func(sender, req_id, event)): Handler to install.

        Returns:
            handler_id(str): Handler Id.
        """
        agrp = self.get_broadcast(remote)
        return self.link.add_message_callback(
                agrp, handler
            )

    def add_handler(self, remote, handler):
        """Add handler to remote broadcasts.

        Args:
           remote (Actor): Owner of broadcast actor.
           handler (func(sender, req_id, event)): Handler to install.

        Returns:
            handler_id(str): Handler Id.
        """
        agrp = self.get_broadcast(remote)
        self.join_broadcast(agrp)
        return self.add_broadcast_handler(agrp, remote, handler)

    # should use get_event_group...
    def get_broadcast(self, remote):
        """Request broadcast actor.

        Args:
           remote (Actor): Target actor.

        Returns:
            broadcast(Actor): Broadcast actore for remote.
        """
        return self.request_receive(remote, get_event_group_atom())[0]

    def join_broadcast(self, broadcast):
        """Join broadcast actor.

        Args:
           broadcast (Actor): Broadcast actor.

        Returns:
            success(bool): Broadcast joined.
        """
        if str(broadcast) not in self.broadcast_channel:
            if self.request_receive(broadcast, join_broadcast_atom())[0]:
                self.broadcast_channel[str(broadcast)] = {}
            else:
                return False

        return True

    def leave_broadcast(self, broadcast, send_leave=True):
        """Leave broadcast.

        Args:
           broadcast (Actor): Millisecs to process for.
           send_leave (bool): Notify actor we're leaving.
        """
        if send_leave:
            self.request_receive(broadcast, leave_broadcast_atom())

        broadcast_key = str(broadcast)
        for i in list(self.broadcast_channel[broadcast_key].keys()):
            self.remove_handler(i)
        del self.broadcast_channel[broadcast_key]

    def stop_processing_events(self):
        """Stop processing events forever."""
        with self._processing_lock:
            self.keep_processing = False
            self.link.cancel_exit_wait()

    def process_events_forever(self, timeout=10):
        """Process pending events forever."""
        self.process_events(timeout, True)

    def process_events(self, timeout=10, forever=False):
        """Process pending events.

        Args:
           timeout (int): Millisecs to process for.
           forever (bool): Don't return until API shutsdown.
        """
        with self._processing_lock:
            self.keep_processing = True
            if forever:
                wait = self.link.prepare_exit_wait()
        if forever:
            wait()
        else:
            while self.connected and self.keep_processing:
                self.dequeue_messages(timeout)
                break

    def add_broadcast_handler(self, broadcast, sender, handler):
        """Add handler for broadcast.

        Args:
           broadcast (Actor): Handle identifier.
           sender (Actor): Handle identifier.
           handler (func(sender, req_id, event)): Handler function.

        Returns:
            handler_id(str): Id for handler.
        """
        sender = str(sender)
        broadcast = str(broadcast)

        if broadcast not in self.broadcast_channel:
            raise RuntimeError("Join broadcast first")
            # self.broadcast_channel[broadcast] = {}

        if sender not in self.broadcast_handlers:
            self.broadcast_handlers[sender] = {}

        result = str(uuid.uuid4())

        self.broadcast_handlers[sender][result] = handler
        self.broadcast_channel[broadcast][result] = handler

        return result

    def remove_handler(self, handler_id):
        """Remove event handler.

        Args:
           handler_id (str): Handle identifier.

        Returns:
            result(bool): Success.
        """
        result = False
        for i in self.broadcast_handlers.keys():
            if handler_id in self.broadcast_handlers[i]:
                del self.broadcast_handlers[i][handler_id]
                result = True
                break

        for i in self.broadcast_channel.keys():
            if handler_id in self.broadcast_channel[i]:
                del self.broadcast_channel[i][handler_id]
                result = True
                break
        return result

    # can include broadcast down..
    def handle_broadcast(self, event):
        """Handle broadcast type events.

        Args:
           event (Message tuple): The event.
        """
        req_id = event[-2]
        sender = event[-1]
        sender_key = str(sender)

        dispatcher = getattr(self._dispatching, "session", None)
        handlers = self.broadcast_handlers.get(sender_key)
        channel = handlers is None
        if channel:
            handlers = self.broadcast_channel.get(sender_key, {})
        for handler in list(handlers.values()):
            if dispatcher is not None and dispatcher is not self._dispatcher:
                return
            handler(sender, req_id, event[:-2])
        if (channel and sender_key in self.broadcast_channel and len(event) == 3
                and type(event[0]) == type(broadcast_down_atom())
                and (dispatcher is None or dispatcher is self._dispatcher)):
            self.leave_broadcast(sender, False)

    def get_authentication_from_stdin(self):
        """Request lock key from user.

        Args:
           lock (str): Lock name.

        Returns:
            user_input(str): String entered by user.
        """
        return input("Enter script key or user<SPACE>password for remote session {}:{}: ".format(self.link.host, self.link.port))

    def connect_local(self, actor):
        """Connect to in-process actor.

        Args:
           actor (actor): Actor object.
        """
        self.disconnect()
        connected = self.link.connect_local(actor)
        if connected:
            self.negotiate()
        else:
            raise RuntimeError("Failed to connect")

    def connect_remote_auto(self, session=None, authentication_callback=None):
        """Connect to xStudio using session file.

        Kwargs:
           session (str): Session name.
           authentication_callback (func): Callback for authentication.
        """
        r = RemoteSessionManager(remote_session_path())
        if session is None:
            s = r.first_api()
        else:
            s = r.find(session)
        self.connect_remote(s.host(), s.port(), authentication_callback)

    def connect_remote(self, host, port, authentication_callback=None):
        """Connect to xStudio using host/port.

        Args:
           host (str): Host name / IP.
           port (int): Host port number.

        Kwargs:
           authentication_callback (func): Callback for authentication.
        """
        if authentication_callback is None:
            authentication_callback = self.get_authentication_from_stdin

        self.disconnect()
        connected = self.link.connect_remote(host, port)
        if connected:
            self.negotiate(authentication_callback)
        else:
            raise RuntimeError("Failed to connect")

    def negotiate(self, authentication_callback=None):
        """Negotiate connection, also handles authentication.

        Kwargs:
           authentication_callback (func): Callback for authentication.
        """
        self.app_version = self.request_receive(self.link.remote(), version_atom())[0]
        self.app_type = self.request_receive(self.link.remote(), get_application_mode_atom())[0]


        try:
            self.link.set_remote(self.request_receive(self.link.remote(), authenticate_atom())[0])
        except:
            if authentication_callback:
                auth = authentication_callback().split()
                if len(auth) == 2:
                    self.link.set_remote(self.request_receive(self.link.remote(), authenticate_atom(), auth[0], auth[1])[0])
                elif len(auth) == 1:
                    self.link.set_remote(self.request_receive(self.link.remote(), authenticate_atom(), auth[0])[0])
                else:
                    raise
            else:
                raise

        self.connected = True

        # clear old handlers..
        self.broadcast_channel = {}
        self.broadcast_handlers = {}
        self._dispatcher = Lock()

        # connect to api broadcast.
        broadcast = self.request_receive(self.link.remote(), get_event_group_atom())[0]
        self.join_broadcast(broadcast)
        self.add_broadcast_handler(broadcast, self.link.remote(), self.api_handler)
        if self.background_processing:
            self.start_background_processing()

    def stop_background_processing(self):
        """Stop event processing thread."""
        with self._processing_lock:
            self._stop_background_processing()

    def _stop_background_processing(self):
        thread = self.queue_thread
        if thread is None:
            return
        self.link.cancel_exit_wait(True)
        if thread is not None and thread is not current_thread():
            thread.join()
        self.queue_thread = None

    def start_background_processing(self):
        """Start event processing thread."""
        with self._processing_lock:
            self._stop_background_processing()
            thread = Thread(target=self.link.prepare_exit_wait(True))
            thread.start()
            self.queue_thread = thread


    def __del__(self):
        self.disconnect()

    def remote(self):
        """Remote connection object.

        Returns:
            Connection(object): None if not connected.
        """
        if self.connected:
            return self.link.remote()

        return None

    def request_receive(self, *args):
        """Send message and return response."""
        return self.request_receive_timeout(self.default_timeout_ms, *args)

    def request_receive_timeout(self, timeout_milli, *args):
        """Send message and return response."""
        deadline = LinkDeadline(timeout_milli)
        if not self.link_lock.acquire(deadline):
            raise RuntimeError("Dequeue timeout")
        try:
            return self.link.request(deadline, *args)
        finally:
            self.link_lock.release()

    def spawn(self, *args):
        """Spawn remote actor

        Args:
           args (args): Arguments to send.
        """
        result = None

        if self.connected:
            with self.link_lock:
                result = self.link.spawn(*args)

        return result

    def remote_spawn(self, *args):
        """Spawn remote actor

        Args:
           args (args): Arguments to send.
        """
        result = None

        if self.connected:
            with self.link_lock:
                result = self.link.remote_spawn(*args)

        return result

    def send(self, *args):
        """Send message, ignore reponse

        Args:
           args (args): Arguments to send.
        """
        if self.connected:
            with self.link_lock:
                self.link.send(*args)

    def dequeue_messages(self, timeout=10):
        """Pop waiting messages"""
        try:
            self._dequeue_messages(timeout)
        except (TimeoutError, SystemError):
            pass

    def _dequeue_messages(self, timeout_milli, watch_for=None):
        if watch_for is not None and self.responses.get(watch_for) is not None:
            return

        deadline = LinkDeadline(timeout_milli)
        dispatcher = self._dispatcher
        if dispatcher is None or getattr(self._dispatching, "session", None) is not None:
            return
        if not dispatcher.acquire(timeout=max(0, deadline.remaining())):
            return
        try:
            self._dispatching.session = dispatcher
            while dispatcher is self._dispatcher:
                if not self.link_lock.acquire(deadline):
                    return
                try:
                    if dispatcher is not self._dispatcher:
                        return
                    if timeout_milli > 0 and deadline.remaining() <= 0:
                        return
                    msg = self.link.dequeue_until(deadline)
                except RuntimeError as error:
                    if dispatcher is not self._dispatcher:
                        return
                    if str(error) == "Dequeue timeout":
                        raise TimeoutError("Dequeue timeout") from error
                    raise
                finally:
                    self.link_lock.release()
                if dispatcher is not self._dispatcher:
                    return
                req_id = msg[-2]
                if req_id in self.responses:
                    self.responses[req_id] = msg
                    if req_id == watch_for:
                        return
                else:
                    self.handle_broadcast(msg)
                if timeout_milli > 0 and deadline.remaining() <= 0:
                    return
        finally:
            self._dispatching.session = None
            dispatcher.release()

    def disconnect(self):
        """Disconnect from xstudio"""
        self._dispatcher = None
        for plugin_name in self.plugins:
            self.plugins[plugin_name].cleanup()
        self.app_type = None
        self.app_version = None
        self._api = None
        self.connected = False
        self.stop_background_processing()
        self.responses.clear()
        self.link.disconnect()

    @property
    def api(self):
        """Access API object.

        Returns:
            API(API): API object or None
        """
        if self._api is None:
            self._api = API(self)

        return self._api

    @property
    def host(self):
        """Remote host name.

        Returns:
            host(str): remote host name
        """
        return self.link.host()

    @property
    def port(self):
        """Remote host port.

        Returns:
            port(int): remote host port
        """
        return self.link.port()

    def load_python_plugins(self):
        """Load plugins found in paths defined by env var
        XSTUDIO_PYTHON_PLUGIN_PATH
        """
        if "XSTUDIO_PYTHON_PLUGIN_PATH" in os.environ:
            search_paths = os.environ["XSTUDIO_PYTHON_PLUGIN_PATH"].split(os.pathsep)
            for search_path in search_paths:
                self.load_plugins_in_path(search_path)

        # XSTUDIO_LOCAL_PLUGIN_PATH points us at the folder where python plugins
        # installed/deployed as part of xstudio app bundle
        self.load_plugins_in_path(XSTUDIO_LOCAL_PLUGIN_PATH)

        try:

            # use python_plugin_search_folders and 
            # user_python_plugin_search_folders prefs to scan for python plugins

            import json
            extra_paths = json.loads(
                self.api.global_store.value(
                    "/core/python/python_plugin_search_folders").dump()
                    )
            extra_paths += json.loads(
                self.api.global_store.value(
                    "/core/python/user_python_plugin_search_folders").dump()
                    )

            for extra_path in extra_paths:
                self.load_plugins_in_path(extra_path)

        except Exception as e:
            print("Error in load_python_plugins: {}".format(e))


    def load_plugins_in_path(self, path):
        """Load plugins found under the given directoy path

        Args:
            path (str): Path to a directory on filesystem
        """

        path = os.path.expandvars(path.strip())
        if not os.path.isdir(path):
            # silently ignore invalid paths, this is accepted behaviour for
            # search path mechanisms
            return

        try:
            folders = [p.name for p in Path(path).iterdir() if p.is_dir()]
        except OSError as e:
            print ("Failed to read plugin folder {0}: {1}".format(path, e))
            return

        for name in folders:
            self.load_plugin_from_path(path, name)

    def load_plugin_from_path(self, path, plugin_name):
        """Load a plugin from given folder

        Args:
            path (Path): Path to a directory on filesystem
        """
        try:

            import importlib.util
            import sys

            sys.path.insert(0, path)
            spec = importlib.util.find_spec(plugin_name)
            if spec is not None:
                module = importlib.util.module_from_spec(spec)
                sys.modules[plugin_name] = module
                spec.loader.exec_module(module)
                plugin_instance = module.create_plugin_instance(self)
                # Every lookup reads the uuid, so one plugin without it
                # would break them all.
                if not getattr(plugin_instance, "uuid", None):
                    raise AttributeError("plugin instance has no uuid")
                self.plugins[str(path) + plugin_name] = plugin_instance
                from xstudio.plugin.hud_plugin import HUDPlugin
                if isinstance(plugin_instance, HUDPlugin):
                    self.hud_plugins[plugin_instance.uuid] = plugin_instance

            else:
                print ("Error loading plugin \"{0}\" from \"{1}\" - not python importable.".format(
                    plugin_name, path))
        except (Exception, SystemExit) as e:
            message = "Failed to load plugin {0} from location {1} with error {2}".format(plugin_name, path, e)
            print (message)
            print (traceback.format_exc())
            try:
                self.api.log(LogLevel.SPDLOG_LEVEL_ERROR, message)
            except Exception as log_error:
                print (log_error)

    def get_plugin_instance(self, plugin_uuid):
        """Used internally to enable callbacks between QML UI code and
        backend python plugins"""

        for pn in self.plugins:
            if self.plugins[pn].uuid == plugin_uuid:
                return self.plugins[pn]
        raise Exception("Plugin with uuid {} was not found".format(plugin_uuid))

    def hud_plugins_onscreen_data(self, media_items):
        """This method is called by the xstudio offscreen viewport(s) when they
        need to render overlay data accurately (e.g. when doing a snapshot or
        video output render). We call HUD Plugin instances, passing in the media
        item that is on-screen. The HUD Plugin returns a JSON struct that 
        contains whatever data it needs to do the overlay graphics. The offscreen
        viewport then uses this data to set a special QML property that can
        then be used to drive the QML graphics element provided by the HUD plugin.
        """
        if self.__last_hud_data_media_items == media_items:
            return self.__last_hud_data
        result = {}        
        for plugin_id, plugin in self.hud_plugins.items():
            result[plugin_id] = []
            idx = 0
            for media_item in media_items:
                result[plugin_id].append(plugin.media_item_hud_data_rw(media_item))
                idx+=1
        self.__last_hud_data_media_items = media_items
        self.__last_hud_data = JsonStore(result)
        return JsonStore(result)

    def get_named_python_plugin_instance(self, plugin_name):
        """Use this to retrieve the Plugin class instance for a given named
        python plugin.

        Args:
            plugin_name (str): Name of the plugin

        Returns:
            plugin(PluginBase): the Python object, the plugin instance
        """

        for pn in self.plugins:
            if self.plugins[pn].name == plugin_name:
                return self.plugins[pn]
        raise Exception("Plugin with name {} was not found".format(plugin_name))
