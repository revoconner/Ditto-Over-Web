"use client";

import { useCallback, useEffect, useRef, useState } from "react";
import { addClip, getClipText, getHealth, listClips, type Clip, type Health } from "@/lib/api";

const REFRESH_MS = 5000;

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

    // navigator.clipboard is undefined outside a secure context, which is exactly the case when
    // the dev server is opened over plain HTTP from the phone. Reported plainly rather than
    // failing silently on tap.
    const [canCopy, setCanCopy] = useState(true);

    const copiedTimer = useRef<ReturnType<typeof setTimeout> | null>(null);

    useEffect(() => {
        setCanCopy(typeof navigator !== "undefined" && !!navigator.clipboard);
    }, []);

    const refresh = useCallback(async () => {
        try {
            const [nextClips, nextHealth] = await Promise.all([listClips(60), getHealth()]);
            setClips(nextClips);
            setHealth(nextHealth);
            setNotice("");
        } catch (err) {
            setHealth(null);
            setNotice(err instanceof Error ? err.message : "cannot reach the bridge");
        } finally {
            setLoaded(true);
        }
    }, []);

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

        try {
            // The full text has to be fetched, but Safari rejects writeText when anything is
            // awaited first, because the user gesture is spent by then. Handing a promise to
            // ClipboardItem is the supported way to stay inside the gesture.
            if (typeof ClipboardItem !== "undefined") {
                const item = new ClipboardItem({
                    "text/plain": getClipText(clip.id).then(
                        (text) => new Blob([text], { type: "text/plain" })
                    ),
                });
                await navigator.clipboard.write([item]);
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

    const dittoUp = health?.ditto === "up";

    return (
        <main className="app">
            <header className="split">
                <div className="stack-tight">
                    <h1 className="t-title">Ditto</h1>
                    <div className="split">
                        <span className="t-meta">
                            {health ? (dittoUp ? "connected" : "bridge up, Ditto down") : "offline"}
                        </span>
                        <span className={dittoUp ? "dot" : "dot dot-off"} />
                    </div>
                </div>
                <button className="btn" onClick={refresh} aria-label="Refresh clips">
                    Refresh
                </button>
            </header>

            <section className="stack">
                <textarea
                    className="field"
                    rows={3}
                    value={draft}
                    onChange={(e) => setDraft(e.target.value)}
                    placeholder="Paste or type, then send to Ditto"
                    aria-label="New clip text"
                />
                <div className="split">
                    <span className="t-meta">{notice ? notice : `${clips.length} clips`}</span>
                    <button
                        className="btn btn-accent"
                        onClick={send}
                        disabled={sending || !draft.trim()}
                    >
                        {sending ? "Sending" : "Send"}
                    </button>
                </div>
                {!canCopy && (
                    <p className="t-warn">
                        Tap to copy is unavailable over plain HTTP. Sending to Ditto still works.
                    </p>
                )}
            </section>

            <section className="grid-clips">
                {loaded && clips.length === 0 && <p className="t-meta pad-3">Nothing here yet.</p>}

                {clips.map((clip) => (
                    <button
                        key={clip.id}
                        className={copiedId === clip.id ? "clip clip-copied" : "clip"}
                        onClick={() => copyClip(clip)}
                    >
                        <span className="split">
                            <span className="t-meta">{formatTime(clip.date)}</span>
                            {copiedId === clip.id && <span className="t-accent">copied</span>}
                        </span>
                        <span className="t-clip clamp-lines">{clip.text}</span>
                    </button>
                ))}
            </section>
        </main>
    );
}
