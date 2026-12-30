#include "TunnelProtocol.h"

#include <opcda.h>
#include <opcerror.h>
#include <unilog.h>
#include <lightopc.h>

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

#include <map>
#include <set>
#include <string>
#include <vector>

#include <wchar.h>

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

#define CLIENT_SERVICE_NAME "OpcDaTunnelClient"
#define CLIENT_DISPLAY_NAME "OPC DA Tunnel Client"

#define LOG_ERROR 0
#define LOG_WARN  1
#define LOG_INFO  2
#define LOG_DEBUG 3

/* v1.1.4 runtime profile (TunnelClient)
 *
 * - TunnelClient.log is opened by absolute path from the .exe directory with
 *   FILE_APPEND_DATA | FILE_SHARE_READ | FILE_SHARE_WRITE before config,
 *   LightOPC and COM registration; LogFlush() is called at connect,
 *   subscribe, data-change diagnostics, disconnect and timeouts.
 * - MSG_SUBSCRIBE_ACK (wire type 9) is diagnostics-only; older servers may
 *   omit it.
 * - MSG_BROWSE_RESP_TREE supplies explicit path segments.  LightOPC display
 *   names use those segments; fullItemId remains the exact server ItemID for
 *   handle/tagId mapping, subscription and writes.
 * - Live Zond2006 profile: 15,696 tags (7,848 under each root Zond/Зонд),
 *   DATA_CHANGE quality 0x00C0.
 */

/* lolog определён в LightOPC (lservice.cpp); здесь только объявление из options.h */

static const GUID CLSID_TunnelClientServer =
{
    0x8f3c7a10, 0x5b2e, 0x4c9d,
    { 0x9a, 0x41, 0x2d, 0x7e, 0x6b, 0x10, 0xc3, 0x51 }
};

struct ClientConfig
{
    std::string serverIp;
    int serverPort;
    std::string localProgId;
    DWORD reconnectIntervalMs;
    int logLevel;
};

static ClientConfig g_config;
static std::string g_configPath;   /* --config <path>: explicit client.ini path (default: exe dir) */
static std::string g_appDir;
static std::string g_iniPath;
static std::string g_logPath;

static bool RegisterComSecurity();

static CRITICAL_SECTION g_logLock;
static CRITICAL_SECTION g_socketLock;
static CRITICAL_SECTION g_tagLock;
static CRITICAL_SECTION g_pendingLock;
static CRITICAL_SECTION g_writeOpLock;
static HANDLE g_logHandle = INVALID_HANDLE_VALUE;
static int g_logLevel = LOG_INFO;
static bool g_consoleMode = true;
static volatile LONG g_stop = 0;

static volatile LONG g_comInitialized = 0;
static SERVICE_STATUS_HANDLE g_statusHandle = NULL;
static SERVICE_STATUS g_serviceStatus;

static SOCKET g_socket = INVALID_SOCKET;
static bool g_connected = false;
static volatile LONG g_connectionGeneration = 0;
static volatile LONG g_writeRequestSeq = 0;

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

static loService* g_service = NULL;
static DWORD g_regCookie = 0;
static LONG g_classFactoryRef = 1;

/* Branch separator for hierarchical namespace browsing.  Matches the
 * separator used by the remote OPC server's ItemIDs (e.g. '/' or '.').  Zero
 * means flat namespace (no hierarchy).  */
static char g_branchSep = '/';

struct TagRecord
{
    /* name is the short display path registered in LightOPC and returned by
     * the browse interfaces (segments joined by g_branchSep).  fullItemId is
     * the original ItemID of the remote OPC server and is the value sent to
     * TunnelServer for subscription/write requests.  They must never be
     * confused: UI/browse uses name, IPC uses fullItemId. */
    std::string name;
    std::string fullItemId;
    std::wstring wideName;
    loTagId tagId;
    volatile LONG handle;
    WORD lastQuality;
    unsigned int dataUpdates;
};

static std::vector<TagRecord*> g_tags;
static std::map<std::string, TagRecord*> g_tagsByName;
static std::map<std::string, TagRecord*> g_tagsByItemId;
static std::map<unsigned int, TagRecord*> g_handleToTag;

struct PendingWrite
{
    HANDLE event;
    unsigned int requestId;
    std::vector<HRESULT> results;
    bool completed;
    bool failed;
};

static PendingWrite* g_pendingWrite = NULL;

static bool IsValidUtf8Bytes(const char* s, size_t n)
{
    size_t i = 0;
    while (i < n)
    {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80)
        {
            ++i;
            continue;
        }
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

/* Convert UTF-8 text to CP1251 for the log file / XP console.  Tolerates
 * mixed input: valid UTF-8 chars are converted, invalid bytes (already
 * CP1251) are copied through as-is (no double conversion). */
static std::string Utf8ToCp1251ForLog(const char* s)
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

    std::string logLine = Utf8ToCp1251ForLog(line);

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

/* Normalize incoming tunnel text to UTF-8, tolerating mixed content: valid
 * UTF-8 sequences are kept byte-for-byte, while invalid bytes (CP1251 from an
 * ANSI source) are converted one by one CP1251 -> UTF-16 -> UTF-8.  This
 * never double-encodes valid UTF-8 and never produces U+00xx mojibake. */
static void NormalizeIncomingUtf8(std::string& s)
{
    if (s.empty())
    {
        return;
    }
    std::string out;
    out.reserve(s.size() + 8);
    size_t len = s.size();
    size_t i = 0;
    bool changed = false;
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
                cp > 0x10FFFFu)
            {
                valid = false;
            }
        }
        if (valid)
        {
            out.append(s, i, need + 1);
            i += need + 1;
            continue;
        }
        /* Invalid UTF-8 byte: treat as a single CP1251 byte. */
        char b = (char)c;
        WCHAR wc = 0;
        if (MultiByteToWideChar(1251, 0, &b, 1, &wc, 1) > 0)
        {
            char mb[8];
            int n = WideCharToMultiByte(CP_UTF8, 0, &wc, 1, mb, sizeof(mb), NULL, NULL);
            if (n > 0)
            {
                out.append(mb, (size_t)n);
                ++i;
                changed = true;
                continue;
            }
        }
        out.push_back((char)c);
        ++i;
    }
    if (changed)
    {
        s.swap(out);
    }
}

/* Strict UTF-8 -> UTF-16 (no byte-per-char lossy fallback). */
static bool Utf8ToWideStrict(const std::string& utf8, std::wstring& wide)
{
    std::string normalized = utf8;
    NormalizeIncomingUtf8(normalized);
    return TunnelUtf8ToWide(normalized, wide);
}

static std::string HexBytesForLog(const std::string& s, size_t maxBytes)
{
    static const char* hexDigits = "0123456789ABCDEF";
    std::string out;
    size_t n = (s.size() < maxBytes) ? s.size() : maxBytes;
    for (size_t i = 0; i < n; ++i)
    {
        unsigned char b = (unsigned char)s[i];
        if (i > 0) { out.push_back(' '); }
        out.push_back(hexDigits[(b >> 4) & 0x0F]);
        out.push_back(hexDigits[b & 0x0F]);
    }
    return out;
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
    g_iniPath = g_appDir + "\\client.ini";
    g_logPath = g_appDir + "\\TunnelClient.log";
}

static void ResolveConfigPaths()
{
    if (!g_configPath.empty())
    {
        g_iniPath = g_configPath;
        std::string full = g_configPath;
        std::string::size_type pos = full.find_last_of("\\/");
        if (pos == std::string::npos)
        {
            g_logPath = g_appDir + "\\TunnelClient.log";
        }
        else
        {
            g_logPath = full.substr(0, pos) + "\\TunnelClient.log";
        }
    }
    else
    {
        g_iniPath = g_appDir + "\\client.ini";
        g_logPath = g_appDir + "\\TunnelClient.log";
    }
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
    g_config.serverIp = ReadIniString("Client", "ServerIp", "127.0.0.1");
    if (g_config.serverIp.empty())
    {
        g_config.serverIp = "127.0.0.1";
    }

    g_config.serverPort = ReadIniInt("Client", "ServerPort", 9000);
    if (g_config.serverPort < 1 || g_config.serverPort > 65535)
    {
        g_config.serverPort = 9000;
    }

    g_config.localProgId = ReadIniString("Client", "LocalProgId", "OPC.TunnelClient");
    if (g_config.localProgId.empty())
    {
        g_config.localProgId = "OPC.TunnelClient";
    }

    int reconnect = ReadIniInt("Client", "ReconnectIntervalMs", 3000);
    if (reconnect < 100)
    {
        reconnect = 100;
    }
    g_config.reconnectIntervalMs = (DWORD)reconnect;

    std::string branchSep = ReadIniString("Client", "BranchSep", "/");
    if (branchSep.size() == 1)
    {
        g_branchSep = branchSep[0];
    }
    else if (branchSep.empty())
    {
        g_branchSep = 0; /* flat namespace */
    }
    else
    {
        LogMessage(LOG_WARN, "BranchSep must be a single character, using '/'");
        g_branchSep = '/';
    }

    g_config.logLevel = ReadIniInt("Client", "LogLevel", LOG_INFO);
    if (g_config.logLevel < LOG_ERROR)
    {
        g_config.logLevel = LOG_ERROR;
    }
    if (g_config.logLevel > LOG_DEBUG)
    {
        g_config.logLevel = LOG_DEBUG;
    }
    g_logLevel = g_config.logLevel;
}

static bool InitLogging()
{
    g_logHandle = CreateFileA(g_logPath.c_str(), GENERIC_READ | FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_logHandle == INVALID_HANDLE_VALUE)
    {
        LogMessage(LOG_WARN, "Cannot open log file: %s (error=%lu)",
                   g_logPath.c_str(), (unsigned long)GetLastError());
        return false;
    }
    /* Log is written in CP1251 (no BOM): Windows XP editors/Notepad read
     * Cyrillic correctly.  If an old UTF-8-BOM log is present, rotate it to
     * .old and start a fresh CP1251 log (no BOM). */
    DWORD fileSize = GetFileSize(g_logHandle, NULL);
    if (fileSize > 0)
    {
        unsigned char head[3] = { 0, 0, 0 };
        DWORD readBytes = 0;
        SetFilePointer(g_logHandle, 0, NULL, FILE_BEGIN);
        ReadFile(g_logHandle, head, 3, &readBytes, NULL);
        SetFilePointer(g_logHandle, 0, NULL, FILE_END);
        if (readBytes >= 3 && head[0] == 0xEF && head[1] == 0xBB && head[2] == 0xBF)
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
    }
    LogMessage(LOG_INFO, "Log opened: %s (share=read)", g_logPath.c_str());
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

    /* Upgrade path: CreateServiceA() fails with ERROR_SERVICE_EXISTS when the
     * service is already installed and keeps the old image path, so the old
     * release folder stays in use.  Repoint the existing service instead. */
    SC_HANDLE existing = OpenServiceA(scm, CLIENT_SERVICE_NAME, SERVICE_ALL_ACCESS);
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
        RegisterComSecurity(); /* AppID Launch/Access permissions for DCOM activation */
        return true;
    }

    SC_HANDLE service = CreateServiceA(scm,
                                       CLIENT_SERVICE_NAME,
                                       CLIENT_DISPLAY_NAME,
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
    LogMessage(LOG_INFO, "Service installed: %s", CLIENT_SERVICE_NAME);
    RegisterComSecurity(); /* AppID Launch/Access permissions for DCOM activation */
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

    SC_HANDLE service = OpenServiceA(scm, CLIENT_SERVICE_NAME,
                                     DELETE | SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (service == NULL)
    {
        DWORD err = GetLastError();
        LogMessage(LOG_ERROR, "OpenServiceA failed: %lu", (unsigned long)err);
        CloseServiceHandle(scm);
        return false;
    }

    /* DeleteService() only marks the service for deletion; a running process
     * keeps the old .exe locked until it is stopped.  Stop and wait first. */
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
               CLIENT_SERVICE_NAME, stopped ? "yes" : "no");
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
    SetServiceStatus(g_statusHandle, &g_serviceStatus);
}

static void WINAPI ServiceCtrlHandler(DWORD controlCode)
{
    if (controlCode == SERVICE_CONTROL_STOP || controlCode == SERVICE_CONTROL_SHUTDOWN)
    {
        InterlockedExchange(&g_stop, 1);
        ReportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 5000);
    }
    else if (controlCode == SERVICE_CONTROL_INTERROGATE)
    {
        SetServiceStatus(g_statusHandle, &g_serviceStatus);
    }
}

static bool IsConnected()
{
    EnterCriticalSection(&g_socketLock);
    bool connected = g_connected && (g_socket != INVALID_SOCKET);
    LeaveCriticalSection(&g_socketLock);
    return connected;
}

static bool SendFrameClient(unsigned char messageType, const TunnelBytes& payload)
{
    bool result = false;
    EnterCriticalSection(&g_socketLock);
    if (g_connected && g_socket != INVALID_SOCKET)
    {
        LONG connectionGeneration = InterlockedCompareExchange(
            (volatile LONG*)&g_connectionGeneration, 0, 0);
        result = TunnelSendFrame(g_socket, messageType, payload, &g_stop);
        if (!result)
        {
            DWORD sendError = (DWORD)WSAGetLastError();
            LogMessage(LOG_WARN,
                       "Send frame type=%u(%s) failed: socket error=%lu, payload=%lu bytes (connection=%ld); shutting down socket",
                       (unsigned int)messageType, TunnelMessageName(messageType),
                       (unsigned long)sendError, (unsigned long)payload.size(),
                       connectionGeneration);
            shutdown(g_socket, SD_BOTH);
        }
        else
        {
            LogMessage(messageType == MSG_HEARTBEAT ? LOG_DEBUG : LOG_INFO,
                       "Send frame type=%u(%s) payload=%lu bytes (connection=%ld)",
                       (unsigned int)messageType, TunnelMessageName(messageType),
                       (unsigned long)payload.size(), connectionGeneration);
        }
    }
    else
    {
        LogMessage(LOG_DEBUG,
                   "Drop send type=%u(%s): not connected (payload=%lu bytes)",
                   (unsigned int)messageType, TunnelMessageName(messageType),
                   (unsigned long)payload.size());
    }
    LeaveCriticalSection(&g_socketLock);
    return result;
}

static void FailPendingWrite()
{
    EnterCriticalSection(&g_pendingLock);
    if (g_pendingWrite != NULL && !g_pendingWrite->completed)
    {
        LogMessage(LOG_WARN,
                   "Failing pending write request %u (%lu item results) because the tunnel disconnected",
                   g_pendingWrite->requestId,
                   (unsigned long)g_pendingWrite->results.size());
        g_pendingWrite->completed = true;
        g_pendingWrite->failed = true;
        SetEvent(g_pendingWrite->event);
    }
    LeaveCriticalSection(&g_pendingLock);
}

static SOCKET ConnectToServer()
{
    std::string host = g_config.serverIp;
    LogMessage(LOG_INFO, "TCP connect attempt: %s:%d (role=session)",
               host.c_str(), g_config.serverPort);
    in_addr address;
    ZeroMemory(&address, sizeof(address));
    address.s_addr = inet_addr(host.c_str());
    if (address.s_addr == INADDR_NONE)
    {
        HOSTENT* hostEntry = gethostbyname(host.c_str());
        if (hostEntry == NULL || hostEntry->h_addr_list == NULL ||
            hostEntry->h_addr_list[0] == NULL)
        {
            LogMessage(LOG_WARN, "Cannot resolve server host '%s'", host.c_str());
            LogFlush();
            return INVALID_SOCKET;
        }
        memcpy(&address, hostEntry->h_addr_list[0], sizeof(address));
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
    {
        LogMessage(LOG_WARN, "socket() failed: %d", WSAGetLastError());
        LogFlush();
        return INVALID_SOCKET;
    }

    sockaddr_in serverAddress;
    ZeroMemory(&serverAddress, sizeof(serverAddress));
    serverAddress.sin_family = AF_INET;
    serverAddress.sin_addr = address;
    serverAddress.sin_port = htons((u_short)g_config.serverPort);

    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);

    int connectResult = connect(s, (sockaddr*)&serverAddress, sizeof(serverAddress));
    bool connected = (connectResult == 0);
    if (connected)
    {
        LogMessage(LOG_DEBUG, "connect() to %s:%d completed immediately",
                   host.c_str(), g_config.serverPort);
    }

    if (!connected)
    {
        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS)
        {
            LogMessage(LOG_WARN, "connect() to %s:%d failed: %d",
                       host.c_str(), g_config.serverPort, err);
            LogFlush();
            closesocket(s);
            return INVALID_SOCKET;
        }
        LogMessage(LOG_DEBUG, "connect() to %s:%d pending: %d",
                   host.c_str(), g_config.serverPort, err);

        DWORD start = GetTickCount();
        for (;;)
        {
            if (InterlockedCompareExchange(&g_stop, 1, 1) != 0)
            {
                closesocket(s);
                return INVALID_SOCKET;
            }
            fd_set writeSet;
            fd_set exceptSet;
            FD_ZERO(&writeSet);
            FD_ZERO(&exceptSet);
            FD_SET(s, &writeSet);
            FD_SET(s, &exceptSet);
            struct timeval tv;
            tv.tv_sec = 0;
            tv.tv_usec = 200000;
            int selected = select(0, NULL, &writeSet, &exceptSet, &tv);
            if (selected == SOCKET_ERROR)
            {
                LogMessage(LOG_WARN, "select() during connect failed: %d", WSAGetLastError());
                LogFlush();
                closesocket(s);
                return INVALID_SOCKET;
            }
            if (selected > 0)
            {
                if (FD_ISSET(s, &exceptSet))
                {
                    LogMessage(LOG_WARN, "connect() to %s:%d failed with exception",
                               host.c_str(), g_config.serverPort);
                    LogFlush();
                    closesocket(s);
                    return INVALID_SOCKET;
                }
                if (FD_ISSET(s, &writeSet))
                {
                    int socketError = 0;
                    int errorLength = sizeof(socketError);
                    getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&socketError, &errorLength);
                    if (socketError == 0)
                    {
                        connected = true;
                        break;
                    }
                    LogMessage(LOG_WARN, "connect() to %s:%d failed: %d",
                               host.c_str(), g_config.serverPort, socketError);
                    LogFlush();
                    closesocket(s);
                    return INVALID_SOCKET;
                }
            }
            if (GetTickCount() - start >= 5000u)
            {
                LogMessage(LOG_WARN, "connect() to %s:%d timed out",
                           host.c_str(), g_config.serverPort);
                LogFlush();
                closesocket(s);
                return INVALID_SOCKET;
            }
        }
    }

    u_long blocking = 0;
    ioctlsocket(s, FIONBIO, &blocking);

    DWORD timeout = 60000;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof(timeout));
    timeout = 60000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
    BOOL noDelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&noDelay, sizeof(noDelay));

    /* Keepalive for long Browse/Subscribe operations. */
    {
        BOOL keepAlive = TRUE;
        setsockopt(s, SOL_SOCKET, SO_KEEPALIVE,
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
        WSAIoctl(s, SIO_KEEPALIVE_VALS, &ka, sizeof(ka),
                 NULL, 0, &returned, NULL, NULL);
    }
    LogMessage(LOG_INFO, "TCP connect succeeded: %s:%d (connectResult=%d, role=session)",
               host.c_str(), g_config.serverPort, connectResult);
    LogFlush();
    return s;
}

/* ------------------------------------------------------------------ */
/* Display tree: displayName (short, per-segment) vs fullItemId        */
/* ------------------------------------------------------------------ */

#define DISPLAY_MAX_DEPTH 128

static bool IsDisplaySpaceWChar(wchar_t ch)
{
    if (ch == 0x20 || ch == 0x09 || ch == 0x0A || ch == 0x0D ||
        ch == 0x0B || ch == 0x0C)
    {
        return true;
    }
    if (ch == 0x00A0 || ch == 0x1680 || ch == 0x2028 || ch == 0x2029 ||
        ch == 0x202F || ch == 0x205F || ch == 0x3000 || ch == 0xFEFF)
    {
        return true;
    }
    if (ch >= 0x2000 && ch <= 0x200A)
    {
        return true;
    }
    if (ch > 0 && ch < 0x20)
    {
        return true;
    }
    return ch == 0x7F;
}

static void TrimDisplaySegmentW(const std::wstring& input, std::wstring& output)
{
    size_t begin = 0;
    size_t end = input.size();
    while (begin < end && IsDisplaySpaceWChar(input[begin]))
    {
        ++begin;
    }
    while (end > begin && IsDisplaySpaceWChar(input[end - 1]))
    {
        --end;
    }

    /* Collapse internal whitespace runs (including NBSP) to one space so
     * "РЕСТАРТЫ  М" and "РЕСТАРТЫ M" cannot become two visual twins. */
    output.clear();
    output.reserve(end - begin);
    bool inSpace = false;
    for (size_t i = begin; i < end; ++i)
    {
        wchar_t ch = input[i];
        if (IsDisplaySpaceWChar(ch))
        {
            if (!inSpace)
            {
                output.push_back((wchar_t)0x20);
                inSpace = true;
            }
        }
        else
        {
            output.push_back(ch);
            inSpace = false;
        }
    }
}

/* Locale-independent case folding for node keys.  LightOPC uses _wcsicmp,
 * which on Windows 2000/MSVCRT under the C locale does not fold Cyrillic,
 * so visually identical nodes ("М"/"м") survived as separate branches. */
static wchar_t FoldDisplayChar(wchar_t ch)
{
    if (ch >= L'A' && ch <= L'Z')
    {
        return (wchar_t)(ch + 0x20);
    }
    if (ch >= (wchar_t)0x0410 && ch <= (wchar_t)0x042F)
    {
        return (wchar_t)(ch + 0x20); /* Cyrillic А-Я -> а-я */
    }
    if (ch >= (wchar_t)0x0400 && ch <= (wchar_t)0x040F)
    {
        return (wchar_t)(ch + 0x50); /* Ѐ-Џ -> ѐ-џ, incl. І/Ї */
    }
    if (ch == (wchar_t)0x0401)
    {
        return (wchar_t)0x0451; /* Ё -> ё */
    }
    if (ch >= (wchar_t)0x0391 && ch <= (wchar_t)0x03A9 && ch != (wchar_t)0x03A2)
    {
        return (wchar_t)(ch + 0x20); /* Greek */
    }
    if (ch == (wchar_t)0x03C2)
    {
        return (wchar_t)0x03C3; /* final sigma */
    }
    return ch;
}

static void ToWideLossy(const std::string& utf8, std::wstring& wide)
{
    /* Strict conversion only: normalize mixed UTF-8/CP1251 and convert via
     * MultiByteToWideChar(CP_UTF8).  Never expand raw bytes into U+00xx. */
    wide.clear();
    Utf8ToWideStrict(utf8, wide);
}

static std::string FoldDisplayUtf8(const std::string& utf8)
{
    std::wstring wide;
    ToWideLossy(utf8, wide);
    for (size_t i = 0; i < wide.size(); ++i)
    {
        wide[i] = FoldDisplayChar(wide[i]);
    }
    std::string folded;
    if (!TunnelWideToUtf8(wide, folded))
    {
        folded = utf8;
    }
    return folded;
}

static std::string FoldDisplaySegmentW(const std::wstring& segment)
{
    std::wstring trimmed;
    TrimDisplaySegmentW(segment, trimmed);
    for (size_t i = 0; i < trimmed.size(); ++i)
    {
        trimmed[i] = FoldDisplayChar(trimmed[i]);
    }
    std::string folded;
    if (!TunnelWideToUtf8(trimmed, folded))
    {
        folded.clear();
    }
    return folded;
}

struct DisplayNode
{
    std::string display;
    std::string path;
    std::map<std::string, DisplayNode*> children;

    ~DisplayNode()
    {
        std::map<std::string, DisplayNode*>::iterator it;
        for (it = children.begin(); it != children.end(); ++it)
        {
            delete it->second;
        }
    }
};

static std::string JoinDisplayPath(const std::string& parent, const std::string& segment)
{
    if (parent.empty())
    {
        return segment;
    }
    if (g_branchSep == 0)
    {
        return segment;
    }
    std::string result(parent);
    result.push_back(g_branchSep);
    result += segment;
    return result;
}

/* Split the remote ItemID into display segments.  When g_branchSep is 0 the
 * namespace is flat and the whole ItemID is a single leaf name.  browseName is
 * only a display hint (e.g. the short Zond leaf name); fullItemId is never
 * modified. */
static bool SplitDisplaySegments(const std::string& fullItemId,
                                 const std::string& browseName,
                                 std::vector<std::wstring>& segments)
{
    segments.clear();
    if (fullItemId.empty())
    {
        return false;
    }
    if (g_branchSep == 0)
    {
        std::wstring whole;
        ToWideLossy(browseName.empty() ? fullItemId : browseName, whole);
        std::wstring trimmed;
        TrimDisplaySegmentW(whole, trimmed);
        if (!trimmed.empty())
        {
            segments.push_back(trimmed);
        }
        return !segments.empty();
    }

    std::string pathPart = fullItemId;
    std::wstring leafOverride;
    bool hasLeafOverride = false;
    if (!browseName.empty() && browseName != fullItemId &&
        fullItemId.size() > browseName.size() &&
        fullItemId.compare(fullItemId.size() - browseName.size(),
                           browseName.size(), browseName) == 0 &&
        fullItemId[fullItemId.size() - browseName.size() - 1] == g_branchSep)
    {
        std::wstring wideLeaf;
        ToWideLossy(browseName, wideLeaf);
        std::wstring trimmedLeaf;
        TrimDisplaySegmentW(wideLeaf, trimmedLeaf);
        if (!trimmedLeaf.empty())
        {
            pathPart = fullItemId.substr(0, fullItemId.size() - browseName.size() - 1);
            leafOverride = trimmedLeaf;
            hasLeafOverride = true;
        }
    }

    size_t start = 0;
    while (start < pathPart.size())
    {
        size_t pos = pathPart.find(g_branchSep, start);
        size_t end = (pos == std::string::npos) ? pathPart.size() : pos;
        if (end > start)
        {
            std::string part(pathPart, start, end - start);
            std::wstring wide;
            ToWideLossy(part, wide);
            std::wstring trimmed;
            TrimDisplaySegmentW(wide, trimmed);
            if (!trimmed.empty())
            {
                segments.push_back(trimmed);
            }
        }
        if (pos == std::string::npos)
        {
            break;
        }
        start = pos + 1;
    }
    if (hasLeafOverride)
    {
        segments.push_back(leafOverride);
    }
    if (segments.size() > DISPLAY_MAX_DEPTH)
    {
        segments.resize(DISPLAY_MAX_DEPTH);
    }
    return !segments.empty();
}

/* Build a canonical display path for a new tag.  Branch segments are
 * de-duplicated by folded key (first spelling wins), so visually identical
 * branches collapse into a single node.  The returned name is globally
 * unique under the same folding and therefore safe for LightOPC. */
static std::string BuildDisplayPath(DisplayNode* root,
                                    const std::vector<std::wstring>& segments,
                                    const std::set<std::string>& usedFold,
                                    unsigned int* suffixCount)
{
    if (root == NULL || segments.empty())
    {
        return std::string();
    }

    DisplayNode* node = root;
    size_t branchCount = segments.size() - 1;
    for (size_t i = 0; i < branchCount; ++i)
    {
        std::string key = FoldDisplaySegmentW(segments[i]);
        if (key.empty())
        {
            continue;
        }
        std::map<std::string, DisplayNode*>::iterator it = node->children.find(key);
        if (it == node->children.end())
        {
            std::string display;
            if (!TunnelWideToUtf8(segments[i], display))
            {
                display = key;
            }
            DisplayNode* child = new DisplayNode();
            child->display = display;
            child->path = JoinDisplayPath(node->path, display);
            node->children[key] = child;
            node = child;
        }
        else
        {
            node = it->second;
        }
    }

    std::wstring leafWide = segments.back();
    std::string leaf;
    if (!TunnelWideToUtf8(leafWide, leaf) || leaf.empty())
    {
        leaf = FoldDisplaySegmentW(leafWide);
    }
    if (leaf.empty())
    {
        return std::string();
    }

    std::string candidate = JoinDisplayPath(node->path, leaf);
    if (usedFold.find(FoldDisplayUtf8(candidate)) == usedFold.end())
    {
        return candidate;
    }

    for (unsigned int n = 2; n < 10000u; ++n)
    {
        char number[16];
        _snprintf(number, sizeof(number) - 1, " (%u)", n);
        number[sizeof(number) - 1] = 0;
        std::string suffixedLeaf = leaf;
        suffixedLeaf += number;
        std::string suffixedPath = JoinDisplayPath(node->path, suffixedLeaf);
        if (usedFold.find(FoldDisplayUtf8(suffixedPath)) == usedFold.end())
        {
            if (suffixCount != NULL)
            {
                ++(*suffixCount);
            }
            return suffixedPath;
        }
    }
    if (suffixCount != NULL)
    {
        ++(*suffixCount);
    }
    return candidate;
}

/* AddItems() may be called by a client with the original (full) ItemID, e.g.
 * from a saved configuration.  LightOPC looks the display name up first; if
 * that fails this callback resolves the remote ItemID to the same tag. */
/* Recover a possibly mixed ItemID: ASCII stays ASCII, wide chars U+00xx are
 * treated as CP1251 bytes (byte-for-byte widened by legacy ANSI COM clients)
 * and converted to UTF-8, wider chars are encoded as normal UTF-8. */
static std::string RecoverMixedItemIdUtf8(const std::wstring& wide)
{
    std::string out;
    out.reserve(wide.size() * 2);
    for (size_t i = 0; i < wide.size(); ++i)
    {
        unsigned int ch = (unsigned int)wide[i];
        if (ch < 0x80u)
        {
            out.push_back((char)ch);
        }
        else if (ch <= 0xFFu)
        {
            char byteVal = (char)(ch & 0xFF);
            WCHAR wc = 0;
            if (MultiByteToWideChar(1251, 0, &byteVal, 1, &wc, 1) > 0)
            {
                char mb[8];
                int n = WideCharToMultiByte(CP_UTF8, 0, &wc, 1, mb, sizeof(mb), NULL, NULL);
                if (n > 0) { out.append(mb, (size_t)n); }
            }
        }
        else
        {
            WCHAR wc = (WCHAR)ch;
            char mb[8];
            int n = WideCharToMultiByte(CP_UTF8, 0, &wc, 1, mb, sizeof(mb), NULL, NULL);
            if (n > 0) { out.append(mb, (size_t)n); }
        }
    }
    return out;
}

static HRESULT AskItemIdCallback(const loCaller* caller, loTagId* ti,
                                 void** acpa, const loWchar* itemid,
                                 const loWchar* accpath, int vartype, int goal)
{
    (void)caller;
    (void)accpath;
    (void)vartype;
    (void)goal;

    if (acpa != NULL)
    {
        *acpa = NULL;
    }
    if (ti == NULL)
    {
        return E_POINTER;
    }
    *ti = 0;
    if (itemid == NULL || itemid[0] == 0)
    {
        return OPC_E_INVALIDITEMID;
    }

    std::wstring wide(itemid);
    std::string fullItemId;
    if (!TunnelWideToUtf8(wide, fullItemId))
    {
        return OPC_E_INVALIDITEMID;
    }
    NormalizeIncomingUtf8(fullItemId);

    /* Some OPC clients (or old saved configs) send a CP1251 byte string
     * widened byte-for-byte ("Çîíä...").  Recover it by mapping U+00xx back
     * to bytes and normalizing CP1251 -> UTF-8. */
    std::string legacy;
    {
        bool allLow = true;
        legacy.reserve(wide.size());
        for (size_t i = 0; i < wide.size(); ++i)
        {
            if ((unsigned int)wide[i] > 0xFFu) { allLow = false; break; }
            legacy.push_back((char)(wide[i] & 0xFF));
        }
        if (allLow)
        {
            NormalizeIncomingUtf8(legacy);
        }
        else
        {
            legacy.clear();
        }
    }

    /* Mixed recovery: ASCII + U+00xx CP1251 tail + possible UTF-16 chars. */
    std::string mixed = RecoverMixedItemIdUtf8(wide);

    const std::string* idCandidates[3] = { &fullItemId, &mixed, &legacy };
    const char* idNames[3] = { "utf8", "mixed", "legacy" };

    bool found = false;
    int matchedCandidate = -1;
    const char* matchedMap = "";
    EnterCriticalSection(&g_tagLock);
    for (int c = 0; c < 3 && !found; ++c)
    {
        if (idCandidates[c] == NULL || idCandidates[c]->empty()) { continue; }
        std::map<std::string, TagRecord*>::iterator it =
            g_tagsByItemId.find(*idCandidates[c]);
        if (it != g_tagsByItemId.end() && it->second != NULL &&
            it->second->tagId != 0)
        {
            *ti = it->second->tagId;
            found = true;
            matchedCandidate = c;
            matchedMap = "byItemId";
        }
    }
    for (int c = 0; c < 3 && !found; ++c)
    {
        if (idCandidates[c] == NULL || idCandidates[c]->empty()) { continue; }
        std::map<std::string, TagRecord*>::iterator it2 =
            g_tagsByName.find(*idCandidates[c]);
        if (it2 != g_tagsByName.end() && it2->second != NULL &&
            it2->second->tagId != 0)
        {
            *ti = it2->second->tagId;
            found = true;
            matchedCandidate = c;
            matchedMap = "byName";
        }
    }
    LeaveCriticalSection(&g_tagLock);

    /* Diagnostic: incoming LPCWSTR hex + CP1251 recovery + canonical keys. */
    static unsigned int askLogCount = 0;
    if (!found || askLogCount < 20)
    {
        std::string hex;
        for (size_t i = 0; i < wide.size() && i < 80; ++i)
        {
            char part[16];
            _snprintf(part, sizeof(part) - 1, "U+%04X ", (unsigned int)(wide[i] & 0xFFFF));
            part[sizeof(part) - 1] = 0;
            hex += part;
        }
        LogMessage(found ? LOG_DEBUG : LOG_WARN,
                   "AskItemID %s: wide=[%s] utf8='%s' mixed='%s' legacy='%s' matched=%s(%s) tagId=%u",
                   found ? "hit" : "MISS",
                   hex.c_str(),
                   fullItemId.substr(0, 180).c_str(),
                   mixed.substr(0, 180).c_str(),
                   legacy.substr(0, 180).c_str(),
                   matchedCandidate >= 0 ? idNames[matchedCandidate] : "-",
                   matchedMap,
                   (unsigned int)(*ti));
        if (askLogCount < 1000000u) { ++askLogCount; }
    }
    return found ? S_OK : OPC_E_UNKNOWNITEMID;
}

static void MarkAllTagsCommFailure()
{
    std::vector<loTagValue> updates;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);

    EnterCriticalSection(&g_tagLock);
    for (size_t i = 0; i < g_tags.size(); ++i)
    {
        TagRecord* record = g_tags[i];
        if (record == NULL || record->tagId == 0)
        {
            continue;
        }
        record->handle = 0;
        record->lastQuality = (WORD)OPC_QUALITY_COMM_FAILURE;
        loTagValue value;
        ZeroMemory(&value, sizeof(value));
        VariantInit(&value.tvValue);
        value.tvTi = record->tagId;
        value.tvState.tsTime = now;
        value.tvState.tsError = S_FALSE;
        value.tvState.tsQuality = (int)OPC_QUALITY_COMM_FAILURE;
        updates.push_back(value);
    }
    g_handleToTag.clear();
    LeaveCriticalSection(&g_tagLock);

    LogMessage(LOG_WARN,
               "Marked %lu tags as COMM_FAILURE after tunnel disconnect (connection=%ld)",
               (unsigned long)updates.size(),
               (long)InterlockedCompareExchange((volatile LONG*)&g_connectionGeneration, 0, 0));

    if (g_service != NULL && !updates.empty())
    {
        loCacheUpdate(g_service, (unsigned)updates.size(), &updates[0], NULL);
    }
}

enum BrowseResponseFormat
{
    BROWSE_FORMAT_LEGACY = 0,
    BROWSE_FORMAT_ITEMS = 1,
    BROWSE_FORMAT_TREE = 2
};

static const char* BrowseFormatName(int format)
{
    switch (format)
    {
    case BROWSE_FORMAT_TREE: return "tree";
    case BROWSE_FORMAT_ITEMS: return "items";
    default: return "legacy";
    }
}

static bool IsExplicitTreePathUsable(const TunnelBrowseItem& item)
{
    return g_branchSep != 0 && !item.pathSegments.empty();
}

static bool BuildExplicitDisplaySegments(const TunnelBrowseItem& item,
                                         std::vector<std::wstring>& segments)
{
    segments.clear();
    for (size_t i = 0; i < item.pathSegments.size(); ++i)
    {
        if (item.pathSegments[i].empty())
        {
            continue;
        }
        std::wstring wide;
        if (!Utf8ToWideStrict(item.pathSegments[i], wide) || wide.empty())
        {
            segments.clear();
            return false;
        }
        std::wstring trimmed;
        TrimDisplaySegmentW(wide, trimmed);
        if (!trimmed.empty())
        {
            segments.push_back(trimmed);
        }
    }
    if (segments.size() > DISPLAY_MAX_DEPTH)
    {
        segments.resize(DISPLAY_MAX_DEPTH);
    }
    return !segments.empty();
}

static bool ProcessBrowseResponse(const TunnelBytes& payload, int format)
{
    LogMessage(LOG_INFO,
               "Browse response received: payload=%lu bytes format=%s",
               (unsigned long)payload.size(), BrowseFormatName(format));
    std::vector<TunnelBrowseItem> items;
    if (format == BROWSE_FORMAT_TREE)
    {
        if (!TunnelDecodeBrowseTreeList(payload, items))
        {
            LogMessage(LOG_WARN, "Malformed tree browse response (payload=%lu bytes)",
                       (unsigned long)payload.size());
            return false;
        }
    }
    else if (format == BROWSE_FORMAT_ITEMS)
    {
        if (!TunnelDecodeBrowseItemList(payload, items))
        {
            LogMessage(LOG_WARN, "Malformed structured browse response (payload=%lu bytes)",
                       (unsigned long)payload.size());
            return false;
        }
    }
    else
    {
        std::vector<std::string> names;
        if (!TunnelDecodeStringList(payload, names))
        {
            LogMessage(LOG_WARN, "Malformed browse response (payload=%lu bytes)",
                       (unsigned long)payload.size());
            return false;
        }
        items.reserve(names.size());
        for (size_t i = 0; i < names.size(); ++i)
        {
            items.push_back(TunnelBrowseItem(names[i], std::string()));
        }
    }
    if (g_service == NULL)
    {
        return false;
    }

    /* Normalize incoming strings to UTF-8 once (no double conversion). */
    static bool loggedValvesTag = false;
    for (size_t i = 0; i < items.size(); ++i)
    {
        bool isValves = false;
        if (!loggedValvesTag)
        {
            if (items[i].itemId.find("Valves.") != std::string::npos ||
                items[i].browseName.find("Valves.") != std::string::npos)
            {
                isValves = true;
            }
            for (size_t j = 0; j < items[i].pathSegments.size() && !isValves; ++j)
            {
                if (items[i].pathSegments[j].find("Valves.") != std::string::npos)
                {
                    isValves = true;
                }
            }
        }
        std::string beforeItem = isValves ? items[i].itemId : std::string();
        std::string beforeBrowse = isValves ? items[i].browseName : std::string();
        std::vector<std::string> beforeSegs = isValves ? items[i].pathSegments : std::vector<std::string>();
        NormalizeIncomingUtf8(items[i].itemId);
        NormalizeIncomingUtf8(items[i].browseName);
        for (size_t j = 0; j < items[i].pathSegments.size(); ++j)
        {
            NormalizeIncomingUtf8(items[i].pathSegments[j]);
        }
        if (isValves)
        {
            loggedValvesTag = true;
            LogMessage(LOG_INFO,
                       "Valves tag BEFORE normalize: itemId hex=[%s] text='%s' browse hex=[%s] text='%s'",
                       HexBytesForLog(beforeItem, 96).c_str(),
                       beforeItem.substr(0, 220).c_str(),
                       HexBytesForLog(beforeBrowse, 96).c_str(),
                       beforeBrowse.substr(0, 220).c_str());
            for (size_t j = 0; j < beforeSegs.size() && j < 16; ++j)
            {
                LogMessage(LOG_INFO, "Valves tag BEFORE path[%lu] hex=[%s] text='%s'",
                           (unsigned long)j, HexBytesForLog(beforeSegs[j], 96).c_str(),
                           beforeSegs[j].substr(0, 220).c_str());
            }
            LogMessage(LOG_INFO,
                       "Valves tag AFTER normalize: itemId hex=[%s] text='%s' browse hex=[%s] text='%s'",
                       HexBytesForLog(items[i].itemId, 96).c_str(),
                       items[i].itemId.substr(0, 220).c_str(),
                       HexBytesForLog(items[i].browseName, 96).c_str(),
                       items[i].browseName.substr(0, 220).c_str());
            for (size_t j = 0; j < items[i].pathSegments.size() && j < 16; ++j)
            {
                LogMessage(LOG_INFO, "Valves tag AFTER path[%lu] hex=[%s] text='%s'",
                           (unsigned long)j,
                           HexBytesForLog(items[i].pathSegments[j], 96).c_str(),
                           items[i].pathSegments[j].substr(0, 220).c_str());
            }
        }
    }

    /* 1. Collapse exact duplicate canonical ItemIDs (same tag returned twice
     *    by the remote server) but never collapse distinct tags.  The key is
     *    the raw itemId, never the display name or a trimmed variant. */
    std::set<std::string> exactIds;
    std::vector<TunnelBrowseItem> uniqueItems;
    unsigned int duplicateIds = 0;
    unsigned int emptyNames = 0;
    unsigned int zondEnglish = 0;
    unsigned int zondRussian = 0;
    uniqueItems.reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i)
    {
        const TunnelBrowseItem& item = items[i];
        if (item.itemId.empty())
        {
            ++emptyNames;
            continue;
        }
        if (!exactIds.insert(item.itemId).second)
        {
            ++duplicateIds;
            continue;
        }
        if (item.itemId.compare(0, 5, "Zond.") == 0)
        {
            ++zondEnglish;
        }
        /* Canonical ItemIDs always use the Zond.* prefix; the Russian branch
         * is distinguished by its display path root (UTF-8 for "Зонд"). */
        if (!item.pathSegments.empty() &&
            item.pathSegments[0] == "\xD0\x97\xD0\xBE\xD0\xBD\xD0\xB4")
        {
            ++zondRussian;
        }
        uniqueItems.push_back(item);
    }

    LogMessage(LOG_INFO,
               "Browse response decoded: %lu names, %lu unique ItemIDs, %u duplicates, %u empty (Zond.*=%u, Zond-ru(branch Зонд)=%u)",
               (unsigned long)items.size(), (unsigned long)uniqueItems.size(),
               duplicateIds, emptyNames, zondEnglish, zondRussian);

    VARIANT initialValue;
    VariantInit(&initialValue);
    /* Must be a concrete VARTYPE: LightOPC tags created with VT_EMPTY get
     * loTF_EMPTY and AddItems/ValidateItems reject them with OPC_E_INVALIDITEMID
     * (0xC0040008) until the first update arrives.  A real update replacing
     * the type via VariantCopy happens as soon as DATA_CHANGE is received. */
    V_VT(&initialValue) = VT_R8;
    V_R8(&initialValue) = 0.0;

    EnterCriticalSection(&g_tagLock);
    g_handleToTag.clear();

    /* Existing display names are reserved up front so a rebuilt tree can
     * never hand a new tag a name that an already registered tag holds. */
    std::set<std::string> usedFold;
    std::map<std::string, TagRecord*>::iterator existing;
    for (existing = g_tagsByName.begin(); existing != g_tagsByName.end(); ++existing)
    {
        usedFold.insert(FoldDisplayUtf8(existing->first));
    }

    DisplayNode root;
    std::vector<TagRecord*> ordered;
    std::vector<std::string> subscribeIds;
    ordered.reserve(uniqueItems.size());
    subscribeIds.reserve(uniqueItems.size());

    unsigned int reused = 0;
    unsigned int added = 0;
    unsigned int suffixed = 0;
    unsigned int failed = 0;
    unsigned int skippedDepth = 0;
    unsigned int explicitPaths = 0;
    unsigned int inferredPaths = 0;

    for (size_t i = 0; i < uniqueItems.size(); ++i)
    {
        const std::string& fullItemId = uniqueItems[i].itemId;
        const std::string& browseName = uniqueItems[i].browseName;
        bool explicitPath = IsExplicitTreePathUsable(uniqueItems[i]);
        if (explicitPath)
        {
            ++explicitPaths;
        }
        else
        {
            ++inferredPaths;
        }

        TagRecord* record = NULL;

        std::map<std::string, TagRecord*>::iterator byId =
            g_tagsByItemId.find(fullItemId);
        if (byId != g_tagsByItemId.end())
        {
            record = byId->second;
            ++reused;
        }

        if (record == NULL)
        {
            std::vector<std::wstring> segments;
            if (explicitPath &&
                !BuildExplicitDisplaySegments(uniqueItems[i], segments))
            {
                explicitPath = false;
            }
            if (!explicitPath &&
                !SplitDisplaySegments(fullItemId, browseName, segments))
            {
                ++skippedDepth;
                LogMessage(LOG_WARN, "Cannot build display path for ItemID '%s'",
                           fullItemId.c_str());
                continue;
            }

            std::string display = BuildDisplayPath(&root, segments, usedFold,
                                                   &suffixed);
            if (display.empty())
            {
                /* Defensive: an empty display name would hide the tag. */
                display = fullItemId;
                if (display.empty())
                {
                    ++skippedDepth;
                    continue;
                }
            }

            std::wstring wideDisplay;
            if (!Utf8ToWideStrict(display, wideDisplay) || wideDisplay.empty())
            {
                /* Never register a tag with a corrupted/lossy name. */
                ++failed;
                LogMessage(LOG_ERROR,
                           "Cannot convert display to UTF-16 (ItemID hex=[%s] text='%s')",
                           HexBytesForLog(fullItemId, 96).c_str(),
                           fullItemId.substr(0, 220).c_str());
                continue;
            }

            record = new TagRecord();
            record->name = display;
            record->fullItemId = fullItemId;
            record->wideName = wideDisplay;
            record->tagId = 0;
            record->handle = 0;
            record->lastQuality = 0xFFFF;
            record->dataUpdates = 0;

            loTagId tagId = 0;
            int rc = loAddRealTagW(g_service, &tagId, (loRealTag)record,
                                   reinterpret_cast<const loWchar*>(record->wideName.c_str()),
                                   0, OPC_READABLE | OPC_WRITEABLE,
                                   &initialValue, 0, NULL);
            unsigned int retry = 2;
            while (rc == EEXIST && retry < 10000u)
            {
                /* LightOPC compares names case-insensitively; disambiguate
                 * instead of dropping the tag (the old code dropped it). */
                char number[16];
                _snprintf(number, sizeof(number) - 1, " (%u)", retry);
                number[sizeof(number) - 1] = 0;
                display += number;
                if (!Utf8ToWideStrict(display, wideDisplay))
                {
                    break;
                }
                record->name = display;
                record->wideName = wideDisplay;
                rc = loAddRealTagW(g_service, &tagId, (loRealTag)record,
                                   reinterpret_cast<const loWchar*>(record->wideName.c_str()),
                                   0, OPC_READABLE | OPC_WRITEABLE,
                                   &initialValue, 0, NULL);
                ++retry;
                ++suffixed;
            }

            if (rc != 0 || tagId == 0)
            {
                ++failed;
                LogMessage(LOG_ERROR,
                           "loAddRealTagW failed for display '%s' (ItemID '%s'): rc=%d tagId=%u",
                           record->name.c_str(), fullItemId.c_str(), rc,
                           (unsigned int)tagId);
                delete record;
                continue;
            }

            record->tagId = tagId;
            usedFold.insert(FoldDisplayUtf8(record->name));
            g_tags.push_back(record);
            g_tagsByName[record->name] = record;
            g_tagsByItemId[record->fullItemId] = record;
            ++added;
            if (added <= 20 || (added % 500) == 0)
            {
                LogMessage(LOG_DEBUG, "Tag registered: display='%s' itemid='%s'",
                           record->name.c_str(), record->fullItemId.c_str());
            }
        }

        unsigned int handle = (unsigned int)ordered.size() + 1u;
        record->handle = (LONG)handle;
        ordered.push_back(record);
        g_handleToTag[handle] = record;
        subscribeIds.push_back(record->fullItemId);
    }
    LeaveCriticalSection(&g_tagLock);

    VariantClear(&initialValue);

    LogMessage(LOG_INFO,
               "Tag tree: registered %u new, %u reused, %u disambiguated, %u failed, %u skipped",
               added, reused, suffixed, failed, skippedDepth);
    LogMessage(LOG_INFO,
               "Tag tree paths: explicit from remote browse=%u, inferred from ItemID=%u (BranchSep=%s)",
               explicitPaths, inferredPaths,
               g_branchSep ? "yes" : "flat");
    for (size_t i = 0; i < ordered.size() && i < 5; ++i)
    {
        LogMessage(LOG_INFO,
                   "Tag mapping[%lu]: handle=%lu display='%s' fullItemId='%s' tagId=%u",
                   (unsigned long)i, (unsigned long)(i + 1),
                   ordered[i]->name.substr(0, 180).c_str(),
                   ordered[i]->fullItemId.substr(0, 220).c_str(),
                   (unsigned int)ordered[i]->tagId);
    }

    /* Never guess whether both roots survived: report the first display
     * component and the number of registered tags under it. */
    std::map<std::string, unsigned int> rootCounts;
    for (size_t i = 0; i < ordered.size(); ++i)
    {
        std::string root = ordered[i]->name;
        size_t pos = g_branchSep ? root.find(g_branchSep) : std::string::npos;
        if (pos != std::string::npos)
        {
            root = root.substr(0, pos);
        }
        ++rootCounts[root];
    }
    unsigned int rootShown = 0;
    for (std::map<std::string, unsigned int>::const_iterator rit = rootCounts.begin();
         rit != rootCounts.end() && rootShown < 10; ++rit, ++rootShown)
    {
        LogMessage(LOG_INFO, "Tag tree root['%s']: %u tags",
                   rit->first.c_str(), rit->second);
    }

    /* Diagnostic: unique 1st/2nd/3rd display segments and their tag counts,
     * so missing branches (e.g. Код2 / Достоверность / Команда ТУ / АБД)
     * can be located in the registered tree. */
    {
        std::map<std::string, unsigned int> seg1, seg2, seg3;
        for (size_t i = 0; i < ordered.size(); ++i)
        {
            std::string name = ordered[i]->name;
            size_t p1 = g_branchSep ? name.find(g_branchSep) : std::string::npos;
            std::string s1 = (p1 == std::string::npos) ? name : name.substr(0, p1);
            ++seg1[s1];
            if (p1 != std::string::npos)
            {
                size_t p2 = name.find(g_branchSep, p1 + 1);
                std::string s2 = (p2 == std::string::npos)
                                     ? name
                                     : name.substr(0, p2);
                ++seg2[s2];
                if (p2 != std::string::npos)
                {
                    size_t p3 = name.find(g_branchSep, p2 + 1);
                    std::string s3 = (p3 == std::string::npos)
                                         ? name.substr(0, p2)
                                         : name.substr(0, p3);
                    /* store 3rd segment only */
                    std::string third = name.substr(p2 + 1,
                        (p3 == std::string::npos) ? (name.size() - p2 - 1)
                                                   : (p3 - p2 - 1));
                    std::string key2 = name.substr(0, p2) + " | " + third;
                    ++seg3[key2];
                }
            }
        }
        LogMessage(LOG_INFO, "Tag tree: %u unique 1st-level branches:",
                   (unsigned int)seg1.size());
        unsigned int shown = 0;
        for (std::map<std::string, unsigned int>::const_iterator it = seg1.begin();
             it != seg1.end() && shown < 40; ++it, ++shown)
        {
            LogMessage(LOG_INFO, "  L1['%s']: %u tags", it->first.c_str(), it->second);
        }
        LogMessage(LOG_INFO, "Tag tree: %u unique 2nd-level prefixes", (unsigned int)seg2.size());
        shown = 0;
        for (std::map<std::string, unsigned int>::const_iterator it = seg2.begin();
             it != seg2.end() && shown < 60; ++it, ++shown)
        {
            LogMessage(LOG_INFO, "  L2['%s']: %u tags", it->first.c_str(), it->second);
        }
    }

    /* The subscription always carries the original server ItemIDs, never the
     * display paths: TunnelServer passes them straight to AddItems(). */
    TunnelBytes request;
    TunnelEncodeStringList(subscribeIds, request);
    LogMessage(LOG_INFO, "Sending subscribe request: %lu tags, payload=%lu bytes",
               (unsigned long)subscribeIds.size(), (unsigned long)request.size());
    if (!SendFrameClient(MSG_SUBSCRIBE_REQ, request))
    {
        LogMessage(LOG_WARN, "Failed to send subscribe request");
        return false;
    }
    LogMessage(LOG_INFO, "Sent subscribe request for %lu tags",
               (unsigned long)subscribeIds.size());
    LogFlush();

    if (failed > 0)
    {
        LogMessage(LOG_WARN, "%u tag(s) could not be registered", failed);
    }
    return true;
}

static void ClearParsedValues(std::vector<VARIANT>& values)
{
    for (size_t i = 0; i < values.size(); ++i)
    {
        VariantClear(&values[i]);
    }
}

static std::string VariantValueForLog(const VARIANT& value)
{
    char buffer[160];
    switch (V_VT(&value))
    {
    case VT_EMPTY:
        return "empty";
    case VT_NULL:
        return "null";
    case VT_R8:
        _snprintf(buffer, sizeof(buffer) - 1, "%.9g", (double)V_R8(&value));
        break;
    case VT_R4:
        _snprintf(buffer, sizeof(buffer) - 1, "%.7g", (double)V_R4(&value));
        break;
    case VT_I4:
        _snprintf(buffer, sizeof(buffer) - 1, "%ld", (long)V_I4(&value));
        break;
    case VT_UI4:
        _snprintf(buffer, sizeof(buffer) - 1, "%lu", (unsigned long)V_UI4(&value));
        break;
    case VT_I2:
        _snprintf(buffer, sizeof(buffer) - 1, "%d", (int)V_I2(&value));
        break;
    case VT_UI2:
        _snprintf(buffer, sizeof(buffer) - 1, "%u", (unsigned int)V_UI2(&value));
        break;
    case VT_BOOL:
        return (V_BOOL(&value) != VARIANT_FALSE) ? "true" : "false";
    case VT_BSTR:
    {
        std::string text;
        if (V_BSTR(&value) != NULL &&
            TunnelWideToUtf8(V_BSTR(&value), text))
        {
            if (text.size() > 80)
            {
                text.resize(80);
            }
            return text;
        }
        return "<bstr>";
    }
    default:
        _snprintf(buffer, sizeof(buffer) - 1, "<vt=%u>",
                  (unsigned int)V_VT(&value));
        break;
    }
    buffer[sizeof(buffer) - 1] = 0;
    return std::string(buffer);
}

static bool ProcessDataChange(const TunnelBytes& payload)
{
    TunnelReader reader(payload);
    unsigned int count = 0;
    if (!reader.ReadUInt32(count) || count > 1000000u)
    {
        LogMessage(LOG_WARN, "Malformed data change message");
        return false;
    }

    std::vector<unsigned int> handles(count);
    std::vector<VARIANT> values(count);
    std::vector<WORD> qualities(count);
    std::vector<FILETIME> timestamps(count);

    for (unsigned int i = 0; i < count; ++i)
    {
        VariantInit(&values[i]);
    }

    for (unsigned int i = 0; i < count; ++i)
    {
        if (!reader.ReadUInt32(handles[i]) ||
            !reader.ReadVariant(values[i]) ||
            !reader.ReadQuality(qualities[i]) ||
            !reader.ReadFileTime(timestamps[i]))
        {
            ClearParsedValues(values);
            LogMessage(LOG_WARN, "Malformed data change item");
            return false;
        }
    }
    if (!reader.AtEnd())
    {
        ClearParsedValues(values);
        LogMessage(LOG_WARN, "Trailing data in data change message");
        return false;
    }

    FILETIME now;
    GetSystemTimeAsFileTime(&now);

    std::vector<loTagValue> updates;
    updates.reserve(count);
    unsigned int mapped = 0;
    unsigned int missed = 0;
    unsigned int goodQuality = 0;
    unsigned int badQuality = 0;
    unsigned int transitions = 0;
    unsigned int loggedSamples = 0;
    unsigned int loggedMisses = 0;
    static unsigned int transitionLogCount = 0;

    EnterCriticalSection(&g_tagLock);
    for (unsigned int i = 0; i < count; ++i)
    {
        std::map<unsigned int, TagRecord*>::iterator it = g_handleToTag.find(handles[i]);
        if (it == g_handleToTag.end() || it->second == NULL || it->second->tagId == 0)
        {
            ++missed;
            if (loggedMisses < 10)
            {
                LogMessage(LOG_WARN,
                           "Data change mapping miss: handle=%u (index=%u of %u, mapped=%u, connection=%ld)",
                           handles[i], i, count, mapped,
                           (long)InterlockedCompareExchange((volatile LONG*)&g_connectionGeneration, 0, 0));
                ++loggedMisses;
            }
            continue;
        }

        ++mapped;
        TagRecord* record = it->second;
        WORD quality = qualities[i];
        bool qualityGood = ((quality & OPC_QUALITY_MASK) == OPC_QUALITY_GOOD);
        if (qualityGood)
        {
            ++goodQuality;
        }
        else
        {
            ++badQuality;
        }

        if (record->lastQuality != quality)
        {
            ++transitions;
            if (transitionLogCount < 60)
            {
                LogMessage(LOG_INFO,
                           "Quality transition: handle=%u display='%s' fullItemId='%s' quality=0x%04X->0x%04X",
                           handles[i], record->name.substr(0, 120).c_str(),
                           record->fullItemId.substr(0, 160).c_str(),
                           (unsigned int)record->lastQuality, (unsigned int)quality);
                ++transitionLogCount;
            }
            record->lastQuality = quality;
        }
        ++record->dataUpdates;

        if (loggedSamples < 6)
        {
            LogMessage(LOG_INFO,
                       "Data update[%u]: handle=%u display='%s' fullItemId='%s' tagId=%u quality=0x%04X value=%s (vt=%u)",
                       i, handles[i], record->name.substr(0, 120).c_str(),
                       record->fullItemId.substr(0, 160).c_str(),
                       (unsigned int)record->tagId, (unsigned int)quality,
                       VariantValueForLog(values[i]).c_str(),
                       (unsigned int)V_VT(&values[i]));
            ++loggedSamples;
        }

        loTagValue item;
        ZeroMemory(&item, sizeof(item));
        VariantInit(&item.tvValue);
        item.tvValue = values[i];
        VariantInit(&values[i]);
        item.tvTi = record->tagId;
        item.tvState.tsTime = timestamps[i];
        if (item.tvState.tsTime.dwLowDateTime == 0 &&
            item.tvState.tsTime.dwHighDateTime == 0)
        {
            item.tvState.tsTime = now;
        }
        item.tvState.tsQuality = (int)quality;
        item.tvState.tsError = qualityGood ? S_OK : S_FALSE;
        updates.push_back(item);
    }
    LeaveCriticalSection(&g_tagLock);

    LogMessage(LOG_INFO,
               "Data change: payload=%lu bytes count=%u mapped=%u missed=%u good=%u bad=%u transitions=%u updates=%lu (connection=%ld)",
               (unsigned long)payload.size(), count, mapped, missed,
               goodQuality, badQuality, transitions,
               (unsigned long)updates.size(),
               (long)InterlockedCompareExchange((volatile LONG*)&g_connectionGeneration, 0, 0));

    if (g_service != NULL && !updates.empty())
    {
        loCacheUpdate(g_service, (unsigned)updates.size(), &updates[0], NULL);
    }

    for (size_t i = 0; i < updates.size(); ++i)
    {
        VariantClear(&updates[i].tvValue);
    }
    ClearParsedValues(values);
    return true;
}

static bool ProcessSubscribeAck(const TunnelBytes& payload)
{
    TunnelReader reader(payload);
    unsigned int requested = 0;
    unsigned int added = 0;
    unsigned int success = 0;
    if (!reader.ReadUInt32(requested) || !reader.ReadUInt32(added) ||
        !reader.ReadUInt32(success) || !reader.AtEnd())
    {
        LogMessage(LOG_WARN,
                   "Malformed subscribe acknowledgement (payload=%lu bytes)",
                   (unsigned long)payload.size());
        return false;
    }
    LogMessage(LOG_INFO,
               "Subscribe ACK from server: requested=%u added=%u success=%s (connection=%ld)",
               requested, added, success != 0 ? "yes" : "no",
               (long)InterlockedCompareExchange((volatile LONG*)&g_connectionGeneration, 0, 0));
    LogFlush();
    return true;
}

static bool ProcessWriteResponse(const TunnelBytes& payload)
{
    TunnelReader reader(payload);
    unsigned int requestId = 0;
    unsigned int count = 0;
    if (!reader.ReadUInt32(requestId) || !reader.ReadUInt32(count) ||
        count > 1000000u)
    {
        LogMessage(LOG_WARN, "Malformed write response");
        return false;
    }

    std::vector<HRESULT> results(count);
    for (unsigned int i = 0; i < count; ++i)
    {
        int raw = 0;
        if (!reader.ReadInt32(raw))
        {
            LogMessage(LOG_WARN, "Malformed write response item");
            return false;
        }
        results[i] = (HRESULT)raw;
    }
    if (!reader.AtEnd())
    {
        LogMessage(LOG_WARN, "Trailing data in write response");
        return false;
    }

    EnterCriticalSection(&g_pendingLock);
    if (g_pendingWrite != NULL && g_pendingWrite->requestId == requestId &&
        !g_pendingWrite->completed)
    {
        if (results.size() == g_pendingWrite->results.size())
        {
            g_pendingWrite->results = results;
            g_pendingWrite->failed = false;
        }
        else
        {
            g_pendingWrite->failed = true;
        }
        g_pendingWrite->completed = true;
        SetEvent(g_pendingWrite->event);
    }
    LeaveCriticalSection(&g_pendingLock);
    return true;
}

static void ClientReleased(void* arg, loService* service, loClient* client)
{
    (void)arg;
    (void)service;
    (void)client;
    LogMessage(LOG_DEBUG, "LightOPC client released");
}

static loTrid ReadTags(const loCaller* caller, unsigned count, loTagPair taglist[],
                       VARIANT values[], WORD qualities[], FILETIME stamps[],
                       HRESULT errs[], HRESULT* master_err, HRESULT* master_qual,
                       const VARTYPE vtype[], LCID lcid)
{
    (void)caller;
    (void)count;
    (void)taglist;
    (void)values;
    (void)qualities;
    (void)stamps;
    (void)errs;
    (void)master_err;
    (void)master_qual;
    (void)vtype;
    (void)lcid;
    return loDR_CACHED;
}

static void SubscribeTags(const loCaller* caller, int count, loTagPair til[])
{
    (void)caller;
    (void)til;
    LogMessage(LOG_DEBUG, "LightOPC subscribe callback: count=%d", count);
}

static void CurrentTime(const loCaller* caller, FILETIME* ft)
{
    (void)caller;
    if (ft != NULL)
    {
        GetSystemTimeAsFileTime(ft);
    }
}

struct LocalWriteItem
{
    size_t index;
    unsigned int handle;
    VARIANT value;
};

static int WriteTags(const loCaller* caller, unsigned count, loTagPair taglist[],
                     VARIANT values[], HRESULT error[], HRESULT* master_err,
                     LCID lcid)
{
    (void)caller;
    (void)lcid;

    if (count == 0 || taglist == NULL || values == NULL)
    {
        return loDW_ALLDONE;
    }

    EnterCriticalSection(&g_writeOpLock);

    std::vector<LocalWriteItem> items;
    bool connected = IsConnected();

    for (unsigned i = 0; i < count; ++i)
    {
        if (taglist[i].tpTi == 0)
        {
            continue;
        }

        if (!connected)
        {
            error[i] = E_FAIL;
            taglist[i].tpTi = 0;
            if (master_err != NULL)
            {
                *master_err = S_FALSE;
            }
            continue;
        }

        TagRecord* record = (TagRecord*)taglist[i].tpRt;
        LONG handle = 0;
        if (record != NULL)
        {
            EnterCriticalSection(&g_tagLock);
            handle = record->handle;
            LeaveCriticalSection(&g_tagLock);
        }

        VARIANT* value = &values[i];
        if (record == NULL || handle == 0 ||
            !TunnelIsSupportedVariantType(V_VT(value)))
        {
            error[i] = E_FAIL;
            taglist[i].tpTi = 0;
            if (master_err != NULL)
            {
                *master_err = S_FALSE;
            }
            continue;
        }

        LocalWriteItem item;
        item.index = (size_t)i;
        item.handle = (unsigned int)handle;
        item.value = values[i];
        items.push_back(item);
    }

    if (items.empty())
    {
        LeaveCriticalSection(&g_writeOpLock);
        return loDW_ALLDONE;
    }

    unsigned int requestId = (unsigned int)InterlockedIncrement(&g_writeRequestSeq);
    HANDLE eventHandle = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (eventHandle == NULL)
    {
        for (size_t j = 0; j < items.size(); ++j)
        {
            error[items[j].index] = E_OUTOFMEMORY;
            taglist[items[j].index].tpTi = 0;
        }
        if (master_err != NULL)
        {
            *master_err = S_FALSE;
        }
        LeaveCriticalSection(&g_writeOpLock);
        return loDW_ALLDONE;
    }

    PendingWrite* pending = new PendingWrite();
    pending->event = eventHandle;
    pending->requestId = requestId;
    pending->results.assign(items.size(), E_FAIL);
    pending->completed = false;
    pending->failed = false;

    EnterCriticalSection(&g_pendingLock);
    g_pendingWrite = pending;
    LeaveCriticalSection(&g_pendingLock);

    TunnelWriter writer;
    writer.WriteUInt32(requestId);
    writer.WriteUInt32((unsigned int)items.size());
    bool encodeOk = true;
    for (size_t j = 0; j < items.size(); ++j)
    {
        writer.WriteUInt32(items[j].handle);
        if (!writer.WriteVariant(items[j].value))
        {
            encodeOk = false;
            break;
        }
    }

    bool sendOk = false;
    if (encodeOk)
    {
        sendOk = SendFrameClient(MSG_WRITE_REQ, writer.Data());
    }

    if (!encodeOk || !sendOk)
    {
        EnterCriticalSection(&g_pendingLock);
        if (g_pendingWrite == pending)
        {
            g_pendingWrite = NULL;
        }
        LeaveCriticalSection(&g_pendingLock);

        for (size_t j = 0; j < items.size(); ++j)
        {
            error[items[j].index] = E_FAIL;
            taglist[items[j].index].tpTi = 0;
        }
        if (master_err != NULL)
        {
            *master_err = S_FALSE;
        }
        CloseHandle(pending->event);
        delete pending;
        LeaveCriticalSection(&g_writeOpLock);
        return loDW_ALLDONE;
    }

    DWORD waitStart = GetTickCount();
    bool completed = false;
    for (;;)
    {
        DWORD waitResult = WaitForSingleObject(eventHandle, 500);
        if (waitResult == WAIT_OBJECT_0)
        {
            completed = true;
            break;
        }
        if (waitResult != WAIT_TIMEOUT)
        {
            break;
        }
        if (InterlockedCompareExchange(&g_stop, 1, 1) != 0)
        {
            break;
        }
        if (GetTickCount() - waitStart >= 15000u)
        {
            break;
        }
    }

    bool failed = false;
    std::vector<HRESULT> results;
    EnterCriticalSection(&g_pendingLock);
    if (g_pendingWrite == pending)
    {
        g_pendingWrite = NULL;
    }
    if (completed && pending->completed)
    {
        failed = pending->failed;
        results = pending->results;
    }
    else
    {
        failed = true;
    }
    LeaveCriticalSection(&g_pendingLock);

    CloseHandle(pending->event);
    delete pending;

    bool anySuccess = false;
    if (!completed || failed || results.size() != items.size())
    {
        for (size_t j = 0; j < items.size(); ++j)
        {
            error[items[j].index] = E_FAIL;
            taglist[items[j].index].tpTi = 0;
        }
        if (master_err != NULL)
        {
            *master_err = S_FALSE;
        }
    }
    else
    {
        for (size_t j = 0; j < items.size(); ++j)
        {
            if (SUCCEEDED(results[j]))
            {
                anySuccess = true;
            }
            else
            {
                error[items[j].index] = results[j];
                taglist[items[j].index].tpTi = 0;
                if (master_err != NULL)
                {
                    *master_err = S_FALSE;
                }
            }
        }
    }

    LeaveCriticalSection(&g_writeOpLock);
    return anySuccess ? loDW_TOCACHE : loDW_ALLDONE;
}

static char g_vendorInfoText[] = "OPC DA Tunnel Client";
static const loVendorInfo g_vendor =
{
    1, 0, 0, 0, g_vendorInfoText
};

class TunnelClassFactory : public IClassFactory
{
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppvObject)
    {
        if (ppvObject == NULL)
        {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory))
        {
            *ppvObject = (void*)this;
            AddRef();
            return S_OK;
        }
        *ppvObject = NULL;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef()
    {
        return (ULONG)InterlockedIncrement(&g_classFactoryRef);
    }

    STDMETHODIMP_(ULONG) Release()
    {
        LONG ref = InterlockedDecrement(&g_classFactoryRef);
        if (ref < 0)
        {
            InterlockedExchange(&g_classFactoryRef, 0);
            return 0;
        }
        return (ULONG)ref;
    }

    STDMETHODIMP LockServer(BOOL fLock)
    {
        (void)fLock;
        return S_OK;
    }

    STDMETHODIMP CreateInstance(LPUNKNOWN pUnkOuter, REFIID riid, LPVOID* ppvObject)
    {
        if (ppvObject == NULL)
        {
            return E_POINTER;
        }
        *ppvObject = NULL;
        if (pUnkOuter != NULL)
        {
            return CLASS_E_NOAGGREGATION;
        }
        if (g_service == NULL)
        {
            return E_FAIL;
        }

        loClient* client = NULL;
        int rc = loClientCreate(g_service, &client, 0, &g_vendor, ClientReleased, NULL);
        if (rc != 0 || client == NULL)
        {
            LogMessage(LOG_ERROR, "loClientCreate failed: %d", rc);
            return E_OUTOFMEMORY;
        }
        IUnknown* serverUnknown = (IUnknown*)client;

        HRESULT hr = serverUnknown->QueryInterface(riid, ppvObject);
        if (SUCCEEDED(hr))
        {
            loSetState(g_service, client, loOP_OPERATE,
                       OPC_STATUS_RUNNING, "TunnelClient started");
        }
        else
        {
            LogMessage(LOG_WARN, "Server QueryInterface failed: 0x%08lX",
                       (unsigned long)hr);
        }
        serverUnknown->Release();
        return hr;
    }
};

static TunnelClassFactory g_classFactory;

static bool InitLightOpc()
{
    loDriver driver;
    ZeroMemory(&driver, sizeof(driver));
    driver.ldDriverArg = NULL;
    driver.ldRefreshRate = 100;
    driver.ldRefreshRate_min = 10;
    driver.ldQueueMax = 0;
    driver.ldFlags = loDF_IGNCASE;
    driver.ldBranchSep = g_branchSep;
    if (g_branchSep)
    {
        LogMessage(LOG_INFO, "Branch separator set to '%c' (hierarchical namespace)",
                   g_branchSep);
    }
    else
    {
        LogMessage(LOG_INFO, "Branch separator disabled (flat namespace)");
    }
    driver.ldAskItemID = AskItemIdCallback;
    driver.ldWriteTags = WriteTags;
    driver.ldReadTags = ReadTags;
    driver.ldConvertTags = NULL;
    driver.ldSubscribe = SubscribeTags;
    driver.ldBrowseAccessPath = NULL;
    driver.ldCurrentTime = CurrentTime;
    driver.ldGetErrorString = NULL;
    driver.ldQueryAvailableLocaleIDs = NULL;
    driver.ldCheckLocale = NULL;

    int rc = loServiceCreate(&g_service, &driver, 1000000);
    if (rc != 0 || g_service == NULL)
    {
        LogMessage(LOG_ERROR, "loServiceCreate failed: %d", rc);
        g_service = NULL;
        return false;
    }
    LogMessage(LOG_INFO, "LightOPC service created");
    return true;
}

static void ShutdownLightOpc()
{
    if (g_service != NULL)
    {
        loServiceDestroy(g_service);
        g_service = NULL;
    }

    EnterCriticalSection(&g_tagLock);
    for (size_t i = 0; i < g_tags.size(); ++i)
    {
        delete g_tags[i];
    }
    g_tags.clear();
    g_tagsByName.clear();
    g_tagsByItemId.clear();
    g_handleToTag.clear();
    LeaveCriticalSection(&g_tagLock);
}

/* MinGW-w64 16.x pulls in libmingwex::_assert.o, which references
 * _msvcrt_assert — a symbol not exported by the Windows 2000/XP msvcrt.dll.
 * Provide a no-op definition so the link succeeds without importing it from
 * msvcrt (assert() is not used in TunnelClient).  */
extern "C" void __cdecl _msvcrt_assert(const char* expr, const char* file,
                                       unsigned line)
{
    (void)expr; (void)file; (void)line;
}

/* MinGW-w64 libstdc++/libmingwex reference __assert (and its import slot
 * __imp___assert).  Providing our own no-op definition keeps _assert.o out
 * of the link, so the fragile __imp____msvcrt_assert slot is never needed
 * and CRT initialisation cannot crash on it. */
extern "C" void __cdecl __assert(const char* expr, const char* file, int line)
{
    (void)expr; (void)file; (void)line;
}

extern "C" void* __imp___assert = (void*)__assert;

extern "C" int __cdecl my_atexit(void (*func)(void))
{
    (void)func;
    return 0;
}

static DWORD WINAPI NetworkThreadProc(LPVOID argument)
{
    (void)argument;

    LogMessage(LOG_INFO, "TunnelClient network thread starting");
    LogFlush();

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool localComInitialized = SUCCEEDED(hr);
    if (!localComInitialized)
    {
        LogMessage(LOG_WARN, "Network thread CoInitializeEx failed: 0x%08lX",
                   (unsigned long)hr);
        LogFlush();
    }

    TunnelBytes emptyPayload;

    DWORD reconnectWait = g_config.reconnectIntervalMs;
    if (reconnectWait < 500)
    {
        reconnectWait = 500;
    }

    while (InterlockedCompareExchange(&g_stop, 1, 1) == 0)
    {
        SOCKET s = ConnectToServer();
        if (s == INVALID_SOCKET)
        {
            LogFlush();
            if (InterlockedCompareExchange(&g_stop, 1, 1) == 0)
            {
                LogMessage(LOG_INFO, "Reconnect wait %lu ms after failed connect (backoff)",
                           (unsigned long)reconnectWait);
                TunnelInterruptibleSleep(reconnectWait, &g_stop);
                reconnectWait *= 2;
                if (reconnectWait > 30000)
                {
                    reconnectWait = 30000;
                }
            }
            continue;
        }
        reconnectWait = g_config.reconnectIntervalMs;
        if (reconnectWait < 500)
        {
            reconnectWait = 500;
        }

        LONG connectionGeneration = 0;
        EnterCriticalSection(&g_socketLock);
        g_socket = s;
        g_connected = true;
        connectionGeneration = InterlockedIncrement(
            (volatile LONG*)&g_connectionGeneration);
        LeaveCriticalSection(&g_socketLock);

        LogMessage(LOG_INFO,
                   "Connected to TunnelServer %s:%d (connection=%ld, role=session)",
                   g_config.serverIp.c_str(), g_config.serverPort,
                   connectionGeneration);
        LogFlush();

        TunnelBytes browseRequest;
        browseRequest.push_back(TUNNEL_BROWSE_REQ_TREE);
        bool connectionOk = SendFrameClient(MSG_BROWSE_REQ, browseRequest);
        if (!connectionOk)
        {
            LogMessage(LOG_WARN,
                       "Failed to send browse request (connection=%ld)",
                       connectionGeneration);
        }

        DWORD lastSend = GetTickCount();

        while (connectionOk && InterlockedCompareExchange(&g_stop, 1, 1) == 0)
        {
            int ready = TunnelSocketReadable(s, 500);
            if (ready < 0)
            {
                int socketError = WSAGetLastError();
                LogMessage(LOG_WARN,
                           "select() on tunnel socket failed: %d (connection=%ld)",
                           socketError, connectionGeneration);
                LogFlush();
                connectionOk = false;
                break;
            }
            if (ready == 0)
            {
                DWORD now = GetTickCount();
                if (now - lastSend >= 5000u)
                {
                    if (!SendFrameClient(MSG_HEARTBEAT, emptyPayload))
                    {
                        LogMessage(LOG_WARN,
                                   "Failed to send heartbeat (connection=%ld, role=probe)",
                                   connectionGeneration);
                        LogFlush();
                        connectionOk = false;
                        break;
                    }
                    LogMessage(LOG_DEBUG,
                               "Heartbeat sent (connection=%ld, role=probe, sessionRole=session)",
                               connectionGeneration);
                    lastSend = now;
                }
                continue;
            }

            unsigned char messageType = 0;
            TunnelBytes payload;
            if (!TunnelRecvFrame(s, &messageType, &payload, &g_stop))
            {
                int socketError = WSAGetLastError();
                LogMessage(LOG_WARN,
                           "recv frame failed: socket error=%d (connection=%ld, stop=%ld)",
                           socketError, connectionGeneration,
                           (long)InterlockedCompareExchange(&g_stop, 0, 0));
                LogFlush();
                connectionOk = false;
                break;
            }
            lastSend = GetTickCount();
            LogMessage(messageType == MSG_HEARTBEAT ? LOG_DEBUG : LOG_INFO,
                       "Recv frame type=%u(%s) payload=%lu bytes (connection=%ld)",
                       (unsigned int)messageType, TunnelMessageName(messageType),
                       (unsigned long)payload.size(), connectionGeneration);

            if (messageType == MSG_HEARTBEAT)
            {
                LogMessage(LOG_DEBUG,
                           "Heartbeat received (connection=%ld, role=probe, sessionRole=session)",
                           connectionGeneration);
                continue;
            }
            else if (messageType == MSG_BROWSE_RESP)
            {
                if (!ProcessBrowseResponse(payload, BROWSE_FORMAT_LEGACY))
                {
                    connectionOk = false;
                    break;
                }
            }
            else if (messageType == MSG_BROWSE_RESP_ITEMS)
            {
                if (!ProcessBrowseResponse(payload, BROWSE_FORMAT_ITEMS))
                {
                    connectionOk = false;
                    break;
                }
            }
            else if (messageType == MSG_BROWSE_RESP_TREE)
            {
                if (!ProcessBrowseResponse(payload, BROWSE_FORMAT_TREE))
                {
                    connectionOk = false;
                    break;
                }
            }
            else if (messageType == MSG_DATA_CHANGE)
            {
                if (!ProcessDataChange(payload))
                {
                    connectionOk = false;
                    break;
                }
            }
            else if (messageType == MSG_WRITE_RESP)
            {
                if (!ProcessWriteResponse(payload))
                {
                    connectionOk = false;
                    break;
                }
            }
            else if (messageType == MSG_SUBSCRIBE_ACK)
            {
                if (!ProcessSubscribeAck(payload))
                {
                    connectionOk = false;
                    break;
                }
            }
            else
            {
                LogMessage(LOG_WARN,
                           "Unknown message type %u from server (payload=%lu bytes, connection=%ld)",
                           (unsigned int)messageType,
                           (unsigned long)payload.size(), connectionGeneration);
            }
        }

        EnterCriticalSection(&g_socketLock);
        g_connected = false;
        if (g_socket == s)
        {
            g_socket = INVALID_SOCKET;
        }
        LeaveCriticalSection(&g_socketLock);

        shutdown(s, SD_BOTH);
        closesocket(s);

        LogMessage(LOG_WARN,
                   "Disconnected from TunnelServer (connection=%ld, role=session)",
                   connectionGeneration);
        FailPendingWrite();
        MarkAllTagsCommFailure();
        LogFlush();

        if (InterlockedCompareExchange(&g_stop, 1, 1) == 0)
        {
            LogMessage(LOG_INFO,
                       "Reconnect wait %lu ms (next connection after generation %ld)",
                       (unsigned long)reconnectWait, connectionGeneration);
            TunnelInterruptibleSleep(reconnectWait, &g_stop);
            reconnectWait *= 2;
            if (reconnectWait > 30000)
            {
                reconnectWait = 30000;
            }
        }
    }

    FailPendingWrite();
    if (localComInitialized)
    {
        CoUninitialize();
    }
    LogMessage(LOG_INFO, "TunnelClient network thread stopped");
    LogFlush();
    return 0;
}

static int RunClient(bool serviceMode)
{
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
    InterlockedExchange(&g_comInitialized, 1);

    LogMessage(LOG_INFO, "TunnelClient starting: server=%s:%d, local progid=%s, reconnect=%lu ms",
               g_config.serverIp.c_str(), g_config.serverPort,
               g_config.localProgId.c_str(), (unsigned long)g_config.reconnectIntervalMs);
    LogFlush();

    if (!InitLightOpc())
    {
        CoUninitialize();
        InterlockedExchange(&g_comInitialized, 0);
        WSACleanup();
        return 1;
    }

    /* A service hosts the class object itself: CLSCTX_LOCAL_SERVER is the
     * correct context (inproc/remote flags are meaningless for an EXE and
     * only add DCOM activation surface).  REGCLS_MULTIPLEUSE lets every
     * interactive OPC client connect to the same running instance.  The
     * class object is registered immediately at process start - before the
     * network thread, BROWSE_REQ and SUBSCRIBE_REQ - so MatrikonOPC
     * Explorer never waits for DCOM registration and cannot hit Event ID
     * 10000 / 0x80004005 on Windows XP. */
    HRESULT registerResult = CoRegisterClassObject(
        CLSID_TunnelClientServer, &g_classFactory,
        CLSCTX_LOCAL_SERVER,
        REGCLS_MULTIPLEUSE, &g_regCookie);
    if (FAILED(registerResult))
    {
        LogMessage(LOG_ERROR, "CoRegisterClassObject failed: 0x%08lX",
                   (unsigned long)registerResult);
        ShutdownLightOpc();
        CoUninitialize();
        InterlockedExchange(&g_comInitialized, 0);
        WSACleanup();
        return 1;
    }
    LogMessage(LOG_INFO, "COM class registered for %s", g_config.localProgId.c_str());

    if (serviceMode && g_statusHandle != NULL)
    {
        /* SCM was told SERVICE_RUNNING only after COM is actually
         * registrable, so activation cannot time out during init. */
        ReportServiceStatus(SERVICE_RUNNING, NO_ERROR, 0);
    }

    HANDLE networkThread = CreateThread(NULL, 0, NetworkThreadProc, NULL, 0, NULL);
    if (networkThread == NULL)
    {
        LogMessage(LOG_ERROR, "CreateThread failed: %lu", (unsigned long)GetLastError());
        CoRevokeClassObject(g_regCookie);
        g_regCookie = 0;
        ShutdownLightOpc();
        CoUninitialize();
        InterlockedExchange(&g_comInitialized, 0);
        WSACleanup();
        return 1;
    }

    while (InterlockedCompareExchange(&g_stop, 1, 1) == 0)
    {
        Sleep(200);
    }

    LogMessage(LOG_INFO, "Stopping TunnelClient");
    InterlockedExchange(&g_stop, 1);

    WaitForSingleObject(networkThread, 10000);
    CloseHandle(networkThread);

    if (g_regCookie != 0)
    {
        CoRevokeClassObject(g_regCookie);
        g_regCookie = 0;
    }

    ShutdownLightOpc();

    if (InterlockedCompareExchange(&g_comInitialized, 1, 1) != 0)
    {
        InterlockedExchange(&g_comInitialized, 0);
        CoUninitialize();
    }
    WSACleanup();
    LogMessage(LOG_INFO, "TunnelClient stopped");
    LogFlush();
    return 0;
}

static void WINAPI ServiceMain(DWORD argc, LPTSTR* argv)
{
    (void)argc;
    (void)argv;

    LogMessage(LOG_INFO, "ServiceMain: enter");
    g_statusHandle = RegisterServiceCtrlHandlerA(CLIENT_SERVICE_NAME, ServiceCtrlHandler);
    if (g_statusHandle == NULL)
    {
        LogMessage(LOG_ERROR, "RegisterServiceCtrlHandlerA failed: %lu",
                   (unsigned long)GetLastError());
        return;
    }

    ReportServiceStatus(SERVICE_START_PENDING, NO_ERROR, 3000);
    LogMessage(LOG_INFO, "ServiceMain: start pending reported");

    int result = RunClient(true);

    LogMessage(LOG_INFO, "ServiceMain: RunClient returned %d", result);
    ReportServiceStatus(SERVICE_STOPPED, result == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR, 0);
    LogMessage(LOG_INFO, "ServiceMain: exit");
}

/* ------------------------------------------------------------------ */
/* DCOM activation security for the service-hosted class object       */
/* ------------------------------------------------------------------ */

static void ClsidToString(const GUID& clsid, char out[48])
{
    _snprintf(out, 47, "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
              (unsigned long)clsid.Data1, clsid.Data2, clsid.Data3,
              clsid.Data4[0], clsid.Data4[1], clsid.Data4[2], clsid.Data4[3],
              clsid.Data4[4], clsid.Data4[5], clsid.Data4[6], clsid.Data4[7]);
    out[47] = 0;
}

/* Build a security descriptor whose DACL grants Everyone (S-1-1-0)
 * Launch + Access rights.  This is what lets an interactive OPC client
 * (MatrikonOPC Explorer running as a user) activate the class object
 * hosted by this LocalSystem service on Windows 2000/XP.  Without explicit
 * AppID LaunchPermission/AccessPermission the key created by
 * loServerRegister() has no ACL and DCOM activation fails with
 * 0x80004005 / Event ID 10000.  All APIs used are available on Windows 2000. */
static bool BuildEveryoneSecurityDescriptor(PSECURITY_DESCRIPTOR* outSD,
                                            DWORD* outSize)
{
    bool ok = false;
    PSID worldSid = NULL;
    PACL acl = NULL;
    SECURITY_DESCRIPTOR* sd = NULL;
    SID_IDENTIFIER_AUTHORITY worldAuth = SECURITY_WORLD_SID_AUTHORITY;

    do
    {
        LogMessage(LOG_INFO, "BuildEveryoneSD: step AllocateAndInitializeSid");
        if (!AllocateAndInitializeSid(&worldAuth, 1, SECURITY_WORLD_RID,
                                      0, 0, 0, 0, 0, 0, 0, &worldSid))
        {
            LogMessage(LOG_WARN, "AllocateAndInitializeSid(Everyone) failed: %lu",
                       (unsigned long)GetLastError());
            break;
        }
        DWORD aclSize = sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) +
                        GetLengthSid(worldSid);
        LogMessage(LOG_INFO, "BuildEveryoneSD: aclSize=%lu", (unsigned long)aclSize);
        acl = (PACL)HeapAlloc(GetProcessHeap(), 0, aclSize);
        if (acl == NULL)
        {
            LogMessage(LOG_WARN, "BuildEveryoneSD: HeapAlloc(acl) failed");
            break;
        }
        if (!InitializeAcl(acl, aclSize, ACL_REVISION))
        {
            LogMessage(LOG_WARN, "BuildEveryoneSD: InitializeAcl failed: %lu", (unsigned long)GetLastError());
            break;
        }
        LogMessage(LOG_INFO, "BuildEveryoneSD: step AddAccessAllowedAce");
        if (!AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, worldSid))
        {
            LogMessage(LOG_WARN, "BuildEveryoneSD: AddAccessAllowedAce failed: %lu", (unsigned long)GetLastError());
            break;
        }
        sd = (SECURITY_DESCRIPTOR*)HeapAlloc(GetProcessHeap(), 0,
                                             SECURITY_DESCRIPTOR_MIN_LENGTH);
        if (sd == NULL)
        {
            LogMessage(LOG_WARN, "BuildEveryoneSD: HeapAlloc(sd) failed");
            break;
        }
        if (!InitializeSecurityDescriptor(sd, SECURITY_DESCRIPTOR_REVISION))
        {
            LogMessage(LOG_WARN, "BuildEveryoneSD: InitializeSecurityDescriptor failed: %lu", (unsigned long)GetLastError());
            break;
        }
        LogMessage(LOG_INFO, "BuildEveryoneSD: step SetSecurityDescriptorDacl");
        if (!SetSecurityDescriptorDacl(sd, TRUE, acl, FALSE))
        {
            LogMessage(LOG_WARN, "BuildEveryoneSD: SetSecurityDescriptorDacl failed: %lu", (unsigned long)GetLastError());
            break;
        }

        *outSD = sd;
        *outSize = GetSecurityDescriptorLength(sd);
        sd = NULL;
        acl = NULL;
        worldSid = NULL;
        ok = true;
    } while (0);

    if (acl != NULL)
    {
        HeapFree(GetProcessHeap(), 0, acl);
    }
    if (sd != NULL)
    {
        HeapFree(GetProcessHeap(), 0, sd);
    }
    if (worldSid != NULL)
    {
        FreeSid(worldSid);
    }
    if (!ok)
    {
        LogMessage(LOG_WARN, "BuildEveryoneSecurityDescriptor: failed (GetLastError=%lu)",
                   (unsigned long)GetLastError());
    }
    return ok;
}

static bool SetStringRegValue(HKEY root, const char* keyPath,
                              const char* valueName, const char* value)
{
    HKEY hKey;
    LONG ec = RegCreateKeyExA(root, keyPath, 0, NULL, REG_OPTION_NON_VOLATILE,
                              KEY_SET_VALUE, NULL, &hKey, NULL);
    if (ec != ERROR_SUCCESS)
    {
        LogMessage(LOG_WARN, "RegCreateKeyExA(%s) failed: %lu",
                   keyPath, (unsigned long)ec);
        return false;
    }
    ec = RegSetValueEx(hKey, valueName, 0, REG_SZ, (const BYTE*)value,
                       (DWORD)(strlen(value) + 1));
    RegCloseKey(hKey);
    if (ec != ERROR_SUCCESS)
    {
        LogMessage(LOG_WARN, "RegSetValueEx(%s) failed: %lu",
                   valueName, (unsigned long)ec);
        return false;
    }
    return true;
}

static bool SetBinaryRegValue(HKEY root, const char* keyPath,
                              const char* valueName, const BYTE* data,
                              DWORD dataSize)
{
    HKEY hKey;
    LONG ec = RegCreateKeyExA(root, keyPath, 0, NULL, REG_OPTION_NON_VOLATILE,
                              KEY_SET_VALUE, NULL, &hKey, NULL);
    if (ec != ERROR_SUCCESS)
    {
        LogMessage(LOG_WARN, "RegCreateKeyExA(%s) failed: %lu",
                   keyPath, (unsigned long)ec);
        return false;
    }
    ec = RegSetValueEx(hKey, valueName, 0, REG_BINARY, data, dataSize);
    RegCloseKey(hKey);
    if (ec != ERROR_SUCCESS)
    {
        LogMessage(LOG_WARN, "RegSetValueEx(%s) failed: %lu",
                   valueName, (unsigned long)ec);
        return false;
    }
    return true;
}

/* Hardens DCOM activation for the service-hosted class object:
 *   AppID\{CLSID}\LaunchPermission  = Everyone Allow
 *   AppID\{CLSID}\AccessPermission  = Everyone Allow
 *   AppID\{CLSID}\LocalService      = OpcDaTunnelClient
 * so COM can bind to the already running service (or start it on demand
 * through SCM) instead of timing out with Event ID 10000.  Called from
 * --regserver and --install; a failure is only a warning so registration
 * itself is not aborted when the caller is not an administrator. */
static bool RegisterComSecurity()
{
    LogMessage(LOG_INFO, "RegisterComSecurity: enter");
    char clsidStr[48];
    ClsidToString(CLSID_TunnelClientServer, clsidStr);

    PSECURITY_DESCRIPTOR sd = NULL;
    DWORD sdSize = 0;
    if (!BuildEveryoneSecurityDescriptor(&sd, &sdSize))
    {
        LogMessage(LOG_WARN, "RegisterComSecurity: BuildEveryoneSecurityDescriptor failed");
        return false; /* warning already logged */
    }
    if (sd == NULL || sdSize == 0)
    {
        LogMessage(LOG_WARN, "RegisterComSecurity: empty security descriptor");
        return false;
    }

    char appidKey[128];
    _snprintf(appidKey, sizeof(appidKey) - 1, "AppID\\%s", clsidStr);
    appidKey[sizeof(appidKey) - 1] = 0;

    bool ok = true;
    ok = SetBinaryRegValue(HKEY_CLASSES_ROOT, appidKey, "LaunchPermission",
                           (const BYTE*)sd, sdSize) && ok;
    ok = SetBinaryRegValue(HKEY_CLASSES_ROOT, appidKey, "AccessPermission",
                           (const BYTE*)sd, sdSize) && ok;
    ok = SetStringRegValue(HKEY_CLASSES_ROOT, appidKey, "LocalService",
                           CLIENT_SERVICE_NAME) && ok;

    HeapFree(GetProcessHeap(), 0, sd);
    LogMessage(LOG_INFO, "RegisterComSecurity: exit (ok=%s)", ok ? "yes" : "no");
    return ok;
}

static int RegisterServer()
{
    char modulePath[MAX_PATH];
    modulePath[0] = 0;
    GetModuleFileNameA(NULL, modulePath, sizeof(modulePath) - 1);
    modulePath[sizeof(modulePath) - 1] = 0;

    std::string executablePath = "\"";
    executablePath += modulePath;
    executablePath += "\"";

    LogMessage(LOG_INFO, "RegisterServer: enter (progId=%s)", g_config.localProgId.c_str());
    int rc = loServerRegister(&CLSID_TunnelClientServer,
                              g_config.localProgId.c_str(),
                              CLIENT_DISPLAY_NAME,
                              executablePath.c_str(),
                              NULL);
    if (rc != 0)
    {
        LogMessage(LOG_ERROR, "loServerRegister(%s) failed: %d",
                   g_config.localProgId.c_str(), rc);
        return 1;
    }
    LogMessage(LOG_INFO, "COM server registered: %s", g_config.localProgId.c_str());
    RegisterComSecurity(); /* AppID Launch/Access permissions for DCOM activation */
    LogMessage(LOG_INFO, "RegisterServer: exit");
    return 0;
}

static int UnregisterServer()
{
    LogMessage(LOG_INFO, "UnregisterServer: enter (progId=%s)", g_config.localProgId.c_str());
    if (g_config.localProgId.empty())
    {
        LogMessage(LOG_WARN, "UnregisterServer: empty ProgID, nothing to do");
        return 0;
    }
    int rc = loServerUnregister(&CLSID_TunnelClientServer,
                                g_config.localProgId.c_str());
    if (rc != 0)
    {
        LogMessage(LOG_ERROR, "loServerUnregister(%s) failed: %d",
                   g_config.localProgId.c_str(), rc);
        LogMessage(LOG_INFO, "UnregisterServer: exit (failed)");
        return 1;
    }
    LogMessage(LOG_INFO, "COM server unregistered: %s", g_config.localProgId.c_str());
    LogMessage(LOG_INFO, "UnregisterServer: exit (ok)");
    return 0;
}

int main(int argc, char* argv[])
{
    InitializeCriticalSection(&g_logLock);
    InitializeCriticalSection(&g_socketLock);
    InitializeCriticalSection(&g_tagLock);
    InitializeCriticalSection(&g_pendingLock);
    InitializeCriticalSection(&g_writeOpLock);
    g_socket = INVALID_SOCKET;
    g_connected = false;
    g_pendingWrite = NULL;
    InterlockedExchange(&g_stop, 0);

    ResolveAppPaths();

    /* Open the log as early as possible so that a crash during argument
     * parsing / config resolution is still captured (TunnelClient.log). */
    g_consoleMode = true;
    g_logLevel = LOG_INFO;   /* ensure early messages are not filtered out */
    InitLogging();
    LogMessage(LOG_INFO, "TunnelClient early start (exeDir=%s)", g_appDir.c_str());
    LogFlush();

    bool service = false;
    bool registerServer = false;
    bool unregisterServer = false;
    bool installService = false;
    bool uninstallService = false;

    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "--service") == 0)
        {
            service = true;
        }
        else if (strcmp(argv[i], "--regserver") == 0)
        {
            registerServer = true;
        }
        else if (strcmp(argv[i], "--unregserver") == 0)
        {
            unregisterServer = true;
        }
        else if (strcmp(argv[i], "--install") == 0)
        {
            installService = true;
        }
        else if (strcmp(argv[i], "--uninstall") == 0)
        {
            uninstallService = true;
        }
        else if (strcmp(argv[i], "--config") == 0)
        {
            if (i + 1 >= argc)
            {
                printf("Usage: %s --config <path>\n", argv[0]);
                DeleteCriticalSection(&g_writeOpLock);
                DeleteCriticalSection(&g_pendingLock);
                DeleteCriticalSection(&g_tagLock);
                DeleteCriticalSection(&g_socketLock);
                DeleteCriticalSection(&g_logLock);
                return 1;
            }
            g_configPath = argv[++i];
        }
        else
        {
            printf("Usage: %s [--config <path>] [--service | --install | --uninstall | --regserver | --unregserver]\n",
                   argv[0]);
            DeleteCriticalSection(&g_writeOpLock);
            DeleteCriticalSection(&g_pendingLock);
            DeleteCriticalSection(&g_tagLock);
            DeleteCriticalSection(&g_socketLock);
            DeleteCriticalSection(&g_logLock);
            return 1;
        }
    }

    ResolveConfigPaths();
    g_consoleMode = !service;
    if (g_logHandle == INVALID_HANDLE_VALUE)
    {
        InitLogging();
    }
    LogMessage(LOG_INFO, "TunnelClient starting (service=%s, exeDir=%s)",
               service ? "yes" : "no", g_appDir.c_str());
    LoadConfig();
    LogMessage(LOG_INFO,
               "Client config loaded: ini=%s server=%s:%d branchSep=0x%02X (%s) reconnect=%lu ms logLevel=%d",
               g_iniPath.c_str(), g_config.serverIp.c_str(),
               g_config.serverPort, (unsigned int)(unsigned char)g_branchSep,
               g_branchSep ? "hierarchy" : "flat",
               (unsigned long)g_config.reconnectIntervalMs, g_config.logLevel);
    LogFlush();

    int exitCode = 0;
    if (registerServer)
    {
        exitCode = RegisterServer();
    }
    else if (unregisterServer)
    {
        exitCode = UnregisterServer();
    }
    else if (installService)
    {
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
        exitCode = ok ? 0 : 1;
    }
    else if (uninstallService)
    {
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
        exitCode = ok ? 0 : 1;
    }
    else if (service)
    {
        SERVICE_TABLE_ENTRYA serviceTable[] =
        {
            { (LPSTR)CLIENT_SERVICE_NAME, (LPSERVICE_MAIN_FUNCTIONA)ServiceMain },
            { NULL, NULL }
        };
        LogMessage(LOG_INFO, "main: calling StartServiceCtrlDispatcherA");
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
        exitCode = RunClient(false);
    }

    ShutdownLogging();
    DeleteCriticalSection(&g_writeOpLock);
    DeleteCriticalSection(&g_pendingLock);
    DeleteCriticalSection(&g_tagLock);
    DeleteCriticalSection(&g_socketLock);
    DeleteCriticalSection(&g_logLock);
    return exitCode;
}
