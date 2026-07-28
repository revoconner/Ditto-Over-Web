// WebBridge.cpp: local only HTTP surface consumed by the companion web app.
//
// Writes follow Ditto's existing ingestion path exactly. A clip is built on this thread and
// handed to the main window with WM_CLIPBOARD_COPIED, which is what CopyThread does. The main
// frame passes it to the save thread, which owns the pointer from then on and performs the
// database write. Nothing here writes to the database directly.
//
// Reads use a second, separate SQLite connection rather than sharing theApp.m_db across
// threads.

#include "stdafx.h"
#include "cp_main.h"
#include "WebBridge.h"
#include "Options.h"
#include "Clip.h"
#include "Misc.h"
#include "..\Shared\TextConvert.h"

// httplib uses std::min and std::max, which collide with the min and max macros that come in
// with windows.h. Suppress them across this include only, then restore.
#pragma push_macro("min")
#pragma push_macro("max")
#undef min
#undef max
#include "httplib.h"
#pragma pop_macro("min")
#pragma pop_macro("max")

#ifdef _DEBUG
#undef THIS_FILE
static char THIS_FILE[]=__FILE__;
#define new DEBUG_NEW
#endif

static httplib::Server *g_pServer = NULL;
static CWinThread *g_pBridgeThread = NULL;
static bool g_bRunning = false;

long CWebBridge::GetPort()
{
    return CGetSetOptions::GetProfileLong(_T("WebBridgePort"), WEB_BRIDGE_DEFAULT_PORT);
}

bool CWebBridge::IsRunning()
{
    return g_bRunning;
}

// Escapes a UTF-8 string for embedding in a JSON string literal.
static std::string JsonEscape(const CStringA &in)
{
    std::string out;
    const int len = in.GetLength();
    out.reserve(len + 16);

    for (int i = 0; i < len; i++)
    {
        const unsigned char c = (unsigned char)in[i];
        switch (c)
        {
        case '\"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20)
            {
                char buf[8];
                sprintf_s(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            }
            else
            {
                out += (char)c;
            }
            break;
        }
    }

    return out;
}

static std::string JsonEscape(const CString &in)
{
    return JsonEscape(CTextConvert::UnicodeToUTF8(in));
}

// Builds a clip from text and hands it to Ditto's save thread, which is the same route
// CopyThread uses. Ownership of the allocation transfers with the message.
static bool AddTextClip(const CString &text)
{
    if (text.IsEmpty())
    {
        return false;
    }

    if (theApp.m_MainhWnd == NULL)
    {
        Log(_T("WebBridge: no main window, cannot add clip"));
        return false;
    }

    CClip *pClip = new CClip;
    if (pClip == NULL)
    {
        return false;
    }

    CString copy(text);
    const int nLength = copy.GetLength() * sizeof(wchar_t) + sizeof(wchar_t);

    // The trailing true sets the clip description from this format.
    pClip->AddFormat(CF_UNICODETEXT, copy.GetBuffer(nLength), nLength, true);
    copy.ReleaseBuffer();

    if (::PostMessage(theApp.m_MainhWnd, WM_CLIPBOARD_COPIED, (WPARAM)pClip, 0) == FALSE)
    {
        // The message never reached the queue, so ownership did not transfer.
        delete pClip;
        Log(_T("WebBridge: PostMessage of WM_CLIPBOARD_COPIED failed"));
        return false;
    }

    return true;
}

// Reads the most recent clips using a private connection, so theApp.m_db is never touched
// from this thread.
static std::string GetRecentClipsJson(int limit)
{
    if (limit <= 0 || limit > 500)
    {
        limit = 50;
    }

    std::string json = "{\"clips\":[";
    bool first = true;

    CppSQLite3DB db;
    try
    {
        db.open(CGetSetOptions::GetDBPath());

        CppSQLite3Query q = db.execQueryEx(
            _T("SELECT lID, lDate, mText FROM Main WHERE bIsGroup = 0 ORDER BY clipOrder DESC LIMIT %d"),
            limit);

        while (q.eof() == false)
        {
            const int id = q.getIntField(_T("lID"));
            const int date = q.getIntField(_T("lDate"));
            const CString text = q.getStringField(_T("mText"));

            char head[64];
            sprintf_s(head, sizeof(head), "%s{\"id\":%d,\"date\":%d,\"text\":\"", first ? "" : ",", id, date);

            json += head;
            json += JsonEscape(text);
            json += "\"}";

            first = false;
            q.nextRow();
        }

        db.close();
    }
    catch (CppSQLite3Exception &e)
    {
        Log(StrF(_T("WebBridge: clip query failed: %s"), (LPCTSTR)e.errorMessage()));
        return "{\"clips\":[],\"error\":\"query failed\"}";
    }

    json += "]}";
    return json;
}

// Reads the full text of one clip. Main.mText is only a description and is truncated, so the
// real text has to come from the Data table blob.
//
// AddToDataTable binds the format buffer straight from GlobalLock with no compression or
// encryption, so the CF_UNICODETEXT blob is raw UTF-16LE including its terminator.
static bool GetClipText(int id, CString &out)
{
    CppSQLite3DB db;

    try
    {
        db.open(CGetSetOptions::GetDBPath());

        for (int pass = 0; pass < 2; pass++)
        {
            const bool unicodePass = (pass == 0);

            CppSQLite3Query q = db.execQueryEx(
                _T("SELECT ooData FROM Data WHERE lParentID = %d AND strClipBoardFormat = '%s' LIMIT 1"),
                id,
                unicodePass ? _T("CF_UNICODETEXT") : _T("CF_TEXT"));

            if (q.eof())
            {
                continue;
            }

            int byteLen = 0;
            const unsigned char *pData = q.getBlobField(_T("ooData"), byteLen);

            if (pData == NULL || byteLen <= 0)
            {
                continue;
            }

            if (unicodePass)
            {
                const wchar_t *pText = (const wchar_t *)pData;
                const int maxChars = byteLen / sizeof(wchar_t);

                // The stored length includes the terminator, and the buffer is not guaranteed to
                // be terminated, so scan rather than trusting either.
                int chars = 0;
                while (chars < maxChars && pText[chars] != L'\0')
                {
                    chars++;
                }

                out = CStringW(pText, chars);
            }
            else
            {
                const char *pText = (const char *)pData;
                int chars = 0;
                while (chars < byteLen && pText[chars] != '\0')
                {
                    chars++;
                }

                out = CTextConvert::AnsiToUnicode(CStringA(pText, chars));
            }

            db.close();
            return true;
        }

        db.close();
    }
    catch (CppSQLite3Exception &e)
    {
        Log(StrF(_T("WebBridge: clip text query failed for id %d: %s"), id, (LPCTSTR)e.errorMessage()));
        return false;
    }

    return false;
}

UINT WebBridgeThread(LPVOID pParam)
{
    const long port = CWebBridge::GetPort();

    httplib::Server server;
    g_pServer = &server;

    server.Get("/api/health", [port](const httplib::Request &, httplib::Response &res)
    {
        char body[128];
        sprintf_s(body, sizeof(body), "{\"ok\":true,\"service\":\"ditto-web-bridge\",\"port\":%ld}", port);
        res.set_content(body, "application/json");
    });

    server.Get("/api/clips", [](const httplib::Request &req, httplib::Response &res)
    {
        int limit = 50;
        if (req.has_param("limit"))
        {
            limit = atoi(req.get_param_value("limit").c_str());
        }

        res.set_content(GetRecentClipsJson(limit), "application/json");
    });

    // Full text of a single clip, which is what the phone actually needs to copy.
    server.Get("/api/clips/([0-9]+)", [](const httplib::Request &req, httplib::Response &res)
    {
        const int id = atoi(req.matches[1].str().c_str());

        CString text;
        if (GetClipText(id, text) == false)
        {
            res.status = 404;
            res.set_content("{\"ok\":false,\"error\":\"no text for clip\"}", "application/json");
            return;
        }

        char head[64];
        sprintf_s(head, sizeof(head), "{\"id\":%d,\"text\":\"", id);

        std::string body = head;
        body += JsonEscape(text);
        body += "\"}";

        res.set_content(body, "application/json");
    });

    // The body is the clip text as UTF-8. Keeping it text/plain avoids needing a JSON parser
    // on this side, since nothing here has one vendored.
    server.Post("/api/clips", [](const httplib::Request &req, httplib::Response &res)
    {
        if (req.body.empty())
        {
            res.status = 400;
            res.set_content("{\"ok\":false,\"error\":\"empty body\"}", "application/json");
            return;
        }

        CStringA utf8(req.body.c_str(), (int)req.body.size());
        const CString text = CTextConvert::Utf8ToUnicode(utf8);

        if (AddTextClip(text))
        {
            res.set_content("{\"ok\":true}", "application/json");
        }
        else
        {
            res.status = 500;
            res.set_content("{\"ok\":false,\"error\":\"add failed\"}", "application/json");
        }
    });

    Log(StrF(_T("WebBridge: listening on 127.0.0.1:%ld"), port));
    g_bRunning = true;

    // Loopback only. Never change this to 0.0.0.0, see the header for why.
    if (server.listen("127.0.0.1", (int)port) == false)
    {
        Log(StrF(_T("WebBridge: failed to listen on 127.0.0.1:%ld"), port));
    }

    g_bRunning = false;
    g_pServer = NULL;
    g_pBridgeThread = NULL;

    Log(_T("WebBridge: thread exiting"));

    return 0;
}

void CWebBridge::Start()
{
    if (g_pBridgeThread != NULL)
    {
        return;
    }

    g_pBridgeThread = AfxBeginThread(WebBridgeThread, (LPVOID)NULL);
}

void CWebBridge::Stop()
{
    if (g_pServer != NULL)
    {
        g_pServer->stop();
    }
}
