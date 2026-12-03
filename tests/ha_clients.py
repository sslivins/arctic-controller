"""Keep the controller's paired integration clients across a test.

Pairing tests need an empty client table (slot limits, the default
"Home Assistant" client, exact client lists), but a shared controller may
already have clients paired, for example the Home Assistant E2E suite's.
Their tokens are stored hashed and cannot be issued again through the API, so
the test firmware keeps a copy of the table: save, wipe, run the test, then
put the copy back with the original tokens.
"""

from contextlib import contextmanager

import pytest
import requests


def _clients_hook(session: requests.Session, base_url: str, action: str) -> requests.Response:
    return session.post(f"{base_url}/api/test/ha-clients", params={"action": action}, timeout=10)


@contextmanager
def empty_client_table(session: requests.Session, base_url: str):
    """Run the body with no paired clients, then restore the ones found."""
    saved = _clients_hook(session, base_url, "save")
    if saved.status_code == 404:
        pytest.skip("Device firmware does not expose test instrumentation")
    saved.raise_for_status()
    try:
        session.delete(f"{base_url}/api/test/ha-token", timeout=10).raise_for_status()
        yield
    finally:
        _clients_hook(session, base_url, "restore").raise_for_status()
