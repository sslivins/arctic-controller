"""
Host-side checks for the boot evidence contract (#459): no device needed.

  - the documented platform.bootloader shapes, including the partial matrix
    (a valid image where a hashing step failed is never "ok");
  - docs/openapi.yaml documents the shapes the firmware emits.

The device run of the same checker is tests/api/test_boot_evidence_api.py.
"""

import importlib.util
from pathlib import Path

import pytest

pytestmark = pytest.mark.hostside

ROOT = Path(__file__).resolve().parents[2]
_spec = importlib.util.spec_from_file_location(
    "boot_evidence_api_checks", Path(__file__).with_name("test_boot_evidence_api.py"))
api = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(api)

SHA_A = "a" * 64
SHA_B = "b" * 64


def _ok(**kw):
    bl = {"offset": 0x2000, "status": "ok", "sha256": SHA_A, "sha256_verified": True,
          "code_sha256": SHA_B, "image_len": 25000}
    bl.update(kw)
    return bl


def _partial(error, verified, code):
    return _ok(status="partial", error=error, sha256_verified=verified, code_sha256=code)


def test_known_good_shape_passes():
    api.check_bootloader(_ok())


@pytest.mark.parametrize("bl", [
    _partial("sha256_mismatch", False, SHA_B),
    _partial("hash_failed", False, None),
    _partial("no_descriptor", True, None),
    _partial("read_failed", False, None),
    _partial("no_memory", False, None),
    _partial("bad_layout", False, None),
])
def test_partial_matrix_is_accepted(bl):
    api.check_bootloader(bl)


@pytest.mark.parametrize("bl", [
    _ok(sha256_verified=False),                    # unverified can't be ok
    _ok(code_sha256=None),                         # missing code hash can't be ok
    _ok(error="hash_failed"),                      # ok carries no error
    _partial("no_descriptor", True, SHA_B),        # complete result labelled partial
    _partial("sha256_mismatch", True, SHA_B),      # mismatch but verified
    _partial("bogus", False, None),                # undocumented problem
    _ok(status="unknown"),                         # unknown with a stale hash
])
def test_inconsistent_shapes_are_rejected(bl):
    with pytest.raises(AssertionError):
        api.check_bootloader(bl)


def test_unknown_shape():
    api.check_bootloader({"offset": 0x2000, "status": "unknown", "sha256": None,
                          "sha256_verified": False, "code_sha256": None,
                          "error": "ESP_ERR_IMAGE_INVALID"})


def test_spec_documents_the_shapes():
    api.test_spec_documents_the_endpoint()
    import yaml

    spec = yaml.safe_load((ROOT / "docs" / "openapi.yaml").read_text(encoding="utf-8"))
    schema = spec["paths"]["/api/boot-evidence"]["get"]["responses"]["200"]["content"][
        "application/json"]["schema"]
    bl = schema["properties"]["platform"]["properties"]["bootloader"]["properties"]
    assert set(bl["status"]["enum"]) == {"ok", "partial", "unknown"}
    assert set(bl["error"]["description"].split("`")[1::2]) >= (
        api.BOOTLOADER_PROBLEMS - {"not_run", "incomplete"})
