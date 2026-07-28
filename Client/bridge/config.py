"""Configuration for the Ditto web bridge.

This process is the LAN facing half. It must run NON elevated, because the Ditto side may be
running elevated so that pasting into elevated windows works. Keeping the network listener out
of that process is deliberate.
"""

from pathlib import Path

# The address this bridge listens on for the LAN. 0.0.0.0 is correct here, since access is
# controlled by the allowlist below rather than by the bind address.
BRIDGE_HOST = "0.0.0.0"
BRIDGE_PORT = 8443

# The loopback surface exposed by the modified Ditto. See WebBridge.cpp in the fork.
DITTO_BASE_URL = "http://127.0.0.1:24443"

# Certificates. These live outside any served directory on purpose.
CERT_DIR = Path(r"D:\My OpenSource\Ditto\cert")
CERT_FILE = CERT_DIR / "192.168.50.10+3.pem"
KEY_FILE = CERT_DIR / "192.168.50.10+3-key.pem"

# Exact addresses permitted to reach this bridge. 192.168.50.10 is this host, included so the
# machine can test itself over the LAN address rather than only over loopback.
ALLOWED_ADDRESSES = {
    "192.168.50.10",
    "127.0.0.1",
    "::1",
}

# Inclusive address ranges, checked when an address is not in ALLOWED_ADDRESSES. 192.168.50.11
# through .19 are the user's own devices. Expressed as a range rather than CIDR because .11 to
# .19 is not a clean prefix, and widening it to a /24 would admit the whole subnet.
ALLOWED_RANGES = [
    ("192.168.50.11", "192.168.50.19"),
]

# Seconds to wait on the Ditto loopback surface before giving up. Ditto is local, so anything
# slow means it is wedged rather than busy.
UPSTREAM_TIMEOUT = 5.0

# Refuse absurd clip payloads outright rather than passing them to Ditto.
MAX_CLIP_BYTES = 1_000_000

# Default and ceiling for how many clips a list request may return.
DEFAULT_CLIP_LIMIT = 50
MAX_CLIP_LIMIT = 500
