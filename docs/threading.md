# Threads, connections and callbacks

pyubus is built for long-running daemons with several threads: one thread blocked on a slow
ubus method must not stop the rest of the process. This page explains the model and the few
rules that follow from it.

## Short version

- A `Connection` can be used from any thread. It runs **one request at a time**; requests from
  other threads wait their turn.
- Calls **release the GIL**, so other Python threads keep running while a call waits.
- Callbacks (events and published methods) only run inside **`loop()`**. Use `start()` to run
  it in a background thread.
- **Separate connections for separate jobs:**
  - one connection that serves objects and listens, with `start()`
  - another for outgoing calls
  - one per worker thread if calls must run in parallel
- **Inside a callback,** don't call an object served by the same connection; use another connection.

## The model

```
            thread A ─┐                       ┌─ libubus context ─┐
            thread B ─┼─ Connection mutex ──▶ │  socket to ubusd  │
loop thread (start()) ┘   (one at a time)     └───────────────────┘
                                   │
                         process-wide libubus lock
                (held only while libubus builds/sends/reads a message)
```

### One request at a time per connection

Each `Connection` owns one libubus context, which is one socket to ubusd, and a mutex. Every
operation takes the mutex: `call`, `objects`, `send`, `add`, `listen`, and the reading done by `loop()`.
While thread A waits for a slow method, thread B's `call()` on the same connection waits too.
Threads waiting for the mutex don't hold the GIL.

If calls must not wait behind each other, give each thread its own connection. A connection
costs one socket and about 13 KB.

### The GIL

`call()` releases the GIL before it touches the socket and takes it back after the reply.
Measured with a busy Python thread running next to a loop of calls, that thread keeps 97–100 % of
its speed. With python3-ubus, which holds the GIL during the whole call, it keeps about 25–50 %.

### Callbacks run in `loop()`, never inside libubus

libubus delivers events and method invocations from inside its own socket handling. pyubus does
not run Python there. It copies the message into a per-connection queue and wakes `loop()`, which
runs the callbacks with the GIL held and the connection mutex **released**. So:

- A callback can use the connection: call other objects, `send()`, `listen()`, `reply()`.
- Events that arrive while another thread is in `call()` on the same connection are read by that
  call, queued, and run by `loop()` afterwards. They are not lost.
- A slow callback delays the other callbacks of the same connection, because `loop()` runs them one
  at a time. It doesn't delay calls made by other threads.

Without a running `loop()`, listeners never fire and calls to your published objects time out
on the caller's side.

### The process-wide libubus lock

libubus keeps some state for the whole process rather than per context:
- the buffer it builds outgoing messages in, including the replies it sends for incoming events
- uloop timers

Two contexts used at the same time from two threads would corrupt each other's messages. Every
libubus call in pyubus therefore runs under one process-wide lock, held only while libubus builds,
sends or reads a message. `call()` releases it while waiting for the reply, so a reply that has to
come from another connection in the same process can still arrive.

This lock is internal; you don't need to do anything about it. It was added in 2.0.1. Before that,
using several connections from different threads at once could fail with a bogus
`UbusInvalidArgumentError` or hang in `send()`/`objects()`.

## Patterns

### Daemon serving an object and calling others

```python
import pyubus

server = pyubus.Connection()          # serves my.service, receives events
client = pyubus.Connection()          # outgoing calls

def status(handler, data):
    # calls from a callback go through the other connection
    wan = client.call_one("network.interface.wan", "status", timeout=2000)
    handler.reply({"wan_up": bool(wan and wan.get("up"))})

server.add("my.service", {"status": {"method": status, "signature": {}}})
server.listen("network.interface", lambda ev, data: print(ev, data))
server.start()

# main thread keeps working, using `client` (or its own connection)
```

### Worker threads

```python
local = threading.local()

def bus():
    if not hasattr(local, "conn"):
        local.conn = pyubus.Connection(timeout=5000)
    return local.conn

def worker(name):
    return bus().call_one("network.device", "status", {"name": name})
```

Sharing a single connection is also fine. The calls are then serialized, which matters only when
some of them are slow.

### Polling without a thread

```python
bus = pyubus.Connection()
bus.listen("my.event", on_event)
while running:
    do_periodic_work()
    bus.loop(1000)        # handle events for up to 1 s
```

## What not to do

- **Calling your own connection's object from inside one of its callbacks.** The callback runs in
  that connection's `loop()`, which can't serve the inner call until the callback returns. The inner
  call times out. Use a second connection (as above), or call the code directly instead of through
  ubus.
- **Running two `loop()`s on one connection.** The second raises `RuntimeError`.
- **Long work inside a callback.** It delays the other callbacks of the same connection. Hand it to
  a worker thread and reply first.
- **Replying after the callback returns.** `ResponseHandler.reply()` only works while the callback
  runs.
- **Using a parent's connection after `fork()`.** Both processes would share one socket. Create new
  connections in the child, or fork before connecting.

## Reconnecting

With `auto_reconnect=True` (the default):

- Before each request, the connection checks whether ubusd has closed the socket. If so it
  reconnects, re-adds its published objects and re-registers its listeners, then sends the request.
  The object id cache is cleared.
- A running `loop()` notices a closed socket and retries every second until ubusd is back.
- A call **in progress** when ubusd goes away raises `UbusConnectionError`. It is not retried,
  because the method may already have run. Retry it yourself if it's safe to repeat.
- Method invocations that arrived before the reconnect can't be answered afterwards: ubusd has
  forgotten them. `reply()` on one raises `UbusConnectionError`.
- `connected` stays `True` while a reconnect is pending. It's `False` only after `close()`.

With `auto_reconnect=False`, operations raise `UbusConnectionError` after ubusd goes away, until you
call `reconnect()`.

## Signals

libubus' `ubus_connect()` runs `uloop_init()`, which installs its own SIGINT, SIGTERM and SIGCHLD
handlers. After that, SIGTERM only sets a flag that nothing reads, so `kill <pid>` and procd's
`stop` no longer stop a Python daemon. pyubus saves the process' handlers before connecting and
restores them afterwards, so Python's (or your own) signal handling keeps working.

Python runs signal handlers in the main thread between bytecodes:
- A `loop()` in the main thread returns on Ctrl-C with `KeyboardInterrupt`.
- A `call()` in the main thread finishes or times out first. Use call timeouts if the main thread
  must react quickly.
