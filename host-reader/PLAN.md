# MLBB Host-Side Reader — Rewrite Plan

**Goal:** Rewrite the MLBB cheat so the memory reader lives **host-side** (in BlueStacks' process), using the Syvorix `BstkVMM.dll` mechanism. This makes the cheat **invisible to MLBB's guest-side anti-cheat** — no guest process at all — while keeping ESP, minimap, zoom, and cooldowns.

**Reference source:** `C:\Users\fazep\Downloads\Syvorix` (Free Fire mod).
**Offset source:** `../OFFSETS.md` (canonical MLBB cheat sheet — drives everything).
**Current implementation being replaced:** `../helper` (Rust guest daemon) + `../pc/MlbbOverlay` (C# overlay).

---

## 1. Why host-side (the whole point)

Both bans happened with a **guest-side** reader:
- Ban #1 (~Nov 21): `/proc/<pid>/mem` as the primary path.
- Ban #2 (Dec 28): transient `/proc/pid/mem` pread fallback.

The current hardened setup (pure `process_vm_readv`, no `/proc/pid/mem`) is still a **guest process** the anti-cheat can probe: PPID/comm anomalies, thread count, fd table, deleted-exe symlink. `hidepid=2` + Shamiko hide it from non-root, but the anti-cheat may still be root or use indirect probes.

A **host-side reader** removes the guest process entirely. The guest anti-cheat only sees the Android guest; a DLL living in BlueStacks' `HD-Player.exe` is invisible to it. This is the strongest stealth available without a kernel module.

---

## 2. The Syvorix mechanism (what we reuse)

Syvorix reads guest memory through BlueStacks' native VMM API. The exact path, from `ESP/ESP LINES/Complementos.h`:

```cpp
// Function pointers resolved from BstkVMM.dll
PGMPhysReadFunc            ogPhysRead;  // read a GPA
PGMPhysSimpleWriteGCPhysFunc ogWrite;   // write a GPA
PGMPhysGCPtr2GCPhysFunc    ogCast;      // GVA -> GPA (uses CPU state)
VMMGetCpuByIdFunc          ogCPU;       // get CPU object

// Hook PGMPhysRead once to capture the live pVM pointer
int HookedPGMPhysRead(void* pVM, uintptr_t GCPhys, void* buf, size_t n) {
    if (!vmPtr) vmPtr = pVM;
    return ogPhysRead(pVM, GCPhys, buf, n);
}

// GVA -> GPA with a cache
bool ConvertZ(uintptr_t gva, uintptr_t& gpa) {
    if (cache.count(gva)) { gpa = cache[gva]; return true; }
    int st = ogCast(ogCPU(pVMAddr, 0), gva, &gpa);
    if (st != 0) return false;
    cache[gva] = gpa; return true;
}

// The reader: translate then read
template<typename T>
bool ReadZ(uintptr_t gva, T& out) {
    uintptr_t gpa;
    return ConvertZ(gva, gpa) && ogPhysRead(pVMAddr, gpa, &out, sizeof(T)) == 0;
}
```

**Key facts established:**
- `GetModuleHandleA("BstkVMM.dll")` is used with **no `LoadLibrary`** anywhere in the source → the mod runs **injected into `HD-Player.exe`**, where `BstkVMM.dll` is already loaded. This matches the user's note that the Free Fire cheat "injects a DLL into BlueStacks' process."
- It's fast: direct function calls into the VMM, not QEMU-monitor/gdbstub round-trips.
- Module base is found via a one-shot ADB read of the guest's `/proc/<pid>/maps` (`ShellGetAddressNoSuZ`), then the VMM API does all subsequent reads/writes.

---

## 3. MLBB mapping (what's new — from OFFSETS.md)

Free Fire uses `libil2cpp.so` + a generic IL2CPP walk. **MLBB is different** and that actually simplifies us:

| | Free Fire (Syvorix) | MLBB (this rewrite) |
|---|---|---|
| Game process | `com.dts.freefiremax` | `com.mobile.legends:UnityKillsMe` |
| Primary module | `libil2cpp.so` | `libcsharp.so` (module 3, Assembly-CSharp) |
| IL2CPP | standard | **custom metadata v1024** → no generic walker; use precomputed offsets |
| Object graph | walked at runtime | **fixed offsets in OFFSETS.md** |

Because MLBB's IL2CPP metadata is custom (v1024), we **don't walk IL2CPP structures** — we use the exact offsets already documented. This removes the riskiest part of a port.

**Chains to implement (all `libcsharp.so`-base-relative):**

- **BattleManager:** `libcsharp+0x556d008 → Il2CppClass*` → `+0xa8 static_fields` → `+0x0 Instance` → `bm+0x48` (local show), `bm+0x70 m_ShowPlayers`, `bm+0x78 m_ShowMonsters`. List layout: items `+0x10`, size `+0x18`, array `+0x20`.
- **ShowEntity (block 0x340):** `m_uGuid 0x198`, `m_ID 0x19c`, `m_Level 0x1a0`, `m_iType 0x78`, `m_Hp 0x1b4`, `m_HpMax 0x1b8`, `m_bDeath 0xcd`, `m_EntityCampType 0xd8`, `m_bInScreen 0x88`, `m_bRender 0x89`, `IsPlayer 0x8b`, `IsMonster 0x97`, `IsTower 0x62`, `IsSoldier 0x60`, `m_vCachePosition 0x29c`, `m_EntityObjPos 0x318`, `m_ShowSkinId 0x2c8`, `ShowCoolDownComp 0x108`, plus the 17-bit flags table.
- **Camera:** `libcsharp+0x555b0f0 GameMethod → +0xa8 → +0x10 mainCamera → +0x48 m_MainCamera → +0x10 native Camera*`. FOV `native+0x154` (default 30.0), dirty marker `native+0x4e0` (u16 `0x0101`), world-to-clip `native+0xd4` (16×f32 row-vector). Zoom 1.0–1.5 → FOV up to 45.0, 250 ms write pacing.
- **Cooldowns:** `ShowEntity+0x108 → comp`; `comp+0x18 _dicCD` (dict: entries `+0x18`, count `+0x20`, data `+0x20`); 24 B entries `{hash@0, next@4, key@8, pad@12, value u64@16}`; `CoolDownData`: spellID `+16`, `uiCoolTime +20`, `uiStartTime +28`; remaining = `max(0, uiStartTime + uiCoolTime − now)`. `CD_MIN_COOL_MS=1000`, `CD_SLOTS=8`.
- **Battle clock:** `libcsharp+0x55d33e0 → +0xa8 → +0x38 → +0x13c now`.

**What does NOT transfer from Syvorix:** FPS features (aimbot, bone reads, chams, sniperscope patch, fakelag). Those map to nothing in a MOBA. We drop them. The VMM layer + ImGui/D3D11 scaffolding DO transfer.

---

## 4. Architecture decision

**Recommended: self-contained injected C++ DLL (Syvorix-faithful).**
- Inject a C++ DLL into `HD-Player.exe`.
- Hook `PGMPhysRead` → capture `pVM`.
- Read guest memory via `ReadZ` (GVA→GPA→read).
- Write FOV via `PGMPhysSimpleWriteGCPhys` + dirty marker.
- Render ESP / minimap / zoom / cooldowns via ImGui + DirectX 11 (reuse Syvorix's `backends/imgui_impl_dx11` + `imgui_impl_win32`).

This is the true "rewrite using Syvorix," is maximally stealthy (host-side, no guest process), and is self-contained (no socket transport, no Rust helper, no separate overlay process).

**Alternative (less work on rendering, more integration complexity):** keep the C# `MlbbOverlay` for rendering and replace only the data path — a host-side reader feeds it instead of the Rust helper. Rejected as the primary plan because it keeps a two-process design and a transport layer, partially losing the "one invisible host DLL" benefit. Noted here so the choice is explicit.

---

## 5. Phase-by-phase build plan

### Phase 0 — Prove the VMM works for MLBB (the "100% it works" gate)
**Do this BEFORE any rendering.** A tiny console/DLL that:
1. Resolves `BstkVMM.dll` (injected into `HD-Player.exe`) and the four function pointers.
2. Hooks `PGMPhysRead`, captures `pVM`, gets CPU 0.
3. Finds `libcsharp.so` base via one-shot ADB: `cat /proc/$(pidof com.mobile.legends:UnityKillsMe)/maps | grep libcsharp` (handle the `:` in the process name — use `ps -A | grep` or quote properly if `pidof` fails).
4. Reads `libcsharp+0x556d008` → follows the BattleManager chain → prints `Instance`, `m_ShowPlayers` count.
5. **Success = sensible pointer values + a non-zero player count while in a match.**

This single phase de-risks: BstkVMM resolution, hook capture, GVA→GPA translation for `UnityKillsMe`, and the libcsharp base path. If Phase 0 passes, the rest is mechanical.

### Phase 1 — Memory reader library
Port `ReadZ`/`ConvertZ`/`InitializeZ` into a clean `vmm_reader.hpp`. Add typed helpers (`ReadF32`, `ReadU32`, `ReadVec3`, `ReadPointer`). Cache GVA→GPA. Handle emulator restart (re-capture `pVM`, re-find base).

### Phase 2 — Game structure walk
Implement the BattleManager → entity list → ShowEntity field reads and the camera/clock chains using the offsets above. Emit a per-frame `GameState` struct (entity positions, HP, type, camera matrix, clock).

### Phase 3 — Rendering
ImGui + D3D11 overlay window. World-to-screen via the camera's world-to-clip matrix (`native+0xd4`). Draw ESP boxes/names/HP, minimap, cooldown icons. Adapt Syvorix's ESP/chams rendering to MOBA entities (drop bones/aimbot).

### Phase 4 — Zoom (FOV write)
Write `native+0x154` (FOV) via `PGMPhysSimpleWriteGCPhys`, set dirty marker `native+0x4e0 = 0x0101`, pace at 250 ms. Zoom 1.0–1.5 → FOV 30.0–45.0.

### Phase 5 — Integration, stealth, soak test
- Remove/retire the Rust helper + socket transport for this path.
- Verify no guest-side process appears during a match.
- Soak: play several matches, confirm ESP/minimap/zoom stable and no crash on map load / team-fight spikes.

---

## 6. Critical open questions (resolved or gated in Phase 0)

1. **BstkVMM.dll access** → resolved: injected into `HD-Player.exe` (no `LoadLibrary` in source; `GetModuleHandleA` works). Phase 0 confirms.
2. **Does `PGMPhysRead` read `-w-p` (write-only GC heap) pages** that `process_vm_readv` failed on (`-EFAULT`)? Phase 0 must explicitly test a known `-w-p` region. If it fails, we need a fallback for those specific reads.
3. **GVA→GPA validity for `UnityKillsMe`** → Phase 0 tests the BattleManager chain end-to-end.
4. **libcsharp base discovery** → Phase 0 tests the ADB maps grep (and the `pidof` colon handling).
5. **Rendering integration** → decided: standalone C++ ImGui/D3D11 (Section 4).

---

## 7. Risks & mitigations

| Risk | Mitigation |
|---|---|
| `PGMPhysRead` can't read `-w-p` pages | Phase 0 test; if needed, fall back to a targeted read for those regions only |
| `pidof` fails on `:UnityKillsMe` | Use `ps -A \| grep UnityKillsMe` or read maps by resolved pid |
| Emulator restart invalidates `pVM`/base | Re-capture on window/pid change; re-run `InitializeZ` |
| Custom IL2CPP v1024 offsets drift on game update | Offsets are centralized in `OFFSETS.md`; re-derive only if the update breaks the chain |
| Injection trace in `HD-Player.exe` | Invisible to guest anti-cheat (host-side); acceptable |

---

## 8. What to do next (validation path to "100% it works")

1. **Run Phase 0** as a minimal probe (no rendering). This is the single go/no-go gate.
2. Confirm the five Phase-0 checks pass (BstkVMM resolve, hook capture, base find, BattleManager chain read, `-w-p` page read).
3. Only after Phase 0 passes, proceed to Phases 1–5.

**The plan is sound because:** the VMM mechanism is proven (Syvorix ships it), the MLBB offsets are already derived (OFFSETS.md), and MLBB's custom IL2CPP means we skip the riskiest port step (generic IL2CPP walking). The only true unknowns are the five Phase-0 gates, all testable in one small program before committing to the full build.