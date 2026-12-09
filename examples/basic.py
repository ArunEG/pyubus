#!/usr/bin/env python3
"""Read some state from ubus."""

import pyubus

with pyubus.Connection(timeout=5000) as bus:
    board = bus.call_one("system", "board")
    print("model:", board.get("model"), "release:", board.get("release", {}).get("version"))

    for path in sorted(bus.objects("network.interface.*")):
        status = bus.call_one(path, "status") or {}
        addrs = [a["address"] for a in status.get("ipv4-address", [])]
        print(f"{path:32} up={status.get('up')} {', '.join(addrs)}")
