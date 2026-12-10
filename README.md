# pyubus

Native Python bindings for OpenWrt's [ubus](https://openwrt.org/docs/techref/ubus),
built directly on libubus (`Python → C extension → libubus → ubusd`).

It covers the same ground as OpenWrt's `python3-ubus` (calls, object listing,
events, publishing objects) and can be used as a drop-in replacement
(`import pyubus as ubus`), but is built for long-running, multi-threaded
daemons:

| | pyubus | python3-ubus 0.1.3 |
|---|---|---|
| GIL during a call | released | held for the whole call |
| Default call timeout | 30 s (configurable) | 0 = wait forever |
| Connections | any number of `Connection` objects | one global connection |
| Thread safety | any number of threads and connections (libubus calls serialized process-wide, waits are not) | none (one shared context; holds the GIL instead) |
| ubusd restart | reconnects; objects and listeners restored | connection stays dead |
| Object id lookup | cached (one round trip per call) | looked up on every call (two) |
| Data conversion | blobmsg ⇄ Python directly | via JSON text both ways (`%lf` keeps 6 decimals) |
| SIGTERM / SIGINT | left alone | taken over by uloop (SIGTERM only sets a flag) |
| Errors | `UbusError` subclasses with `.code` | `RuntimeError` with a message |

All pyubus exceptions subclass `RuntimeError`, so code written for python3-ubus
keeps working.

## Documentation

| | |
|---|---|
| [docs/api.md](docs/api.md) | Full API reference: every method, exceptions, data conversion, CLI |
| [docs/openwrt.md](docs/openwrt.md) | `pyubus.openwrt`: UCI, network, system, luci-rpc and iwinfo helpers |
| [docs/threading.md](docs/threading.md) | Threads, connections, callbacks, reconnecting, signals |
| [docs/migration.md](docs/migration.md) | Moving from `ubus` subprocess calls or from python3-ubus |
| [docs/releasing.md](docs/releasing.md) | Building, testing, OpenWrt package, release checklist |
| [CHANGELOG.md](CHANGELOG.md) | Changes per version |

## Usage

```python
import pyubus

bus = pyubus.Connection()                      # default socket, 30 s timeout
board = bus.call_one("system", "board")        # first reply (dict) or None
replies = bus.call("network.device", "status", {"name": "eth0"}, timeout=2000)

try:
    bus.call("network.interface.wan", "status")
except pyubus.UbusNotFoundError:
    pass
except pyubus.UbusTimeoutError:
    pass
```

`Connection` can be shared between threads. Calls release the GIL, so a slow
ubus method only blocks the thread that called it.

### Events and published objects

Callbacks run inside `loop()`. Use `start()` to run it in a background thread:

```python
def on_iface(event, data):
    print(event, data)

def hello(handler, data):
    handler.reply({"hello": data.get("name", "world")})
    # optionally return a ubus status code, e.g. pyubus.STATUS_INVALID_ARGUMENT

listener = pyubus.Connection()
listener.listen("network.interface", on_iface)
listener.add("demo", {"hello": {"method": hello, "signature": {"name": pyubus.BLOBMSG_TYPE_STRING}}},
             strict=False)   # strict=True (default): arguments must match the signature exactly
listener.start()
...
listener.close()
```

Use one connection for listening/serving and another for calls if the calls
can be slow: a connection processes one request at a time. See
[docs/threading.md](docs/threading.md).

### python3-ubus compatible module API

```python
import pyubus as ubus

ubus.connect()                       # or ubus.connect("/var/run/ubus/ubus.sock")
ubus.call("system", "board", {})     # -> [ {...} ]
ubus.listen(("my.event", callback))
ubus.loop(1000)
ubus.disconnect()
```

### OpenWrt helpers

```python
from pyubus.openwrt import Uci, Network, System

uci = Uci(bus)
uci.get_int("network", "lan", "mtu", 1500)
for name, _ in uci.find("dhcp", "host", tag="guest"):   # exact match, unlike rpcd "match"
    uci.delete("dhcp", name)
uci.commit("dhcp")                  # like `uci commit`; reload=True also reloads dnsmasq
Network(bus).interfaces()["wan"]["up"]
System(bus).board()["model"]
```

See [docs/openwrt.md](docs/openwrt.md).

### Command line

```
pyubus list [-v] [path]
pyubus call <object> <method> [json]
pyubus listen [event ...]
pyubus send <event> [json]
```

## API

Summary; see [docs/api.md](docs/api.md) for details.

`Connection(socket_path=None, timeout=30000, auto_reconnect=True, connect=True)`

| Method | |
|---|---|
| `call(object, method, arguments=None, timeout=None)` | list of reply dicts; `timeout` in ms, `0` = forever |
| `call_one(...)` | first reply or `None` |
| `objects(path="*")` | `{path: {method: {argument: BLOBMSG_TYPE_*}}}` |
| `send(event, data)` | broadcast an event (not delivered back to the sender) |
| `listen(event, callback)` / `listen((event, callback), ...)` | `callback(event, data)`; patterns like `network.*` |
| `unlisten(event, callback=None)` | returns the number removed |
| `subscribe(object, callback)` / `unsubscribe(...)` | notifications of an object or pattern (`hostapd.*`): `callback(object, type, data)` |
| `notify(object, type, data=None)` | send a notification from an object added with `add()` |
| `add(name, methods, *, strict=True)` / `remove(name)` | publish / withdraw an object |
| `loop(timeout=-1)` | process events and method calls (`0` = only what is waiting) |
| `start()` / `stop()` | run `loop()` in a daemon thread |
| `interrupt()` | make `loop()` return (thread-safe) |
| `reconnect()`, `close()`, context manager | |
| `connected`, `socket_path`, `timeout`, `auto_reconnect` | properties |

Exceptions: `UbusError` (base, `.code` = ubus status) → `UbusConnectionError`,
`UbusTimeoutError`, `UbusNotFoundError` → `UbusMethodNotFoundError`,
`UbusInvalidArgumentError`, `UbusPermissionError`.

Type mapping: `dict` ⇄ table, `list`/`tuple` ⇄ array, `str` ⇄ string (`bytes`
are sent as strings), `bool` ⇄ bool, `int` ⇄ int32 or int64 (by value),
`float` ⇄ double, `None` ⇄ unspec. Non-string dict keys are converted the way
`json.dumps` does.

## Performance

`bench/bench.py` compares pyubus, python3-ubus and the `ubus` CLI run as a
subprocess. CPU includes child processes. "Other thread" is how much a busy
Python thread can still run while the calls are in flight.

Host (i7-14700KF, ubusd on a local socket, C test server):

| reply | backend | CPU / call | other thread |
|---|---|---:|---:|
| 10 bytes | pyubus | 0.004 ms | 100 % |
| | python3-ubus | 0.010 ms | 36 % |
| | `subprocess.run(["ubus", ...])` | 2.2 ms | 99 % |
| | `os.popen("ubus ...")` | 3.9 ms | 97 % |
| 25 KB (30 devices, `network.device status` shape) | pyubus | 0.076 ms | 97 % |
| | python3-ubus | 0.147 ms | 49 % |
| | `subprocess.run(["ubus", ...])` | 3.9 ms | 98 % |
| | `os.popen("ubus ...")` | 4.8 ms | 98 % |

OpenWrt 24.10.1 x86_64 VM, Python 3.11, 2 vCPUs capped at 25 % of a core each
(median of 3 runs, real ubus services; wall time is mostly the service's own work):

| call | backend | wall / call | CPU / call |
|---|---|---:|---:|
| `system board` (355 B) | pyubus | 0.30 ms | 0.014 ms |
| | python3-ubus | 0.30 ms | 0.106 ms |
| | `subprocess.run(["ubus", ...])` | 3.3 ms | 2.2 ms |
| | `os.popen("ubus ...")` | 3.9 ms | 2.5 ms |
| `network.device status` (13 KB) | pyubus | 3.2 ms | 0.41 ms |
| | python3-ubus | 3.8 ms | 1.17 ms |
| | `subprocess.run(["ubus", ...])` | 8.6 ms | 2.4 ms |
| | `os.popen("ubus ...")` | 8.0 ms | 2.8 ms |
| `luci-rpc getNetworkDevices` (5.6 KB) | pyubus | 5.5 ms | 0.22 ms |
| | python3-ubus | 6.0 ms | 0.60 ms |
| | `subprocess.run(["ubus", ...])` | 11.3 ms | 2.1 ms |
| | `os.popen("ubus ...")` | 9.4 ms | 2.3 ms |

Run it on a device with e.g. `python3 bench.py --gil network.device status`
(the `--gil` column is not meaningful on a CPU-throttled VM).

## Prebuilt

`builds/openwrt-24.10/` has ready-to-use builds for OpenWrt 24.10 (Python
3.11) on x86_64 and aarch64: copy the `pyubus/` folder to the device or
install the `.ipk`. See [builds/README.md](builds/README.md).

## Building

Needs libubus and libubox (headers and libraries).

```bash
pip install .                         # system libubus
UBUS_PREFIX=/opt/ubus pip install .   # libubus installed under a prefix
```

For OpenWrt, copy `openwrt/` into the buildroot as `package/python-pyubus`. The package depends on
`python3-light`, `libubus` and `libubox`. See [docs/releasing.md](docs/releasing.md).

## Tests

```bash
UBUSD=/path/to/ubusd python3 -m pytest tests
```

The tests start their own ubusd. As a normal user, ubusd's ACLs refuse publishing objects, so run
them as root or with a test-only ubusd that has the ACL check disabled. See
[docs/releasing.md](docs/releasing.md#running-the-tests), which also covers sanitizer, stress and
python3-ubus compatibility runs.

## License

MIT
