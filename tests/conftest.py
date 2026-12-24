"""Hooks shared by every test suite under tests/.

Suites with their own pytest.ini (tests/device) are their own rootdir and do
not load this file; their conftest imports tls_handshake_retry itself.
"""

import tls_handshake_retry  # patches requests/urllib3 on import


def pytest_terminal_summary(terminalreporter):
    tls_handshake_retry.terminal_summary(terminalreporter)
