"""Guard the opaque-Macon boundary in the controller (main/).

The controller must carry ZERO Tuya/Macon protocol knowledge: no register-map
header, no REG_* register symbols, no OEM fault-code string literals, no wire
register numbers, and no raw-register/frame plumbing. All of that lives behind
the arctic-macon library's typed/opaque APIs — including the passive listener,
the active bus-master engine, and the observed-window catalog (#123).

Scope of the gate is the controller sources under ``main/`` only, excluding:
  * ``tests/test_advanced_params.cpp`` — host-test code that asserts the
    library's id<->wire mapping and so has to name the raw metadata.

Advanced (AP) parameters are read and written by AP number through the
library's address-free APIs (readAdvancedParam / writeAdvancedParam with an
opaque AdvWritePlan); the controller never names a register address for them.

Note: ``main/tuya/`` (the RS485 transport + master/listener shims) is now IN
scope — after #123 relocated all frame/register/window decoding into the
library, those files are pure platform glue and carry no wire knowledge.
"""

import re
import sys
from pathlib import Path

import pytest

pytestmark = pytest.mark.hostside

ROOT = Path(__file__).resolve().parents[2]
MAIN = ROOT / "main"
THIS_FILE = Path(__file__).resolve()

SOURCE_SUFFIXES = {".cpp", ".h", ".hpp", ".c", ".cc"}

# Directories (relative to main/) that are out of scope for the gate.
EXCLUDED_DIR_PARTS = set()
# Individual files (relative to main/) that are out of scope for the gate.
# tests/test_advanced_params.cpp asserts the library's id<->wire mapping, which
# it cannot do without naming the raw metadata. It is host-test code and is
# never shipped.
EXCLUDED_FILES = {
    "test_advanced_params.cpp",
    # Host fixture (#429): feeds the unit's two read windows, as the master
    # polls them, through a real MaconImage, so it has to name the windows.
    "test_telemetry_feed.cpp",
}
# Generated font / image blobs — huge and never contain protocol knowledge.
EXCLUDED_DIR_PARTS |= {"fonts"}

# The register-map header must never be included by the controller.
FORBIDDEN_INCLUDE = re.compile(r'#\s*include\s*[<"]\s*macon_registers\.h\s*[>"]')

# Macon register-name symbols (REG_FAULT, REG_TEMP_OUTLET, ...). The word
# boundary keeps this from matching MACON_FAULT_REGS / *_REGS_COUNT etc.
FORBIDDEN_REG_SYMBOL = re.compile(r"\bREG_[A-Z][A-Z0-9_]*")

# OEM fault-code string literals as shown on the mainboard LCD (P02, E19, r06,
# PC, ...). These are library-owned; the controller must reference codes only as
# opaque runtime strings, never bake them in.
FORBIDDEN_CODE_LITERAL = re.compile(r'"(?:[PE]\d{2}|r\d{2}|PC)"')

# Macon wire register NUMBERS named in code/comments/strings (reg2003, reg 2094,
# register 2096, regs 2000, ...). The controller must describe values
# semantically and never reference a wire register address. The 2000/2100
# ranges are the Macon holding/telemetry windows.
FORBIDDEN_REG_NUMBER = re.compile(r"(?i)reg(?:ister)?s?\s*2[01]\d\d")

# Any #include "name" / <name>; group 1 is the raw included path.
INCLUDE_RE = re.compile(r'#\s*include\s*[<"]\s*([A-Za-z0-9_./]+)\s*[>"]')

# Advanced-parameter wire/register metadata that must stay behind the library's
# opaque option-id API (#118). In-scope consumers (api_server.cpp,
# heatpump_params_screen.cpp, web/index.html handling) must consume stable option
# ids + semantic accessors, never the raw AdvancedParam.reg register address, the
# AdvEnumOption.wire RS485 code, the enum_vals/enum_count arrays, or the
# ADV_REG_UNKNOWN sentinel.
FORBIDDEN_ADV_WIRE_META = re.compile(
    r"\benum_vals\b|\benum_count\b|(?:->|\.)wire\b|(?:->|\.)reg\b|\bADV_REG_UNKNOWN\b"
)

# Raw-register/frame plumbing that #123 relocated into the library. The
# controller feeds opaque bytes (feedListenerBytes) or drives the library sink
# (liveIngestSink); it must never name a register base, a per-window register
# feed, or the observed-window recorder — those all imply wire knowledge.
FORBIDDEN_RAW_REGISTER_PLUMBING = re.compile(
    r"\bfeedRegisterWindow\b|\brecordObservedWindow\b|\breg_base\b"
)

# Register-addressed bus IO. Advanced parameters go through the address-free
# readAdvancedParam / writeAdvancedParam(AdvWritePlan) APIs instead.
FORBIDDEN_REGISTER_IO = re.compile(
    r"\breadRegister\b|\bwriteRegister\b|\bwrite_register\b"
)
# The one sanctioned register-addressed write path: the admin, allowlisted
# PUT /api/heatpump/raw-write (#433, the HP2 lockout runbook). The address is
# user-supplied and validated against a 4-entry allowlist in raw_write_diag.h;
# the controller still carries no register map and names no register (#121,
# #124). Each entry is (file, enclosing function, exact text): the text must
# appear exactly once in the file, inside that function, so the exemption
# cannot widen to another call site, another function or another file.
SANCTIONED_REGISTER_IO = (
    # The handler's one call into the bus task.
    ("main/api_server.cpp", "heatpump_raw_write_handler",
     "macon_master::write_register(addr, value, &p->window_ok_at_write)"),
    # The bus-task wrapper: its definition and its one call into the library.
    ("main/tuya/macon_master.cpp", "write_register",
     "arctic::MaconResult write_register(uint16_t addr, uint8_t value, uint32_t *window_ok_at_write)"),
    ("main/tuya/macon_master.cpp", "write_register",
     "s_master->write_register(addr, value)"),
    # Its declaration.
    ("main/tuya/macon_master_iface.h", None,
     "arctic::MaconResult write_register(uint16_t addr, uint8_t value, uint32_t* window_ok_at_write);"),
)

# The arctic-macon library's public headers.
MACON_INCLUDE = ROOT / "components" / "arctic-macon" / "include"


def _controller_sources():
    for path in MAIN.rglob("*"):
        if not path.is_file() or path.suffix.lower() not in SOURCE_SUFFIXES:
            continue
        if path.resolve() == THIS_FILE:
            continue
        rel_parts = path.relative_to(MAIN).parts
        if any(part in EXCLUDED_DIR_PARTS for part in rel_parts):
            continue
        if path.name in EXCLUDED_FILES:
            continue
        yield path


def _line_has(violation, needle):
    path, line, _ = violation.split(":", 2)
    return needle in (ROOT / path).read_text(encoding="utf-8").splitlines()[int(line) - 1]


def _scan(pattern):
    violations = []
    for path in _controller_sources():
        text = path.read_text(encoding="utf-8", errors="replace")
        for m in pattern.finditer(text):
            line = text.count("\n", 0, m.start()) + 1
            violations.append(f"{path.relative_to(ROOT)}:{line}: {m.group(0)}")
    return violations


def test_controller_does_not_include_register_map():
    violations = _scan(FORBIDDEN_INCLUDE)
    assert not violations, (
        "main/ must not include the Macon register-map header:\n"
        + "\n".join(violations)
    )


def test_controller_has_no_register_symbols():
    violations = _scan(FORBIDDEN_REG_SYMBOL)
    assert not violations, (
        "main/ must not reference REG_* register symbols (protocol leak):\n"
        + "\n".join(violations)
    )


def test_controller_has_no_oem_fault_code_literals():
    violations = _scan(FORBIDDEN_CODE_LITERAL)
    assert not violations, (
        "main/ must not hardcode OEM fault-code string literals (protocol leak):\n"
        + "\n".join(violations)
    )


def test_controller_has_no_register_number_references():
    violations = _scan(FORBIDDEN_REG_NUMBER)
    assert not violations, (
        "main/ must not reference Macon wire register numbers in code, comments,\n"
        "or strings (protocol leak) — describe the value semantically instead:\n"
        + "\n".join(violations)
    )


def test_controller_has_no_advanced_param_wire_metadata():
    violations = _scan(FORBIDDEN_ADV_WIRE_META)
    assert not violations, (
        "main/ must not read advanced-parameter wire/register metadata "
        "(AdvancedParam.reg, AdvEnumOption.wire, enum_vals/enum_count, "
        "ADV_REG_UNKNOWN). Consume the opaque option-id API "
        "(advanced_enum_option_index_for_wire / advanced_param_write_option) and "
        "semantic accessors (advanced_param_reg_known) instead (#118):\n"
        + "\n".join(violations)
    )


def _function_span(lines, name):
    """(first, last) 1-based line numbers of the top-level C++ function `name`:
    its definition line (column 0, `name(` on it, not a declaration) through
    the closing brace at column 0."""
    def_re = re.compile(r"^[A-Za-z].*\b" + re.escape(name) + r"\s*\(")
    starts = [i for i, ln in enumerate(lines)
              if def_re.match(ln) and not ln.rstrip().endswith(";")]
    assert len(starts) == 1, f"expected one definition of {name}(), found {len(starts)}"
    for j in range(starts[0] + 1, len(lines)):
        if lines[j].startswith("}"):
            return starts[0] + 1, j + 1
    raise AssertionError(f"no closing brace for {name}()")


def _sanctioned_spans():
    """{file: [(start, end)]} character spans exempted from the register-IO
    gate: exactly the sanctioned text, not the rest of its line."""
    allowed = {}
    for rel, func, text in SANCTIONED_REGISTER_IO:
        src = (ROOT / rel).read_text(encoding="utf-8", errors="replace")
        count = src.count(text)
        assert count == 1, (
            f"sanctioned register write {text!r} must appear exactly once in {rel}, "
            f"found {count}")
        start = src.index(text)
        if func is not None:
            first, last = _function_span(src.splitlines(), func)
            line = src.count("\n", 0, start) + 1
            assert first <= line <= last, (
                f"sanctioned register write in {rel} moved out of {func}()")
        allowed.setdefault(rel, []).append((start, start + len(text)))
    return allowed


def _register_io_violations():
    allowed = _sanctioned_spans()
    out = []
    for path in _controller_sources():
        rel = path.relative_to(ROOT).as_posix()
        text = path.read_text(encoding="utf-8", errors="replace")
        for m in FORBIDDEN_REGISTER_IO.finditer(text):
            if any(s <= m.start() and m.end() <= e for s, e in allowed.get(rel, [])):
                continue
            line = text.count("\n", 0, m.start()) + 1
            out.append(f"{rel}:{line}: {m.group(0)}")
    return out


def test_controller_has_no_register_addressed_io():
    violations = _register_io_violations()
    assert not violations, (
        "main/ must not read or write the bus by register address "
        "(readRegister / writeRegister / write_register). Use "
        "readAdvancedParam / writeAdvancedParam with an AdvWritePlan. The only "
        "exemption is the admin raw-write path in SANCTIONED_REGISTER_IO:\n"
        + "\n".join(violations)
    )


def test_register_io_exemption_cannot_widen(tmp_path, monkeypatch):
    """A second write_register call, even in an exempt file or function, must
    still fail the gate; so must the sanctioned call moved to another function."""
    real_root = ROOT
    for rel in {r for r, _, _ in SANCTIONED_REGISTER_IO} | {"main/heatpump_controller.cpp"}:
        dst = tmp_path / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_text((real_root / rel).read_text(encoding="utf-8"), encoding="utf-8")
    monkeypatch.setattr(sys.modules[__name__], "ROOT", tmp_path)
    monkeypatch.setattr(sys.modules[__name__], "MAIN", tmp_path / "main")
    assert _register_io_violations() == []  # the copied tree is clean

    # 1. A second call inside the exempt handler.
    api = tmp_path / "main/api_server.cpp"
    orig = api.read_text(encoding="utf-8")
    call = "macon_master::write_register(addr, value, &p->window_ok_at_write)"
    api.write_text(orig.replace(call, call + "; macon_master::write_register(1, 2, nullptr)"),
                   encoding="utf-8")
    assert _register_io_violations()

    # 2. A duplicate of the exact sanctioned text elsewhere in the same file.
    api.write_text(orig + "\nstatic void other() { " + call + "; }\n", encoding="utf-8")
    with pytest.raises(AssertionError, match="exactly once"):
        _register_io_violations()

    # 3. The sanctioned call moved out of its function.
    api.write_text(orig.replace("heatpump_raw_write_handler(httpd_req_t* req)\n{",
                                "heatpump_raw_write_handler(httpd_req_t* req)\n{\n}\n"
                                "static esp_err_t moved(httpd_req_t* req)\n{", 1),
                   encoding="utf-8")
    with pytest.raises(AssertionError, match="moved out of"):
        _register_io_violations()
    api.write_text(orig, encoding="utf-8")

    # 4. Any other file.
    hc = tmp_path / "main/heatpump_controller.cpp"
    hc.write_text(hc.read_text(encoding="utf-8") + "\n// writeRegister(1, 2);\n", encoding="utf-8")
    assert _register_io_violations()


def test_controller_has_no_raw_register_plumbing():
    violations = _scan(FORBIDDEN_RAW_REGISTER_PLUMBING)
    assert not violations, (
        "main/ must not carry raw-register/frame plumbing (feedRegisterWindow, "
        "recordObservedWindow, reg_base). Feed opaque bytes via "
        "feedListenerBytes() or drive the library sink via liveIngestSink(); the "
        "arctic-macon library owns all register/window decoding (#123):\n"
        + "\n".join(violations)
    )


def _headers_included_by_main():
    """Header basenames directly #included by in-scope controller sources."""
    names = set()
    for path in _controller_sources():
        text = path.read_text(encoding="utf-8", errors="replace")
        for m in INCLUDE_RE.finditer(text):
            names.add(Path(m.group(1)).name)
    return names


def _header_pulls_register_map(header, seen):
    """True if `header` includes macon_registers.h, directly or transitively
    through other arctic-macon public headers."""
    if header in seen or not header.is_file():
        return False
    seen.add(header)
    text = header.read_text(encoding="utf-8", errors="replace")
    if FORBIDDEN_INCLUDE.search(text):
        return True
    for m in INCLUDE_RE.finditer(text):
        nxt = MACON_INCLUDE / Path(m.group(1)).name
        if _header_pulls_register_map(nxt, seen):
            return True
    return False


def test_main_facing_macon_headers_do_not_pull_register_map():
    """A `main/` source that never directly includes macon_registers.h can still
    compile it in transitively through a public library header (e.g. an image or
    state header). Close that compile-boundary hole too."""
    violations = []
    for name in sorted(_headers_included_by_main()):
        if name == "macon_registers.h":
            continue  # a direct include is covered by the dedicated test
        header = MACON_INCLUDE / name
        if header.is_file() and _header_pulls_register_map(header, set()):
            violations.append(name)
    assert not violations, (
        "main/ transitively compiles the Macon register map through these "
        "public headers — remove the macon_registers.h dependency from them:\n"
        + "\n".join(violations)
    )
