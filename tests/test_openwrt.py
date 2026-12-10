"""pyubus.openwrt against a fake bus that mimics rpcd/netifd replies (no ubusd needed)."""

import pytest

import pyubus
from pyubus import openwrt
from pyubus.openwrt import Uci, Network, System, LuciRpc, IwInfo, Hostapd, on_interface, on_station


class FakeBus:
    def __init__(self, configs=None, replies=None):
        self.configs = configs or {}
        self.replies = replies or {}
        self.calls = []
        self.listeners = []

    def call_one(self, obj, method, args=None):
        r = self.call(obj, method, args)
        return r[0] if r else None

    def call(self, obj, method, args=None):
        self.calls.append((obj, method, args))
        if obj == "uci":
            return self._uci(method, args or {})
        key = (obj, method)
        if key not in self.replies:
            raise pyubus.UbusNotFoundError("not found")
        r = self.replies[key]
        if isinstance(r, Exception):
            raise r
        return [r(args) if callable(r) else r]

    def listen(self, event, cb):
        self.listeners.append((event, cb))

    def subscribe(self, obj, cb):
        self.listeners.append((obj, cb))
        return 0

    def objects(self, pattern="*"):
        return {k: {} for k in self.replies.get(("objects", pattern), [])}

    def _uci(self, method, a):
        cfg = self.configs.get(a.get("config"))
        if method == "changes":
            return [{"changes": []}]
        if cfg is None:
            raise pyubus.UbusNotFoundError("not found")
        if method == "get":
            if "section" not in a:
                vals = {n: dict(s, **{".index": i}) for i, (n, s) in enumerate(cfg.items())
                        if not a.get("type") or s[".type"] == a["type"]}
                return [{"values": vals}]
            s = cfg.get(a["section"])
            if s is None:
                return []
            if "option" in a:
                return [{"value": s[a["option"]]}] if a["option"] in s else []
            return [{"values": dict(s)}]
        if method == "set":
            if a["section"] not in cfg:
                raise pyubus.UbusNotFoundError("not found")
            cfg[a["section"]].update(a["values"])
            return []
        if method == "add":
            name = a.get("name") or "cfg%02d" % len(cfg)
            cfg.setdefault(name, {".type": a["type"]}).update(a.get("values", {}))
            return [{"section": name}]
        if method == "delete":
            s = cfg.get(a["section"])
            if s is None or ("option" in a and a["option"] not in s):
                raise pyubus.UbusNotFoundError("not found")
            if "option" in a:
                del s[a["option"]]
            else:
                del cfg[a["section"]]
            return []
        return []


@pytest.fixture
def uci():
    bus = FakeBus({"t": {
        "a": {".type": "host", "name": "x", "tag": "T", "n": "5", "on": "yes", "l": ["p", "q"]},
        "b": {".type": "host", "name": "x"},
        "c": {".type": "other", "name": "x", "tag": "T"},
    }})
    return Uci(bus)


def test_get_values_and_defaults(uci):
    assert uci.get("t", "a", "name") == "x"
    assert uci.get("t", "a", "l") == ["p", "q"]
    assert uci.get("t", "a", "nope", "d") == "d"
    assert uci.get("t", "zz", "name") is None
    assert uci.get("missing", "a", "name", 7) == 7


def test_get_int_bool(uci):
    assert uci.get_int("t", "a", "n") == 5
    assert uci.get_int("t", "a", "name", -1) == -1
    assert uci.get_int("t", "a", "nope", 3) == 3
    assert uci.get_bool("t", "a", "on") is True
    assert uci.get_bool("t", "a", "name", False) is False


def test_section_and_sections(uci):
    assert uci.section("t", "b")["name"] == "x"
    assert uci.section("t", "zz") is None
    assert list(uci.sections("t")) == ["a", "b", "c"]
    assert list(uci.sections("t", "host")) == ["a", "b"]
    assert uci.sections("missing") == {}


def test_find_is_exact_and(uci):
    assert [n for n, _ in uci.find("t", "host", name="x", tag="T")] == ["a"]
    assert [n for n, _ in uci.find("t", name="x")] == ["a", "b", "c"]
    assert [n for n, _ in uci.find("t", l="q")] == ["a"]
    assert [n for n, _ in uci.find("t", l=["p", "q"])] == ["a"]
    assert uci.find("t", "host", name="y") == []


def test_set_add_delete_converts_values(uci):
    uci.set("t", "a", n=6, on=False, l=["r", 1])
    assert uci.get("t", "a", "n") == "6"
    assert uci.get("t", "a", "on") == "0"
    assert uci.get("t", "a", "l") == ["r", "1"]
    name = uci.add("t", "host", name="new", port=80)
    assert name == "new" and uci.get("t", "new", "port") == "80"
    assert uci.delete("t", "new", "port") is True
    assert uci.delete("t", "new", "port") is False
    assert uci.delete("t", "new") is True
    assert uci.delete("t", "new") is False
    with pytest.raises(pyubus.UbusNotFoundError):
        uci.set("t", "zz", a=1)


def test_add_del_list(uci):
    uci.add_list("t", "b", "l", "z")
    assert uci.get("t", "b", "l") == ["z"]
    uci.add_list("t", "a", "l", "p")
    assert uci.del_list("t", "a", "l", "p") == 2
    assert uci.get("t", "a", "l") == ["q"]
    assert uci.del_list("t", "a", "l", "q") == 1
    assert uci.get("t", "a", "l") is None
    assert uci.del_list("t", "a", "l", "q") == 0


def test_commit_paths(uci, monkeypatch):
    ran = []

    class R:
        returncode = 0
        stderr = ""

    monkeypatch.setattr(openwrt.subprocess, "run", lambda argv, **kw: ran.append(argv) or R())
    uci.commit("t")
    assert ran == [["uci", "commit", "t"]]
    assert ("uci", "commit", {"config": "t"}) not in uci.bus.calls
    uci.commit("t", reload=True)
    assert ("uci", "commit", {"config": "t"}) in uci.bus.calls and len(ran) == 1

    R.returncode, R.stderr = 1, "boom"
    with pytest.raises(pyubus.UbusError, match="boom"):
        uci.commit("t")


def test_batch_commits_or_reverts(uci, monkeypatch):
    done = []
    monkeypatch.setattr(uci, "commit", lambda c, reload=False: done.append(("commit", c, reload)))
    monkeypatch.setattr(uci, "revert", lambda c: done.append(("revert", c)))
    with uci.batch("t", reload=True) as u:
        u.set("t", "a", n=1)
    with pytest.raises(KeyError):
        with uci.batch("t"):
            raise KeyError()
    assert done == [("commit", "t", True), ("revert", "t")]


def test_network_helpers():
    bus = FakeBus(replies={
        ("network.interface", "dump"): {"interface": [{"interface": "lan", "up": True},
                                                      {"interface": "wan", "up": False}]},
        ("network.interface.lan", "status"): {"up": True},
        ("network.device", "status"): lambda a: {"present": True} if a else {"lo": {}},
    })
    net = Network(bus)
    assert set(net.interfaces()) == {"lan", "wan"}
    assert net.interface("lan") == {"up": True}
    assert net.interface("nope") is None
    assert net.devices() == {"lo": {}}
    assert net.device("lo") == {"present": True}
    assert net.wireless() == {}
    bus.replies[("network.device", "status")] = pyubus.UbusInvalidArgumentError("x")
    assert net.device("nodev") is None


def test_system_board_cached():
    bus = FakeBus(replies={("system", "board"): {"model": "M"}, ("system", "info"): {"uptime": 1}})
    s = System(bus)
    assert s.board()["model"] == "M" and s.board()["model"] == "M"
    assert sum(1 for c in bus.calls if c[:2] == ("system", "board")) == 1
    assert s.info() == {"uptime": 1}


def test_optional_objects_return_none():
    bus = FakeBus(replies={("iwinfo", "devices"): {"devices": ["wlan0"]},
                           ("iwinfo", "scan"): {"results": [1]}})
    assert LuciRpc(bus).dhcp_leases() is None
    iw = IwInfo(bus)
    assert iw.devices() == ["wlan0"]
    assert iw.scan("wlan0") == [1]
    assert iw.assoclist("wlan0") is None


def test_on_interface():
    bus = FakeBus()
    seen = []
    on_interface(bus, "wan", up=lambda d: seen.append("up"), down=lambda d: seen.append("down"))
    (event, cb), = bus.listeners
    assert event == "network.interface"
    cb(event, {"interface": "lan", "action": "ifup"})
    cb(event, {"interface": "wan", "action": "ifup"})
    cb(event, {"interface": "wan", "action": "ifdown"})
    assert seen == ["up", "down"]


def test_on_station():
    bus = FakeBus()
    seen = []
    cb = on_station(bus, connect=lambda d: seen.append(("in", d["address"])),
                    disconnect=lambda d: seen.append(("out", d["address"])))
    (obj, sub), = bus.listeners
    assert obj == "hostapd.*" and sub is cb
    sub("hostapd.wlan0", "sta-authorized", {"address": "aa", "ifname": "wlan0"})
    sub("hostapd.wlan0", "local-deauth", {"address": "aa"})
    sub("hostapd.wlan0", "disassoc", {"address": "aa", "ifname": "wlan0"})
    sub("hostapd.wlan0", "probe", {"address": "bb"})
    assert seen == [("in", "aa"), ("out", "aa")]
    on_station(bus, "wlan1")
    assert bus.listeners[1][0] == "hostapd.wlan1"


def test_hostapd_helpers():
    bus = FakeBus(replies={("objects", "hostapd.*"): ["hostapd.wlan1", "hostapd.wlan0"],
                           ("hostapd.wlan0", "get_clients"): {"freq": 2412, "clients": {"aa": {}}}})
    h = Hostapd(bus)
    assert h.interfaces() == ["wlan0", "wlan1"]
    assert h.clients("wlan0") == {"aa": {}}
    assert h.clients("wlan9") is None
