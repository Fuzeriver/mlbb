// ============================================================================
//  injector.cpp  -  injects a host DLL into BlueStacks' HD-Player.exe (x64)
//  Usage:  injector.exe <full path to dll>
//  The DLL is loaded with LoadLibraryW inside HD-Player.exe. No other code or
//  process is created. Read cheat_log.txt next to the DLL for the host log.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <string>
#include <cstdio>

static DWORD FindPid(const char* name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32 pe{ sizeof(pe) };
    DWORD pid = 0;
    if (Process32First(snap, &pe)) {
        do {
            if (_stricmp(pe.szExeFile, name) == 0) { pid = pe.th32ProcessID; break; }
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

// Return the base address of `modName` as loaded in the target process, or nullptr.
static HMODULE FindModuleBase(DWORD pid, const char* modName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return nullptr;
    MODULEENTRY32 me{ sizeof(me) };
    HMODULE base = nullptr;
    if (Module32First(snap, &me)) {
        do {
            if (_stricmp(me.szModule, modName) == 0) { base = (HMODULE)me.modBaseAddr; break; }
        } while (Module32Next(snap, &me));
    }
    CloseHandle(snap);
    return base;
}

// Resolve the address of `funcName` in `modName` as loaded in the TARGET process.
// Handles forwarded exports (e.g. kernel32 -> KernelBase) by using the module
// that actually contains the resolved address on our side.
static FARPROC TargetProcAddr(DWORD pid, const char* modName, const char* funcName) {
    HMODULE ourBase = GetModuleHandleA(modName);
    FARPROC ourProc = ourBase ? GetProcAddress(ourBase, funcName) : nullptr;
    if (!ourProc) return nullptr;
    HMODULE actualOur = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)ourProc, &actualOur) || !actualOur) return nullptr;
    char actualName[MAX_PATH];
    GetModuleFileNameA(actualOur, actualName, MAX_PATH);
    const char* slash = strrchr(actualName, '\\');
    const char* baseName = slash ? slash + 1 : actualName;
    HMODULE targetBase = (HMODULE)FindModuleBase(pid, baseName);
    if (!targetBase) return nullptr;
    return (FARPROC)((BYTE*)ourProc - (BYTE*)actualOur + (BYTE*)targetBase);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        printf("[!] usage: injector.exe <full path to dll>\n");
        return 1;
    }
    DWORD pid = FindPid("HD-Player.exe");
    if (!pid) {
        printf("[!] HD-Player.exe not found. Is BlueStacks 5 running?\n");
        return 1;
    }
    printf("[+] HD-Player.exe pid = %lu\n", pid);

    HANDLE hProc = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
    if (!hProc) { printf("[!] OpenProcess failed (%lu). Run as administrator?\n", GetLastError()); return 1; }

    // DLL path
    char absPath[MAX_PATH];
    if (!GetFullPathNameA(argv[1], MAX_PATH, absPath, nullptr)) {
        printf("[!] GetFullPathName failed for '%s'\n", argv[1]); CloseHandle(hProc); return 1;
    }
    printf("[+] injecting: %s\n", absPath);

    // If this same DLL is already loaded, unload it first so DllMain runs again.
    const char* baseName = strrchr(absPath, '\\');
    baseName = baseName ? baseName + 1 : absPath;
    HMODULE existing = FindModuleBase(pid, baseName);
    if (existing) {
        FARPROC freeLib = TargetProcAddr(pid, "kernel32.dll", "FreeLibrary");
        if (freeLib) {
            HANDLE hFree = CreateRemoteThread(hProc, nullptr, 0,
                (LPTHREAD_START_ROUTINE)freeLib, (LPVOID)existing, 0, nullptr);
            if (hFree) { WaitForSingleObject(hFree, 5000); CloseHandle(hFree); }
            printf("[+] unloaded previous %s so the new build re-loads\n", baseName);
            Sleep(250);
        } else {
            printf("[!] %s already loaded and FreeLibrary unresolved - restart BlueStacks\n", baseName);
        }
    }

    // LoadLibraryW in the target
    FARPROC loadLibW = TargetProcAddr(pid, "kernel32.dll", "LoadLibraryW");
    if (!loadLibW) { printf("[!] could not resolve LoadLibraryW in target\n"); CloseHandle(hProc); return 1; }

    // Write the wide path into the target
    wchar_t wpath[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, absPath, -1, wpath, MAX_PATH);
    SIZE_T bytes = (wcslen(wpath) + 1) * sizeof(wchar_t);
    LPVOID remote = VirtualAllocEx(hProc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) { printf("[!] VirtualAllocEx failed (%lu)\n", GetLastError()); CloseHandle(hProc); return 1; }
    if (!WriteProcessMemory(hProc, remote, wpath, bytes, nullptr)) {
        printf("[!] WriteProcessMemory failed (%lu)\n", GetLastError()); VirtualFreeEx(hProc, remote, 0, MEM_RELEASE); CloseHandle(hProc); return 1;
    }

    HANDLE hThread = CreateRemoteThread(hProc, nullptr, 0, (LPTHREAD_START_ROUTINE)loadLibW, remote, 0, nullptr);
    if (!hThread) { printf("[!] CreateRemoteThread failed (%lu)\n", GetLastError()); VirtualFreeEx(hProc, remote, 0, MEM_RELEASE); CloseHandle(hProc); return 1; }

    WaitForSingleObject(hThread, 10000);
    DWORD exitCode = 0;
    GetExitCodeThread(hThread, &exitCode);
    printf("[+] LoadLibraryW returned 0x%llx  (0 = module failed to load)\n",
           (unsigned long long)(uintptr_t)exitCode);

    VirtualFreeEx(hProc, remote, 0, MEM_RELEASE);
    CloseHandle(hThread);
    CloseHandle(hProc);
    printf("[+] done. Read cheat_log.txt next to the DLL for the host log.\n");
    return 0;
}
