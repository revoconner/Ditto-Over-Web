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
#include "BitmapHelper.h"
#include "..\Shared\TextConvert.h"
#include <atlimage.h>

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

// Builds a clip from text and hands it to Ditto. Ownership transfers with the message in both
// routes below.
//
// The two routes do genuinely different things:
//
// WM_CLIPBOARD_COPIED is what CopyThread uses. It only adds the clip to history, so the clip is
// visible in Ditto but the Windows clipboard is untouched and Ctrl+V still pastes whatever was
// there before.
//
// WM_ADD_TO_DATABASE_FROM_SOCKET is Ditto's LAN receive path. With REMOTE_CLIP_ADD_TO_CLIPBOARD
// set, the save thread posts WM_LOAD_ClIP_ON_CLIPBOARD once the clip is stored, and the main
// thread makes it the active clipboard. That handler runs with m_bSendPaste false, so it arms
// Ctrl+V without pasting into whatever window happens to have focus.
//
// Pushing a clip from the phone is a deliberate act, so putting it on the clipboard is the
// default. It does replace the current clipboard contents, which is the point.
static bool AddTextClip(const CString &text, bool setOnClipboard)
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

    if (setOnClipboard)
    {
        // The socket path takes a list and reads its flags from lParam.
        CClipList *pList = new CClipList;
        if (pList == NULL)
        {
            delete pClip;
            return false;
        }

        pList->AddTail(pClip);

        if (::PostMessage(theApp.m_MainhWnd, WM_ADD_TO_DATABASE_FROM_SOCKET, (WPARAM)pList,
            (LPARAM)REMOTE_CLIP_ADD_TO_CLIPBOARD) == FALSE)
        {
            // Never queued, so ownership did not transfer. The list destructor frees the clip.
            delete pList;
            Log(_T("WebBridge: PostMessage of WM_ADD_TO_DATABASE_FROM_SOCKET failed"));
            return false;
        }

        return true;
    }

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

        // hasImage and hasText tell the client what tapping a row should actually do. Without
        // them an image clip renders as the literal string "CF_DIB" and looks like a broken row.
        // The subqueries only touch lParentID and strClipBoardFormat, so SQLite never loads the
        // blob overflow pages.
        CppSQLite3Query q = db.execQueryEx(
            _T("SELECT m.lID, m.lDate, m.mText, ")
            _T("EXISTS(SELECT 1 FROM Data d WHERE d.lParentID = m.lID AND d.strClipBoardFormat = 'PNG') AS hasImage, ")
            _T("EXISTS(SELECT 1 FROM Data d WHERE d.lParentID = m.lID AND d.strClipBoardFormat IN ('CF_UNICODETEXT','CF_TEXT')) AS hasText ")
            _T("FROM Main m WHERE m.bIsGroup = 0 ORDER BY m.clipOrder DESC LIMIT %d"),
            limit);

        while (q.eof() == false)
        {
            const int id = q.getIntField(_T("lID"));
            const int date = q.getIntField(_T("lDate"));
            const CString text = q.getStringField(_T("mText"));
            const bool hasImage = q.getIntField(_T("hasImage")) != 0;
            const bool hasText = q.getIntField(_T("hasText")) != 0;

            char head[160];
            sprintf_s(head, sizeof(head),
                "%s{\"id\":%d,\"date\":%d,\"hasImage\":%s,\"hasText\":%s,\"text\":\"",
                first ? "" : ",",
                id,
                date,
                hasImage ? "true" : "false",
                hasText ? "true" : "false");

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

static bool IsPngData(const std::string &bytes)
{
    static const unsigned char signature[8] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };
    return bytes.size() >= sizeof(signature) &&
        memcmp(bytes.data(), signature, sizeof(signature)) == 0;
}

// Re-encodes a decoded image as PNG, using the same GDI+ route COleClipSource::PasteAsImage uses.
static bool EncodeImageToPng(CImage &image, std::string &out)
{
    IStream *pOut = NULL;
    if (FAILED(CreateStreamOnHGlobal(NULL, TRUE, &pOut)))
    {
        return false;
    }

    bool ok = false;

    if (SUCCEEDED(image.Save(pOut, Gdiplus::ImageFormatPNG)))
    {
        const LARGE_INTEGER zero = { 0 };
        ULARGE_INTEGER size = { 0 };

        pOut->Seek(zero, STREAM_SEEK_END, &size);
        pOut->Seek(zero, STREAM_SEEK_SET, NULL);

        if (size.QuadPart > 0)
        {
            out.resize((size_t)size.QuadPart);

            ULONG read = 0;
            if (SUCCEEDED(pOut->Read(&out[0], (ULONG)size.QuadPart, &read)) &&
                read == size.QuadPart)
            {
                ok = true;
            }
        }
    }

    pOut->Release();
    return ok;
}

// Adds an image clip from encoded image bytes.
//
// Ditto stores images as CF_DIB with a PNG alongside. Only the DIB has to be generated, because
// the PNG we were handed is stored unchanged, which avoids a re-encode and the generation loss
// that comes with it. Windows apps paste from CF_DIB, so storing only the PNG would produce a
// clip that looks correct in Ditto and then fails to paste into Paint.
//
// The conversion mirrors COleClipSource::PasteAsImage, which loads an image and hands the HBITMAP
// to CBitmapHelper::hBitmapToDIB. CImage::Load accepts an IStream, so nothing touches disk.
static bool AddImageClip(const std::string &imageBytes, bool setOnClipboard)
{
    if (imageBytes.empty())
    {
        return false;
    }

    if (theApp.m_MainhWnd == NULL)
    {
        Log(_T("WebBridge: no main window, cannot add image clip"));
        return false;
    }

    HGLOBAL hPngSource = GlobalAlloc(GMEM_MOVEABLE, imageBytes.size());
    if (hPngSource == NULL)
    {
        return false;
    }

    LPVOID pSource = GlobalLock(hPngSource);
    if (pSource == NULL)
    {
        GlobalFree(hPngSource);
        return false;
    }
    memcpy(pSource, imageBytes.data(), imageBytes.size());
    GlobalUnlock(hPngSource);

    // TRUE transfers the HGLOBAL to the stream, so it must not be freed separately afterwards.
    IStream *pStream = NULL;
    if (FAILED(CreateStreamOnHGlobal(hPngSource, TRUE, &pStream)))
    {
        GlobalFree(hPngSource);
        return false;
    }

    CImage image;
    const HRESULT loaded = image.Load(pStream);
    pStream->Release();

    if (FAILED(loaded))
    {
        Log(_T("WebBridge: could not decode the uploaded image"));
        return false;
    }

    // iOS hands JPEG out of the photo library, and Ditto's PNG format has to actually contain a
    // PNG. Anything that is not already PNG is re-encoded here rather than in the browser,
    // because a photo converted to PNG client side would be several times larger on the wire.
    std::string png;
    if (IsPngData(imageBytes))
    {
        png = imageBytes;
    }
    else if (EncodeImageToPng(image, png) == false)
    {
        Log(_T("WebBridge: failed to re-encode the uploaded image as PNG"));
        return false;
    }

    HPALETTE hPal = NULL;
    HANDLE hDib = CBitmapHelper::hBitmapToDIB((HBITMAP)image, BI_RGB, hPal);
    if (hDib == NULL)
    {
        Log(_T("WebBridge: failed to convert the uploaded image to a DIB"));
        return false;
    }

    bool ok = false;
    const LPVOID pDib = GlobalLock(hDib);
    const SIZE_T dibSize = GlobalSize(hDib);

    if (pDib != NULL && dibSize > 0)
    {
        CClip *pClip = new CClip;
        if (pClip != NULL)
        {
            // AddFormat copies the data, so the local buffers can be released below.
            pClip->AddFormat(CF_DIB, pDib, (UINT)dibSize, false);
            pClip->AddFormat(theApp.m_PNG_Format, (void *)png.data(), (UINT)png.size(), false);

            // Do NOT ask AddFormat to set the description. It calls SetDescFromType BEFORE
            // appending the format, and SetDescFromType reads m_Formats[0], so on the first call
            // it runs against an empty list and leaves the description blank. Ditto's own code
            // only avoids this because SaveFormats requests the description on a later text
            // format. Calling it here, once both formats are present, yields "CF_DIB" and
            // matches how Ditto describes image clips it captured itself.
            pClip->SetDescFromType();

            if (setOnClipboard)
            {
                CClipList *pList = new CClipList;
                if (pList != NULL)
                {
                    pList->AddTail(pClip);

                    if (::PostMessage(theApp.m_MainhWnd, WM_ADD_TO_DATABASE_FROM_SOCKET,
                        (WPARAM)pList, (LPARAM)REMOTE_CLIP_ADD_TO_CLIPBOARD) != FALSE)
                    {
                        ok = true;
                    }
                    else
                    {
                        delete pList;
                    }
                }
                else
                {
                    delete pClip;
                }
            }
            else if (::PostMessage(theApp.m_MainhWnd, WM_CLIPBOARD_COPIED, (WPARAM)pClip, 0) != FALSE)
            {
                ok = true;
            }
            else
            {
                delete pClip;
            }
        }
    }

    GlobalUnlock(hDib);
    GlobalFree(hDib);

    if (ok == false)
    {
        Log(_T("WebBridge: failed to queue the uploaded image clip"));
    }

    return ok;
}

// Reads the PNG for a clip.
//
// Every image clip Ditto stores carries a PNG alongside the CF_DIB, and the PNG is dramatically
// smaller, commonly by two orders of magnitude, so there is no reason to touch the DIB or do any
// pixel format conversion. PNG is also the only image type Safari accepts in a ClipboardItem.
static bool GetClipImage(int id, std::string &out)
{
    CppSQLite3DB db;

    try
    {
        db.open(CGetSetOptions::GetDBPath());

        CppSQLite3Query q = db.execQueryEx(
            _T("SELECT ooData FROM Data WHERE lParentID = %d AND strClipBoardFormat = 'PNG' LIMIT 1"),
            id);

        if (q.eof() == false)
        {
            int byteLen = 0;
            const unsigned char *pData = q.getBlobField(_T("ooData"), byteLen);

            if (pData != NULL && byteLen > 0)
            {
                out.assign((const char *)pData, (size_t)byteLen);
                db.close();
                return true;
            }
        }

        db.close();
    }
    catch (CppSQLite3Exception &e)
    {
        Log(StrF(_T("WebBridge: clip image query failed for id %d: %s"), id, (LPCTSTR)e.errorMessage()));
        return false;
    }

    return false;
}

UINT WebBridgeThread(LPVOID pParam)
{
    const long port = CWebBridge::GetPort();

    httplib::Server server;
    g_pServer = &server;

    // Screenshots pushed from the phone routinely run to several megabytes, and one measured
    // clip in this database is a 12 MB PNG. The default cap would reject those.
    server.set_payload_max_length(64ULL * 1024 * 1024);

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

    // Registered before the text route for readability. httplib matches the whole path, so the
    // text pattern would not swallow this one regardless.
    server.Get("/api/clips/([0-9]+)/image", [](const httplib::Request &req, httplib::Response &res)
    {
        const int id = atoi(req.matches[1].str().c_str());

        std::string png;
        if (GetClipImage(id, png) == false)
        {
            res.status = 404;
            res.set_content("{\"ok\":false,\"error\":\"no image for clip\"}", "application/json");
            return;
        }

        res.set_content(png, "image/png");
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

    // Body is the raw encoded image, any format GDI+ can decode. Same reasoning as the text
    // endpoint, a raw body avoids needing a JSON parser or multipart handling for one payload.
    server.Post("/api/clips/image", [](const httplib::Request &req, httplib::Response &res)
    {
        if (req.body.empty())
        {
            res.status = 400;
            res.set_content("{\"ok\":false,\"error\":\"empty body\"}", "application/json");
            return;
        }

        bool setOnClipboard = true;
        if (req.has_param("clipboard"))
        {
            setOnClipboard = (req.get_param_value("clipboard") != "0");
        }

        if (AddImageClip(req.body, setOnClipboard))
        {
            res.set_content("{\"ok\":true}", "application/json");
        }
        else
        {
            res.status = 500;
            res.set_content("{\"ok\":false,\"error\":\"add image failed\"}", "application/json");
        }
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

        // Defaults to arming the clipboard. Pass clipboard=0 to add to history only, leaving
        // whatever is currently on the Windows clipboard alone.
        bool setOnClipboard = true;
        if (req.has_param("clipboard"))
        {
            setOnClipboard = (req.get_param_value("clipboard") != "0");
        }

        if (AddTextClip(text, setOnClipboard))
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
