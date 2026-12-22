"""
Fixtures for the RS-485 end-to-end suite: controller (active Macon bus master)
wired to the arctic-simulator (Macon slave).

Every expectation is expressed by *meaning*. The simulator is driven through
its semantic API (named fields, fault codes / sites) and the fault catalog is
read from the simulator at collection time, so this suite carries no register
map and no fault table of its own: the arctic-macon library, built into both
firmwares, is the single source of truth. A session gate refuses to run if the
two firmwares were built against different library layouts / catalogs.

Unlike tests/device, this suite needs demo mode OFF so the controller actually
drives the bus. The session fixture turns it off, and always turns it back on
at teardown so the next suite (and the bench baseline) sees a demo device.

Env:
  ARCTIC_URL       controller base URL (default http://arctic.local)
  ARCTIC_API_KEY   controller API key
  ARCTIC_SIM_URL   simulator base URL (default http://arctic-sim.local)
  ARCTIC_SIM_SERIAL_ID
                   USB serial number of the simulator on the runner (default
                   48:CA:43:B6:50:18). If the simulator is unreachable and a
                   /dev/serial/by-id port matches, it is USB-reset once and
                   polled for up to 60 s before the suite gives up.
  CI               when set, an unreachable simulator/controller FAILS the run
                   instead of skipping it (a silent skip would hide a dead rig)
"""

import os
import sys
import time
import uuid
from pathlib import Path

import pytest
import requests

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "device"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
from device_client import DeviceClient  # noqa: E402
from simulator_client import ArcticSimClient  # noqa: E402
import sim_usb_reset  # noqa: E402

# The master polls every ~800 ms; allow a few cycles plus HTTP latency.
BUS_TIMEOUT = 10.0
# After a USB reset the simulator boots and rejoins Wi-Fi in ~10 s.
SIM_RESET_TIMEOUT = 60.0

SIM_URL = os.environ.get("ARCTIC_SIM_URL", "http://arctic-sim.local")
IN_CI = bool(os.environ.get("CI"))
LEASE_OWNER = f"rs485-{os.environ.get('GITHUB_RUN_ID', 'local')}-{uuid.uuid4().hex[:6]}"


def _unavailable(msg: str):
    if IN_CI:
        pytest.exit(msg, returncode=1)
    pytest.skip(msg)


def wait_until(fn, timeout: float = BUS_TIMEOUT, poll: float = 0.4, desc: str = "condition",
               diag=None):
    """Poll fn() until it returns a truthy value; return it, or fail with the last value.
    diag() may return extra context for the failure message."""
    deadline = time.monotonic() + timeout
    last = None
    while True:
        try:
            last = fn()
            if last:
                return last
        except Exception as e:  # transient HTTP hiccup - keep polling
            last = e
        if time.monotonic() >= deadline:
            extra = ""
            if diag:
                try:
                    extra = f"; {diag()}"
                except Exception as e:
                    extra = f"; diag failed: {e!r}"
            pytest.fail(f"Timed out after {timeout:.0f}s waiting for {desc} (last: {last!r}){extra}")
        time.sleep(poll)


# ---------------------------------------------------------------------------
# Simulator reachability, with one USB reset as a safety net
# ---------------------------------------------------------------------------

_sim_reset_tried = False
_sim_reset_notes: list = []


def _annotate(msg: str) -> None:
    # Collection runs under pytest's fd-level capture, which swallows even
    # sys.__stdout__; pytest_terminal_summary prints these where the runner sees them.
    print(f"\n⚠️ {msg}")
    _sim_reset_notes.append(msg)


def pytest_terminal_summary(terminalreporter):
    for msg in _sim_reset_notes:
        terminalreporter.write_line(f"⚠️ {msg}")
        if os.environ.get("GITHUB_ACTIONS"):
            terminalreporter.write_line(f"::warning title=RS-485 simulator reset::{msg}")


def _sim_reachable(client: ArcticSimClient) -> bool:
    """True if the simulator answers, USB-resetting it first (once per session)
    when it doesn't and its serial port is on this machine."""
    global _sim_reset_tried
    if client.is_reachable():
        return True
    if _sim_reset_tried:
        return False
    _sim_reset_tried = True
    port = sim_usb_reset.find_port()
    if not port:
        print(f"\nSimulator unreachable and no serial port matching "
              f"{sim_usb_reset.serial_id()}; not resetting it")
        return False
    try:
        sim_usb_reset.reset(port)
    except Exception as e:
        _annotate(f"Simulator at {SIM_URL} unreachable; USB reset via {port} failed: {e!r}")
        return False
    start = time.monotonic()
    try:
        # A bare GET: the client's own retries would stretch each poll to ~25 s
        # while the simulator is still booting.
        wait_until(lambda: requests.get(f"{SIM_URL}/api/status", timeout=3).ok,
                   timeout=SIM_RESET_TIMEOUT, poll=2.0,
                   desc=f"simulator at {SIM_URL} after a USB reset")
    except pytest.fail.Exception:
        _annotate(f"Simulator at {SIM_URL} still unreachable {SIM_RESET_TIMEOUT:.0f} s "
                  f"after a USB reset via {port}")
        return False
    _annotate(f"Simulator at {SIM_URL} was unreachable; a USB reset via {port} "
              f"brought it back after {time.monotonic() - start:.0f} s. Check its "
              "Wi-Fi (/api/status wifi) if this recurs.")
    return True


# ---------------------------------------------------------------------------
# Catalog-driven parametrization
# ---------------------------------------------------------------------------

_catalog_cache = None


def _catalog():
    """Fault catalog from the simulator (None if it can't be reached)."""
    global _catalog_cache
    if _catalog_cache is None:
        try:
            client = ArcticSimClient(base_url=SIM_URL)
            # Collection is the first contact; reset a stuck simulator here so
            # the catalog-driven tests are generated rather than "no-catalog".
            _catalog_cache = client.fault_catalog() if _sim_reachable(client) else []
        except Exception:
            _catalog_cache = []
    return _catalog_cache


def pytest_generate_tests(metafunc):
    if "fault_entry" in metafunc.fixturenames:
        cat = _catalog()
        metafunc.parametrize("fault_entry", cat or [None],
                             ids=[f["code"] for f in cat] if cat else ["no-catalog"])
    if "fault_site" in metafunc.fixturenames:
        sites = [dict(s, code=f["code"]) for f in _catalog() for s in f["sites"]]
        metafunc.parametrize("fault_site", sites or [None],
                             ids=[f"{s['code']}-{s['site']}" for s in sites] if sites else ["no-catalog"])


# ---------------------------------------------------------------------------
# Session fixtures
# ---------------------------------------------------------------------------

def _uptime_ms(dev: DeviceClient):
    try:
        r = dev.session.get(f"{dev.base_url}/api/status", timeout=5)
        return int(r.json()["uptime_ms"]) if r.ok else None
    except Exception:
        return None


def _set_demo_mode(dev: DeviceClient, enabled: bool) -> None:
    if bool(dev.get_preferences().get("demo_mode")) == enabled:
        return
    dev.set_preference(demo_mode=enabled)
    before = _uptime_ms(dev)
    dev.reboot()
    # A fresh boot is the only proof the preference was re-read; a still-up
    # device would pass wait_for_device immediately.
    wait_until(lambda: (u := _uptime_ms(dev)) is not None and u < before,
               timeout=90.0, poll=1.0, desc=f"controller reboot (demo_mode={enabled})")
    if not dev.wait_for_device(timeout=60.0):
        raise RuntimeError(f"Device did not come back after setting demo_mode={enabled}")
    if bool(dev.get_preferences().get("demo_mode")) != enabled:
        raise RuntimeError(f"demo_mode did not stick at {enabled}")


@pytest.fixture(scope="session")
def sim() -> ArcticSimClient:
    client = ArcticSimClient(base_url=SIM_URL)
    if not _sim_reachable(client):
        _unavailable(f"Simulator not reachable at {SIM_URL}")
    try:
        client.acquire_lease(LEASE_OWNER, ttl_s=1800)
    except Exception as e:
        pytest.exit(f"Simulator bench is leased by someone else: {e}", returncode=1)
    client.load_preset("idle")
    yield client
    try:
        client.load_preset("idle")
        client.release_lease(LEASE_OWNER)
    except Exception as e:
        print(f"\n⚠️ Could not release the simulator lease: {e}")


@pytest.fixture(scope="session")
def device(sim: ArcticSimClient) -> DeviceClient:
    url = os.environ.get("ARCTIC_URL", "http://arctic.local")
    client = DeviceClient(base_url=url)
    try:
        client.get_preferences()
    except Exception as e:
        _unavailable(f"Device not reachable at {url}: {e}")

    try:
        client.lock(ttl_seconds=1800)
    except Exception as e:
        pytest.exit(f"Cannot acquire device lock: {e}", returncode=1)

    mismatch = _library_mismatch(client, sim)
    if mismatch:
        pytest.exit(mismatch, returncode=1)

    try:
        _set_demo_mode(client, False)
        client.lock(ttl_seconds=1800)  # a reboot clears the in-memory lock
        wait_until(
            lambda: (s := client.get_heatpump_status()).get("connected")
            and not s.get("demo_mode"),
            timeout=30.0, desc="controller connected to the simulator over RS-485",
        )
    except BaseException as e:
        _restore(client, sim)
        if isinstance(e, pytest.fail.Exception):
            pytest.exit(f"Controller never connected to the simulator: {e}", returncode=1)
        pytest.exit(f"Failed to switch the controller onto the RS-485 bus: {e}", returncode=1)

    yield client

    _restore(client, sim)


def controller_macon_identity(dev: DeviceClient) -> dict:
    r = dev.session.get(f"{dev.base_url}/api/status", timeout=dev.timeout)
    r.raise_for_status()
    return r.json().get("macon") or {}


def _library_mismatch(dev: DeviceClient, sim: ArcticSimClient):
    """Refuse to compare firmwares built against different arctic-macon builds."""
    ctrl, simm = controller_macon_identity(dev), sim.macon_identity()
    keys = ("api_version", "layout_fingerprint", "catalog_fingerprint")
    if not ctrl or not simm or any(ctrl.get(k) != simm.get(k) for k in keys):
        return ("arctic-macon library mismatch between controller and simulator "
                f"(controller={ctrl or 'n/a'}, simulator={simm or 'n/a'}); bump the "
                "arctic-macon submodule in both repos before running this suite")
    return None


def _restore(dev: DeviceClient, sim: ArcticSimClient) -> None:
    """Leave the simulator idle and the controller back in demo mode (best-effort)."""
    try:
        sim.load_preset("idle")
    except Exception as e:
        print(f"\n⚠️ Could not reset simulator: {e}")
    try:
        _set_demo_mode(dev, True)
    except Exception as e:
        print(f"\n⚠️ Could not restore demo mode: {e}")
    try:
        dev.unlock(force=True)
    except Exception:
        pass


@pytest.fixture(autouse=True)
def fresh_bus_state(sim: ArcticSimClient, device: DeviceClient):
    """Every test starts from the simulator's idle preset with no faults."""
    sim.load_preset("idle")
    wait_until(lambda: device.get_heatpump_errors().get("error_count") == 0,
               desc="controller to report no active errors after reset")
    yield
