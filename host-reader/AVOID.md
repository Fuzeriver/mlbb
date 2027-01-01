# AVOID.md — how to stay undetected and stay fully external

Read this before fixing any bug or adding any feature. Every rule below exists to
protect one property: **the cheat lives in BlueStacks' `HD-Player.exe` (host) and
touches the game only through the VMM API. The guest (Android) sees a stock MLBB
install and no cheat process at all.**

**Why this is fragile:** both past bans were guest-side.
- Ban #1 (~Nov 21): `/proc/<pid>/mem` as the primary read path.
- Ban #2 (Dec 28): a transient `/proc/pid/mem` pread fallback.

The anti-cheat probed the guest reader process (PPID / comm / thread count / fd
table / deleted-exe symlink). Going host-side removed the guest process entirely,
which is why we are undetected now. **Every violation below re-introduces a thing
the guest anti-cheat can see.** When in doubt, ask: *"does the Android guest gain
any new knowledge, process, file, or syscall because of this change?"* If yes, it
probably breaks stealth.

---

## 1. Never add a guest-side process or daemon

- No Rust/Python/C helper running **inside Android**. No socket listener in the
  guest, no Magisk-module daemon, no `adb shell` loop, no background service.
- The old design (`../helper` guest daemon + `../pc/MlbbOverlay`) is the cautionary
  tale: a guest process is probe-able no matter how well it hides (Shamiko/hidepid
  only fool non-root probes).
- **Instead:** keep everything in the one injected host DLL. If a feature needs
  "something running," run it in `HD-Player.exe`, not in Android.

## 2. Never use the banned memory paths

- **`/proc/<pid>/mem`** — banned twice. Do not reintroduce it, even "temporarily"
  or "as a fallback." Ban #2 was exactly a transient fallback.
- **`process_vm_readv` / `process_vm_writev`** as the primary path — still a guest
  process reading another guest process; probe-able the same way.
- **ptrace / gdbserver / debugger attach** in the guest — visible.
- **Instead:** all reads/writes go through VMM: `PGMPhysRead`,
  `PGMPhysSimpleWriteGCPhys`, `PGMPhysGCPtr2GCPhys` (+ `VMMGetCpuById`), via
  `vmm::Read` / `vmm::Write` in `cheat/vmm.hpp`.

## 3. Keep the guest files and APK stock

- **No rebuilt/patched APK.** MLBB's signature + version checks must pass untouched.
- **No patched files in `/data`** (no modified `libcsharp.so` on disk, no swapped
  assets, no injected `.so` the game loads).
- **No guest-side framework the anti-cheat can enumerate:** LSPosed/Xposed/Zygisk
  modules, Magisk modules that hook the game, custom SELinux policy targeting MLBB.
- **Instead:** do everything by writing guest **memory** at runtime via VMM. The
  disk image stays identical to a clean install.

## 4. Never hook inside the guest

- **No inline/detour hooks into `libcsharp.so` or Unity** from the guest side. A
  guest hook is guest-visible (modified code page, trampoline, hooked import).
- The current MinHook is on `PGMPhysRead` **in `HD-Player.exe`** (host) and is
  removed right after `pVM` is captured — keep that pattern.
- **Instead:** if a feature wants to "intercept" a game action, prefer writing the
  relevant memory value through VMM over hooking a guest function. If a host-side
  hook is unavoidable, keep it in `HD-Player.exe`, minimize it, and remove it when
  done (like the pVM-capture hook).

## 5. Write plausible values — the server is the real judge

The guest anti-cheat is light, but the **MLBB server validates game state**. Avoid:
- Impossible damage / one-shot kills the server won't reconcile.
- Absurd gold/XP jumps, cooldowns reset faster than the server allows.
- Movement/attack speed beyond the game's max, teleport-scale position jumps.
- **Instead:** keep every written value inside the range a legitimate client could
  produce. If a feature is "cheaty," ask whether the server would accept it.
- Note: **client-only fields are safe to push hard** (camera FOV/zoom at
  `native+0x154` is never server-checked). Server-visible fields (damage, gold,
  cooldowns, position) are the ones to keep plausible.

## 6. Avoid client/server state mismatches

- Don't overwrite a field the game treats as **authoritative-from-server** and then
  re-validates against the server; a persistent mismatch is a tell.
- Before writing any field, know whether it is **display-only (local)** or
  **sent-to-server (validated)**. Writing a validated field to a wrong value can
  desync the client from what the server thinks.
- **Instead:** prefer fields that only affect local rendering/behavior, or write
  validated fields to values the server would itself produce.

## 7. Pace writes; don't fight the game's own writes

- Don't write the same field every frame when the game also writes it — the race
  causes flicker and a detectable churn pattern.
- Don't write a value that didn't change.
- **Instead:** write on-change only, and pace continuous writes (the FOV write is
  paced at ~250 ms — copy that pattern for any sustained write).

## 8. Keep ADB/shell use to the one-shot minimum

- The **only** allowed guest touchpoint today is the one-shot
  `su -c 'cat /proc/<pid>/maps'` to find the `libcsharp.so` base
  (`vmm::FindLibcsharpBase`). That's acceptable because it's a brief, standard
  adb/`su` call at startup and BlueStacks always exposes adb anyway.
- **Avoid growing it:** no continuous adb polling, no `adb shell` in the render or
  match loop, no repeated `pidof`/`ps` every frame.
- **If we ever want zero guest queries:** find the `libcsharp` base through VMM
  (scan guest memory for the ELF header, or read it from a known pointer) instead
  of adb. Treat that as a future stealth upgrade, not a requirement.

## 9. Know which writes are "seen by everyone" vs "local only"

- **Skins:** written at hero-**selection** time, the server broadcasts to all 10
  players. Written mid-match via `ShowEntity` (`m_ShowSkinId @0x2c8`), they are
  **local-only**. Don't assume a mid-match skin write is visible to teammates or
  enemies; don't "fix" a skin by adding a guest-side asset swap (that breaks §3).
- **Zoom/FOV, ESP, minimap, cooldown display:** purely client-side rendering —
  safe, nobody else sees them, the server doesn't check them.

## 10. Don't let convenience leak into the guest

Common "harmless" additions that actually break external-ness:
- A tiny guest-side helper "just to read one value" → a process (§1).
- A Magisk module "just to expose a pointer" → guest-visible (§3).
- A guest-side hook "just to log a call" → guest-visible (§4).
- A fallback "just to use /proc/pid/mem sometimes" → the exact Ban #2 path (§2).
- Continuous adb "just to poll HP" → guest churn (§8).

Each one is small, and each one is exactly what the anti-cheat looks for.

---

## Not a stealth concern (don't waste time on these)

- **DigiCert / trusted credentials, Private DNS, proxy/MITM:** network-layer
  knobs. Our cheat edits **memory**, not packets, and doesn't intercept traffic, so
  cert trust and DNS filtering don't affect what the guest anti-cheat sees. Only
  relevant if we ever add a real proxy/MITM component (we haven't).
- **Root/Magisk presence on the device:** pre-existing and already not flagged;
  our mod doesn't add root usage beyond the one-shot `su` in §8.
- **The injection trace in `HD-Player.exe`:** host-side, invisible to the guest.
  Acceptable and unavoidable.

---

## Pre-feature checklist

Before shipping any fix or feature, confirm:

1. Does the Android guest gain a **new process, file, hook, or syscall**? → if yes, redesign to stay host-side.
2. Does any read/write use **`/proc/<pid>/mem`, `process_vm_*`, or ptrace**? → replace with VMM.
3. Is every **written value plausible** to the server? → clamp to legit ranges.
4. Is the field **local-only or server-validated**? → write validated fields to server-consistent values.
5. Are sustained writes **paced and on-change**? → no per-frame churn.
6. Is **adb** used only for the one-shot base lookup? → no new polling loops.
7. Does the **APK / `/data` stay stock**? → no patched files.

If all seven pass, the change is as invisible as the current build.