#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "TunnelProtocol.h"

#include <commctrl.h>
#include <comcat.h>
#include <shellapi.h>
#include <opcda.h>
#include <opccomn.h>

#include <ctype.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <string>
#include <vector>

#include "resource.h"

#define WM_APP_STATUS (WM_APP + 1)
#define WM_APP_ENUM   (WM_APP + 2)
#define WM_APP_BROWSE (WM_APP + 3)
#define WM_APP_TEST   (WM_APP + 4)

#define SRV_EXE_NAME     "TunnelServer.exe"
#define SRV_SERVICE_NAME "OpcDaTunnelServer"
#define SRV_DISPLAY_NAME "OPC DA Tunnel Server"
#define CLI_EXE_NAME     "TunnelClient.exe"
#define CLI_SERVICE_NAME "OpcDaTunnelClient"
#define CLI_DISPLAY_NAME "OPC DA Tunnel Client"

/* CLSID_OpcServerList {13486D51-4821-11D2-A494-3CB306C10000} */
static const GUID kClsidOpcServerList = {
    0x13486D51, 0x4821, 0x11D2, { 0xA4, 0x94, 0x3C, 0xB3, 0x06, 0xC1, 0x00, 0x00 }
};

/* CATID_OPCDAServer20 {63D5F432-CFE4-11D1-B2C8-0060083BA1FB} */
static const GUID kCatidOpcDaServer20 = {
    0x63D5F432, 0xCFE4, 0x11D1, { 0xB2, 0xC8, 0x00, 0x60, 0x08, 0x3B, 0xA1, 0xFB }
};

/* OPCSERVERSTATUS.dwServerState values (OPC DA 2.0 spec) */
static const DWORD kOpcStatusRunning      = 1;
static const DWORD kOpcStatusFailed       = 2;
static const DWORD kOpcStatusNoConfig     = 3;
static const DWORD kOpcStatusSuspended    = 4;
static const DWORD kOpcStatusConnected    = 5;
static const DWORD kOpcStatusDisconnected = 6;

struct TaskResult
{
    int kind;
    bool ok;
    std::string message;
    std::vector<std::string> items;
};

struct WorkerCtx
{
    HWND dlg;
    std::string a;
    int port;
};

static HINSTANCE g_inst = NULL;
static HWND g_dlg = NULL;
static char g_appDir[MAX_PATH] = { 0 };
static char g_srvIni[MAX_PATH] = { 0 };
static char g_cliIni[MAX_PATH] = { 0 };
static char g_logPath[MAX_PATH] = { 0 };
static HANDLE g_logHandle = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_logLock;
static volatile LONG g_busy = 0;
static std::vector<std::string> g_srvListProgIds;

/* v1.1.4: TunnelSetup.log is opened with share=read before WSAStartup/COM;
 * LogFlush() is called before MSG_BROWSE_REQ, on timeout and around socket
 * close.  Short TCP checks are role=probe, browse sessions are role=browse.
 * TunnelServer's first hierarchical browse of Zond2006 (15,696 tags under
 * Zond/Зонд) takes about 12-13 s; keep the GUI wait above that so it does not
 * close the socket while the server is still building the tree response. */
static const DWORD kBROWSE_RESPONSE_TIMEOUT_MS = 45000;

static const int kServerControlIds[] = {
    IDC_SRV_GROUP, IDC_SRV_LBL_PORT, IDC_SRV_PORT, IDC_SRV_LBL_RATE,
    IDC_SRV_UPDATERATE, IDC_SRV_LBL_DEAD, IDC_SRV_DEADBAND, IDC_SRV_LBL_PROGID,
    IDC_SRV_PROGID, IDC_SRV_ENUM, IDC_SRV_LBL_LIST, IDC_SRV_PROGID_LIST,
    IDC_SRV_TEST, IDC_SRV_SAVE, IDC_SRV_LBL_SVC, IDC_SRV_SVC_INSTALL,
    IDC_SRV_SVC_REMOVE, IDC_SRV_SVC_START, IDC_SRV_SVC_STOP, IDC_SRV_LBL_LOG,
    IDC_SRV_LOGLEVEL, IDC_SRV_LBL_INI, IDC_SRV_INIPATH, IDC_SRV_BROWSE_INI,
    IDC_SRV_HINT
};

static const int kClientControlIds[] = {
    IDC_CLI_GROUP, IDC_CLI_LBL_IP, IDC_CLI_IP, IDC_CLI_LBL_PORT, IDC_CLI_PORT,
    IDC_CLI_LBL_RECONNECT, IDC_CLI_RECONNECT, IDC_CLI_LBL_PROGID, IDC_CLI_PROGID,
    IDC_CLI_TEST, IDC_CLI_BROWSE, IDC_CLI_LBL_TAGS, IDC_CLI_TAGS, IDC_CLI_SAVE,
    IDC_CLI_LBL_SVC, IDC_CLI_SVC_INSTALL, IDC_CLI_SVC_REMOVE, IDC_CLI_SVC_START,
    IDC_CLI_SVC_STOP, IDC_CLI_LBL_COM, IDC_CLI_REG_COM, IDC_CLI_UNREG_COM,
    IDC_CLI_LBL_LOG, IDC_CLI_LOGLEVEL, IDC_CLI_LBL_INI, IDC_CLI_INIPATH,
    IDC_CLI_BROWSE_INI, IDC_CLI_HINT
};

/* ===================================================================== */
/* Вспомогательные функции                                               */
/* ===================================================================== */

static std::string Trim(const std::string& s)
{
    size_t a = 0;
    size_t b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n'))
    {
        ++a;
    }
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n'))
    {
        --b;
    }
    return s.substr(a, b - a);
}

static void SetStatusText(const char* fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = 0;
    if (g_dlg != NULL)
    {
        SetDlgItemTextA(g_dlg, IDC_STATUS, buf);
    }
}

static std::string GetTextA(HWND dlg, int id)
{
    char buf[1024];
    buf[0] = 0;
    GetDlgItemTextA(dlg, id, buf, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    return std::string(buf);
}

static int GetIntA(HWND dlg, int id, int defVal)
{
    std::string s = Trim(GetTextA(dlg, id));
    if (s.empty())
    {
        return defVal;
    }
    return atoi(s.c_str());
}

static void LogFlush()
{
    EnterCriticalSection(&g_logLock);
    if (g_logHandle != INVALID_HANDLE_VALUE)
    {
        SetFilePointer(g_logHandle, 0, NULL, FILE_END);
        FlushFileBuffers(g_logHandle);
    }
    LeaveCriticalSection(&g_logLock);
}

static void LogMessage(const char* fmt, ...)
{
    char message[1800];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(message, sizeof(message) - 1, fmt, ap);
    va_end(ap);
    message[sizeof(message) - 1] = 0;

    SYSTEMTIME st;
    GetLocalTime(&st);
    char line[2048];
    _snprintf(line, sizeof(line) - 1, "%04u-%02u-%02u %02u:%02u:%02u.%03u [TunnelSetup] %s",
              (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
              (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond,
              (unsigned)st.wMilliseconds, message);
    line[sizeof(line) - 1] = 0;

    EnterCriticalSection(&g_logLock);
    if (g_logHandle != INVALID_HANDLE_VALUE)
    {
        char outputLine[2060];
        DWORD written = 0;
        _snprintf(outputLine, sizeof(outputLine) - 1, "%s\r\n", line);
        outputLine[sizeof(outputLine) - 1] = 0;
        SetFilePointer(g_logHandle, 0, NULL, FILE_END);
        WriteFile(g_logHandle, outputLine, (DWORD)strlen(outputLine), &written, NULL);
        FlushFileBuffers(g_logHandle);
    }
    OutputDebugStringA(line);
    OutputDebugStringA("\n");
    LeaveCriticalSection(&g_logLock);
}

static void InitLogging()
{
    g_logHandle = CreateFileA(g_logPath, FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_logHandle == INVALID_HANDLE_VALUE)
    {
        LogMessage("Cannot open log file: %s (error=%lu)",
                   g_logPath, (unsigned long)GetLastError());
        return;
    }
    LogMessage("Log opened: %s (share=read)", g_logPath);
    LogFlush();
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

static void CloseSetupSocket(SOCKET& s, const char* reason)
{
    if (s == INVALID_SOCKET)
    {
        return;
    }
    LogMessage("Closing socket (%s)", reason);
    LogFlush();
    closesocket(s);
    s = INVALID_SOCKET;
    LogMessage("Socket closed (%s)", reason);
    LogFlush();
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
    std::string dir = (pos == std::string::npos) ? std::string(".") : full.substr(0, pos);

    strncpy(g_appDir, dir.c_str(), sizeof(g_appDir) - 1);
    g_appDir[sizeof(g_appDir) - 1] = 0;

    std::string srv = dir + "\\server.ini";
    strncpy(g_srvIni, srv.c_str(), sizeof(g_srvIni) - 1);
    g_srvIni[sizeof(g_srvIni) - 1] = 0;

    std::string cli = dir + "\\client.ini";
    strncpy(g_cliIni, cli.c_str(), sizeof(g_cliIni) - 1);
    g_cliIni[sizeof(g_cliIni) - 1] = 0;

    std::string log = dir + "\\TunnelSetup.log";
    strncpy(g_logPath, log.c_str(), sizeof(g_logPath) - 1);
    g_logPath[sizeof(g_logPath) - 1] = 0;
}

static std::string ReadIniStr(const char* path, const char* section, const char* key, const char* defVal)
{
    char buf[1024];
    buf[0] = 0;
    GetPrivateProfileStringA(section, key, defVal, buf, sizeof(buf) - 1, path);
    buf[sizeof(buf) - 1] = 0;
    return std::string(buf);
}

static int ReadIniInt(const char* path, const char* section, const char* key, int defVal)
{
    return (int)GetPrivateProfileIntA(section, key, defVal, path);
}

/* ---- Exclusion/filter config helpers (UTF-8 on disk) ---- */

static std::string WideToUtf8(const wchar_t* w)
{
    if (w == NULL || w[0] == 0)
    {
        return std::string();
    }
    int needed = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (needed <= 1)
    {
        return std::string();
    }
    std::string out((size_t)(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &out[0], needed, NULL, NULL);
    return out;
}

static std::string DefaultExcludeBranchesUtf8()
{
    return WideToUtf8(L"ADB;\u0410\u0411\u0414;\u0410\u0441\u0438\u043d\u0445\u0440\u043e\u043d\u043d\u044b\u0435 \u0434\u0430\u043d\u043d\u044b\u0435;Async data");
}

static std::string TrimItemIdSetup(const std::string& s)
{
    size_t a = 0;
    size_t b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n'))
    {
        ++a;
    }
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' ||
                     s[b - 1] == '\r' || s[b - 1] == '\n' ||
                     s[b - 1] == ','))
    {
        --b;
    }
    return s.substr(a, b - a);
}

static void SplitListSetup(const std::string& list, std::vector<std::string>& out)
{
    out.clear();
    std::string cur;
    for (size_t i = 0; i <= list.size(); ++i)
    {
        char c = (i < list.size()) ? list[i] : ';';
        if (c == ';' || c == ',')
        {
            std::string t = TrimItemIdSetup(cur);
            if (!t.empty()) { out.push_back(t); }
            cur.clear();
        }
        else
        {
            cur.push_back(c);
        }
    }
}

static std::string AsciiLowerSetup(const std::string& s)
{
    std::string r = s;
    for (size_t i = 0; i < r.size(); ++i)
    {
        if (r[i] >= 'A' && r[i] <= 'Z') { r[i] = (char)(r[i] - 'A' + 'a'); }
    }
    return r;
}

static bool ListContainsNoCase(const std::vector<std::string>& list, const std::string& value)
{
    std::string key = AsciiLowerSetup(TrimItemIdSetup(value));
    for (size_t i = 0; i < list.size(); ++i)
    {
        if (AsciiLowerSetup(TrimItemIdSetup(list[i])) == key)
        {
            return true;
        }
    }
    return false;
}

static void AddUniqueItem(std::vector<std::string>& list, const std::string& value)
{
    std::string t = TrimItemIdSetup(value);
    if (t.empty()) { return; }
    if (!ListContainsNoCase(list, t))
    {
        list.push_back(t);
    }
}

/* Read existing exclude_items.txt (manual entries are kept). */
static void LoadExcludeFileLines(const std::string& path, std::vector<std::string>& out)
{
    out.clear();
    FILE* f = fopen(path.c_str(), "rb");
    if (f == NULL) { return; }
    char line[4096];
    bool first = true;
    while (fgets(line, sizeof(line), f) != NULL)
    {
        std::string s(line);
        if (first && s.size() >= 3 &&
            (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB &&
            (unsigned char)s[2] == 0xBF)
        {
            s.erase(0, 3);
        }
        first = false;
        s = TrimItemIdSetup(s);
        if (s.empty() || s[0] == ';' || s[0] == '#') { continue; }
        AddUniqueItem(out, s);
    }
    fclose(f);
}

static bool SaveExcludeFileLines(const std::string& path,
                                 const std::vector<std::string>& items,
                                 std::string& err)
{
    FILE* f = fopen(path.c_str(), "wb");
    if (f == NULL)
    {
        err = "cannot write exclude_items.txt";
        return false;
    }
    fputs("; OPC DA Tunnel excluded ItemIDs (one per line, ';'/'#' comments)\r\n", f);
    for (size_t i = 0; i < items.size(); ++i)
    {
        fputs(TrimItemIdSetup(items[i]).c_str(), f);
        fputs("\r\n", f);
    }
    fclose(f);
    return true;
}

/* Extract ItemIDs that Zond/TunnelServer reported as failing (AddItems error,
 * quarantine, 0xC0040007) from the server log in the same directory. */
static void CollectProblemItemIds(const std::string& logPath,
                                  std::vector<std::string>& ids)
{
    FILE* f = fopen(logPath.c_str(), "rb");
    if (f == NULL) { return; }
    char line[8192];
    while (fgets(line, sizeof(line), f) != NULL)
    {
        std::string s(line);
        size_t pos = std::string::npos;
        std::string value;
        /* AddItems item failed: ... itemId='...' */
        pos = s.find("AddItems item failed");
        if (pos != std::string::npos)
        {
            size_t q1 = s.find("itemId='", pos);
            if (q1 != std::string::npos)
            {
                q1 += 8;
                size_t q2 = s.find('\'', q1);
                if (q2 != std::string::npos) { value = s.substr(q1, q2 - q1); }
            }
        }
        if (value.empty())
        {
            /* Item quarantined after N failures for M ms: <itemid> */
            pos = s.find("Item quarantined");
            if (pos != std::string::npos)
            {
                size_t colon = s.find(": ", pos);
                if (colon != std::string::npos)
                {
                    value = s.substr(colon + 2);
                }
            }
        }
        if (value.empty())
        {
            /* AddItems failure[n]: hr=0x... itemId='...' ... */
            pos = s.find("AddItems failure[");
            if (pos != std::string::npos)
            {
                size_t q1 = s.find("itemId='", pos);
                if (q1 != std::string::npos)
                {
                    q1 += 8;
                    size_t q2 = s.find('\'', q1);
                    if (q2 != std::string::npos) { value = s.substr(q1, q2 - q1); }
                }
            }
        }
        if (!value.empty())
        {
            AddUniqueItem(ids, value);
        }
    }
    fclose(f);
}

/* Write the exclusion/filter block into server.ini without clobbering
 * existing user lists.  Returns counts via out parameters. */
static bool WriteExclusionConfig(std::string& err,
                                 unsigned int& branchCount,
                                 unsigned int& itemCount,
                                 unsigned int& patternCount,
                                 unsigned int& fileCount,
                                 std::string& excludeFilePath)
{
    std::string dir(g_srvIni);
    size_t slash = dir.find_last_of("\\/");
    dir = (slash == std::string::npos) ? std::string(".") : dir.substr(0, slash);
    excludeFilePath = dir + "\\exclude_items.txt";
    std::string logPath = dir + "\\TunnelServer.log";

    /* Known problem ItemIDs from this run's log (deduplicated). */
    std::vector<std::string> discovered;
    CollectProblemItemIds(logPath, discovered);

    /* Existing exclude_items.txt manual entries + discovered; never drop
     * manual lines, only append new unique ItemIDs. */
    std::vector<std::string> fileItems;
    LoadExcludeFileLines(excludeFilePath, fileItems);
    for (size_t i = 0; i < discovered.size(); ++i)
    {
        AddUniqueItem(fileItems, discovered[i]);
    }
    if (!fileItems.empty() || !discovered.empty() ||
        GetFileAttributesA(excludeFilePath.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        if (!SaveExcludeFileLines(excludeFilePath, fileItems, err))
        {
            return false;
        }
    }

    std::string branches = ReadIniStr(g_srvIni, "Server", "BrowseExcludeBranches", "");
    if (Trim(branches).empty())
    {
        branches = DefaultExcludeBranchesUtf8();
    }
    std::string items = ReadIniStr(g_srvIni, "Server", "ExcludeItems", "");
    if (Trim(items).empty() && !discovered.empty())
    {
        std::string joined;
        for (size_t i = 0; i < discovered.size(); ++i)
        {
            if (!joined.empty()) { joined += ";"; }
            joined += discovered[i];
        }
        items = joined;
    }
    std::string patterns = ReadIniStr(g_srvIni, "Server", "ExcludeItemPatterns", "");
    std::string itemsFile = ReadIniStr(g_srvIni, "Server", "ExcludeItemsFile", "");
    if (Trim(itemsFile).empty())
    {
        itemsFile = "exclude_items.txt";
    }

    BOOL ok = TRUE;
    ok = WritePrivateProfileStringA("Server", "BrowseExcludeBranches", branches.c_str(), g_srvIni) && ok;
    ok = WritePrivateProfileStringA("Server", "ExcludeItems", items.c_str(), g_srvIni) && ok;
    ok = WritePrivateProfileStringA("Server", "ExcludeItemPatterns", patterns.c_str(), g_srvIni) && ok;
    ok = WritePrivateProfileStringA("Server", "ExcludeItemsFile", itemsFile.c_str(), g_srvIni) && ok;
    if (!ok)
    {
        err = "cannot write exclusion settings to server.ini";
        return false;
    }

    std::vector<std::string> bl, il, pl;
    SplitListSetup(branches, bl);
    SplitListSetup(items, il);
    SplitListSetup(patterns, pl);
    branchCount = (unsigned int)bl.size();
    itemCount = (unsigned int)il.size();
    patternCount = (unsigned int)pl.size();
    fileCount = (unsigned int)fileItems.size();
    return true;
}

static std::string WinErrorText(DWORD code)
{
    char* msg = NULL;
    DWORD n = FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        NULL, code, 0, (LPSTR)&msg, 0, NULL);
    char num[48];
    sprintf(num, " (код %lu)", (unsigned long)code);
    std::string result;
    if (n > 0 && msg != NULL)
    {
        result.assign(msg, n);
        while (!result.empty())
        {
            char c = result[result.size() - 1];
            if (c == '\r' || c == '\n' || c == ' ' || c == '.')
            {
                result.erase(result.size() - 1);
            }
            else
            {
                break;
            }
        }
        if (!result.empty() && result[result.size() - 1] != '.')
        {
            result += ".";
        }
        LocalFree(msg);
    }
    else
    {
        result = "Системная ошибка.";
    }
    return result + num;
}

static void CenterWindow(HWND hwnd)
{
    RECT r;
    RECT rd;
    GetWindowRect(hwnd, &r);
    GetWindowRect(GetDesktopWindow(), &rd);
    int w = r.right - r.left;
    int h = r.bottom - r.top;
    int x = rd.left + (rd.right - rd.left - w) / 2;
    int y = rd.top + (rd.bottom - rd.top - h) / 2;
    if (x < 0)
    {
        x = 0;
    }
    if (y < 0)
    {
        y = 0;
    }
    SetWindowPos(hwnd, NULL, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

static bool BeginBusy()
{
    return InterlockedCompareExchange(&g_busy, 1, 0) == 0;
}

static void EndBusy()
{
    InterlockedExchange(&g_busy, 0);
}

static void ShowMode(HWND dlg, bool serverMode)
{
    size_t i;
    for (i = 0; i < sizeof(kServerControlIds) / sizeof(kServerControlIds[0]); ++i)
    {
        ShowWindow(GetDlgItem(dlg, kServerControlIds[i]), serverMode ? SW_SHOW : SW_HIDE);
    }
    for (i = 0; i < sizeof(kClientControlIds) / sizeof(kClientControlIds[0]); ++i)
    {
        ShowWindow(GetDlgItem(dlg, kClientControlIds[i]), serverMode ? SW_HIDE : SW_SHOW);
    }
}

/* ===================================================================== */
/* Службы Windows                                                        */
/* ===================================================================== */

static std::string ServiceExePath(const char* exeName)
{
    return std::string(g_appDir) + "\\" + exeName;
}

static bool InstallTunnelService(const char* exeName, const char* svcName,
                                 const char* displayName, std::string& msg)
{
    std::string exe = ServiceExePath(exeName);
    if (GetFileAttributesA(exe.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        msg = "Не найден файл: " + exe;
        return false;
    }

    std::string cmd = "\"" + exe + "\" --service";
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (scm == NULL)
    {
        msg = "OpenSCManager: " + WinErrorText(GetLastError());
        return false;
    }

    SC_HANDLE svc = CreateServiceA(
        scm, svcName, displayName, SERVICE_ALL_ACCESS,
        SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
        cmd.c_str(), NULL, NULL, NULL, NULL, NULL);
    if (svc == NULL)
    {
        DWORD e = GetLastError();
        CloseServiceHandle(scm);
        if (e == ERROR_SERVICE_EXISTS)
        {
            msg = "Служба уже установлена.";
        }
        else
        {
            msg = "CreateService: " + WinErrorText(e);
        }
        return false;
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    msg = "Служба установлена (тип запуска: автоматически).";
    return true;
}

static bool UninstallTunnelService(const char* svcName, std::string& msg)
{
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm == NULL)
    {
        msg = "OpenSCManager: " + WinErrorText(GetLastError());
        return false;
    }

    SC_HANDLE svc = OpenServiceA(scm, svcName, DELETE | SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (svc == NULL)
    {
        DWORD e = GetLastError();
        CloseServiceHandle(scm);
        if (e == ERROR_SERVICE_DOES_NOT_EXIST)
        {
            msg = "Служба не установлена.";
        }
        else
        {
            msg = "OpenService: " + WinErrorText(e);
        }
        return false;
    }

    SERVICE_STATUS st;
    ZeroMemory(&st, sizeof(st));
    if (ControlService(svc, SERVICE_CONTROL_STOP, &st))
    {
        int waited = 0;
        while (waited < 5000)
        {
            SERVICE_STATUS q;
            ZeroMemory(&q, sizeof(q));
            if (!QueryServiceStatus(svc, &q))
            {
                break;
            }
            if (q.dwCurrentState == SERVICE_STOPPED)
            {
                break;
            }
            Sleep(200);
            waited += 200;
        }
    }

    BOOL ok = DeleteService(svc);
    DWORD e = GetLastError();
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);

    if (!ok)
    {
        if (e == ERROR_SERVICE_MARKED_FOR_DELETE)
        {
            msg = "Служба уже помечена для удаления.";
            return true;
        }
        msg = "DeleteService: " + WinErrorText(e);
        return false;
    }
    msg = "Служба удалена.";
    return true;
}

static bool StartTunnelService(const char* svcName, std::string& msg)
{
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm == NULL)
    {
        msg = "OpenSCManager: " + WinErrorText(GetLastError());
        return false;
    }

    SC_HANDLE svc = OpenServiceA(scm, svcName, SERVICE_START | SERVICE_QUERY_STATUS);
    if (svc == NULL)
    {
        DWORD e = GetLastError();
        CloseServiceHandle(scm);
        if (e == ERROR_SERVICE_DOES_NOT_EXIST)
        {
            msg = "Служба не установлена.";
        }
        else
        {
            msg = "OpenService: " + WinErrorText(e);
        }
        return false;
    }

    if (!StartServiceA(svc, 0, NULL))
    {
        DWORD e = GetLastError();
        if (e == ERROR_SERVICE_ALREADY_RUNNING)
        {
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            msg = "Служба уже запущена.";
            return true;
        }
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        if (e == ERROR_SERVICE_DISABLED)
        {
            msg = "Служба отключена (тип запуска disabled).";
        }
        else
        {
            msg = "StartService: " + WinErrorText(e);
        }
        return false;
    }

    int waited = 0;
    while (waited < 6000)
    {
        SERVICE_STATUS st;
        ZeroMemory(&st, sizeof(st));
        if (QueryServiceStatus(svc, &st))
        {
            if (st.dwCurrentState == SERVICE_RUNNING)
            {
                CloseServiceHandle(svc);
                CloseServiceHandle(scm);
                msg = "Служба запущена.";
                return true;
            }
            if (st.dwCurrentState == SERVICE_STOPPED)
            {
                CloseServiceHandle(svc);
                CloseServiceHandle(scm);
                msg = "Служба остановилась во время запуска.";
                return false;
            }
        }
        Sleep(200);
        waited += 200;
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    msg = "Служба запускается (состояние RUNNING не дождались).";
    return true;
}

static bool StopTunnelService(const char* svcName, std::string& msg)
{
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm == NULL)
    {
        msg = "OpenSCManager: " + WinErrorText(GetLastError());
        return false;
    }

    SC_HANDLE svc = OpenServiceA(scm, svcName, SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (svc == NULL)
    {
        DWORD e = GetLastError();
        CloseServiceHandle(scm);
        if (e == ERROR_SERVICE_DOES_NOT_EXIST)
        {
            msg = "Служба не установлена.";
        }
        else
        {
            msg = "OpenService: " + WinErrorText(e);
        }
        return false;
    }

    SERVICE_STATUS st;
    ZeroMemory(&st, sizeof(st));
    if (!ControlService(svc, SERVICE_CONTROL_STOP, &st))
    {
        DWORD e = GetLastError();
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        if (e == ERROR_SERVICE_NOT_ACTIVE)
        {
            msg = "Служба уже остановлена.";
            return true;
        }
        msg = "ControlService: " + WinErrorText(e);
        return false;
    }

    int waited = 0;
    while (waited < 6000)
    {
        SERVICE_STATUS q;
        ZeroMemory(&q, sizeof(q));
        if (QueryServiceStatus(svc, &q))
        {
            if (q.dwCurrentState == SERVICE_STOPPED)
            {
                break;
            }
        }
        Sleep(200);
        waited += 200;
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    msg = "Служба остановлена.";
    return true;
}

static std::string QueryServiceStateText(const char* svcName)
{
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm == NULL)
    {
        return std::string("SCM недоступен");
    }
    SC_HANDLE svc = OpenServiceA(scm, svcName, SERVICE_QUERY_STATUS);
    if (svc == NULL)
    {
        CloseServiceHandle(scm);
        return std::string("не установлена");
    }

    std::string res = "неизвестно";
    SERVICE_STATUS st;
    ZeroMemory(&st, sizeof(st));
    if (QueryServiceStatus(svc, &st))
    {
        switch (st.dwCurrentState)
        {
        case SERVICE_RUNNING:
            res = "работает";
            break;
        case SERVICE_STOPPED:
            res = "остановлена";
            break;
        case SERVICE_START_PENDING:
            res = "запускается";
            break;
        case SERVICE_STOP_PENDING:
            res = "останавливается";
            break;
        case SERVICE_PAUSED:
            res = "приостановлена";
            break;
        default:
            break;
        }
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return res;
}

static void RefreshServiceSummary()
{
    std::string srv = QueryServiceStateText(SRV_SERVICE_NAME);
    std::string cli = QueryServiceStateText(CLI_SERVICE_NAME);
    SetStatusText("Служба TunnelServer: %s | TunnelClient: %s", srv.c_str(), cli.c_str());
}

/* ===================================================================== */
/* Запуск внешних исполняемых файлов (COM-регистрация клиента)           */
/* ===================================================================== */

static bool RunExeWithArgs(const std::string& exePath, const std::string& args,
                           DWORD& exitCode, std::string& msg)
{
    if (GetFileAttributesA(exePath.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        msg = "Не найден файл: " + exePath;
        return false;
    }

    std::string cmd = "\"" + exePath + "\" " + args;
    std::vector<char> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);

    STARTUPINFOA si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));

    BOOL ok = CreateProcessA(
        exePath.c_str(), &cmdBuf[0], NULL, NULL, FALSE, CREATE_NO_WINDOW,
        NULL, g_appDir, &si, &pi);
    if (!ok)
    {
        msg = "CreateProcess: " + WinErrorText(GetLastError());
        return false;
    }

    DWORD w = WaitForSingleObject(pi.hProcess, 20000);
    if (w == WAIT_TIMEOUT)
    {
        TerminateProcess(pi.hProcess, 1);
    }
    exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (w == WAIT_TIMEOUT)
    {
        msg = "Превышено время ожидания запуска " + exePath;
        return false;
    }
    return true;
}

/* ===================================================================== */
/* Преобразование строк ANSI <-> Unicode                                */
/* ===================================================================== */

static std::wstring AnsiToWide(const std::string& s)
{
    std::wstring w;
    if (s.empty())
    {
        return w;
    }
    int n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), NULL, 0);
    if (n <= 0)
    {
        return w;
    }
    w.resize((size_t)n);
    MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

static std::string WideToAnsi(const wchar_t* w)
{
    if (w == NULL || *w == 0)
    {
        return std::string();
    }
    int n = WideCharToMultiByte(CP_ACP, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 1)
    {
        return std::string();
    }
    std::string out((size_t)(n - 1), '\0');
    WideCharToMultiByte(CP_ACP, 0, w, -1, &out[0], n, NULL, NULL);
    return out;
}

/* ===================================================================== */
/* Поиск OPC DA серверов                                                 */
/* ===================================================================== */

static bool ContainsOpc(const char* text)
{
    size_t len = strlen(text);
    size_t i;
    for (i = 0; i + 2 < len; ++i)
    {
        if (toupper((unsigned char)text[i]) == 'O' &&
            toupper((unsigned char)text[i + 1]) == 'P' &&
            toupper((unsigned char)text[i + 2]) == 'C')
        {
            return true;
        }
    }
    return false;
}

static bool EnumerateViaOpcEnum(std::vector<std::string>& out, std::string& err)
{
    IOPCServerList* list = NULL;
    HRESULT hr = CoCreateInstance(
        kClsidOpcServerList, NULL, CLSCTX_SERVER, IID_IOPCServerList, (void**)&list);
    if (FAILED(hr) || list == NULL)
    {
        char buf[128];
        sprintf(buf, "OPCEnum недоступен (HRESULT 0x%08lX).", (unsigned long)hr);
        err = buf;
        return false;
    }

    CATID catid = kCatidOpcDaServer20;
    IEnumGUID* enumer = NULL;
    hr = list->EnumClassesOfCategories(1, &catid, 0, NULL, &enumer);
    if (FAILED(hr) || enumer == NULL)
    {
        char buf[128];
        sprintf(buf, "EnumClassesOfCategories: HRESULT 0x%08lX.", (unsigned long)hr);
        err = buf;
        list->Release();
        return false;
    }

    GUID guid;
    ULONG fetched = 0;
    while (enumer->Next(1, &guid, &fetched) == S_OK && fetched == 1)
    {
        LPOLESTR progId = NULL;
        LPOLESTR userType = NULL;
        if (SUCCEEDED(list->GetClassDetails(guid, &progId, &userType)))
        {
            std::string p = WideToAnsi(progId);
            std::string u = WideToAnsi(userType);
            if (!p.empty() && p != "OPC.TunnelClient")
            {
                out.push_back(p + "\t" + u);
            }
        }
        if (progId != NULL)
        {
            CoTaskMemFree(progId);
        }
        if (userType != NULL)
        {
            CoTaskMemFree(userType);
        }
    }

    enumer->Release();
    list->Release();
    return true;
}

static void EnumerateViaRegistry(std::vector<std::string>& out)
{
    HKEY hkRoot = NULL;
    if (RegOpenKeyExA(HKEY_CLASSES_ROOT, "", 0, KEY_READ, &hkRoot) != ERROR_SUCCESS)
    {
        return;
    }

    char name[512];
    for (DWORD idx = 0;; ++idx)
    {
        DWORD nameLen = sizeof(name) - 1;
        LONG r = RegEnumKeyExA(hkRoot, idx, name, &nameLen, NULL, NULL, NULL, NULL);
        if (r != ERROR_SUCCESS)
        {
            break;
        }
        name[sizeof(name) - 1] = 0;
        if (!ContainsOpc(name) || strcmp(name, "OPC.TunnelClient") == 0)
        {
            continue;
        }

        HKEY hkProg = NULL;
        if (RegOpenKeyExA(HKEY_CLASSES_ROOT, name, 0, KEY_READ, &hkProg) != ERROR_SUCCESS)
        {
            continue;
        }

        char clsid[128];
        DWORD clsidSize = sizeof(clsid) - 1;
        DWORD type = 0;
        clsid[0] = 0;
        LSTATUS qr = RegQueryValueExA(hkProg, "CLSID", NULL, &type, (BYTE*)clsid, &clsidSize);
        if (qr == ERROR_SUCCESS && type == REG_SZ && clsid[0] != 0)
        {
            clsid[sizeof(clsid) - 1] = 0;
            std::string clsPath = std::string("CLSID\\") + clsid;
            HKEY hkCls = NULL;
            if (RegOpenKeyExA(HKEY_CLASSES_ROOT, clsPath.c_str(), 0, KEY_READ, &hkCls) == ERROR_SUCCESS)
            {
                RegCloseKey(hkCls);
                char friendly[256];
                DWORD fSize = sizeof(friendly) - 1;
                DWORD fType = 0;
                friendly[0] = 0;
                if (RegQueryValueExA(hkProg, NULL, NULL, &fType, (BYTE*)friendly, &fSize) != ERROR_SUCCESS ||
                    fType != REG_SZ)
                {
                    friendly[0] = 0;
                }
                friendly[sizeof(friendly) - 1] = 0;
                out.push_back(std::string(name) + "\t" + friendly);
            }
        }
        RegCloseKey(hkProg);
    }

    RegCloseKey(hkRoot);
}

static bool EnumerateOpcServers(std::vector<std::string>& out, std::string& err)
{
    out.clear();
    std::string enumErr;
    bool enumOk = EnumerateViaOpcEnum(out, enumErr);
    if (out.empty())
    {
        EnumerateViaRegistry(out);
    }

    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());

    if (out.empty())
    {
        if (enumOk)
        {
            err = "OPC-серверы не найдены (OPCEnum вернул пустой список, реестр тоже пуст).";
        }
        else
        {
            err = enumErr + " Поиск по реестру не дал результатов.";
        }
        return false;
    }
    return true;
}

/* ===================================================================== */
/* Проверка подключения к OPC DA серверу (COM)                           */
/* ===================================================================== */

static bool TestOpcConnection(const std::string& progId, std::string& result)
{
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    bool uninit = SUCCEEDED(hr);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE)
    {
        char b[96];
        sprintf(b, "CoInitializeEx: HRESULT 0x%08lX", (unsigned long)hr);
        result = b;
        return false;
    }

    CLSID clsid;
    std::wstring wprog = AnsiToWide(progId);
    hr = CLSIDFromProgID(wprog.c_str(), &clsid);
    if (FAILED(hr))
    {
        char b[256];
        sprintf(b, "CLSIDFromProgID(\"%s\"): HRESULT 0x%08lX. ProgID не найден в реестре.",
                progId.c_str(), (unsigned long)hr);
        result = b;
        if (uninit)
        {
            CoUninitialize();
        }
        return false;
    }

    IOPCServer* server = NULL;
    hr = CoCreateInstance(clsid, NULL, CLSCTX_SERVER, IID_IOPCServer, (void**)&server);
    if (FAILED(hr) || server == NULL)
    {
        char b[256];
        sprintf(b, "CoCreateInstance: HRESULT 0x%08lX. Проверьте, что OPC-сервер \"%s\" зарегистрирован и запускается.",
                (unsigned long)hr, progId.c_str());
        result = b;
        if (uninit)
        {
            CoUninitialize();
        }
        return false;
    }

    OPCSERVERSTATUS* status = NULL;
    hr = server->GetStatus(&status);
    if (FAILED(hr) || status == NULL)
    {
        char b[160];
        sprintf(b, "IOPCServer::GetStatus: HRESULT 0x%08lX", (unsigned long)hr);
        result = b;
        server->Release();
        if (uninit)
        {
            CoUninitialize();
        }
        return false;
    }

    std::string vendor = WideToAnsi(status->szVendorInfo);
    const char* stateText = "неизвестно";
    switch (status->dwServerState)
    {
    case kOpcStatusRunning:
        stateText = "запущен";
        break;
    case kOpcStatusFailed:
        stateText = "отказ";
        break;
    case kOpcStatusNoConfig:
        stateText = "нет конфигурации";
        break;
    case kOpcStatusSuspended:
        stateText = "приостановлен";
        break;
    case kOpcStatusConnected:
        stateText = "подключён";
        break;
    case kOpcStatusDisconnected:
        stateText = "отключён";
        break;
    default:
        break;
    }

    char b[512];
    _snprintf(b, sizeof(b) - 1,
              "Подключение успешно.\r\nProgID: %s\r\nVendor: %s\r\nСостояние: %s (%lu)",
              progId.c_str(),
              vendor.empty() ? "(нет данных)" : vendor.c_str(),
              stateText, (unsigned long)status->dwServerState);
    b[sizeof(b) - 1] = 0;
    result = b;

    CoTaskMemFree(status);
    server->Release();
    if (uninit)
    {
        CoUninitialize();
    }
    return true;
}

/* ===================================================================== */
/* TCP: проверка подключения и просмотр тегов через TunnelServer         */
/* ===================================================================== */

static bool ConnectTcp(const std::string& ip, int port, SOCKET& outSocket,
                       std::string& err, int timeoutMs, const char* role)
{
    outSocket = INVALID_SOCKET;
    LogMessage("TCP connect attempt: %s:%d timeout=%d ms (role=%s)",
               ip.c_str(), port, timeoutMs, role);
    LogFlush();
    if (port < 1 || port > 65535)
    {
        err = "Некорректный порт.";
        LogMessage("TCP connect rejected: invalid port %d", port);
        LogFlush();
        return false;
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
    {
        int socketError = WSAGetLastError();
        err = "socket() failed.";
        LogMessage("socket() failed: WSA error=%d", socketError);
        LogFlush();
        return false;
    }

    sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = inet_addr(ip.c_str());
    if (addr.sin_addr.s_addr == INADDR_NONE)
    {
        struct hostent* he = gethostbyname(ip.c_str());
        if (he == NULL || he->h_addr_list == NULL || he->h_addr_list[0] == NULL)
        {
            err = "Не удалось разрешить имя: " + ip;
            LogMessage("Cannot resolve host '%s'", ip.c_str());
            CloseSetupSocket(s, "resolve failed");
            return false;
        }
        memcpy(&addr.sin_addr, he->h_addr_list[0], (size_t)he->h_length);
    }

    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);
    int rc = connect(s, (sockaddr*)&addr, sizeof(addr));
    if (rc == SOCKET_ERROR)
    {
        int we = WSAGetLastError();
        if (we != WSAEWOULDBLOCK && we != WSAEINPROGRESS && we != WSAEALREADY)
        {
            char b[96];
            sprintf(b, "Ошибка connect (WSA %d).", we);
            err = b;
            LogMessage("connect() to %s:%d failed: WSA error=%d", ip.c_str(), port, we);
            CloseSetupSocket(s, "connect failed");
            return false;
        }

        fd_set wfds;
        fd_set efds;
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(s, &wfds);
        FD_SET(s, &efds);
        timeval tv;
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
        int sel = select(0, NULL, &wfds, &efds, &tv);
        if (sel <= 0)
        {
            err = "Таймаут подключения.";
            LogMessage("connect() to %s:%d timed out or select failed after %d ms (select=%d, WSA error=%d)",
                       ip.c_str(), port, timeoutMs, sel, sel < 0 ? WSAGetLastError() : 0);
            CloseSetupSocket(s, "connect timeout");
            return false;
        }
        int soErr = 0;
        int soLen = sizeof(soErr);
        getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&soErr, &soLen);
        if (soErr != 0)
        {
            char b[96];
            sprintf(b, "Ошибка подключения (WSA %d).", soErr);
            err = b;
            LogMessage("connect() to %s:%d failed: SO_ERROR=%d", ip.c_str(), port, soErr);
            CloseSetupSocket(s, "connect SO_ERROR");
            return false;
        }
    }
    nonBlocking = 0;
    ioctlsocket(s, FIONBIO, &nonBlocking);

    DWORD sndTimeout = 5000;
    DWORD rcvTimeout = 8000;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&sndTimeout, sizeof(sndTimeout));
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcvTimeout, sizeof(rcvTimeout));

    LogMessage("TCP connected: %s:%d (role=%s, send timeout=%lu ms, recv timeout=%lu ms)",
               ip.c_str(), port, role,
               (unsigned long)sndTimeout, (unsigned long)rcvTimeout);
    LogFlush();
    outSocket = s;
    return true;
}

static bool TestTcpConnection(const std::string& ip, int port, std::string& result)
{
    SOCKET s = INVALID_SOCKET;
    std::string err;
    if (!ConnectTcp(ip, port, s, err, 3000, "probe"))
    {
        result = err;
        LogMessage("Test TCP failed (role=probe): %s", result.c_str());
        LogFlush();
        return false;
    }

    TunnelBytes empty;
    if (!TunnelSendFrame(s, MSG_HEARTBEAT, empty, NULL))
    {
        int sendError = WSAGetLastError();
        result = "TCP-соединение установлено, но отправка heartbeat не удалась.";
        LogMessage("Test TCP heartbeat send failed (role=probe): WSA error=%d", sendError);
        CloseSetupSocket(s, "test heartbeat failed (role=probe)");
        LogFlush();
        return false;
    }
    LogMessage("Test TCP heartbeat sent; closing short-lived probe connection (role=probe)");
    CloseSetupSocket(s, "test complete (role=probe)");

    char b[256];
    sprintf(b, "TCP-подключение к %s:%d установлено, heartbeat отправлен.", ip.c_str(), port);
    result = b;
    LogMessage("Test TCP succeeded: %s:%d (role=probe)", ip.c_str(), port);
    LogFlush();
    return true;
}

static bool BrowseTags(const std::string& ip, int port,
                       std::vector<std::string>& tags, std::string& result)
{
    tags.clear();
    SOCKET s = INVALID_SOCKET;
    std::string err;
    LogMessage("BrowseTags start: server=%s:%d timeout=%lu ms (role=browse)",
               ip.c_str(), port, (unsigned long)kBROWSE_RESPONSE_TIMEOUT_MS);
    LogFlush();
    if (!ConnectTcp(ip, port, s, err, 3000, "browse"))
    {
        result = err;
        LogMessage("BrowseTags connect failed (role=browse): %s", result.c_str());
        LogFlush();
        return false;
    }

    TunnelBytes empty;
    LogMessage("Sending MSG_BROWSE_REQ to %s:%d (payload=0 bytes, role=browse)",
               ip.c_str(), port);
    LogFlush();
    if (!TunnelSendFrame(s, MSG_BROWSE_REQ, empty, NULL))
    {
        int sendError = WSAGetLastError();
        result = "Не удалось отправить запрос MSG_BROWSE_REQ.";
        LogMessage("Failed to send MSG_BROWSE_REQ (role=browse): WSA error=%d", sendError);
        CloseSetupSocket(s, "browse send failure (role=browse)");
        LogFlush();
        return false;
    }
    LogMessage("MSG_BROWSE_REQ sent; waiting up to %lu ms for MSG_BROWSE_RESP (role=browse)",
               (unsigned long)kBROWSE_RESPONSE_TIMEOUT_MS);
    LogFlush();

    bool got = false;
    DWORD start = GetTickCount();
    while ((GetTickCount() - start) < kBROWSE_RESPONSE_TIMEOUT_MS)
    {
        int ready = TunnelSocketReadable(s, 1000);
        if (ready < 0)
        {
            int selectError = WSAGetLastError();
            result = "Ошибка сокета при ожидании ответа сервера.";
            LogMessage("Browse select failed: WSA error=%d elapsed=%lu ms",
                       selectError, (unsigned long)(GetTickCount() - start));
            break;
        }
        if (ready == 0)
        {
            continue;
        }
        unsigned char msgType = 0;
        TunnelBytes payload;
        if (!TunnelRecvFrame(s, &msgType, &payload, NULL))
        {
            int recvError = WSAGetLastError();
            result = "Соединение закрыто или ошибка приёма кадра.";
            LogMessage("Browse recv frame failed: WSA error=%d elapsed=%lu ms",
                       recvError, (unsigned long)(GetTickCount() - start));
            break;
        }
        LogMessage("Browse recv frame: type=%u payload=%lu bytes elapsed=%lu ms",
                   (unsigned int)msgType, (unsigned long)payload.size(),
                   (unsigned long)(GetTickCount() - start));
        if (msgType == MSG_HEARTBEAT)
        {
            continue;
        }
        if (msgType == MSG_BROWSE_RESP)
        {
            if (!TunnelDecodeStringList(payload, tags))
            {
                result = "Некорректный формат MSG_BROWSE_RESP.";
                LogMessage("Malformed MSG_BROWSE_RESP (payload=%lu bytes)",
                           (unsigned long)payload.size());
                break;
            }
            got = true;
            LogMessage("Decoded MSG_BROWSE_RESP: %lu tags elapsed=%lu ms",
                       (unsigned long)tags.size(),
                       (unsigned long)(GetTickCount() - start));
            break;
        }
        LogMessage("Browse ignoring unexpected frame type=%u payload=%lu bytes",
                   (unsigned int)msgType, (unsigned long)payload.size());
    }
    DWORD elapsed = GetTickCount() - start;
    if (!got && result.empty())
    {
        result = "Таймаут ожидания MSG_BROWSE_RESP.";
        LogMessage("Browse timeout: no MSG_BROWSE_RESP after %lu ms (limit=%lu ms, role=browse)",
                   (unsigned long)elapsed, (unsigned long)kBROWSE_RESPONSE_TIMEOUT_MS);
    }
    LogMessage("BrowseTags finished: success=%s tags=%lu elapsed=%lu ms (role=browse)",
               got ? "yes" : "no", (unsigned long)tags.size(), (unsigned long)elapsed);
    LogFlush();
    CloseSetupSocket(s, "browse finished (role=browse)");

    if (!got)
    {
        return false;
    }

    char b[128];
    sprintf(b, "Получено тегов: %d", (int)tags.size());
    result = b;
    LogMessage("BrowseTags result: %s", result.c_str());
    LogFlush();
    return true;
}

/* ===================================================================== */
/* Рабочие потоки                                                        */
/* ===================================================================== */

static DWORD WINAPI EnumThreadProc(LPVOID param)
{
    WorkerCtx* ctx = (WorkerCtx*)param;
    TaskResult* r = new TaskResult;
    r->kind = 1;
    r->ok = false;

    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    bool uninit = SUCCEEDED(hr);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE)
    {
        char b[96];
        sprintf(b, "CoInitializeEx: HRESULT 0x%08lX", (unsigned long)hr);
        r->message = b;
    }
    else
    {
        std::string err;
        if (EnumerateOpcServers(r->items, err))
        {
            r->ok = true;
            char b[128];
            sprintf(b, "Найдено OPC-серверов: %d", (int)r->items.size());
            r->message = b;
        }
        else
        {
            r->message = err;
        }
    }
    if (uninit)
    {
        CoUninitialize();
    }

    PostMessageA(ctx->dlg, WM_APP_ENUM, 0, (LPARAM)r);
    delete ctx;
    return 0;
}

static DWORD WINAPI TestServerThreadProc(LPVOID param)
{
    WorkerCtx* ctx = (WorkerCtx*)param;
    TaskResult* r = new TaskResult;
    r->kind = 3;
    r->ok = TestOpcConnection(ctx->a, r->message);
    PostMessageA(ctx->dlg, WM_APP_TEST, 0, (LPARAM)r);
    delete ctx;
    return 0;
}

static DWORD WINAPI TestClientThreadProc(LPVOID param)
{
    WorkerCtx* ctx = (WorkerCtx*)param;
    TaskResult* r = new TaskResult;
    r->kind = 3;
    r->ok = TestTcpConnection(ctx->a, ctx->port, r->message);
    PostMessageA(ctx->dlg, WM_APP_TEST, 0, (LPARAM)r);
    delete ctx;
    return 0;
}

static DWORD WINAPI BrowseThreadProc(LPVOID param)
{
    WorkerCtx* ctx = (WorkerCtx*)param;
    TaskResult* r = new TaskResult;
    r->kind = 2;
    r->ok = BrowseTags(ctx->a, ctx->port, r->items, r->message);
    PostMessageA(ctx->dlg, WM_APP_BROWSE, 0, (LPARAM)r);
    delete ctx;
    return 0;
}

static bool StartWorker(LPTHREAD_START_ROUTINE proc, WorkerCtx* ctx)
{
    DWORD tid = 0;
    HANDLE th = CreateThread(NULL, 0, proc, ctx, 0, &tid);
    if (th == NULL)
    {
        return false;
    }
    CloseHandle(th);
    return true;
}

/* ===================================================================== */
/* Конфигурация (server.ini / client.ini)                                */
/* ===================================================================== */

static void InitLogLevelCombo(HWND dlg, int id)
{
    HWND c = GetDlgItem(dlg, id);
    SendMessageA(c, CB_ADDSTRING, 0, (LPARAM)"0 - ERROR");
    SendMessageA(c, CB_ADDSTRING, 0, (LPARAM)"1 - WARN");
    SendMessageA(c, CB_ADDSTRING, 0, (LPARAM)"2 - INFO");
    SendMessageA(c, CB_ADDSTRING, 0, (LPARAM)"3 - DEBUG");
    SendMessageA(c, CB_SETCURSEL, 2, 0);
}

static void SetLogLevelCombo(HWND dlg, int id, int level)
{
    if (level < 0)
    {
        level = 0;
    }
    if (level > 3)
    {
        level = 3;
    }
    SendDlgItemMessageA(dlg, id, CB_SETCURSEL, (WPARAM)level, 0);
}

static int GetLogLevelCombo(HWND dlg, int id)
{
    int sel = (int)SendDlgItemMessageA(dlg, id, CB_GETCURSEL, 0, 0);
    if (sel < 0 || sel > 3)
    {
        return 2;
    }
    return sel;
}

static void LoadServerConfig(HWND dlg)
{
    int port = ReadIniInt(g_srvIni, "Server", "Port", 9000);
    std::string progId = ReadIniStr(g_srvIni, "Server", "OpcProgId", "OPC.SomeServer.1");
    int updateRate = ReadIniInt(g_srvIni, "Server", "UpdateRate", 1000);
    std::string deadband = ReadIniStr(g_srvIni, "Server", "Deadband", "0.0");
    int logLevel = ReadIniInt(g_srvIni, "Server", "LogLevel", 2);

    char num[32];
    sprintf(num, "%d", port);
    SetDlgItemTextA(dlg, IDC_SRV_PORT, num);
    SetDlgItemTextA(dlg, IDC_SRV_PROGID, progId.c_str());
    sprintf(num, "%d", updateRate);
    SetDlgItemTextA(dlg, IDC_SRV_UPDATERATE, num);
    SetDlgItemTextA(dlg, IDC_SRV_DEADBAND, deadband.c_str());
    SetLogLevelCombo(dlg, IDC_SRV_LOGLEVEL, logLevel);
    SetDlgItemTextA(dlg, IDC_SRV_INIPATH, g_srvIni);
}

static bool SaveServerConfig(HWND dlg, std::string& msg)
{
    int port = GetIntA(dlg, IDC_SRV_PORT, 9000);
    if (port < 1 || port > 65535)
    {
        msg = "Порт должен быть в диапазоне 1..65535.";
        return false;
    }
    std::string progId = Trim(GetTextA(dlg, IDC_SRV_PROGID));
    if (progId.empty())
    {
        msg = "Укажите OPC ProgID.";
        return false;
    }
    int updateRate = GetIntA(dlg, IDC_SRV_UPDATERATE, 1000);
    if (updateRate < 1)
    {
        msg = "UpdateRate должен быть >= 1 мс.";
        return false;
    }
    std::string deadbandText = Trim(GetTextA(dlg, IDC_SRV_DEADBAND));
    char* endp = NULL;
    double deadband = strtod(deadbandText.empty() ? "0" : deadbandText.c_str(), &endp);
    if (!deadbandText.empty() && (endp == deadbandText.c_str() || *endp != 0))
    {
        msg = "Deadband должен быть числом (0..100).";
        return false;
    }
    if (deadband < 0.0 || deadband > 100.0)
    {
        msg = "Deadband должен быть в диапазоне 0..100 %.";
        return false;
    }
    int logLevel = GetLogLevelCombo(dlg, IDC_SRV_LOGLEVEL);

    char num[64];
    BOOL ok = TRUE;
    sprintf(num, "%d", port);
    ok = WritePrivateProfileStringA("Server", "Port", num, g_srvIni) && ok;
    sprintf(num, "%d", updateRate);
    ok = WritePrivateProfileStringA("Server", "UpdateRate", num, g_srvIni) && ok;
    sprintf(num, "%.4f", deadband);
    ok = WritePrivateProfileStringA("Server", "Deadband", num, g_srvIni) && ok;
    sprintf(num, "%d", logLevel);
    ok = WritePrivateProfileStringA("Server", "LogLevel", num, g_srvIni) && ok;
    ok = WritePrivateProfileStringA("Server", "OpcProgId", progId.c_str(), g_srvIni) && ok;
    if (!ok)
    {
        msg = std::string("Не удалось записать ") + g_srvIni;
        return false;
    }

    std::string exErr;
    unsigned int branchCount = 0, itemCount = 0, patternCount = 0, fileCount = 0;
    std::string excludeFilePath;
    if (!WriteExclusionConfig(exErr, branchCount, itemCount,
                              patternCount, fileCount, excludeFilePath))
    {
        msg = std::string("server.ini сохранён, но: ") + exErr;
        return false;
    }

    char summary[1024];
    _snprintf(summary, sizeof(summary) - 1,
              "Записано: %s\r\n"
              "Исключения: веток=%u, ExcludeItems=%u, шаблонов=%u\r\n"
              "Файл исключений: %s (тегов=%u)",
              g_srvIni, branchCount, itemCount, patternCount,
              excludeFilePath.c_str(), fileCount);
    summary[sizeof(summary) - 1] = 0;
    msg = summary;
    return true;
}

static void LoadClientConfig(HWND dlg)
{
    std::string ip = ReadIniStr(g_cliIni, "Client", "ServerIp", "127.0.0.1");
    int port = ReadIniInt(g_cliIni, "Client", "ServerPort", 9000);
    std::string progId = ReadIniStr(g_cliIni, "Client", "LocalProgId", "OPC.TunnelClient");
    int reconnect = ReadIniInt(g_cliIni, "Client", "ReconnectIntervalMs", 3000);
    int logLevel = ReadIniInt(g_cliIni, "Client", "LogLevel", 2);

    char num[32];
    SetDlgItemTextA(dlg, IDC_CLI_IP, ip.c_str());
    sprintf(num, "%d", port);
    SetDlgItemTextA(dlg, IDC_CLI_PORT, num);
    SetDlgItemTextA(dlg, IDC_CLI_PROGID, progId.c_str());
    sprintf(num, "%d", reconnect);
    SetDlgItemTextA(dlg, IDC_CLI_RECONNECT, num);
    SetLogLevelCombo(dlg, IDC_CLI_LOGLEVEL, logLevel);
    SetDlgItemTextA(dlg, IDC_CLI_INIPATH, g_cliIni);
}

static bool SaveClientConfig(HWND dlg, std::string& msg)
{
    std::string ip = Trim(GetTextA(dlg, IDC_CLI_IP));
    if (ip.empty())
    {
        msg = "Укажите IP-адрес или имя сервера TunnelServer.";
        return false;
    }
    int port = GetIntA(dlg, IDC_CLI_PORT, 9000);
    if (port < 1 || port > 65535)
    {
        msg = "Порт должен быть в диапазоне 1..65535.";
        return false;
    }
    std::string progId = Trim(GetTextA(dlg, IDC_CLI_PROGID));
    if (progId.empty())
    {
        msg = "Укажите LocalProgId.";
        return false;
    }
    int reconnect = GetIntA(dlg, IDC_CLI_RECONNECT, 3000);
    if (reconnect < 100)
    {
        msg = "ReconnectIntervalMs должен быть >= 100 мс.";
        return false;
    }
    int logLevel = GetLogLevelCombo(dlg, IDC_CLI_LOGLEVEL);

    char num[64];
    BOOL ok = TRUE;
    ok = WritePrivateProfileStringA("Client", "ServerIp", ip.c_str(), g_cliIni) && ok;
    sprintf(num, "%d", port);
    ok = WritePrivateProfileStringA("Client", "ServerPort", num, g_cliIni) && ok;
    ok = WritePrivateProfileStringA("Client", "LocalProgId", progId.c_str(), g_cliIni) && ok;
    sprintf(num, "%d", reconnect);
    ok = WritePrivateProfileStringA("Client", "ReconnectIntervalMs", num, g_cliIni) && ok;
    sprintf(num, "%d", logLevel);
    ok = WritePrivateProfileStringA("Client", "LogLevel", num, g_cliIni) && ok;
    if (!ok)
    {
        msg = std::string("Не удалось записать ") + g_cliIni;
        return false;
    }
    msg = std::string("Сохранено: ") + g_cliIni;
    return true;
}

/* ===================================================================== */
/* Обработчики команд UI                                                 */
/* ===================================================================== */

static void StartServerEnum(HWND hwnd)
{
    if (!BeginBusy())
    {
        SetStatusText("Подождите, выполняется предыдущая операция...");
        return;
    }
    SetStatusText("Поиск OPC DA серверов на локальном компьютере...");
    WorkerCtx* ctx = new WorkerCtx;
    ctx->dlg = hwnd;
    ctx->port = 0;
    if (!StartWorker(EnumThreadProc, ctx))
    {
        delete ctx;
        EndBusy();
        SetStatusText("Не удалось создать поток поиска.");
    }
}

static void StartServerTest(HWND hwnd)
{
    std::string progId = Trim(GetTextA(hwnd, IDC_SRV_PROGID));
    if (progId.empty())
    {
        MessageBoxA(hwnd, "Укажите OPC ProgID (вручную или кнопкой «Найти OPC…»).",
                    "Проверка подключения", MB_OK | MB_ICONWARNING);
        return;
    }
    if (!BeginBusy())
    {
        SetStatusText("Подождите, выполняется предыдущая операция...");
        return;
    }
    SetStatusText("Проверка подключения к OPC-серверу %s...", progId.c_str());
    WorkerCtx* ctx = new WorkerCtx;
    ctx->dlg = hwnd;
    ctx->a = progId;
    ctx->port = 0;
    if (!StartWorker(TestServerThreadProc, ctx))
    {
        delete ctx;
        EndBusy();
        SetStatusText("Не удалось создать поток проверки.");
    }
}

static void StartClientTest(HWND hwnd)
{
    std::string ip = Trim(GetTextA(hwnd, IDC_CLI_IP));
    int port = GetIntA(hwnd, IDC_CLI_PORT, 9000);
    if (ip.empty() || port < 1 || port > 65535)
    {
        MessageBoxA(hwnd, "Укажите IP-адрес и порт TunnelServer (1..65535).",
                    "Проверка TCP", MB_OK | MB_ICONWARNING);
        return;
    }
    if (!BeginBusy())
    {
        SetStatusText("Подождите, выполняется предыдущая операция...");
        return;
    }
    SetStatusText("Проверка TCP-подключения к %s:%d...", ip.c_str(), port);
    WorkerCtx* ctx = new WorkerCtx;
    ctx->dlg = hwnd;
    ctx->a = ip;
    ctx->port = port;
    if (!StartWorker(TestClientThreadProc, ctx))
    {
        delete ctx;
        EndBusy();
        SetStatusText("Не удалось создать поток проверки.");
    }
}

static void StartClientBrowse(HWND hwnd)
{
    std::string ip = Trim(GetTextA(hwnd, IDC_CLI_IP));
    int port = GetIntA(hwnd, IDC_CLI_PORT, 9000);
    if (ip.empty() || port < 1 || port > 65535)
    {
        MessageBoxA(hwnd, "Укажите IP-адрес и порт TunnelServer (1..65535).",
                    "Просмотр тегов", MB_OK | MB_ICONWARNING);
        return;
    }
    if (!BeginBusy())
    {
        SetStatusText("Подождите, выполняется предыдущая операция...");
        return;
    }
    SetStatusText("Запрос списка тегов у %s:%d...", ip.c_str(), port);
    WorkerCtx* ctx = new WorkerCtx;
    ctx->dlg = hwnd;
    ctx->a = ip;
    ctx->port = port;
    if (!StartWorker(BrowseThreadProc, ctx))
    {
        delete ctx;
        EndBusy();
        SetStatusText("Не удалось создать поток просмотра.");
    }
}

static void DoServiceInstall(HWND hwnd, const char* exeName, const char* svcName, const char* displayName)
{
    std::string msg;
    bool ok = InstallTunnelService(exeName, svcName, displayName, msg);
    MessageBoxA(hwnd, msg.c_str(), "Установка службы", MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING));
    RefreshServiceSummary();
}

static void DoServiceRemove(HWND hwnd, const char* svcName)
{
    std::string msg;
    bool ok = UninstallTunnelService(svcName, msg);
    MessageBoxA(hwnd, msg.c_str(), "Удаление службы", MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING));
    RefreshServiceSummary();
}

static void DoServiceStart(HWND hwnd, const char* svcName)
{
    std::string msg;
    bool ok = StartTunnelService(svcName, msg);
    MessageBoxA(hwnd, msg.c_str(), "Запуск службы", MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING));
    RefreshServiceSummary();
}

static void DoServiceStop(HWND hwnd, const char* svcName)
{
    std::string msg;
    bool ok = StopTunnelService(svcName, msg);
    MessageBoxA(hwnd, msg.c_str(), "Остановка службы", MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING));
    RefreshServiceSummary();
}

static void DoComRegistration(HWND hwnd, bool reg)
{
    std::string exe = ServiceExePath(CLI_EXE_NAME);
    const char* args = reg ? "--regserver" : "--unregserver";
    const char* title = reg ? "Регистрация COM (TunnelClient.exe --regserver)"
                            : "Снятие COM (TunnelClient.exe --unregserver)";
    DWORD code = 0;
    std::string msg;
    if (!RunExeWithArgs(exe, args, code, msg))
    {
        MessageBoxA(hwnd, msg.c_str(), title, MB_OK | MB_ICONERROR);
        SetStatusText("%s", msg.c_str());
        return;
    }
    char b[200];
    sprintf(b, "Запущено: TunnelClient.exe %s. Код выхода: %lu.",
            args, (unsigned long)code);
    SetStatusText("%s", b);
    MessageBoxA(hwnd, b, title, MB_OK | (code == 0 ? MB_ICONINFORMATION : MB_ICONWARNING));
}

/* ===================================================================== */
/* Диалоговая процедура                                                  */
/* ===================================================================== */

static void HandleEnumResult(HWND hwnd, TaskResult* r)
{
    EndBusy();
    if (!r->ok)
    {
        SetStatusText("%s", r->message.c_str());
        MessageBoxA(hwnd, r->message.c_str(), "Поиск OPC-серверов", MB_OK | MB_ICONWARNING);
        return;
    }

    g_srvListProgIds.clear();
    HWND combo = GetDlgItem(hwnd, IDC_SRV_PROGID);
    HWND list = GetDlgItem(hwnd, IDC_SRV_PROGID_LIST);
    SendMessageA(combo, CB_RESETCONTENT, 0, 0);
    SendMessageA(list, LB_RESETCONTENT, 0, 0);

    for (size_t i = 0; i < r->items.size(); ++i)
    {
        const std::string& item = r->items[i];
        std::string::size_type tab = item.find('\t');
        std::string progId = (tab == std::string::npos) ? item : item.substr(0, tab);
        std::string desc = (tab == std::string::npos) ? std::string() : item.substr(tab + 1);
        g_srvListProgIds.push_back(progId);
        SendMessageA(combo, CB_ADDSTRING, 0, (LPARAM)progId.c_str());
        std::string display = desc.empty() ? progId : (progId + "  —  " + desc);
        SendMessageA(list, LB_ADDSTRING, 0, (LPARAM)display.c_str());
    }

    if (!g_srvListProgIds.empty())
    {
        std::string current = Trim(GetTextA(hwnd, IDC_SRV_PROGID));
        if (current.empty() || current == "OPC.SomeServer.1" || current == "OPC.Sample")
        {
            SetDlgItemTextA(hwnd, IDC_SRV_PROGID, g_srvListProgIds[0].c_str());
            SendMessageA(combo, CB_SETCURSEL, 0, 0);
        }
    }
    SetStatusText("%s", r->message.c_str());
}

static void HandleBrowseResult(HWND hwnd, TaskResult* r)
{
    EndBusy();
    if (r->ok)
    {
        HWND list = GetDlgItem(hwnd, IDC_CLI_TAGS);
        SendMessageA(list, LB_RESETCONTENT, 0, 0);
        for (size_t i = 0; i < r->items.size(); ++i)
        {
            SendMessageA(list, LB_ADDSTRING, 0, (LPARAM)r->items[i].c_str());
        }
        SetStatusText("%s", r->message.c_str());
    }
    else
    {
        SetStatusText("%s", r->message.c_str());
        MessageBoxA(hwnd, r->message.c_str(), "Просмотр тегов", MB_OK | MB_ICONWARNING);
    }
}

static void HandleTestResult(HWND hwnd, TaskResult* r)
{
    EndBusy();
    SetStatusText("%s", r->message.c_str());
    MessageBoxA(hwnd, r->message.c_str(),
                r->ok ? "Проверка подключения — успешно" : "Проверка подключения — ошибка",
                MB_OK | (r->ok ? MB_ICONINFORMATION : MB_ICONERROR));
}

static INT_PTR CALLBACK DlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_INITDIALOG:
        g_dlg = hwnd;
        CenterWindow(hwnd);
        InitLogLevelCombo(hwnd, IDC_SRV_LOGLEVEL);
        InitLogLevelCombo(hwnd, IDC_CLI_LOGLEVEL);
        LoadServerConfig(hwnd);
        LoadClientConfig(hwnd);
        CheckRadioButton(hwnd, IDC_MODE_SERVER, IDC_MODE_CLIENT, IDC_MODE_SERVER);
        ShowMode(hwnd, true);
        RefreshServiceSummary();
        return TRUE;

    case WM_COMMAND:
    {
        WORD id = LOWORD(wParam);
        WORD code = HIWORD(wParam);
        switch (id)
        {
        case IDC_MODE_SERVER:
            if (code == BN_CLICKED)
            {
                ShowMode(hwnd, true);
            }
            return TRUE;

        case IDC_MODE_CLIENT:
            if (code == BN_CLICKED)
            {
                ShowMode(hwnd, false);
            }
            return TRUE;

        case IDC_SRV_ENUM:
            if (code == BN_CLICKED)
            {
                StartServerEnum(hwnd);
            }
            return TRUE;

        case IDC_SRV_PROGID_LIST:
            if (code == LBN_SELCHANGE || code == LBN_DBLCLK)
            {
                int sel = (int)SendDlgItemMessageA(hwnd, IDC_SRV_PROGID_LIST, LB_GETCURSEL, 0, 0);
                if (sel != LB_ERR && sel >= 0 && (size_t)sel < g_srvListProgIds.size())
                {
                    SetDlgItemTextA(hwnd, IDC_SRV_PROGID, g_srvListProgIds[(size_t)sel].c_str());
                }
            }
            return TRUE;

        case IDC_SRV_TEST:
            if (code == BN_CLICKED)
            {
                StartServerTest(hwnd);
            }
            return TRUE;

        case IDC_SRV_SAVE:
            if (code == BN_CLICKED)
            {
                std::string msg;
                bool ok = SaveServerConfig(hwnd, msg);
                SetStatusText("%s", msg.c_str());
                MessageBoxA(hwnd, msg.c_str(), "Сохранение server.ini",
                            MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING));
            }
            return TRUE;

        case IDC_SRV_SVC_INSTALL:
            if (code == BN_CLICKED)
            {
                DoServiceInstall(hwnd, SRV_EXE_NAME, SRV_SERVICE_NAME, SRV_DISPLAY_NAME);
            }
            return TRUE;

        case IDC_SRV_SVC_REMOVE:
            if (code == BN_CLICKED)
            {
                DoServiceRemove(hwnd, SRV_SERVICE_NAME);
            }
            return TRUE;

        case IDC_SRV_SVC_START:
            if (code == BN_CLICKED)
            {
                DoServiceStart(hwnd, SRV_SERVICE_NAME);
            }
            return TRUE;

        case IDC_SRV_SVC_STOP:
            if (code == BN_CLICKED)
            {
                DoServiceStop(hwnd, SRV_SERVICE_NAME);
            }
            return TRUE;

        case IDC_SRV_BROWSE_INI:
            if (code == BN_CLICKED)
            {
                ShellExecuteA(hwnd, "open", g_appDir, NULL, NULL, SW_SHOWNORMAL);
            }
            return TRUE;

        case IDC_CLI_TEST:
            if (code == BN_CLICKED)
            {
                StartClientTest(hwnd);
            }
            return TRUE;

        case IDC_CLI_BROWSE:
            if (code == BN_CLICKED)
            {
                StartClientBrowse(hwnd);
            }
            return TRUE;

        case IDC_CLI_SAVE:
            if (code == BN_CLICKED)
            {
                std::string msg;
                bool ok = SaveClientConfig(hwnd, msg);
                SetStatusText("%s", msg.c_str());
                MessageBoxA(hwnd, msg.c_str(), "Сохранение client.ini",
                            MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING));
            }
            return TRUE;

        case IDC_CLI_SVC_INSTALL:
            if (code == BN_CLICKED)
            {
                DoServiceInstall(hwnd, CLI_EXE_NAME, CLI_SERVICE_NAME, CLI_DISPLAY_NAME);
            }
            return TRUE;

        case IDC_CLI_SVC_REMOVE:
            if (code == BN_CLICKED)
            {
                DoServiceRemove(hwnd, CLI_SERVICE_NAME);
            }
            return TRUE;

        case IDC_CLI_SVC_START:
            if (code == BN_CLICKED)
            {
                DoServiceStart(hwnd, CLI_SERVICE_NAME);
            }
            return TRUE;

        case IDC_CLI_SVC_STOP:
            if (code == BN_CLICKED)
            {
                DoServiceStop(hwnd, CLI_SERVICE_NAME);
            }
            return TRUE;

        case IDC_CLI_REG_COM:
            if (code == BN_CLICKED)
            {
                DoComRegistration(hwnd, true);
            }
            return TRUE;

        case IDC_CLI_UNREG_COM:
            if (code == BN_CLICKED)
            {
                DoComRegistration(hwnd, false);
            }
            return TRUE;

        case IDC_CLI_BROWSE_INI:
            if (code == BN_CLICKED)
            {
                ShellExecuteA(hwnd, "open", g_appDir, NULL, NULL, SW_SHOWNORMAL);
            }
            return TRUE;

        case IDOK:
            return TRUE;

        case IDCANCEL:
            EndDialog(hwnd, 0);
            return TRUE;

        default:
            return FALSE;
        }
    }

    case WM_APP_STATUS:
    {
        std::string* s = (std::string*)lParam;
        if (s != NULL)
        {
            SetStatusText("%s", s->c_str());
            delete s;
        }
        return TRUE;
    }

    case WM_APP_ENUM:
    {
        TaskResult* r = (TaskResult*)lParam;
        if (r != NULL)
        {
            HandleEnumResult(hwnd, r);
            delete r;
        }
        return TRUE;
    }

    case WM_APP_BROWSE:
    {
        TaskResult* r = (TaskResult*)lParam;
        if (r != NULL)
        {
            HandleBrowseResult(hwnd, r);
            delete r;
        }
        return TRUE;
    }

    case WM_APP_TEST:
    {
        TaskResult* r = (TaskResult*)lParam;
        if (r != NULL)
        {
            HandleTestResult(hwnd, r);
            delete r;
        }
        return TRUE;
    }

    case WM_CLOSE:
        EndDialog(hwnd, 0);
        return TRUE;

    case WM_DESTROY:
        g_dlg = NULL;
        return TRUE;

    default:
        return FALSE;
    }
}

/* ===================================================================== */
/* Точка входа                                                           */
/* ===================================================================== */

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow)
{
    (void)hPrevInstance;
    (void)lpCmdLine;
    (void)nCmdShow;

    InitializeCriticalSection(&g_logLock);
    g_inst = hInstance;
    ResolveAppPaths();
    InitLogging();
    LogMessage("TunnelSetup starting (exeDir=%s, log=%s)", g_appDir, g_logPath);
    LogFlush();

    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    WSADATA wsa;
    bool wsaOk = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    LogMessage("WSAStartup: %s", wsaOk ? "ok" : "failed");
    LogFlush();
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    bool comUninit = SUCCEEDED(hr);
    LogMessage("CoInitializeEx: hr=0x%08lX", (unsigned long)hr);
    LogFlush();

    DialogBoxParamA(g_inst, MAKEINTRESOURCEA(IDD_MAIN), NULL, DlgProc, 0);

    LogMessage("TunnelSetup exiting");
    LogFlush();
    if (comUninit)
    {
        CoUninitialize();
    }
    if (wsaOk)
    {
        WSACleanup();
    }
    ShutdownLogging();
    return 0;
}
