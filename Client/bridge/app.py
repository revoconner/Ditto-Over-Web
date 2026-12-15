"""LAN facing bridge between the phone and the modified Ditto.

Terminates TLS, enforces a client allowlist, and proxies to Ditto's loopback surface. It holds no
clipboard logic of its own, deliberately: Ditto owns every write, and this process owns the
network boundary.

Run with run.ps1, or directly:
    dwvenv\\Scripts\\python.exe app.py
"""

import asyncio
import ipaddress
import json
import logging
from contextlib import asynccontextmanager
from logging.handlers import RotatingFileHandler

import httpx
import uvicorn
from fastapi import FastAPI, Request, Response
from fastapi.middleware.cors import CORSMiddleware
from fastapi.responses import JSONResponse, StreamingResponse
from fastapi.staticfiles import StaticFiles

import config

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s %(levelname)s %(message)s",
    handlers=[
        # Always log to file. Under pythonw.exe at logon there is no console at all, so this is
        # the only record of a startup failure.
        RotatingFileHandler(
            config.LOG_FILE,
            maxBytes=config.LOG_MAX_BYTES,
            backupCount=config.LOG_BACKUPS,
            encoding="utf-8",
        ),
        logging.StreamHandler(),
    ],
)
log = logging.getLogger("ditto-bridge")

_ranges = [
    (ipaddress.ip_address(low), ipaddress.ip_address(high))
    for low, high in config.ALLOWED_RANGES
]


def is_allowed(client_host):
    """True when the peer address is permitted to use this bridge."""
    if client_host is None:
        return False

    if client_host in config.ALLOWED_ADDRESSES:
        return True

    if not _ranges:
        return False

    try:
        address = ipaddress.ip_address(client_host)
    except ValueError:
        return False

    # Comparison across address families raises, so guard on version before comparing.
    return any(
        low.version == address.version and low <= address <= high
        for low, high in _ranges
    )


class ClipWatcher:
    """Watches Ditto's newest clip and fans changes out to /api/events subscribers.

    A change is a new (id, date) pair at the top of history. The date is part of the key because Ditto's duplicate check can move an existing clip back to the top instead of creating a new id.
    """

    def __init__(self, client):
        self.client = client
        self.subscribers = set()
        self.latest_key = None

    def subscribe(self):
        queue = asyncio.Queue(maxsize=16)
        self.subscribers.add(queue)
        log.info("event subscriber added, %d total", len(self.subscribers))
        return queue

    def unsubscribe(self, queue):
        self.subscribers.discard(queue)
        log.info("event subscriber removed, %d total", len(self.subscribers))

    async def refresh(self):
        """Returns the newest clip, or None when history is empty. Raises when Ditto is unreachable."""
        response = await self.client.get("/api/clips", params={"limit": 1})
        clips = response.json().get("clips") or []
        if not clips:
            return None

        top = clips[0]
        self.latest_key = (top.get("id"), top.get("date"))
        return top

    async def run(self):
        while True:
            await asyncio.sleep(config.EVENT_POLL_SECONDS)

            if not self.subscribers:
                continue

            previous = self.latest_key
            try:
                top = await self.refresh()
            except (httpx.HTTPError, ValueError):
                # Ditto being down is reported by /api/health. Here it just means nothing to push.
                continue

            if top is None or self.latest_key == previous:
                continue

            for queue in list(self.subscribers):
                # A subscriber that stopped reading loses its oldest event rather than blocking the rest.
                if queue.full():
                    queue.get_nowait()
                queue.put_nowait(top)


@asynccontextmanager
async def lifespan(app):
    """Owns the upstream HTTP client and the clip watcher for the life of the process."""
    app.state.client = httpx.AsyncClient(
        base_url=config.DITTO_BASE_URL,
        timeout=config.UPSTREAM_TIMEOUT,
    )
    app.state.watcher = ClipWatcher(app.state.client)
    watcher_task = asyncio.create_task(app.state.watcher.run())
    log.info("bridge starting, upstream %s", config.DITTO_BASE_URL)
    try:
        yield
    finally:
        watcher_task.cancel()
        await app.state.client.aclose()
        log.info("bridge stopped")


app = FastAPI(title="Ditto web bridge", lifespan=lifespan)

# Added before restrict_clients so that the allowlist ends up the OUTERMOST layer. Starlette
# wraps later additions around earlier ones, so registering CORS first means a non allowlisted
# peer is rejected before CORS ever sees it, including on preflight.
if config.ENABLE_DEV_CORS:
    app.add_middleware(
        CORSMiddleware,
        allow_origins=config.DEV_CORS_ORIGINS,
        allow_methods=["GET", "POST", "OPTIONS"],
        allow_headers=["*"],
    )
    log.info("dev CORS enabled for %s", config.DEV_CORS_ORIGINS)


@app.middleware("http")
async def restrict_clients(request: Request, call_next):
    """Rejects non allowlisted peers before any route runs."""
    client_host = request.client.host if request.client else None

    if not is_allowed(client_host):
        log.warning("rejected %s for %s", client_host, request.url.path)
        return JSONResponse({"ok": False, "error": "forbidden"}, status_code=403)

    return await call_next(request)


def upstream_unavailable(detail):
    log.error("upstream unavailable: %s", detail)
    return JSONResponse(
        {"ok": False, "error": "ditto unavailable", "detail": str(detail)},
        status_code=503,
    )


@app.get("/api/health")
async def health(request: Request):
    """Reports bridge liveness, and whether Ditto behind it is actually answering."""
    try:
        response = await request.app.state.client.get("/api/health")
        return {
            "ok": True,
            "bridge": "up",
            "ditto": "up",
            "ditto_status": response.status_code,
        }
    except httpx.HTTPError as exc:
        # The bridge itself is fine, so this is a 200 with a truthful body rather than a 503.
        return {"ok": True, "bridge": "up", "ditto": "down", "detail": str(exc)}


@app.get("/api/events")
async def events(request: Request):
    """Server-sent events. Sends the newest clip on connect, then again whenever it changes.

    Each event is one `data:` line holding the same clip object the list endpoint returns. Sending the current clip on connect lets a client that was asleep or offline catch up by comparing it with the last one it saw.
    """
    watcher = request.app.state.watcher

    def encode(clip):
        return "data: {0}\n\n".format(json.dumps(clip, separators=(",", ":")))

    async def stream():
        queue = watcher.subscribe()
        try:
            try:
                top = await watcher.refresh()
            except (httpx.HTTPError, ValueError):
                top = None

            if top is not None:
                yield encode(top)

            while True:
                try:
                    clip = await asyncio.wait_for(queue.get(), timeout=config.EVENT_KEEPALIVE_SECONDS)
                except asyncio.TimeoutError:
                    yield ": keepalive\n\n"
                    continue

                yield encode(clip)
        finally:
            watcher.unsubscribe(queue)

    return StreamingResponse(
        stream(),
        media_type="text/event-stream",
        headers={"Cache-Control": "no-cache"},
    )


@app.get("/api/clips")
async def list_clips(request: Request, limit: int = config.DEFAULT_CLIP_LIMIT):
    """Recent clips, newest first. Clamped so a client cannot ask Ditto for the whole history."""
    if limit < 1:
        limit = config.DEFAULT_CLIP_LIMIT
    limit = min(limit, config.MAX_CLIP_LIMIT)

    try:
        response = await request.app.state.client.get("/api/clips", params={"limit": limit})
    except httpx.HTTPError as exc:
        return upstream_unavailable(exc)

    return Response(
        content=response.content,
        status_code=response.status_code,
        media_type="application/json",
    )


@app.get("/api/clips/{clip_id}")
async def get_clip(request: Request, clip_id: int):
    """Full text of one clip. The list endpoint returns truncated descriptions, not clip text."""
    try:
        response = await request.app.state.client.get("/api/clips/{0}".format(clip_id))
    except httpx.HTTPError as exc:
        return upstream_unavailable(exc)

    return Response(
        content=response.content,
        status_code=response.status_code,
        media_type="application/json",
    )


@app.get("/api/clips/{clip_id}/image")
async def get_clip_image(request: Request, clip_id: int):
    """PNG for one clip. Ditto stores a PNG next to every CF_DIB, so no conversion is involved."""
    try:
        response = await request.app.state.client.get("/api/clips/{0}/image".format(clip_id))
    except httpx.HTTPError as exc:
        return upstream_unavailable(exc)

    # Pass the upstream content type through, so a 404 stays JSON rather than being mislabelled
    # as a PNG the browser then fails to decode.
    return Response(
        content=response.content,
        status_code=response.status_code,
        media_type=response.headers.get("content-type", "image/png"),
    )


@app.post("/api/clips/image")
async def add_clip_image(request: Request):
    """Pushes a PNG into Ditto. Ditto generates the CF_DIB so it pastes into normal Windows apps."""
    body = await request.body()

    if not body:
        return JSONResponse({"ok": False, "error": "empty body"}, status_code=400)

    if len(body) > config.MAX_IMAGE_BYTES:
        return JSONResponse({"ok": False, "error": "image too large"}, status_code=413)

    try:
        response = await request.app.state.client.post(
            "/api/clips/image",
            content=body,
            headers={"Content-Type": "image/png"},
            # Decoding and DIB conversion of a large screenshot takes noticeably longer than a
            # text insert, so the usual short upstream timeout is not appropriate here.
            timeout=config.IMAGE_TIMEOUT,
        )
    except httpx.HTTPError as exc:
        return upstream_unavailable(exc)

    return Response(
        content=response.content,
        status_code=response.status_code,
        media_type="application/json",
    )


@app.post("/api/clips")
async def add_clip(request: Request):
    """Pushes text into Ditto. The body is the clip text as UTF-8, matching the Ditto surface."""
    body = await request.body()

    if not body:
        return JSONResponse({"ok": False, "error": "empty body"}, status_code=400)

    if len(body) > config.MAX_CLIP_BYTES:
        return JSONResponse({"ok": False, "error": "clip too large"}, status_code=413)

    try:
        response = await request.app.state.client.post(
            "/api/clips",
            content=body,
            headers={"Content-Type": "text/plain; charset=utf-8"},
        )
    except httpx.HTTPError as exc:
        return upstream_unavailable(exc)

    return Response(
        content=response.content,
        status_code=response.status_code,
        media_type="application/json",
    )


# Mounted AFTER every API route, because a mount at "/" would otherwise swallow them. html=True
# resolves a directory request to its index.html, which is what trailingSlash in the Next config
# produces. Absent before the first build, and the bridge stays useful as an API in that state.
if config.WEB_DIR.is_dir():
    app.mount("/", StaticFiles(directory=config.WEB_DIR, html=True), name="web")
    log.info("serving web app from %s", config.WEB_DIR)
else:
    log.warning("web app not built, %s is missing, serving API only", config.WEB_DIR)


def main():
    try:
        for path in (config.CERT_FILE, config.KEY_FILE):
            if not path.is_file():
                log.error("missing certificate file: %s", path)
                raise SystemExit(1)

        uvicorn.run(
            app,
            host=config.BRIDGE_HOST,
            port=config.BRIDGE_PORT,
            ssl_certfile=str(config.CERT_FILE),
            ssl_keyfile=str(config.KEY_FILE),
            # log_config=None stops uvicorn installing its own console handlers, so its output
            # propagates to the root logger and lands in the file alongside ours. Without this,
            # every uvicorn line including the bind address is lost under pythonw.exe.
            log_config=None,
            log_level="info",
            timeout_graceful_shutdown=config.SHUTDOWN_GRACE_SECONDS,
        )
    except SystemExit:
        raise
    except Exception:
        # Anything unhandled here would otherwise vanish, since there is no console at logon.
        log.exception("bridge failed to start")
        raise


if __name__ == "__main__":
    main()
