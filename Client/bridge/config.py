"""Configuration for the Ditto web bridge.

This process is the LAN facing half. It must run NON elevated, because the Ditto side may be
running elevated so that pasting into elevated windows works. Keeping the network listener out
of that process is deliberate.
"""

from pathlib import Path

# Under pythonw.exe there is no console, so stdout and stderr go nowhere. Without a file the
# bridge would fail silently at logon with nothing to diagnose from. Rotated so it cannot grow
# without bound on a machine that starts it every day.
LOG_FILE = Path(__file__).resolve().parent / "bridge.log"
LOG_MAX_BYTES = 1_000_000
LOG_BACKUPS = 3

# The address this bridge listens on for the LAN. 0.0.0.0 is correct here, since access is
# controlled by the allowlist below rather than by the bind address.
BRIDGE_HOST = "0.0.0.0"
BRIDGE_PORT = 8443

# The loopback surface exposed by the modified Ditto. See WebBridge.cpp in the fork.
DITTO_BASE_URL = "http://127.0.0.1:24443"

# The static export produced by `npm run build` in Client\webapp. Serving the page from this same
# process is what makes the API same origin, which in turn means the page inherits the TLS the
# clipboard API requires. If this directory is missing the bridge still runs, API only.
WEB_DIR = Path(__file__).resolve().parent.parent / "webapp" / "out"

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

# DEVELOPMENT ONLY. Once the web app ships as a static export served by this same process, the
# page and the API share an origin and CORS is not involved at all. These entries exist so the
# Next dev server on port 3000 can be opened from the phone while the UI is being built.
#
# Set ENABLE_DEV_CORS to False for the deployed setup. The IP allowlist above is the real access
# control either way. CORS only tells a browser what it is permitted to do, it stops nothing.
ENABLE_DEV_CORS = True
DEV_CORS_ORIGINS = [
    "http://192.168.50.10:3000",
    "http://localhost:3000",
    "http://127.0.0.1:3000",
]

# Seconds to wait on the Ditto loopback surface before giving up. Ditto is local, so anything
# slow means it is wedged rather than busy.
UPSTREAM_TIMEOUT = 5.0

# Refuse absurd clip payloads outright rather than passing them to Ditto.
MAX_CLIP_BYTES = 1_000_000

# Images are a different order of magnitude. The largest PNG measured in this database is about
# 12 MB, so 64 MB leaves generous headroom while still refusing anything absurd.
MAX_IMAGE_BYTES = 64 * 1024 * 1024

# Decoding a large PNG and converting it to a DIB takes noticeably longer than a text insert.
IMAGE_TIMEOUT = 30.0

# The push stream at /api/events. Ditto has no change notification on its loopback surface, so the bridge asks it for the newest clip at this interval and pushes to subscribers when it changes. Only runs while at least one client is subscribed.
EVENT_POLL_SECONDS = 0.5

# Seconds of silence before the stream sends a comment line, so a client can tell a quiet clipboard from a dead connection.
EVENT_KEEPALIVE_SECONDS = 15.0

# An open event stream never finishes on its own, so without a limit uvicorn would wait on it forever at shutdown.
SHUTDOWN_GRACE_SECONDS = 3

# Default and ceiling for how many clips a list request may return.
DEFAULT_CLIP_LIMIT = 50
MAX_CLIP_LIMIT = 500
