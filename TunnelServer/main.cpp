#include "TunnelProtocol.h"

#include <opcda.h>
#include <opcerror.h>

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

#define SERVER_SERVICE_NAME "OpcDaTunnelServer"
#define SERVER_DISPLAY_NAME "OPC DA Tunnel Server"

#define LOG_ERROR 0
#define LOG_WARN  1
#define LOG_INFO  2
#define LOG_DEBUG 3

/* v1.1.4 runtime profile (TunnelServer)
 *
 * - TunnelServer.log is opened by absolute path from the .exe directory with
 *   FILE_APPEND_DATA | FILE_SHARE_READ | FILE_SHARE_WRITE before config,
 *   LightOPC and COM initialization; every line is flushed and LogFlush() is
 *   called at connect/subscribe/disconnect/timeouts ("share=read").
 * - MSG_SUBSCRIBE_ACK (wire type 9) is sent after AddItems/SetActiveState as
 *   three little-endian uint32 values: requestedCount, addedCount, success.
 * - Browse keeps explicit tree paths.  The visited-branch key is display path
 *   plus canonical branch ItemID, so aliases Zond/Зонд that resolve to the
 *   same canonical ID are both traversed.  OPC_BROWSE_TO(L"") restores root
 *   after each root branch.
 * - Live Zond2006 profile: 15,696 tags (7,848 under each root Zond/Зонд),
 *   DATA_CHANGE quality 0x00C0.  Canonical full ItemIDs are never replaced
 *   with short browse names.
 */

struct ServerConfig
{
    int port;
    std::string opcProgId;
    DWORD updateRate;
    float deadband;
    int logLevel;
    DWORD browseCacheTtlMs;
    unsigned int subscribeBatchSize;
    unsigned int subscribeBatchDelayMs;
    std::string browseBranchFilter;
    unsigned int browseMaxItems;
    std::string subscribeMode;
    bool browseOnConnect;
    std::string browseExcludeBranches;
    unsigned int subscribeMaxItems;
    std::string excludeItems;
    std::string excludeItemPatterns;
    std::string excludeItemsFile;
};

static std::map<std::string, bool> g_excludeItems;      /* normalized exact ItemIDs */
static std::vector<std::string> g_excludeItemPatterns;  /* wildcard/substring patterns */
static std::map<std::string, bool> g_excludeFromFile;   /* normalized ItemIDs from file */

static ServerConfig g_config;
static std::string g_appDir;
static std::string g_iniPath;
static std::string g_logPath;
static CRITICAL_SECTION g_logLock;
static CRITICAL_SECTION g_socketLock;
static CRITICAL_SECTION g_throttleLock;
static HANDLE g_logHandle = INVALID_HANDLE_VALUE;
static int g_logLevel = LOG_INFO;
static bool g_consoleMode = true;
static volatile LONG g_stop = 0;
static SOCKET g_activeSocket = INVALID_SOCKET;
static volatile LONG g_clientSubscribed = 0;
static volatile LONG g_subscriptionGeneration = 0;
static volatile LONG g_connectionGeneration = 0;
static SOCKET g_listenSocket = INVALID_SOCKET;
static HANDLE g_stopEvent = NULL;
static volatile LONG g_sessionDead = 0;
static volatile LONG g_serviceStopped = 0;

/* Current blocking COM operation (for shutdown diagnostics). */
static volatile LONG g_comOp = 0; /* 0=idle,1=AddItems,2=SetActiveState,3=Browse,4=RemoveItems,5=Init/Shutdown */
static volatile LONG g_comOpStart = 0;
static volatile LONG g_comBatchStart = 0;
static volatile LONG g_comBatchEnd = 0;
static volatile LONG g_browseGeneration = 0;

static const char* TunnelMessageName(unsigned char messageType)
{
    switch (messageType)
    {
    case MSG_HEARTBEAT: return "HEARTBEAT";
    case MSG_BROWSE_REQ: return "BROWSE_REQ";
    case MSG_BROWSE_RESP: return "BROWSE_RESP";
    case MSG_SUBSCRIBE_REQ: return "SUBSCRIBE_REQ";
    case MSG_DATA_CHANGE: return "DATA_CHANGE";
    case MSG_WRITE_REQ: return "WRITE_REQ";
    case MSG_WRITE_RESP: return "WRITE_RESP";
    case MSG_BROWSE_RESP_ITEMS: return "BROWSE_RESP_ITEMS";
    case MSG_SUBSCRIBE_ACK: return "SUBSCRIBE_ACK";
    case MSG_BROWSE_RESP_TREE: return "BROWSE_RESP_TREE";
    default: return "UNKNOWN";
    }
}

static SERVICE_STATUS_HANDLE g_statusHandle = NULL;
static SERVICE_STATUS g_serviceStatus;
static volatile LONG g_statusCheckpoint = 0;

static bool ServerIsValidUtf8(const char* s, size_t n)
{
    size_t i = 0;
    while (i < n)
    {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { ++i; continue; }
        size_t need = 0;
        unsigned int cp = 0;
        if ((c & 0xE0) == 0xC0) { need = 1; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { need = 2; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { need = 3; cp = c & 0x07; }
        else { return false; }
        if (i + need >= n) { return false; }
        for (size_t k = 1; k <= need; ++k)
        {
            unsigned char cc = (unsigned char)s[i + k];
            if ((cc & 0xC0) != 0x80) { return false; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (need == 1 && cp < 0x80u) { return false; }
        if (need == 2 && cp < 0x800u) { return false; }
        if (need == 3 && cp < 0x10000u) { return false; }
        if (cp >= 0xD800u && cp <= 0xDFFFu) { return false; }
        i += need + 1;
    }
    return true;
}

/* Convert UTF-8 log text to CP1251 for XP editors; invalid-UTF-8 input is
 * passed through unchanged (already CP1251) to avoid double conversion. */
/* Convert UTF-8 sequences to CP1251 for XP editors, tolerating mixed
 * UTF-8/CP1251 input: valid UTF-8 chars are converted, invalid bytes (already
 * CP1251) are copied through as-is.  No double conversion, no OEM/CP866. */
static std::string ServerUtf8ToCp1251(const char* s)
{
    if (s == NULL || s[0] == 0)
    {
        return std::string();
    }
    std::string out;
    size_t len = strlen(s);
    size_t i = 0;
    while (i < len)
    {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80)
        {
            out.push_back((char)c);
            ++i;
            continue;
        }
        size_t need = 0;
        unsigned int cp = 0;
        if ((c & 0xE0) == 0xC0) { need = 1; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { need = 2; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { need = 3; cp = c & 0x07; }
        bool valid = (need > 0 && i + need < len);
        if (valid)
        {
            for (size_t k = 1; k <= need; ++k)
            {
                unsigned char cc = (unsigned char)s[i + k];
                if ((cc & 0xC0) != 0x80) { valid = false; break; }
                cp = (cp << 6) | (cc & 0x3F);
            }
        }
        if (valid)
        {
            if ((need == 1 && cp < 0x80u) ||
                (need == 2 && cp < 0x800u) ||
                (need == 3 && cp < 0x10000u) ||
                (cp >= 0xD800u && cp <= 0xDFFFu) ||
                cp > 0xFFFFu)
            {
                valid = false;
            }
        }
        if (valid)
        {
            WCHAR w = (WCHAR)cp;
            char mb[8];
            int n = WideCharToMultiByte(1251, 0, &w, 1, mb, sizeof(mb), NULL, NULL);
            if (n > 0)
            {
                out.append(mb, (size_t)n);
            }
            else
            {
                out.push_back('?');
            }
            i += need + 1;
        }
        else
        {
            /* Not valid UTF-8: treat the byte as raw CP1251 and keep it. */
            out.push_back((char)c);
            ++i;
        }
    }
    return out;
}

static void LogMessage(int level, const char* format, ...)
{
    if (level > g_logLevel)
    {
        return;
    }

    char message[1800];
    va_list args;
    va_start(args, format);
    _vsnprintf(message, sizeof(message) - 1, format, args);
    va_end(args);
    message[sizeof(message) - 1] = 0;

    const char* levelName = "INFO";
    if (level == LOG_ERROR)
    {
        levelName = "ERROR";
    }
    else if (level == LOG_WARN)
    {
        levelName = "WARN";
    }
    else if (level == LOG_DEBUG)
    {
        levelName = "DEBUG";
    }

    SYSTEMTIME st;
    GetLocalTime(&st);

    char line[2048];
    _snprintf(line, sizeof(line) - 1,
              "%04u-%02u-%02u %02u:%02u:%02u.%03u [%s] %s",
              (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
              (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond,
              (unsigned)st.wMilliseconds, levelName, message);
    line[sizeof(line) - 1] = 0;

    std::string logLine(line);

    EnterCriticalSection(&g_logLock);
    if (g_logHandle != INVALID_HANDLE_VALUE)
    {
        std::string outputLine = logLine;
        outputLine += "\r\n";
        DWORD written = 0;
        SetFilePointer(g_logHandle, 0, NULL, FILE_END);
        WriteFile(g_logHandle, outputLine.c_str(), (DWORD)outputLine.size(), &written, NULL);
        FlushFileBuffers(g_logHandle);
    }
    if (g_consoleMode)
    {
        fprintf(stdout, "%s\n", line);
        fflush(stdout);
    }
    else
    {
        OutputDebugStringA(line);
        OutputDebugStringA("\n");
    }
    LeaveCriticalSection(&g_logLock);
}

static void LogFlush()
{
    EnterCriticalSection(&g_logLock);
    if (g_logHandle != INVALID_HANDLE_VALUE)
    {
        SetFilePointer(g_logHandle, 0, NULL, FILE_END);
        FlushFileBuffers(g_logHandle);
    }
    if (g_consoleMode)
    {
        fflush(stdout);
    }
    LeaveCriticalSection(&g_logLock);
}

/* Rate-limited logging: emit at most once per intervalMs per key, and report
 * how many identical messages were suppressed in between.  Prevents a broken
 * OPC server from filling the disk while keeping one summary per interval. */
static void LogThrottled(const char* key, DWORD intervalMs, int level,
                         const char* format, ...)
{
    DWORD now = GetTickCount();
    bool emit = false;
    unsigned int skipped = 0;
    std::string message;

    char buffer[1500];
    va_list args;
    va_start(args, format);
    _vsnprintf(buffer, sizeof(buffer) - 1, format, args);
    va_end(args);
    buffer[sizeof(buffer) - 1] = 0;
    message = buffer;

    EnterCriticalSection(&g_throttleLock);
    static std::map<std::string, DWORD> lastEmit;
    static std::map<std::string, unsigned int> suppressed;
    DWORD last = lastEmit[key];
    if (last == 0 || (DWORD)(now - last) >= intervalMs)
    {
        lastEmit[key] = now;
        skipped = suppressed[key];
        suppressed[key] = 0;
        emit = true;
    }
    else
    {
        ++suppressed[key];
    }
    LeaveCriticalSection(&g_throttleLock);

    if (emit)
    {
        if (skipped > 0)
        {
            LogMessage(level, "%s (suppressed %u similar)", message.c_str(), skipped);
        }
        else
        {
            LogMessage(level, "%s", message.c_str());
        }
    }
}

/* ------------------------------------------------------------------ */
/* Session cancellation / shutdown helpers                             */
/* ------------------------------------------------------------------ */

static const char* ComOpName(LONG op)
{
    switch (op)
    {
    case 1: return "AddItems";
    case 2: return "SetActiveState";
    case 3: return "Browse";
    case 4: return "RemoveItems";
    case 5: return "Init/Shutdown";
    default: return "none";
    }
}

static bool IsStopRequested()
{
    if (InterlockedCompareExchange(&g_stop, 0, 0) != 0)
    {
        return true;
    }
    if (g_stopEvent != NULL &&
        WaitForSingleObject(g_stopEvent, 0) == WAIT_OBJECT_0)
    {
        return true;
    }
    return false;
}

static bool IsSocketDisconnected(SOCKET s)
{
    if (s == INVALID_SOCKET)
    {
        return true;
    }
    fd_set readSet;
    FD_ZERO(&readSet);
    FD_SET(s, &readSet);
    timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    int ready = select(0, &readSet, NULL, NULL, &tv);
    if (ready > 0 && FD_ISSET(s, &readSet))
    {
        char c = 0;
        int n = recv(s, &c, 1, MSG_PEEK);
        if (n == 0)
        {
            return true; /* orderly shutdown by peer */
        }
        if (n < 0)
        {
            int err = WSAGetLastError();
            if (err != WSAEWOULDBLOCK)
            {
                return true;
            }
        }
    }
    return false;
}

/* True when a batch/COM loop belonging to `generation` must stop now. */
static bool IsSessionCancelled(LONG generation)
{
    if (IsStopRequested())
    {
        return true;
    }
    if (InterlockedCompareExchange(&g_sessionDead, 0, 0) != 0)
    {
        return true;
    }
    if (generation > 0)
    {
        LONG current = InterlockedCompareExchange(
            (volatile LONG*)&g_connectionGeneration, 0, 0);
        if (current != generation)
        {
            return true;
        }
    }
    SOCKET s = g_activeSocket;
    if (s == INVALID_SOCKET)
    {
        return true;
    }
    if (IsSocketDisconnected(s))
    {
        InterlockedExchange(&g_sessionDead, 1);
        return true;
    }
    return false;
}

/* True when an in-progress Browse must stop (stop requested, session dead,
 * or the connection generation it belongs to is gone).  Warmup browses run
 * with generation 0 and are only cancelled by stop/shutdown. */
static bool IsBrowseCancelled()
{
    if (IsStopRequested())
    {
        return true;
    }
    if (InterlockedCompareExchange(&g_sessionDead, 0, 0) != 0)
    {
        return true;
    }
    LONG gen = InterlockedCompareExchange(&g_browseGeneration, 0, 0);
    if (gen > 0)
    {
        LONG cur = InterlockedCompareExchange(
            (volatile LONG*)&g_connectionGeneration, 0, 0);
        if (cur != gen)
        {
            return true;
        }
    }
    return false;
}

/* Sleep that wakes early on cancel; returns false if cancelled. */
static bool CancelSleep(DWORD ms, LONG generation)
{
    DWORD start = GetTickCount();
    for (;;)
    {
        if (IsSessionCancelled(generation))
        {
            return false;
        }
        DWORD elapsed = GetTickCount() - start;
        if (elapsed >= ms)
        {
            return !IsSessionCancelled(generation);
        }
        DWORD remain = ms - elapsed;
        DWORD step = (remain > 100u) ? 100u : remain;
        Sleep(step);
    }
}

static void SetComOp(LONG op, LONG batchStart, LONG batchEnd)
{
    InterlockedExchange(&g_comOpStart, (LONG)GetTickCount());
    InterlockedExchange(&g_comBatchStart, batchStart);
    InterlockedExchange(&g_comBatchEnd, batchEnd);
    InterlockedExchange(&g_comOp, op);
}

/* ------------------------------------------------------------------ */
/* Token filters for BrowseBranchFilter / BrowseExcludeBranches        */
/* ------------------------------------------------------------------ */

static void SplitTokens(const std::string& list, std::vector<std::string>& out)
{
    out.clear();
    std::string cur;
    for (size_t i = 0; i <= list.size(); ++i)
    {
        char c = (i < list.size()) ? list[i] : ';';
        if (c == ';' || c == ',')
        {
            if (!cur.empty())
            {
                out.push_back(cur);
                cur.clear();
            }
        }
        else
        {
            cur.push_back(c);
        }
    }
}

static std::string AsciiLower(const std::string& s)
{
    std::string r = s;
    for (size_t i = 0; i < r.size(); ++i)
    {
        if (r[i] >= 'A' && r[i] <= 'Z')
        {
            r[i] = (char)(r[i] - 'A' + 'a');
        }
    }
    return r;
}

static bool ContainsTokenNoCase(const std::string& hay, const std::string& needle)
{
    if (needle.empty())
    {
        return false;
    }
    std::string h = AsciiLower(hay);
    std::string n = AsciiLower(needle);
    return h.find(n) != std::string::npos;
}

static bool ItemExcluded(const TunnelBrowseItem& item,
                         const std::vector<std::string>& excludes)
{
    for (size_t e = 0; e < excludes.size(); ++e)
    {
        if (ContainsTokenNoCase(item.itemId, excludes[e]))
        {
            return true;
        }
        for (size_t s = 0; s < item.pathSegments.size(); ++s)
        {
            if (ContainsTokenNoCase(item.pathSegments[s], excludes[e]))
            {
                return true;
            }
        }
    }
    return false;
}

static bool TagExcluded(const std::string& tagId,
                        const std::vector<std::string>& excludes)
{
    for (size_t e = 0; e < excludes.size(); ++e)
    {
        if (ContainsTokenNoCase(tagId, excludes[e]))
        {
            return true;
        }
    }
    return false;
}

static bool TagMatchesIncludes(const std::string& tagId,
                               const std::vector<std::string>& includes)
{
    if (includes.empty())
    {
        return true;
    }
    for (size_t f = 0; f < includes.size(); ++f)
    {
        if (ContainsTokenNoCase(tagId, includes[f]))
        {
            return true;
        }
    }
    return false;
}

/* Ensure a server-side string is valid UTF-8.  If it came from an ANSI/
 * CP1251 source (ini value or a Zond name), convert it once CP1251 -> UTF-8.
 * Valid UTF-8 is left untouched (no double conversion). */
static void NormalizeServerUtf8(std::string& s)
{
    if (s.empty())
    {
        return;
    }
    if (ServerIsValidUtf8(s.data(), s.size()))
    {
        return;
    }
    int wlen = MultiByteToWideChar(1251, 0, s.data(), (int)s.size(), NULL, 0);
    if (wlen <= 0)
    {
        return;
    }
    std::vector<WCHAR> wide((size_t)wlen);
    if (MultiByteToWideChar(1251, 0, s.data(), (int)s.size(), &wide[0], wlen) <= 0)
    {
        return;
    }
    int ulen = WideCharToMultiByte(CP_UTF8, 0, &wide[0], wlen, NULL, 0, NULL, NULL);
    if (ulen <= 0)
    {
        return;
    }
    std::string out((size_t)ulen, '\0');
    WideCharToMultiByte(CP_UTF8, 0, &wide[0], wlen, &out[0], ulen, NULL, NULL);
    s.swap(out);
}

static void NormalizeBrowseItemsUtf8(std::vector<TunnelBrowseItem>& items)
{
    for (size_t i = 0; i < items.size(); ++i)
    {
        NormalizeServerUtf8(items[i].itemId);
        NormalizeServerUtf8(items[i].browseName);
        for (size_t j = 0; j < items[i].pathSegments.size(); ++j)
        {
            NormalizeServerUtf8(items[i].pathSegments[j]);
        }
    }
}

static std::string TrimItemId(const std::string& s)
{
    size_t a = 0;
    size_t b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n'))
    {
        ++a;
    }
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' ||
                     s[b - 1] == '\r' || s[b - 1] == '\n' ||
                     s[b - 1] == ',' || s[b - 1] == ';'))
    {
        --b;
    }
    return s.substr(a, b - a);
}

static std::string NormalizeItemKey(const std::string& s)
{
    std::string t = s;
    NormalizeServerUtf8(t);
    return AsciiLower(TrimItemId(t));
}

static bool WildcardMatchNoCase(const std::string& text, const std::string& pattern)
{
    std::string t = AsciiLower(text);
    std::string p = AsciiLower(pattern);
    size_t ti = 0;
    size_t pi = 0;
    size_t star = std::string::npos;
    size_t mark = 0;
    while (ti < t.size())
    {
        if (pi < p.size() && (p[pi] == '?' || p[pi] == t[ti]))
        {
            ++ti;
            ++pi;
        }
        else if (pi < p.size() && p[pi] == '*')
        {
            star = pi++;
            mark = ti;
        }
        else if (star != std::string::npos)
        {
            pi = star + 1;
            ti = ++mark;
        }
        else
        {
            return false;
        }
    }
    while (pi < p.size() && p[pi] == '*')
    {
        ++pi;
    }
    return pi == p.size();
}

static bool IsItemExcluded(const std::string& itemId,
                           bool* matchedExact, bool* matchedPattern)
{
    if (matchedExact != NULL) { *matchedExact = false; }
    if (matchedPattern != NULL) { *matchedPattern = false; }
    std::string key = NormalizeItemKey(itemId);
    if (!key.empty() &&
        (g_excludeItems.find(key) != g_excludeItems.end() ||
         g_excludeFromFile.find(key) != g_excludeFromFile.end()))
    {
        if (matchedExact != NULL) { *matchedExact = true; }
        return true;
    }
    for (size_t i = 0; i < g_excludeItemPatterns.size(); ++i)
    {
        const std::string& p = g_excludeItemPatterns[i];
        bool hit = (p.find('*') != std::string::npos ||
                    p.find('?') != std::string::npos)
                       ? WildcardMatchNoCase(itemId, p)
                       : ContainsTokenNoCase(itemId, p);
        if (hit)
        {
            if (matchedPattern != NULL) { *matchedPattern = true; }
            return true;
        }
    }
    return false;
}

/* Canonical ItemIDs that the last Browse pass excluded, remembered so that
 * Subscribe applies exactly the same exclusions (including path-based
 * BrowseExcludeBranches that cannot be derived from the ItemID alone). */
static std::map<std::string, bool> g_excludedBranchIds;
static std::map<std::string, bool> g_excludedItemIds;

static void RebuildExcludedIdSets(const std::vector<TunnelBrowseItem>& items)
{
    g_excludedBranchIds.clear();
    g_excludedItemIds.clear();
    std::vector<std::string> excludes;
    SplitTokens(g_config.browseExcludeBranches, excludes);
    for (size_t i = 0; i < items.size(); ++i)
    {
        std::string key = NormalizeItemKey(items[i].itemId);
        if (key.empty())
        {
            continue;
        }
        if (ItemExcluded(items[i], excludes))
        {
            g_excludedBranchIds[key] = true;
            continue;
        }
        bool exact = false;
        bool pattern = false;
        if (IsItemExcluded(items[i].itemId, &exact, &pattern))
        {
            g_excludedItemIds[key] = true;
        }
    }
    LogMessage(LOG_INFO,
               "Excluded ItemID cache rebuilt: branch=%lu item=%lu",
               (unsigned long)g_excludedBranchIds.size(),
               (unsigned long)g_excludedItemIds.size());
}

static LONG BeginSubscriptionTransition()
{
    EnterCriticalSection(&g_socketLock);
    LONG generation = InterlockedIncrement(
        (volatile LONG*)&g_subscriptionGeneration);
    InterlockedExchange((volatile LONG*)&g_clientSubscribed, 0);
    LeaveCriticalSection(&g_socketLock);
    return generation;
}

static void SetClientSubscribed(LONG value)
{
    EnterCriticalSection(&g_socketLock);
    InterlockedExchange((volatile LONG*)&g_clientSubscribed, value);
    LeaveCriticalSection(&g_socketLock);
}

static void ResolveAppPaths()
{
    char modulePath[MAX_PATH];
    modulePath[0] = 0;
    GetModuleFileNameA(NULL, modulePath, sizeof(modulePath) - 1);
    modulePath[sizeof(modulePath) - 1] = 0;

    char fullPath[1024];
    fullPath[0] = 0;
    DWORD fullLength = GetFullPathNameA(modulePath, sizeof(fullPath) - 1,
                                        fullPath, NULL);
    if (fullLength == 0 || fullLength >= sizeof(fullPath))
    {
        strncpy(fullPath, modulePath, sizeof(fullPath) - 1);
        fullPath[sizeof(fullPath) - 1] = 0;
    }

    std::string full(fullPath);
    std::string::size_type pos = full.find_last_of("\\/");
    if (pos == std::string::npos)
    {
        g_appDir = ".";
    }
    else
    {
        g_appDir = full.substr(0, pos);
    }
    g_iniPath = g_appDir + "\\server.ini";
    g_logPath = g_appDir + "\\TunnelServer.log";
}

static int ReadIniInt(const char* section, const char* key, int defaultValue)
{
    return (int)GetPrivateProfileIntA(section, key, defaultValue, g_iniPath.c_str());
}

static std::string ReadIniString(const char* section, const char* key,
                                 const char* defaultValue)
{
    char buffer[1024];
    buffer[0] = 0;
    GetPrivateProfileStringA(section, key, defaultValue, buffer,
                             sizeof(buffer) - 1, g_iniPath.c_str());
    buffer[sizeof(buffer) - 1] = 0;
    return std::string(buffer);
}

static void LoadConfig()
{
    g_config.port = ReadIniInt("Server", "Port", 9000);
    if (g_config.port < 1 || g_config.port > 65535)
    {
        g_config.port = 9000;
    }

    g_config.opcProgId = ReadIniString("Server", "OpcProgId", "OPC.Sample");
    if (g_config.opcProgId.empty())
    {
        g_config.opcProgId = "OPC.Sample";
    }

    int updateRate = ReadIniInt("Server", "UpdateRate", 1000);
    if (updateRate < 1)
    {
        updateRate = 1;
    }
    g_config.updateRate = (DWORD)updateRate;

    std::string deadbandText = ReadIniString("Server", "Deadband", "0");
    g_config.deadband = (float)atof(deadbandText.c_str());
    if (g_config.deadband < 0.0f)
    {
        g_config.deadband = 0.0f;
    }
    if (g_config.deadband > 100.0f)
    {
        g_config.deadband = 100.0f;
    }

    g_config.logLevel = ReadIniInt("Server", "LogLevel", LOG_INFO);
    if (g_config.logLevel < LOG_ERROR)
    {
        g_config.logLevel = LOG_ERROR;
    }
    if (g_config.logLevel > LOG_DEBUG)
    {
        g_config.logLevel = LOG_DEBUG;
    }
    g_logLevel = g_config.logLevel;

    int cacheSec = ReadIniInt("Server", "BrowseCacheTtlSec", 600);
    if (cacheSec < 0)
    {
        cacheSec = 0;
    }
    g_config.browseCacheTtlMs = (DWORD)cacheSec * 1000u;

    int batchSize = ReadIniInt("Server", "SubscribeBatchSize", 2000);
    if (batchSize < 1)
    {
        batchSize = 2000;
    }
    g_config.subscribeBatchSize = (unsigned int)batchSize;

    int batchDelay = ReadIniInt("Server", "SubscribeBatchDelayMs", 20);
    if (batchDelay < 0)
    {
        batchDelay = 0;
    }
    g_config.subscribeBatchDelayMs = (unsigned int)batchDelay;

    g_config.browseBranchFilter = ReadIniString("Server", "BrowseBranchFilter", "");
    NormalizeServerUtf8(g_config.browseBranchFilter);
    int maxItems = ReadIniInt("Server", "BrowseMaxItems", 500000);
    if (maxItems < 1)
    {
        maxItems = 500000;
    }
    g_config.browseMaxItems = (unsigned int)maxItems;

    g_config.subscribeMode = ReadIniString("Server", "SubscribeMode", "all");
    if (g_config.subscribeMode != "all" &&
        g_config.subscribeMode != "filtered" &&
        g_config.subscribeMode != "demand")
    {
        g_config.subscribeMode = "all";
    }

    g_config.browseOnConnect = ReadIniInt("Server", "BrowseOnConnect", 0) != 0;

    g_config.browseExcludeBranches = ReadIniString("Server", "BrowseExcludeBranches", "");
    NormalizeServerUtf8(g_config.browseExcludeBranches);

    int subMax = ReadIniInt("Server", "SubscribeMaxItems", 0);
    if (subMax < 0)
    {
        subMax = 0;
    }
    g_config.subscribeMaxItems = (unsigned int)subMax;

    g_config.excludeItems = ReadIniString("Server", "ExcludeItems", "");
    g_config.excludeItemPatterns = ReadIniString("Server", "ExcludeItemPatterns", "");
    g_config.excludeItemsFile = ReadIniString("Server", "ExcludeItemsFile", "");

    g_excludeItems.clear();
    g_excludeFromFile.clear();
    g_excludeItemPatterns.clear();

    {
        std::vector<std::string> items;
        SplitTokens(g_config.excludeItems, items);
        for (size_t i = 0; i < items.size(); ++i)
        {
            std::string key = NormalizeItemKey(items[i]);
            if (!key.empty())
            {
                g_excludeItems[key] = true;
            }
        }
    }
    {
        std::vector<std::string> patterns;
        SplitTokens(g_config.excludeItemPatterns, patterns);
        for (size_t i = 0; i < patterns.size(); ++i)
        {
            std::string p = TrimItemId(patterns[i]);
            NormalizeServerUtf8(p);
            if (!p.empty())
            {
                g_excludeItemPatterns.push_back(p);
            }
        }
    }
    if (!g_config.excludeItemsFile.empty())
    {
        std::string path = g_config.excludeItemsFile;
        if (path.size() > 1 && path[1] != ':' && path[0] != '\\' && path[0] != '/')
        {
            path = g_appDir + "\\" + path;
        }
        FILE* f = fopen(path.c_str(), "rb");
        if (f != NULL)
        {
            char line[4096];
            while (fgets(line, sizeof(line), f) != NULL)
            {
                std::string s(line);
                /* Strip possible UTF-8 BOM on first line. */
                if (s.size() >= 3 &&
                    (unsigned char)s[0] == 0xEF &&
                    (unsigned char)s[1] == 0xBB &&
                    (unsigned char)s[2] == 0xBF)
                {
                    s.erase(0, 3);
                }
                s = TrimItemId(s);
                if (s.empty() || s[0] == ';' || s[0] == '#')
                {
                    continue;
                }
                /* Allow inline trailing comments after whitespace + ';'/'#'. */
                size_t cpos = s.find(" ;");
                if (cpos == std::string::npos) { cpos = s.find("\t;"); }
                if (cpos == std::string::npos) { cpos = s.find(" #"); }
                if (cpos != std::string::npos) { s = TrimItemId(s.substr(0, cpos)); }
                std::string key = NormalizeItemKey(s);
                if (!key.empty())
                {
                    g_excludeFromFile[key] = true;
                }
            }
            fclose(f);
            LogMessage(LOG_INFO, "ExcludeItemsFile loaded: %s (%lu unique ItemIDs)",
                       path.c_str(), (unsigned long)g_excludeFromFile.size());
        }
        else
        {
            LogMessage(LOG_INFO, "ExcludeItemsFile not found (ignored): %s", path.c_str());
        }
    }
    LogMessage(LOG_INFO,
               "Exclusions loaded: exact=%lu (+file=%lu) patterns=%lu excludeBranches='%s'",
               (unsigned long)g_excludeItems.size(),
               (unsigned long)g_excludeFromFile.size(),
               (unsigned long)g_excludeItemPatterns.size(),
               g_config.browseExcludeBranches.c_str());
}

static bool InitLogging()
{
    g_logHandle = CreateFileA(g_logPath.c_str(), FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_logHandle == INVALID_HANDLE_VALUE)
    {
        LogMessage(LOG_WARN, "Cannot open log file: %s (error=%lu)",
                   g_logPath.c_str(), (unsigned long)GetLastError());
        return false;
    }
    /* UTF-8 without BOM; rotate any existing log at startup so old CP1251 /
     * BOM content is never mixed with new UTF-8 lines. */
    DWORD fileSize = GetFileSize(g_logHandle, NULL);
    if (fileSize > 0)
    {
        CloseHandle(g_logHandle);
        g_logHandle = INVALID_HANDLE_VALUE;
        std::string oldPath = g_logPath + ".old";
        DeleteFileA(oldPath.c_str());
        if (!MoveFileA(g_logPath.c_str(), oldPath.c_str()))
        {
            DeleteFileA(g_logPath.c_str());
        }
        g_logHandle = CreateFileA(g_logPath.c_str(), FILE_APPEND_DATA,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                  OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (g_logHandle == INVALID_HANDLE_VALUE)
        {
            return false;
        }
    }
    LogMessage(LOG_INFO, "Log opened: %s (share=read, utf-8)", g_logPath.c_str());
    LogFlush();
    return true;
}

static void ShutdownLogging()
{
    EnterCriticalSection(&g_logLock);
    if (g_logHandle != INVALID_HANDLE_VALUE)
    {
        SetFilePointer(g_logHandle, 0, NULL, FILE_END);
        FlushFileBuffers(g_logHandle);
        CloseHandle(g_logHandle);
        g_logHandle = INVALID_HANDLE_VALUE;
    }
    LeaveCriticalSection(&g_logLock);
}

static BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType)
{
    switch (ctrlType)
    {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        InterlockedExchange(&g_stop, 1);
        if (g_stopEvent != NULL)
        {
            SetEvent(g_stopEvent);
        }
        InterlockedExchange(&g_sessionDead, 1);
        if (g_activeSocket != INVALID_SOCKET)
        {
            shutdown(g_activeSocket, SD_BOTH);
        }
        if (g_listenSocket != INVALID_SOCKET)
        {
            shutdown(g_listenSocket, SD_BOTH);
        }
        return TRUE;
    default:
        return FALSE;
    }
}

static bool StopServiceAndWait(SC_HANDLE service, DWORD timeoutMs)
{
    SERVICE_STATUS status;
    ZeroMemory(&status, sizeof(status));
    if (!ControlService(service, SERVICE_CONTROL_STOP, &status))
    {
        DWORD err = GetLastError();
        if (err != ERROR_SERVICE_NOT_ACTIVE)
        {
            LogMessage(LOG_WARN, "ControlService(STOP) failed: %lu", (unsigned long)err);
        }
        return err == ERROR_SERVICE_NOT_ACTIVE;
    }

    DWORD start = GetTickCount();
    for (;;)
    {
        if (!QueryServiceStatus(service, &status))
        {
            return false;
        }
        if (status.dwCurrentState == SERVICE_STOPPED)
        {
            return true;
        }
        if (GetTickCount() - start >= timeoutMs)
        {
            return false;
        }
        Sleep(200);
    }
}

static bool InstallService()
{
    char modulePath[MAX_PATH];
    modulePath[0] = 0;
    GetModuleFileNameA(NULL, modulePath, sizeof(modulePath) - 1);
    modulePath[sizeof(modulePath) - 1] = 0;

    std::string binaryPath = "\"";
    binaryPath += modulePath;
    binaryPath += "\" --service";

    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (scm == NULL)
    {
        LogMessage(LOG_ERROR, "OpenSCManagerA failed: %lu", (unsigned long)GetLastError());
        return false;
    }

    SC_HANDLE existing = OpenServiceA(scm, SERVER_SERVICE_NAME, SERVICE_ALL_ACCESS);
    if (existing != NULL)
    {
        bool stopped = StopServiceAndWait(existing, 20000);
        BOOL changed = ChangeServiceConfigA(existing, SERVICE_NO_CHANGE, SERVICE_AUTO_START,
                                            SERVICE_NO_CHANGE, binaryPath.c_str(),
                                            NULL, NULL, NULL, NULL, NULL, NULL);
        DWORD changeError = GetLastError();
        CloseServiceHandle(existing);
        CloseServiceHandle(scm);
        if (!changed)
        {
            LogMessage(LOG_ERROR, "ChangeServiceConfigA failed: %lu",
                       (unsigned long)changeError);
            return false;
        }
        LogMessage(LOG_INFO, "Service updated to '%s' (stopped=%s)",
                   binaryPath.c_str(), stopped ? "yes" : "no");
        return true;
    }

    SC_HANDLE service = CreateServiceA(scm,
                                       SERVER_SERVICE_NAME,
                                       SERVER_DISPLAY_NAME,
                                       SERVICE_ALL_ACCESS,
                                       SERVICE_WIN32_OWN_PROCESS,
                                       SERVICE_AUTO_START,
                                       SERVICE_ERROR_NORMAL,
                                       binaryPath.c_str(),
                                       NULL, NULL, NULL, NULL, NULL);
    if (service == NULL)
    {
        DWORD err = GetLastError();
        LogMessage(LOG_ERROR, "CreateServiceA failed: %lu", (unsigned long)err);
        CloseServiceHandle(scm);
        return false;
    }

    CloseServiceHandle(service);
    CloseServiceHandle(scm);
    LogMessage(LOG_INFO, "Service installed: %s", SERVER_SERVICE_NAME);
    return true;
}

static bool UninstallService()
{
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm == NULL)
    {
        LogMessage(LOG_ERROR, "OpenSCManagerA failed: %lu", (unsigned long)GetLastError());
        return false;
    }

    SC_HANDLE service = OpenServiceA(scm, SERVER_SERVICE_NAME,
                                     DELETE | SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (service == NULL)
    {
        DWORD err = GetLastError();
        LogMessage(LOG_ERROR, "OpenServiceA failed: %lu", (unsigned long)err);
        CloseServiceHandle(scm);
        return false;
    }

    bool stopped = StopServiceAndWait(service, 20000);
    BOOL ok = DeleteService(service);
    DWORD err = GetLastError();
    CloseServiceHandle(service);
    CloseServiceHandle(scm);

    if (!ok)
    {
        LogMessage(LOG_ERROR, "DeleteService failed: %lu", (unsigned long)err);
        return false;
    }
    LogMessage(LOG_INFO, "Service removed: %s (stopped=%s)",
               SERVER_SERVICE_NAME, stopped ? "yes" : "no");
    return true;
}

static void ReportServiceStatus(DWORD currentState, DWORD exitCode, DWORD waitHint)
{
    if (g_statusHandle == NULL)
    {
        return;
    }
    ZeroMemory(&g_serviceStatus, sizeof(g_serviceStatus));
    g_serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_serviceStatus.dwCurrentState = currentState;
    g_serviceStatus.dwControlsAccepted =
        (currentState == SERVICE_RUNNING) ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    g_serviceStatus.dwWin32ExitCode = exitCode;
    g_serviceStatus.dwWaitHint = waitHint;
    if (currentState == SERVICE_START_PENDING || currentState == SERVICE_STOP_PENDING)
    {
        g_serviceStatus.dwCheckPoint =
            (DWORD)InterlockedIncrement((volatile LONG*)&g_statusCheckpoint);
    }
    else
    {
        g_serviceStatus.dwCheckPoint = 0;
        InterlockedExchange(&g_statusCheckpoint, 0);
    }
    SetServiceStatus(g_statusHandle, &g_serviceStatus);
}

static void WINAPI ServiceCtrlHandler(DWORD controlCode)
{
    if (controlCode == SERVICE_CONTROL_STOP || controlCode == SERVICE_CONTROL_SHUTDOWN)
    {
        InterlockedExchange(&g_stop, 1);
        if (g_stopEvent != NULL)
        {
            SetEvent(g_stopEvent);
        }
        InterlockedExchange(&g_sessionDead, 1);
        /* Wake blocking recv/send/select: shutdown() is safe to call from
         * another thread and does not free the socket handle. */
        SOCKET active = g_activeSocket;
        if (active != INVALID_SOCKET)
        {
            shutdown(active, SD_BOTH);
        }
        SOCKET listener = g_listenSocket;
        if (listener != INVALID_SOCKET)
        {
            shutdown(listener, SD_BOTH);
        }
        ReportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 30000);
    }
    else if (controlCode == SERVICE_CONTROL_INTERROGATE)
    {
        SetServiceStatus(g_statusHandle, &g_serviceStatus);
    }
}

static bool SendToClient(unsigned char msgType, const TunnelBytes& payload,
                         bool requireSubscription)
{
    bool result = false;
    EnterCriticalSection(&g_socketLock);
    if (g_activeSocket == INVALID_SOCKET)
    {
        LogMessage(LOG_DEBUG,
                   "Drop send type=%u(%s): no active client (payload=%lu bytes)",
                   (unsigned int)msgType, TunnelMessageName(msgType),
                   (unsigned long)payload.size());
    }
    else if (InterlockedCompareExchange(&g_sessionDead, 0, 0) != 0)
    {
        LogThrottled("send-dead-session", 5000, LOG_DEBUG,
                     "Drop send type=%u(%s): session already dead (payload=%lu bytes)",
                     (unsigned int)msgType, TunnelMessageName(msgType),
                     (unsigned long)payload.size());
    }
    else if (requireSubscription &&
             InterlockedCompareExchange((volatile LONG*)&g_clientSubscribed, 1, 1) == 0)
    {
        LogMessage(LOG_WARN,
                   "Drop send type=%u(%s): client subscription inactive (generation=%ld, payload=%lu bytes)",
                   (unsigned int)msgType, TunnelMessageName(msgType),
                   (long)InterlockedCompareExchange((volatile LONG*)&g_subscriptionGeneration, 0, 0),
                   (unsigned long)payload.size());
    }
    else
    {
        result = TunnelSendFrame(g_activeSocket, msgType, payload, &g_stop);
        if (!result)
        {
            DWORD sendError = (DWORD)WSAGetLastError();
            InterlockedExchange(&g_sessionDead, 1);
            LogThrottled("send-frame-fail", 5000, LOG_WARN,
                         "send frame type=%u(%s) failed: socket error=%lu, payload=%lu bytes; marking session dead",
                         (unsigned int)msgType, TunnelMessageName(msgType),
                         (unsigned long)sendError,
                         (unsigned long)payload.size());
            shutdown(g_activeSocket, SD_BOTH);
        }
        else
        {
            LogMessage(msgType == MSG_HEARTBEAT ? LOG_DEBUG : LOG_INFO,
                       "Send frame type=%u(%s) payload=%lu bytes (connection=%ld, subscribed=%ld)",
                       (unsigned int)msgType, TunnelMessageName(msgType),
                       (unsigned long)payload.size(),
                       (long)InterlockedCompareExchange((volatile LONG*)&g_connectionGeneration, 0, 0),
                       (long)InterlockedCompareExchange((volatile LONG*)&g_clientSubscribed, 0, 0));
        }
    }
    LeaveCriticalSection(&g_socketLock);
    return result;
}

/* Отправка данных подписки с проверкой поколения: кадр, построенный
   callback-ом старой подписки, не должен попасть в новое соединение. */
static bool SendDataChange(const TunnelBytes& payload, LONG generation)
{
    bool result = false;
    EnterCriticalSection(&g_socketLock);
    if (g_activeSocket == INVALID_SOCKET)
    {
        LogMessage(LOG_DEBUG,
                   "Drop data change: no active client (callback generation=%ld, payload=%lu bytes)",
                   generation, (unsigned long)payload.size());
    }
    else if (InterlockedCompareExchange(&g_sessionDead, 0, 0) != 0)
    {
        LogThrottled("datachange-dead-session", 5000, LOG_DEBUG,
                     "Drop data change: session dead (callback generation=%ld, payload=%lu bytes)",
                     generation, (unsigned long)payload.size());
    }
    else if (InterlockedCompareExchange((volatile LONG*)&g_clientSubscribed, 1, 1) == 0)
    {
        LogThrottled("datachange-unsubscribed", 5000, LOG_WARN,
                     "Drop data change: client subscription inactive (callback generation=%ld, payload=%lu bytes)",
                     generation, (unsigned long)payload.size());
    }
    else
    {
        LONG currentGeneration = InterlockedCompareExchange(
            (volatile LONG*)&g_subscriptionGeneration, 0, 0);
        if (currentGeneration != generation)
        {
            LogThrottled("datachange-stale", 5000, LOG_INFO,
                         "Drop stale data change: callback generation=%ld current=%ld payload=%lu bytes",
                         generation, currentGeneration, (unsigned long)payload.size());
        }
        else
        {
            result = TunnelSendFrame(g_activeSocket, MSG_DATA_CHANGE, payload, &g_stop);
            if (!result)
            {
                DWORD sendError = (DWORD)WSAGetLastError();
                InterlockedExchange(&g_sessionDead, 1);
                LogThrottled("datachange-send-fail", 5000, LOG_WARN,
                             "send frame type=%u(%s) failed: socket error=%lu, payload=%lu bytes, generation=%ld; marking session dead",
                             (unsigned int)MSG_DATA_CHANGE,
                             TunnelMessageName(MSG_DATA_CHANGE),
                             (unsigned long)sendError, (unsigned long)payload.size(),
                             generation);
                shutdown(g_activeSocket, SD_BOTH);
            }
            else
            {
                LogMessage(LOG_DEBUG,
                           "Sent data change payload=%lu bytes generation=%ld",
                           (unsigned long)payload.size(), generation);
            }
        }
    }
    LeaveCriticalSection(&g_socketLock);
    return result;
}

class OpcEngine;

class TunnelDataCallback : public IOPCDataCallback
{
public:
    TunnelDataCallback(OpcEngine* engine);
    virtual ~TunnelDataCallback();

    STDMETHODIMP QueryInterface(REFIID riid, void** ppvObject);
    STDMETHODIMP_(ULONG) AddRef();
    STDMETHODIMP_(ULONG) Release();

    STDMETHODIMP OnDataChange(DWORD dwTransid, OPCHANDLE hGroup,
                              HRESULT hrMasterquality, HRESULT hrMastererror,
                              DWORD dwCount, OPCHANDLE* phClientItems,
                              VARIANT* pvValues, WORD* pwQualities,
                              FILETIME* pftTimeStamps, HRESULT* pErrors);
    STDMETHODIMP OnReadComplete(DWORD dwTransid, OPCHANDLE hGroup,
                                HRESULT hrMasterquality, HRESULT hrMastererror,
                                DWORD dwCount, OPCHANDLE* phClientItems,
                                VARIANT* pvValues, WORD* pwQualities,
                                FILETIME* pftTimeStamps, HRESULT* pErrors);
    STDMETHODIMP OnWriteComplete(DWORD dwTransid, OPCHANDLE hGroup,
                                 HRESULT hrMastererr, DWORD dwCount,
                                 OPCHANDLE* pClienthandles, HRESULT* pErrors);
    STDMETHODIMP OnCancelComplete(DWORD dwTransid, OPCHANDLE hGroup);

private:
    LONG m_ref;
    OpcEngine* m_engine;
};

class OpcEngine
{
public:
    OpcEngine();
    ~OpcEngine();

    bool Init(const std::string& progId, DWORD updateRate, float deadband);
    void Shutdown();

    bool BrowseTags(std::vector<TunnelBrowseItem>& items, LONG generation = 0);
    bool Subscribe(const std::vector<std::string>& tags,
                   const std::vector<unsigned int>& tagHandles,
                   bool removeExisting, unsigned int* addedCount);
    void RemoveItems();
    bool Write(unsigned int requestId,
               const std::vector<unsigned int>& handles,
               const std::vector<VARIANT>& values,
               std::vector<HRESULT>& errors);

    void OnDataChange(DWORD dwCount, OPCHANDLE* phClientItems,
                      VARIANT* pvValues, WORD* pwQualities,
                      FILETIME* pftTimeStamps, HRESULT* pErrors);

private:
    bool GetServerHandle(unsigned int handle, OPCHANDLE& serverHandle) const;

    IOPCServer* m_server;
    IOPCBrowseServerAddressSpace* m_browse;
    IOPCGroupStateMgt* m_groupState;
    IOPCItemMgt* m_itemMgt;
    IOPCSyncIO* m_syncIO;
    IConnectionPoint* m_connectionPoint;
    DWORD m_cookie;
    OPCHANDLE m_serverGroup;
    bool m_advised;
    TunnelDataCallback* m_callback;
    std::vector<OPCHANDLE> m_handleToServer;
    std::vector<unsigned char> m_itemValid;

    /* Per-item quarantine/backoff: repeated AddItems failures park the item
     * for a while instead of retrying it on every tick. */
    struct QuarantineEntry
    {
        unsigned int failures;
        DWORD until;
        bool logged;
    };
    std::map<std::string, QuarantineEntry> m_quarantine;
    bool IsQuarantined(const std::string& itemId);
    void MarkItemFailure(const std::string& itemId);
    void MarkItemSuccess(const std::string& itemId);
};

TunnelDataCallback::TunnelDataCallback(OpcEngine* engine)
    : m_ref(1), m_engine(engine)
{
}

TunnelDataCallback::~TunnelDataCallback()
{
}

STDMETHODIMP TunnelDataCallback::QueryInterface(REFIID riid, void** ppvObject)
{
    if (ppvObject == NULL)
    {
        return E_POINTER;
    }
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IOPCDataCallback))
    {
        *ppvObject = (void*)this;
        AddRef();
        return S_OK;
    }
    *ppvObject = NULL;
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) TunnelDataCallback::AddRef()
{
    return (ULONG)InterlockedIncrement(&m_ref);
}

STDMETHODIMP_(ULONG) TunnelDataCallback::Release()
{
    LONG ref = InterlockedDecrement(&m_ref);
    if (ref == 0)
    {
        delete this;
        return 0;
    }
    return (ULONG)ref;
}

STDMETHODIMP TunnelDataCallback::OnDataChange(DWORD dwTransid, OPCHANDLE hGroup,
                                              HRESULT hrMasterquality,
                                              HRESULT hrMastererror,
                                              DWORD dwCount,
                                              OPCHANDLE* phClientItems,
                                              VARIANT* pvValues,
                                              WORD* pwQualities,
                                              FILETIME* pftTimeStamps,
                                              HRESULT* pErrors)
{
    (void)dwTransid;
    (void)hGroup;
    (void)hrMasterquality;
    (void)hrMastererror;
    if (m_engine != NULL)
    {
        m_engine->OnDataChange(dwCount, phClientItems, pvValues, pwQualities,
                               pftTimeStamps, pErrors);
    }
    return S_OK;
}

STDMETHODIMP TunnelDataCallback::OnReadComplete(DWORD dwTransid, OPCHANDLE hGroup,
                                                HRESULT hrMasterquality,
                                                HRESULT hrMastererror,
                                                DWORD dwCount,
                                                OPCHANDLE* phClientItems,
                                                VARIANT* pvValues,
                                                WORD* pwQualities,
                                                FILETIME* pftTimeStamps,
                                                HRESULT* pErrors)
{
    (void)dwTransid;
    (void)hGroup;
    (void)hrMasterquality;
    (void)hrMastererror;
    (void)dwCount;
    (void)phClientItems;
    (void)pvValues;
    (void)pwQualities;
    (void)pftTimeStamps;
    (void)pErrors;
    return S_OK;
}

STDMETHODIMP TunnelDataCallback::OnWriteComplete(DWORD dwTransid, OPCHANDLE hGroup,
                                                 HRESULT hrMastererr, DWORD dwCount,
                                                 OPCHANDLE* pClienthandles,
                                                 HRESULT* pErrors)
{
    (void)dwTransid;
    (void)hGroup;
    (void)hrMastererr;
    (void)dwCount;
    (void)pClienthandles;
    (void)pErrors;
    return S_OK;
}

STDMETHODIMP TunnelDataCallback::OnCancelComplete(DWORD dwTransid, OPCHANDLE hGroup)
{
    (void)dwTransid;
    (void)hGroup;
    return S_OK;
}

OpcEngine::OpcEngine()
    : m_server(NULL), m_browse(NULL), m_groupState(NULL), m_itemMgt(NULL),
      m_syncIO(NULL), m_connectionPoint(NULL), m_cookie(0),
      m_serverGroup(0), m_advised(false), m_callback(NULL)
{
}

OpcEngine::~OpcEngine()
{
    Shutdown();
}

#define BROWSE_LEAF_BUDGET 1000000u

struct BrowseStats
{
    unsigned int leafNames;
    unsigned int duplicateNames;
    unsigned int getItemIdFailures;
    unsigned int skippedWithoutFullId;
    unsigned int duplicateItemIds;
    unsigned int branchesVisited;
    unsigned int duplicateBranches;
    unsigned int hierarchyAdditions;
    unsigned int pathItems;
    unsigned int pathUpdates;
    bool hierarchyAborted;

    BrowseStats()
        : leafNames(0), duplicateNames(0), getItemIdFailures(0),
          skippedWithoutFullId(0), duplicateItemIds(0), branchesVisited(0),
          duplicateBranches(0), hierarchyAdditions(0), pathItems(0),
          pathUpdates(0), hierarchyAborted(false)
    {
    }
};

/* A root-branch prefix check keeps non-compliant servers from smuggling a
 * short browse name ("1 шлз КТ2") into the subscription list as if it were a
 * full ItemID.  When the server exposes no root branches we cannot validate
 * and accept the resolved name unchanged. */
static bool HasRootPrefix(const std::string& itemIdUtf8,
                          const std::vector<std::string>& rootPrefixes)
{
    if (itemIdUtf8.empty())
    {
        return false;
    }
    if (rootPrefixes.empty())
    {
        return true;
    }
    for (size_t i = 0; i < rootPrefixes.size(); ++i)
    {
        const std::string& prefix = rootPrefixes[i];
        if (prefix.empty())
        {
            continue;
        }
        if (itemIdUtf8 == prefix)
        {
            return true;
        }
        if (itemIdUtf8.size() > prefix.size() &&
            itemIdUtf8.compare(0, prefix.size(), prefix) == 0)
        {
            unsigned char next = (unsigned char)itemIdUtf8[prefix.size()];
            if (next == '.' || next == '/' || next == '\\')
            {
                return true;
            }
        }
    }
    return false;
}

static bool ResolveCanonicalItemId(IOPCBrowseServerAddressSpace* browse,
                                   const std::wstring& browseName,
                                   bool nameIsFlatId,
                                   bool hierarchicalNamespace,
                                   const std::vector<std::string>& rootPrefixes,
                                   const std::string& browseNameUtf8,
                                   std::string& itemIdUtf8,
                                   BrowseStats& stats)
{
    itemIdUtf8.clear();
    if (browse == NULL || browseName.empty() || browseNameUtf8.empty())
    {
        ++stats.skippedWithoutFullId;
        return false;
    }

    if (!hierarchicalNamespace)
    {
        /* In a flat namespace BrowseOPCItemIDs(OPC_FLAT) already returns the
         * canonical ItemID; GetItemID is not needed and may be unimplemented. */
        itemIdUtf8 = browseNameUtf8;
        return true;
    }

    if (nameIsFlatId && HasRootPrefix(browseNameUtf8, rootPrefixes))
    {
        /* OPC_FLAT returned a fully qualified ItemID.  Do not ask GetItemID
         * again: some servers overwrite or shorten a full path in that call. */
        itemIdUtf8 = browseNameUtf8;
        return true;
    }

    LPWSTR resolved = NULL;
    HRESULT hr = browse->GetItemID(const_cast<LPWSTR>(browseName.c_str()), &resolved);
    std::string resolvedUtf8;
    bool haveResolved = false;
    if (SUCCEEDED(hr) && resolved != NULL)
    {
        std::wstring wide(resolved);
        CoTaskMemFree(resolved);
        resolved = NULL;
        if (!wide.empty() && TunnelWideToUtf8(wide, resolvedUtf8) && !resolvedUtf8.empty())
        {
            haveResolved = true;
        }
    }
    else
    {
        ++stats.getItemIdFailures;
        if (resolved != NULL)
        {
            CoTaskMemFree(resolved);
            resolved = NULL;
        }
    }

    if (!haveResolved)
    {
        /* Never fall back to the enumerated short name: AddItems() would
         * answer OPC_E_INVALIDITEMID (0xC0040007) for every such tag. */
        ++stats.skippedWithoutFullId;
        LogMessage(LOG_DEBUG,
                   "GetItemID failed for '%s' (skipped, no short-name fallback): 0x%08lX",
                   browseNameUtf8.c_str(), (unsigned long)hr);
        return false;
    }

    if (!rootPrefixes.empty() && !HasRootPrefix(resolvedUtf8, rootPrefixes) &&
        resolvedUtf8 == browseNameUtf8)
    {
        /* GetItemID succeeded but returned the same unqualified short name.
         * Treat it as unresolved rather than sending an invalid ItemID. */
        ++stats.skippedWithoutFullId;
        LogMessage(LOG_DEBUG,
                   "GetItemID returned a non-canonical short name for '%s' (skipped)",
                   browseNameUtf8.c_str());
        return false;
    }

    itemIdUtf8 = resolvedUtf8;
    return true;
}

static void BuildExplicitBrowsePath(const std::vector<std::wstring>& branchPath,
                                    const std::string& leafUtf8,
                                    std::vector<std::string>& path)
{
    path.clear();
    for (size_t i = 0; i < branchPath.size(); ++i)
    {
        std::string segment;
        if (TunnelWideToUtf8(branchPath[i], segment) && !segment.empty())
        {
            path.push_back(segment);
        }
    }
    if (!leafUtf8.empty())
    {
        path.push_back(leafUtf8);
    }
}

/* Some OPC servers expose an over-broad leaf list from a parent node.  Such a
 * path is a valid browse path but not the canonical tree path for that ItemID.
 * Accept an explicit path only when joining its segments reproduces the exact
 * canonical ItemID using one of the common OPC separators. */
static bool PathMatchesItemId(const std::vector<std::string>& path,
                              const std::string& itemId)
{
    if (path.empty() || itemId.empty())
    {
        return false;
    }
    static const char separators[] = { '.', '/', '\\' };
    for (size_t s = 0; s < sizeof(separators); ++s)
    {
        std::string joined;
        for (size_t i = 0; i < path.size(); ++i)
        {
            if (i != 0)
            {
                joined.push_back(separators[s]);
            }
            joined += path[i];
        }
        if (joined == itemId)
        {
            return true;
        }
    }
    return false;
}

static std::string FirstItemIdComponent(const std::string& itemId)
{
    size_t end = itemId.find_first_of("./\\");
    return (end == std::string::npos) ? itemId : itemId.substr(0, end);
}

/* Some Zond installations expose aliases such as Zond.* and Зонд.* where the
 * browse root differs from the canonical ItemID prefix.  Keep such a root
 * alias as the display path; otherwise LightOPC would show only one root. */
static bool PathIsRootAlias(const std::vector<std::string>& path,
                            const std::string& itemId)
{
    if (path.empty() || itemId.empty())
    {
        return false;
    }
    return path[0] != FirstItemIdComponent(itemId);
}

static bool ExplicitPathIsUsable(const std::vector<std::string>& path,
                                 const std::string& itemId)
{
    return PathMatchesItemId(path, itemId) || PathIsRootAlias(path, itemId);
}

static bool AddBrowseItem(IOPCBrowseServerAddressSpace* browse,
                          const std::wstring& browseName,
                          bool nameIsFlatId,
                          bool hierarchicalNamespace,
                          const std::vector<std::string>& rootPrefixes,
                          const std::vector<std::wstring>& branchPath,
                          bool haveExplicitPath,
                          std::vector<TunnelBrowseItem>& items,
                          std::set<std::string>& seen,
                          std::map<std::string, size_t>* seenIndex,
                          BrowseStats& stats)
{
    if (browse == NULL || browseName.empty() || items.size() >= 500000u)
    {
        return false;
    }

    std::string browseNameUtf8;
    if (!TunnelWideToUtf8(browseName, browseNameUtf8) || browseNameUtf8.empty())
    {
        ++stats.skippedWithoutFullId;
        LogMessage(LOG_DEBUG, "Browse name is not convertible to UTF-8 (skipped)");
        return false;
    }

    std::string itemIdUtf8;
    if (!ResolveCanonicalItemId(browse, browseName, nameIsFlatId,
                                hierarchicalNamespace, rootPrefixes,
                                browseNameUtf8, itemIdUtf8, stats))
    {
        return false;
    }

    std::vector<std::string> explicitPath;
    bool explicitUsable = false;
    if (haveExplicitPath)
    {
        BuildExplicitBrowsePath(branchPath, browseNameUtf8, explicitPath);
        explicitUsable = ExplicitPathIsUsable(explicitPath, itemIdUtf8);
    }

    if (seenIndex != NULL)
    {
        std::map<std::string, size_t>::iterator existing = seenIndex->find(itemIdUtf8);
        if (existing != seenIndex->end())
        {
            ++stats.duplicateItemIds;
            /* The flat pass may have discovered an item before the hierarchy
             * pass.  Attach a real branch path once it becomes known, but do
             * not replace a canonical path with an over-broad parent's path. */
            if (existing->second < items.size())
            {
                std::vector<std::string>& current =
                    items[existing->second].pathSegments;
                bool currentUsable = !current.empty() &&
                    ExplicitPathIsUsable(current, itemIdUtf8);
                if (explicitUsable && !currentUsable)
                {
                    current = explicitPath;
                    ++stats.pathUpdates;
                }
            }
            return false;
        }
    }

    if (!seen.insert(itemIdUtf8).second)
    {
        ++stats.duplicateItemIds;
        return false;
    }

    /* Keep the exact canonical ItemID and the raw browse name separate:
     * display trimming/case folding must never mutate itemId. */
    TunnelBrowseItem item(itemIdUtf8, browseNameUtf8);
    if (explicitUsable)
    {
        item.pathSegments = explicitPath;
        ++stats.pathItems;
    }
    items.push_back(item);
    if (seenIndex != NULL)
    {
        (*seenIndex)[itemIdUtf8] = items.size() - 1;
    }
    return true;
}

static void EnumerateLeaves(IOPCBrowseServerAddressSpace* browse, OPCBROWSETYPE browseType,
                            bool nameIsFlatId,
                            bool hierarchicalNamespace,
                            const std::vector<std::string>& rootPrefixes,
                            const std::vector<std::wstring>& branchPath,
                            bool haveExplicitPath,
                            std::vector<TunnelBrowseItem>& items,
                            std::set<std::string>& seen,
                            std::map<std::string, size_t>* seenIndex,
                            BrowseStats& stats,
                            unsigned int* namesRead, unsigned int* added)
{
    if (namesRead != NULL) { *namesRead = 0; }
    if (added != NULL) { *added = 0; }

    LPENUMSTRING enumerator = NULL;
    HRESULT hr = browse->BrowseOPCItemIDs(browseType, L"", VT_EMPTY, 0, &enumerator);
    if (FAILED(hr) || enumerator == NULL)
    {
        return;
    }

    /* Zond2006 returns the same short name dozens of times from one node.
     * Drop exact repeats before the expensive GetItemID()/ItemID lookup. */
    std::set<std::wstring> nodeNames;

    for (;;)
    {
        if (IsBrowseCancelled())
        {
            stats.hierarchyAborted = true;
            break;
        }
        LPWSTR name = NULL;
        ULONG fetched = 0;
        hr = enumerator->Next(1, &name, &fetched);
        if (hr != S_OK || fetched != 1 || name == NULL)
        {
            if (name != NULL)
            {
                CoTaskMemFree(name);
            }
            break;
        }
        std::wstring wideName(name);
        CoTaskMemFree(name);
        if (!nodeNames.insert(wideName).second)
        {
            ++stats.duplicateNames;
            continue;
        }
        ++stats.leafNames;
        if (namesRead != NULL) { ++(*namesRead); }
        if (AddBrowseItem(browse, wideName, nameIsFlatId, hierarchicalNamespace,
                          rootPrefixes, branchPath, haveExplicitPath,
                          items, seen, seenIndex, stats))
        {
            if (added != NULL) { ++(*added); }
        }
        if (items.size() >= 500000u)
        {
            break;
        }
    }
    enumerator->Release();
}

static void ListBranches(IOPCBrowseServerAddressSpace* browse,
                         std::vector<std::wstring>& branches)
{
    branches.clear();
    std::set<std::wstring> uniqueBranches;
    LPENUMSTRING enumerator = NULL;
    HRESULT hr = browse->BrowseOPCItemIDs(OPC_BRANCH, L"", VT_EMPTY, 0, &enumerator);
    if (FAILED(hr) || enumerator == NULL)
    {
        return;
    }
    for (;;)
    {
        if (IsBrowseCancelled())
        {
            break;
        }
        LPWSTR name = NULL;
        ULONG fetched = 0;
        hr = enumerator->Next(1, &name, &fetched);
        if (hr != S_OK || fetched != 1 || name == NULL)
        {
            if (name != NULL)
            {
                CoTaskMemFree(name);
            }
            break;
        }
        std::wstring branchName(name);
        CoTaskMemFree(name);
        if (uniqueBranches.insert(branchName).second)
        {
            branches.push_back(branchName);
        }
        if (branches.size() >= 500000u)
        {
            break;
        }
    }
    enumerator->Release();
}

static void BrowseFlat(IOPCBrowseServerAddressSpace* browse,
                       bool hierarchicalNamespace,
                       const std::vector<std::string>& rootPrefixes,
                       std::vector<TunnelBrowseItem>& items,
                       std::set<std::string>& seen,
                       std::map<std::string, size_t>& seenIndex,
                       BrowseStats& stats)
{
    std::vector<std::wstring> noPath;
    EnumerateLeaves(browse, OPC_FLAT, true, hierarchicalNamespace, rootPrefixes,
                    noPath, false, items, seen, &seenIndex, stats, NULL, NULL);
}

static void BrowseHierarchy(IOPCBrowseServerAddressSpace* browse,
                            const std::vector<std::string>& rootPrefixes,
                            std::vector<TunnelBrowseItem>& items,
                            std::set<std::string>& seen,
                            std::map<std::string, size_t>& seenIndex,
                            std::set<std::string>& visitedBranches,
                            std::vector<std::wstring>& branchPath,
                            const std::wstring& currentPath,
                            int depth,
                            BrowseStats& stats)
{
    if (browse == NULL || depth > 64 || items.size() >= 500000u)
    {
        return;
    }
    if (stats.leafNames >= BROWSE_LEAF_BUDGET)
    {
        stats.hierarchyAborted = true;
        return;
    }

    unsigned int namesRead = 0;
    unsigned int added = 0;
    unsigned int duplicatesBefore = stats.duplicateItemIds;
    EnumerateLeaves(browse, OPC_LEAF, false, true, rootPrefixes,
                    branchPath, true, items, seen, &seenIndex, stats,
                    &namesRead, &added);
    if (stats.leafNames >= BROWSE_LEAF_BUDGET)
    {
        stats.hierarchyAborted = true;
        return;
    }
    /* Always descend: even when every leaf of this node is already known
     * from the flat pass, the hierarchy pass must still attach explicit
     * pathSegments to those items (otherwise the client collapses the
     * whole namespace into a single level).  The duplicate-count check
     * above only saved GetItemID calls; it is not worth losing the tree. */

    std::vector<std::wstring> branches;
    ListBranches(browse, branches);

    for (size_t i = 0; i < branches.size() && items.size() < 500000u; ++i)
    {
        if (IsBrowseCancelled())
        {
            stats.hierarchyAborted = true;
            break;
        }
        if (stats.leafNames >= BROWSE_LEAF_BUDGET)
        {
            stats.hierarchyAborted = true;
            break;
        }
        const std::wstring& branch = branches[i];
        std::wstring path = currentPath;
        if (!path.empty())
        {
            path += L"/";
        }
        path += branch;

        /* The visited key must be the full branch ItemID, not the display
         * path: different branches can share the same short name under
         * different parents, and case variants may be distinct tags. */
        std::string key;
        LPWSTR branchItemId = NULL;
        HRESULT idHr = browse->GetItemID(const_cast<LPWSTR>(branch.c_str()), &branchItemId);
        if (SUCCEEDED(idHr) && branchItemId != NULL)
        {
            std::wstring wideId(branchItemId);
            CoTaskMemFree(branchItemId);
            if (!TunnelWideToUtf8(wideId, key))
            {
                key.clear();
            }
        }
        if (key.empty())
        {
            if (!TunnelWideToUtf8(path, key))
            {
                key = "?";
            }
        }

        /* A root alias (Zond/Зонд) can resolve to the same canonical branch
         * ItemID.  The display path must participate in the visited key,
         * otherwise the second root is silently skipped. */
        std::string branchUtf8;
        if (!TunnelWideToUtf8(branch, branchUtf8))
        {
            branchUtf8 = "?";
        }

        std::string pathUtf8;
        if (!TunnelWideToUtf8(path, pathUtf8))
        {
            pathUtf8 = branchUtf8;
        }
        std::string visitedKey = pathUtf8;
        visitedKey.push_back('\x1F');
        visitedKey += key;
        if (depth == 0)
        {
            LogMessage(LOG_INFO,
                       "Root branch[%lu]: display='%s' canonical='%s'",
                       (unsigned long)i, branchUtf8.c_str(), key.c_str());
        }
        if (!visitedBranches.insert(visitedKey).second)
        {
            ++stats.duplicateBranches;
            if (depth == 0)
            {
                LogMessage(LOG_WARN,
                           "Root branch skipped as duplicate: display='%s' canonical='%s'",
                           branchUtf8.c_str(), key.c_str());
            }
            continue;
        }

        BSTR bstrBranch = SysAllocString(branch.c_str());
        HRESULT hr = browse->ChangeBrowsePosition(OPC_BROWSE_DOWN, bstrBranch);
        SysFreeString(bstrBranch);
        if (FAILED(hr))
        {
            LogMessage(LOG_WARN,
                       "ChangeBrowsePosition(DOWN,'%s') failed: 0x%08lX",
                       branchUtf8.c_str(), (unsigned long)hr);
            continue;
        }

        ++stats.branchesVisited;
        branchPath.push_back(branch);
        BrowseHierarchy(browse, rootPrefixes, items, seen, seenIndex,
                        visitedBranches, branchPath, path, depth + 1, stats);
        branchPath.pop_back();

        BSTR empty = SysAllocString(L"");
        HRESULT upHr = browse->ChangeBrowsePosition(OPC_BROWSE_UP, empty);
        SysFreeString(empty);
        if (FAILED(upHr))
        {
            LogMessage(LOG_WARN,
                       "ChangeBrowsePosition(UP) after '%s' failed: 0x%08lX",
                       branchUtf8.c_str(), (unsigned long)upHr);
        }
        if (depth == 0)
        {
            HRESULT rootHr = browse->ChangeBrowsePosition(OPC_BROWSE_TO, L"");
            if (FAILED(rootHr))
            {
                LogMessage(LOG_WARN,
                           "ChangeBrowsePosition(TO root) after '%s' failed: 0x%08lX",
                           branchUtf8.c_str(), (unsigned long)rootHr);
            }
        }
    }
}

bool OpcEngine::Init(const std::string& progId, DWORD updateRate, float deadband)
{
    std::wstring wideProgId;
    if (!TunnelUtf8ToWide(progId, wideProgId) || wideProgId.empty())
    {
        LogMessage(LOG_ERROR, "Invalid OPC ProgID: %s", progId.c_str());
        return false;
    }

    CLSID clsid;
    HRESULT hr = CLSIDFromProgID(wideProgId.c_str(), &clsid);
    if (FAILED(hr))
    {
        LogMessage(LOG_ERROR, "CLSIDFromProgID(%s) failed: 0x%08lX",
                   progId.c_str(), (unsigned long)hr);
        return false;
    }

    hr = CoCreateInstance(clsid, NULL, CLSCTX_LOCAL_SERVER, IID_IOPCServer,
                          (void**)&m_server);
    if (FAILED(hr) || m_server == NULL)
    {
        LogMessage(LOG_ERROR, "CoCreateInstance(%s) failed: 0x%08lX",
                   progId.c_str(), (unsigned long)hr);
        Shutdown();
        return false;
    }

    hr = m_server->QueryInterface(IID_IOPCBrowseServerAddressSpace,
                                  (void**)&m_browse);
    if (FAILED(hr) || m_browse == NULL)
    {
        LogMessage(LOG_ERROR, "IOPCBrowseServerAddressSpace unavailable: 0x%08lX",
                   (unsigned long)hr);
        Shutdown();
        return false;
    }

    FLOAT deadbandValue = deadband;
    if (deadbandValue < 0.0f)
    {
        deadbandValue = 0.0f;
    }
    if (deadbandValue > 100.0f)
    {
        deadbandValue = 100.0f;
    }

    DWORD revisedRate = 0;
    hr = m_server->AddGroup(L"TunnelServerGroup", TRUE, updateRate, 1,
                            NULL, &deadbandValue, 0x0409,
                            &m_serverGroup, &revisedRate,
                            IID_IOPCGroupStateMgt, (LPUNKNOWN*)&m_groupState);
    if (FAILED(hr) || m_groupState == NULL)
    {
        LogMessage(LOG_ERROR, "IOPCServer::AddGroup failed: 0x%08lX",
                   (unsigned long)hr);
        Shutdown();
        return false;
    }

    hr = m_groupState->QueryInterface(IID_IOPCItemMgt, (void**)&m_itemMgt);
    if (FAILED(hr) || m_itemMgt == NULL)
    {
        LogMessage(LOG_ERROR, "IOPCItemMgt unavailable: 0x%08lX", (unsigned long)hr);
        Shutdown();
        return false;
    }

    hr = m_groupState->QueryInterface(IID_IOPCSyncIO, (void**)&m_syncIO);
    if (FAILED(hr) || m_syncIO == NULL)
    {
        LogMessage(LOG_ERROR, "IOPCSyncIO unavailable: 0x%08lX", (unsigned long)hr);
        Shutdown();
        return false;
    }

    IConnectionPointContainer* container = NULL;
    hr = m_groupState->QueryInterface(IID_IConnectionPointContainer, (void**)&container);
    if (FAILED(hr) || container == NULL)
    {
        LogMessage(LOG_ERROR, "IConnectionPointContainer unavailable: 0x%08lX",
                   (unsigned long)hr);
        Shutdown();
        return false;
    }

    hr = container->FindConnectionPoint(IID_IOPCDataCallback, &m_connectionPoint);
    container->Release();
    if (FAILED(hr) || m_connectionPoint == NULL)
    {
        LogMessage(LOG_ERROR, "IOPCDataCallback connection point not found: 0x%08lX",
                   (unsigned long)hr);
        Shutdown();
        return false;
    }

    m_callback = new TunnelDataCallback(this);
    if (m_callback == NULL)
    {
        LogMessage(LOG_ERROR, "Out of memory creating data callback");
        Shutdown();
        return false;
    }

    hr = m_connectionPoint->Advise((IOPCDataCallback*)m_callback, &m_cookie);
    if (FAILED(hr))
    {
        LogMessage(LOG_ERROR, "IConnectionPoint::Advise failed: 0x%08lX",
                   (unsigned long)hr);
        Shutdown();
        return false;
    }
    m_advised = true;
    m_callback->Release();
    m_callback = NULL;

    LogMessage(LOG_INFO, "Connected to OPC server '%s', group handle=%lu, update rate=%lu ms, deadband=%.2f%%",
               progId.c_str(), (unsigned long)m_serverGroup,
               (unsigned long)revisedRate, (double)deadbandValue);
    LogFlush();
    return true;
}

void OpcEngine::Shutdown()
{
    RemoveItems();

    if (m_connectionPoint != NULL)
    {
        if (m_advised)
        {
            m_connectionPoint->Unadvise(m_cookie);
            m_advised = false;
            m_cookie = 0;
        }
        m_connectionPoint->Release();
        m_connectionPoint = NULL;
    }

    if (m_callback != NULL)
    {
        m_callback->Release();
        m_callback = NULL;
    }

    if (m_syncIO != NULL)
    {
        m_syncIO->Release();
        m_syncIO = NULL;
    }
    if (m_itemMgt != NULL)
    {
        m_itemMgt->Release();
        m_itemMgt = NULL;
    }
    if (m_groupState != NULL)
    {
        m_groupState->Release();
        m_groupState = NULL;
    }
    if (m_server != NULL && m_serverGroup != 0)
    {
        m_server->RemoveGroup(m_serverGroup, TRUE);
        m_serverGroup = 0;
    }
    if (m_browse != NULL)
    {
        m_browse->Release();
        m_browse = NULL;
    }
    if (m_server != NULL)
    {
        m_server->Release();
        m_server = NULL;
    }
    m_handleToServer.clear();
}

static bool ResetBrowseToRoot(IOPCBrowseServerAddressSpace* browse)
{
    if (browse == NULL)
    {
        return false;
    }
    HRESULT hr = browse->ChangeBrowsePosition(OPC_BROWSE_TO, L"");
    if (SUCCEEDED(hr))
    {
        LogMessage(LOG_DEBUG, "ResetBrowseToRoot: OPC_BROWSE_TO(\"\") ok");
        return true;
    }
    LogMessage(LOG_WARN, "ResetBrowseToRoot: OPC_BROWSE_TO(\"\") failed: 0x%08lX, trying NULL",
               (unsigned long)hr);
    hr = browse->ChangeBrowsePosition(OPC_BROWSE_TO, NULL);
    if (SUCCEEDED(hr))
    {
        LogMessage(LOG_DEBUG, "ResetBrowseToRoot: OPC_BROWSE_TO(NULL) ok");
        return true;
    }
    LogMessage(LOG_WARN, "ResetBrowseToRoot: OPC_BROWSE_TO(NULL) failed: 0x%08lX, walking UP",
               (unsigned long)hr);
    /* Fallback: walk up until we reach root. */
    for (int i = 0; i < 128; ++i)
    {
        BSTR empty = SysAllocString(L"");
        hr = browse->ChangeBrowsePosition(OPC_BROWSE_UP, empty);
        SysFreeString(empty);
        if (FAILED(hr))
        {
            break;
        }
    }
    hr = browse->ChangeBrowsePosition(OPC_BROWSE_TO, L"");
    if (FAILED(hr))
    {
        hr = browse->ChangeBrowsePosition(OPC_BROWSE_TO, NULL);
    }
    LogMessage(SUCCEEDED(hr) ? LOG_DEBUG : LOG_WARN,
               "ResetBrowseToRoot: final OPC_BROWSE_TO result: 0x%08lX", (unsigned long)hr);
    return SUCCEEDED(hr);
}
static bool BrowseItemLess(const TunnelBrowseItem& left, const TunnelBrowseItem& right)
{
    return left.itemId < right.itemId;
}

bool OpcEngine::BrowseTags(std::vector<TunnelBrowseItem>& items, LONG generation)
{
    items.clear();
    if (m_browse == NULL)
    {
        return false;
    }

    InterlockedExchange(&g_browseGeneration, generation);
    SetComOp(3, 0, 0);
    DWORD started = GetTickCount();
    std::set<std::string> seen;
    std::map<std::string, size_t> seenIndex;
    std::set<std::string> visitedBranches;
    BrowseStats stats;
    OPCNAMESPACETYPE namespaceType = OPC_NS_HIERARCHIAL;
    HRESULT hr = m_browse->QueryOrganization(&namespaceType);
    bool hierarchical = !(SUCCEEDED(hr) && namespaceType == OPC_NS_FLAT);

    ResetBrowseToRoot(m_browse);

    /* Root branch names are used only to recognise already-qualified ItemIDs
     * and to reject short leaf names that cannot be subscribed. */
    std::vector<std::string> rootPrefixes;
    if (hierarchical)
    {
        std::vector<std::wstring> rootBranches;
        ListBranches(m_browse, rootBranches);
        for (size_t i = 0; i < rootBranches.size(); ++i)
        {
            std::string utf8;
            if (TunnelWideToUtf8(rootBranches[i], utf8) && !utf8.empty())
            {
                rootPrefixes.push_back(utf8);
            }
        }
    }

    /* Flat first: it covers the whole namespace in one pass.  The hierarchy
     * pass below then adds tags that some servers expose only through
     * IOPCBrowseServerAddressSpace, but stops as soon as a node yields no
     * new canonical ItemIDs. */
    BrowseFlat(m_browse, hierarchical, rootPrefixes, items, seen, seenIndex, stats);
    size_t flatCount = items.size();
    if (hierarchical)
    {
        ResetBrowseToRoot(m_browse);
        std::vector<std::wstring> branchPath;
        BrowseHierarchy(m_browse, rootPrefixes, items, seen, seenIndex,
                        visitedBranches, branchPath, L"", 0, stats);
        if (stats.hierarchyAborted)
        {
            if (IsBrowseCancelled())
            {
                LogMessage(LOG_WARN,
                           "Browse cancelled (generation=%ld sessionDead=%ld stop=%ld) after %lu ms; partial result %lu tags",
                           generation,
                           (long)InterlockedCompareExchange(&g_sessionDead, 0, 0),
                           (long)InterlockedCompareExchange(&g_stop, 0, 0),
                           (unsigned long)(GetTickCount() - started),
                           (unsigned long)items.size());
            }
            else
            {
                LogMessage(LOG_WARN,
                           "Hierarchical browse exceeded the %u-name budget and was stopped; "
                           "the result may be incomplete",
                           (unsigned int)BROWSE_LEAF_BUDGET);
            }
        }
    }
    stats.hierarchyAdditions = (unsigned int)(items.size() - flatCount);

    std::sort(items.begin(), items.end(), BrowseItemLess);
    LogMessage(LOG_INFO,
               "Browsed %lu tags in %lu ms (flat=%lu, hierarchy added=%u, "
               "names=%u, duplicate names=%u, branches=%u, GetItemID failures=%u, "
               "skipped=%u, duplicate ItemIDs=%u, duplicate branches=%u, "
               "tree paths=%u, path updates=%u, root prefixes=%lu)",
               (unsigned long)items.size(), (unsigned long)(GetTickCount() - started),
               (unsigned long)flatCount, stats.hierarchyAdditions,
               stats.leafNames, stats.duplicateNames, stats.branchesVisited,
               stats.getItemIdFailures, stats.skippedWithoutFullId,
               stats.duplicateItemIds, stats.duplicateBranches,
               stats.pathItems, stats.pathUpdates,
               (unsigned long)rootPrefixes.size());
    for (size_t i = 0; i < rootPrefixes.size() && i < 8; ++i)
    {
        LogMessage(LOG_INFO, "Root prefix[%lu]='%s'",
                   (unsigned long)i, rootPrefixes[i].c_str());
    }
    for (size_t i = 0; i < items.size() && i < 5; ++i)
    {
        LogMessage(LOG_INFO,
                   "Browse item[%lu]: itemId='%s' browseName='%s'",
                   (unsigned long)i,
                   items[i].itemId.substr(0, 200).c_str(),
                   items[i].browseName.substr(0, 160).c_str());
    }
    if (stats.skippedWithoutFullId > 0)
    {
        LogMessage(LOG_WARN,
                   "%u name(s) without a canonical full ItemID were skipped "
                   "(short names/GetItemID failures are never sent to AddItems)",
                   stats.skippedWithoutFullId);
    }
    SetComOp(0, 0, 0);
    InterlockedExchange(&g_browseGeneration, 0);
    return true;
}

static std::string TruncateUtf8ForLog(const std::string& text, size_t maxBytes)
{
    if (text.size() <= maxBytes)
    {
        return text;
    }
    size_t cut = maxBytes;
    while (cut > 0 && (((unsigned char)text[cut]) & 0xC0u) == 0x80u)
    {
        --cut;
    }
    std::string result(text, 0, cut);
    result += "...";
    return result;
}

static std::string HexBytesForLog(const std::string& text, size_t maxBytes)
{
    static const char* digits = "0123456789ABCDEF";
    size_t count = text.size() < maxBytes ? text.size() : maxBytes;
    std::string result;
    result.reserve(count * 3u + 3u);
    for (size_t i = 0; i < count; ++i)
    {
        if (i > 0)
        {
            result.push_back(' ');
        }
        unsigned char byte = (unsigned char)text[i];
        result.push_back(digits[(byte >> 4) & 0x0Fu]);
        result.push_back(digits[byte & 0x0Fu]);
    }
    if (text.size() > maxBytes)
    {
        result += "...";
    }
    return result;
}

static std::string Utf8ToAcpForLog(const std::string& utf8, size_t maxBytes)
{
    if (utf8.empty())
    {
        return std::string();
    }
    std::wstring wide;
    if (!TunnelUtf8ToWide(utf8, wide) || wide.empty())
    {
        return std::string("<invalid-utf8>");
    }
    int needed = WideCharToMultiByte(CP_ACP, 0, wide.data(), (int)wide.size(),
                                     NULL, 0, NULL, NULL);
    if (needed <= 0)
    {
        return std::string("<acp-error>");
    }
    std::string acp((size_t)needed, '\0');
    int written = WideCharToMultiByte(CP_ACP, 0, wide.data(), (int)wide.size(),
                                      &acp[0], needed, NULL, NULL);
    if (written <= 0)
    {
        return std::string("<acp-error>");
    }
    acp.resize((size_t)written);
    for (size_t i = 0; i < acp.size(); ++i)
    {
        unsigned char ch = (unsigned char)acp[i];
        if (ch < 0x20u || ch == 0x7Fu)
        {
            acp[i] = '?';
        }
    }
    if (acp.size() > maxBytes)
    {
        acp.resize(maxBytes);
        acp += "...";
    }
    return acp;
}

static void LogResultErrorSummary(const char* operation,
                                  const HRESULT* errors,
                                  size_t count)
{
    if (errors == NULL)
    {
        LogMessage(LOG_INFO,
                   "%s pErrors: array not returned (count=%lu; no per-item failures reported)",
                   operation, (unsigned long)count);
        return;
    }

    size_t failed = 0;
    HRESULT firstError = S_OK;
    for (size_t i = 0; i < count; ++i)
    {
        if (FAILED(errors[i]))
        {
            if (failed == 0)
            {
                firstError = errors[i];
            }
            ++failed;
        }
    }
    if (failed == 0)
    {
        LogMessage(LOG_INFO, "%s pErrors: 0 of %lu failed",
                   operation, (unsigned long)count);
    }
    else
    {
        LogMessage(LOG_WARN,
                   "%s pErrors: %lu of %lu failed, first=0x%08lX",
                   operation, (unsigned long)failed, (unsigned long)count,
                   (unsigned long)firstError);
    }
}

static void LogAddItemsFailures(const std::vector<std::string>& tags,
                                const HRESULT* errors,
                                size_t count)
{
    if (tags.empty() || errors == NULL)
    {
        return;
    }
    if (count > tags.size())
    {
        count = tags.size();
    }

    std::map<unsigned long, unsigned int> errorCodes;
    unsigned int failedCount = 0;
    for (size_t i = 0; i < count; ++i)
    {
        if (FAILED(errors[i]))
        {
            ++failedCount;
            ++errorCodes[(unsigned long)errors[i]];
        }
    }
    if (failedCount == 0)
    {
        return;
    }

    std::string summary;
    for (std::map<unsigned long, unsigned int>::const_iterator it = errorCodes.begin();
         it != errorCodes.end(); ++it)
    {
        char part[64];
        _snprintf(part, sizeof(part) - 1, "%s0x%08lX x%u",
                  summary.empty() ? "" : ", ",
                  it->first, it->second);
        part[sizeof(part) - 1] = 0;
        summary += part;
    }

    LogMessage(LOG_WARN,
               "AddItems failed for %u of %lu tag(s); HRESULT summary: %s",
               failedCount, (unsigned long)count, summary.c_str());

    const unsigned int maxExamples = 20;
    unsigned int shown = 0;
    for (size_t i = 0; i < count && shown < maxExamples; ++i)
    {
        if (SUCCEEDED(errors[i]))
        {
            continue;
        }
        const std::string& itemId = tags[i];
        LogMessage(LOG_WARN,
                   "AddItems failure[%lu]: hr=0x%08lX itemId='%s' hex='%s' acp='%s'",
                   (unsigned long)i, (unsigned long)errors[i],
                   TruncateUtf8ForLog(itemId, 180).c_str(),
                   HexBytesForLog(itemId, 64).c_str(),
                   Utf8ToAcpForLog(itemId, 180).c_str());
        ++shown;
    }
    if (failedCount > shown)
    {
        LogMessage(LOG_WARN, "AddItems: %u further failure(s) not shown",
                   failedCount - shown);
    }
}

bool OpcEngine::IsQuarantined(const std::string& itemId)
{
    std::map<std::string, QuarantineEntry>::iterator it = m_quarantine.find(itemId);
    if (it == m_quarantine.end())
    {
        return false;
    }
    if ((LONG)(it->second.until - GetTickCount()) > 0)
    {
        return true;
    }
    return false;
}

void OpcEngine::MarkItemFailure(const std::string& itemId)
{
    QuarantineEntry& e = m_quarantine[itemId];
    ++e.failures;
    /* Exponential backoff capped at 5 minutes; first 3 failures just count. */
    DWORD delay = 0;
    if (e.failures >= 3)
    {
        unsigned int shift = e.failures - 3;
        if (shift > 8) { shift = 8; }
        delay = 5000u << shift;
        if (delay > 300000u) { delay = 300000u; }
    }
    e.until = GetTickCount() + delay;
    if (!e.logged && e.failures >= 3)
    {
        e.logged = true;
        LogThrottled("item-quarantine", 30000, LOG_WARN,
                     "Item quarantined after %u failures for %lu ms: %s",
                     e.failures, (unsigned long)delay, itemId.c_str());
    }
}

void OpcEngine::MarkItemSuccess(const std::string& itemId)
{
    m_quarantine.erase(itemId);
}

bool OpcEngine::Subscribe(const std::vector<std::string>& tags,
                          const std::vector<unsigned int>& tagHandles,
                          bool removeExisting, unsigned int* addedCount)
{
    if (addedCount != NULL)
    {
        *addedCount = 0;
    }
    if (removeExisting)
    {
        RemoveItems();
    }
    if (tags.empty())
    {
        LogMessage(LOG_INFO, "Subscription contains no tags");
        return true;
    }
    if (m_itemMgt == NULL)
    {
        LogMessage(LOG_ERROR, "Subscribe: IOPCItemMgt is not available");
        return false;
    }

    LONG subscribeGeneration = InterlockedCompareExchange(
        (volatile LONG*)&g_connectionGeneration, 0, 0);
    bool cancelled = false;

    std::vector<std::wstring> wideIds(tags.size());
    std::vector<OPCITEMDEF> definitions(tags.size());
    WCHAR emptyAccessPath[1] = { 0 };
    WCHAR emptyItemId[1] = { 0 };
    unsigned int maxHandle = 0;

    for (size_t i = 0; i < tags.size(); ++i)
    {
        if (!TunnelUtf8ToWide(tags[i], wideIds[i]))
        {
            wideIds[i].clear();
        }
        ZeroMemory(&definitions[i], sizeof(OPCITEMDEF));
        definitions[i].szAccessPath = emptyAccessPath;
        definitions[i].szItemID = wideIds[i].empty()
            ? emptyItemId
            : const_cast<LPWSTR>(wideIds[i].c_str());
        definitions[i].bActive = TRUE;
        unsigned int clientHandle = (i < tagHandles.size() && tagHandles[i] > 0)
            ? tagHandles[i] : (unsigned int)(i + 1);
        definitions[i].hClient = (OPCHANDLE)clientHandle;
        if (clientHandle > maxHandle) { maxHandle = clientHandle; }
        definitions[i].dwBlobSize = 0;
        definitions[i].pBlob = NULL;
        definitions[i].vtRequestedDataType = VT_EMPTY;
        definitions[i].wReserved = 0;
    }

    m_handleToServer.assign((size_t)maxHandle + 1, 0);
    m_itemValid.assign((size_t)maxHandle + 1, 0);
    unsigned int currentAdded = 0;

    unsigned int batchSize = g_config.subscribeBatchSize;
    if (batchSize < 1)
    {
        batchSize = 2000;
    }
    unsigned int batchDelay = g_config.subscribeBatchDelayMs;

    /* Batch AddItems to avoid overloading the OPC server with one huge DCOM
     * call (which could stall or reset the connection).  Items that keep
     * failing are quarantined and skipped until their backoff expires. */
    unsigned int consecutiveFailedBatches = 0;
    for (size_t start = 0; start < tags.size(); start += batchSize)
    {
        if (IsSessionCancelled(subscribeGeneration))
        {
            cancelled = true;
            LogMessage(LOG_WARN,
                       "Subscribe cancelled before AddItems batch [%lu..%lu): generation=%ld sessionDead=%ld stop=%ld",
                       (unsigned long)start, (unsigned long)(start + batchSize),
                       subscribeGeneration,
                       (long)InterlockedCompareExchange(&g_sessionDead, 0, 0),
                       (long)InterlockedCompareExchange(&g_stop, 0, 0));
            break;
        }
        size_t count = tags.size() - start;
        if (count > batchSize)
        {
            count = batchSize;
        }

        std::vector<size_t> batchIndices;
        std::vector<OPCITEMDEF> batchDefs;
        batchIndices.reserve(count);
        batchDefs.reserve(count);
        unsigned int quarantined = 0;
        for (size_t i = 0; i < count; ++i)
        {
            if (IsQuarantined(tags[start + i]))
            {
                ++quarantined;
                continue;
            }
            batchIndices.push_back(start + i);
            batchDefs.push_back(definitions[start + i]);
        }
        if (batchDefs.empty())
        {
            if (quarantined > 0)
            {
                LogThrottled("additems-all-quarantined", 10000, LOG_WARN,
                             "AddItems batch [%lu..%lu): all %u tags quarantined, skipped",
                             (unsigned long)start, (unsigned long)(start + count), quarantined);
            }
            continue;
        }

        OPCITEMRESULT* results = NULL;
        HRESULT* errors = NULL;
        DWORD batchStart = GetTickCount();
        LogMessage(LOG_INFO,
                   "Calling IOPCItemMgt::AddItems batch [%lu..%lu) of %lu tags (%u quarantined skipped)",
                   (unsigned long)start, (unsigned long)(start + count),
                   (unsigned long)batchDefs.size(), quarantined);
        SetComOp(1, (LONG)start, (LONG)(start + count));
        HRESULT hr = m_itemMgt->AddItems((DWORD)batchDefs.size(), &batchDefs[0],
                                         &results, &errors);
        SetComOp(0, 0, 0);
        LogMessage(LOG_INFO,
                   "AddItems batch [%lu..%lu): hr=0x%08lX results=%s errors=%s time=%lu ms (generation=%ld)",
                   (unsigned long)start, (unsigned long)(start + count),
                   (unsigned long)hr, results != NULL ? "yes" : "no",
                   errors != NULL ? "yes" : "no",
                   (unsigned long)(GetTickCount() - batchStart), subscribeGeneration);
        bool batchOk = true;
        if (results != NULL && errors != NULL)
        {
            LogResultErrorSummary("AddItems", errors, batchDefs.size());
            unsigned int failed = 0;
            for (size_t j = 0; j < batchIndices.size(); ++j)
            {
                size_t orig = batchIndices[j];
                unsigned int ch = (orig < tagHandles.size() && tagHandles[orig] > 0)
                                      ? tagHandles[orig] : (unsigned int)(orig + 1);
                if (SUCCEEDED(errors[j]))
                {
                    m_handleToServer[ch] = results[j].hServer;
                    m_itemValid[ch] = 1;
                    ++currentAdded;
                    MarkItemSuccess(tags[orig]);
                }
                else
                {
                    ++failed;
                    batchOk = false;
                    MarkItemFailure(tags[orig]);
                    if (failed <= 5)
                    {
                        LogThrottled("additems-item-fail", 10000, LOG_WARN,
                                     "AddItems item failed: hr=0x%08lX itemId='%s'",
                                     (unsigned long)errors[j],
                                     TruncateUtf8ForLog(tags[orig], 180).c_str());
                    }
                }
            }
            if (failed > 0)
            {
                LogThrottled("additems-batch-fail", 10000, LOG_WARN,
                             "AddItems batch [%lu..%lu): %u of %lu items failed",
                             (unsigned long)start, (unsigned long)(start + count),
                             failed, (unsigned long)batchDefs.size());
            }
        }
        else
        {
            batchOk = false;
            LogThrottled("additems-incomplete", 10000, LOG_ERROR,
                         "AddItems batch [%lu..%lu) returned incomplete result arrays (hr=0x%08lX)",
                         (unsigned long)start, (unsigned long)(start + count),
                         (unsigned long)hr);
            for (size_t j = 0; j < batchIndices.size(); ++j)
            {
                MarkItemFailure(tags[batchIndices[j]]);
            }
        }
        if (results != NULL) { CoTaskMemFree(results); }
        if (errors != NULL) { CoTaskMemFree(errors); }

        if (IsSessionCancelled(subscribeGeneration))
        {
            cancelled = true;
            LogMessage(LOG_WARN,
                       "Subscribe cancelled after AddItems batch [%lu..%lu): generation=%ld sessionDead=%ld stop=%ld",
                       (unsigned long)start, (unsigned long)(start + count),
                       subscribeGeneration,
                       (long)InterlockedCompareExchange(&g_sessionDead, 0, 0),
                       (long)InterlockedCompareExchange(&g_stop, 0, 0));
            break;
        }

        if (batchOk)
        {
            consecutiveFailedBatches = 0;
            if (batchDelay > 0 && start + count < tags.size())
            {
                if (!CancelSleep(batchDelay, subscribeGeneration))
                {
                    cancelled = true;
                    break;
                }
            }
        }
        else
        {
            /* Per-batch backoff on failure with a 30 s ceiling; never
             * hammer a broken server on every cycle. */
            ++consecutiveFailedBatches;
            unsigned int shift = consecutiveFailedBatches;
            if (shift > 5) { shift = 5; }
            DWORD backoff = 1000u << shift;
            if (backoff > 30000u) { backoff = 30000u; }
            LogThrottled("additems-batch-backoff", 10000, LOG_WARN,
                         "AddItems batch backoff %lu ms (consecutiveFailed=%u)",
                         (unsigned long)backoff, consecutiveFailedBatches);
            if (!CancelSleep(backoff, subscribeGeneration))
            {
                cancelled = true;
                break;
            }
        }
    }

    if (cancelled)
    {
        LogMessage(LOG_WARN,
                   "Subscribe aborted during AddItems: generation=%ld added=%u of %lu",
                   subscribeGeneration, currentAdded, (unsigned long)tags.size());
        if (addedCount != NULL)
        {
            *addedCount = currentAdded;
        }
        return false;
    }

    std::vector<OPCHANDLE> handles;
    handles.reserve(currentAdded);
    for (size_t i = 1; i < m_itemValid.size(); ++i)
    {
        if (m_itemValid[i])
        {
            handles.push_back(m_handleToServer[i]);
        }
    }

    /* Batch SetActiveState with adaptive batch size/pause: when a batch takes
     * >1000 ms shrink the batch (down to 100) and increase the pause; when
     * batches are fast grow back toward the configured size. */
    unsigned int activeFailStreak = 0;
    size_t activeBatch = batchSize;
    if (activeBatch > (size_t)batchSize) { activeBatch = batchSize; }
    if (activeBatch < 1) { activeBatch = 1; }
    DWORD activeDelay = batchDelay;
    for (size_t start = 0; start < handles.size(); )
    {
        if (IsSessionCancelled(subscribeGeneration))
        {
            cancelled = true;
            LogMessage(LOG_WARN,
                       "Subscribe cancelled before SetActiveState batch [%lu..%lu): generation=%ld sessionDead=%ld stop=%ld",
                       (unsigned long)start,
                       (unsigned long)(start + activeBatch),
                       subscribeGeneration,
                       (long)InterlockedCompareExchange(&g_sessionDead, 0, 0),
                       (long)InterlockedCompareExchange(&g_stop, 0, 0));
            break;
        }
        size_t count = handles.size() - start;
        if (count > activeBatch)
        {
            count = activeBatch;
        }
        HRESULT* activeErrors = NULL;
        DWORD batchStart = GetTickCount();
        LogMessage(LOG_INFO,
                   "Calling IOPCItemMgt::SetActiveState batch [%lu..%lu) of %lu handles (batchSize=%lu delay=%lu ms, generation=%ld)",
                   (unsigned long)start, (unsigned long)(start + count),
                   (unsigned long)handles.size(),
                   (unsigned long)activeBatch, (unsigned long)activeDelay,
                   subscribeGeneration);
        SetComOp(2, (LONG)start, (LONG)(start + count));
        HRESULT hr = m_itemMgt->SetActiveState((DWORD)count, &handles[start],
                                               TRUE, &activeErrors);
        SetComOp(0, 0, 0);
        DWORD elapsed = GetTickCount() - batchStart;
        LogMessage(LOG_INFO,
                   "SetActiveState batch [%lu..%lu): hr=0x%08lX activeErrors=%s time=%lu ms (generation=%ld)",
                   (unsigned long)start, (unsigned long)(start + count),
                   (unsigned long)hr, activeErrors != NULL ? "yes" : "no",
                   (unsigned long)elapsed, subscribeGeneration);
        LogResultErrorSummary("SetActiveState", activeErrors, count);
        bool batchFailed = FAILED(hr);
        if (!batchFailed && activeErrors != NULL)
        {
            for (size_t j = 0; j < count; ++j)
            {
                if (FAILED(activeErrors[j]))
                {
                    batchFailed = true;
                    break;
                }
            }
        }
        if (batchFailed)
        {
            LogThrottled("setactive-batch-fail", 10000, LOG_WARN,
                         "IOPCItemMgt::SetActiveState batch [%lu..%lu) failed: hr=0x%08lX",
                         (unsigned long)start, (unsigned long)(start + count),
                         (unsigned long)hr);
        }
        if (activeErrors != NULL)
        {
            CoTaskMemFree(activeErrors);
        }
        if (IsSessionCancelled(subscribeGeneration))
        {
            cancelled = true;
            LogMessage(LOG_WARN,
                       "Subscribe cancelled after SetActiveState batch [%lu..%lu): generation=%ld sessionDead=%ld stop=%ld",
                       (unsigned long)start, (unsigned long)(start + count),
                       subscribeGeneration,
                       (long)InterlockedCompareExchange(&g_sessionDead, 0, 0),
                       (long)InterlockedCompareExchange(&g_stop, 0, 0));
            break;
        }
        if (batchFailed)
        {
            ++activeFailStreak;
            unsigned int shift = activeFailStreak;
            if (shift > 5) { shift = 5; }
            DWORD backoff = 1000u << shift;
            if (backoff > 30000u) { backoff = 30000u; }
            LogThrottled("setactive-batch-backoff", 10000, LOG_WARN,
                         "SetActiveState batch backoff %lu ms (consecutiveFailed=%u)",
                         (unsigned long)backoff, activeFailStreak);
            if (!CancelSleep(backoff, subscribeGeneration))
            {
                cancelled = true;
                break;
            }
        }
        else
        {
            activeFailStreak = 0;
            if (elapsed > 1000 && activeBatch > 100)
            {
                activeBatch /= 2;
                if (activeBatch < 100) { activeBatch = 100; }
                activeDelay *= 2;
                if (activeDelay < 50) { activeDelay = 50; }
                if (activeDelay > 2000) { activeDelay = 2000; }
                LogThrottled("setactive-adaptive-down", 10000, LOG_INFO,
                             "SetActiveState slow batch (%lu ms): batchSize->%lu delay->%lu ms",
                             (unsigned long)elapsed,
                             (unsigned long)activeBatch, (unsigned long)activeDelay);
            }
            else if (elapsed < 200 && activeBatch < (size_t)batchSize)
            {
                activeBatch *= 2;
                if (activeBatch > (size_t)batchSize) { activeBatch = batchSize; }
                LogThrottled("setactive-adaptive-up", 30000, LOG_INFO,
                             "SetActiveState fast batch (%lu ms): batchSize->%lu",
                             (unsigned long)elapsed, (unsigned long)activeBatch);
            }
            if (activeDelay > 0 && start + count < handles.size())
            {
                if (!CancelSleep(activeDelay, subscribeGeneration))
                {
                    cancelled = true;
                    break;
                }
            }
        }
        start += count;
    }

    if (addedCount != NULL)
    {
        *addedCount = currentAdded;
    }
    if (cancelled)
    {
        LogMessage(LOG_WARN,
                   "Subscribe aborted during SetActiveState: generation=%ld added=%u of %lu (sessionDead=%ld stop=%ld)",
                   subscribeGeneration, currentAdded, (unsigned long)tags.size(),
                   (long)InterlockedCompareExchange(&g_sessionDead, 0, 0),
                   (long)InterlockedCompareExchange(&g_stop, 0, 0));
        return false;
    }
    LogMessage(LOG_INFO, "Subscribed %lu of %lu tags (active handles=%lu)",
               (unsigned long)currentAdded, (unsigned long)tags.size(),
               (unsigned long)handles.size());
    return tags.empty() || currentAdded > 0;
}

void OpcEngine::RemoveItems()
{
    if (m_itemMgt != NULL)
    {
        std::vector<OPCHANDLE> handles;
        for (size_t i = 1; i < m_itemValid.size(); ++i)
        {
            if (m_itemValid[i])
            {
                handles.push_back(m_handleToServer[i]);
            }
        }
        if (!handles.empty())
        {
            HRESULT* errors = NULL;
            SetComOp(4, 0, (LONG)handles.size());
            HRESULT hr = m_itemMgt->RemoveItems((DWORD)handles.size(),
                                                &handles[0], &errors);
            SetComOp(0, 0, 0);
            if (FAILED(hr))
            {
                LogMessage(LOG_WARN, "IOPCItemMgt::RemoveItems failed: 0x%08lX",
                           (unsigned long)hr);
            }
            if (errors != NULL)
            {
                CoTaskMemFree(errors);
            }
            LogMessage(LOG_INFO, "Removed %lu OPC items (hr=0x%08lX)",
                       (unsigned long)handles.size(), (unsigned long)hr);
        }
    }
    m_handleToServer.clear();
    m_itemValid.clear();
}

bool OpcEngine::GetServerHandle(unsigned int handle, OPCHANDLE& serverHandle) const
{
    if (handle == 0 || handle >= m_handleToServer.size() ||
        handle >= m_itemValid.size())
    {
        return false;
    }
    if (!m_itemValid[handle])
    {
        return false;
    }
    serverHandle = m_handleToServer[handle];
    return true;
}

bool OpcEngine::Write(unsigned int requestId,
                      const std::vector<unsigned int>& handles,
                      const std::vector<VARIANT>& values,
                      std::vector<HRESULT>& errors)
{
    (void)requestId;
    size_t count = handles.size();
    errors.assign(count, E_FAIL);
    if (m_syncIO == NULL || count == 0 || values.size() != count)
    {
        return false;
    }

    std::vector<OPCHANDLE> serverHandles;
    std::vector<VARIANT> writeValues;
    std::vector<size_t> originalIndices;
    serverHandles.reserve(count);
    writeValues.reserve(count);
    originalIndices.reserve(count);

    for (size_t i = 0; i < count; ++i)
    {
        OPCHANDLE serverHandle = 0;
        if (!GetServerHandle(handles[i], serverHandle))
        {
            errors[i] = E_FAIL;
            continue;
        }
        serverHandles.push_back(serverHandle);
        writeValues.push_back(values[i]);
        originalIndices.push_back(i);
    }

    if (serverHandles.empty())
    {
        return false;
    }

    HRESULT* itemErrors = NULL;
    HRESULT hr = m_syncIO->Write((DWORD)serverHandles.size(),
                                 &serverHandles[0], &writeValues[0],
                                 &itemErrors);
    if (itemErrors != NULL)
    {
        for (size_t j = 0; j < originalIndices.size(); ++j)
        {
            errors[originalIndices[j]] = itemErrors[j];
        }
        CoTaskMemFree(itemErrors);
    }
    else
    {
        HRESULT result = FAILED(hr) ? hr : S_OK;
        for (size_t j = 0; j < originalIndices.size(); ++j)
        {
            errors[originalIndices[j]] = result;
        }
    }

    LogMessage(LOG_DEBUG, "Write request %u: count=%lu, hr=0x%08lX",
               requestId, (unsigned long)count, (unsigned long)hr);
    return SUCCEEDED(hr);
}

void OpcEngine::OnDataChange(DWORD dwCount, OPCHANDLE* phClientItems,
                             VARIANT* pvValues, WORD* pwQualities,
                             FILETIME* pftTimeStamps, HRESULT* pErrors)
{
    if (dwCount == 0 || phClientItems == NULL)
    {
        return;
    }
    LONG subscribed = 0;
    LONG generation = 0;
    EnterCriticalSection(&g_socketLock);
    subscribed = InterlockedCompareExchange((volatile LONG*)&g_clientSubscribed, 1, 1);
    generation = InterlockedCompareExchange(
        (volatile LONG*)&g_subscriptionGeneration, 0, 0);
    LeaveCriticalSection(&g_socketLock);

    if (subscribed == 0)
    {
        LogThrottled("datachange-cb-unsubscribed", 5000, LOG_WARN,
                     "OnDataChange dropped: subscription not active (count=%lu generation=%ld subscribed=%ld firstHandle=%lu)",
                     (unsigned long)dwCount, generation, subscribed,
                     (unsigned long)phClientItems[0]);
        return;
    }
    if (IsStopRequested() ||
        InterlockedCompareExchange(&g_sessionDead, 0, 0) != 0)
    {
        LogThrottled("datachange-cb-dead", 5000, LOG_DEBUG,
                     "OnDataChange dropped: session dead/stopping (count=%lu generation=%ld)",
                     (unsigned long)dwCount, generation);
        return;
    }

    LogMessage(LOG_DEBUG,
               "OnDataChange callback: count=%lu generation=%ld firstHandle=%lu firstQuality=0x%04X",
               (unsigned long)dwCount, generation,
               (unsigned long)phClientItems[0],
               (unsigned int)((pwQualities != NULL) ? pwQualities[0] : OPC_QUALITY_BAD));

    TunnelWriter writer;
    writer.WriteUInt32((unsigned int)dwCount);

    VARIANT emptyValue;
    VariantInit(&emptyValue);

    FILETIME now;
    GetSystemTimeAsFileTime(&now);

    for (DWORD i = 0; i < dwCount; ++i)
    {
        writer.WriteUInt32((unsigned int)phClientItems[i]);

        const VARIANT* value = &emptyValue;
        if (pvValues != NULL)
        {
            value = &pvValues[i];
        }
        if (!writer.WriteVariant(*value))
        {
            writer.WriteVariant(emptyValue);
        }

        WORD quality = (pwQualities != NULL) ? pwQualities[i] : (WORD)OPC_QUALITY_BAD;
        if (pErrors != NULL && FAILED(pErrors[i]))
        {
            quality = OPC_QUALITY_BAD;
        }
        writer.WriteQuality(quality);

        FILETIME timestamp = now;
        if (pftTimeStamps != NULL)
        {
            timestamp = pftTimeStamps[i];
        }
        writer.WriteFileTime(timestamp);
    }

    SendDataChange(writer.Data(), generation);
}

static bool ParseWriteRequest(const TunnelBytes& payload,
                              unsigned int& requestId,
                              std::vector<unsigned int>& handles,
                              std::vector<VARIANT>& values)
{
    TunnelReader reader(payload);
    unsigned int count = 0;
    if (!reader.ReadUInt32(requestId) || !reader.ReadUInt32(count))
    {
        return false;
    }
    if (count > 1000000u)
    {
        return false;
    }
    handles.resize(count);
    values.resize(count);
    for (unsigned int i = 0; i < count; ++i)
    {
        VariantInit(&values[i]);
    }

    for (unsigned int i = 0; i < count; ++i)
    {
        if (!reader.ReadUInt32(handles[i]) || !reader.ReadVariant(values[i]))
        {
            for (unsigned int j = 0; j < count; ++j)
            {
                VariantClear(&values[j]);
            }
            handles.clear();
            values.clear();
            return false;
        }
    }
    if (!reader.AtEnd())
    {
        for (unsigned int j = 0; j < count; ++j)
        {
            VariantClear(&values[j]);
        }
        handles.clear();
        values.clear();
        return false;
    }
    return true;
}

static void ClearVariants(std::vector<VARIANT>& values)
{
    for (size_t i = 0; i < values.size(); ++i)
    {
        VariantClear(&values[i]);
    }
}

static int RunServer(bool serviceMode)
{
    (void)serviceMode;
    WSADATA wsaData;
    int wsaResult = WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (wsaResult != 0)
    {
        LogMessage(LOG_ERROR, "WSAStartup failed: %d", wsaResult);
        return 1;
    }

    HRESULT comResult = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(comResult))
    {
        LogMessage(LOG_ERROR, "CoInitializeEx failed: 0x%08lX", (unsigned long)comResult);
        WSACleanup();
        return 1;
    }

    LogMessage(LOG_INFO, "TunnelServer starting: port=%d, progid=%s, rate=%lu ms, deadband=%.2f",
               g_config.port, g_config.opcProgId.c_str(),
               (unsigned long)g_config.updateRate, (double)g_config.deadband);
    LogFlush();

    OpcEngine engine;
    while (InterlockedCompareExchange(&g_stop, 1, 1) == 0)
    {
        if (engine.Init(g_config.opcProgId, g_config.updateRate, g_config.deadband))
        {
            break;
        }
        LogMessage(LOG_WARN, "OPC initialization failed, retrying in 5 seconds");
        TunnelInterruptibleSleep(5000, &g_stop);
    }

    if (InterlockedCompareExchange(&g_stop, 1, 1) != 0)
    {
        engine.Shutdown();
        CoUninitialize();
        WSACleanup();
        return 0;
    }

    SOCKET listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSocket == INVALID_SOCKET)
    {
        LogMessage(LOG_ERROR, "socket() failed: %d", WSAGetLastError());
        engine.Shutdown();
        CoUninitialize();
        WSACleanup();
        return 1;
    }

    BOOL reuse = TRUE;
    setsockopt(listenSocket, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));

    sockaddr_in address;
    ZeroMemory(&address, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons((u_short)g_config.port);

    if (bind(listenSocket, (sockaddr*)&address, sizeof(address)) == SOCKET_ERROR)
    {
        LogMessage(LOG_ERROR, "bind() failed on port %d: %d", g_config.port, WSAGetLastError());
        closesocket(listenSocket);
        engine.Shutdown();
        CoUninitialize();
        WSACleanup();
        return 1;
    }

    if (listen(listenSocket, SOMAXCONN) == SOCKET_ERROR)
    {
        LogMessage(LOG_ERROR, "listen() failed: %d", WSAGetLastError());
        closesocket(listenSocket);
        engine.Shutdown();
        CoUninitialize();
        WSACleanup();
        return 1;
    }
    g_listenSocket = listenSocket;

    LogMessage(LOG_INFO, "Listening on TCP port %d (browse cache TTL=%lu ms)",
               g_config.port, (unsigned long)g_config.browseCacheTtlMs);
    LogFlush();

    std::vector<TunnelBrowseItem> cachedBrowseItems;
    DWORD cachedBrowseAt = 0;

    /* Warm the browse cache once at startup so the first client Browse does
     * not pay the 40-50 s DCOM traversal. */
    if (InterlockedCompareExchange(&g_stop, 1, 1) == 0 &&
        g_config.browseCacheTtlMs > 0)
    {
        DWORD warmStart = GetTickCount();
        LogMessage(LOG_INFO, "Browse cache warmup started");
        LogFlush();
        std::vector<TunnelBrowseItem> warmItems;
        engine.BrowseTags(warmItems);
        NormalizeBrowseItemsUtf8(warmItems);
        if (!warmItems.empty())
        {
            unsigned int warmPaths = 0;
            for (size_t i = 0; i < warmItems.size(); ++i)
            {
                if (!warmItems[i].pathSegments.empty())
                {
                    ++warmPaths;
                }
            }
            cachedBrowseItems.swap(warmItems);
            cachedBrowseAt = GetTickCount();
            LogMessage(LOG_INFO,
                       "Browse cache warmup done: %lu tags, %u tree paths, %lu ms",
                       (unsigned long)cachedBrowseItems.size(), warmPaths,
                       (unsigned long)(GetTickCount() - warmStart));
        }
        else
        {
            LogMessage(LOG_WARN, "Browse cache warmup returned no tags (%lu ms)",
                       (unsigned long)(GetTickCount() - warmStart));
        }
        LogFlush();
    }
    if (!cachedBrowseItems.empty())
    {
        RebuildExcludedIdSets(cachedBrowseItems);
    }

    while (InterlockedCompareExchange(&g_stop, 1, 1) == 0)
    {
        int ready = TunnelSocketReadable(listenSocket, 500);
        if (ready < 0)
        {
            if (InterlockedCompareExchange(&g_stop, 1, 1) != 0)
            {
                break;
            }
            LogMessage(LOG_WARN, "select() on listening socket failed: %d", WSAGetLastError());
            Sleep(100);
            continue;
        }
        if (ready == 0)
        {
            continue;
        }

        sockaddr_in clientAddress;
        int clientAddressLength = sizeof(clientAddress);
        SOCKET client = accept(listenSocket, (sockaddr*)&clientAddress, &clientAddressLength);
        if (client == INVALID_SOCKET)
        {
            if (InterlockedCompareExchange(&g_stop, 1, 1) != 0)
            {
                break;
            }
            LogMessage(LOG_WARN, "accept() failed: %d", WSAGetLastError());
            Sleep(100);
            continue;
        }

        DWORD timeout = 5000;
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof(timeout));
        timeout = 1000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
        BOOL noDelay = TRUE;
        setsockopt(client, IPPROTO_TCP, TCP_NODELAY, (const char*)&noDelay, sizeof(noDelay));

        /* Keepalive for long Browse/Subscribe operations. */
        {
            BOOL keepAlive = TRUE;
            setsockopt(client, SOL_SOCKET, SO_KEEPALIVE,
                       (const char*)&keepAlive, sizeof(keepAlive));
#ifndef SIO_KEEPALIVE_VALS
#define SIO_KEEPALIVE_VALS _WSAIOW(IOC_VENDOR, 4)
#endif
            struct KeepAliveVals
            {
                u_long onoff;
                u_long keepalivetime;
                u_long keepaliveinterval;
            };
            KeepAliveVals ka;
            ka.onoff = 1;
            ka.keepalivetime = 10000;
            ka.keepaliveinterval = 2000;
            DWORD returned = 0;
            WSAIoctl(client, SIO_KEEPALIVE_VALS, &ka, sizeof(ka),
                     NULL, 0, &returned, NULL, NULL);
        }

        LONG connectionGeneration = 0;
        EnterCriticalSection(&g_socketLock);
        g_activeSocket = client;
        InterlockedExchange(&g_sessionDead, 0);
        InterlockedIncrement((volatile LONG*)&g_subscriptionGeneration);
        InterlockedExchange((volatile LONG*)&g_clientSubscribed, 0);
        connectionGeneration = InterlockedIncrement((volatile LONG*)&g_connectionGeneration);
        LeaveCriticalSection(&g_socketLock);

        LogMessage(LOG_INFO, "TunnelClient connected from %s:%u (connection=%ld)",
                   inet_ntoa(clientAddress.sin_addr),
                   (unsigned int)ntohs(clientAddress.sin_port),
                   connectionGeneration);
        LogFlush();

        if (g_config.browseOnConnect && g_config.browseCacheTtlMs > 0)
        {
            bool stale = cachedBrowseItems.empty() ||
                         (DWORD)(GetTickCount() - cachedBrowseAt) >= g_config.browseCacheTtlMs;
            if (stale)
            {
                std::vector<TunnelBrowseItem> fresh;
                DWORD t0 = GetTickCount();
                LogMessage(LOG_INFO, "BrowseOnConnect: refreshing browse cache");
                engine.BrowseTags(fresh);
                NormalizeBrowseItemsUtf8(fresh);
                if (!fresh.empty())
                {
                    cachedBrowseItems.swap(fresh);
                    cachedBrowseAt = GetTickCount();
                }
                LogMessage(LOG_INFO, "BrowseOnConnect: %lu tags (%lu ms)",
                           (unsigned long)cachedBrowseItems.size(),
                           (unsigned long)(GetTickCount() - t0));
            }
        }

        DWORD lastHeartbeat = GetTickCount();
        DWORD connectionStarted = lastHeartbeat;
        unsigned int framesReceived = 0;

        while (InterlockedCompareExchange(&g_stop, 1, 1) == 0)
        {
            ready = TunnelSocketReadable(client, 500);
            if (ready < 0)
            {
                int socketError = WSAGetLastError();
                InterlockedExchange(&g_sessionDead, 1);
                LogMessage(LOG_WARN,
                           "select() error on client socket: %d (connection=%ld)",
                           socketError, connectionGeneration);
                break;
            }

            if (ready == 0)
            {
                DWORD now = GetTickCount();
                if (now - lastHeartbeat >= 5000u)
                {
                    TunnelBytes emptyPayload;
                    if (!SendToClient(MSG_HEARTBEAT, emptyPayload, false))
                    {
                        LogMessage(LOG_WARN, "Heartbeat send failed");
                        break;
                    }
                    lastHeartbeat = now;
                }
                continue;
            }

            unsigned char messageType = 0;
            TunnelBytes payload;
            if (!TunnelRecvFrame(client, &messageType, &payload, &g_stop))
            {
                int socketError = WSAGetLastError();
                InterlockedExchange(&g_sessionDead, 1);
                LogMessage(LOG_WARN,
                           "recv frame failed on client socket: error=%d (connection=%ld, stop=%ld); session marked dead",
                           socketError, connectionGeneration,
                           (long)InterlockedCompareExchange(&g_stop, 0, 0));
                break;
            }
            LogMessage(messageType == MSG_HEARTBEAT ? LOG_DEBUG : LOG_INFO,
                       "Recv frame type=%u(%s) payload=%lu bytes (connection=%ld)",
                       (unsigned int)messageType, TunnelMessageName(messageType),
                       (unsigned long)payload.size(), connectionGeneration);
            ++framesReceived;

            if (messageType == MSG_HEARTBEAT)
            {
                continue;
            }
            else if (messageType == MSG_BROWSE_REQ)
            {
                bool structured = payload.size() == 1 &&
                                  payload[0] == TUNNEL_BROWSE_REQ_ITEMS;
                bool tree = payload.size() == 1 &&
                            payload[0] == TUNNEL_BROWSE_REQ_TREE;
                LogMessage(LOG_INFO,
                           "Browse request received: payload=%lu bytes structuredRequest=%s treeRequest=%s",
                           (unsigned long)payload.size(),
                           structured ? "yes" : "no", tree ? "yes" : "no");
                std::vector<TunnelBrowseItem> items;
                bool cacheFresh = !cachedBrowseItems.empty() &&
                                  (DWORD)(GetTickCount() - cachedBrowseAt) < g_config.browseCacheTtlMs;
                /* An empty payload asks for a refresh, but never bypass a
                 * valid cache when BrowseOnConnect=0. */
                bool forceRefresh = payload.empty() && !(cacheFresh && !g_config.browseOnConnect);
                bool cacheHit = !forceRefresh && cacheFresh;
                if (payload.empty())
                {
                    LogMessage(LOG_INFO,
                               "Browse request with empty payload: forceRefresh=%s (cacheFresh=%s, BrowseOnConnect=%s)",
                               forceRefresh ? "yes" : "no",
                               cacheFresh ? "yes" : "no",
                               g_config.browseOnConnect ? "1" : "0");
                }
                if (cacheHit)
                {
                    items = cachedBrowseItems;
                    LogMessage(LOG_INFO,
                               "Browse cache hit: %lu tags, age=%lu ms (ttl=%lu ms)",
                               (unsigned long)items.size(),
                               (unsigned long)(GetTickCount() - cachedBrowseAt),
                               (unsigned long)g_config.browseCacheTtlMs);
                }
                else
                {
                    engine.BrowseTags(items, connectionGeneration);
                    if (IsSessionCancelled(connectionGeneration))
                    {
                        LogMessage(LOG_WARN,
                                   "Browse aborted by disconnect/stop (generation=%ld); closing session",
                                   connectionGeneration);
                        break;
                    }
                    NormalizeBrowseItemsUtf8(items);
                    if (!items.empty())
                    {
                        cachedBrowseItems = items;
                        cachedBrowseAt = GetTickCount();
                        LogMessage(LOG_INFO,
                                   "Browse cache updated: %lu tags (ttl=%lu ms)",
                                   (unsigned long)cachedBrowseItems.size(),
                                   (unsigned long)g_config.browseCacheTtlMs);
                    }
                    else if (!cachedBrowseItems.empty())
                    {
                        /* Never let a failed/empty browse replace good cached
                         * data; serve the previous tree instead of looping. */
                        items = cachedBrowseItems;
                        LogThrottled("browse-empty-fallback", 10000, LOG_WARN,
                                     "Browse returned no tags; serving cached %lu tags",
                                     (unsigned long)items.size());
                    }
                }
                /* Remember which canonical ItemIDs are excluded by the
                 * configured rules so Subscribe excludes the same tags. */
                if (!items.empty())
                {
                    RebuildExcludedIdSets(items);
                }

                /* Optional branch filter / item exclusions from server.ini. */
                if (!items.empty() &&
                    (!g_config.browseBranchFilter.empty() ||
                     !g_config.browseExcludeBranches.empty() ||
                     !g_excludeItems.empty() || !g_excludeFromFile.empty() ||
                     !g_excludeItemPatterns.empty()))
                {
                    std::vector<std::string> filters;
                    std::vector<std::string> excludes;
                    SplitTokens(g_config.browseBranchFilter, filters);
                    SplitTokens(g_config.browseExcludeBranches, excludes);
                    std::vector<TunnelBrowseItem> kept;
                    kept.reserve(items.size());
                    unsigned int skippedBranch = 0;
                    unsigned int skippedExact = 0;
                    unsigned int skippedPattern = 0;
                    for (size_t i = 0; i < items.size(); ++i)
                    {
                        if (ItemExcluded(items[i], excludes))
                        {
                            ++skippedBranch;
                            continue;
                        }
                        bool exact = false;
                        bool pattern = false;
                        if (IsItemExcluded(items[i].itemId, &exact, &pattern))
                        {
                            if (exact) { ++skippedExact; }
                            else { ++skippedPattern; }
                            continue;
                        }
                        bool match = true;
                        if (!filters.empty())
                        {
                            match = false;
                            for (size_t f = 0; f < filters.size() && !match; ++f)
                            {
                                if (ContainsTokenNoCase(items[i].itemId, filters[f]))
                                {
                                    match = true;
                                }
                                for (size_t s = 0; s < items[i].pathSegments.size() && !match; ++s)
                                {
                                    if (ContainsTokenNoCase(items[i].pathSegments[s], filters[f]))
                                    {
                                        match = true;
                                    }
                                }
                            }
                        }
                        if (match)
                        {
                            kept.push_back(items[i]);
                        }
                    }
                    LogThrottled("browse-filter", 5000, LOG_INFO,
                                 "Browse filter applied: %lu of %lu tags kept (skipped branch=%u exact=%u pattern=%u; include=%u)",
                                 (unsigned long)kept.size(), (unsigned long)items.size(),
                                 skippedBranch, skippedExact, skippedPattern,
                                 (unsigned int)filters.size());
                    items.swap(kept);
                }
                if (items.size() > g_config.browseMaxItems)
                {
                    LogMessage(LOG_INFO,
                               "Browse cap applied: %lu -> %u tags",
                               (unsigned long)items.size(), g_config.browseMaxItems);
                    items.resize(g_config.browseMaxItems);
                }
                unsigned int treePaths = 0;
                for (size_t i = 0; i < items.size(); ++i)
                {
                    if (!items[i].pathSegments.empty())
                    {
                        ++treePaths;
                    }
                }
                TunnelBytes response;
                if (tree)
                {
                    TunnelEncodeBrowseTreeList(items, response);
                }
                else if (structured)
                {
                    TunnelEncodeBrowseItemList(items, response);
                }
                else
                {
                    std::vector<std::string> ids;
                    ids.reserve(items.size());
                    for (size_t i = 0; i < items.size(); ++i)
                    {
                        ids.push_back(items[i].itemId);
                    }
                    TunnelEncodeStringList(ids, response);
                }
                const char* responseFormat = tree ? "tree"
                    : (structured ? "items" : "legacy");
                LogMessage(LOG_INFO,
                           "Sending browse response: %lu tags, %lu bytes, %u tree paths (format=%s)",
                           (unsigned long)items.size(), (unsigned long)response.size(),
                           treePaths, responseFormat);
                unsigned char responseType = tree ? MSG_BROWSE_RESP_TREE
                    : (structured ? MSG_BROWSE_RESP_ITEMS : MSG_BROWSE_RESP);
                if (!SendToClient(responseType, response, false))
                {
                    LogMessage(LOG_WARN, "Failed to send browse response");
                    LogFlush();
                    break;
                }
                LogFlush();
            }
            else if (messageType == MSG_SUBSCRIBE_REQ)
            {
                std::vector<std::string> tags;
                if (!TunnelDecodeStringList(payload, tags))
                {
                    LogMessage(LOG_WARN, "Malformed subscribe request (payload=%lu bytes)",
                               (unsigned long)payload.size());
                    break;
                }

                /* Canonical UTF-8 form for every incoming ItemID so exclusion
                 * rules, handle mapping and AddItems all see the same bytes. */
                for (size_t ti = 0; ti < tags.size(); ++ti)
                {
                    NormalizeServerUtf8(tags[ti]);
                }

                /* Apply SubscribeMode / branch filters / item exclusions / cap.
                 * Client handles are the 1-based positions in the incoming
                 * SUBSCRIBE_REQ list; they must be preserved even when some
                 * tags are filtered out, otherwise DATA_CHANGE handles would
                 * be off by the number of removed tags. */
                std::vector<unsigned int> tagHandles;
                {
                    size_t requested = tags.size();
                    std::vector<std::string> includes;
                    std::vector<std::string> excludes;
                    SplitTokens(g_config.browseBranchFilter, includes);
                    SplitTokens(g_config.browseExcludeBranches, excludes);
                    bool filtered = (g_config.subscribeMode == "filtered");
                    bool demand = (g_config.subscribeMode == "demand");
                    bool useIncludes = (filtered || demand);
                    bool hasItemRules = !g_excludeItems.empty() ||
                                        !g_excludeFromFile.empty() ||
                                        !g_excludeItemPatterns.empty();

                    bool refuseAll = false;
                    if (filtered && includes.empty())
                    {
                        if (g_config.subscribeMaxItems > 0)
                        {
                            LogMessage(LOG_WARN,
                                       "SubscribeMode=filtered but BrowseBranchFilter is empty; "
                                       "refusing full subscribe, applying SubscribeMaxItems=%u only",
                                       g_config.subscribeMaxItems);
                        }
                        else
                        {
                            LogMessage(LOG_WARN,
                                       "SubscribeMode=filtered but BrowseBranchFilter is empty; "
                                       "refusing to subscribe all %lu tags (no silent fallback to 'all')",
                                       (unsigned long)requested);
                            refuseAll = true;
                        }
                    }
                    else if (demand && includes.empty() &&
                             g_config.subscribeMaxItems == 0)
                    {
                        LogMessage(LOG_INFO,
                                   "SubscribeMode=demand: no filter/limit configured; not activating %lu tags",
                                   (unsigned long)requested);
                        refuseAll = true;
                    }

                    std::vector<std::string> keptTags;
                    std::vector<unsigned int> keptHandles;
                    unsigned int skippedBranch = 0;
                    unsigned int skippedExact = 0;
                    unsigned int skippedPattern = 0;
                    unsigned int skippedInclude = 0;
                    if (!refuseAll)
                    {
                        /* Always rebuild from the current browse cache so the
                         * exclusion sets match the rules in effect (including
                         * mode=all) even after cache refresh. */
                        if (!cachedBrowseItems.empty())
                        {
                            RebuildExcludedIdSets(cachedBrowseItems);
                        }
                        keptTags.reserve(tags.size());
                        keptHandles.reserve(tags.size());
                        std::map<std::string, bool> seenInRequest;
                        for (size_t i = 0; i < tags.size(); ++i)
                        {
                            std::string idKey = NormalizeItemKey(tags[i]);
                            seenInRequest[idKey] = true;
                            if (g_excludedBranchIds.find(idKey) != g_excludedBranchIds.end())
                            {
                                ++skippedBranch;
                                continue;
                            }
                            if (g_excludedItemIds.find(idKey) != g_excludedItemIds.end())
                            {
                                ++skippedExact;
                                continue;
                            }
                            if (TagExcluded(tags[i], excludes))
                            {
                                ++skippedBranch;
                                continue;
                            }
                            bool exact = false;
                            bool pattern = false;
                            if (IsItemExcluded(tags[i], &exact, &pattern))
                            {
                                if (exact) { ++skippedExact; }
                                else { ++skippedPattern; }
                                continue;
                            }
                            if (useIncludes && !includes.empty() &&
                                !TagMatchesIncludes(tags[i], includes))
                            {
                                ++skippedInclude;
                                continue;
                            }
                            keptTags.push_back(tags[i]);
                            keptHandles.push_back((unsigned int)(i + 1));
                        }
                        unsigned int preExcluded = 0;
                        for (std::map<std::string, bool>::const_iterator eit = g_excludedBranchIds.begin();
                             eit != g_excludedBranchIds.end(); ++eit)
                        {
                            if (seenInRequest.find(eit->first) == seenInRequest.end())
                            {
                                ++preExcluded;
                            }
                        }
                        LogThrottled("subscribe-pre-excluded", 5000, LOG_INFO,
                                     "Subscribe: %u branch-excluded ItemIDs already absent from request (filtered at Browse)",
                                     preExcluded);
                        if (g_config.subscribeMaxItems > 0 &&
                            keptTags.size() > g_config.subscribeMaxItems)
                        {
                            keptTags.resize(g_config.subscribeMaxItems);
                            keptHandles.resize(g_config.subscribeMaxItems);
                        }
                    }
                    tags.swap(keptTags);
                    tagHandles.swap(keptHandles);
                    LogMessage(LOG_INFO,
                               "Subscribe mode=%s: %lu of %lu tags selected "
                               "(branchExcluded=%u exactExcluded=%u patternExcluded=%u "
                               "includeFiltered=%u include=%u max=%u itemRules=%s)",
                               g_config.subscribeMode.c_str(),
                               (unsigned long)tags.size(), (unsigned long)requested,
                               skippedBranch, skippedExact, skippedPattern,
                               skippedInclude, (unsigned int)includes.size(),
                               g_config.subscribeMaxItems,
                               hasItemRules ? "yes" : "no");
                }

                LONG generation = BeginSubscriptionTransition();
                LogMessage(LOG_INFO,
                           "Subscribe request: %lu tags, payload=%lu bytes, generation=%ld; removing old items",
                           (unsigned long)tags.size(), (unsigned long)payload.size(),
                           generation);
                if (!tags.empty())
                {
                    LogMessage(LOG_DEBUG,
                               "Subscribe first ItemID='%s'",
                               TruncateUtf8ForLog(tags[0], 220).c_str());
                }
                LogFlush();

                /* Remove old items while callbacks are suppressed, then enable
                 * the subscription BEFORE AddItems/SetActiveState.  LightOPC
                 * invokes the data callback synchronously while activating
                 * items; those initial updates must not be dropped. */
                engine.RemoveItems();
                if (IsSessionCancelled(connectionGeneration))
                {
                    LogMessage(LOG_WARN,
                               "Subscribe aborted before AddItems: generation=%ld sessionDead=%ld stop=%ld",
                               connectionGeneration,
                               (long)InterlockedCompareExchange(&g_sessionDead, 0, 0),
                               (long)InterlockedCompareExchange(&g_stop, 0, 0));
                    break;
                }
                SetClientSubscribed(1);

                unsigned int addedCount = 0;
                bool subscribeOk = engine.Subscribe(tags, tagHandles, false, &addedCount);
                if (IsSessionCancelled(connectionGeneration))
                {
                    SetClientSubscribed(0);
                    LogMessage(LOG_WARN,
                               "Subscribe aborted: generation=%ld tags=%lu added=%u (sessionDead=%ld stop=%ld); closing session",
                               generation, (unsigned long)tags.size(), addedCount,
                               (long)InterlockedCompareExchange(&g_sessionDead, 0, 0),
                               (long)InterlockedCompareExchange(&g_stop, 0, 0));
                    break;
                }
                if (!subscribeOk)
                {
                    SetClientSubscribed(0);
                    LogMessage(LOG_WARN,
                               "Subscribe failed: generation=%ld tags=%lu added=%u",
                               generation, (unsigned long)tags.size(), addedCount);
                }
                else
                {
                    LogMessage(LOG_INFO,
                               "Subscribe completed: generation=%ld tags=%lu added=%u subscribed=%ld",
                               generation, (unsigned long)tags.size(), addedCount,
                               (long)InterlockedCompareExchange((volatile LONG*)&g_clientSubscribed, 0, 0));
                }

                TunnelWriter ack;
                ack.WriteUInt32((unsigned int)tags.size());
                ack.WriteUInt32(addedCount);
                ack.WriteUInt32(subscribeOk ? 1u : 0u);
                if (!SendToClient(MSG_SUBSCRIBE_ACK, ack.Data(), false))
                {
                    LogMessage(LOG_WARN, "Failed to send subscribe acknowledgement");
                    break;
                }
                LogFlush();
            }
            else if (messageType == MSG_WRITE_REQ)
            {
                unsigned int requestId = 0;
                std::vector<unsigned int> handles;
                std::vector<VARIANT> values;
                if (!ParseWriteRequest(payload, requestId, handles, values))
                {
                    LogMessage(LOG_WARN, "Malformed write request");
                    break;
                }

                std::vector<HRESULT> writeErrors;
                engine.Write(requestId, handles, values, writeErrors);
                ClearVariants(values);

                TunnelWriter writer;
                writer.WriteUInt32(requestId);
                writer.WriteUInt32((unsigned int)writeErrors.size());
                for (size_t i = 0; i < writeErrors.size(); ++i)
                {
                    writer.WriteInt32((int)writeErrors[i]);
                }
                if (!SendToClient(MSG_WRITE_RESP, writer.Data(), false))
                {
                    LogMessage(LOG_WARN, "Failed to send write response");
                    break;
                }
            }
            else
            {
                LogMessage(LOG_WARN, "Unknown message type %u", (unsigned int)messageType);
            }
        }

        EnterCriticalSection(&g_socketLock);
        InterlockedExchange(&g_sessionDead, 1);
        InterlockedIncrement((volatile LONG*)&g_subscriptionGeneration);
        InterlockedExchange((volatile LONG*)&g_clientSubscribed, 0);
        SOCKET socketToClose = g_activeSocket;
        g_activeSocket = INVALID_SOCKET;
        LeaveCriticalSection(&g_socketLock);

        if (socketToClose != INVALID_SOCKET)
        {
            shutdown(socketToClose, SD_BOTH);
            closesocket(socketToClose);
        }

        LogMessage(LOG_INFO,
                   "TunnelClient disconnected (connection=%ld, socketClosed=%s, frames=%u, duration=%lu ms, sessionDead=%ld, stop=%ld); removing items",
                   connectionGeneration,
                   socketToClose != INVALID_SOCKET ? "yes" : "no",
                   framesReceived, (unsigned long)(GetTickCount() - connectionStarted),
                   (long)InterlockedCompareExchange(&g_sessionDead, 0, 0),
                   (long)InterlockedCompareExchange(&g_stop, 0, 0));
        if (IsStopRequested())
        {
            LogMessage(LOG_INFO,
                       "Shutdown requested: skipping RemoveItems for connection=%ld (engine.Shutdown releases the group)",
                       connectionGeneration);
        }
        else
        {
            engine.RemoveItems();
        }
        LogMessage(LOG_INFO, "TunnelClient cleanup complete (connection=%ld)",
                   connectionGeneration);
        LogFlush();
        TunnelInterruptibleSleep(100, &g_stop);
    }

    EnterCriticalSection(&g_socketLock);
    if (g_activeSocket != INVALID_SOCKET)
    {
        shutdown(g_activeSocket, SD_BOTH);
        closesocket(g_activeSocket);
        g_activeSocket = INVALID_SOCKET;
    }
    InterlockedIncrement((volatile LONG*)&g_subscriptionGeneration);
    InterlockedExchange((volatile LONG*)&g_clientSubscribed, 0);
    LeaveCriticalSection(&g_socketLock);

    g_listenSocket = INVALID_SOCKET;
    closesocket(listenSocket);
    engine.Shutdown();
    CoUninitialize();
    WSACleanup();
    LogMessage(LOG_INFO, "TunnelServer stopped");
    LogFlush();
    return 0;
}

static DWORD WINAPI ServiceStopWatchdog(LPVOID param)
{
    (void)param;
    DWORD lastComLog = 0;
    while (InterlockedCompareExchange(&g_serviceStopped, 0, 0) == 0)
    {
        Sleep(500);
        if (IsStopRequested())
        {
            ReportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 30000);
            LONG op = InterlockedCompareExchange(&g_comOp, 0, 0);
            DWORD now = GetTickCount();
            if (op != 0 && (lastComLog == 0 || (DWORD)(now - lastComLog) >= 5000u))
            {
                lastComLog = now;
                LONG seqStart = InterlockedCompareExchange(&g_comOpStart, 0, 0);
                LONG bs = InterlockedCompareExchange(&g_comBatchStart, 0, 0);
                LONG be = InterlockedCompareExchange(&g_comBatchEnd, 0, 0);
                LogMessage(LOG_WARN,
                           "Shutdown waiting: thread=main COM op=%s batch=[%ld..%ld) busy=%lu ms (stop=%ld sessionDead=%ld)",
                           ComOpName(op), (long)bs, (long)be,
                           (unsigned long)(now - (DWORD)seqStart),
                           (long)InterlockedCompareExchange(&g_stop, 0, 0),
                           (long)InterlockedCompareExchange(&g_sessionDead, 0, 0));
                LogFlush();
            }
        }
    }
    return 0;
}

static void WINAPI ServiceMain(DWORD argc, LPTSTR* argv)
{
    (void)argc;
    (void)argv;

    g_statusHandle = RegisterServiceCtrlHandlerA(SERVER_SERVICE_NAME, ServiceCtrlHandler);
    if (g_statusHandle == NULL)
    {
        LogMessage(LOG_ERROR, "RegisterServiceCtrlHandlerA failed: %lu",
                   (unsigned long)GetLastError());
        return;
    }

    if (g_stopEvent == NULL)
    {
        g_stopEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    }
    InterlockedExchange(&g_serviceStopped, 0);

    ReportServiceStatus(SERVICE_START_PENDING, NO_ERROR, 5000);
    ReportServiceStatus(SERVICE_RUNNING, NO_ERROR, 0);

    HANDLE watchdog = CreateThread(NULL, 0, ServiceStopWatchdog, NULL, 0, NULL);

    int result = RunServer(true);

    InterlockedExchange(&g_serviceStopped, 1);
    if (watchdog != NULL)
    {
        WaitForSingleObject(watchdog, 2000);
        CloseHandle(watchdog);
    }
    ReportServiceStatus(SERVICE_STOPPED, result == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR, 0);
}

int main(int argc, char* argv[])
{
    InitializeCriticalSection(&g_logLock);
    InitializeCriticalSection(&g_socketLock);
    InitializeCriticalSection(&g_throttleLock);
    g_activeSocket = INVALID_SOCKET;
    g_listenSocket = INVALID_SOCKET;
    InterlockedExchange(&g_stop, 0);
    InterlockedExchange(&g_sessionDead, 0);
    InterlockedExchange(&g_serviceStopped, 0);
    InterlockedExchange(&g_comOp, 0);
    if (g_stopEvent == NULL)
    {
        g_stopEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    }

    ResolveAppPaths();

    bool service = false;
    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "--service") == 0)
        {
            service = true;
        }
        else if (strcmp(argv[i], "--install") == 0)
        {
            g_consoleMode = true;
            InitLogging();
            LoadConfig();
            LogMessage(LOG_INFO, "TunnelServer starting (maintenance mode)");
            bool ok = InstallService();
            if (ok)
            {
                printf("Service installed successfully.\n");
            }
            else
            {
                printf("Service installation failed (error %lu).\n",
                       (unsigned long)GetLastError());
            }
            ShutdownLogging();
            DeleteCriticalSection(&g_socketLock);
            DeleteCriticalSection(&g_logLock);
            return ok ? 0 : 1;
        }
        else if (strcmp(argv[i], "--uninstall") == 0)
        {
            g_consoleMode = true;
            InitLogging();
            LoadConfig();
            LogMessage(LOG_INFO, "TunnelServer starting (maintenance mode)");
            bool ok = UninstallService();
            if (ok)
            {
                printf("Service removed successfully.\n");
            }
            else
            {
                printf("Service removal failed (error %lu).\n",
                       (unsigned long)GetLastError());
            }
            ShutdownLogging();
            DeleteCriticalSection(&g_socketLock);
            DeleteCriticalSection(&g_logLock);
            return ok ? 0 : 1;
        }
        else
        {
            printf("Usage: %s [--service | --install | --uninstall]\n", argv[0]);
            DeleteCriticalSection(&g_socketLock);
            DeleteCriticalSection(&g_logLock);
            return 1;
        }
    }

    g_consoleMode = !service;
    InitLogging();
    LogMessage(LOG_INFO, "TunnelServer starting (service=%s, exeDir=%s)",
               service ? "yes" : "no", g_appDir.c_str());
    LoadConfig();
    LogMessage(LOG_INFO,
               "Server config loaded: ini=%s port=%d progid=%s rate=%lu ms deadband=%.2f logLevel=%d",
               g_iniPath.c_str(), g_config.port, g_config.opcProgId.c_str(),
               (unsigned long)g_config.updateRate, (double)g_config.deadband,
               g_config.logLevel);
    LogFlush();

    int exitCode = 0;
    if (service)
    {
        SERVICE_TABLE_ENTRYA serviceTable[] =
        {
            { (LPSTR)SERVER_SERVICE_NAME, (LPSERVICE_MAIN_FUNCTIONA)ServiceMain },
            { NULL, NULL }
        };
        if (!StartServiceCtrlDispatcherA(serviceTable))
        {
            LogMessage(LOG_ERROR, "StartServiceCtrlDispatcherA failed: %lu",
                       (unsigned long)GetLastError());
            exitCode = 1;
        }
    }
    else
    {
        SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
        exitCode = RunServer(false);
    }

    ShutdownLogging();
    DeleteCriticalSection(&g_socketLock);
    DeleteCriticalSection(&g_logLock);
    return exitCode;
}
