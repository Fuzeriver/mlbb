// ============================================================================
//  vmm.hpp  -  BlueStacks VMM guest-memory access, host side (in HD-Player.exe)
//
//  BstkVMM.dll exports are resolved directly,
//  MinHook captures the live pVM once (and is removed right after), GVA->GPA
//  uses the vCPU's page tables, PGMPhysRead/PGMPhysSimpleWriteGCPhys do the
//  actual guest memory access. All reads try every vCPU because only the vCPU
//  running the game has the game's cr3.
// ============================================================================
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <tlhelp32.h>
#include <iphlpapi.h>
#include <string>
#include <vector>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include "MinHook.h"

typedef int  (__cdecl *PGMPhysReadFunc)(void* pVM, uintptr_t GCPhys, void* pvBuf, size_t cbRead);
typedef int  (__cdecl *PGMPhysSimpleWriteGCPhysFunc)(void* pVM, uintptr_t GCPhys, void* pvBuf, size_t cbWrite);
typedef int  (__cdecl *PGMPhysGCPtr2GCPhysFunc)(void* pVCpu, uintptr_t address, uintptr_t* physAddress);
typedef void* (__cdecl *VMMGetCpuByIdFunc)(void* pVM, int cpuId);

namespace vmm {

// ---------------------------------------------------------------- logging
static std::string g_dir;
static std::string g_logPath;
static CRITICAL_SECTION g_logCs;
static bool g_logInit = false;

inline void LogInitFile(const std::string& path) {
    InitializeCriticalSection(&g_logCs);
    g_logInit = true;
    g_logPath = path;
    std::ofstream f(g_logPath, std::ios::trunc);
}

inline void LogInit(const std::string& dir) {
    g_dir = dir;
    LogInitFile(dir + "\\cheat_log.txt");
}

inline void Log(const std::string& msg) {
    if (!g_logInit) return;
    EnterCriticalSection(&g_logCs);
    SYSTEMTIME st; GetLocalTime(&st);
    char ts[40];
    sprintf_s(ts, "[%02d:%02d:%02d.%03u] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    std::ofstream f(g_logPath, std::ios::app);
    if (f) f << ts << msg << "\n";
    LeaveCriticalSection(&g_logCs);
}

inline void LogF(const char* fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    Log(buf);
}

// ---------------------------------------------------------------- state
static PGMPhysReadFunc              g_physRead = nullptr;   // real PGMPhysRead
static PGMPhysSimpleWriteGCPhysFunc g_write    = nullptr;
static PGMPhysGCPtr2GCPhysFunc      g_cast     = nullptr;
static VMMGetCpuByIdFunc            g_cpuById  = nullptr;
static void*  g_pVM = nullptr;
static std::vector<void*> g_cpus;
static int    g_lastCpu = 0;
static uint64_t g_libcBase = 0;
static std::string g_adb;
static std::string g_adbSerial;    // adb device serial (e.g. 127.0.0.1:5605)
static std::string g_mapsCache;   // last /proc/<game>/maps text (reused by room.hpp)

static int __cdecl HookedPGMPhysRead(void* pVM, uintptr_t GCPhys, void* pvBuf, size_t cbRead);
static PGMPhysReadFunc g_trampoline = nullptr;

// ---------------------------------------------------------------- init
inline bool InitVMM(const std::string& dir) {
    // Reuse a previously captured pVM (stable for the emulator's lifetime).
    // The cache file also stores the HD-Player PID: a pVM pointer from an older
    // BlueStacks process is invalid and must NOT be touched (it crashes VMM).
    {
        std::ifstream sf(dir + "\\cheat_state.txt");
        unsigned long long saved = 0, savedPid = 0;
        if (sf && (sf >> std::hex >> saved >> savedPid) && saved &&
            savedPid == (unsigned long long)GetCurrentProcessId()) {
            void* cand = (void*)(uintptr_t)saved;
            HMODULE vmmMod = GetModuleHandleA("BstkVMM.dll");
            if (vmmMod) {
                g_cpuById = (VMMGetCpuByIdFunc)GetProcAddress(vmmMod, "VMMGetCpuById");
                if (g_cpuById) {
                    void* cpu = g_cpuById(cand, 0);
                    if (cpu) {
                        g_pVM = cand;
                        LogF("VMM: reused cached pVM = %p", g_pVM);
                    }
                }
            }
        }
    }

    HMODULE vmmMod = GetModuleHandleA("BstkVMM.dll");
    if (!vmmMod) { Log("VMM: BstkVMM.dll not loaded"); return false; }
    g_physRead = (PGMPhysReadFunc)GetProcAddress(vmmMod, "PGMPhysRead");
    g_cpuById  = (VMMGetCpuByIdFunc)GetProcAddress(vmmMod, "VMMGetCpuById");
    g_cast     = (PGMPhysGCPtr2GCPhysFunc)GetProcAddress(vmmMod, "PGMPhysGCPtr2GCPhys");
    g_write    = (PGMPhysSimpleWriteGCPhysFunc)GetProcAddress(vmmMod, "PGMPhysSimpleWriteGCPhys");
    if (!g_physRead || !g_cpuById || !g_cast || !g_write) {
        Log("VMM: missing exports"); return false;
    }
    LogF("VMM: BstkVMM=%p read=%p write=%p cast=%p cpu=%p", vmmMod, g_physRead, g_write, g_cast, g_cpuById);

    if (!g_pVM) {
        LPVOID target = (LPVOID)g_physRead;
        MH_STATUS st = MH_Initialize();
        if (st == MH_OK) st = MH_CreateHook(target, (LPVOID)HookedPGMPhysRead, (LPVOID*)&g_trampoline);
        if (st == MH_OK) st = MH_EnableHook(target);
        if (st != MH_OK) { LogF("VMM: hook failed (%s)", MH_StatusToString(st)); return false; }
        for (int i = 0; i < 2000 && !g_pVM; i++) Sleep(10);
        MH_DisableHook(target);
        MH_RemoveHook(target);
        MH_Uninitialize();
        if (!g_pVM) { Log("VMM: pVM not captured in 20s"); return false; }
        LogF("VMM: pVM captured = %p (hook removed)", g_pVM);
        std::ofstream sf(dir + "\\cheat_state.txt", std::ios::trunc);
        if (sf) sf << std::hex << (unsigned long long)(uintptr_t)g_pVM << " "
                   << (unsigned long long)GetCurrentProcessId() << "\n";
    }

    g_cpus.clear();
    for (int i = 0; i < 4; i++) {
        void* c = g_cpuById(g_pVM, i);
        if (c) g_cpus.push_back(c);
    }
    if (g_cpus.empty()) { Log("VMM: no vCPUs"); return false; }
    LogF("VMM: %zu vCPUs", g_cpus.size());
    return true;
}

inline int __cdecl HookedPGMPhysRead(void* pVM, uintptr_t GCPhys, void* pvBuf, size_t cbRead) {
    if (!g_pVM) g_pVM = pVM;
    return g_trampoline(pVM, GCPhys, pvBuf, cbRead);
}

// ---------------------------------------------------------------- ADB / base
inline bool RunProcCapture(const std::string& exe, const std::string& args, std::string& out, DWORD timeoutMs = 15000) {
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) return false;
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hWrite; si.hStdError = hWrite; si.hStdInput = nullptr;
    std::string cmdline = "\"" + exe + "\" " + args;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessA(nullptr, &cmdline[0], nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(hWrite);
    if (!ok) { CloseHandle(hRead); return false; }
    char buf[1024]; DWORD n = 0;
    while (ReadFile(hRead, buf, sizeof(buf), &n, nullptr) && n) out.append(buf, n);
    if (WaitForSingleObject(pi.hProcess, timeoutMs) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess); CloseHandle(hRead);
    return true;
}

inline const char* kAdbCandidates[] = {
    "C:\\Program Files\\BlueStacks_nxt\\HD-Adb.exe",
    "C:\\Program Files\\BlueStacks\\HD-Adb.exe",
    "adb",
};

inline std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

inline bool PickAdb() {
    if (!g_adb.empty()) return true;
    for (const char* cand : kAdbCandidates) {
        std::string out;
        if (!RunProcCapture(cand, "version", out, 5000)) continue;
        if (out.find("Android Debug Bridge") == std::string::npos) continue;
        g_adb = cand;
        LogF("ADB: using %s", cand);
        return true;
    }
    return false;
}

inline std::string AdbCmd(const std::string& args, DWORD timeoutMs = 20000) {
    std::string out;
    if (!g_adb.empty()) RunProcCapture(g_adb, args, out, timeoutMs);
    return out;
}

inline std::string AdbShell(const std::string& cmd) {
    if (g_adb.empty() || g_adbSerial.empty()) return "";
    return AdbCmd("-s " + g_adbSerial + " shell \"" + cmd + "\"");
}

// Each running BlueStacks instance has its own HD-Player.exe and its own ADB
// port (for example 5555, 5605, ...). Collect the ports they listen on.
inline void FindPlayerPorts(std::vector<int>& ports) {
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32 pe{ sizeof(pe) };
        if (Process32First(snap, &pe)) {
            do {
                if (_stricmp(pe.szExeFile, "HD-Player.exe") == 0) pids.push_back(pe.th32ProcessID);
            } while (Process32Next(snap, &pe));
        }
        CloseHandle(snap);
    }
    if (pids.empty()) return;
    DWORD size = 0;
    GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    if (!size) return;
    std::vector<uint8_t> buf(size + 4096);
    size = (DWORD)buf.size();
    if (GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) != NO_ERROR) return;
    auto* tbl = (MIB_TCPTABLE_OWNER_PID*)buf.data();
    for (DWORD i = 0; i < tbl->dwNumEntries; i++) {
        const MIB_TCPROW_OWNER_PID& r = tbl->table[i];
        bool mine = false;
        for (DWORD pid : pids) if (pid == r.dwOwningPid) { mine = true; break; }
        if (!mine) continue;
        int port = ((r.dwLocalPort & 0xFF) << 8) | ((r.dwLocalPort >> 8) & 0xFF);
        if (port > 0 && port < 65536) ports.push_back(port);
    }
}

inline std::vector<std::string> AdbSerials() {
    std::vector<std::string> v;
    std::istringstream ss(AdbCmd("devices", 8000));
    std::string line;
    while (std::getline(ss, line)) {
        std::istringstream ls(line);
        std::string serial, state;
        if (!(ls >> serial >> state)) continue;
        if (state != "device") continue;
        v.push_back(serial);
    }
    return v;
}

inline std::string GamePidOn(const std::string& serial) {
    std::string pidStr = Trim(AdbCmd("-s " + serial + " shell \"pidof com.mobile.legends:UnityKillsMe\"", 8000));
    if (!pidStr.empty() && pidStr.find_first_not_of("0123456789 \t") == std::string::npos) {
        std::istringstream ls(pidStr); std::string first; ls >> first; return first;
    }
    std::string ps = AdbCmd("-s " + serial + " shell \"ps -A | grep UnityKillsMe\"", 8000);
    std::istringstream ss(ps); std::string line;
    while (std::getline(ss, line)) {
        std::istringstream ls(line); std::string col; int n = 0;
        while (ls >> col) { if (++n == 2) { if (!col.empty() && col.find_first_not_of("0123456789") == std::string::npos) return col; break; } }
    }
    return "";
}

// Find the BlueStacks instance that runs the game: connect to every HD-Player
// port, list adb devices, and keep the serial where the game process exists.
inline bool PickDevice() {
    if (!g_adb.empty() && !g_adbSerial.empty()) return true;
    if (!PickAdb()) return false;
    std::vector<int> ports;
    FindPlayerPorts(ports);
    for (int port : ports) {
        char buf[64]; sprintf_s(buf, "connect 127.0.0.1:%d", port);
        std::string out = Trim(AdbCmd(buf, 5000));
        LogF("ADB: %s -> %s", buf, out.c_str());
    }
    for (const std::string& s : AdbSerials()) {
        if (!GamePidOn(s).empty()) {
            g_adbSerial = s;
            LogF("ADB: device %s has the game", s.c_str());
            return true;
        }
    }
    return false;
}

inline uint64_t FindLibcsharpBase() {
    if (!PickDevice()) return 0;
    // game pid (UnityKillsMe)
    std::string pidStr = GamePidOn(g_adbSerial);
    {
        size_t a = pidStr.find_first_not_of(" \t\r\n");
        size_t b = pidStr.find_last_not_of(" \t\r\n");
        pidStr = (a == std::string::npos) ? "" : pidStr.substr(a, b - a + 1);
    }
    if (pidStr.empty()) return 0;

    // Android 11+ hides maps from shell; go through Magisk root.
    std::string maps = AdbShell("su -c 'cat /proc/" + pidStr + "/maps'");
    if (maps.find("libcsharp.so") == std::string::npos) return 0;
    g_mapsCache = maps;

    uint64_t base = 0;
    std::istringstream ss(maps); std::string line;
    while (std::getline(ss, line)) {
        if (line.find("libcsharp.so") == std::string::npos) continue;
        std::istringstream ls(line);
        std::string range, perms, off;
        ls >> range >> perms >> off;
        size_t dash = range.find('-');
        if (dash == std::string::npos) continue;
        uint64_t start = strtoull(range.substr(0, dash).c_str(), nullptr, 16);
        uint64_t foff = strtoull(off.c_str(), nullptr, 16);
        uint64_t b = start - foff; // base = mapping start - file offset (first mapping has 0)
        if (base == 0 || b < base) base = b;
    }
    return base;
}

// ---------------------------------------------------------------- translate + read/write
inline bool ConvertZ(uintptr_t gva, uintptr_t& gpa) {
    if (g_cpus.empty()) return false;
    int n = (int)g_cpus.size();
    for (int k = 0; k < n; k++) {
        int idx = (g_lastCpu + k) % n;
        uintptr_t p = 0;
        if (g_cast(g_cpus[idx], gva, &p) == 0) {
            g_lastCpu = idx;
            gpa = p;
            return true;
        }
    }
    return false;
}

// Read guest virtual memory, split at 4 KB guest page boundaries so every chunk
// is one contiguous GVA->GPA translation. Retries handle the cr3 race.
inline bool Read(uint64_t gva, void* buf, size_t len) {
    uint8_t* out = (uint8_t*)buf;
    size_t done = 0;
    while (done < len) {
        uint64_t cur = gva + done;
        size_t chunk = (size_t)(0x1000 - (cur & 0xFFF));
        if (chunk > len - done) chunk = len - done;
        bool ok = false;
        for (int attempt = 0; attempt < 6 && !ok; attempt++) {
            uintptr_t gpa = 0;
            if (ConvertZ((uintptr_t)cur, gpa)) {
                if (g_physRead(g_pVM, gpa, out + done, chunk) == 0) ok = true;
            }
            if (!ok) Sleep(1);
        }
        if (!ok) return false;
        done += chunk;
    }
    return true;
}

inline bool Write(uint64_t gva, const void* buf, size_t len) {
    const uint8_t* in = (const uint8_t*)buf;
    size_t done = 0;
    while (done < len) {
        uint64_t cur = gva + done;
        size_t chunk = (size_t)(0x1000 - (cur & 0xFFF));
        if (chunk > len - done) chunk = len - done;
        bool ok = false;
        for (int attempt = 0; attempt < 6 && !ok; attempt++) {
            uintptr_t gpa = 0;
            if (ConvertZ((uintptr_t)cur, gpa)) {
                if (g_write(g_pVM, gpa, (void*)(in + done), chunk) == 0) ok = true;
            }
            if (!ok) Sleep(1);
        }
        if (!ok) return false;
        done += chunk;
    }
    return true;
}

template <typename T> inline bool ReadT(uint64_t gva, T& out) { return Read(gva, &out, sizeof(T)); }
template <typename T> inline bool WriteT(uint64_t gva, const T& val) { return Write(gva, &val, sizeof(T)); }

} // namespace vmm
