# Building, testing and releasing

- [Building for development](#building-for-development)
- [Running the tests](#running-the-tests)
- [Benchmarks](#benchmarks)
- [OpenWrt package](#openwrt-package)
- [Prebuilt `builds/`](#prebuilt-builds)
- [Release checklist](#release-checklist)

## Building for development

pyubus needs the libubus and libubox headers and libraries. On a normal Linux host they usually
aren't installed, so build them from OpenWrt's sources (the same versions as the target):

```bash
P=$HOME/ubus-prefix
for src in json-c libubox ubus; do          # in this order; unpacked sources
  (cd $src && mkdir -p _b && cd _b &&
   cmake .. -DCMAKE_INSTALL_PREFIX=$P -DCMAKE_PREFIX_PATH=$P -DBUILD_LUA=OFF \
            -DBUILD_EXAMPLES=OFF -DBUILD_TESTING=OFF -DBUILD_SHARED_LIBS=ON \
            -DCMAKE_C_FLAGS="-I$P/include" -DCMAKE_EXE_LINKER_FLAGS="-L$P/lib" \
            -DCMAKE_SHARED_LINKER_FLAGS="-L$P/lib" && make && make install)
done

cd pyubus
UBUS_PREFIX=$P python3 setup.py build_ext -i      # builds src/*.c into pyubus/_ubus*.so
export LD_LIBRARY_PATH=$P/lib
```

`UBUS_PREFIX` adds `$P/include` and `$P/lib` to the extension build. Without it, the system paths
are used. `pip install .` works the same way.

## Running the tests

```bash
UBUSD=/path/to/ubusd LD_LIBRARY_PATH=$P/lib python3 -m pytest tests
```

The tests start their own ubusd on a temporary socket, given by `UBUSD` or `ubusd` from `PATH`.
They don't touch a system ubusd.

**ACLs.** ubusd only lets a non-root client publish objects or send events if root-owned ACL
files allow it. Run the tests as root, or build a test-only ubusd with the ACL check disabled.
In `ubusd_acl.c`, make `ubusd_acl_check()` return 0 at the top. Never install that ubusd on a device.

What the suite covers:
- data conversion both ways, exact floats, input coercions
- error-to-exception mapping, timeouts
- events, published objects (strict and non-strict), `unlisten`/`remove`
- `loop()`/`interrupt()`, callback exceptions
- GIL release, many threads on one connection, several connections in parallel threads
- events arriving during calls
- reconnect after a ubusd restart, object re-registration
- signal handlers left alone
- RSS growth over 10,000 calls, garbage collection of reference cycles

Changes to locking or to any libubus call site need more than the suite, because races show only
under load:

- **AddressSanitizer / UBSan:** build with
  `CFLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -O1" LDFLAGS="-fsanitize=address,undefined"`
  and run with `LD_PRELOAD="$(gcc -print-file-name=libasan.so) $(gcc -print-file-name=libubsan.so)"`
  and `ASAN_OPTIONS=detect_leaks=0`. Skip `test_no_leak_on_many_calls` there, because ASan holds
  freed memory on purpose. Expect no sanitizer reports.
- **Stress:** run several connections in parallel threads for a minute against the C test server
  or a device: `send()`, `objects()`, and `call()` to an object served in the same process. Expect
  no errors and no hangs. `tests/test_pyubus.py::test_connections_in_parallel_threads` is the short
  version.
- **python3-ubus's own suite** (from the python-ubus repository, `tests/`), run against pyubus with
  a shim module `ubus.py` containing `import sys, pyubus; sys.modules[__name__] = pyubus`. Expect
  the same result as python3-ubus itself: 18 of 20 on current libubox.
  - `test_call_max_min_number` expects int32 clamping of 2³². libubox now sends int64.
  - `test_reply_failed` counts references that pytest's unraisable hook keeps.

## Benchmarks

```bash
python3 bench/bench.py [-s SOCKET] [--gil] [-n CALLS] OBJECT METHOD [JSON]
```

`bench.py` compares pyubus, python3-ubus (if `import ubus` is the real module), `subprocess.run`
of the `ubus` CLI and `os.popen`, and reports wall and CPU time per call. CPU includes child
processes.

- `--gil` measures how much a busy Python thread can still run during the calls.
- Use `--no-python3-ubus` when only pyubus is installed.
- On a device, use real objects (`system board`, `network.device status`).
- On a host, use a small C server publishing an echo method.

On CPU-throttled VMs, single runs of fast calls (under 0.1 ms) are noisy. Repeat them and use the
median.

## OpenWrt package

`openwrt/Makefile` builds `python3-pyubus` with OpenWrt's `python3-package.mk`. It depends on
`python3-light`, `libubus` and `libubox`. It also installs `/usr/bin/pyubus` with a
`#!/usr/bin/python3` line, because the wheel's own launcher points at the build host's Python.

In an OpenWrt 24.10 buildroot or SDK with the packages feed installed:

```bash
cp -r /path/to/pyubus/openwrt package/python-pyubus

# from a local checkout, without downloading
make package/python-pyubus/{clean,compile} USE_SOURCE_DIR=/path/to/clean/export V=s

# from the release tag
make package/python-pyubus/{clean,compile} V=s
```

Notes:
- For `USE_SOURCE_DIR`, point at a clean export (`git archive <ref> | tar x -C dir`), not your
  working tree. The build writes into the source directory.
- Use a fresh export for each target architecture.
- To build only this package in a tree whose other packages aren't built, add `NO_DEPS=1`
  (`python3`, `libubus` and `libubox` must already be built).

The `.ipk` lands in `bin/packages/<arch>/base/`. Check it before shipping:

```bash
mkdir x && cd x && tar xzf ../python3-pyubus_*.ipk && tar xzf data.tar.gz && tar xzf control.tar.gz
file usr/lib/python3*/site-packages/pyubus/_ubus*.so      # target architecture
head -1 usr/bin/pyubus                                    # #!/usr/bin/python3
grep Depends control                                      # python3-light, libubus*, libubox*
grep -rlaE '/home/' .                                     # no build-host paths: should print nothing
```

## Prebuilt `builds/`

`builds/openwrt-24.10/<arch>/` holds, for each architecture:
- the `.ipk`
- a `pyubus/` folder ready to copy into `site-packages`: the `_ubus*.so` from the `.ipk` plus the
  `.py` files

They only fit the OpenWrt release, Python version and libubus/libubox ABI listed in
[builds/README.md](../builds/README.md).

To refresh them for a release:
1. Build the `.ipk` for each architecture from the **release commit**, so the binaries match the
   tagged source.
2. Run the checks above.
3. Replace the old `.ipk` (the file name contains the version).
4. Copy the extracted `_ubus*.so` and the `.py` files into `pyubus/`.
5. Install-test at least one architecture on a device, either by copying the folder or with
   `opkg install`.

## Release checklist

1. **Version:** set it in `pyubus/__init__.py` (`__version__`), `pyproject.toml` and
   `openwrt/Makefile` (`PKG_VERSION`, with `PKG_RELEASE:=1`). Add the release to `CHANGELOG.md`.
2. **Tests:** the suite. For changes to C code, also ASan/UBSan, the stress run and python3-ubus's
   suite.
3. **Device check:** install the package on a device, make a few calls, run `bench.py` for
   `network.device status`, and run a leak loop (RSS and open fds flat over tens of thousands of
   mixed operations).
4. **Prebuilt:** rebuild `builds/` from the release commit, as above.
5. **Merge, tag and publish:**
   - Merge to `main` through a pull request.
   - Tag the merge commit `vX.Y.Z` with an annotated tag.
   - Push the tag.
   - Create a GitHub release with the `.ipk` files attached.
6. **Mirror hash:** OpenWrt verifies the source tarball it creates from the tag.
   1. Copy the released `openwrt/Makefile` into a buildroot.
   2. Run `make package/python-pyubus/download V=s`, then `make package/python-pyubus/check FIXUP=1 V=s`.
      This writes the hash into that copy of the Makefile.
   3. Commit the new `PKG_MIRROR_HASH` line to `main`.

   The hash can't be part of the tagged commit itself, because the tarball includes the Makefile.
   Until this is done, the Makefile carries `PKG_MIRROR_HASH:=skip`.
