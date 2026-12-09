# Migrating to pyubus

- [From the `ubus` command (subprocess / os.popen)](#from-the-ubus-command)
- [From python3-ubus](#from-python3-ubus)

## From the `ubus` command

Running `ubus call ...` as a child process costs a fork and exec plus JSON encoding and parsing on
every call. On a small router that's about 2–3 ms of CPU per call, against about 0.01–0.4 ms with
pyubus, depending on the reply size. See the Performance section of the README for measured numbers.

### Equivalents

| Shell / subprocess | pyubus |
|---|---|
| `ubus call system board` → parse JSON | `bus.call_one("system", "board")` |
| `ubus call network.device status '{"name":"eth0"}'` | `bus.call_one("network.device", "status", {"name": "eth0"})` |
| `ubus -t 5 call obj method` | `bus.call_one("obj", "method", timeout=5000)` (ms, not seconds) |
| `ubus list` / `ubus list 'network.*'` | `bus.objects()` / `bus.objects("network.*")` (dict keys) |
| `ubus -v list obj` | `bus.objects("obj")["obj"]`, giving method → argument types |
| `ubus send my.event '{"a":1}'` | `bus.send("my.event", {"a": 1})` |
| `ubus listen my.event` | `bus.listen("my.event", callback)` + `bus.loop()` / `bus.start()` |
| `ubus -s /path/sock ...` | `pyubus.Connection("/path/sock")` |

### Results and errors

| `ubus` command | pyubus |
|---|---|
| prints the reply as JSON | returns a `dict`, already parsed |
| prints nothing (method sent no data) | `call_one()` returns `None`; `call()` returns `[]` |
| prints several JSON objects (method replied several times) | `call()` returns them all; `call_one()` returns the first |
| `Command failed: Not found`, exit code 4 | raises `UbusNotFoundError` (`.code == 4`) |
| `Command failed: Method not found`, exit code 3 | raises `UbusMethodNotFoundError` |
| `Command failed: Invalid argument`, exit code 2 | raises `UbusInvalidArgumentError` |
| `Command failed: Request timed out`, exit code 7 | raises `UbusTimeoutError` |
| `Failed to connect to ubus` | raises `UbusConnectionError` |

Values arrive as Python types directly: integers as `int`, booleans as `bool`, floats as exact
`float`. There's no `json.loads` step and no JSON precision loss.

### Typical rewrites

```python
# before
out = subprocess.check_output(["ubus", "call", "network.interface.wan", "status"])
wan = json.loads(out) if out.strip() else {}

# after
wan = bus.call_one("network.interface.wan", "status") or {}
```

```python
# before: one process per interface
for name in names:
    st = json.loads(os.popen(f"ubus call network.device status '{{\"name\":\"{name}\"}}'").read())

# after: one call returns every device (a dict keyed by device name)
devices = bus.call_one("network.device", "status") or {}
for name in names:
    st = devices.get(name, {})
```

Building JSON on a shell command line breaks on quotes and other special characters in values.
With pyubus, arguments are passed as data, so nothing needs quoting.

### Keep one connection

Create the connection once (per process, or per thread, see [threading.md](threading.md)) and
reuse it. Connecting costs about as much as a few calls. With `auto_reconnect` (the default), a
long-lived connection survives ubusd restarts.

```python
import pyubus

_bus = None

def bus():
    global _bus
    if _bus is None:
        _bus = pyubus.Connection(timeout=10000)
    return _bus
```

### Gradual migration with a fallback

If the code must also run where pyubus isn't installed, wrap the call once and keep the old path as
a fallback:

```python
import json
import subprocess

try:
    import pyubus
except ImportError:          # not installed: use the ubus command
    pyubus = None

_bus = None


def ubus_call(obj, method, args=None, timeout_ms=30000):
    """First reply as a dict, None if the method sent no data. Raises on errors."""
    global _bus
    if pyubus is not None:
        if _bus is None:
            _bus = pyubus.Connection()
        return _bus.call_one(obj, method, args, timeout=timeout_ms)

    cmd = ["ubus", "-t", str(max(1, timeout_ms // 1000)), "call", obj, method]
    if args:
        cmd.append(json.dumps(args))
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode:
        raise RuntimeError(res.stderr.strip() or f"ubus exited with {res.returncode}")
    return json.loads(res.stdout) if res.stdout.strip() else None
```

Both paths raise a `RuntimeError` subclass on failure, so callers can catch one type. If the old
code treated every failure as "no data", catch `RuntimeError` and return `None` in one place, not
at every call site.

### Checklist

- [ ] Timeouts are milliseconds (`ubus -t` takes seconds). The default is 30 s, the same as `ubus`.
- [ ] Code that checked for empty output now checks for `None` / `[]`.
- [ ] Code that parsed `Command failed:` text, or exit codes, now catches exceptions or reads `.code`.
- [ ] Shell quoting and `json.dumps` of arguments are removed.
- [ ] Loops calling one object per item use a single call where the method can return everything
  (`network.device status`, `network.interface dump`).
- [ ] `ubus listen` child processes are replaced by `listen()` plus `start()`.
- [ ] Code that publishes objects or listens has a running `loop()` (or `start()`).

## From python3-ubus

The module-level functions match python3-ubus, so the change can be one line:

```python
import pyubus as ubus     # instead of: import ubus
```

Moving to the `Connection` API is optional. It's worth doing for threads, several connections or
reconnecting.

| | python3-ubus 0.1.3 | pyubus | What to check |
|---|---|---|---|
| Default call timeout | `0` = wait forever | 30 s | Pass `timeout=0` where a call really must wait forever. Otherwise expect `UbusTimeoutError` after 30 s. |
| Exceptions | `RuntimeError` | `UbusError` subclasses of `RuntimeError`, with `.code` | `except RuntimeError` still works. Code that compared message text should use the exception type or `.code`. |
| `connect()` | `connect(socket_path)` | adds `timeout=` | Calling `connect()` twice raises in both. |
| `listen()` | `listen((event, cb), ...)` | the same, plus `Connection.listen(event, cb)` | |
| `add()` | strict signature check | the same by default; `strict=False` turns it off | |
| Floats | sent through JSON text with 6 decimals | exact | Values change in the 7th decimal and beyond, in pyubus' favour. |
| Ints outside int32 | int64 (with current libubox) | int64 | Same. |
| GIL during a call | held | released | Other threads now run during calls. Make sure shared state is protected; this may be the first time code actually runs in parallel. |
| Threads | one global context, unsafe across threads | any number of connections and threads | |
| ubusd restart | connection stays dead | reconnects, restores objects and listeners | |
| SIGTERM / SIGINT | taken over by uloop: SIGTERM only sets a flag | the process' own handlers kept | Daemons stop on `kill` / procd `stop` again. |
| `objects()` memory | grows about 54 KB per call (measured on 0.1.3, on a router with about 40 objects) | flat | Long-running daemons that list objects regularly. |

Behaviour that is the same in both:
- Callbacks only run in `loop()`.
- Events aren't delivered back to the connection that sent them.
- `call()` returns a list of replies.
- `__ResponseHandler.reply()` can be called several times.
