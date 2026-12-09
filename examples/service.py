#!/usr/bin/env python3
"""Publish an object and follow interface events.

Try it with:
  ubus call demo hello '{"name": "you"}'
  ifup wan
"""

import signal

import pyubus


def hello(handler, data):
    handler.reply({"hello": data.get("name", "world")})


def on_interface(event, data):
    print(f"{event}: {data.get('interface')} {data.get('action')}")


bus = pyubus.Connection()
bus.add("demo", {"hello": {"method": hello, "signature": {"name": pyubus.BLOBMSG_TYPE_STRING}}},
        strict=False)
bus.listen("network.interface", on_interface)
signal.signal(signal.SIGTERM, lambda *a: bus.interrupt())
try:
    bus.loop()
except KeyboardInterrupt:
    pass
bus.close()
