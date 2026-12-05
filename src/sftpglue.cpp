// Copyright © 2026 Dupl3xx, Open Samandarin Authors
// | Date | Summary | Reason | Ticket | Model |
// | 2026-12-05 | Isolate SFTP host-key trust per named profile. | A saved host key in one profile must not silently establish trust in another. | https://github.com/KRtkovo-eu-AI/salamander/issues/876 | openai/gpt-6-luna-pro |
#include "precomp.h"
#include "sftpglue.h"
#include <string.h>
#include <string>
#include <vector>

CSftpConnection SftpConn;
CSftpProfile SftpProfile = {"", 22, "", "", "", false};
CSftpSavedProfile SftpProfiles[SFTP_MAX_PROFILES];
int SftpProfileCount = 0;
char SftpDefaultSession[128] = "";
char SftpFolders[SFTP_MAX_FOLDERS][128];
int SftpFolderCount = 0;
int SftpEncoding = 0; // 0 = Auto (UTF-8), 1 = UTF-8, 2 = Off (no conversion)

// host key trust prompt
static int SftpHostKeyCallback(void* /*ctx*/, const char* host, int port, const char* type,
                               const char* fp, int status)
{
    HWND parent = SalamanderGeneral->GetMsgBoxParent();
    char msg[1024];
    if (status == 1) // key changed
    {
        _snprintf_s(msg, _TRUNCATE,
                    "WARNING: Host key for %s:%d has CHANGED!\n\n"
                    "Key type: %s\nFingerprint (SHA256):\n%s\n\n"
                    "This could be a MITM attack. Really connect and save the new key?",
                    host, port, type, fp);
        return SalamanderGeneral->SalMessageBox(parent, msg, "SFTP – host key changed",
                                                MB_YESNO | MB_ICONWARNING) == IDYES
                   ? 2
                   : 0;
    }
    _snprintf_s(msg, _TRUNCATE,
                "Server %s:%d is not yet known.\n\nKey type: %s\nFingerprint (SHA256):\n%s\n\n"
                "Trust this server?\n"
                "Yes = save key and connect\nNo = connect this time only\nCancel = reject connection",
                host, port, type, fp);
    int r = SalamanderGeneral->SalMessageBox(parent, msg, "SFTP – unknown server",
                                             MB_YESNOCANCEL | MB_ICONQUESTION);
    return r == IDYES ? 2 : (r == IDNO ? 1 : 0);
}

// keyboard-interactive: server prompt (e.g. 2FA code) -> ask user
static bool SftpKbdPromptCallback(void* /*ctx*/, const char* prompt, bool echo, char* out, int outSize)
{
    return SftpInputDialog(SalamanderGeneral->GetMsgBoxParent(), prompt, echo, out, outSize);
}

static BOOL CALLBACK InitializeSftpKnownHostsPath(PINIT_ONCE /*once*/, PVOID parameter, PVOID* /*context*/)
{
    std::string* path = static_cast<std::string*>(parameter);
    if (path == nullptr)
        return TRUE;
    try
    {
        SetLastError(ERROR_SUCCESS);
        DWORD profileDirectoryChars = GetEnvironmentVariableW(L"OPEN_SAMANDARIN_PROFILE_DIR", NULL, 0);
        if (profileDirectoryChars != 0)
        {
            std::vector<wchar_t> profileDirectory(profileDirectoryChars);
            DWORD copied = GetEnvironmentVariableW(L"OPEN_SAMANDARIN_PROFILE_DIR",
                                                   &profileDirectory[0], profileDirectoryChars);
            if (copied == 0 || copied >= profileDirectoryChars)
                return TRUE;
            std::wstring directory(&profileDirectory[0], copied);
            if (!directory.empty() && directory.back() != L'\\' && directory.back() != L'/')
                directory.push_back(L'\\');
            directory += L"SFTP";
            std::wstring directoryForApi = directory;
            if (directoryForApi.size() >= MAX_PATH && directoryForApi.compare(0, 4, L"\\\\?\\") != 0)
                directoryForApi = directoryForApi.compare(0, 2, L"\\\\") == 0
                    ? L"\\\\?\\UNC\\" + directoryForApi.substr(2)
                    : L"\\\\?\\" + directoryForApi;
            CreateDirectoryW(directoryForApi.c_str(), NULL);

            directory += L"\\known_hosts";
            if (directory.size() >= MAX_PATH && directory.compare(0, 4, L"\\\\?\\") != 0)
                directory = directory.compare(0, 2, L"\\\\") == 0
                    ? L"\\\\?\\UNC\\" + directory.substr(2)
                    : L"\\\\?\\" + directory;
            BOOL usedDefaultCharacter = FALSE;
            const UINT codePage = GetACP();
            const DWORD conversionFlags = codePage == CP_UTF8 ? WC_ERR_INVALID_CHARS : WC_NO_BEST_FIT_CHARS;
            LPBOOL usedDefaultCharacterPtr = codePage == CP_UTF8 ? NULL : &usedDefaultCharacter;
            int required = WideCharToMultiByte(codePage, conversionFlags, directory.c_str(), -1,
                                               NULL, 0, NULL, usedDefaultCharacterPtr);
            if (required <= 1 || usedDefaultCharacter)
                return TRUE;
            std::vector<char> ansiPath((size_t)required);
            usedDefaultCharacter = FALSE;
            if (WideCharToMultiByte(codePage, conversionFlags, directory.c_str(), -1,
                                    &ansiPath[0], required, NULL, usedDefaultCharacterPtr) != required ||
                usedDefaultCharacter)
                return TRUE;
            path->assign(&ansiPath[0]);
            return TRUE;
        }

        if (GetLastError() != ERROR_ENVVAR_NOT_FOUND)
            return TRUE;
        const char* appdata = getenv("APPDATA");
        if (appdata != nullptr && appdata[0] != 0)
        {
            std::string directory(appdata);
            directory += "\\OpenSalamander-SFTP";
            CreateDirectoryA(directory.c_str(), nullptr);
            *path = directory + "\\known_hosts";
        }
    }
    catch (...)
    {
        path->clear();
    }
    return TRUE;
}

// path to known_hosts file (in user profile)
static const char* SftpKnownHostsPath()
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    static std::string path;
    InitOnceExecuteOnce(&once, InitializeSftpKnownHostsPath, &path, NULL);
    return path.c_str();
}

bool SftpEnsureConnected(HWND parent)
{
    if (SftpConn.IsConnected())
        return true;
    if (!SftpProfile.Valid || SftpProfile.Host[0] == 0)
    {
        SalamanderGeneral->SalMessageBox(parent, "No SFTP connection configured.\nOpen sftp: path and enter server.",
                                         LoadStr(IDS_PLUGINNAME), MB_OK | MB_ICONEXCLAMATION);
        return false;
    }
    static bool initialized = false;
    if (!initialized)
    {
        CSftpConnection::GlobalInit();
        CSftpConnection::SetKnownHostsFile(SftpKnownHostsPath());
        CSftpConnection::SetHostKeyCallback(SftpHostKeyCallback, nullptr);
        CSftpConnection::SetKbdPromptCallback(SftpKbdPromptCallback, nullptr);
        initialized = true;
    }
    CSftpConnection::SetEncoding(SftpEncoding); // filename encoding
    if (!SftpConn.Connect(SftpProfile.Host, SftpProfile.Port, SftpProfile.User, SftpProfile.Password, SftpProfile.KeyFile,
                          SftpProfile.UseCompression, SftpProfile.Protocol, SftpProfile.ScpFallback))
    {
        char buf[600];
        _snprintf_s(buf, _TRUNCATE, "Cannot connect to SFTP server %s:%d.\n\n%s",
                    SftpProfile.Host, SftpProfile.Port, SftpConn.LastError());
        SalamanderGeneral->SalMessageBox(parent, buf, LoadStr(IDS_PLUGINNAME), MB_OK | MB_ICONEXCLAMATION);
        return false;
    }
    return true;
}

void SftpNormalize(char* path)
{
    // normalize to "/", split into components, resolve "." and ".."
    char tmp[MAX_PATH];
    lstrcpyn(tmp, (path && *path) ? path : "/", MAX_PATH);
    for (char* p = tmp; *p; p++)
        if (*p == '\\')
            *p = '/';

    const char* parts[256];
    int n = 0;
    char* save = NULL;
    char* tok = strtok_s(tmp, "/", &save);
    while (tok != NULL && n < 256)
    {
        if (strcmp(tok, ".") == 0)
        {
            // skip
        }
        else if (strcmp(tok, "..") == 0)
        {
            if (n > 0)
                n--;
        }
        else
            parts[n++] = tok;
        tok = strtok_s(NULL, "/", &save);
    }
    char* out = path;
    *out++ = '/';
    for (int i = 0; i < n; i++)
    {
        if (i > 0)
            *out++ = '/';
        int len = (int)strlen(parts[i]);
        memmove(out, parts[i], len); // memmove: source and dest in same buffer (tmp was a copy)
        out += len;
    }
    *out = 0;
}

void SftpJoin(const char* base, const char* name, char* out, int outSize)
{
    char b[MAX_PATH];
    lstrcpyn(b, (base && *base) ? base : "/", MAX_PATH);
    int bl = (int)strlen(b);
    if (bl > 0 && b[bl - 1] == '/')
        b[bl - 1] = 0; // remove trailing slash (except root "" -> joins to "/name")
    _snprintf_s(out, outSize, _TRUNCATE, "%s/%s", b, name);
    SftpNormalize(out);
}

void SftpParent(const char* path, char* out, int outSize)
{
    lstrcpyn(out, path, outSize);
    SftpNormalize(out);
    char* slash = strrchr(out, '/');
    if (slash == out)
        out[1] = 0; // parent of root is root
    else if (slash != NULL)
        *slash = 0;
}

bool SftpIsSamePath(const char* a, const char* b)
{
    char na[MAX_PATH], nb[MAX_PATH];
    lstrcpyn(na, a, MAX_PATH);
    lstrcpyn(nb, b, MAX_PATH);
    SftpNormalize(na);
    SftpNormalize(nb);
    return strcmp(na, nb) == 0; // SFTP is case-sensitive
}

bool SftpIsRoot(const char* path)
{
    char n[MAX_PATH];
    lstrcpyn(n, path, MAX_PATH);
    SftpNormalize(n);
    return strcmp(n, "/") == 0;
}
