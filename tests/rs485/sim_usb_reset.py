"""USB reset of the bench arctic-simulator (ESP32-S3) from the CI runner.

The simulator sits on the runner's USB (ghr-mi). If it drops off Wi-Fi, the
RS-485 suite can't reach it and would run 0 tests; a DTR/RTS reset over the
USB-Serial-JTAG port reboots it and it rejoins. The rs485 conftest tries this
once per session before giving up, and annotates the run when it helped.

The port is found by the chip's USB serial number (its MAC), never by ttyACM
index: the bench controller is on the same runner.

Manual use on the runner:  ~/test-venv/bin/python tests/rs485/sim_usb_reset.py
"""

import glob
import os
import time
from typing import Optional

DEFAULT_SERIAL_ID = "48:CA:43:B6:50:18"
SERIAL_ID_ENV = "ARCTIC_SIM_SERIAL_ID"
BY_ID_DIR = "/dev/serial/by-id"


def serial_id() -> str:
    return os.environ.get(SERIAL_ID_ENV) or DEFAULT_SERIAL_ID


def find_port(sid: Optional[str] = None, by_id_dir: str = BY_ID_DIR) -> Optional[str]:
    """by-id path of the simulator's USB serial port, or None if it isn't attached
    (any run off the bench runner)."""
    sid = sid or serial_id()
    matches = sorted(glob.glob(os.path.join(glob.escape(by_id_dir), f"*{sid}*")))
    return matches[0] if matches else None


def reset(port: str) -> None:
    """Hard-reset the ESP32-S3 through its USB-Serial-JTAG DTR/RTS lines into a
    normal (not download-mode) boot. Raises if the port can't be opened."""
    import serial  # pyserial, from tests/requirements.txt

    with serial.Serial(port, 115200) as s:
        s.dtr = False
        s.rts = True
        # Hold the chip in reset long enough to register (a hardware pulse,
        # not a wait for a condition).
        time.sleep(0.2)
        s.rts = False


if __name__ == "__main__":
    p = find_port()
    if not p:
        raise SystemExit(f"No serial port matching {serial_id()} under {BY_ID_DIR}")
    reset(p)
    print(f"Reset {p}")
