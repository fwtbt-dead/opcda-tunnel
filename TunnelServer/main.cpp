#include "TunnelProtocol.h"

#include <opcda.h>
#include <opcerror.h>

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

#include <algorithm>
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

struct ServerConfig
{
    int port;
    std::string opcProgId;
    DWORD updateRate;
    float deadband;
    int logLevel;
};

static ServerConfig g_config;
static std::string g_appDir;
static std::string g_iniPath;
static std::string g_logPath;
static CRITICAL_SECTION g_logLock;
static CRITICAL_SECTION g_socketLock;
static FILE* g_logFile = NULL;
static int g_logLevel = LOG_INFO;
static bool g_consoleMode = true;
static volatile LONG g_stop = 0;
static SOCKET g_activeSocket = INVALID_SOCKET;
static volatile LONG g_clientSubscribed = 0;
static volatile LONG g_subscriptionGeneration = 0;

static SERVICE_STATUS_HANDLE g_statusHandle = NULL;
static SERVICE_STATUS g_serviceStatus;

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

static bool SendToClient(unsigned char msgType, const TunnelBytes& payload,
                         bool requireSubscription)
{
    bool result = false;
    EnterCriticalSection(&g_socketLock);
    if (g_activeSocket != INVALID_SOCKET &&
        (!requireSubscription ||
         InterlockedCompareExchange((volatile LONG*)&g_clientSubscribed, 1, 1) != 0))
    {
        result = TunnelSendFrame(g_activeSocket, msgType, payload, &g_stop);
        if (!result)
        {
            DWORD sendError = (DWORD)WSAGetLastError();
            LogMessage(LOG_WARN,
                       "send frame type=%u failed: socket error=%lu, payload=%lu bytes",
                       (unsigned int)msgType, (unsigned long)sendError,
                       (unsigned long)payload.size());
            shutdown(g_activeSocket, SD_BOTH);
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
    if (g_activeSocket != INVALID_SOCKET &&
        InterlockedCompareExchange((volatile LONG*)&g_clientSubscribed, 1, 1) != 0 &&
        InterlockedCompareExchange((volatile LONG*)&g_subscriptionGeneration, 0, 0) == generation)
    {
        result = TunnelSendFrame(g_activeSocket, MSG_DATA_CHANGE, payload, &g_stop);
        if (!result)
        {
            shutdown(g_activeSocket, SD_BOTH);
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

    bool BrowseTags(std::vector<std::string>& tags);
    bool Subscribe(const std::vector<std::string>& tags);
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

#define BROWSE_LEAF_BUDGET 200000u

struct BrowseStats
{
    unsigned int leafNames;
    unsigned int duplicateNames;
    unsigned int getItemIdFailures;
    unsigned int skippedWithoutFullId;
    unsigned int duplicateItemIds;
    unsigned int branchesVisited;
    unsigned int duplicateBranches;
    unsigned int flatAdditions;
    bool hierarchyAborted;

    BrowseStats()
        : leafNames(0), duplicateNames(0), getItemIdFailures(0),
          skippedWithoutFullId(0), duplicateItemIds(0), branchesVisited(0),
          duplicateBranches(0), flatAdditions(0), hierarchyAborted(false)
    {
    }
};

static bool AddBrowseItem(IOPCBrowseServerAddressSpace* browse,
                          const std::wstring& browseName,
                          bool nameIsFullId,
                          std::vector<std::string>& tags,
                          std::set<std::string>& seen,
                          BrowseStats& stats)
{
    if (browse == NULL || browseName.empty() || tags.size() >= 100000u)
    {
        return false;
    }

    LPWSTR itemId = NULL;
    HRESULT hr = browse->GetItemID(const_cast<LPWSTR>(browseName.c_str()), &itemId);
    std::wstring fullName = browseName;
    if (SUCCEEDED(hr) && itemId != NULL)
    {
        fullName = itemId;
        CoTaskMemFree(itemId);
    }
    else
    {
        ++stats.getItemIdFailures;
        if (!nameIsFullId)
        {
            /* A leaf was returned relative to the current branch but the
             * server refused GetItemID(); using the short name as an ItemID
             * would create a bogus tag, so skip it and let the flat pass
             * recover the real ItemID.  Never drop it silently. */
            ++stats.skippedWithoutFullId;
            LogMessage(LOG_DEBUG, "GetItemID failed for leaf (skipped): 0x%08lX",
                       (unsigned long)hr);
            return false;
        }
        LogMessage(LOG_DEBUG, "GetItemID failed, using browse name as ItemID: 0x%08lX",
                   (unsigned long)hr);
    }

    std::string utf8;
    if (!TunnelWideToUtf8(fullName, utf8) || utf8.empty())
    {
        LogMessage(LOG_DEBUG, "ItemID is not convertible to UTF-8 (skipped)");
        return false;
    }
    if (seen.insert(utf8).second)
    {
        tags.push_back(utf8);
        return true;
    }
    ++stats.duplicateItemIds;
    return false;
}

static void EnumerateLeaves(IOPCBrowseServerAddressSpace* browse, OPCBROWSETYPE browseType,
                            bool nameIsFullId,
                            std::vector<std::string>& tags, std::set<std::string>& seen,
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
        if (AddBrowseItem(browse, wideName, nameIsFullId, tags, seen, stats))
        {
            if (added != NULL) { ++(*added); }
        }
        if (tags.size() >= 100000u)
        {
            break;
        }
    }
    enumerator->Release();
}

static void BrowseFlat(IOPCBrowseServerAddressSpace* browse,
                       std::vector<std::string>& tags, std::set<std::string>& seen,
                       BrowseStats& stats)
{
    EnumerateLeaves(browse, OPC_FLAT, true, tags, seen, stats, NULL, NULL);
}

static void BrowseHierarchy(IOPCBrowseServerAddressSpace* browse,
                            std::vector<std::string>& tags,
                            std::set<std::string>& seen,
                            std::set<std::string>& visitedBranches,
                            const std::wstring& currentPath,
                            int depth,
                            BrowseStats& stats)
{
    if (browse == NULL || depth > 64 || tags.size() >= 100000u)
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
    EnumerateLeaves(browse, OPC_LEAF, false, tags, seen, stats, &namesRead, &added);
    if (stats.leafNames >= BROWSE_LEAF_BUDGET)
    {
        stats.hierarchyAborted = true;
        return;
    }
    /* If this node returned names but none of them was new, its whole subtree
     * has already been seen during an earlier (non-compliant, over-broad)
     * enumeration.  Do not descend again: this is what turned 16k tags into
     * 249k GetItemID calls on Zond2006. */
    if (namesRead > 0 && added == 0)
    {
        return;
    }

    std::vector<std::wstring> branches;
    std::set<std::wstring> uniqueBranches;
    LPENUMSTRING enumerator = NULL;
    HRESULT hr = browse->BrowseOPCItemIDs(OPC_BRANCH, L"", VT_EMPTY, 0, &enumerator);
    if (SUCCEEDED(hr) && enumerator != NULL)
    {
        for (;;)
        {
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
            if (branches.size() >= 100000u)
            {
                break;
            }
        }
        enumerator->Release();
    }

    for (size_t i = 0; i < branches.size() && tags.size() < 100000u; ++i)
    {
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

        if (!visitedBranches.insert(key).second)
        {
            ++stats.duplicateBranches;
            continue;
        }

        hr = browse->ChangeBrowsePosition(OPC_BROWSE_DOWN,
                                          const_cast<LPWSTR>(branch.c_str()));
        if (SUCCEEDED(hr))
        {
            ++stats.branchesVisited;
            BrowseHierarchy(browse, tags, seen, visitedBranches, path, depth + 1, stats);
            browse->ChangeBrowsePosition(OPC_BROWSE_UP, NULL);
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

bool OpcEngine::BrowseTags(std::vector<std::string>& tags)
{
    tags.clear();
    if (m_browse == NULL)
    {
        return false;
    }

    DWORD started = GetTickCount();
    std::set<std::string> seen;
    std::set<std::string> visitedBranches;
    BrowseStats stats;
    OPCNAMESPACETYPE namespaceType = OPC_NS_HIERARCHIAL;
    HRESULT hr = m_browse->QueryOrganization(&namespaceType);
    bool hierarchical = !(SUCCEEDED(hr) && namespaceType == OPC_NS_FLAT);

    /* Flat first: it covers the whole namespace in one pass.  The hierarchy
     * pass below then adds tags that some servers (Zond2006: 7848 of 16037)
     * expose only through IOPCBrowseServerAddressSpace, but stops as soon as
     * a node yields no new names. */
    hr = m_browse->ChangeBrowsePosition(OPC_BROWSE_TO, L"");
    if (FAILED(hr))
    {
        m_browse->ChangeBrowsePosition(OPC_BROWSE_TO, NULL);
    }
    BrowseFlat(m_browse, tags, seen, stats);
    size_t beforeHierarchy = tags.size();
    if (hierarchical)
    {
        BrowseHierarchy(m_browse, tags, seen, visitedBranches, L"", 0, stats);
        if (stats.hierarchyAborted)
        {
            LogMessage(LOG_WARN,
                       "Hierarchical browse exceeded the %u-name budget and was stopped; "
                       "the result may be incomplete",
                       (unsigned int)BROWSE_LEAF_BUDGET);
        }
    }
    stats.flatAdditions = (unsigned int)(tags.size() - beforeHierarchy);

    std::sort(tags.begin(), tags.end());
    LogMessage(LOG_INFO,
               "Browsed %lu tags in %lu ms (flat=%lu, hierarchy added=%u, "
               "names=%u, duplicate names=%u, branches=%u, GetItemID failures=%u, "
               "skipped=%u, duplicate ItemIDs=%u, duplicate branches=%u)",
               (unsigned long)tags.size(), (unsigned long)(GetTickCount() - started),
               (unsigned long)beforeHierarchy, stats.flatAdditions,
               stats.leafNames, stats.duplicateNames, stats.branchesVisited,
               stats.getItemIdFailures, stats.skippedWithoutFullId,
               stats.duplicateItemIds, stats.duplicateBranches);
    if (stats.skippedWithoutFullId > 0)
    {
        LogMessage(LOG_WARN,
                   "%u leaf name(s) had no resolvable ItemID and were skipped",
                   stats.skippedWithoutFullId);
    }
    return true;
}

bool OpcEngine::Subscribe(const std::vector<std::string>& tags)
{
    RemoveItems();
    if (tags.empty())
    {
        LogMessage(LOG_INFO, "Subscription contains no tags");
        return true;
    }
    if (m_itemMgt == NULL)
    {
        return false;
    }

    std::vector<std::wstring> wideIds(tags.size());
    std::vector<OPCITEMDEF> definitions(tags.size());
    WCHAR emptyAccessPath[1] = { 0 };
    WCHAR emptyItemId[1] = { 0 };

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
        definitions[i].hClient = (OPCHANDLE)(i + 1);
        definitions[i].dwBlobSize = 0;
        definitions[i].pBlob = NULL;
        definitions[i].vtRequestedDataType = VT_EMPTY;
        definitions[i].wReserved = 0;
    }

    OPCITEMRESULT* results = NULL;
    HRESULT* errors = NULL;
    HRESULT hr = m_itemMgt->AddItems((DWORD)tags.size(), &definitions[0],
                                     &results, &errors);
    if (FAILED(hr) && (results == NULL || errors == NULL))
    {
        LogMessage(LOG_ERROR, "IOPCItemMgt::AddItems failed: 0x%08lX",
                   (unsigned long)hr);
        if (results != NULL)
        {
            CoTaskMemFree(results);
        }
        if (errors != NULL)
        {
            CoTaskMemFree(errors);
        }
        return false;
    }

    m_handleToServer.assign(tags.size() + 1, 0);
    m_itemValid.assign(tags.size() + 1, 0);
    unsigned int addedCount = 0;

    if (results != NULL && errors != NULL)
    {
        for (size_t i = 0; i < tags.size(); ++i)
        {
            if (SUCCEEDED(errors[i]))
            {
                m_handleToServer[i + 1] = results[i].hServer;
                m_itemValid[i + 1] = 1;
                ++addedCount;
            }
            else
            {
                LogMessage(LOG_WARN, "AddItems failed for '%s': 0x%08lX",
                           tags[i].c_str(), (unsigned long)errors[i]);
            }
        }
    }
    else
    {
        LogMessage(LOG_ERROR, "AddItems returned incomplete result arrays (hr=0x%08lX)",
                   (unsigned long)hr);
    }

    if (results != NULL)
    {
        CoTaskMemFree(results);
    }
    if (errors != NULL)
    {
        CoTaskMemFree(errors);
    }

    std::vector<OPCHANDLE> handles;
    handles.reserve(addedCount);
    for (size_t i = 1; i < m_itemValid.size(); ++i)
    {
        if (m_itemValid[i])
        {
            handles.push_back(m_handleToServer[i]);
        }
    }

    if (!handles.empty())
    {
        HRESULT* activeErrors = NULL;
        hr = m_itemMgt->SetActiveState((DWORD)handles.size(), &handles[0],
                                       TRUE, &activeErrors);
        if (FAILED(hr))
        {
            LogMessage(LOG_WARN, "IOPCItemMgt::SetActiveState failed: 0x%08lX",
                       (unsigned long)hr);
        }
        if (activeErrors != NULL)
        {
            CoTaskMemFree(activeErrors);
        }
    }

    LogMessage(LOG_INFO, "Subscribed %lu of %lu tags",
               (unsigned long)addedCount, (unsigned long)tags.size());
    return !handles.empty() || addedCount == 0;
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
            HRESULT hr = m_itemMgt->RemoveItems((DWORD)handles.size(),
                                                &handles[0], &errors);
            if (FAILED(hr))
            {
                LogMessage(LOG_WARN, "IOPCItemMgt::RemoveItems failed: 0x%08lX",
                           (unsigned long)hr);
            }
            if (errors != NULL)
            {
                CoTaskMemFree(errors);
            }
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
    if (InterlockedCompareExchange((volatile LONG*)&g_clientSubscribed, 1, 1) == 0)
    {
        return;
    }

    LONG generation = InterlockedCompareExchange(
        (volatile LONG*)&g_subscriptionGeneration, 0, 0);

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

    LogMessage(LOG_INFO, "Listening on TCP port %d", g_config.port);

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

        EnterCriticalSection(&g_socketLock);
        g_activeSocket = client;
        InterlockedIncrement((volatile LONG*)&g_subscriptionGeneration);
        InterlockedExchange((volatile LONG*)&g_clientSubscribed, 0);
        LeaveCriticalSection(&g_socketLock);

        LogMessage(LOG_INFO, "TunnelClient connected from %s", inet_ntoa(clientAddress.sin_addr));

        DWORD lastHeartbeat = GetTickCount();

        while (InterlockedCompareExchange(&g_stop, 1, 1) == 0)
        {
            ready = TunnelSocketReadable(client, 500);
            if (ready < 0)
            {
                LogMessage(LOG_WARN, "Socket error on client connection: %d", WSAGetLastError());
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
                break;
            }

            if (messageType == MSG_HEARTBEAT)
            {
                continue;
            }
            else if (messageType == MSG_BROWSE_REQ)
            {
                std::vector<std::string> tags;
                engine.BrowseTags(tags);
                TunnelBytes response;
                TunnelEncodeStringList(tags, response);
                LogMessage(LOG_INFO, "Sending browse response: %lu tags, %lu bytes",
                           (unsigned long)tags.size(), (unsigned long)response.size());
                if (!SendToClient(MSG_BROWSE_RESP, response, false))
                {
                    LogMessage(LOG_WARN, "Failed to send browse response");
                    break;
                }
            }
            else if (messageType == MSG_SUBSCRIBE_REQ)
            {
                std::vector<std::string> tags;
                if (!TunnelDecodeStringList(payload, tags))
                {
                    LogMessage(LOG_WARN, "Malformed subscribe request");
                    break;
                }
                InterlockedIncrement((volatile LONG*)&g_subscriptionGeneration);
                InterlockedExchange((volatile LONG*)&g_clientSubscribed, 0);
                if (engine.Subscribe(tags))
                {
                    InterlockedExchange((volatile LONG*)&g_clientSubscribed, 1);
                }
                else
                {
                    LogMessage(LOG_WARN, "Subscribe failed");
                }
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

        engine.RemoveItems();
        LogMessage(LOG_INFO, "TunnelClient disconnected");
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

    closesocket(listenSocket);
    engine.Shutdown();
    CoUninitialize();
    WSACleanup();
    LogMessage(LOG_INFO, "TunnelServer stopped");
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

    ReportServiceStatus(SERVICE_START_PENDING, NO_ERROR, 5000);
    ReportServiceStatus(SERVICE_RUNNING, NO_ERROR, 0);

    int result = RunServer(true);

    ReportServiceStatus(SERVICE_STOPPED, result == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR, 0);
}

int main(int argc, char* argv[])
{
    InitializeCriticalSection(&g_logLock);
    InitializeCriticalSection(&g_socketLock);
    g_activeSocket = INVALID_SOCKET;
    InterlockedExchange(&g_stop, 0);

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
            LoadConfig();
            InitLogging();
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
            LoadConfig();
            InitLogging();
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

    LoadConfig();
    g_consoleMode = !service;
    InitLogging();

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
