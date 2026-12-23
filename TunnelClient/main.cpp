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
static std::string g_appDir;
static std::string g_iniPath;
static std::string g_logPath;

static CRITICAL_SECTION g_logLock;
static CRITICAL_SECTION g_socketLock;
static CRITICAL_SECTION g_tagLock;
static CRITICAL_SECTION g_pendingLock;
static CRITICAL_SECTION g_writeOpLock;
static FILE* g_logFile = NULL;
static int g_logLevel = LOG_INFO;
static bool g_consoleMode = true;
static volatile LONG g_stop = 0;

static volatile LONG g_comInitialized = 0;
static SERVICE_STATUS_HANDLE g_statusHandle = NULL;
static SERVICE_STATUS g_serviceStatus;

static SOCKET g_socket = INVALID_SOCKET;
static bool g_connected = false;
static volatile LONG g_writeRequestSeq = 0;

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

    EnterCriticalSection(&g_logLock);
    if (g_logFile != NULL)
    {
        fprintf(g_logFile, "%s\n", line);
        fflush(g_logFile);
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

static void ResolveAppPaths()
{
    char modulePath[MAX_PATH];
    modulePath[0] = 0;
    GetModuleFileNameA(NULL, modulePath, sizeof(modulePath) - 1);
    modulePath[sizeof(modulePath) - 1] = 0;

    std::string full(modulePath);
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
    g_logFile = fopen(g_logPath.c_str(), "a");
    if (g_logFile == NULL)
    {
        LogMessage(LOG_WARN, "Cannot open log file: %s", g_logPath.c_str());
        return false;
    }
    return true;
}

static void ShutdownLogging()
{
    EnterCriticalSection(&g_logLock);
    if (g_logFile != NULL)
    {
        fclose(g_logFile);
        g_logFile = NULL;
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
        result = TunnelSendFrame(g_socket, messageType, payload, &g_stop);
        if (!result)
        {
            shutdown(g_socket, SD_BOTH);
        }
    }
    LeaveCriticalSection(&g_socketLock);
    return result;
}

static void FailPendingWrite()
{
    EnterCriticalSection(&g_pendingLock);
    if (g_pendingWrite != NULL && !g_pendingWrite->completed)
    {
        g_pendingWrite->completed = true;
        g_pendingWrite->failed = true;
        SetEvent(g_pendingWrite->event);
    }
    LeaveCriticalSection(&g_pendingLock);
}

static SOCKET ConnectToServer()
{
    std::string host = g_config.serverIp;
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
            return INVALID_SOCKET;
        }
        memcpy(&address, hostEntry->h_addr_list[0], sizeof(address));
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
    {
        LogMessage(LOG_WARN, "socket() failed: %d", WSAGetLastError());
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

    if (!connected)
    {
        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS)
        {
            LogMessage(LOG_WARN, "connect() to %s:%d failed: %d",
                       host.c_str(), g_config.serverPort, err);
            closesocket(s);
            return INVALID_SOCKET;
        }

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
                closesocket(s);
                return INVALID_SOCKET;
            }
            if (selected > 0)
            {
                if (FD_ISSET(s, &exceptSet))
                {
                    LogMessage(LOG_WARN, "connect() to %s:%d failed with exception",
                               host.c_str(), g_config.serverPort);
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
                    closesocket(s);
                    return INVALID_SOCKET;
                }
            }
            if (GetTickCount() - start >= 5000u)
            {
                LogMessage(LOG_WARN, "connect() to %s:%d timed out",
                           host.c_str(), g_config.serverPort);
                closesocket(s);
                return INVALID_SOCKET;
            }
        }
    }

    u_long blocking = 0;
    ioctlsocket(s, FIONBIO, &blocking);

    DWORD timeout = 5000;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof(timeout));
    timeout = 1000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
    BOOL noDelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&noDelay, sizeof(noDelay));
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
    wide.clear();
    if (TunnelUtf8ToWide(utf8, wide))
    {
        return;
    }
    /* Never drop a tag because of a malformed name: fall back to a
     * byte-per-character expansion and let the caller log it. */
    wide.reserve(utf8.size());
    for (size_t i = 0; i < utf8.size(); ++i)
    {
        wide.push_back((wchar_t)(unsigned char)utf8[i]);
    }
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
 * namespace is flat and the whole ItemID is a single leaf name. */
static bool SplitDisplaySegments(const std::string& fullItemId,
                                 std::vector<std::wstring>& segments)
{
    segments.clear();
    if (g_branchSep == 0)
    {
        std::wstring whole;
        ToWideLossy(fullItemId, whole);
        std::wstring trimmed;
        TrimDisplaySegmentW(whole, trimmed);
        if (!trimmed.empty())
        {
            segments.push_back(trimmed);
        }
        return !segments.empty();
    }

    size_t start = 0;
    while (start <= fullItemId.size())
    {
        size_t pos = fullItemId.find(g_branchSep, start);
        size_t end = (pos == std::string::npos) ? fullItemId.size() : pos;
        if (end > start)
        {
            std::string part(fullItemId, start, end - start);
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

    bool found = false;
    EnterCriticalSection(&g_tagLock);
    std::map<std::string, TagRecord*>::iterator it =
        g_tagsByItemId.find(fullItemId);
    if (it != g_tagsByItemId.end() && it->second != NULL)
    {
        *ti = it->second->tagId;
        found = (*ti != 0);
    }
    LeaveCriticalSection(&g_tagLock);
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

    if (g_service != NULL && !updates.empty())
    {
        loCacheUpdate(g_service, (unsigned)updates.size(), &updates[0], NULL);
    }
}

static bool ProcessBrowseResponse(const TunnelBytes& payload)
{
    std::vector<std::string> names;
    if (!TunnelDecodeStringList(payload, names))
    {
        LogMessage(LOG_WARN, "Malformed browse response");
        return false;
    }
    if (g_service == NULL)
    {
        return false;
    }

    /* 1. Collapse exact duplicate ItemIDs (same tag returned twice by the
     *    remote server) but never collapse distinct tags. */
    std::set<std::string> exactIds;
    std::vector<std::string> itemIds;
    unsigned int duplicateIds = 0;
    unsigned int emptyNames = 0;
    itemIds.reserve(names.size());
    for (size_t i = 0; i < names.size(); ++i)
    {
        const std::string& name = names[i];
        if (name.empty())
        {
            ++emptyNames;
            continue;
        }
        if (!exactIds.insert(name).second)
        {
            ++duplicateIds;
            continue;
        }
        itemIds.push_back(name);
    }

    LogMessage(LOG_INFO,
               "Browse response: %lu names, %lu unique ItemIDs, %u duplicates, %u empty",
               (unsigned long)names.size(), (unsigned long)itemIds.size(),
               duplicateIds, emptyNames);

    VARIANT initialValue;
    VariantInit(&initialValue);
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
    ordered.reserve(itemIds.size());
    subscribeIds.reserve(itemIds.size());

    unsigned int reused = 0;
    unsigned int added = 0;
    unsigned int suffixed = 0;
    unsigned int failed = 0;
    unsigned int skippedDepth = 0;

    for (size_t i = 0; i < itemIds.size(); ++i)
    {
        const std::string& fullItemId = itemIds[i];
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
            if (!SplitDisplaySegments(fullItemId, segments))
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
            if (!TunnelUtf8ToWide(display, wideDisplay))
            {
                ToWideLossy(display, wideDisplay);
            }

            record = new TagRecord();
            record->name = display;
            record->fullItemId = fullItemId;
            record->wideName = wideDisplay;
            record->tagId = 0;
            record->handle = 0;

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
                if (!TunnelUtf8ToWide(display, wideDisplay))
                {
                    ToWideLossy(display, wideDisplay);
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

    /* The subscription always carries the original server ItemIDs, never the
     * display paths: TunnelServer passes them straight to AddItems(). */
    TunnelBytes request;
    TunnelEncodeStringList(subscribeIds, request);
    if (!SendFrameClient(MSG_SUBSCRIBE_REQ, request))
    {
        LogMessage(LOG_WARN, "Failed to send subscribe request");
        return false;
    }
    LogMessage(LOG_INFO, "Sent subscribe request for %lu tags",
               (unsigned long)subscribeIds.size());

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

    EnterCriticalSection(&g_tagLock);
    for (unsigned int i = 0; i < count; ++i)
    {
        std::map<unsigned int, TagRecord*>::iterator it = g_handleToTag.find(handles[i]);
        if (it == g_handleToTag.end() || it->second == NULL || it->second->tagId == 0)
        {
            continue;
        }

        loTagValue item;
        ZeroMemory(&item, sizeof(item));
        VariantInit(&item.tvValue);
        item.tvValue = values[i];
        VariantInit(&values[i]);
        item.tvTi = it->second->tagId;
        item.tvState.tsTime = timestamps[i];
        if (item.tvState.tsTime.dwLowDateTime == 0 &&
            item.tvState.tsTime.dwHighDateTime == 0)
        {
            item.tvState.tsTime = now;
        }
        item.tvState.tsQuality = (int)qualities[i];
        item.tvState.tsError =
            ((qualities[i] & OPC_QUALITY_MASK) == OPC_QUALITY_GOOD) ? S_OK : S_FALSE;
        updates.push_back(item);
    }
    LeaveCriticalSection(&g_tagLock);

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
    (void)count;
    (void)til;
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

    int rc = loServiceCreate(&g_service, &driver, 100000);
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

static DWORD WINAPI NetworkThreadProc(LPVOID argument)
{
    (void)argument;

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool localComInitialized = SUCCEEDED(hr);
    if (!localComInitialized)
    {
        LogMessage(LOG_WARN, "Network thread CoInitializeEx failed: 0x%08lX",
                   (unsigned long)hr);
    }

    TunnelBytes emptyPayload;

    while (InterlockedCompareExchange(&g_stop, 1, 1) == 0)
    {
        SOCKET s = ConnectToServer();
        if (s == INVALID_SOCKET)
        {
            TunnelInterruptibleSleep(g_config.reconnectIntervalMs, &g_stop);
            continue;
        }

        EnterCriticalSection(&g_socketLock);
        g_socket = s;
        g_connected = true;
        LeaveCriticalSection(&g_socketLock);

        LogMessage(LOG_INFO, "Connected to TunnelServer %s:%d",
                   g_config.serverIp.c_str(), g_config.serverPort);

        bool connectionOk = SendFrameClient(MSG_BROWSE_REQ, emptyPayload);
        if (!connectionOk)
        {
            LogMessage(LOG_WARN, "Failed to send browse request");
        }

        DWORD lastSend = GetTickCount();

        while (connectionOk && InterlockedCompareExchange(&g_stop, 1, 1) == 0)
        {
            int ready = TunnelSocketReadable(s, 500);
            if (ready < 0)
            {
                LogMessage(LOG_WARN, "select() on tunnel socket failed: %d", WSAGetLastError());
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
                        LogMessage(LOG_WARN, "Failed to send heartbeat");
                        connectionOk = false;
                        break;
                    }
                    lastSend = now;
                }
                continue;
            }

            unsigned char messageType = 0;
            TunnelBytes payload;
            if (!TunnelRecvFrame(s, &messageType, &payload, &g_stop))
            {
                LogMessage(LOG_WARN, "recv frame failed: socket error=%d",
                           WSAGetLastError());
                connectionOk = false;
                break;
            }
            lastSend = GetTickCount();

            if (messageType == MSG_HEARTBEAT)
            {
                continue;
            }
            else if (messageType == MSG_BROWSE_RESP)
            {
                if (!ProcessBrowseResponse(payload))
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
            else
            {
                LogMessage(LOG_WARN, "Unknown message type %u from server",
                           (unsigned int)messageType);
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

        FailPendingWrite();
        MarkAllTagsCommFailure();
        LogMessage(LOG_WARN, "Disconnected from TunnelServer");

        if (InterlockedCompareExchange(&g_stop, 1, 1) == 0)
        {
            TunnelInterruptibleSleep(g_config.reconnectIntervalMs, &g_stop);
        }
    }

    FailPendingWrite();
    if (localComInitialized)
    {
        CoUninitialize();
    }
    return 0;
}

static int RunClient(bool serviceMode)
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
    InterlockedExchange(&g_comInitialized, 1);

    LogMessage(LOG_INFO, "TunnelClient starting: server=%s:%d, local progid=%s, reconnect=%lu ms",
               g_config.serverIp.c_str(), g_config.serverPort,
               g_config.localProgId.c_str(), (unsigned long)g_config.reconnectIntervalMs);

    if (!InitLightOpc())
    {
        CoUninitialize();
        InterlockedExchange(&g_comInitialized, 0);
        WSACleanup();
        return 1;
    }

    HRESULT registerResult = CoRegisterClassObject(
        CLSID_TunnelClientServer, &g_classFactory,
        CLSCTX_LOCAL_SERVER | CLSCTX_REMOTE_SERVER | CLSCTX_INPROC_SERVER,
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
    return 0;
}

static void WINAPI ServiceMain(DWORD argc, LPTSTR* argv)
{
    (void)argc;
    (void)argv;

    g_statusHandle = RegisterServiceCtrlHandlerA(CLIENT_SERVICE_NAME, ServiceCtrlHandler);
    if (g_statusHandle == NULL)
    {
        LogMessage(LOG_ERROR, "RegisterServiceCtrlHandlerA failed: %lu",
                   (unsigned long)GetLastError());
        return;
    }

    ReportServiceStatus(SERVICE_START_PENDING, NO_ERROR, 5000);
    ReportServiceStatus(SERVICE_RUNNING, NO_ERROR, 0);

    int result = RunClient(true);

    ReportServiceStatus(SERVICE_STOPPED, result == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR, 0);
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
    return 0;
}

static int UnregisterServer()
{
    int rc = loServerUnregister(&CLSID_TunnelClientServer,
                                g_config.localProgId.c_str());
    if (rc != 0)
    {
        LogMessage(LOG_ERROR, "loServerUnregister(%s) failed: %d",
                   g_config.localProgId.c_str(), rc);
        return 1;
    }
    LogMessage(LOG_INFO, "COM server unregistered: %s", g_config.localProgId.c_str());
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
        else
        {
            printf("Usage: %s [--service | --install | --uninstall | --regserver | --unregserver]\n",
                   argv[0]);
            DeleteCriticalSection(&g_writeOpLock);
            DeleteCriticalSection(&g_pendingLock);
            DeleteCriticalSection(&g_tagLock);
            DeleteCriticalSection(&g_socketLock);
            DeleteCriticalSection(&g_logLock);
            return 1;
        }
    }

    LoadConfig();
    g_consoleMode = !service;
    InitLogging();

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
