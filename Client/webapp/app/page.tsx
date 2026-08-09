"use client";

import { useCallback, useEffect, useRef, useState } from "react";
// Imported rather than referenced by URL, because files under app/ are route segments and are
// not served as static assets. The import gives a hashed emitted file that works in the export.
import attachIcon from "./attach_icon.svg";
import dittoOfflineIcon from "./ditto_offline_icon.png";
import dittoOnlineIcon from "./ditto_online_icon.png";
import refreshIcon from "./refresh_icon.svg";
import settingsIcon from "./settings_icon.svg";

import {
    addClip,
    addClipImage,
    clipImageUrl,
    getClipImage,
    getClipText,
    getHealth,
    listClips,
    type Clip,
    type Health,
} from "@/lib/api";

const REFRESH_MS = 5000;

const LINES_KEY = "ditto.maxLines";
const CLOCK_KEY = "ditto.showClock";
const COUNT_KEY = "ditto.clipCount";

const LINES_MIN = 2;
const LINES_MAX = 99;
const LINES_DEFAULT = 6;

// The bridge and the Ditto-side handler both cap the limit parameter at 500, so anything
// larger would be silently cut back by the server end anyway.
const COUNT_MIN = 1;
const COUNT_MAX = 500;
const COUNT_DEFAULT = 60;

function clampLines(value: number): number {
    if (!Number.isFinite(value)) {
        return LINES_DEFAULT;
    }
    return Math.min(LINES_MAX, Math.max(LINES_MIN, Math.trunc(value)));
}

function clampCount(value: number): number {
    if (!Number.isFinite(value)) {
        return COUNT_DEFAULT;
    }
    return Math.min(COUNT_MAX, Math.max(COUNT_MIN, Math.trunc(value)));
}

function formatTime(unixSeconds: number): string {
    const d = new Date(unixSeconds * 1000);
    const now = new Date();
    const sameDay =
        d.getFullYear() === now.getFullYear() &&
        d.getMonth() === now.getMonth() &&
        d.getDate() === now.getDate();

    return sameDay
        ? d.toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" })
        : d.toLocaleDateString([], { day: "2-digit", month: "short" });
}

export default function Page() {
    const [clips, setClips] = useState<Clip[]>([]);
    const [health, setHealth] = useState<Health | null>(null);
    const [draft, setDraft] = useState("");
    const [copiedId, setCopiedId] = useState<number | null>(null);
    const [notice, setNotice] = useState("");
    const [sending, setSending] = useState(false);
    const [loaded, setLoaded] = useState(false);

    // Stored settings. Defaults are used for the first render so the server and client markup
    // agree, then localStorage is applied once mounted.
    const [maxLines, setMaxLines] = useState(LINES_DEFAULT);
    const [showClock, setShowClock] = useState(false);
    const [clipCount, setClipCount] = useState(COUNT_DEFAULT);

    // Settings panel, with its own draft values so Cancel genuinely discards.
    const [settingsOpen, setSettingsOpen] = useState(false);
    const [draftLines, setDraftLines] = useState(String(LINES_DEFAULT));
    const [draftClock, setDraftClock] = useState(false);
    const [draftCount, setDraftCount] = useState(String(COUNT_DEFAULT));

    // navigator.clipboard is undefined outside a secure context, which is the case when the dev
    // server is opened over plain HTTP. Reported plainly rather than failing silently on tap.
    const [canCopy, setCanCopy] = useState(true);

    const copiedTimer = useRef<ReturnType<typeof setTimeout> | null>(null);
    const composer = useRef<HTMLTextAreaElement | null>(null);
    const list = useRef<HTMLElement | null>(null);
    const filePicker = useRef<HTMLInputElement | null>(null);

    // The list runs oldest to newest so the newest sits against the composer, chat style. That
    // only reads correctly if the view stays pinned to the bottom, but yanking someone back down
    // while they are reading older clips would be worse. So it only auto scrolls when they were
    // already at the bottom.
    const pinnedToBottom = useRef(true);

    function onListScroll() {
        const el = list.current;
        if (!el) {
            return;
        }
        const fromBottom = el.scrollHeight - el.scrollTop - el.clientHeight;
        pinnedToBottom.current = fromBottom < 48;
    }

    useEffect(() => {
        setCanCopy(typeof navigator !== "undefined" && !!navigator.clipboard);

        try {
            const storedLines = localStorage.getItem(LINES_KEY);
            if (storedLines !== null) {
                setMaxLines(clampLines(Number(storedLines)));
            }
            const storedCount = localStorage.getItem(COUNT_KEY);
            if (storedCount !== null) {
                setClipCount(clampCount(Number(storedCount)));
            }
            setShowClock(localStorage.getItem(CLOCK_KEY) === "true");
        } catch {
            // Private mode or blocked storage. Defaults are fine.
        }
    }, []);

    // Height is set from script because field-sizing is not in Safari yet. CSS caps it at 80dvh
    // and takes over with a scrollbar past that.
    const autosize = useCallback(() => {
        const el = composer.current;
        if (!el) {
            return;
        }
        el.style.height = "auto";
        el.style.height = `${el.scrollHeight}px`;
    }, []);

    useEffect(() => {
        autosize();
    }, [draft, settingsOpen, autosize]);

    const refresh = useCallback(async () => {
        try {
            const [nextClips, nextHealth] = await Promise.all([listClips(clipCount), getHealth()]);
            setClips(nextClips);
            setHealth(nextHealth);
            setNotice("");
        } catch (err) {
            setHealth(null);
            setNotice(err instanceof Error ? err.message : "cannot reach the bridge");
        } finally {
            setLoaded(true);
        }
    }, [clipCount]);

    useEffect(() => {
        refresh();

        const tick = () => {
            if (document.visibilityState === "visible") {
                refresh();
            }
        };

        const id = setInterval(tick, REFRESH_MS);
        document.addEventListener("visibilitychange", tick);

        return () => {
            clearInterval(id);
            document.removeEventListener("visibilitychange", tick);
        };
    }, [refresh]);

    useEffect(() => {
        return () => {
            if (copiedTimer.current) {
                clearTimeout(copiedTimer.current);
            }
        };
    }, []);

    useEffect(() => {
        const el = list.current;
        if (el && pinnedToBottom.current) {
            el.scrollTop = el.scrollHeight;
        }
    }, [clips]);

    function flagCopied(id: number) {
        setCopiedId(id);
        if (copiedTimer.current) {
            clearTimeout(copiedTimer.current);
        }
        copiedTimer.current = setTimeout(() => setCopiedId(null), 1500);
    }

    async function copyClip(clip: Clip) {
        if (!navigator.clipboard) {
            setNotice("Copying needs HTTPS. This page is not in a secure context.");
            return;
        }

        if (!clip.hasText && !clip.hasImage) {
            setNotice("This clip has no text or image to copy.");
            return;
        }

        try {
            // The data has to be fetched, but Safari rejects a clipboard write when anything is
            // awaited first, because the user gesture is spent by then. Handing a promise to
            // ClipboardItem is the supported way to stay inside the gesture.
            if (typeof ClipboardItem !== "undefined") {
                // image/png is the only image type Safari accepts here. Ditto stores a PNG next
                // to every CF_DIB, so nothing has to be converted.
                const item = clip.hasImage
                    ? new ClipboardItem({ "image/png": getClipImage(clip.id) })
                    : new ClipboardItem({
                          "text/plain": getClipText(clip.id).then(
                              (text) => new Blob([text], { type: "text/plain" })
                          ),
                      });

                await navigator.clipboard.write([item]);
            } else if (clip.hasImage) {
                // No ClipboardItem means no way to put an image on the clipboard at all.
                setNotice("This browser cannot copy images.");
                return;
            } else {
                const text = await getClipText(clip.id);
                await navigator.clipboard.writeText(text);
            }

            flagCopied(clip.id);
        } catch (err) {
            setNotice(err instanceof Error ? err.message : "copy failed");
        }
    }

    async function send() {
        const text = draft;
        if (!text.trim() || sending) {
            return;
        }

        setSending(true);
        try {
            await addClip(text);
            setDraft("");
            setNotice("");
            await refresh();
        } catch (err) {
            setNotice(err instanceof Error ? err.message : "could not add clip");
        } finally {
            setSending(false);
        }
    }

    // Shared by the attach button and by pasting an image into the composer, since both end up
    // holding a Blob and wanting the same thing to happen to it.
    async function sendImage(image: Blob) {
        if (sending) {
            return;
        }

        setSending(true);
        try {
            await addClipImage(image);
            setNotice("");
            await refresh();
        } catch (err) {
            setNotice(err instanceof Error ? err.message : "could not add image");
        } finally {
            setSending(false);
        }
    }

    async function onFilePicked(e: React.ChangeEvent<HTMLInputElement>) {
        const file = e.target.files?.[0];

        // Cleared immediately so picking the same file twice in a row still fires a change event.
        e.target.value = "";

        if (file) {
            await sendImage(file);
        }
    }

    // An image pasted into the composer goes straight to Ditto rather than into the text box,
    // where it would be silently dropped. Text pastes are left alone.
    async function onComposerPaste(e: React.ClipboardEvent<HTMLTextAreaElement>) {
        const item = Array.from(e.clipboardData.items).find((i) =>
            i.type.startsWith("image/")
        );

        if (!item) {
            return;
        }

        const file = item.getAsFile();
        if (file) {
            e.preventDefault();
            await sendImage(file);
        }
    }

    function openSettings() {
        setDraftLines(String(maxLines));
        setDraftClock(showClock);
        setDraftCount(String(clipCount));
        setSettingsOpen(true);
    }

    function cancelSettings() {
        setSettingsOpen(false);
    }

    function commitSettings() {
        const lines = clampLines(Number(draftLines));
        const count = clampCount(Number(draftCount));
        setMaxLines(lines);
        setClipCount(count);
        setShowClock(draftClock);
        setSettingsOpen(false);

        try {
            localStorage.setItem(LINES_KEY, String(lines));
            localStorage.setItem(COUNT_KEY, String(count));
            localStorage.setItem(CLOCK_KEY, String(draftClock));
        } catch {
            // Storage unavailable. The setting still applies for this session.
        }
    }

    const dittoUp = health?.ditto === "up";

    return (
        <main className="app">
            <section
                ref={list}
                className="grid-clips"
                onScroll={onListScroll}
                style={{ "--clamp-lines": String(maxLines) } as React.CSSProperties}
            >
                {loaded && clips.length === 0 && <p className="t-meta pad-3">Nothing here yet.</p>}

                {/* Reversed for display only. The API stays newest first, which is the sane
                    contract, and the chat ordering is a presentation decision. */}
                {clips.slice().reverse().map((clip) => {
                    const isCopied = copiedId === clip.id;
                    return (
                        <button
                            key={clip.id}
                            className={isCopied ? "clip clip-copied" : "clip"}
                            onClick={() => copyClip(clip)}
                        >
                            {(showClock || isCopied) && (
                                <span className="split">
                                    <span className="t-meta">
                                        {showClock ? formatTime(clip.date) : ""}
                                    </span>
                                    {isCopied && <span className="t-accent">copied</span>}
                                </span>
                            )}
                            {clip.hasImage ? (
                                /* eslint-disable-next-line @next/next/no-img-element */
                                <img
                                    className="clip-img"
                                    src={clipImageUrl(clip.id)}
                                    alt="Clipboard image"
                                    loading="lazy"
                                    decoding="async"
                                />
                            ) : (
                                <span className="t-clip clamp-lines">{clip.text}</span>
                            )}
                        </button>
                    );
                })}
            </section>

            <div className="bar">
                <div className="bar-wide">
                    {settingsOpen ? (
                        <div className="settings">
                            <div className="setting-row">
                                <input
                                    className="field field-num"
                                    type="number"
                                    inputMode="numeric"
                                    min={LINES_MIN}
                                    max={LINES_MAX}
                                    value={draftLines}
                                    onChange={(e) => setDraftLines(e.target.value)}
                                    aria-label="Lines shown per clip"
                                />
                           <span className="t-body">Lines shown per clip</span>
                            </div>
                            <div className="setting-row">
                                <input
                                    className="field field-num"
                                    type="number"
                                    inputMode="numeric"
                                    min={COUNT_MIN}
                                    max={COUNT_MAX}
                                    value={draftCount}
                                    onChange={(e) => setDraftCount(e.target.value)}
                                    aria-label="Clips fetched from Ditto"
                                />
                                <span className="t-body">Clips fetched from Ditto</span>
                            </div>
                            <div className="setting-row">
                                <input
                                    className="check"
                                    type="checkbox"
                                    checked={draftClock}
                                    onChange={(e) => setDraftClock(e.target.checked)}
                                    aria-label="Show clock"
                                />
                                <span className="t-body">Show clock</span>
                            </div>
                        </div>
                    ) : (
                        <>
                            <textarea
                                ref={composer}
                                className="field field-grow"
                                value={draft}
                                onChange={(e) => setDraft(e.target.value)}
                                onPaste={onComposerPaste}
                                placeholder="Paste or type, then send to Ditto"
                                aria-label="New clip text"
                            />
                            {!canCopy && (
                                <p className="t-warn">
                                    Tap to copy is unavailable over plain HTTP. Sending still works.
                                </p>
                            )}
                        </>
                    )}
                </div>

                <button
                    className="brand"
                    onClick={settingsOpen ? cancelSettings : openSettings}
                    aria-label={dittoUp ? "Settings, Ditto connected" : "Settings, Ditto offline"}
                >
                    {/* eslint-disable-next-line @next/next/no-img-element */}
                    <img
                        className="brand-icon"
                        src={(dittoUp ? dittoOnlineIcon : dittoOfflineIcon).src}
                        alt=""
                    />
                </button>

                <button
                    className="btn-icon"
                    onClick={settingsOpen ? cancelSettings : refresh}
                    aria-label={settingsOpen ? "Cancel" : "Refresh"}
                >
                    {/* eslint-disable-next-line @next/next/no-img-element */}
                    <img
                        className="icon"
                        src={(settingsOpen ? settingsIcon : refreshIcon).src}
                        alt=""
                    />
                </button>

                <button
                    className="btn-icon"
                    onClick={() => filePicker.current?.click()}
                    disabled={settingsOpen || sending}
                    aria-label="Attach an image"
                >
                    {/* eslint-disable-next-line @next/next/no-img-element */}
                    <img className="icon" src={attachIcon.src} alt="" />
                </button>

                <input
                    ref={filePicker}
                    className="hidden-input"
                    type="file"
                    accept="image/*"
                    onChange={onFilePicked}
                />

                <span className="t-meta">{notice ? notice : `${clips.length} clips`}</span>

                <button
                    className="btn btn-accent"
                    onClick={settingsOpen ? commitSettings : send}
                    disabled={!settingsOpen && (sending || !draft.trim())}
                >
                    {settingsOpen ? "OK" : sending ? "Sending" : "Send"}
                </button>
            </div>
        </main>
    );
}
