"""
pyubus - native libubus bindings for Python (OpenWrt ubus).

Object API (recommended)::

    import pyubus
    with pyubus.Connection() as bus:
        board = bus.call_one("system", "board")

Module API, call-compatible with OpenWrt's python3-ubus::

    import pyubus as ubus
    ubus.connect()
    ubus.call("system", "board", {})
"""

import threading

from . import _ubus
from ._ubus import (  # noqa: F401
    BLOBMSG_TYPE_ARRAY,
    BLOBMSG_TYPE_BOOL,
    BLOBMSG_TYPE_DOUBLE,
    BLOBMSG_TYPE_INT8,
    BLOBMSG_TYPE_INT16,
    BLOBMSG_TYPE_INT32,
    BLOBMSG_TYPE_INT64,
    BLOBMSG_TYPE_STRING,
    BLOBMSG_TYPE_TABLE,
    BLOBMSG_TYPE_UNSPEC,
    DEFAULT_SOCKET,
    DEFAULT_TIMEOUT,
    STATUS_CONNECTION_FAILED,
    STATUS_INVALID_ARGUMENT,
    STATUS_INVALID_COMMAND,
    STATUS_METHOD_NOT_FOUND,
    STATUS_NO_DATA,
    STATUS_NOT_FOUND,
    STATUS_NOT_SUPPORTED,
    STATUS_OK,
    STATUS_PERMISSION_DENIED,
    STATUS_TIMEOUT,
    STATUS_UNKNOWN_ERROR,
    ResponseHandler,
    UbusConnectionError,
    UbusError,
    UbusInvalidArgumentError,
    UbusMethodNotFoundError,
    UbusNotFoundError,
    UbusPermissionError,
    UbusTimeoutError,
)

__version__ = "2.1.0"


class Connection(_ubus.Connection):
    """A ubus connection. See help(pyubus._ubus.Connection) for the methods."""

    _thread = None

    def start(self, name="pyubus-loop"):
        """Run loop() in a daemon thread so listeners and objects are served."""
        if self._thread and self._thread.is_alive():
            raise RuntimeError("loop thread already running")
        self._thread = threading.Thread(target=self.loop, name=name, daemon=True)
        self._thread.start()

    def stop(self, timeout=None):
        """Stop the thread started by start()."""
        thread, self._thread = self._thread, None
        if thread:
            self.interrupt()
            if thread is not threading.current_thread():
                thread.join(timeout)

    def close(self, deregister=True):
        self.stop()
        super().close(deregister)

    disconnect = close

    def __exit__(self, *exc):
        self.close()
        return False


UbusClient = Connection

# The python3-ubus spelling, used by code written for it.
globals()["__ResponseHandler"] = ResponseHandler

# ---------------------------------------------------------------------------
# python3-ubus compatible module API (one shared default connection)
# ---------------------------------------------------------------------------

_default = None
_default_lock = threading.Lock()


def _conn():
    conn = _default
    if conn is None:
        raise UbusConnectionError("Not connected to ubus")
    return conn


def connect(socket_path=None, timeout=DEFAULT_TIMEOUT):
    """Open the default connection (socket_path None = libubus default)."""
    global _default
    with _default_lock:
        if _default is not None:
            raise UbusError("Already connected")
        _default = Connection(socket_path, timeout)


def disconnect(deregister=True):
    """Close the default connection."""
    global _default
    with _default_lock:
        conn, _default = _default, None
    if conn is None:
        raise UbusConnectionError("Not connected to ubus")
    conn.close(deregister)


def get_connected():
    return _default is not None


def get_socket_path():
    conn = _default
    return conn.socket_path if conn is not None else None


def call(*args, **kwargs):
    """call(object, method, arguments, timeout=None) -> list of replies"""
    conn = _conn()
    if len(args) + ("arguments" in kwargs) < 3:
        raise TypeError("call() requires object, method and arguments")
    return conn.call(*args, **kwargs)


def objects(*args, **kwargs):
    return _conn().objects(*args, **kwargs)


def send(*args, **kwargs):
    return _conn().send(*args, **kwargs)


def listen(*args):
    conn = _conn()
    if not args or not all(isinstance(a, tuple) for a in args):
        raise TypeError("listen() takes (event, callback) tuples")
    return conn.listen(*args)


def add(*args, **kwargs):
    return _conn().add(*args, **kwargs)


def loop(*args, **kwargs):
    return _conn().loop(*args, **kwargs)


__all__ = [
    "Connection",
    "UbusClient",
    "ResponseHandler",
    "UbusError",
    "UbusConnectionError",
    "UbusTimeoutError",
    "UbusNotFoundError",
    "UbusMethodNotFoundError",
    "UbusInvalidArgumentError",
    "UbusPermissionError",
    "connect",
    "disconnect",
    "get_connected",
    "get_socket_path",
    "call",
    "objects",
    "send",
    "listen",
    "add",
    "loop",
]
