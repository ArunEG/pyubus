# Changelog

## 2.2.0 (2026-12-10)

### Added

- Notifications: `Connection.subscribe(object, callback)`, `unsubscribe()` and `notify()`
  ([docs/api.md](docs/api.md#notifications)). `object` can be a glob pattern such as
  `hostapd.*`; each matched object is subscribed separately, so the callback gets the sender's
  name. Objects that appear later or restart, and everything after a reconnect, are subscribed
  again automatically.
- `pyubus.openwrt.on_station()` for Wi-Fi client connects and disconnects (hostapd
  `sta-authorized` / `disassoc`), and `Hostapd` (`interfaces()`, `clients()`).

### Changed

- The C extension's source is split by topic into `src/*.c` with a shared `src/_ubus.h`
  (previously one `pyubus/_ubus.c`). No behaviour change; it still builds one `pyubus._ubus`
  module, now with hidden symbol visibility so only `PyInit__ubus` is exported.

## 2.1.0 (2026-12-10)

### Added

- `pyubus.openwrt`: helpers for standard OpenWrt objects ([docs/openwrt.md](docs/openwrt.md)):
  - `Uci`: get (with `get_int` / `get_bool`), sections, `find()` with exact AND matching, set,
    add, delete, list options, changes, revert, `commit(reload=False)` and `batch()`.
    `commit()` defaults to the `uci` command's behaviour (no service reload); `reload=True`
    commits through rpcd, which makes procd reload the services tied to the config.
  - `Network` (interfaces, devices, wireless), `System` (board, info), `LuciRpc`, `IwInfo`,
    `on_interface()`.
  - Missing data returns `None` / a default instead of raising.
- Documentation:
  - `docs/api.md`: full API reference
  - `docs/threading.md`: threads, connections, callbacks, reconnecting, signals
  - `docs/migration.md`: from the `ubus` command and from python3-ubus
  - `docs/releasing.md`: building, testing and releasing
  - this changelog

## 2.0.1 (2026-12-10)

### Fixed

- **Races between connections used from different threads in one process.** libubus builds every
  outgoing message in one buffer shared by all contexts: requests, lookups, events, and the status
  reply it sends for each incoming event. It also shares uloop timer state. Two connections busy in
  two threads could corrupt each other's messages:
  - calls failed with a bogus `UbusInvalidArgumentError`, or
  - `send()` / `objects()` hung forever, because libubus waits for those replies without a timeout.

  Every libubus call now runs under one process-wide lock. `call()` waits for its reply outside
  that lock, so an object served by another connection in the same process can still answer. A
  single connection, even with its `start()` thread, was not affected.

### Added

- `builds/openwrt-24.10/`: prebuilt packages and copy-ready folders for x86_64 and aarch64
  (OpenWrt 24.10, Python 3.11). They are also attached to the GitHub release.

## 2.0.0 (2026-12-10)

Rewrite as native libubus bindings, with the feature set of OpenWrt's python3-ubus and the
python3-ubus module API.

### Changed

- New C extension `pyubus._ubus`, with `Connection` as the main API:
  - `call` / `call_one`, `objects`, `send`, `listen` / `unlisten`
  - `add` / `remove` to publish objects, with `ResponseHandler.reply`
  - `loop`, `start` / `stop`, `interrupt`, `reconnect`, context manager
- Module functions compatible with python3-ubus (`connect`, `call`, `listen`, `add`, `loop`, ...),
  so `import pyubus as ubus` works for code written for it.
- Exceptions per ubus status, with `.code`, all subclasses of `RuntimeError`.
- `pyubus` command line: `list`, `call`, `listen`, `send`.
- OpenWrt package (`openwrt/Makefile`) built with `python3-package.mk`. It depends on `libubus` and
  `libubox` and builds the extension for the target.

### Compared with python3-ubus

- Calls release the GIL.
- The default call timeout is 30 s, instead of waiting forever.
- Any number of connections. Reconnects after a ubusd restart and restores objects and listeners.
- Object ids are cached, so a call is one round trip instead of two.
- Data is converted directly between blobmsg and Python, without JSON text; floats are exact.
- The process' SIGINT/SIGTERM/SIGCHLD handlers are kept. `ubus_connect()` → `uloop_init()`
  replaces them otherwise, so SIGTERM would only set a flag.

### Removed

- The 1.x Python wrapper, CLI, init script, UCI config, install script and documentation.
  1.x could not work: its wrapper called functions the C module never defined. Code using 1.x
  needs to move to the API above.
- `pyubus.exceptions` still has the 1.x names `UbusMethodError` and `UbusAuthError`.

## 1.0.0 (2025-07-20)

First version: a C extension with a Python wrapper. It did not work as shipped.
