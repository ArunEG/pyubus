"""Test fixtures: a private ubusd per session (or per test where needed).

UBUSD selects the ubusd binary (default: ubusd from PATH). Run as root, or use
a ubusd whose ACL allows the test user.
"""

import os
import shutil
import subprocess
import tempfile
import time

import pytest

UBUSD = os.environ.get("UBUSD") or shutil.which("ubusd")


def start_ubusd(path):
    if not UBUSD:
        pytest.skip("ubusd not found (set UBUSD)")
    proc = subprocess.Popen([UBUSD, "-s", path], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(100):
        if os.path.exists(path):
            return proc
        time.sleep(0.02)
    proc.kill()
    pytest.fail("ubusd did not start")


def stop_ubusd(proc, path):
    proc.terminate()
    proc.wait(5)
    if os.path.exists(path):
        os.unlink(path)


@pytest.fixture(scope="session")
def sockdir():
    d = tempfile.mkdtemp(prefix="pyubus-test-")
    yield d
    shutil.rmtree(d, ignore_errors=True)


@pytest.fixture(scope="session")
def ubusd(sockdir):
    path = os.path.join(sockdir, "ubus.sock")
    proc = start_ubusd(path)
    yield path
    stop_ubusd(proc, path)


@pytest.fixture
def private_ubusd(sockdir, request):
    """A ubusd the test may restart: returns (path, restart)."""
    path = os.path.join(sockdir, f"ubus-{request.node.name}.sock")
    state = {"proc": start_ubusd(path)}

    def restart(downtime=0.0):
        stop_ubusd(state["proc"], path)
        time.sleep(downtime)
        state["proc"] = start_ubusd(path)

    yield path, restart
    stop_ubusd(state["proc"], path)
