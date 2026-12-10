"""
Helpers for common OpenWrt ubus objects: UCI (rpcd), netifd, system, luci-rpc, iwinfo.

Every helper takes a pyubus.Connection and returns plain dicts/lists as ubus sends
them. Missing data returns None/default; other failures raise pyubus.UbusError.
See docs/openwrt.md.
"""

import subprocess
from contextlib import contextmanager

from . import Connection, UbusError, UbusInvalidArgumentError, UbusNotFoundError

__all__ = ["Uci", "Network", "System", "LuciRpc", "IwInfo", "Hostapd", "on_interface", "on_station"]

_TRUE = {"1", "yes", "on", "true", "enabled"}
_FALSE = {"0", "no", "off", "false", "disabled"}


def _bus(bus):
    return bus if bus is not None else Connection()


def _uci_value(v):
    """Python value -> UCI string (or list of strings)."""
    if isinstance(v, bool):
        return "1" if v else "0"
    if isinstance(v, (list, tuple)):
        return [_uci_value(x) for x in v]
    return str(v)


def _optional(fn):
    """Call fn(); None if the object or entry does not exist."""
    try:
        return fn()
    except UbusNotFoundError:
        return None


class Uci:
    """UCI through rpcd's ubus "uci" object.

    Changes are staged in /tmp/.uci, shared with the `uci` command: commit() and
    revert() act on every pending change of that config, whoever made it.
    """

    def __init__(self, bus=None):
        self.bus = _bus(bus)

    def _get(self, **args):
        try:
            return self.bus.call_one("uci", "get", args)
        except UbusNotFoundError:  # missing config
            return None

    # -- reading ---------------------------------------------------------

    def get(self, config, section, option, default=None):
        r = self._get(config=config, section=section, option=option)
        return r["value"] if r and "value" in r else default

    def get_int(self, config, section, option, default=None):
        try:
            return int(self.get(config, section, option))
        except (TypeError, ValueError):
            return default

    def get_bool(self, config, section, option, default=None):
        v = self.get(config, section, option)
        if isinstance(v, str):
            v = v.strip().lower()
            if v in _TRUE:
                return True
            if v in _FALSE:
                return False
        return default

    def section(self, config, section):
        """{option: value} (plus ".type", ".name", ".anonymous"), or None."""
        r = self._get(config=config, section=section)
        return r.get("values") if r else None

    def sections(self, config, type=None):
        """{name: options} in file order; {} if the config is missing."""
        args = {"config": config}
        if type:
            args["type"] = type
        r = self._get(**args)
        values = (r or {}).get("values") or {}
        return dict(sorted(values.items(), key=lambda kv: kv[1].get(".index", 0)))

    def find(self, config, type=None, **where):
        """[(name, options)] whose options equal every `where` value.

        A list option matches when it contains the value (or equals a list value).
        Filters in Python: rpcd's own "match" skips options a section lacks.
        """
        want = {k: _uci_value(v) for k, v in where.items()}
        found = []
        for name, opts in self.sections(config, type).items():
            for k, v in want.items():
                have = opts.get(k)
                if isinstance(have, list) and not isinstance(v, list):
                    if v not in have:
                        break
                elif have != v:
                    break
            else:
                found.append((name, opts))
        return found

    def changes(self, config=None):
        """Pending changes: a list for one config, {config: list} for all."""
        r = self.bus.call_one("uci", "changes", {"config": config} if config else {})
        return (r or {}).get("changes", [] if config else {})

    # -- writing ---------------------------------------------------------

    def set(self, config, section, **values):
        """Set options of an existing section (UbusNotFoundError if missing)."""
        self.bus.call("uci", "set", {"config": config, "section": section,
                                     "values": {k: _uci_value(v) for k, v in values.items()}})

    def add(self, config, type, name=None, **values):
        """Add a section; returns its name. Named sections replace nothing: an
        existing name keeps its options and gets the new ones set."""
        args = {"config": config, "type": type}
        if name:
            args["name"] = name
        if values:
            args["values"] = {k: _uci_value(v) for k, v in values.items()}
        r = self.bus.call_one("uci", "add", args)
        return r["section"]

    def delete(self, config, section, option=None):
        """Delete a section or one option. Returns False if it did not exist."""
        args = {"config": config, "section": section}
        if option:
            args["option"] = option
        try:
            self.bus.call("uci", "delete", args)
            return True
        except UbusNotFoundError:
            return False

    def add_list(self, config, section, option, value):
        cur = self.get(config, section, option)
        items = cur if isinstance(cur, list) else ([cur] if cur is not None else [])
        self.set(config, section, **{option: items + [_uci_value(value)]})

    def del_list(self, config, section, option, value):
        """Remove every occurrence of value; returns how many were removed."""
        cur = self.get(config, section, option)
        if not isinstance(cur, list):
            return 0
        v = _uci_value(value)
        keep = [x for x in cur if x != v]
        if len(keep) == len(cur):
            return 0
        if keep:
            self.set(config, section, **{option: keep})
        else:
            self.delete(config, section, option)
        return len(cur) - len(keep)

    def revert(self, config):
        self.bus.call("uci", "revert", {"config": config})

    def commit(self, config, reload=False):
        """Write pending changes of config to /etc/config.

        reload=False (default): like `uci commit`, no service reacts.
        reload=True: through rpcd, which sends procd "config.change" so the
        services with a reload trigger on this config reload.
        """
        if reload:
            self.bus.call("uci", "commit", {"config": config})
            return
        res = subprocess.run(["uci", "commit", config], capture_output=True, text=True)
        if res.returncode:
            raise UbusError(f"uci commit {config} failed: "
                            f"{res.stderr.strip() or 'exit ' + str(res.returncode)}")

    @contextmanager
    def batch(self, config, reload=False):
        """Commit config when the block ends; revert it if the block raises."""
        try:
            yield self
        except BaseException:
            self.revert(config)
            raise
        self.commit(config, reload=reload)


class Network:
    """netifd: interfaces, devices, wireless."""

    def __init__(self, bus=None):
        self.bus = _bus(bus)

    def interfaces(self):
        """{name: status} for every interface, from one network.interface dump."""
        r = self.bus.call_one("network.interface", "dump") or {}
        return {i["interface"]: i for i in r.get("interface", [])}

    def interface(self, name):
        return _optional(lambda: self.bus.call_one("network.interface." + name, "status"))

    def up(self, name):
        self.bus.call("network.interface." + name, "up")

    def down(self, name):
        self.bus.call("network.interface." + name, "down")

    def reload(self):
        self.bus.call("network", "reload")

    def devices(self):
        """{name: status} for every network device."""
        return self.bus.call_one("network.device", "status") or {}

    def device(self, name):
        try:
            return self.bus.call_one("network.device", "status", {"name": name})
        except (UbusNotFoundError, UbusInvalidArgumentError):  # unknown device
            return None

    def wireless(self):
        """network.wireless status ({radio: ...}); {} without wireless."""
        return _optional(lambda: self.bus.call_one("network.wireless", "status")) or {}


class System:
    def __init__(self, bus=None):
        self.bus = _bus(bus)
        self._board = None

    def board(self):
        """system board, fetched once per System object (it does not change)."""
        if self._board is None:
            self._board = self.bus.call_one("system", "board")
        return self._board

    def info(self):
        """Uptime, load, memory, storage (never cached)."""
        return self.bus.call_one("system", "info")


class LuciRpc:
    """luci-rpc; every method returns None when luci-rpc is not installed."""

    def __init__(self, bus=None):
        self.bus = _bus(bus)

    def _call(self, method):
        return _optional(lambda: self.bus.call_one("luci-rpc", method))

    def network_devices(self):
        return self._call("getNetworkDevices")

    def wireless_devices(self):
        return self._call("getWirelessDevices")

    def dhcp_leases(self):
        """{"dhcp_leases": [...], "dhcp6_leases": [...]}"""
        return self._call("getDHCPLeases")

    def host_hints(self):
        return self._call("getHostHints")


class IwInfo:
    """iwinfo; every method returns None when iwinfo is not installed."""

    def __init__(self, bus=None):
        self.bus = _bus(bus)

    def _call(self, method, args=None, key=None):
        r = _optional(lambda: self.bus.call_one("iwinfo", method, args))
        if r is None or key is None:
            return r
        return r.get(key, [])

    def devices(self):
        return self._call("devices", key="devices")

    def info(self, device):
        return self._call("info", {"device": device})

    def assoclist(self, device):
        return self._call("assoclist", {"device": device}, key="results")

    def scan(self, device):
        return self._call("scan", {"device": device}, key="results")

    def freqlist(self, device):
        return self._call("freqlist", {"device": device}, key="results")


class Hostapd:
    """hostapd's per-interface objects (hostapd.<ifname>)."""

    def __init__(self, bus=None):
        self.bus = _bus(bus)

    def interfaces(self):
        """Names of the AP interfaces hostapd serves, e.g. ["wlan0", "wlan1"]."""
        return sorted(o.split(".", 1)[1] for o in self.bus.objects("hostapd.*"))

    def clients(self, ifname):
        """{mac: info} of the stations on ifname, or None if there is no such AP."""
        r = _optional(lambda: self.bus.call_one("hostapd." + ifname, "get_clients"))
        return None if r is None else r.get("clients", {})


def on_station(bus, ifname=None, connect=None, disconnect=None):
    """Call connect(data) / disconnect(data) when a Wi-Fi client joins or leaves.

    ifname: one AP interface, or None for all (including ones created later).
    data has "address" (MAC) and "ifname"; connect data may add "vlan" and
    "auth-alg". connect is hostapd's AP-STA-CONNECTED (handshake done),
    disconnect its AP-STA-DISCONNECTED (any reason). Needs hostapd with ubus
    "sta-authorized" notifications (OpenWrt 22.03+).

    Returns the callback, for bus.unsubscribe("hostapd.<ifname or *>", cb).
    Callbacks run in bus.loop() / the bus.start() thread.
    """

    def notification(obj, kind, data):
        if kind == "sta-authorized" and connect:
            connect(data)
        elif kind == "disassoc" and disconnect:
            disconnect(data)

    bus.subscribe("hostapd." + ifname if ifname else "hostapd.*", notification)
    return notification


def on_interface(bus, name, up=None, down=None):
    """Call up(data) / down(data) when interface `name` goes up or down.

    Returns the listener, for bus.unlisten("network.interface", listener).
    Callbacks run in bus.loop() / the bus.start() thread.
    """

    def listener(event, data):
        if data.get("interface") != name:
            return
        action = data.get("action")
        if action == "ifup" and up:
            up(data)
        elif action == "ifdown" and down:
            down(data)

    bus.listen("network.interface", listener)
    return listener
