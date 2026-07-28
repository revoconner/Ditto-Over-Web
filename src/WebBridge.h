#pragma once

// Local only HTTP surface consumed by the companion web app.
// This binds to 127.0.0.1 and must NEVER be bound to a LAN address. Ditto may be running
// elevated so that pasting into elevated windows works, which means anything hosted here
// runs elevated too. The LAN facing HTTPS server is a separate, non elevated process that
// talks to this surface over loopback.

#define WEB_BRIDGE_DEFAULT_PORT 24443

class CWebBridge
{
public:
    static void Start();
    static void Stop();
    static bool IsRunning();
    static long GetPort();
};

UINT WebBridgeThread(LPVOID pParam);
