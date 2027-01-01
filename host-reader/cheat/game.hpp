// ============================================================================
//  game.hpp  -  MLBB structure walk (offsets from OFFSETS.md) + zoom write
// ============================================================================
#pragma once
#include "vmm.hpp"
#include <vector>
#include <string>
#include <cmath>
#include <cstring>

namespace game {

// ---------------------------------------------------------------- offsets
static const uint64_t OFF_BM_CLASS_SLOT    = 0x556d008;
static const uint64_t OFF_CLASS_STATIC     = 0xa8;
static const uint64_t OFF_BM_LOCAL_SHOW    = 0x48;
static const uint64_t OFF_BM_SHOW_PLAYERS  = 0x70;
static const uint64_t OFF_BM_SHOW_MONSTERS = 0x78;
static const uint64_t LIST_ITEMS = 0x10, LIST_SIZE = 0x18, ARRAY_DATA = 0x20;

static const uint64_t OFF_GM_CLASS_SLOT    = 0x555b0f0;
static const uint64_t OFF_GM_MAIN_CAMERA   = 0x10;
static const uint64_t OFF_SMF_MAIN_CAMERA  = 0x48;
static const uint64_t OFF_CAM_NATIVE       = 0x10;
static const uint64_t OFF_CAM_FOV          = 0x154;
static const uint64_t OFF_CAM_DIRTY        = 0x4e0;
static const uint64_t OFF_CAM_VP           = 0xd4;

static const uint64_t OFF_CLOCK_CLASS_SLOT = 0x55d33e0;
static const uint64_t OFF_CLOCK_STATIC_OBJ = 0x38;
static const uint64_t OFF_CLOCK_NOW        = 0x13c;

// ShowEntity fields
static const int SE_GUID = 0x198, SE_ID = 0x19c, SE_LEVEL = 0x1a0;
static const int SE_TYPE = 0x78, SE_GROUP = 0x5c;
static const int SE_HP = 0x1b4, SE_HPMAX = 0x1b8, SE_DEAD = 0xcd;
static const int SE_CAMP = 0xd8;
static const int SE_INSCREEN = 0x88, SE_RENDER = 0x89, SE_IS_PLAYER = 0x8b;
static const int SE_IS_MONSTER = 0x97, SE_IS_TOWER = 0x62, SE_IS_BUILDING = 0x61;
static const int SE_IS_SOLDIER = 0x60, SE_IS_WILD_MONSTER = 0x64, SE_IS_BOSS = 0x8e;
static const int SE_IS_SUMMONS = 0x91, SE_IS_PLAYER_SUMMONS = 0x8c, SE_HERO_SUMMONS = 0x8d;
static const int SE_IS_MAIN_TOWER = 0x96, SE_SELF = 0x258;
static const int SE_POS = 0x29c, SE_OBJ_POS = 0x318, SE_SHOW_SKIN = 0x2c8;
static const int SE_CD_COMP = 0x108;
static const int SE_BLOCK = 0x340;

static const uint64_t CD_COMP_DIC = 0x18;
static const uint32_t CD_MIN_COOL_MS = 1000;

// entity flags (same bits as the old helper/protocol)
enum : uint32_t {
    F_PLAYER = 1u << 0, F_MONSTER = 1u << 1, F_TOWER = 1u << 2, F_BUILDING = 1u << 3,
    F_SOLDIER = 1u << 4, F_DEAD = 1u << 5, F_SELF = 1u << 6, F_BOSS = 1u << 7,
    F_SUMMON = 1u << 8, F_WILD_MONSTER = 1u << 9, F_IN_PLAYERS = 1u << 10,
    F_IN_MONSTERS = 1u << 11, F_MAIN_TOWER = 1u << 12, F_RENDER = 1u << 15, F_INSCREEN = 1u << 16,
};

// ---------------------------------------------------------------- data
struct CdSlot {
    uint8_t slot = 0xFF;
    uint32_t remainMs = 0;
    uint32_t totalMs = 0;
};

struct Entity {
    uint64_t addr = 0;
    uint32_t guid = 0;
    int heroId = 0;
    int hp = 0, hpMax = 0;
    int camp = 0;
    uint32_t flags = 0;
    float x = 0, y = 0, z = 0;
    float ox = 0, oy = 0, oz = 0;
    int showSkin = 0;
    int level = 0;
    int group = 0;
    int entityType = 0;
    CdSlot cds[8];
    int cdCount = 0;
    int respawnRemainMs = -1;      // dead neutral camp respawn countdown (-1 = not applicable)

    bool IsPlayer() const { return (flags & F_PLAYER) != 0; }
    bool IsMonster() const { return (flags & F_MONSTER) != 0; }
    bool IsTower() const { return (flags & F_TOWER) != 0 || (flags & F_MAIN_TOWER) != 0; }
    bool IsBuilding() const { return (flags & F_BUILDING) != 0; }
    bool IsSoldier() const { return (flags & F_SOLDIER) != 0; }
    bool IsBoss() const { return (flags & F_BOSS) != 0; }
    bool IsWildMonster() const { return (flags & F_WILD_MONSTER) != 0; }
    bool IsDead() const { return (flags & F_DEAD) != 0; }
    bool IsSelf() const { return (flags & F_SELF) != 0; }
    bool IsTargetMonster() const {
        return IsMonster() && !IsPlayer() && (heroId == 2002 || heroId == 2003 || heroId == 2004 || heroId == 2005);
    }
};

struct GameState {
    int status = 0;                 // 0 no base, 1 no instance, 2 ok
    uint32_t localGuid = 0;
    int localCamp = 0;
    uint32_t localHeroId = 0;
    uint32_t gameNow = 0;
    float vp[16] = { 0 };
    bool hasCam = false;
    float fov = 0;
    uint64_t camNative = 0;
    std::vector<Entity> ents;
    uint64_t snapshotTick = 0;
    bool HasCamera() const { return hasCam && (vp[15] != 0 || vp[11] != 0 || vp[7] != 0); }
    bool TryProject(float x, float y, float z, float& sx, float& sy) const {
        const float* m = vp;
        double cx = x * m[0] + y * m[4] + z * m[8] + m[12];
        double cy = x * m[1] + y * m[5] + z * m[9] + m[13];
        double cw = x * m[3] + y * m[7] + z * m[11] + m[15];
        if (cw <= 0.001) { sx = sy = 0; return false; }
        sx = (float)((cx / cw * 0.5 + 0.5) * 1920.0);
        sy = (float)((1.0 - (cy / cw * 0.5 + 0.5)) * 1080.0);
        return true;
    }
};

// ---------------------------------------------------------------- hero names
inline const char* HeroName(int heroId, int showSkin) {
    static const char* kNames[] = {
        nullptr, "Miya","Balmond","Saber","Alice","Nana","Tigreal","Alucard","Karina","Akai","Franco",
        "Bane","Bruno","Clint","Rafaela","Eudora","Zilong","Fanny","Layla","Minotaur","Lolita",
        "Hayabusa","Freya","Gord","Natalia","Kagura","Chou","Sun","Alpha","Ruby","Yi Sun-shin",
        "Moskov","Johnson","Cyclops","Estes","Hilda","Aurora","Lapu-Lapu","Vexana","Roger","Karrie",
        "Gatotkaca","Harley","Irithel","Grock","Argus","Odette","Lancelot","Diggie","Hylos","Zhask",
        "Helcurt","Pharsa","Lesley","Jawhead","Angela","Gusion","Valir","Martis","Uranus","Hanabi",
        "Chang'e","Kaja","Selena","Aldous","Claude","Vale","Leomord","Lunox","Hanzo","Belerick",
        "Kimmy","Thamuz","Harith","Minsitthar","Kadita","Faramis","Badang","Khufra","Granger","Guinevere",
        "Esmeralda","Terizla","X.Borg","Ling","Dyrroth","Lylia","Baxia","Masha","Wanwan","Silvanna",
        "Cecilion","Carmilla","Atlas","Popol","Yu Zhong","Luo Yi","Benedetta","Khaleed","Barats","Brody",
        "Yve","Mathilda","Paquito","Gloo","Beatrix","Phoveus","Natan","Aulus","Aamon","Valentina",
        "Edith","Floryn","Yin","Melissa","Xavier","Julian","Fredrinn","Joy","Novaria","Arlott",
        "Ixia","Nolan","Cici","Chip","Zhuxin","Suyou","Lukas","Kalea","Zetian","Obsidia",
        "Sora","Marcel","Hirara","Dori"
    };
    const int kMax = (int)(sizeof(kNames) / sizeof(kNames[0])) - 1;
    static char fallback[16];
    if (heroId >= 1 && heroId <= kMax) return kNames[heroId];
    if (showSkin >= 1010) {
        int derived = showSkin / 10 - 100;
        if (derived >= 1 && derived <= kMax) return kNames[derived];
    }
    snprintf(fallback, sizeof(fallback), "#%d", heroId);
    return fallback;
}

inline const char* MonsterName(int id) {
    switch (id) {
    case 2002: return "Lord";
    case 2003: return "Turtle";
    case 2004: return "Red Buff";
    case 2005: return "Blue Buff";
    default: return "Monster";
    }
}

inline bool PtrOk(uint64_t p) { return p >= 0x10000 && (p & 7) == 0 && p < 0x0000800000000000ULL; }

inline int ResolveHeroId(int heroId, int showSkin = 0) {
    if (heroId >= 1 && heroId <= 134) return heroId;
    if (showSkin >= 1010) {
        int derived = showSkin / 10 - 100;
        if (derived >= 1 && derived <= 134) return derived;
    }
    return 0;
}

// Minimap icon name for a neutral monster id (same mapping as the C# overlay).
inline const char* MonsterIconName(int id) {
    switch (id) {
    case 2004: case 2005: return "Map_BuffAtk";
    case 2006: case 2008: case 2009: return "Map_BuffRecover";
    case 2011: return "Map_BuffGold";
    case 2050: case 2051: case 2052: case 2053: return "Map_BuffWind";
    case 2056: return "Map_Monster03";
    default: return nullptr;
    }
}

inline bool IsCampMonsterId(int id) {
    return id == 2002 || id == 2003 || MonsterIconName(id) != nullptr;
}

inline int RespawnSec(int id) {
    switch (id) {
    case 2002: return 180;
    case 2003: return 120;
    case 2004: case 2005: return 90;
    case 2050: case 2051: case 2052: case 2053: return 60;
    case 2011: return 120;
    case 2056: return 120;
    default: return 60;
    }
}

// ---------------------------------------------------------------- list read
inline void ReadList(uint64_t list, std::vector<uint64_t>& out) {
    if (!PtrOk(list)) return;
    uint8_t hdr[0x20];
    if (!vmm::Read(list + LIST_ITEMS, hdr, sizeof(hdr))) return;
    uint64_t items; int32_t size;
    memcpy(&items, hdr + 0, 8);
    memcpy(&size, hdr + 8, 4);
    if (!PtrOk(items) || size <= 0 || size > 512) return;
    std::vector<uint64_t> buf((size_t)size);
    if (!vmm::Read(items + ARRAY_DATA, buf.data(), buf.size() * 8)) return;
    for (int i = 0; i < size; i++) if (PtrOk(buf[i])) out.push_back(buf[i]);
}

// ---------------------------------------------------------------- cooldowns
inline void ReadCds(uint64_t entity, int heroId, uint32_t now, Entity& e) {
    e.cdCount = 0;
    if (heroId <= 0) return;
    uint64_t comp = 0;
    if (!vmm::ReadT(entity + SE_CD_COMP, comp) || !PtrOk(comp)) return;
    // comp+0x18 is a pointer to the cooldown dictionary, not the dictionary itself
    uint64_t dict = 0;
    if (!vmm::ReadT(comp + CD_COMP_DIC, dict) || !PtrOk(dict)) return;
    uint8_t dh[0x28];
    if (!vmm::Read(dict, dh, sizeof(dh))) return;
    uint64_t entries; int32_t count;
    memcpy(&entries, dh + 0x18, 8);
    memcpy(&count, dh + 0x20, 4);
    if (!PtrOk(entries) || count <= 0 || count > 512) return;
    std::vector<uint8_t> ebuf((size_t)count * 24);
    if (!vmm::Read(entries + ARRAY_DATA, ebuf.data(), ebuf.size())) return;

    uint32_t base = (uint32_t)heroId * 100u;
    int64_t bestRem[10] = { 0 };
    uint32_t bestTotal[10] = { 0 };
    bool seen[10] = { false };

    for (int i = 0; i < count; i++) {
        const uint8_t* ent = &ebuf[(size_t)i * 24];
        int32_t key; uint64_t val;
        memcpy(&key, ent + 8, 4);
        memcpy(&val, ent + 16, 8);
        if (!PtrOk(val)) continue;
        if (key < (int32_t)base || key >= (int32_t)(base + 100) || (uint32_t)(key - base) < 10) continue;
        uint8_t cd[16];
        if (!vmm::Read(val + 16, cd, sizeof(cd))) continue;
        int32_t sid; uint32_t cool, start;
        memcpy(&sid, cd + 0, 4);
        memcpy(&cool, cd + 4, 4);
        memcpy(&start, cd + 12, 4);
        if (sid < (int32_t)base || sid >= (int32_t)(base + 100)) continue;
        uint32_t slot = (uint32_t)(sid - base) / 10u;
        if (slot < 1 || slot > 9) continue;
        if (cool < CD_MIN_COOL_MS || cool > 1000000u) continue;
        int64_t rem = (int64_t)start + (int64_t)cool - (int64_t)now;
        if (rem < 0) rem = 0;
        if (rem > (int64_t)cool) rem = cool;
        if (!seen[slot] || rem > bestRem[slot]) {
            seen[slot] = true;
            bestRem[slot] = rem;
            bestTotal[slot] = cool;
        }
    }
    for (int s = 1; s <= 9 && e.cdCount < 8; s++) {
        if (!seen[s]) continue;
        CdSlot& c = e.cds[e.cdCount++];
        c.slot = (uint8_t)s;
        c.remainMs = (uint32_t)bestRem[s];
        c.totalMs = bestTotal[s];
    }
}

// ---------------------------------------------------------------- camera / clock
inline void ReadCamera(GameState& st) {
    st.hasCam = false;
    uint64_t cls = 0, sf = 0, sfObj = 0, sfManaged = 0, nativeCam = 0;
    if (!vmm::ReadT(vmm::g_libcBase + OFF_GM_CLASS_SLOT, cls) || !PtrOk(cls)) return;
    if (!vmm::ReadT(cls + OFF_CLASS_STATIC, sf) || !PtrOk(sf)) return;
    if (!vmm::ReadT(sf + OFF_GM_MAIN_CAMERA, sfObj) || !PtrOk(sfObj)) return;
    if (!vmm::ReadT(sfObj + OFF_SMF_MAIN_CAMERA, sfManaged) || !PtrOk(sfManaged)) return;
    if (!vmm::ReadT(sfManaged + OFF_CAM_NATIVE, nativeCam) || !PtrOk(nativeCam)) return;
    st.camNative = nativeCam;
    vmm::ReadT(nativeCam + OFF_CAM_FOV, st.fov);
    if (vmm::Read(nativeCam + OFF_CAM_VP, st.vp, sizeof(st.vp))) st.hasCam = true;
}

inline uint32_t ReadClock() {
    uint64_t cls = 0, sf = 0, obj = 0;
    uint32_t now = 0;
    if (!vmm::ReadT(vmm::g_libcBase + OFF_CLOCK_CLASS_SLOT, cls) || !PtrOk(cls)) return 0;
    if (!vmm::ReadT(cls + OFF_CLASS_STATIC, sf) || !PtrOk(sf)) return 0;
    if (!vmm::ReadT(sf + OFF_CLOCK_STATIC_OBJ, obj) || !PtrOk(obj)) return 0;
    vmm::ReadT(obj + OFF_CLOCK_NOW, now);
    return now;
}

// ---------------------------------------------------------------- entity walk
inline void ReadEntities(GameState& st) {
    st.ents.clear();
    uint64_t bmClass = 0, sf = 0, bm = 0;
    if (!vmm::ReadT(vmm::g_libcBase + OFF_BM_CLASS_SLOT, bmClass) || !PtrOk(bmClass)) { st.status = 1; return; }
    if (!vmm::ReadT(bmClass + OFF_CLASS_STATIC, sf) || !PtrOk(sf)) { st.status = 1; return; }
    if (!vmm::ReadT(sf, bm) || !PtrOk(bm)) { st.status = 1; return; }
    st.status = 2;

    uint8_t bmraw[0x38];
    if (!vmm::Read(bm + OFF_BM_LOCAL_SHOW, bmraw, sizeof(bmraw))) return;
    uint64_t localPtr, localPlayers, summons, showPlayers, showMonsters;
    memcpy(&localPtr,     bmraw + 0x00, 8);
    memcpy(&localPlayers, bmraw + 0x08, 8);
    memcpy(&summons,      bmraw + 0x10, 8);
    memcpy(&showPlayers,  bmraw + 0x28, 8);
    memcpy(&showMonsters, bmraw + 0x30, 8);

    struct Ref { uint64_t ptr; uint32_t flags; };
    std::vector<Ref> refs;
    refs.reserve(128);
    auto add = [&](uint64_t ptr, uint32_t flag) {
        for (auto& r : refs) if (r.ptr == ptr) { r.flags |= flag; return; }
        refs.push_back({ ptr, flag });
    };
    std::vector<uint64_t> tmp;
    tmp.reserve(64);
    ReadList(showPlayers, tmp);  for (auto p : tmp) add(p, F_IN_PLAYERS);
    tmp.clear(); ReadList(showMonsters, tmp); for (auto p : tmp) add(p, F_IN_MONSTERS);
    tmp.clear(); ReadList(localPlayers, tmp); for (auto p : tmp) add(p, 0);
    tmp.clear(); ReadList(summons, tmp);      for (auto p : tmp) add(p, 0);
    if (PtrOk(localPtr)) add(localPtr, F_SELF);

    uint32_t now = st.gameNow;
    std::vector<uint8_t> raw(SE_BLOCK);
    for (auto& ref : refs) {
        if (!vmm::Read(ref.ptr, raw.data(), raw.size())) continue;
        const uint8_t* b = raw.data();
        Entity e;
        e.addr = ref.ptr;
        memcpy(&e.guid, b + SE_GUID, 4);
        memcpy(&e.heroId, b + SE_ID, 4);
        memcpy(&e.level, b + SE_LEVEL, 4);
        memcpy(&e.hp, b + SE_HP, 4);
        memcpy(&e.hpMax, b + SE_HPMAX, 4);
        memcpy(&e.camp, b + SE_CAMP, 4);
        memcpy(&e.showSkin, b + SE_SHOW_SKIN, 4);
        memcpy(&e.group, b + SE_GROUP, 2); // low 16 bits
        memcpy(&e.entityType, b + SE_TYPE, 4);
        memcpy(&e.x, b + SE_POS + 0, 4);
        memcpy(&e.y, b + SE_POS + 4, 4);
        memcpy(&e.z, b + SE_POS + 8, 4);
        memcpy(&e.ox, b + SE_OBJ_POS + 0, 4);
        memcpy(&e.oy, b + SE_OBJ_POS + 4, 4);
        memcpy(&e.oz, b + SE_OBJ_POS + 8, 4);

        uint32_t f = ref.flags;
        if (b[SE_IS_PLAYER])      f |= F_PLAYER;
        if (b[SE_IS_MONSTER])     f |= F_MONSTER;
        if (b[SE_IS_TOWER])       f |= F_TOWER;
        if (b[SE_IS_BUILDING])    f |= F_BUILDING;
        if (b[SE_IS_SOLDIER])     f |= F_SOLDIER;
        if (b[SE_DEAD])           f |= F_DEAD;
        if (b[SE_SELF] || ref.ptr == localPtr) f |= F_SELF;
        if (b[SE_IS_BOSS])        f |= F_BOSS;
        if (b[SE_IS_SUMMONS])     f |= F_SUMMON;
        if (b[SE_IS_WILD_MONSTER]) f |= F_WILD_MONSTER;
        if (b[SE_IS_MAIN_TOWER])  f |= F_MAIN_TOWER;
        if (b[SE_RENDER])         f |= F_RENDER;
        if (b[SE_INSCREEN])       f |= F_INSCREEN;
        e.flags = f;

        if (e.IsSelf() && st.localGuid == 0) {
            st.localGuid = e.guid;
            st.localCamp = e.camp;
            st.localHeroId = (uint32_t)e.heroId;
        }
        if (e.IsPlayer() && !e.IsSelf()) {
            ReadCds(ref.ptr, e.heroId, now, e);
        }
        st.ents.push_back(e);
    }
}

// ---------------------------------------------------------------- zoom
struct ZoomState {
    bool  haveOrig = false;
    float origFov = 0;
    DWORD lastWrite = 0;
    bool  pendingDirty = false;
    float vpBefore[16] = { 0 };
};

inline bool SameVp(const float* a, const float* b) {
    for (int i = 0; i < 16; i++) if (fabsf(a[i] - b[i]) > 1e-6f) return false;
    return true;
}

// Apply the zoom factor (1.0 = off, up to 1.5 = FOV 45) to the native camera.
// Same write rules as the old helper: 250 ms pacing, restore when off, and the
// dirty marker (native+0x4e0 = u16 0x0101) only if the VP matrix did not rebuild.
inline void ApplyZoom(const GameState& st, float zoom, ZoomState& zs, bool force = false) {
    bool active = zoom > 1.0001f;
    uint64_t native = st.camNative;
    if (!PtrOk(native)) {
        zs.haveOrig = false;
        zs.pendingDirty = false;
        return;
    }
    if (zs.pendingDirty) {
        float now[16];
        if (vmm::Read(native + OFF_CAM_VP, now, sizeof(now))) {
            if (SameVp(zs.vpBefore, now)) {
                uint16_t dirty = 0x0101;
                vmm::WriteT(native + OFF_CAM_DIRTY, dirty);
            }
        }
        zs.pendingDirty = false;
    }
    float cur = 0;
    if (!vmm::ReadT(native + OFF_CAM_FOV, cur) || !(cur > 0.001f && cur < 179.5f)) return;

    DWORD nowTick = GetTickCount();
    bool canWrite = (nowTick - zs.lastWrite) >= 250 || force;

    auto doWrite = [&](float target) {
        float vp[16];
        bool haveVp = vmm::Read(native + OFF_CAM_VP, vp, sizeof(vp));
        if (vmm::WriteT(native + OFF_CAM_FOV, target)) {
            zs.lastWrite = nowTick;
            if (haveVp) { memcpy(zs.vpBefore, vp, sizeof(vp)); zs.pendingDirty = true; }
        }
    };

    if (active) {
        if (zoom > 1.5f) zoom = 1.5f;
        if (!zs.haveOrig) { zs.origFov = cur; zs.haveOrig = true; }
        float target = zs.origFov * zoom;
        if (target < 1.0f) target = 1.0f;
        if (target > 179.0f) target = 179.0f;
        if (fabsf(cur - target) > 0.01f && canWrite) doWrite(target);
    } else if (zs.haveOrig) {
        if (fabsf(cur - zs.origFov) > 0.01f) {
            if (canWrite) doWrite(zs.origFov);
        } else {
            zs.haveOrig = false;
        }
    }
}

// Restore the original FOV on exit. Writes the value back, then checks whether the
// camera VP matrix rebuilt; if not, sets the dirty marker (native+0x4e0) to force a
// rebuild, and repeats a few times so the game really drops the zoom.
inline void RestoreZoom(uint64_t native, float origFov) {
    if (!PtrOk(native) || !(origFov > 0.001f && origFov < 179.5f)) return;
    for (int attempt = 0; attempt < 8; attempt++) {
        float cur = 0;
        if (!vmm::ReadT(native + OFF_CAM_FOV, cur)) return;
        float vpBefore[16];
        bool haveVp = vmm::Read(native + OFF_CAM_VP, vpBefore, sizeof(vpBefore));
        if (fabsf(cur - origFov) > 0.01f)
            vmm::WriteT(native + OFF_CAM_FOV, origFov);
        Sleep(280);
        float vpAfter[16];
        bool haveAfter = vmm::Read(native + OFF_CAM_VP, vpAfter, sizeof(vpAfter));
        bool rebuilt = haveVp && haveAfter && !SameVp(vpBefore, vpAfter);
        if (rebuilt) {
            float chk = 0;
            if (vmm::ReadT(native + OFF_CAM_FOV, chk) && fabsf(chk - origFov) <= 0.01f) return;
        } else {
            uint16_t dirty = 0x0101;
            vmm::WriteT(native + OFF_CAM_DIRTY, dirty);
            Sleep(80);
            float chk = 0;
            if (attempt >= 1 && vmm::ReadT(native + OFF_CAM_FOV, chk) && fabsf(chk - origFov) <= 0.01f) return;
        }
    }
}

} // namespace game
