from pathlib import Path

import pytest

pytestmark = pytest.mark.hostside


FLASH_SIZE = 16 * 1024 * 1024


def _parse_size(value: str) -> int:
    value = value.strip()
    suffixes = {"K": 1024, "M": 1024 * 1024}
    if value[-1:].upper() in suffixes:
        return int(value[:-1], 0) * suffixes[value[-1].upper()]
    return int(value, 0)


def test_partition_layout_is_non_overlapping_and_leaves_reserve():
    path = Path(__file__).parents[1] / "partitions.csv"
    partitions = []
    for raw_line in path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        name, part_type, subtype, offset, size, *_ = [
            field.strip() for field in line.split(",")
        ]
        partitions.append(
            {
                "name": name,
                "type": part_type,
                "subtype": subtype,
                "offset": _parse_size(offset),
                "size": _parse_size(size),
            }
        )

    for previous, current in zip(partitions, partitions[1:]):
        assert previous["offset"] + previous["size"] <= current["offset"]

    by_name = {partition["name"]: partition for partition in partitions}
    assert by_name["nvs"]["size"] == 256 * 1024
    assert by_name["ota_0"]["size"] == 4 * 1024 * 1024
    assert by_name["ota_1"]["size"] == 4 * 1024 * 1024
    # Everything up to history keeps its historical offset, so a unit
    # migrated over USB keeps its app slots, NVS, coredump and debug log.
    assert by_name["otadata"]["offset"] == 0x49000
    assert by_name["ota_0"]["offset"] == 0x50000
    assert by_name["ota_1"]["offset"] == 0x450000
    assert by_name["coredump"]["offset"] == 0x850000
    assert by_name["dbglog"]["offset"] == 0x890000
    assert by_name["history"]["offset"] == 0x910000
    # 3.17 (#429): the old 2 MiB history and the "reserved" scratch space
    # are one history partition (telemetry + fault captures) to the end of
    # flash. The firmware still runs on the old table (2 MiB geometry).
    assert by_name["history"]["size"] == 0x6F0000
    assert "reserved" not in by_name

    # Everything must fit within the flash device.
    used_end = max(p["offset"] + p["size"] for p in partitions)
    assert used_end <= FLASH_SIZE
    assert by_name["history"]["offset"] + by_name["history"]["size"] == FLASH_SIZE
