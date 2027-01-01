// ============================================================================
//  room.hpp  -  read-only room player names (match-found / draft / loading)
//
//  The client receives a "battle load" message with the 10 room players
//  (uid, camp, nickname) when a room starts. It sits in the managed heap as an
//  LZ4 block, or as plain text once it is unpacked for the loading screen.
//  We only READ guest memory here: scan heap pages for player records, decode
//  the LZ4 block if needed, and return the names. No writes, no new processes.
// ============================================================================
#pragma once
#include "vmm.hpp"
#include <vector>
#include <string>
#include <cstring>
#include <cstdint>
#include <sstream>

namespace room {

struct Player {
    uint32_t uid = 0;
    int camp = 0;              // 1 = your team, 2 = enemy team (in this message)
    std::string name;
};

struct RoomInfo {
    std::vector<Player> players;
    uint64_t tick = 0;         // GetTickCount64() when found
};

struct Region { uint64_t s = 0, e = 0; };

// ---------------------------------------------------------------- helpers
inline std::string TrimStr(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

// Parse writable anonymous regions in the managed heap window (0x7000... - 0x8000...)
// from a /proc/<pid>/maps text.
inline bool ParseRegionMaps(const std::string& maps, std::vector<Region>& out) {
    out.clear();
    if (maps.empty()) return false;
    std::istringstream ss(maps);
    std::string line;
    while (std::getline(ss, line)) {
        std::istringstream ls(line);
        std::string range, perms, off, dev, inode;
        if (!(ls >> range >> perms >> off >> dev >> inode)) continue;
        if (perms.size() < 4 || perms[0] != 'r' || perms[1] != 'w') continue;
        std::string path;
        std::getline(ls, path);
        path = TrimStr(path);
        if (!path.empty() && path[0] != '[') continue;
        if (path == "[vvar]" || path == "[vdso]" || path == "[vsyscall]" ||
            path == "[vectors]" || path == "[stack]" || path == "[guard]") continue;
        size_t dash = range.find('-');
        if (dash == std::string::npos) continue;
        uint64_t s = strtoull(range.substr(0, dash).c_str(), nullptr, 16);
        uint64_t e = strtoull(range.substr(dash + 1).c_str(), nullptr, 16);
        if (e <= s) continue;
        if (s < 0x700000000000ULL || s >= 0x800000000000ULL) continue;
        out.push_back({ s, e });
    }
    return !out.empty();
}

// Regions from the maps text read once at startup (no ADB / su call here).
inline bool FetchRegions(std::vector<Region>& out) {
    out.clear();
    if (vmm::g_mapsCache.empty()) return false;
    return ParseRegionMaps(vmm::g_mapsCache, out);
}

inline bool FastPage(uint64_t gva, uint8_t* page) {
    uintptr_t gpa = 0;
    if (!vmm::ConvertZ((uintptr_t)gva, gpa)) return false;
    return vmm::g_physRead(vmm::g_pVM, gpa, page, 0x1000) == 0;
}

// Sequential page read, stops at the first unreadable page.
inline size_t ReadWindow(uint64_t gva, size_t maxLen, std::vector<uint8_t>& out) {
    out.clear();
    uint64_t cur = gva;
    size_t done = 0;
    while (done < maxLen) {
        size_t chunk = 0x1000 - (size_t)(cur & 0xFFF);
        if (chunk > maxLen - done) chunk = maxLen - done;
        out.resize(done + chunk);
        if (!vmm::Read(cur, out.data() + done, chunk)) { out.resize(done); break; }
        done += chunk;
        cur += chunk;
    }
    return done;
}

// Printable UTF-8 nickname (emoji bytes allowed), 1..48 bytes, no control bytes.
inline bool ValidName(const uint8_t* p, int n, std::string& out) {
    if (n < 1 || n > 48) return false;
    size_t i = 0;
    while (i < (size_t)n) {
        uint8_t c = p[i];
        if (c < 0x20 || c == 0x7F) return false;
        int extra = 0;
        if (c < 0x80) extra = 0;
        else if ((c & 0xE0) == 0xC0) extra = 1;
        else if ((c & 0xF0) == 0xE0) extra = 2;
        else if ((c & 0xF8) == 0xF0) extra = 3;
        else return false;
        if ((size_t)n - 1 < i + (size_t)extra) return false;
        for (int k = 1; k <= extra; k++)
            if ((p[i + k] & 0xC0) != 0x80) return false;
        i += 1 + (size_t)extra;
    }
    out.assign((const char*)p, (size_t)n);
    return true;
}

// Player record:  70 00 <uid varint> 01 <camp 1|2> [02 <slot>] 43 <len> <name>
inline void ParseRecords(const uint8_t* b, size_t n, std::vector<Player>& out,
                         std::vector<uint32_t>* offs = nullptr) {
    size_t j = 0;
    while (j + 12 <= n) {
        const void* f = memchr(b + j, 0x70, n - j - 1);
        if (!f) break;
        size_t p = (const uint8_t*)f - b;
        j = p + 1;
        if (b[p + 1] != 0x00) continue;
        size_t k = p + 2;
        uint64_t uid = 0;
        int sh = 0;
        bool uidOk = false;
        for (int c = 0; c < 5 && k < n; c++) {
            uint8_t x = b[k++];
            uid |= (uint64_t)(x & 0x7F) << sh;
            sh += 7;
            if (!(x & 0x80)) { uidOk = true; break; }
        }
        if (!uidOk || k + 2 > n) continue;
        if (uid < 100000) continue;   // account ids are big; rejects LZ4 false decodes
        if (b[k] != 0x01 || (b[k + 1] != 1 && b[k + 1] != 2)) continue;
        int camp = b[k + 1];
        k += 2;
        if (k + 2 <= n && b[k] == 0x02) k += 2;
        if (k + 2 > n || b[k] != 0x43) continue;
        int ln = b[k + 1];
        size_t s = k + 2;
        if (s + (size_t)ln >= n) continue;
        std::string nm;
        if (!ValidName(b + s, ln, nm)) continue;
        uint8_t nxt = b[s + ln];
        if (nxt < 0x01 || nxt > 0x20) continue;
        bool dup = false;
        for (auto& pl : out) if (pl.uid == (uint32_t)uid) { dup = true; break; }
        if (dup) continue;
        Player pl;
        pl.uid = (uint32_t)uid;
        pl.camp = camp;
        pl.name = nm;
        out.push_back(pl);
        if (offs) offs->push_back((uint32_t)p);
    }
}

// LZ4 block decoder. Stops on the first invalid back-reference (trailing bytes
// after the block) and keeps what it decoded.
inline bool Lz4Decode(const uint8_t* src, size_t n, size_t start, size_t maxOut,
                      std::vector<uint8_t>& out) {
    out.clear();
    size_t i = start;
    while (i < n && out.size() < maxOut) {
        uint8_t tok = src[i++];
        size_t ll = tok >> 4;
        if (ll == 15) {
            for (;;) {
                if (i >= n) return !out.empty();
                uint8_t x = src[i++];
                ll += x;
                if (ll > maxOut) return false;
                if (x != 255) break;
            }
        }
        if (i + ll > n) return false;
        out.insert(out.end(), src + i, src + i + ll);
        i += ll;
        if (i + 2 > n) break;
        size_t off = (size_t)src[i] | ((size_t)src[i + 1] << 8);
        i += 2;
        size_t ml = (size_t)(tok & 15) + 4;
        if ((tok & 15) == 15) {
            for (;;) {
                if (i >= n) return !out.empty();
                uint8_t x = src[i++];
                ml += x;
                if (ml > maxOut) return false;
                if (x != 255) break;
            }
        }
        if (off == 0 || off > out.size()) break;
        if (out.size() + ml > maxOut) return false;
        for (size_t k = 0; k < ml; k++) out.push_back(out[out.size() - off]);
    }
    return !out.empty();
}

// Record found at recGva: read the plain buffer around it; if not enough
// records there, try to LZ4-decode a compressed block that starts shortly
// before it.
inline bool TryRecordGva(uint64_t recGva, RoomInfo& out, int& how) {
    std::vector<uint8_t> win;
    size_t n = ReadWindow(recGva, 32768, win);
    if (n >= 16) {
        std::vector<Player> recs;
        ParseRecords(win.data(), n, recs);
        if (recs.size() >= 3) { out.players = recs; how = 1; return true; }
    }
    const size_t BACK = 400, FWD = 8192;
    if (recGva < BACK + 0x10000) return false;
    n = ReadWindow(recGva - BACK, BACK + FWD, win);
    if (n <= BACK + 16) return false;
    std::vector<Player> best;
    std::vector<uint8_t> dec;
    for (size_t st = 0; st + 2 < BACK; st++) {
        if (!Lz4Decode(win.data(), n, st, 65536, dec)) continue;
        std::vector<Player> recs;
        ParseRecords(dec.data(), dec.size(), recs);
        if (recs.size() > best.size()) best.swap(recs);
        if (best.size() >= 10) break;
    }
    if (best.size() >= 3) { out.players = best; how = 2; return true; }
    return false;
}

inline bool RecordAt(uint64_t gva) {
    std::vector<uint8_t> b;
    size_t n = ReadWindow(gva, 96, b);
    if (n < 20) return false;
    std::vector<Player> pr;
    std::vector<uint32_t> offs;
    ParseRecords(b.data(), n, pr, &offs);
    return !pr.empty() && !offs.empty() && offs[0] == 0;
}

// Scan the heap regions for player records and return the biggest room list.
inline bool ScanHeap(const std::vector<Region>& regs, RoomInfo& out, int& how,
                     const volatile bool* stopFlag, uint64_t* hitRegion = nullptr) {
    std::vector<uint8_t> page(0x1000);
    std::vector<Player> best;
    int bestHow = 0;
    for (const auto& r : regs) {
        for (uint64_t gva = r.s; gva < r.e; gva += 0x1000) {
            if (stopFlag && !*stopFlag) break;
            if (best.size() >= 10) break;
            if (!FastPage(gva, page.data())) continue;
            std::vector<Player> pr;
            std::vector<uint32_t> offs;
            ParseRecords(page.data(), 0x1000, pr, &offs);
            for (size_t q = 0; q < offs.size(); q++) {
                RoomInfo cand;
                int h = 0;
                if (TryRecordGva(gva + offs[q], cand, h) && cand.players.size() > best.size()) {
                    best.swap(cand.players);
                    bestHow = h;
                    if (hitRegion) *hitRegion = r.s;
                }
            }
            // records starting in the last bytes of the page (cross the boundary)
            for (size_t i = 0x1000 - 64; i + 1 < 0x1000; i++) {
                if (page[i] == 0x70 && page[i + 1] == 0x00) {
                    uint64_t g = gva + i;
                    if (RecordAt(g)) {
                        RoomInfo cand;
                        int h = 0;
                        if (TryRecordGva(g, cand, h) && cand.players.size() > best.size()) {
                            best.swap(cand.players);
                            bestHow = h;
                            if (hitRegion) *hitRegion = r.s;
                        }
                    }
                }
            }
        }
        if (best.size() >= 10) break;
    }
    if (best.size() >= 3) {
        out.players = best;
        how = bestHow;
        return true;
    }
    return false;
}

} // namespace room
