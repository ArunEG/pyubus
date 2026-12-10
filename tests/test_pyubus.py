import gc
import math
import multiprocessing
import os
import signal
import sys
import threading
import time

import pytest

import pyubus


@pytest.fixture
def bus(ubusd):
    conn = pyubus.Connection(ubusd)
    yield conn
    conn.close()


@pytest.fixture
def server(ubusd):
    """A connection publishing objects, served by a loop thread."""
    conn = pyubus.Connection(ubusd)
    yield conn
    conn.close()


def echo_object(conn, name="echo", **kw):
    def echo(handler, data):
        handler.reply(data)

    def multi(handler, data):
        for i in range(3):
            handler.reply({"i": i})

    def fail(handler, data):
        raise ValueError("boom")

    def status(handler, data):
        return data["code"]

    def slow(handler, data):
        time.sleep(data.get("sleep", 0.3))
        handler.reply({"slept": True})

    def silent(handler, data):
        time.sleep(data.get("sleep", 1))

    methods = {
        "echo": echo,
        "multi": multi,
        "fail": fail,
        "status": status,
        "slow": slow,
        "silent": silent,
    }
    conn.add(name, {k: {"method": v, "signature": {}} for k, v in methods.items()}, strict=False, **kw)


# --- data conversion -------------------------------------------------------

SAMPLE = {
    "str": "plain",
    "unicode": "Příliš žluťoučký kůň ✓",
    "empty": "",
    "int": 42,
    "neg": -7,
    "int32_max": 2**31 - 1,
    "int32_min": -(2**31),
    "int64": 2**40,
    "int64_neg": -(2**40),
    "int64_max": 2**63 - 1,
    "float": 0.1 + 0.2,
    "true": True,
    "false": False,
    "none": None,
    "list": [1, "a", None, [2, [3]], {"k": "v"}],
    "empty_list": [],
    "nested": {"a": {"b": {"c": {}}}},
}


def test_roundtrip_types(server, bus):
    echo_object(server)
    server.start()
    (reply,) = bus.call("echo", "echo", SAMPLE)
    assert reply == SAMPLE
    assert type(reply["true"]) is bool and type(reply["int"]) is int


def test_float_is_exact(server, bus):
    # the JSON path (blobmsg_format_json "%lf") keeps 6 decimals; ours is exact
    echo_object(server)
    server.start()
    values = {"pi": math.pi, "tiny": 1e-300, "big": 1.5e300}
    assert bus.call_one("echo", "echo", values) == values


def test_input_coercions(server, bus):
    echo_object(server)
    server.start()
    reply = bus.call_one("echo", "echo", {"t": (1, 2), "b": b"raw", 5: "intkey", True: 1, None: 2})
    assert reply == {"t": [1, 2], "b": "raw", "5": "intkey", "true": 1, "null": 2}


@pytest.mark.parametrize(
    "bad,exc",
    [
        ({"x": object()}, TypeError),
        ({"x": {1.5j: 1}}, TypeError),
        ({"x": 2**64}, OverflowError),
        ([1, 2], TypeError),
        ("str", TypeError),
    ],
)
def test_bad_arguments(bus, bad, exc):
    with pytest.raises(exc):
        bus.call("anything", "m", bad)


def test_deep_nesting_is_bounded(bus):
    data = []
    for _ in range(100000):
        data = [data]
    with pytest.raises(RecursionError):
        bus.call("anything", "m", {"d": data})


# --- calls ------------------------------------------------------------------

def test_call_variants(server, bus):
    echo_object(server)
    server.start()
    assert bus.call("echo", "echo") == [{}]
    assert bus.call("echo", "echo", None) == [{}]
    assert bus.call("echo", "multi", {}) == [{"i": 0}, {"i": 1}, {"i": 2}]
    assert bus.call_one("echo", "multi") == {"i": 0}
    assert bus.call_one("echo", "silent", {"sleep": 0}) is None
    assert bus.call("echo", "silent", {"sleep": 0}) == []


@pytest.mark.filterwarnings("ignore::pytest.PytestUnraisableExceptionWarning")
def test_errors_carry_status(server, bus):
    echo_object(server)
    server.start()
    with pytest.raises(pyubus.UbusNotFoundError) as e:
        bus.call("no.such.object", "x")
    assert e.value.code == pyubus.STATUS_NOT_FOUND
    with pytest.raises(pyubus.UbusMethodNotFoundError):
        bus.call("echo", "nope")
    with pytest.raises(pyubus.UbusError) as e:
        bus.call("echo", "fail")
    assert e.value.code == pyubus.STATUS_UNKNOWN_ERROR
    with pytest.raises(pyubus.UbusPermissionError):
        bus.call("echo", "status", {"code": pyubus.STATUS_PERMISSION_DENIED})
    with pytest.raises(pyubus.UbusInvalidArgumentError):
        bus.call("echo", "status", {"code": pyubus.STATUS_INVALID_ARGUMENT})
    # python3-ubus compatibility: everything is a RuntimeError
    assert issubclass(pyubus.UbusNotFoundError, RuntimeError)
    assert issubclass(pyubus.UbusConnectionError, ConnectionError)
    assert issubclass(pyubus.UbusTimeoutError, TimeoutError)


def test_timeout(server, bus):
    echo_object(server)
    server.start()
    t = time.monotonic()
    with pytest.raises(pyubus.UbusTimeoutError):
        bus.call("echo", "silent", {"sleep": 1}, timeout=200)
    assert time.monotonic() - t < 0.8
    bus.timeout = 150
    with pytest.raises(pyubus.UbusTimeoutError):
        bus.call("echo", "silent", {"sleep": 1})
    with pytest.raises(TypeError):
        bus.call("echo", "echo", {}, timeout=-1)


def test_objects(server, bus):
    server.add("sig", {"m": {"method": lambda h, d: None,
                             "signature": {"a": pyubus.BLOBMSG_TYPE_STRING, "b": pyubus.BLOBMSG_TYPE_INT32}}})
    assert bus.objects("sig") == {"sig": {"m": {"a": pyubus.BLOBMSG_TYPE_STRING, "b": pyubus.BLOBMSG_TYPE_INT32}}}
    assert "sig" in bus.objects()
    assert bus.objects("does.not.exist") == {}


def test_strict_signature(server, bus):
    seen = []
    server.add("strict", {"m": {"method": lambda h, d: seen.append(d),
                                "signature": {"a": pyubus.BLOBMSG_TYPE_STRING}}})
    server.start()
    bus.call("strict", "m", {"a": "x"})
    for bad in ({}, {"a": 1}, {"a": "x", "extra": 1}):
        with pytest.raises(pyubus.UbusInvalidArgumentError):
            bus.call("strict", "m", bad)
    assert seen == [{"a": "x"}]


def test_add_remove(server, bus):
    echo_object(server, "tmpobj")
    server.start()
    assert bus.call_one("tmpobj", "echo", {"a": 1}) == {"a": 1}
    server.remove("tmpobj")
    with pytest.raises(pyubus.UbusNotFoundError):
        bus.call("tmpobj", "echo")
    with pytest.raises(pyubus.UbusNotFoundError):
        server.remove("tmpobj")


def test_reply_outside_handler():
    with pytest.raises(RuntimeError):
        pyubus.ResponseHandler().reply({})


# --- events -----------------------------------------------------------------

def test_events(ubusd, bus):
    sender = pyubus.Connection(ubusd)
    got = []
    bus.listen("pyubus.test.*", lambda ev, data: got.append((ev, data)))
    bus.listen(("pyubus.test.a", lambda ev, data: got.append(("exact", ev))))
    assert sender.send("pyubus.test.a", {"n": 1}) is True
    sender.send("other.event", {"n": 2})
    bus.loop(200)
    assert sorted(got, key=str) == sorted([("pyubus.test.a", {"n": 1}), ("exact", "pyubus.test.a")], key=str)

    assert bus.unlisten("pyubus.test.*") == 1
    got.clear()
    sender.send("pyubus.test.a", {"n": 3})
    bus.loop(200)
    assert got == [("exact", "pyubus.test.a")]
    sender.close()


def test_loop_returns_and_interrupts(bus):
    t = time.monotonic()
    bus.loop(100)
    assert 0.09 < time.monotonic() - t < 0.5
    bus.loop(0)
    threading.Timer(0.1, bus.interrupt).start()
    t = time.monotonic()
    bus.loop()
    assert time.monotonic() - t < 1


@pytest.mark.filterwarnings("ignore::pytest.PytestUnraisableExceptionWarning")
def test_callback_exception_does_not_stop_loop(ubusd, bus):
    sender = pyubus.Connection(ubusd)
    got = []

    def cb(ev, data):
        got.append(data["n"])
        if data["n"] == 1:
            raise ValueError("ignored")

    bus.listen("pyubus.exc", cb)
    sender.send("pyubus.exc", {"n": 1})
    sender.send("pyubus.exc", {"n": 2})
    bus.loop(200)
    assert got == [1, 2]
    sender.close()


# --- threading / GIL ----------------------------------------------------------

def test_call_releases_gil(server, bus):
    # server and client in one process: only works if call() drops the GIL
    echo_object(server)
    server.start()
    ticks = []
    stop = threading.Event()

    def ticker():
        while not stop.is_set():
            ticks.append(1)
            time.sleep(0.01)

    t = threading.Thread(target=ticker)
    t.start()
    assert bus.call_one("echo", "slow", {"sleep": 0.5}) == {"slept": True}
    stop.set()
    t.join()
    assert len(ticks) > 20


def test_threads_share_connection(server, bus):
    echo_object(server)
    server.start()
    errors = []

    def worker(n):
        try:
            for i in range(200):
                assert bus.call_one("echo", "echo", {"t": n, "i": i}) == {"t": n, "i": i}
        except Exception as e:  # pragma: no cover
            errors.append(e)

    threads = [threading.Thread(target=worker, args=(n,)) for n in range(8)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert not errors


def test_connections_in_parallel_threads(ubusd, server):
    # libubus shares its message buffer between contexts: one connection per
    # thread, all busy at once, must not corrupt each other's messages
    echo_object(server)
    server.add("pyubus.par", {"ping": {"method": lambda req, msg: req.reply(msg), "signature": {}}},
               strict=False)
    server.listen("pyubus.par.ev", lambda ev, d: None)
    server.start()
    errors = []
    stop = time.monotonic() + 3

    def worker(n):
        c = pyubus.Connection(ubusd, timeout=5000)
        try:
            i = 0
            while time.monotonic() < stop:
                c.send("pyubus.par.ev", {"n": n, "pad": "x" * 300})
                assert "pyubus.par" in c.objects("pyubus.*")
                assert c.call_one("pyubus.par", "ping", {"n": n, "i": i}) == {"n": n, "i": i}
                assert c.call_one("echo", "echo", {"i": i}) == {"i": i}
                i += 1
        except Exception as e:  # pragma: no cover
            errors.append(e)
        finally:
            c.close()

    threads = [threading.Thread(target=worker, args=(n,)) for n in range(4)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(30)
    assert not any(t.is_alive() for t in threads), "a connection hung"
    assert not errors, errors[:3]


def test_events_arrive_during_calls(ubusd, server):
    # events read by a calling thread must still reach the loop thread
    echo_object(server)
    server.start()
    bus = pyubus.Connection(ubusd)
    got = []
    bus.listen("pyubus.during", lambda ev, d: got.append(d["n"]))
    bus.start()
    sender = pyubus.Connection(ubusd)
    for n in range(50):
        sender.send("pyubus.during", {"n": n})
        bus.call("echo", "echo", {"n": n})
    deadline = time.monotonic() + 2
    while len(got) < 50 and time.monotonic() < deadline:
        time.sleep(0.01)
    assert sorted(got) == list(range(50))
    bus.close()
    sender.close()


# --- connection lifecycle -----------------------------------------------------

def test_connect_errors(sockdir):
    with pytest.raises(pyubus.UbusConnectionError):
        pyubus.Connection(os.path.join(sockdir, "missing.sock"))
    c = pyubus.Connection(os.path.join(sockdir, "missing.sock"), connect=False)
    assert not c.connected and c.socket_path is None
    with pytest.raises(pyubus.UbusConnectionError):
        c.call("x", "y")


def test_close_is_idempotent_and_context_manager(ubusd):
    with pyubus.Connection(ubusd) as c:
        assert c.connected and c.socket_path == ubusd
    assert not c.connected
    c.close()
    with pytest.raises(pyubus.UbusConnectionError):
        c.objects()
    c.connect()
    assert c.connected
    c.close()


def test_reconnect_after_ubusd_restart(private_ubusd):
    path, restart = private_ubusd
    server = pyubus.Connection(path)
    echo_object(server, "survivor")
    got = []
    server.listen("pyubus.after", lambda ev, d: got.append(d))
    server.start()
    client = pyubus.Connection(path)
    assert client.call_one("survivor", "echo", {"a": 1}) == {"a": 1}

    restart(downtime=0.3)
    # the loop thread reconnects within ~1s and re-registers object + listener
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        try:
            if client.call_one("survivor", "echo", {"a": 2}) == {"a": 2}:
                break
        except pyubus.UbusError:
            time.sleep(0.1)
    else:
        pytest.fail("object not restored after ubusd restart")
    client.send("pyubus.after", {"ok": True})
    deadline = time.monotonic() + 2
    while not got and time.monotonic() < deadline:
        time.sleep(0.02)
    assert got == [{"ok": True}]
    server.close()
    client.close()


def test_no_auto_reconnect(private_ubusd):
    path, restart = private_ubusd
    c = pyubus.Connection(path, auto_reconnect=False)
    c.objects()
    restart()
    with pytest.raises(pyubus.UbusConnectionError):
        c.objects()
    c.reconnect()
    c.objects()
    c.close()


def _serve_once(path, ready):
    conn = pyubus.Connection(path)
    echo_object(conn, "reborn")
    ready.set()
    conn.loop()


def test_id_cache_follows_reregistered_object(ubusd, bus):
    ctx = multiprocessing.get_context("fork")
    for _ in range(2):
        ready = ctx.Event()
        p = ctx.Process(target=_serve_once, args=(ubusd, ready))
        p.start()
        assert ready.wait(5)
        assert bus.call_one("reborn", "echo", {"pid": p.pid}) == {"pid": p.pid}
        p.terminate()
        p.join(5)
        assert p.exitcode == -signal.SIGTERM  # SIGTERM is not swallowed by uloop
        deadline = time.monotonic() + 2
        while "reborn" in bus.objects() and time.monotonic() < deadline:
            time.sleep(0.02)


def test_signal_handlers_untouched(ubusd):
    before = [signal.getsignal(s) for s in (signal.SIGINT, signal.SIGTERM, signal.SIGCHLD)]
    pyubus.Connection(ubusd).close()
    assert [signal.getsignal(s) for s in (signal.SIGINT, signal.SIGTERM, signal.SIGCHLD)] == before


# --- python3-ubus module API --------------------------------------------------

def test_module_api(ubusd):
    ubus = pyubus
    assert ubus.get_connected() is False
    ubus.connect(ubusd)
    try:
        with pytest.raises(RuntimeError):
            ubus.connect(ubusd)
        assert ubus.get_socket_path() == ubusd
        with pytest.raises(TypeError):
            ubus.call("a", "b")
        assert ubus.send("pyubus.mod", {}) is True
        ubus.listen(("pyubus.mod", lambda e, d: None))
        ubus.loop(10)
        assert isinstance(ubus.objects(), dict)
    finally:
        ubus.disconnect()
    with pytest.raises(RuntimeError):
        ubus.disconnect()
    assert getattr(pyubus, "__ResponseHandler") is pyubus.ResponseHandler


# --- resources ----------------------------------------------------------------

def _rss_kb():
    with open("/proc/self/status") as f:
        for line in f:
            if line.startswith("VmRSS:"):
                return int(line.split()[1])
    return 0


def test_no_leak_on_many_calls(server, bus):
    echo_object(server)
    server.start()
    payload = {"k%d" % i: {"v": i, "s": "x" * 20, "l": [i, i + 1]} for i in range(50)}
    for _ in range(500):
        bus.call("echo", "echo", payload)
    gc.collect()
    base = _rss_kb()
    for _ in range(5000):
        bus.call("echo", "echo", payload)
        try:
            bus.call("missing.object", "m", payload)
        except pyubus.UbusNotFoundError:
            pass
    gc.collect()
    assert _rss_kb() - base < 2048, "RSS grew by more than 2 MB"


def test_gc_collects_connection_cycles(ubusd):
    import weakref

    c = pyubus.Connection(ubusd)
    c.listen("pyubus.cycle", lambda e, d, c=c: None)  # callback references its connection
    ref = weakref.ref(c)
    del c
    gc.collect()
    assert ref() is None


if sys.platform != "linux":  # pragma: no cover
    pytest.skip("Linux only", allow_module_level=True)


# --- subscribe / notify ------------------------------------------------------

def notifier(conn, name):
    conn.add(name, {"noop": {"method": lambda h, d: None, "signature": {}}})


def wait_until(pred, secs=3):
    deadline = time.monotonic() + secs
    while time.monotonic() < deadline:
        if pred():
            return True
        time.sleep(0.02)
    return pred()


def test_subscribe_and_notify(ubusd, bus):
    src = pyubus.Connection(ubusd)
    notifier(src, "pyubus.notif")
    got = []
    assert bus.subscribe("pyubus.notif", lambda obj, typ, d: got.append((obj, typ, d))) == 1
    bus.start()
    src.notify("pyubus.notif", "sta-authorized", {"address": "00:11:22:33:44:55"})
    src.notify("pyubus.notif", "ping")
    assert wait_until(lambda: len(got) == 2)
    assert got == [("pyubus.notif", "sta-authorized", {"address": "00:11:22:33:44:55"}),
                   ("pyubus.notif", "ping", {})]
    assert bus.unsubscribe("pyubus.notif") == 1
    src.notify("pyubus.notif", "late")
    time.sleep(0.2)
    assert len(got) == 2
    src.close()


def test_subscribe_pattern_follows_new_and_restarted_objects(ubusd, bus):
    got = []
    assert bus.subscribe("pyubus.ap.*", lambda obj, typ, d: got.append((obj, typ))) == 0
    bus.start()
    a = pyubus.Connection(ubusd)
    notifier(a, "pyubus.ap.wlan0")
    b = pyubus.Connection(ubusd)
    notifier(b, "pyubus.ap.wlan1")
    other = pyubus.Connection(ubusd)
    notifier(other, "pyubus.other")
    time.sleep(0.2)  # let the loop thread handle ubus.object.add
    a.notify("pyubus.ap.wlan0", "assoc")
    b.notify("pyubus.ap.wlan1", "assoc")
    other.notify("pyubus.other", "assoc")
    assert wait_until(lambda: len(got) == 2)
    assert sorted(got) == [("pyubus.ap.wlan0", "assoc"), ("pyubus.ap.wlan1", "assoc")]

    # the sender restarts: its object comes back with a new id
    a.close()
    a = pyubus.Connection(ubusd)
    notifier(a, "pyubus.ap.wlan0")
    time.sleep(0.2)
    a.notify("pyubus.ap.wlan0", "disassoc")
    assert wait_until(lambda: ("pyubus.ap.wlan0", "disassoc") in got)
    time.sleep(0.1)
    assert len(got) == 3, got
    for c in (a, b, other):
        c.close()


def test_unsubscribe_by_callback_and_errors(ubusd, bus):
    src = pyubus.Connection(ubusd)
    notifier(src, "pyubus.n2")
    one, two = [], []
    cb1 = lambda o, t, d: one.append(t)
    bus.subscribe("pyubus.n2", cb1)
    bus.subscribe("pyubus.n2", lambda o, t, d: two.append(t))
    assert bus.unsubscribe("pyubus.n2", cb1) == 1
    bus.start()
    src.notify("pyubus.n2", "x")
    assert wait_until(lambda: two == ["x"])
    time.sleep(0.1)
    assert one == []
    assert bus.unsubscribe("pyubus.nothing") == 0
    with pytest.raises(TypeError):
        bus.subscribe("pyubus.n2", None)
    with pytest.raises(pyubus.UbusNotFoundError):
        src.notify("pyubus.not-mine", "x")
    with pytest.raises(TypeError):
        src.notify("pyubus.n2", "x", [1])
    src.close()


def test_subscription_survives_ubusd_restart(private_ubusd):
    path, restart = private_ubusd
    sub = pyubus.Connection(path)
    got = []
    sub.subscribe("pyubus.r", lambda o, t, d: got.append(d))
    sub.start()
    src = pyubus.Connection(path)
    notifier(src, "pyubus.r")
    time.sleep(0.2)
    src.notify("pyubus.r", "before", {"n": 1})
    assert wait_until(lambda: got == [{"n": 1}])

    restart(downtime=0.3)
    src.start()  # its loop reconnects and re-adds the object
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline and len(got) < 2:
        try:
            src.notify("pyubus.r", "after", {"n": 2})
        except pyubus.UbusError:
            pass
        time.sleep(0.1)
    assert {"n": 2} in got
    sub.close()
    src.close()


def test_on_station_end_to_end(ubusd, bus):
    from pyubus.openwrt import on_station, Hostapd
    ap = pyubus.Connection(ubusd)
    ap.add("hostapd.wlan0", {"get_clients": {"method": lambda h, d: h.reply({"clients": {"aa": {}}}),
                                             "signature": {}}})
    ap.start()
    seen = []
    on_station(bus, connect=lambda d: seen.append(("in", d["address"], d["ifname"])),
               disconnect=lambda d: seen.append(("out", d["address"], d["ifname"])))
    bus.start()
    for kind in ("sta-authorized", "local-deauth", "disassoc"):
        ap.notify("hostapd.wlan0", kind, {"address": "aa", "ifname": "wlan0"})
    assert wait_until(lambda: len(seen) == 2)
    assert seen == [("in", "aa", "wlan0"), ("out", "aa", "wlan0")]
    h = Hostapd(pyubus.Connection(ubusd))
    assert h.interfaces() == ["wlan0"] and h.clients("wlan0") == {"aa": {}}
    h.bus.close()
    ap.close()
