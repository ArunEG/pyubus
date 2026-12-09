# Prebuilt pyubus for OpenWrt

Built from this repository with the OpenWrt 24.10 SDK. Each build only works on
a device that matches all of:

| | |
|---|---|
| OpenWrt | 24.10 (musl) |
| Python | 3.11 (`python3-light`) |
| libubus / libubox | `libubus.so.20250102` / `libubox.so.20240329` (24.10 ABI) |

| Directory | CPU |
|---|---|
| `openwrt-24.10/x86_64/` | x86_64 |
| `openwrt-24.10/aarch64_cortex-a53/` | 64-bit ARM (Cortex-A53 and newer ARMv8 cores) |

Check a device with `ls /usr/lib/libubus.so.* /usr/lib/libubox.so.*` and
`python3 -V`. On another OpenWrt release or CPU, build from source instead
(see the main README).

## Option 1: copy the folder (no package manager)

```sh
scp -r openwrt-24.10/x86_64/pyubus root@router:/usr/lib/python3.11/site-packages/
ssh root@router 'python3 -c "import pyubus; print(pyubus.Connection().call_one(\"system\", \"board\"))"'
```

Any directory on `PYTHONPATH` works too. The folder holds the compiled
`_ubus*.so` plus the Python files; nothing else is needed.

## Option 2: install the package

```sh
scp openwrt-24.10/x86_64/python3-pyubus_2.0.0-r1_x86_64.ipk root@router:/tmp/
ssh root@router opkg install /tmp/python3-pyubus_2.0.0-r1_x86_64.ipk
```

This also installs the `pyubus` command and pulls in `libubus`, `libubox` and
`python3-light` if missing.
