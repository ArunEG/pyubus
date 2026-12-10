# API reference

- [Connection](#connection)
  - [Calling methods](#calling-methods): `call`, `call_one`, `objects`
  - [Events](#events): `send`, `listen`, `unlisten`
  - [Notifications](#notifications): `subscribe`, `unsubscribe`, `notify`
  - [Publishing objects](#publishing-objects): `add`, `remove`, `ResponseHandler`
  - [Running callbacks](#running-callbacks): `loop`, `start`, `stop`, `interrupt`
  - [Connection state](#connection-state): `connect`, `close`, `reconnect`, properties
- [Module API (python3-ubus compatible)](#module-api-python3-ubus-compatible)
- [Exceptions](#exceptions)
- [Data conversion](#data-conversion)
- [Constants](#constants)
- [Command line](#command-line)

All timeouts are in **milliseconds**. `0` means wait forever.

## Connection

```python
pyubus.Connection(socket_path=None, timeout=30000, auto_reconnect=True, connect=True)
```

| Argument | Meaning |
|---|---|
| `socket_path` | ubusd socket. `None` uses libubus' default, `pyubus.DEFAULT_SOCKET` (`/var/run/ubus/ubus.sock` on OpenWrt). |
| `timeout` | Default timeout for `call()` and `call_one()`, in ms. Must be `>= 0`; `0` waits forever. |
| `auto_reconnect` | Reconnect transparently when ubusd closes the socket (for example after a ubusd restart). See [threading.md](threading.md#reconnecting). |
| `connect` | `False` creates the object without connecting; call `connect()` later. |

Raises `UbusConnectionError` if the socket can't be reached.

`Connection` is also available as `pyubus.UbusClient` (the 1.x name). It is a context manager: leaving
the `with` block closes it.

```python
with pyubus.Connection() as bus:
    print(bus.call_one("system", "board")["model"])
```

One connection handles one request at a time. It can be shared between threads; requests from
different threads queue on it. For parallel requests, use one connection per thread. See
[threading.md](threading.md).

### Calling methods

#### `call(object, method, arguments=None, timeout=None) -> list[dict]`

Calls `method` on `object` and returns every reply the method sent, in order, as a list of dicts.
A method can reply zero, one or several times, so the list can be empty.

- `arguments`: a `dict`, or `None` for no arguments. See [Data conversion](#data-conversion).
- `timeout`: ms for this call. `None` uses the connection's `timeout`, and `0` waits forever.
  - A negative value raises `TypeError`.
  - A value above 2³¹−1 raises `OverflowError`.
  - A `bool` or non-int raises `TypeError`.

The GIL is released while the call runs, so other Python threads keep running.

Errors are raised as [exceptions](#exceptions):

| Situation | Exception |
|---|---|
| The object doesn't exist | `UbusNotFoundError` |
| The method doesn't exist | `UbusMethodNotFoundError` |
| The method rejected the arguments | `UbusInvalidArgumentError` |
| Denied by ubusd ACLs | `UbusPermissionError` |
| No answer within the timeout | `UbusTimeoutError` |
| No connection, or ubusd went away during the call | `UbusConnectionError` |
| Any other non-zero status | `UbusError` with that `.code` |

Object ids are cached per connection, so a call is one round trip to ubusd. If a cached object has
since been removed and registered again under the same name, the call looks the id up again and
retries once.

```python
replies = bus.call("network.device", "status", {"name": "br-lan"}, timeout=2000)
```

#### `call_one(object, method, arguments=None, timeout=None) -> dict | None`

Same as `call()`, but returns only the first reply, or `None` if the method sent none. Most ubus
methods reply exactly once, so this is usually what you want.

```python
board = bus.call_one("system", "board")
```

#### `objects(path="*") -> dict`

Lists objects and their method signatures:

```python
{"network.device": {"status": {"name": 3}, ...}, ...}
#  path               method    argument: BLOBMSG_TYPE_* number
```

`path` is a ubus lookup pattern: an exact name, or a prefix followed by `*` (`"network.interface.*"`).
If nothing matches, the result is `{}`, not an error.

### Events

#### `send(event, data) -> True`

Broadcasts `event` with `data` (a `dict`, which may be empty) to every client listening for a
matching pattern. ubusd does not deliver an event back to the connection that sent it. Another
connection in the same process does receive it.

#### `listen(event, callback)` / `listen((event, callback), ...)`

Registers `callback(event_name, data)` for events matching `event`, which is a name or a prefix
followed by `*` (`"network.interface*"`, `"*"`).

- Callbacks run in `loop()` or the thread started by `start()`, never inside libubus.
- One call can register several `(event, callback)` tuples. That's the python3-ubus form, and all
  of them are validated before any is registered.
- Registering the same pattern twice adds a second callback.
- After an automatic reconnect, all listeners are registered again.

#### `unlisten(event, callback=None) -> int`

Removes the listeners registered with exactly this pattern, or only those with this `callback`
if one is given. Returns how many were removed. Events already queued for them are dropped.

### Notifications

Events are broadcast to whoever listens for the name. Notifications are different: an object sends
them only to clients that subscribed to that object. OpenWrt daemons use them for things like
hostapd's station connects and disconnects (`sta-authorized`, `disassoc`) and dnsmasq's DHCP
leases. `listen()` never sees them.

#### `subscribe(object, callback) -> int`

Receives the notifications of `object`, which is an exact name (`"hostapd.wlan0"`) or a glob
pattern (`"hostapd.*"`, `"hostapd.wlan?"`). `callback(object_name, type, data)` gets the name of
the object that sent it, the notification type and its data. Returns how many objects match now.

- Objects that don't exist yet are subscribed when they appear, so subscribing before the daemon
  starts works. The return value is then `0`.
- An object that restarts (for example hostapd, whose object comes back with a new id) is
  subscribed again automatically, as is everything after a reconnect.
- Callbacks run in `loop()` or the `start()` thread, like listeners.
- A notification that asks for a reply (sent with a timeout) is answered with status OK at once;
  the callback can't change the answer.
- Subscribing to the same object twice adds a second callback.

Each matched object costs one small subscriber object in ubusd. Notifications carry the sender's
connection, not its object, so this is the only way to tell two objects of one daemon apart.

#### `unsubscribe(object, callback=None) -> int`

Removes the subscriptions made with exactly this `object` string, or only those with this
`callback`. Returns how many were removed. Notifications already queued for them are dropped.

#### `notify(object, type, data=None)`

Sends a notification of `type` with `data` (a `dict`) to the subscribers of `object`, which must
have been published by this connection with `add()`; otherwise `UbusNotFoundError`. Nobody
answers: it returns once ubusd has the message.

```python
# publisher
bus.add("myapp", {"status": {"method": status, "signature": {}}})
bus.notify("myapp", "changed", {"state": "up"})

# another process
other.subscribe("myapp", lambda obj, typ, data: print(obj, typ, data))
other.start()
```

### Publishing objects

#### `add(object_name, methods, *, strict=True)`

Publishes an object on ubus. `methods` uses the python3-ubus format:

```python
def status(handler, data):
    handler.reply({"state": "ok", "asked": data})

bus.add("my.service", {
    "status": {"method": status, "signature": {}},
    "set":    {"method": set_value, "signature": {"key": pyubus.BLOBMSG_TYPE_STRING,
                                                    "value": pyubus.BLOBMSG_TYPE_INT32}},
})
bus.start()   # method calls are served by loop()
```

- **`method`:** `callback(handler, data)`, where `handler` is a [`ResponseHandler`](#responsehandler)
  and `data` is the caller's arguments as a dict.
- **`signature`:** `{argument: BLOBMSG_TYPE_*}`. Callers see it in `objects()` and `ubus -v list`.
- **`strict=True`** (default, python3-ubus behaviour): a call is rejected with `STATUS_INVALID_ARGUMENT`,
  without running the callback, unless every declared argument is present with the declared type and
  there are no other arguments. `BLOBMSG_TYPE_UNSPEC` accepts any type.
- **`strict=False`:** the callback receives whatever was sent, and checks it itself.

Raises:
- `TypeError` if `methods` isn't in this format.
- `UbusInvalidArgumentError` if ubusd refuses the object. Most often another client already uses
  that name: names are global on ubusd.
- `UbusPermissionError` if ACLs forbid publishing it.

**What the caller gets back** depends on the callback:

| Callback | Caller receives |
|---|---|
| Calls `handler.reply(...)` *n* times and returns `None` | *n* replies, status OK |
| Returns an `int` ubus status, such as `pyubus.STATUS_NOT_SUPPORTED` | That status: the caller's `call()` raises the matching exception, and any replies sent before it are discarded |
| Raises an exception | `STATUS_UNKNOWN_ERROR`. The exception is printed through `sys.unraisablehook`, and `loop()` keeps running. |
| Raises `KeyboardInterrupt` / `SystemExit` | `STATUS_UNKNOWN_ERROR`, then `loop()` re-raises it once the current batch is done |

The callback must reply **before it returns**: deferred replies are not supported.

Don't call an object served by the same connection from inside one of that connection's callbacks.
That connection's `loop()` is busy running your callback, so the inner call can only time out. Use a
second connection for such calls.

#### `remove(object_name)`

Withdraws an object published with `add()`. Calls to it that are already queued are answered
with `STATUS_NOT_FOUND`. Raises `UbusNotFoundError` if this connection did not add that name.

#### `ResponseHandler`

Passed to method callbacks. It has one method:

- `reply(data)`: sends `data` (a `dict`) to the caller. It can be called several times, and each
  call becomes one element of the caller's `call()` list. It raises `UbusError` if used after the
  callback returned, or if the connection has been reset since the call arrived.

It's also exported as `pyubus.__ResponseHandler`, the python3-ubus name.

### Running callbacks

Listeners and published objects need someone to run their callbacks. Either call `loop()`
yourself or use `start()`.

#### `loop(timeout=-1)`

Waits for events and method calls on this connection and runs their callbacks in the calling thread.

| `timeout` | Behaviour |
|---|---|
| `-1` (default) | run until `interrupt()`, `stop()` or `close()` |
| `0` | run what is already waiting, then return |
| `> 0` | return after that many ms |

- Only one `loop()` can run per connection; a second one raises `RuntimeError`.
- If ubusd goes away and `auto_reconnect` is on, `loop()` retries every second, then restores
  objects and listeners. With `auto_reconnect=False` it raises `UbusConnectionError`.
- A signal (Ctrl-C) interrupts a `loop()` running in the main thread.

#### `start(name="pyubus-loop")` / `stop(timeout=None)`

`start()` runs `loop()` in a daemon thread. `stop()` interrupts that thread and joins it for up to
`timeout` seconds. It's safe to call from inside a callback, in which case it doesn't join. `close()`
calls `stop()`. These two are defined in Python, in `pyubus/__init__.py`.

#### `interrupt()`

Makes a running `loop()` return after its current callback. It's safe from any thread and from
callbacks. If no `loop()` is running, the next one returns immediately.

### Connection state

| Member | |
|---|---|
| `connect()` | Opens the connection, for `connect=False` or after `close()`. Raises `UbusError` if already connected. |
| `close(deregister=True)` / `disconnect()` | Stops the `start()` thread and closes the socket, which makes ubusd drop the connection's objects and listeners. Pending queued items are discarded. Calling it again does nothing. `deregister` exists for python3-ubus compatibility: closing always deregisters. |
| `reconnect()` | Reconnects now and re-registers objects and listeners. Raises `UbusConnectionError` on failure. Normally not needed, see `auto_reconnect`. |
| `connected` | `True` between connect and close. It's still `True` while ubusd is down and an automatic reconnect is pending. |
| `socket_path` | The socket in use (the default path if `None` was given); `None` when closed. |
| `timeout` | Default call timeout in ms, settable. |
| `auto_reconnect` | Settable. |

## Module API (python3-ubus compatible)

For code written for OpenWrt's `python3-ubus`, `import pyubus as ubus` provides the same functions
on one shared default connection:

| Function | Notes |
|---|---|
| `connect(socket_path=None, timeout=30000)` | Raises `UbusError` if already connected. `timeout` is a pyubus addition; python3-ubus takes only `socket_path`. |
| `disconnect(deregister=True)` | Raises `UbusConnectionError` if not connected. |
| `get_connected()`, `get_socket_path()` | |
| `call(object, method, arguments, timeout=None)` | `arguments` is required, as in python3-ubus. Returns a list. |
| `objects(path="*")`, `send(event, data)`, `add(name, methods, *, strict=True)`, `loop(timeout=-1)` | Same as the `Connection` methods. |
| `listen((event, callback), ...)` | Tuples only, as in python3-ubus. |

All of them raise `UbusConnectionError` before `connect()`. For differences that may matter when
switching, see [migration.md](migration.md#from-python3-ubus).

## Exceptions

```
RuntimeError
└── UbusError                      .code = ubus status (int)
    ├── UbusConnectionError        also ConnectionError    STATUS_CONNECTION_FAILED (10)
    ├── UbusTimeoutError           also TimeoutError       STATUS_TIMEOUT (7)
    ├── UbusNotFoundError                                  STATUS_NOT_FOUND (4)
    │   └── UbusMethodNotFoundError                        STATUS_METHOD_NOT_FOUND (3)
    ├── UbusInvalidArgumentError   also ValueError         STATUS_INVALID_ARGUMENT (2), STATUS_INVALID_COMMAND (1)
    └── UbusPermissionError        also PermissionError    STATUS_PERMISSION_DENIED (6)
```

Any other status (`STATUS_NO_DATA`, `STATUS_NOT_SUPPORTED`, `STATUS_UNKNOWN_ERROR`, …) raises
`UbusError` itself with that `.code`. Everything derives from `RuntimeError`, which is what
python3-ubus raises, so existing `except RuntimeError:` code keeps working.

Argument mistakes are ordinary Python exceptions, raised before anything is sent:
- `TypeError` for a wrong type, such as `arguments` not a dict or a value that can't be converted
- `OverflowError` for an int that doesn't fit in 64 bits, or a timeout that's too large

`pyubus.exceptions` also has the 1.x names `UbusMethodError` (= `UbusMethodNotFoundError`) and
`UbusAuthError` (= `UbusPermissionError`).

## Data conversion

pyubus converts directly between Python objects and blobmsg; no JSON text is involved.

| Python → ubus | |
|---|---|
| `dict` | table. Keys must be `str`; `int`, `float`, `bool` and `None` keys are converted the way `json.dumps` does (`1` → `"1"`, `True` → `"true"`). Other key types raise `TypeError`. |
| `list`, `tuple` | array |
| `str` | string (UTF-8) |
| `bytes` | string, bytes copied as they are |
| `bool` | bool (u8) |
| `int` | int32 if it fits, otherwise int64. Beyond 64 bits it raises `OverflowError`. |
| `float` | double, exact |
| `None` | unspec (no value) |
| anything else | `TypeError` |

| ubus → Python | |
|---|---|
| table | `dict` |
| array | `list` |
| string | `str`. Invalid UTF-8 is kept with `surrogateescape` (`b"\xff"` → `"\udcff"`); get the bytes back with `s.encode("utf-8", "surrogateescape")`. |
| bool / int8 | `bool` (same type in blobmsg) |
| int16 / int32 / int64 | `int`, signed |
| double | `float` |
| unspec | `None` |

Nesting depth is limited by Python's recursion limit, and exceeding it raises `RecursionError`
instead of crashing.

## Constants

| | |
|---|---|
| `DEFAULT_SOCKET` | libubus' compiled-in socket path |
| `DEFAULT_TIMEOUT` | `30000` |
| `BLOBMSG_TYPE_UNSPEC`, `_ARRAY`, `_TABLE`, `_STRING`, `_INT64`, `_INT32`, `_INT16`, `_INT8`, `_BOOL`, `_DOUBLE` | For signatures. `BOOL` and `INT8` are the same value. |
| `STATUS_OK`, `_INVALID_COMMAND`, `_INVALID_ARGUMENT`, `_METHOD_NOT_FOUND`, `_NOT_FOUND`, `_NO_DATA`, `_PERMISSION_DENIED`, `_TIMEOUT`, `_NOT_SUPPORTED`, `_UNKNOWN_ERROR`, `_CONNECTION_FAILED` | ubus status codes |
| `__version__` | package version |

## Command line

The package installs `pyubus`, a small subset of the `ubus` CLI:

```
pyubus [-s SOCKET] [-t SECONDS] list [-v] [PATH]
pyubus [-s SOCKET] [-t SECONDS] call OBJECT METHOD [JSON]
pyubus [-s SOCKET] [-t SECONDS] listen [EVENT ...]
pyubus [-s SOCKET] [-t SECONDS] send EVENT [JSON]
```

- `call` prints every reply as indented JSON.
- `listen` prints `{event: data}` per event until Ctrl-C.
- `-t` defaults to 30 s.
- On a ubus error it prints `Command failed: ...` and exits with the ubus status code, as `ubus` does.
