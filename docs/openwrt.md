# OpenWrt helpers (`pyubus.openwrt`)

Small helpers for the ubus objects every OpenWrt image has: UCI through rpcd, netifd, `system`,
`luci-rpc`, `iwinfo` and hostapd. They return plain dicts and lists exactly as ubus sends them, so new
fields in a later OpenWrt release just show up.

```python
import pyubus
from pyubus.openwrt import Uci, Network, System, LuciRpc, IwInfo, Hostapd, on_interface, on_station

bus = pyubus.Connection()
uci = Uci(bus)

uci.get("system", "@system[0]", "hostname")      # rpcd accepts @type[index]
uci.get_int("network", "lan", "mtu", 1500)
Network(bus).interfaces()["wan"]["up"]
System(bus).board()["model"]
```

Every helper takes a `Connection`; without one it opens its own. Several helpers can share one
connection, and the usual pyubus threading rules apply ([threading.md](threading.md)).

Errors:
- **Missing data** (config, section, option, interface, device, object not installed) returns
  `None` or the `default` you pass.
- **Anything else** (ubusd down, permission denied, bad arguments) raises `pyubus.UbusError` or
  one of its subclasses.

## Uci

| Method | Returns / does |
|---|---|
| `get(config, section, option, default=None)` | value (`str`, or `list` for a list option), or `default` |
| `get_int(config, section, option, default=None)` | `int`, or `default` if missing or not a number |
| `get_bool(config, section, option, default=None)` | `True` for `1/yes/on/true/enabled`, `False` for `0/no/off/false/disabled`, else `default` |
| `section(config, section)` | `{option: value}` plus `.type`, `.name`, `.anonymous`; or `None` |
| `sections(config, type=None)` | `{name: options}` in file order; `{}` if the config is missing |
| `find(config, type=None, **where)` | `[(name, options)]` where every `where` option matches (see below) |
| `changes(config=None)` | pending changes: a list for one config, `{config: list}` for all |
| `set(config, section, **values)` | set options on an existing section; `UbusNotFoundError` if it doesn't exist |
| `add(config, type, name=None, **values)` | add a section; returns its name (`cfgXXXXXX` if anonymous) |
| `delete(config, section, option=None)` | delete a section or one option; `False` if it didn't exist |
| `add_list(config, section, option, value)` | append to a list option |
| `del_list(config, section, option, value)` | remove every occurrence; returns how many were removed |
| `revert(config)` | drop pending changes |
| `commit(config, reload=False)` | write pending changes to `/etc/config/<config>` (see below) |
| `batch(config, reload=False)` | context manager: commit at the end, revert if the block raises |

Values are written as UCI strings: `5` → `"5"`, `True` → `"1"`, `False` → `"0"`, a list sets a list
option. Reads always return strings; use `get_int` / `get_bool` for conversions.

### `find()` versus rpcd's `match`

`find()` filters in Python. A section matches when every `where` option is present and equal to the
value; for a list option, the list must contain the value (or equal it, if you pass a list).

pyubus never uses rpcd's own `match` argument, because rpcd skips options a section doesn't have:
`{"name": "x", "tag": "T"}` also selects a section with `name x` and no `tag` at all. To change
"every section where …", use `find()` and then `set()` / `delete()` by name:

```python
for name, _ in uci.find("dhcp", "host", name="laptop", tag="T"):
    uci.delete("dhcp", name)
uci.commit("dhcp")
```

### Commit and service reloads

rpcd and the `uci` command share one staging directory, `/tmp/.uci`. Changes made either way are
visible to the other before commit, and `commit()` / `revert()` act on **every** pending change of
that config, including changes someone else staged. Commit promptly; don't leave changes staged
between calls.

The two ways of committing differ in one important way:

| | Runs | Effect |
|---|---|---|
| `commit(config)` (default) | `uci commit <config>` | writes the file; no service reacts, same as the `uci` command |
| `commit(config, reload=True)` | ubus `uci commit` (rpcd) | writes the file, then rpcd sends procd `config.change`, so every service with a reload trigger on that config reloads |

For example, on OpenWrt 24.10 `reload=True` on `network` reloads netifd, on `dhcp` reloads dnsmasq
and odhcpd, and on `firewall` reloads the firewall. `ubus call service list '{"verbose":true}'`
shows the triggers on a given image.

`reload=False` needs the `uci` command, which every OpenWrt image has.

```python
with uci.batch("network") as u:            # committed when the block ends, no reload
    u.set("network", "lan", ipaddr="192.168.2.1")
    u.delete("network", "old_alias")

with uci.batch("dhcp", reload=True) as u:  # dnsmasq reloads after the commit
    u.add("dhcp", "host", name="laptop", mac="00:11:22:33:44:55", ip="192.168.2.50")
```

rpcd refuses commit and revert (`UbusPermissionError`) while a LuCI "apply with rollback" is
pending.

## Network

| Method | |
|---|---|
| `interfaces()` | `{name: status}` for every interface, from one `network.interface dump` |
| `interface(name)` | `network.interface.<name> status`, or `None` |
| `up(name)` / `down(name)` | bring an interface up or down |
| `reload()` | `network reload` |
| `devices()` | `{name: status}` for every network device |
| `device(name)` | one device's status, or `None` |
| `wireless()` | `network.wireless status` (`{radio: ...}`), or `{}` without wireless |

`interfaces()` costs about the same as one `interface()` call, so prefer it over a loop.

## System

| Method | |
|---|---|
| `board()` | `system board`; fetched once per `System` object, since it doesn't change |
| `info()` | `system info`: uptime, load, memory, storage (never cached) |

## LuciRpc

`network_devices()`, `wireless_devices()`, `dhcp_leases()` (`{"dhcp_leases": [...],
"dhcp6_leases": [...]}`), `host_hints()`. Each returns `None` when luci-rpc isn't installed.

## IwInfo

`devices()`, `info(device)`, `assoclist(device)`, `scan(device)`, `freqlist(device)`. The list
methods return the `results` list directly. Each returns `None` when iwinfo isn't installed.

## Hostapd

| Method | |
|---|---|
| `interfaces()` | AP interfaces hostapd serves, e.g. `["wlan0", "wlan1"]` |
| `clients(ifname)` | `{mac: info}` from `hostapd.<ifname> get_clients`, or `None` if there is no such AP |

## Events

### Wi-Fi clients

```python
from pyubus.openwrt import on_station, Hostapd

def joined(d):  print("connected", d["address"], "on", d["ifname"])
def left(d):    print("disconnected", d["address"], "from", d["ifname"])

cb = on_station(bus, connect=joined, disconnect=left)     # every AP, also ones created later
bus.start()
...
bus.unsubscribe("hostapd.*", cb)
```

- `connect` is hostapd's `AP-STA-CONNECTED`: the `sta-authorized` notification, sent once the
  client finished the handshake (on an open network, once it associated). The data has `address`,
  `ifname`, and when present `vlan` and `auth-alg`.
- `disconnect` is hostapd's `AP-STA-DISCONNECTED`: the `disassoc` notification, sent once whatever
  the reason (client left, kicked out, inactivity). Data: `address`, `ifname`.
- `on_station(bus, "wlan0", ...)` watches one interface; then unsubscribe `"hostapd.wlan0"`.
- Uses [`subscribe()`](api.md#notifications), so hostapd restarts are handled. Needs a hostapd that
  sends `sta-authorized` (OpenWrt 22.03 and later).
- A client that leaves while nothing is subscribed (for example during a hostapd restart) produces
  no notification. To start from a known state, read `Hostapd(bus).clients(ifname)` after
  subscribing.

### Interfaces

```python
listener = on_interface(bus, "wan", up=lambda d: print("wan up", d),
                                    down=lambda d: print("wan down", d))
bus.start()          # callbacks need loop() or start()
...
bus.unlisten("network.interface", listener)
```

Callbacks get the event data (`{"action": "ifup", "interface": "wan"}`).
