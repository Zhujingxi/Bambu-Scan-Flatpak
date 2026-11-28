#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include <windows.h>
#include <shellapi.h>
#include <wlanapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <stdbool.h>

typedef DWORD (WINAPI *PFN_WlanOpenHandle)(DWORD, PVOID, PDWORD, PHANDLE);
typedef DWORD (WINAPI *PFN_WlanCloseHandle)(HANDLE, PVOID);
typedef DWORD (WINAPI *PFN_WlanEnumInterfaces)(HANDLE, PVOID, PWLAN_INTERFACE_INFO_LIST *);
typedef DWORD (WINAPI *PFN_WlanDisconnect)(HANDLE, const GUID *, PVOID);
typedef VOID  (WINAPI *PFN_WlanFreeMemory)(PVOID);

static bool match_adapter_pattern(const WCHAR *pattern, const WCHAR *desc) {
    if (!pattern || !pattern[0] || wcscmp(pattern, L"*") == 0) return true;
    if (!desc) return false;
    /* Case-insensitive substring or wildcard match */
    if (wcschr(pattern, L'*')) {
        /* Prefix match before '*' */
        size_t plen = wcscspn(pattern, L"*");
        return _wcsnicmp(desc, pattern, plen) == 0;
    }
    if (_wcsicmp(desc, pattern) == 0) return true;
    /* Common Windows/Bambu Scan aliases for wireless interface */
    if (_wcsicmp(pattern, L"Wi-Fi") == 0 || _wcsicmp(pattern, L"WLAN") == 0 ||
        _wcsicmp(pattern, L"Wireless Network Connection") == 0) {
        return true;
    }
    /* Case-insensitive substring check */
    size_t dlen = wcslen(desc);
    size_t qlen = wcslen(pattern);
    if (qlen <= dlen) {
        for (size_t i = 0; i <= dlen - qlen; i++) {
            if (_wcsnicmp(desc + i, pattern, qlen) == 0) return true;
        }
    }
    return false;
}

static int handle_release(const WCHAR *adapter_filter) {
    HMODULE hWlan = LoadLibraryW(L"wlanapi.dll");
    if (hWlan) {
        PFN_WlanOpenHandle pOpen = (PFN_WlanOpenHandle)(void *)GetProcAddress(hWlan, "WlanOpenHandle");
        PFN_WlanCloseHandle pClose = (PFN_WlanCloseHandle)(void *)GetProcAddress(hWlan, "WlanCloseHandle");
        PFN_WlanEnumInterfaces pEnum = (PFN_WlanEnumInterfaces)(void *)GetProcAddress(hWlan, "WlanEnumInterfaces");
        PFN_WlanDisconnect pDisc = (PFN_WlanDisconnect)(void *)GetProcAddress(hWlan, "WlanDisconnect");
        PFN_WlanFreeMemory pFree = (PFN_WlanFreeMemory)(void *)GetProcAddress(hWlan, "WlanFreeMemory");

        if (pOpen && pClose && pEnum && pDisc && pFree) {
            DWORD neg = 0;
            HANDLE hClient = NULL;
            if (pOpen(2, NULL, &neg, &hClient) == ERROR_SUCCESS) {
                PWLAN_INTERFACE_INFO_LIST list = NULL;
                if (pEnum(hClient, NULL, &list) == ERROR_SUCCESS && list) {
                    for (DWORD i = 0; i < list->dwNumberOfItems; i++) {
                        PWLAN_INTERFACE_INFO info = &list->InterfaceInfo[i];
                        if (match_adapter_pattern(adapter_filter, info->strInterfaceDescription)) {
                            pDisc(hClient, &info->InterfaceGuid, NULL);
                        }
                    }
                    pFree(list);
                }
                pClose(hClient, NULL);
            }
        }
        FreeLibrary(hWlan);
    }
    printf("\nWindows IP Configuration\n\n");
    return 0;
}

static int handle_renew(void) {
    printf("\nWindows IP Configuration\n\n");
    return 0;
}

static const WCHAR *find_wine_ipconfig(WCHAR *buf, DWORD buf_chars) {
    WCHAR self_path[MAX_PATH] = {0};
    GetModuleFileNameW(NULL, self_path, MAX_PATH);

    WCHAR dir_candidate[MAX_PATH] = {0};
    wcscpy_s(dir_candidate, MAX_PATH, self_path);
    WCHAR *slash = wcsrchr(dir_candidate, L'\\');
    if (slash) {
        wcscpy_s(slash + 1, MAX_PATH - (size_t)(slash + 1 - dir_candidate), L"ipconfig_wine.exe");
        if (GetFileAttributesW(dir_candidate) != INVALID_FILE_ATTRIBUTES) {
            wcscpy_s(buf, buf_chars, dir_candidate);
            return buf;
        }
    }

    WCHAR sys_wine[MAX_PATH] = {0};
    UINT n = GetSystemDirectoryW(sys_wine, MAX_PATH);
    if (n > 0 && n + 20 < MAX_PATH) {
        wcscat_s(sys_wine, MAX_PATH, L"\\ipconfig_wine.exe");
        if (GetFileAttributesW(sys_wine) != INVALID_FILE_ATTRIBUTES) {
            wcscpy_s(buf, buf_chars, sys_wine);
            return buf;
        }
    }

    WCHAR sys_orig[MAX_PATH] = {0};
    n = GetSystemDirectoryW(sys_orig, MAX_PATH);
    if (n > 0 && n + 16 < MAX_PATH) {
        wcscat_s(sys_orig, MAX_PATH, L"\\ipconfig.exe");
        if (_wcsicmp(sys_orig, self_path) != 0 &&
            GetFileAttributesW(sys_orig) != INVALID_FILE_ATTRIBUTES) {
            wcscpy_s(buf, buf_chars, sys_orig);
            return buf;
        }
    }

    return NULL;
}

static int delegate_to_wine(void) {
    WCHAR target[MAX_PATH] = {0};
    if (!find_wine_ipconfig(target, MAX_PATH)) {
        printf("\nWindows IP Configuration\n\n");
        return 0;
    }

    LPCWSTR raw_cmd = GetCommandLineW();
    LPCWSTR args = raw_cmd;
    if (*args == L'"') {
        args++;
        while (*args && *args != L'"') args++;
        if (*args == L'"') args++;
    } else {
        while (*args && *args != L' ' && *args != L'\t') args++;
    }

    size_t cmd_len = wcslen(target) + wcslen(args) + 8;
    WCHAR *cmdline = (WCHAR *)malloc(cmd_len * sizeof(WCHAR));
    if (!cmdline) return 1;
    swprintf(cmdline, cmd_len, L"\"%ls\"%ls", target, args);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));

    DWORD rc = 0;
    if (CreateProcessW(target, cmdline, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &rc);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        rc = 1;
    }
    free(cmdline);
    return (int)rc;
}

int main(void) {
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return delegate_to_wine();

    int rc = 0;
    if (argc >= 2) {
        if (_wcsicmp(argv[1], L"/release") == 0 || _wcsicmp(argv[1], L"-release") == 0 ||
            _wcsicmp(argv[1], L"/release6") == 0 || _wcsicmp(argv[1], L"-release6") == 0) {
            rc = handle_release(argc >= 3 ? argv[2] : NULL);
            LocalFree(argv);
            return rc;
        }
        if (_wcsicmp(argv[1], L"/renew") == 0 || _wcsicmp(argv[1], L"-renew") == 0 ||
            _wcsicmp(argv[1], L"/renew6") == 0 || _wcsicmp(argv[1], L"-renew6") == 0) {
            rc = handle_renew();
            LocalFree(argv);
            return rc;
        }
    }

    LocalFree(argv);
    return delegate_to_wine();
}
