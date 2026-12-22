"""Self-heal for the bench arctic-simulator (ESP32-S3) on the CI runner.

The simulator sits on the runner's USB (ghr-mi). If it drops off Wi-Fi the
RS-485 suite can't reach it and would run 0 tests. The rs485 conftest calls
ensure_reachable() once per session, which:

1. gives the simulator's own Wi-Fi recovery a grace period (it reconnects with
   up to 30 s backoff), then
2. hard-resets it over its USB-Serial-JTAG port (DTR/RTS) and waits for a valid
   simulator /api/status.

It only acts when the run opted in: ARCTIC_SIM_USB_RESET_URL must equal the
simulator URL under test (the bench device-tests workflow sets it). Then
probe() is the single authority on the simulator's state, from the first
check on: HTTP 200 with JSON whose "firmware" is "arctic-simulator" (no
redirects followed) is OK; a connect error or timeout is TRANSPORT, the only
state that can lead to a reset; anything else (a redirect, another status,
a broken or non-JSON body, an unexpected exception) is BAD and fails the run
as before, without touching USB.

The port is the one /dev/serial/by-id entry whose USB serial number is
exactly ARCTIC_SIM_SERIAL_ID; never a ttyACM index (the bench controller is on
the same runner). A port another process holds open is left alone. That
check is advisory: it scans /proc for open file descriptors and then opens
the port with pyserial's exclusive=True, which is an advisory flock(LOCK_EX):
it only stops other openers that also flock the port (pyserial with
exclusive=True, ...). A plain open() (a serial monitor without locking,
esptool, cat) between the scan and our open is neither detected nor blocked.
Don't run a serial monitor or flasher on the simulator while device tests may
run.

Manual use on the runner:  ~/test-venv/bin/python tests/rs485/sim_usb_reset.py
"""

import json
import os
import re
import time
from dataclasses import dataclass
from typing import Callable, List, Optional, Tuple

DEFAULT_SERIAL_ID = "48:CA:43:B6:50:18"
SERIAL_ID_ENV = "ARCTIC_SIM_SERIAL_ID"
ENABLE_ENV = "ARCTIC_SIM_USB_RESET_URL"
BY_ID_DIR = "/dev/serial/by-id"
PROC_DIR = "/proc"

# Probe results
OK = "ok"                # valid arctic-simulator /api/status
TRANSPORT = "transport"  # connect error / timeout: maybe off Wi-Fi
BAD = "bad"              # it answered, but not with a valid simulator status

# The simulator reconnects with backoff capped at 30 s, plus association and
# DHCP; give it this long to recover on its own before resetting it.
GRACE_S = 60.0
# After a reset it boots and rejoins Wi-Fi in ~10 s.
RESET_TIMEOUT_S = 60.0

# usb-<vendor>_<product>_<serial>-if00[-port0]
_BY_ID_SERIAL = re.compile(r"_(?P<serial>[^_]+)-if\d+(?:-port\d+)?$")


class AmbiguousPort(Exception):
    pass


def serial_id() -> str:
    return os.environ.get(SERIAL_ID_ENV) or DEFAULT_SERIAL_ID


def _norm_url(url: str) -> str:
    return (url or "").strip().rstrip("/").lower()


def enabled(sim_url: str) -> bool:
    """True only if this run opted in to resetting *this* simulator."""
    want = _norm_url(os.environ.get(ENABLE_ENV, ""))
    return bool(want) and want == _norm_url(sim_url)


def find_port(sid: Optional[str] = None, by_id_dir: str = BY_ID_DIR) -> Optional[str]:
    """The by-id path whose USB serial number is exactly `sid`, None if there
    is none; AmbiguousPort if more than one."""
    sid = (sid or serial_id()).upper()
    try:
        names = sorted(os.listdir(by_id_dir))
    except OSError:
        return None
    matches = [n for n in names
               if (m := _BY_ID_SERIAL.search(n)) and m.group("serial").upper() == sid]
    if len(matches) > 1:
        raise AmbiguousPort(f"{len(matches)} ports under {by_id_dir} have serial {sid}: "
                            + ", ".join(matches))
    return os.path.join(by_id_dir, matches[0]) if matches else None


def port_holders(port: str, proc_dir: str = PROC_DIR) -> List[int]:
    """PIDs (other than ours) with the port's device open."""
    dev = os.path.realpath(port)
    me = os.getpid()
    pids = []
    try:
        entries = os.listdir(proc_dir)
    except OSError:
        return pids
    for entry in entries:
        if not entry.isdigit() or int(entry) == me:
            continue
        fd_dir = os.path.join(proc_dir, entry, "fd")
        try:
            fds = os.listdir(fd_dir)
        except OSError:  # gone, or another user's process
            continue
        for fd in fds:
            try:
                if os.path.realpath(os.path.join(fd_dir, fd)) == dev:
                    pids.append(int(entry))
                    break
            except OSError:
                continue
    return pids


def reset(port: str) -> None:
    """Hard-reset the ESP32-S3 through its USB-Serial-JTAG DTR/RTS lines into a
    normal (not download-mode) boot. Raises ImportError without pyserial and
    serial.SerialException / OSError if the port can't be opened exclusively."""
    import serial  # pyserial, from tests/requirements.txt

    with serial.Serial(port, 115200, exclusive=True) as s:
        s.dtr = False
        s.rts = True
        # Hold the chip in reset long enough to register (a hardware pulse,
        # not a wait for a condition).
        time.sleep(0.2)
        s.rts = False


def try_reset(by_id_dir: str = BY_ID_DIR, proc_dir: str = PROC_DIR,
              reset_fn: Callable[[str], None] = None) -> Tuple[str, str]:
    """("reset", port) or (problem, explanation). Never raises."""
    reset_fn = reset_fn or reset
    sid = serial_id()
    try:
        port = find_port(sid, by_id_dir)
    except AmbiguousPort as e:
        return "ambiguous", f"{e}; not resetting"
    if not port:
        return "absent", f"no USB serial port with serial {sid} under {by_id_dir}; not resetting"
    holders = port_holders(port, proc_dir)
    if holders:
        return "busy", (f"{port} is open by PID {', '.join(map(str, holders))} "
                        "(a serial monitor or flasher?); not resetting")
    try:
        reset_fn(port)
    except ImportError:
        return "no-pyserial", "pyserial is not installed; not resetting"
    except Exception as e:  # SerialException (busy, permission denied), OSError
        return "error", f"USB reset via {port} failed: {e}"
    return "reset", port


def _open(url: str, timeout: float):
    """One GET that returns as soon as the status line and headers are in:
    no redirects (not even prepared: requests reads a redirect's body even
    with allow_redirects=False), no retries, body not read."""
    import urllib3  # requests' own HTTP layer

    return urllib3.PoolManager().request(
        "GET", url, timeout=urllib3.Timeout(connect=timeout, read=timeout),
        redirect=False, retries=False, preload_content=False)


def probe(sim_url: str, timeout: float = 3.0) -> str:
    """OK, TRANSPORT or BAD for one GET /api/status (no retries, no
    redirects). Never raises.

    Only a failure before the response headers arrive (connect error, connect
    or header timeout, connection dropped before a response) is TRANSPORT. The
    body is read only after the status is checked, so a server that sends
    headers (any status, a redirect included) and then stalls or cuts the body
    is BAD: something answered, so a reset is not the fix."""
    import urllib3.exceptions as ue

    try:
        r = _open(f"{sim_url.rstrip('/')}/api/status", timeout)
    except (ue.NewConnectionError, ue.TimeoutError, ue.ProtocolError):
        return TRANSPORT
    except Exception:  # bad URL, ...
        return BAD
    try:
        if r.status != 200:
            return BAD
        body = json.loads(r.read())  # stalled, cut, not JSON -> BAD
        ok = isinstance(body, dict) and body.get("firmware") == "arctic-simulator"
    except Exception:
        return BAD
    finally:
        try:
            r.close()  # drop the connection; never drain a stalled body
        except Exception:
            pass
    return OK if ok else BAD


@dataclass
class Outcome:
    reachable: bool
    note: Optional[str] = None  # for the run summary / ::warning, if anything happened


def ensure_reachable(sim_url: str,
                     poll: Callable[[Callable[[], Optional[str]], float], Optional[str]],
                     probe_fn: Callable[[str], str] = None,
                     try_reset_fn: Callable[[], Tuple[str, str]] = None,
                     clock: Callable[[], float] = time.monotonic,
                     grace_s: float = GRACE_S,
                     reset_timeout_s: float = RESET_TIMEOUT_S) -> Outcome:
    """The opted-in reachability check; its first probe is the initial check.

    poll(fn, timeout) calls fn until it returns a truthy value and returns that
    value, or returns None at the timeout (the conftest's wait_until)."""
    probe_fn = probe_fn or probe
    try_reset_fn = try_reset_fn or try_reset

    def settled() -> Optional[str]:
        s = probe_fn(sim_url)
        return None if s == TRANSPORT else s

    first = probe_fn(sim_url)
    if first == OK:
        return Outcome(True)
    if first == BAD:
        return Outcome(False, f"Simulator at {sim_url} answered without a valid "
                              "arctic-simulator /api/status; not resetting it")
    if not enabled(sim_url):
        return Outcome(False)  # not the bench (or not opted in): fail as before

    start = clock()
    state = poll(settled, grace_s)
    if state == OK:
        return Outcome(True, f"Simulator at {sim_url} was unreachable and recovered on "
                             f"its own after {clock() - start:.0f} s (no reset).")
    if state == BAD:
        return Outcome(False, f"Simulator at {sim_url} came back without a valid "
                              "arctic-simulator /api/status; not resetting it")

    status, detail = try_reset_fn()
    if status != "reset":
        return Outcome(False, f"Simulator at {sim_url} unreachable for {grace_s:.0f} s; "
                              f"{detail}")
    start = clock()
    state = poll(settled, reset_timeout_s)
    if state == OK:
        return Outcome(True, f"Simulator at {sim_url} was unreachable for {grace_s:.0f} s; "
                             f"a USB reset via {detail} brought it back after "
                             f"{clock() - start:.0f} s. Check its Wi-Fi "
                             "(/api/status wifi) if this recurs.")
    return Outcome(False, f"Simulator at {sim_url} still "
                          f"{'invalid' if state == BAD else 'unreachable'} "
                          f"{reset_timeout_s:.0f} s after a USB reset via {detail}")


if __name__ == "__main__":
    status, detail = try_reset()
    if status != "reset":
        raise SystemExit(detail)
    print(f"Reset {detail}")
