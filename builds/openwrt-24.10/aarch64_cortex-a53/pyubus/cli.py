"""pyubus command line: a small subset of the ubus CLI on top of pyubus."""

import argparse
import json
import sys

from . import Connection, UbusError


def _print(data):
    print(json.dumps(data, indent="\t", ensure_ascii=False))


def _params(text):
    if not text:
        return None
    try:
        value = json.loads(text)
    except ValueError as e:
        raise SystemExit(f"Invalid JSON: {e}")
    if not isinstance(value, dict):
        raise SystemExit("Parameters must be a JSON object")
    return value


def main(argv=None):
    parser = argparse.ArgumentParser(prog="pyubus", description="ubus client using pyubus")
    parser.add_argument("-s", "--socket", help="ubus socket path")
    parser.add_argument("-t", "--timeout", type=int, default=30, help="timeout in seconds")
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("list", help="list objects")
    p.add_argument("path", nargs="?", default="*")
    p.add_argument("-v", "--verbose", action="store_true", help="show method signatures")

    p = sub.add_parser("call", help="call a method")
    p.add_argument("object")
    p.add_argument("method")
    p.add_argument("params", nargs="?")

    p = sub.add_parser("listen", help="print events")
    p.add_argument("events", nargs="*", default=["*"])

    p = sub.add_parser("send", help="send an event")
    p.add_argument("event")
    p.add_argument("params", nargs="?")

    args = parser.parse_args(argv)
    try:
        bus = Connection(args.socket, args.timeout * 1000)
    except UbusError as e:
        print(f"Failed to connect to ubus: {e}", file=sys.stderr)
        return 255

    try:
        if args.command == "list":
            for path, methods in sorted(bus.objects(args.path).items()):
                print(path)
                if args.verbose:
                    for name, sig in methods.items():
                        print(f'\t"{name}":{json.dumps(sig)}')
        elif args.command == "call":
            for reply in bus.call(args.object, args.method, _params(args.params)):
                _print(reply)
        elif args.command == "send":
            bus.send(args.event, _params(args.params) or {})
        elif args.command == "listen":
            for event in args.events:
                bus.listen(event, lambda ev, data: (_print({ev: data}), sys.stdout.flush()))
            bus.loop()
    except KeyboardInterrupt:
        pass
    except UbusError as e:
        print(f"Command failed: {e}", file=sys.stderr)
        return getattr(e, "code", 1) or 1
    finally:
        bus.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
