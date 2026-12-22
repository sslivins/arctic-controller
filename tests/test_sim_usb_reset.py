"""Host-side tests for the bench simulator's USB reset (tests/rs485/sim_usb_reset.py).

The rs485 conftest resets an unreachable simulator over USB before failing the
run. It must find the port by serial number, do nothing off the bench, and
leave the chip in a normal boot (RTS released, DTR low).
"""

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent / "rs485"))
import sim_usb_reset  # noqa: E402

pytestmark = pytest.mark.hostside

SIM = "usb-Espressif_USB_JTAG_serial_debug_unit_48:CA:43:B6:50:18-if00"
CTRL = "usb-Espressif_USB_JTAG_serial_debug_unit_30:ED:A0:E2:ED:B3-if00"


def test_find_port_matches_the_simulator_by_serial(tmp_path, monkeypatch):
    monkeypatch.delenv(sim_usb_reset.SERIAL_ID_ENV, raising=False)
    for name in (CTRL, SIM):
        (tmp_path / name).touch()
    assert sim_usb_reset.find_port(by_id_dir=str(tmp_path)) == str(tmp_path / SIM)


def test_find_port_serial_is_configurable(tmp_path, monkeypatch):
    for name in (CTRL, SIM):
        (tmp_path / name).touch()
    monkeypatch.setenv(sim_usb_reset.SERIAL_ID_ENV, "30:ED:A0:E2:ED:B3")
    assert sim_usb_reset.find_port(by_id_dir=str(tmp_path)) == str(tmp_path / CTRL)


def test_find_port_is_none_off_the_bench(tmp_path, monkeypatch):
    monkeypatch.delenv(sim_usb_reset.SERIAL_ID_ENV, raising=False)
    (tmp_path / CTRL).touch()
    assert sim_usb_reset.find_port(by_id_dir=str(tmp_path)) is None
    assert sim_usb_reset.find_port(by_id_dir=str(tmp_path / "missing")) is None


def test_reset_pulses_rts_with_dtr_low(monkeypatch):
    events = []

    class FakeSerial:
        def __init__(self, port, baud):
            events.append(("open", port, baud))

        def __setattr__(self, name, value):
            events.append((name, value))

        def __enter__(self):
            return self

        def __exit__(self, *exc):
            events.append(("close",))

    fake = type(sys)("serial")
    fake.Serial = FakeSerial
    monkeypatch.setitem(sys.modules, "serial", fake)
    monkeypatch.setattr(sim_usb_reset.time, "sleep", lambda s: events.append(("hold", s)))

    sim_usb_reset.reset("/dev/serial/by-id/x")

    assert events == [("open", "/dev/serial/by-id/x", 115200),
                      ("dtr", False), ("rts", True), ("hold", 0.2),
                      ("rts", False), ("close",)]
