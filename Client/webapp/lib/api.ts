// In dev the page is served by Next on port 3000 and the API lives on the bridge, so
// NEXT_PUBLIC_API_BASE points at it and CORS applies. In the static export the bridge serves the
// page too, so the base is empty and every call is same origin.
const BASE = process.env.NEXT_PUBLIC_API_BASE ?? "";

export type Clip = {
    id: number;
    date: number;
    text: string;
};

export type Health = {
    ok: boolean;
    bridge: string;
    ditto: string;
    ditto_status?: number;
    detail?: string;
};

async function readError(res: Response): Promise<string> {
    try {
        const body = await res.json();
        return body.error ?? body.detail ?? `HTTP ${res.status}`;
    } catch {
        return `HTTP ${res.status}`;
    }
}

export async function getHealth(): Promise<Health> {
    const res = await fetch(`${BASE}/api/health`, { cache: "no-store" });
    if (!res.ok) {
        throw new Error(await readError(res));
    }
    return res.json();
}

export async function listClips(limit = 50): Promise<Clip[]> {
    const res = await fetch(`${BASE}/api/clips?limit=${limit}`, { cache: "no-store" });
    if (!res.ok) {
        throw new Error(await readError(res));
    }
    const body = await res.json();
    return body.clips ?? [];
}

// The list endpoint returns Ditto's description field, which caps at 500 characters. Anything
// being copied must come from here instead, or long clips are silently truncated.
export async function getClipText(id: number): Promise<string> {
    const res = await fetch(`${BASE}/api/clips/${id}`, { cache: "no-store" });
    if (!res.ok) {
        throw new Error(await readError(res));
    }
    const body = await res.json();
    return body.text ?? "";
}

export async function addClip(text: string): Promise<void> {
    const res = await fetch(`${BASE}/api/clips`, {
        method: "POST",
        headers: { "Content-Type": "text/plain; charset=utf-8" },
        body: text,
    });
    if (!res.ok) {
        throw new Error(await readError(res));
    }
}
