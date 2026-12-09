// QuicksilverVI - Quicksilver Powers for GTA VI 1.0.2.1 (VISE ASI plugin).
//
// A + D-pad Left: toggle slow motion.
// D-pad Right / Left: Jason's speed up / down in slow motion.
// D-pad Down: reset his speed.
//
// In slow motion Jason runs in real time while the world crawls. Optional
// effects (hand and feet trails, touch ragdoll, smash, melee) are set in the ini.
// See README.md for the keys.
//
#include <vise_game.hpp>

#include <windows.h>
#include <tlhelp32.h>
#include <xmmintrin.h>

#include <atomic>
#include <cmath>
#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string_view>
#include <intrin.h>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace {

constexpr float kSlowScale = 0.05f;
constexpr double kChordLock = 0.35;

// Binary-verified RVAs (1.0.2.1).
constexpr std::uintptr_t kTimeScaleLockRva = 0x098F8278u; // SET_TIME_SCALE's lock
constexpr std::uintptr_t kGameDtRva = 0x0ABBEF4Cu;        // game timeset dt
constexpr std::uintptr_t kGameInvDtRva = 0x0ABBEF54u;     // game timeset 1/dt
constexpr std::uintptr_t kDtWinExitRva = 0x0395D74Bu;     // return from a ped's motion update: cmp byte [flag],1
constexpr std::uintptr_t kDtWinFlagRva = 0x09090778u;     // the flag that cmp reads
constexpr std::uintptr_t kGameDtMsRva = 0x0ABBEF50u;      // game timeset dt in ms
constexpr std::uintptr_t kPhysLevelRva = 0x0ABBF348u;     // physics level: +0x28 object table
constexpr std::uintptr_t kTimeset1DtRva = 0x0AB5D01Cu;
constexpr std::uintptr_t kTimeset3DtRva = 0x074FA564u;
constexpr std::uintptr_t kTimeset5DtRva = 0x0856C6C0u;
constexpr std::uintptr_t kLocalPlayerRva = 0x0AB56E38u;   // CPed* of Jason
constexpr std::uintptr_t kCompStrideRva = 0x0ABBEECCu;    // ped ECS: u32 stride
constexpr std::uintptr_t kCompMapRva = 0x0ABBEED8u;       // ped ECS: u16 map
constexpr std::uintptr_t kCompPoolsRva = 0x0ABBEEE8u;     // ped ECS: {base,size}[]
constexpr std::uintptr_t kFsmUpdateRva = 0x05281FA0u;     // task FSM update(dt in xmm3)
constexpr std::uint8_t kFsmPrologue[8] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54};

constexpr DWORD kSetDrCode = 0xE0515301u;
constexpr int kMaxComps = 128;
constexpr std::uint64_t kPedSize = 0x100; // entity pool stride: the next entity starts at +0x100
constexpr int kPhaseTicks = 6;

struct State {
    vise::Host host{nullptr};
    vise::game::NativeInvoker inv{};
    vise_handle_t tick{};
    std::uintptr_t image_base = 0;
    std::uintptr_t image_size = 0;
    bool slow = false;
    bool latched = false;
    double cooldown = 0.0;
    double time = 0.0;
    bool anim_on = false;   // anim fix applied this tick
    bool phys_on = false;   // physics fix applied this tick
    bool air = false;       // jumping / falling / in the air
    bool phys_blocked = false; // ragdoll or in a vehicle: physics fix held off
};

State g_state{};

bool g_cfg_log = false;

void logf(const char* fmt, ...)
{
    if (!g_cfg_log || g_state.host.get() == nullptr)
        return;
    char buf[512]{};
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n > 0)
        g_state.host.log(VISE_LOG_INFO, std::string_view(buf));
}

std::atomic<bool> g_ll_key_down[256]{};
std::atomic<HHOOK> g_ll_key_hook{nullptr};
std::atomic<DWORD> g_ll_key_thread{0};
std::atomic<bool> g_ll_key_started{false};

LRESULT CALLBACK keyboard_hook_proc(int code, WPARAM wparam, LPARAM lparam)
{
    if (code == HC_ACTION) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
        if (kb != nullptr && kb->vkCode < 256) {
            if (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN)
                g_ll_key_down[kb->vkCode].store(true, std::memory_order_relaxed);
            else if (wparam == WM_KEYUP || wparam == WM_SYSKEYUP)
                g_ll_key_down[kb->vkCode].store(false, std::memory_order_relaxed);
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

DWORD WINAPI keyboard_hook_thread(LPVOID)
{
    g_ll_key_thread.store(GetCurrentThreadId());
    const HHOOK hook = SetWindowsHookExA(WH_KEYBOARD_LL, keyboard_hook_proc,
                                         reinterpret_cast<HINSTANCE>(&__ImageBase), 0);
    g_ll_key_hook.store(hook);
    if (hook == nullptr) {
        logf("quicksilver: keyboard hook not installed (error %lu)", GetLastError());
        g_ll_key_started.store(false);
        g_ll_key_thread.store(0);
        return 0;
    }
    logf("quicksilver: keyboard hook installed");
    MSG msg{};
    while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    UnhookWindowsHookEx(hook);
    g_ll_key_hook.store(nullptr);
    g_ll_key_thread.store(0);
    g_ll_key_started.store(false);
    return 0;
}

void keyboard_hook_start()
{
    if (g_ll_key_started.exchange(true))
        return;
    const HANDLE thread = CreateThread(nullptr, 0, keyboard_hook_thread, nullptr, 0, nullptr);
    if (thread == nullptr) {
        g_ll_key_started.store(false);
        logf("quicksilver: keyboard hook thread not started (error %lu)", GetLastError());
    } else {
        CloseHandle(thread);
    }
}

void keyboard_hook_stop()
{
    const DWORD thread = g_ll_key_thread.load();
    if (thread != 0)
        PostThreadMessageA(thread, WM_QUIT, 0, 0);
    const HHOOK hook = g_ll_key_hook.load();
    if (hook != nullptr)
        UnhookWindowsHookEx(hook);
}

bool key_down(int vk)
{
    if (vk <= 0 || vk >= 256)
        return false;
    if ((GetAsyncKeyState(vk) & 0x8000) != 0)
        return true;
    return g_ll_key_down[vk].load(std::memory_order_relaxed);
}

// ---------------------------------------------------------------- memory utils

bool safe_copy(void* dst, const void* src, std::size_t n)
{
    __try {
        std::memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <typename T>
bool rd(std::uintptr_t addr, T& out)
{
    return addr > 0x10000 && safe_copy(&out, reinterpret_cast<const void*>(addr), sizeof(T));
}

std::uintptr_t find_image_base()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE)
        return 0;
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    std::uintptr_t found = 0;
    for (BOOL ok = Module32FirstW(snap, &entry); ok; ok = Module32NextW(snap, &entry)) {
        if (wcsstr(entry.szModule, L"larp-image") != nullptr) {
            found = reinterpret_cast<std::uintptr_t>(entry.modBaseAddr);
            break;
        }
    }
    CloseHandle(snap);
    return found;
}

// ------------------------------------------------------------- image headers


bool init_image_size()
{
    const std::uintptr_t base = g_state.image_base;
    IMAGE_DOS_HEADER dos{};
    if (!rd(base, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE)
        return false;
    IMAGE_NT_HEADERS64 nt{};
    if (!rd(base + dos.e_lfanew, nt) || nt.Signature != IMAGE_NT_SIGNATURE)
        return false;
    g_state.image_size = nt.OptionalHeader.SizeOfImage;
    return true;
}


bool in_image(std::uint64_t a)
{
    return a >= g_state.image_base && a < g_state.image_base + g_state.image_size;
}



// ------------------------------------------------------------- player lookup

struct PlayerInfo {
    std::uintptr_t ped = 0;
    std::uint32_t handle = 0;
    std::uint32_t stride = 0;
    std::uintptr_t comp[kMaxComps]{};
    std::uint64_t comp_size[kMaxComps]{};
};

PlayerInfo g_player{};

bool resolve_player(PlayerInfo& p)
{
    p = PlayerInfo{};
    const std::uintptr_t base = g_state.image_base;
    if (!rd(base + kLocalPlayerRva, p.ped) || p.ped == 0)
        return false;
    if (!rd(p.ped + 0x9C, p.handle))
        return false;
    if ((p.handle & 0x3E0000u) != 0x60000u)
        return true; // ped found, components unknown
    std::uint64_t map = 0, pools = 0;
    if (!rd(base + kCompStrideRva, p.stride) || !rd(base + kCompMapRva, map) ||
        !rd(base + kCompPoolsRva, pools) || p.stride == 0 || p.stride > 4096)
        return true;
    const std::uint32_t idx = p.handle & 0x1FFFFu;
    const std::uint32_t n = (p.stride < static_cast<std::uint32_t>(kMaxComps)) ? p.stride : kMaxComps;
    for (std::uint32_t id = 0; id < n; ++id) {
        std::uint16_t v = 0xFFFF;
        if (!rd(map + 2ull * (static_cast<std::uint64_t>(idx) * p.stride + id), v) || v == 0xFFFF)
            continue;
        std::uint64_t pbase = 0, esize = 0;
        if (!rd(pools + id * 16ull, pbase) || !rd(pools + id * 16ull + 8, esize) || pbase == 0)
            continue;
        p.comp[id] = pbase + v * esize;
        p.comp_size[id] = esize;
    }
    return true;
}

std::uint64_t g_cls_x = 0;    // Jason's anim context X (classify_ptr, 5.0)
std::uint64_t g_cls_node = 0; // its update node

// Which player object (if any) a pointer falls in: 0x8000 = ped, id = component,
// 0x1801 = his anim context, 0x1800 = its update node.
int classify_ptr(std::uint64_t v, const PlayerInfo& p)
{
    if (p.ped && v >= p.ped && v < p.ped + kPedSize)
        return 0x8000;
    for (int id = 0; id < kMaxComps; ++id) {
        const std::uint64_t c = p.comp[id];
        if (c == 0)
            continue;
        const std::uint64_t sz = p.comp_size[id] ? p.comp_size[id] : 0x100;
        if (v >= c && v < c + sz)
            return id;
    }
    if (g_cls_x && v >= g_cls_x && v < g_cls_x + 0x200)
        return 0x1801;
    if (g_cls_node && v >= g_cls_node && v < g_cls_node + 0x800)
        return 0x1800;
    return -1;
}

std::uint64_t obj_base(int obj, const PlayerInfo& p)
{
    if (obj == 0x8000)
        return p.ped;
    if (obj >= 0 && obj < kMaxComps)
        return p.comp[obj];
    return 0;
}

// ------------------------------------------------------------- watch capture

// Debug-register sets are published by generation and never modified after,
// so the VEH always reads one consistent set.
struct DrSet {
    DWORD64 dr[4];
    DWORD64 dr7;
};
constexpr int kMaxDrSets = 512; // 5.0: the comp3 fix re-arms on every slow-mo toggle
DrSet g_dr_sets[kMaxDrSets]{};
std::atomic<int> g_dr_gen{-1};
int g_dr_next = 0;

PVOID g_veh = nullptr;
std::uint64_t g_self_size = 0x200000; // this module's image size (set at load)


bool in_jason_window();        // this thread is inside one of his dt windows (defined with the windows)
std::atomic<std::uint64_t> g_c3_addr{0}; // his comp3 +0x54 (per-entity timestep) while its fix watch is armed (5.0)
void c3_fix(std::uint64_t a);


LONG CALLBACK veh_handler(EXCEPTION_POINTERS* ep)
{
    EXCEPTION_RECORD* er = ep->ExceptionRecord;
    CONTEXT* cr = ep->ContextRecord;
    if (er->ExceptionCode != kSetDrCode && er->ExceptionCode != EXCEPTION_SINGLE_STEP)
        return EXCEPTION_CONTINUE_SEARCH;
    const int gen = g_dr_gen.load(std::memory_order_acquire);
    if (gen < 0)
        return EXCEPTION_CONTINUE_SEARCH; // nothing armed yet: not ours
    const DrSet& set = g_dr_sets[gen];
    if (er->ExceptionCode == EXCEPTION_SINGLE_STEP) {
        const bool have_dr = (cr->ContextFlags & CONTEXT_DEBUG_REGISTERS) == CONTEXT_DEBUG_REGISTERS;
        if (have_dr) {
            const DWORD64 hits = cr->Dr6 & 0xF;
            if (hits == 0 && (cr->Dr6 & 0x4000) != 0)
                return EXCEPTION_CONTINUE_SEARCH; // trace-flag step: someone else's
            // our own accesses (the comp3 fix, diagnostics) trap too: not recorded, not fixed
            const auto self_lo = reinterpret_cast<std::uint64_t>(&__ImageBase);
            const bool self = cr->Rip >= self_lo && cr->Rip < self_lo + g_self_size;
            if (!self) {
                const DWORD64 cur[4] = {cr->Dr0, cr->Dr1, cr->Dr2, cr->Dr3};
                const std::uint64_t c3a = g_c3_addr.load(std::memory_order_relaxed);
                bool c3hit = false;
                for (int i = 0; i < 4; ++i) {
                    if ((hits & (1ull << i)) == 0 || set.dr[i] == 0 || cur[i] != set.dr[i])
                        continue;
                    if (c3a != 0 && set.dr[i] == c3a)
                        c3hit = true;
                }
                if (c3hit)
                    c3_fix(c3a);
            }
        }
        // Once armed, every hardware trap is ours. A thread still carrying an
        // older set (phase switch or disarm in flight) is brought in line here
        // instead of letting the trap fall through to larp's crash handler.
    }
    cr->Dr0 = set.dr[0];
    cr->Dr1 = set.dr[1];
    cr->Dr2 = set.dr[2];
    cr->Dr3 = set.dr[3];
    cr->Dr6 = 0;
    cr->Dr7 = set.dr7;
    cr->ContextFlags |= CONTEXT_DEBUG_REGISTERS;
    return EXCEPTION_CONTINUE_EXECUTION;
}

// rw: 1 = write, 3 = read/write. len: 1,2,4,8.
DWORD64 dr7_bits(int i, int rw, int len)
{
    const int len_bits = (len == 1) ? 0 : (len == 2) ? 1 : (len == 8) ? 2 : 3;
    return (1ull << (i * 2)) | (static_cast<DWORD64>(rw) << (16 + i * 4)) |
           (static_cast<DWORD64>(len_bits) << (18 + i * 4));
}

bool apply_debug_regs(const DWORD64 dr[4], DWORD64 dr7)
{
    if (g_dr_next >= kMaxDrSets)
        return false;
    DrSet& s = g_dr_sets[g_dr_next];
    for (int i = 0; i < 4; ++i)
        s.dr[i] = dr[i];
    s.dr7 = dr7;
    g_dr_gen.store(g_dr_next, std::memory_order_release);
    ++g_dr_next;
    // this thread
    RaiseException(kSetDrCode, 0, 0, nullptr);
    // every other thread
    const DWORD self = GetCurrentThreadId();
    const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return true;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    int done = 0;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == self)
                continue;
            HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT,
                                  FALSE, te.th32ThreadID);
            if (h == nullptr)
                continue;
            if (SuspendThread(h) != static_cast<DWORD>(-1)) {
                CONTEXT c{};
                c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                if (GetThreadContext(h, &c)) {
                    c.Dr0 = dr[0];
                    c.Dr1 = dr[1];
                    c.Dr2 = dr[2];
                    c.Dr3 = dr[3];
                    c.Dr6 = 0;
                    c.Dr7 = dr7;
                    if (SetThreadContext(h, &c))
                        ++done;
                }
                ResumeThread(h);
            }
            CloseHandle(h);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    logf("quicksilver: debug regs set on %d threads (dr7 %llx)", done,
         static_cast<unsigned long long>(dr7));
    return true;
}

// ------------------------------------------------------------- FSM dt hook

float g_factor = 1.0f / kSlowScale; // his time over the world's: g_speed_mul / kSlowScale (5.5)
constexpr float kSpeedStep = 0.5f;   // D-pad Right / Left in slow-mo (5.5)
constexpr float kSpeedMin = 1.0f;
float g_speed_mul = 1.0f;           // his speed over real time
constexpr float kAnimStep = 0.1f;    // 5.9: his anim speed per D-pad step
float g_anim_mul = 1.0f;             // his anim speed over real time: 1 + kAnimStep x steps above 1x
float g_anim_factor = 1.0f / kSlowScale; // his anim time over the world's (anim context dt slot)
bool g_cfg_fsm = true;
bool g_cfg_sites = false; // 74 global-dt read redirects: no effect on locomotion (4.0), off by default
bool g_cfg_animwin = true;  // dt window around his anim phase callbacks on the worker threads (5.0)
bool g_cfg_ptrsites = true; // pointer / wide reads of the game timeset redirected inside his windows (5.0)
bool g_cfg_ctx = true;      // outside his windows a dt stub reads his dt when its context register holds his object (5.1)
bool g_cfg_copysites = true; // the timer's copy block reads (dt, 1/dt, time in s) are stubbed too (5.2)
bool g_cfg_clock = false;    // 5.3's per-context clock (his contexts read a clock running ahead); off: broke melee (5.4)
bool g_cfg_msdt = true;
bool g_cfg_runonly = true;    // 5.6: no sprint in slow-mo (max move blend ratio 2 = run)
bool g_mbr_capped = false;    // we set his max move blend ratio and must clear it
bool g_ragdoll_off = false;   // 6.2: we turned his ragdoll off and must turn it back on
// 6.3: every named eRagdollBlockingFlags bit (0..17) except 12 (RBF_ALLOW_BLOCK_DEAD_PED: death
// ragdoll stays); 18..20 map to unnamed flags (119, reset 2, 876) and are left alone
constexpr std::uint32_t kRagdollBlockMask = 0x3FFFFu & ~0x1000u;
constexpr int kPcfDisableEvasiveDives = 229;
// 6.4: SET_ENTITY_PROOFS mask bit 0x08 = internal proof bit 2, which the ped impact-damage
// calculators test (collision proof)
constexpr std::uint32_t kProofCollision = 0x08u;
bool g_proof_added = false; // we gave him collision proof (he did not have it) and must take it back
void collision_proof(const vise::NativeHandle& ped, bool on)
{
    auto& inv = g_state.inv;
    const auto got = inv.try_call<std::int32_t>(vise::natives::ENTITY::GET_ENTITY_PROOFS, ped);
    if (!got)
        return;
    const auto cur = static_cast<std::uint32_t>(*got);
    if (on) {
        if (!(cur & kProofCollision)) {
            inv.invoke_void(vise::natives::ENTITY::SET_ENTITY_PROOFS, ped, cur | kProofCollision, false);
            g_proof_added = true;
        }
    } else if (g_proof_added) {
        if (cur & kProofCollision)
            inv.invoke_void(vise::natives::ENTITY::SET_ENTITY_PROOFS, ped, cur & ~kProofCollision, false);
        g_proof_added = false;
    }
}
void ragdoll_guard(const vise::NativeHandle& ped, bool on)
{
    auto& inv = g_state.inv;
    inv.invoke_void(vise::natives::PED::SET_PED_CAN_RAGDOLL, ped, !on);
    if (on)
        inv.invoke_void(vise::natives::PED::SET_RAGDOLL_BLOCKING_FLAGS, ped, static_cast<int>(kRagdollBlockMask));
    else
        inv.invoke_void(vise::natives::PED::CLEAR_RAGDOLL_BLOCKING_FLAGS, ped, static_cast<int>(kRagdollBlockMask));
    inv.invoke_void(vise::natives::PED::SET_PED_CONFIG_FLAG, ped, kPcfDisableEvasiveDives, on);
    collision_proof(ped, on);
}
// 6.5: Jason's mass while slow-mo is on. His collider ([inst+0x20]) keeps mass and
// inverse mass as the float pair at +0x28/+0x2C (97 kg / 1/97 for him; the impulse
// code divides by +0x28 at 0x1AE09C2). Only this per-instance pair is touched, so no
// other ped is affected, and it is put back bit for bit on release. Nothing pushes
// anything, only his weight changes.
bool g_cfg_mass = true;
int g_cfg_massmul = 1000; // 97 kg x 1000 ~ 97 t (a loaded train car)
constexpr int kMassMulMax = 20000;
bool g_mass_on = false;
std::uint64_t g_mass_inst = 0; // his physics inst when the override was taken
std::uint64_t g_mass_col = 0;  // [inst+0x20]
float g_mass_base = 0.0f;      // collider mass before the override
float g_mass_inv = 0.0f;       // ... and its inverse (collider +0x2C)
float g_mass_applied = 0.0f;   // the scaled value we last wrote (0 = none)
// Hand trail: looped ent_core spark emitter on both hands and feet.
// It is started and stopped directly, because the script-handler path is
// null in the VISE tick. 6.11 tints the sparks sky blue.
//
bool g_cfg_fx = true;
bool g_cfg_hud = true;
bool g_cfg_knock = true;
bool g_cfg_smash = true;
bool g_cfg_melee_peds = true;
bool g_cfg_melee_cars = true;
int g_cfg_key_activate = 'E'; // keyboard VK codes from the ini
int g_cfg_key_speed_up = 'T';
int g_cfg_key_speed_down = 'G';
int g_cfg_key_reset = 'Y';
constexpr WORD kPadDpadUp = 0x0001;
constexpr WORD kPadDpadDown = 0x0002;
constexpr WORD kPadDpadLeft = 0x0004;
constexpr WORD kPadDpadRight = 0x0008;
constexpr WORD kPadStart = 0x0010;
constexpr WORD kPadBack = 0x0020;
constexpr WORD kPadLS = 0x0040;
constexpr WORD kPadRS = 0x0080;
constexpr WORD kPadLB = 0x0100;
constexpr WORD kPadRB = 0x0200;
constexpr WORD kPadA = 0x1000;
constexpr WORD kPadB = 0x2000;
constexpr WORD kPadX = 0x4000; // jump
constexpr WORD kPadY = 0x8000;
WORD g_cfg_pad_activate = kPadA;
WORD g_cfg_pad_activate_tap = kPadDpadLeft;
WORD g_cfg_pad_speed_up = kPadDpadRight;
WORD g_cfg_pad_speed_down = kPadDpadLeft;
WORD g_cfg_pad_speed_reset = kPadDpadDown;
constexpr std::uint32_t kFxAsset = 0x48F634ADu;  // joaat("ent_core")
constexpr std::uint32_t kFxEffect = 0x25A29163u; // joaat("sp_ent_electric_spark_trail")
constexpr float kFxR = 0.53f, kFxG = 0.81f, kFxB = 0.98f; // sky blue (written into the colour keyframes)
constexpr float kFxScale = 1.0f;
constexpr float kFxSmokePerMetre = 10.0f; // smoke ribbon bend points per metre of hand travel
constexpr std::uintptr_t kRvaPtfxRuleByHash = 0x18AC660; // (u32 effect hash) -> loaded ptxEffectRule*
constexpr std::uint32_t kKfpEmissive = 0x8306B23Au;  // ptxu_Colour:m_emissiveIntensityKFP
constexpr std::uint32_t kKfpRgbaA = 0xE7851995u;     // ptxu_Colour rgba keyframes (1st)
constexpr std::uint32_t kKfpRgbaB = 0xC1444D14u;     // ptxu_Colour rgba keyframes (2nd)
constexpr std::uint32_t kKfpSpawnDist = 0xE00E5025u; // ptxEmitterRule spawn rate over distance
constexpr std::uint32_t kKfpSizeScalar = 0x4AF0FFA1u; // ptxEmitterRule size scalar
struct FxPatch {
    float* p;
    float orig[3];
};
constexpr int kFxPatchMax = 128;
FxPatch g_fxp[kFxPatchMax];
int g_fxp_n = 0;
std::uint8_t* g_fxp_rule = nullptr;        // effect rule the live patches belong to (null = none)
std::uint8_t* g_fxp_dist = nullptr;        // smoke emitter spawn-over-distance KFP we filled
std::uint64_t g_fxp_dist_ptr = 0;          // its entries pointer before
std::uint32_t g_fxp_dist_cnt = 0;          // its count/cap dword before
std::uint8_t* g_fxp_unhook = nullptr;      // KFP whose entries pointer goes back next ticks
std::uint8_t* g_fxp_unhook_rule = nullptr; // ... while this rule is still the loaded one
std::uint64_t g_fxp_unhook_ptr = 0;
int g_fxp_unhook_ticks = 0;
float g_fxp_restore_in = -1.0f;            // seconds until the keyframes go back (<0 none pending)
float g_fxp_check = 0.0f;                  // re-check that the patched rule is still loaded
bool g_fxp_tried = false;                  // one apply per slow-mo
float* g_fxp_buf = nullptr;                // our spawn-over-distance entry (never freed)
float g_fx_tint[3]{1.0f, 1.0f, 1.0f};     // 6.11: looped tint for the GPU sparks (sky / baked colour)
bool g_fx_tint_ok = false;
constexpr std::uintptr_t kRvaHandleToEntity = 0x350170;  // (const handle*) -> entity
constexpr std::uintptr_t kRvaPtfxStartLooped = 0x2985040; // ptfx script start on entity bone
constexpr std::uintptr_t kRvaPtfxStopLooped = 0x2985410;  // ptfx script stop (resource destroy)
constexpr std::int32_t kBoneLHandHash = static_cast<std::int32_t>(0xA49BBD43u); // joaat32("skel_l_hand")
constexpr std::int32_t kBoneRHandHash = static_cast<std::int32_t>(0xB35ABA83u); // joaat32("skel_r_hand")
constexpr std::int32_t kBoneLFootHash = static_cast<std::int32_t>(0x3EC3BB37u); // joaat32("skel_l_foot")
constexpr std::int32_t kBoneRFootHash = static_cast<std::int32_t>(0xAFCE3373u); // joaat32("skel_r_foot")
constexpr int kFxLimbs = 4;       // 6.12: hands + feet, one emitter each
int g_fx_state = 0;               // per slow-mo: 0 unchecked, 1 asset loaded, 2 not loaded
std::int32_t g_fx_id[kFxLimbs]{0, 0, 0, 0}; // looped ptfx ids (left hand, right hand, left foot, right foot)
vise::NativeHandle g_fx_ped{};    // the ped they are attached to
float g_fx_retry = 0.0f;          // a failed start is retried after 1 s
bool g_fx_logged = false;
bool g_fx_fail_logged = false;
std::uint64_t g_fx_bursts = 0;    // emitters started (diag)
constexpr std::uintptr_t kRvaEntityPools = 0xABBE7C0;
constexpr int kPedPoolType = 3;
constexpr std::uintptr_t kRvaUnpackPos = 0x4DC3790;      // (const packed16*, float out[4])
constexpr std::uintptr_t kRvaEntityToHandle = 0x1FBBAC0; // (entity, NativeHandle* out, int mode)
constexpr std::uint32_t kRagdollRelax = 0x4349E22Bu;     // joaat("relax")
constexpr std::int32_t kKnockMinMs = 1000, kKnockMaxMs = 2000; // world time
constexpr float kKnockNear = 2.0f;  // m: peds this close get the touch test
constexpr float kKnockBody = 0.7f;  // m: centres this close count as touching
constexpr int kKnockCandMax = 24;
alignas(16) std::int32_t g_knock_req[64]{}; // request struct read by 0x4BE4600
std::uint64_t g_knock_n = 0;        // ragdolls requested and accepted (diag)
std::uint64_t g_knock_refused = 0;  // requests the game refused (diag)
int g_knock_logged = 0;
struct KnockRecent {
    void* ent;
    float left; // real seconds before this ped may be requested again
};
KnockRecent g_knock_recent[32]{}; // a request lands on a later frame: don't repeat it meanwhile
constexpr int kSmashRows = 3, kSmashCols = 3;
constexpr float kSmashZ[kSmashRows] = {-0.75f, -0.25f, 0.45f}; // m from his coords (pelvis height)
constexpr float kSmashSide[kSmashCols] = {-0.3f, 0.0f, 0.3f};   // m across his path
constexpr float kSmashStart = 0.45f;   // m ahead of his centre: outside his capsule
constexpr float kSmashMinReach = 0.6f; // m probed past the start at least
constexpr float kSmashSteps = 3.0f;    // his steps (real dt) probed ahead
constexpr float kSmashMinSpeed = 0.3f; // m/s: below this he has no direction to probe
constexpr int kSmashPass = 8;          // objects one probe continues through in a tick
std::uint64_t g_smash_n = 0;           // objects smashed (diag)
int g_smash_logged = 0;
struct SmashRecent {
    std::uint64_t lo, hi;
    float left; // real seconds before this object is launched again
};
SmashRecent g_smash_recent[64]{}; // launched once, then his own body (1000x mass) carries it
constexpr int kHitLimbs = 4;
constexpr float kHitRadius = 0.4f;   // m: victim body around its centre line
constexpr float kHitBelow = 1.0f;    // m below its coords (pelvis) to its feet
constexpr float kHitAbove = 0.9f;    // m above its coords to the top of its head
constexpr float kHitPeakWin = 0.15f; // s real: strike speed = the fastest limb sample this recent
constexpr float kHitWait = 1.0f;     // s real: a victim not ragdolling by then is dropped
constexpr int kHitApply = 3;         // ticks the launch velocity is set once it is ragdolling
struct LimbTrack {
    vise::Vec3 p;   // last position
    bool have;
    vise::Vec3 v[4]; // recent velocities, real m/s, newest first
    float age[4];
};
LimbTrack g_limb[kHitLimbs]{};
std::int32_t g_limb_bone[kHitLimbs]{-1, -1, -1, -1};
std::uint64_t g_limb_ped_lo = 0, g_limb_ped_hi = 0;
double g_limb_t = -10.0;
struct HitLaunch {
    bool on;
    int kind;       // 0 ped (waits for its ragdoll), 1 vehicle, 2 object (set at the hit)
    void* ent;
    vise::NativeHandle h;
    vise::Vec3 v;   // world units
    float left;     // real s to start ragdolling
    int applied;
    int log;        // index in the log, -1 = not logged
};
HitLaunch g_hit[16]{};
std::uint64_t g_hit_n = 0;    // victims launched (diag)
std::uint64_t g_hit_lost = 0; // ... that never ragdolled
std::uint64_t g_hit_free = 0; // limb contacts outside a melee action (ticks)
int g_hit_logged = 0;
// 6.18: vehicles and objects too. During a melee action each limb's path this tick (extended
// 0.15 m past the bone: knuckles / toes) is a LOS probe (him ignored). A vehicle it hits gets
// the strike velocity (SET_ENTITY_VELOCITY); an object not attached to anything is first freed
// as in 6.14 (unfrozen, dynamic, fragments broken off, physics activated), and marked so 6.14's
// sweep does not overwrite the launch with his own velocity. 0.25 s real per entity, so one
// strike seen over two ticks launches once.
constexpr float kHitReach = 0.15f;    // m past the hand / foot bone
constexpr float kHitRepeat = 0.25f;   // s real before the same vehicle / object is launched again
std::uint64_t g_hit_veh = 0, g_hit_obj = 0; // launched (diag)
SmashRecent g_hit_recent[16]{};
bool g_cfg_c3 = true;       // his per-entity timestep (comp3+0x54) scaled after every write (5.0)
bool g_cfg_anim = true; // per-entity anim dt (X+0x190) x factor for Jason
bool g_cfg_phys = true; // his collider integrates position with real dt (+ real-time gravity in the air)
bool g_cfg_contact = true; // contacts: his horizontal velocity is real-time units while the solver runs
int g_cfg_rot = -1;     // his rotation step x this / factor; -1 = auto (factor with the motion fix, else 1)
bool g_cfg_motion = true; // his per-ped motion/physics update (turning, acceleration, ground follow, gravity) on real dt
bool g_cfg_dtwin = true; // global dt / 1/dt reads inside his motion update read his real dt (4.5)
int g_cfg_group = 2;     // his per-ped update group: 0 off, 1 global dt reads only, 2 + its dt parameter (4.7)
bool g_cfg_entity = true; // dt windows around his per-entity updates (kEntityWins, 4.8)

std::atomic<std::uint64_t> g_jason_ped{0}; // non-zero while Jason runs on real time

void dtwin_fsm(bool jason);
bool group_scaled_here();
bool dt_is_game(float dt); // below 2.5 x the game dt: not real time yet

extern "C" float qs_fsm_hook(std::uint64_t tree, float dt, std::uint64_t ret)
{
    float out = dt;
    const std::uint64_t jp = g_jason_ped.load(std::memory_order_relaxed);
    const bool jason = jp != 0 && g_cfg_fsm && *reinterpret_cast<const std::uint64_t*>(tree + 8) == jp;
    if (jason && !group_scaled_here() && dt_is_game(dt)) // inside his group window the dt is already his real dt
        out = dt * g_factor;
    dtwin_fsm(jason);
    return out;
}

// ------------------------------------------------------------- code patching

struct ThreadFreeze {
    HANDLE handles[512]{};
    int count = 0;
};

ThreadFreeze g_freeze{};

// Returns false when a frozen thread's rip is in [lo, hi) (inside the bytes about to be replaced).
bool freeze_other_threads(ThreadFreeze& f, std::uintptr_t lo = 0, std::uintptr_t hi = 0)
{
    bool clear = true;
    f.count = 0;
    const DWORD self = GetCurrentThreadId();
    const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return true;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == self)
                continue;
            HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, te.th32ThreadID);
            if (h == nullptr)
                h = OpenThread(THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
            if (h == nullptr)
                continue;
            if (SuspendThread(h) == static_cast<DWORD>(-1)) {
                CloseHandle(h);
                continue;
            }
            CONTEXT sync{}; // SuspendThread is asynchronous; reading the context waits for it
            sync.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(h, &sync) && sync.Rip >= lo && sync.Rip < hi)
                clear = false;
            if (f.count < 512) {
                f.handles[f.count++] = h;
            } else {
                ResumeThread(h);
                CloseHandle(h);
            }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return clear;
}

void thaw_threads(ThreadFreeze& f)
{
    for (int i = 0; i < f.count; ++i) {
        ResumeThread(f.handles[i]);
        CloseHandle(f.handles[i]);
    }
    f.count = 0;
}

void* alloc_near(std::uintptr_t site, std::size_t size)
{
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const std::uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    for (std::uintptr_t delta = gran; delta < 0x70000000ull; delta += gran * 16) {
        for (int sign = 1; sign >= -1; sign -= 2) {
            std::uintptr_t hint = (sign > 0) ? (site + delta) : (site - delta);
            hint &= ~(gran - 1);
            if (hint < 0x10000)
                continue;
            void* mem = VirtualAlloc(reinterpret_cast<void*>(hint), size, MEM_COMMIT | MEM_RESERVE,
                                     PAGE_EXECUTE_READWRITE);
            if (mem == nullptr)
                continue;
            const auto d = reinterpret_cast<std::intptr_t>(mem) - static_cast<std::intptr_t>(site);
            if (d > INT32_MIN / 2 && d < INT32_MAX / 2)
                return mem;
            VirtualFree(mem, 0, MEM_RELEASE);
        }
    }
    return nullptr;
}

struct PatchRecord {
    std::uintptr_t site = 0;
    std::uint8_t saved[16]{};
    int len = 0;
    bool active = false;
};

PatchRecord g_fsm_patch{};

bool patch_site(PatchRecord& rec, std::uintptr_t site, int len, const std::uint8_t* code)
{
    for (int tries = 0; !freeze_other_threads(g_freeze, site + 1, site + len) && tries < 200; ++tries) {
        thaw_threads(g_freeze); // a thread is stopped inside the bytes: let it run past them
        Sleep(1);
    }
    DWORD old_protect = 0;
    bool ok = false;
    if (VirtualProtect(reinterpret_cast<void*>(site), len, PAGE_EXECUTE_READWRITE, &old_protect)) {
        std::memcpy(rec.saved, reinterpret_cast<void*>(site), len);
        rec.site = site;
        rec.len = len;
        std::memcpy(reinterpret_cast<void*>(site + 1), code + 1, len - 1);
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site + 1), len - 1);
        std::memcpy(reinterpret_cast<void*>(site), code, 1);
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), 1);
        VirtualProtect(reinterpret_cast<void*>(site), len, old_protect, &old_protect);
        rec.active = true;
        ok = true;
    }
    thaw_threads(g_freeze);
    return ok;
}

void restore_patch(PatchRecord& rec)
{
    if (!rec.active)
        return;
    freeze_other_threads(g_freeze);
    DWORD old_protect = 0;
    if (VirtualProtect(reinterpret_cast<void*>(rec.site), rec.len, PAGE_EXECUTE_READWRITE,
                       &old_protect)) {
        std::memcpy(reinterpret_cast<void*>(rec.site), rec.saved, rec.len);
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(rec.site), rec.len);
        VirtualProtect(reinterpret_cast<void*>(rec.site), rec.len, old_protect, &old_protect);
    }
    thaw_threads(g_freeze);
    rec.active = false;
}

// Entry hook on the task FSM update. The stub saves the volatile GPRs and
// xmm0-5, calls qs_fsm_hook(tree = rcx, dt = xmm3, ret = [entry rsp]), puts the
// returned dt back into xmm3, replays the 8 prologue bytes and jumps to +8.
bool install_fsm_hook()
{
    const std::uintptr_t site = g_state.image_base + kFsmUpdateRva;
    std::uint8_t cur[8]{};
    if (!safe_copy(cur, reinterpret_cast<const void*>(site), 8) ||
        std::memcmp(cur, kFsmPrologue, 8) != 0) {
        logf("quicksilver: FSM update prologue mismatch, hook not installed");
        return false;
    }
    auto* cave = static_cast<std::uint8_t*>(alloc_near(site, 0x1000));
    if (cave == nullptr)
        return false;

    std::uint8_t* p = cave;
    auto emit = [&p](std::initializer_list<std::uint8_t> b) {
        for (auto x : b)
            *p++ = x;
    };
    auto emit64 = [&p](std::uint64_t v) {
        std::memcpy(p, &v, 8);
        p += 8;
    };
    emit({0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53}); // push rax..r11
    emit({0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00});                         // sub rsp,0x80
    emit({0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20});                               // movdqu [rsp+20],xmm0
    emit({0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x30});
    emit({0xF3, 0x0F, 0x7F, 0x54, 0x24, 0x40});
    emit({0xF3, 0x0F, 0x7F, 0x5C, 0x24, 0x50});
    emit({0xF3, 0x0F, 0x7F, 0x64, 0x24, 0x60});
    emit({0xF3, 0x0F, 0x7F, 0x6C, 0x24, 0x70});
    emit({0x0F, 0x28, 0xCB});                               // movaps xmm1,xmm3
    emit({0x4C, 0x8B, 0x84, 0x24, 0xB8, 0x00, 0x00, 0x00}); // mov r8,[rsp+0xB8]
    emit({0x48, 0xB8});                                     // mov rax,imm64
    emit64(reinterpret_cast<std::uint64_t>(&qs_fsm_hook));
    emit({0xFF, 0xD0});                                     // call rax
    emit({0xF3, 0x0F, 0x11, 0x44, 0x24, 0x50});             // movss [rsp+50],xmm0
    emit({0xF3, 0x0F, 0x6F, 0x44, 0x24, 0x20});             // movdqu xmm0,[rsp+20]
    emit({0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x30});
    emit({0xF3, 0x0F, 0x6F, 0x54, 0x24, 0x40});
    emit({0xF3, 0x0F, 0x6F, 0x5C, 0x24, 0x50});
    emit({0xF3, 0x0F, 0x6F, 0x64, 0x24, 0x60});
    emit({0xF3, 0x0F, 0x6F, 0x6C, 0x24, 0x70});
    emit({0x48, 0x81, 0xC4, 0x80, 0x00, 0x00, 0x00});                         // add rsp,0x80
    emit({0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58}); // pop r11..rax
    for (auto b : kFsmPrologue)
        *p++ = b;
    emit({0xFF, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip+0]
    emit64(static_cast<std::uint64_t>(site + 8));
    FlushInstructionCache(GetCurrentProcess(), cave, static_cast<SIZE_T>(p - cave));

    std::uint8_t code[8]{0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const auto rel = static_cast<std::int32_t>(reinterpret_cast<std::intptr_t>(cave) -
                                               static_cast<std::intptr_t>(site + 5));
    std::memcpy(code + 1, &rel, 4);
    return patch_site(g_fsm_patch, site, 8, code);
}


struct SiteDef {
    std::uint32_t rva;
    std::uint8_t len;
    std::uint8_t bytes[15];
    std::uint8_t reg;  // context register (x64 number)
    std::uint8_t obj;  // component id, 0x80 = ped object
    std::uint8_t kind; // 0 = dt, 1 = 1/dt
};

const SiteDef kSites[] = {
#include "sites.inc"
};
constexpr std::size_t kNumSites = sizeof(kSites) / sizeof(kSites[0]);
#include "dtsites.inc"
#include "ptrsites.inc"
#include "dtleaf.inc"
#include "ctxsites.inc"
#include "copysites.inc"
#include "clocksites.inc"
#include "mssites.inc"

constexpr int kObjSlots = 0x83; // comps 0..0x7F, 0x80 ped, 0x81 anim node, 0x82 anim context
struct alignas(64) SharedSlots {
    std::uint64_t lo[kObjSlots];
    std::uint64_t hi[kObjSlots];
    float real_dt;
    float real_inv;
    std::uint64_t anim_node; // Jason's entity update node: every anim context with [ctx+8] == node; 0 = none
    float factor;           // real time / game time
    float pad_;
    std::uint64_t jphys;    // Jason's physics inst ([collider+8]); 0 = physics fix off
    float phys_factor;      // dt multiplier for his collider integration (1 = off)
    std::int32_t air;       // he is airborne: real-time gravity on his vertical velocity
    alignas(16) float rot_mul4[4]; // his rotation step multiplier while the physics fix is on (rot / factor)
    alignas(16) float contact_mul4[4]; // (f, f, 1, 1): his horizontal velocity in real-time units during the solve
    alignas(16) float contact_v4[4];   // his scaled velocity as the controller set it (to see what the solver changed)
    std::int32_t contact_flag;         // 1 = his collider velocity is scaled, the integrator hook undoes it
    float contact_inv;                 // 1 / f
    std::uint64_t jped;                // Jason's ped object while the motion fix is on; 0 = off
    float motion_factor;               // his motion/physics update dt multiplier
    std::int32_t air_seen;             // he is airborne (diagnostics only)
    std::uint32_t jthread;             // id of the thread inside his motion update (dt window); 0 = none
    float jdt;                         // his dt for global dt reads inside the window
    float jinv;                        // his 1/dt for global 1/dt reads inside the window
    float motion_inv;                  // 1 / factor
    std::uint32_t win_open;            // windows opened (diagnostics)
    std::uint32_t win_stale;           // windows closed by the next ped's entry instead of the exit (diagnostics)
    std::uint32_t jthread2;            // id of the thread inside one of his task tree FSM updates (4.6); 0 = none
    std::uint32_t win2_open;           // task tree windows opened (diagnostics)
    std::uint32_t win2_stale;          // task tree windows closed by another tree's entry (diagnostics)
    std::uint32_t jthread3;            // id of the thread inside his per-ped update group (4.7); 0 = none
    std::uint32_t win3_open;           // group windows opened (diagnostics)
    std::uint32_t win3_nested;         // other groups run inside his on the same thread (diagnostics)
    float grp_mul;                     // his group job's dt multiplier (factor; 1 = global dt reads only)
    std::uint64_t grp_vt;              // vtable of the ped update group (image + 0x63CBE70)
    float anim_lim;                    // an anim context dt above this is already real time (2.5 x game dt)
    std::uint32_t jthread4;            // id of the thread inside one of his per-entity updates (4.8); 0 = none
    std::uint32_t win4_open;           // entity windows opened (diagnostics)
    std::uint32_t win4_nested;         // other entities run inside his on the same thread (diagnostics)
    std::uint32_t win5_open;           // his anim phase callbacks run in a window (5.0, diagnostics)
    std::uint32_t pad5_;
    alignas(16) std::uint8_t tshadow[0x20]; // game timeset copy with his dt / 1/dt (pointer and wide reads, 5.0)
    float tsec;                        // his game time in seconds (copy-block seconds reads in his contexts, 5.3)
    std::uint32_t pad6_;
    std::uint32_t hms;    // his clock: game ms + the real time slow-mo took from him (5.3, timer hook)
    std::uint32_t hframe; // game frame (read with hms as one qword)
    std::uint32_t hprev;  // his clock last frame
    std::uint32_t jdtms;  // his dt in ms
    std::uint32_t clk_on; // slow-mo is on for him (update_jason_time): his clock / his time scale apply
    float ms_scale;       // his per-frame time scale this frame (5.4, diagnostics)
    float msk[16];        // his clock-delta -> seconds constants (mssites.inc slots, timer hook, 5.4)
    float hcap;           // 5.7: his horizontal speed limit at the controller (m/s, his units)
    float hcap2;          // hcap^2 (1e30 = off)
    float hreq2;          // last horizontal speed^2 the controller asked for (before the limit)
    std::uint32_t hcap_hits; // controller velocities held to hcap
    alignas(16) float ones4[4];
};
static_assert(sizeof(SharedSlots) <= 0x1000, "shared slots");

SharedSlots* g_shared = nullptr;
PatchRecord g_site_patch[kNumSites];
std::uint8_t g_site_status[kNumSites]; // 0 untried, 1 installed, 2 bytes differ, 3 out of range
int g_sites_installed = 0;

std::int32_t rel32_to(std::uintptr_t next_ip, std::uintptr_t target)
{
    return static_cast<std::int32_t>(static_cast<std::intptr_t>(target) - static_cast<std::intptr_t>(next_ip));
}

bool fits_rel32(std::uintptr_t next_ip, std::uintptr_t target)
{
    const std::intptr_t d = static_cast<std::intptr_t>(target) - static_cast<std::intptr_t>(next_ip);
    return d > INT32_MIN + 0x1000 && d < INT32_MAX - 0x1000;
}

std::uint8_t* emit_site_stub(std::uint8_t* p, const SiteDef& s, std::uintptr_t site)
{
    const int reg = s.reg;
    const int scr = (reg == 0) ? 1 : 0; // scratch: rax, or rcx when the context register is rax
    std::int32_t disp = 0;
    std::memcpy(&disp, s.bytes + s.len - 4, 4);
    const std::uintptr_t orig_target = site + s.len + disp;
    const auto real_target = reinterpret_cast<std::uintptr_t>(s.kind ? &g_shared->real_inv : &g_shared->real_dt);
    const auto lo_addr = reinterpret_cast<std::uintptr_t>(&g_shared->lo[s.obj]);
    const auto hi_addr = reinterpret_cast<std::uintptr_t>(&g_shared->hi[s.obj]);
    auto put32 = [&p](std::int32_t v) {
        std::memcpy(p, &v, 4);
        p += 4;
    };
    auto load_scr = [&](std::uintptr_t addr) { // mov scr, [rip+addr]
        *p++ = 0x48;
        *p++ = 0x8B;
        *p++ = static_cast<std::uint8_t>(0x05 | (scr << 3));
        put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, addr));
    };
    auto cmp_reg_scr = [&]() { // cmp reg, scr
        *p++ = static_cast<std::uint8_t>(0x48 | (reg >= 8 ? 1 : 0));
        *p++ = 0x39;
        *p++ = static_cast<std::uint8_t>(0xC0 | (scr << 3) | (reg & 7));
    };
    auto copy_ins = [&](std::uintptr_t target) {
        std::memcpy(p, s.bytes, s.len - 4u);
        p += s.len - 4u;
        put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, target));
    };
    auto jmp_back = [&]() {
        *p++ = 0xE9;
        put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, site + s.len));
    };
    *p++ = static_cast<std::uint8_t>(0x50 + scr); // push scr
    *p++ = 0x9C;                                  // pushfq
    load_scr(lo_addr);
    cmp_reg_scr();
    *p++ = 0x72; // jb notj
    std::uint8_t* j1 = p++;
    load_scr(hi_addr);
    cmp_reg_scr();
    *p++ = 0x73; // jae notj
    std::uint8_t* j2 = p++;
    *p++ = 0x9D;                                  // popfq
    *p++ = static_cast<std::uint8_t>(0x58 + scr); // pop scr
    copy_ins(real_target);
    jmp_back();
    std::uint8_t* notj = p;
    *p++ = 0x9D;
    *p++ = static_cast<std::uint8_t>(0x58 + scr);
    copy_ins(orig_target);
    jmp_back();
    *j1 = static_cast<std::uint8_t>(notj - (j1 + 1));
    *j2 = static_cast<std::uint8_t>(notj - (j2 + 1));
    return p;
}

std::uint8_t* install_anim_patch(std::uint8_t* p, std::uint8_t* end);
std::uint8_t* install_phys_patch(std::uint8_t* p, std::uint8_t* end);
void read_step_max();
std::uint8_t* install_rot_patch(std::uint8_t* p, std::uint8_t* end);
std::uint8_t* install_contact_patch(std::uint8_t* p, std::uint8_t* end);
std::uint8_t* install_speedcap_patch(std::uint8_t* p, std::uint8_t* end);
std::uint8_t* install_motion_patch(std::uint8_t* p, std::uint8_t* end);
void set_rot_mul();
void install_dtwin();

void install_site_patches()
{
    const std::uintptr_t b = g_state.image_base;
    auto* cave = static_cast<std::uint8_t*>(alloc_near(b + g_state.image_size / 2, 0x20000));
    if (cave == nullptr) {
        logf("quicksilver: no memory for site stubs");
        return;
    }
    g_shared = reinterpret_cast<SharedSlots*>(cave);
    std::memset(g_shared, 0, sizeof(SharedSlots));
    g_shared->anim_lim = 1e9f;
    g_shared->grp_mul = 1.0f;
    g_shared->phys_factor = 1.0f;
    for (float& m : g_shared->rot_mul4)
        m = 1.0f / g_factor;
    g_shared->contact_mul4[0] = g_factor;
    g_shared->contact_mul4[1] = g_factor;
    g_shared->contact_mul4[2] = g_factor;
    g_shared->contact_mul4[3] = 1.0f;
    g_shared->jped = 0;
    g_shared->motion_factor = g_factor;
    g_shared->contact_inv = 1.0f / g_factor;
    g_shared->hcap2 = 1e30f;
    for (float& o : g_shared->ones4)
        o = 1.0f;
    g_shared->contact_flag = 0;
    g_shared->motion_inv = 1.0f / g_factor;
    g_shared->jthread = 0;
    std::uint8_t* p = cave + 0x1000;
    struct Pending {
        std::size_t i;
        std::uint8_t code[15];
    };
    static Pending pend[kNumSites];
    std::size_t npend = 0;
    for (std::size_t i = 0; i < kNumSites && g_cfg_sites; ++i) {
        const SiteDef& s = kSites[i];
        const std::uintptr_t site = b + s.rva;
        if (std::memcmp(reinterpret_cast<const void*>(site), s.bytes, s.len) != 0) {
            g_site_status[i] = 2;
            continue;
        }
        std::int32_t disp = 0;
        std::memcpy(&disp, s.bytes + s.len - 4, 4);
        const std::uintptr_t orig_target = site + s.len + disp;
        if (!fits_rel32(site + 5, reinterpret_cast<std::uintptr_t>(p)) ||
            !fits_rel32(reinterpret_cast<std::uintptr_t>(p) + 0x40, orig_target) ||
            p + 0x80 > cave + 0x20000) {
            g_site_status[i] = 3;
            continue;
        }
        std::uint8_t* stub = p;
        p = emit_site_stub(p, s, site);
        Pending& pe = pend[npend++];
        pe.i = i;
        std::memset(pe.code, 0x90, sizeof(pe.code));
        pe.code[0] = 0xE9;
        const std::int32_t rel = rel32_to(site + 5, reinterpret_cast<std::uintptr_t>(stub));
        std::memcpy(pe.code + 1, &rel, 4);
    }
    FlushInstructionCache(GetCurrentProcess(), cave, static_cast<SIZE_T>(p - cave));
    freeze_other_threads(g_freeze);
    for (std::size_t k = 0; k < npend; ++k) {
        const SiteDef& s = kSites[pend[k].i];
        const std::uintptr_t site = b + s.rva;
        PatchRecord& rec = g_site_patch[pend[k].i];
        DWORD old_protect = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(site), s.len, PAGE_EXECUTE_READWRITE, &old_protect))
            continue;
        std::memcpy(rec.saved, reinterpret_cast<void*>(site), s.len);
        rec.site = site;
        rec.len = s.len;
        std::memcpy(reinterpret_cast<void*>(site), pend[k].code, s.len);
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), s.len);
        VirtualProtect(reinterpret_cast<void*>(site), s.len, old_protect, &old_protect);
        rec.active = true;
        g_site_status[pend[k].i] = 1;
        ++g_sites_installed;
    }
    thaw_threads(g_freeze);
    logf("quicksilver: %d/%zu dt sites redirected for Jason%s", g_sites_installed, kNumSites,
         g_cfg_sites ? "" : " (sites=0)");
    p = install_anim_patch(p, cave + 0x20000);
    p = install_phys_patch(p, cave + 0x20000);
    read_step_max();
    p = install_rot_patch(p, cave + 0x20000);
    p = install_contact_patch(p, cave + 0x20000);
    p = install_speedcap_patch(p, cave + 0x20000);
    install_dtwin(); // window exit + global dt read redirects: inert until the motion stub opens a window
    install_motion_patch(p, cave + 0x20000);
    set_rot_mul();
}

void remove_site_patches()
{
    freeze_other_threads(g_freeze);
    for (auto& rec : g_site_patch) {
        if (!rec.active)
            continue;
        DWORD old_protect = 0;
        if (VirtualProtect(reinterpret_cast<void*>(rec.site), rec.len, PAGE_EXECUTE_READWRITE, &old_protect)) {
            std::memcpy(reinterpret_cast<void*>(rec.site), rec.saved, rec.len);
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(rec.site), rec.len);
            VirtualProtect(reinterpret_cast<void*>(rec.site), rec.len, old_protect, &old_protect);
        }
        rec.active = false;
    }
    thaw_threads(g_freeze);
}


constexpr std::uintptr_t kAnimCtxSiteRva = 0x04EDEBB3u;
constexpr std::uint8_t kAnimCtxBytes[8] = {0xC5, 0xFA, 0x10, 0xB1, 0x90, 0x01, 0x00, 0x00};
PatchRecord g_anim_patch{};
std::uint64_t g_anim_x = 0;    // Jason's X
std::uint64_t g_anim_node = 0; // [X+8]
int g_anim_how = 0;            // 1 = comp1C+0x60, 2 = found by scan
double g_anim_retry = 0.0;

std::uint8_t* install_anim_patch(std::uint8_t* p, std::uint8_t* end)
{
    const std::uintptr_t site = g_state.image_base + kAnimCtxSiteRva;
    std::uint8_t cur[8]{};
    if (!safe_copy(cur, reinterpret_cast<const void*>(site), 8) || std::memcmp(cur, kAnimCtxBytes, 8) != 0) {
        logf("quicksilver: anim dt site bytes differ, not installed");
        return p;
    }
    if (p + 0x60 > end || !fits_rel32(site + 5, reinterpret_cast<std::uintptr_t>(p))) {
        logf("quicksilver: anim dt stub out of range, not installed");
        return p;
    }
    std::uint8_t* stub = p;
    auto put32 = [&p](std::int32_t v) {
        std::memcpy(p, &v, 4);
        p += 4;
    };
    auto jmp_back = [&]() {
        *p++ = 0xE9;
        put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, site + 8));
    };
    *p++ = 0x50; // push rax
    *p++ = 0x9C; // pushfq
    *p++ = 0x48; // mov rax,[rip+anim_node]
    *p++ = 0x8B;
    *p++ = 0x05;
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, reinterpret_cast<std::uintptr_t>(&g_shared->anim_node)));
    *p++ = 0x48; // test rax,rax
    *p++ = 0x85;
    *p++ = 0xC0;
    *p++ = 0x74; // jz notj
    std::uint8_t* j0 = p++;
    *p++ = 0x48; // cmp rax,[rcx+8]
    *p++ = 0x3B;
    *p++ = 0x41;
    *p++ = 0x08;
    *p++ = 0x75; // jne notj
    std::uint8_t* j = p++;
    std::memcpy(p, kAnimCtxBytes, 8); // vmovss xmm6,[rcx+0x190]
    p += 8;
    *p++ = 0xC5; // vucomiss xmm6,[rip+anim_lim]
    *p++ = 0xF8;
    *p++ = 0x2E;
    *p++ = 0x35;
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, reinterpret_cast<std::uintptr_t>(&g_shared->anim_lim)));
    *p++ = 0x77; // ja done: already real time
    std::uint8_t* ja = p++;
    *p++ = 0xC5; // vmulss xmm6,xmm6,[rip+factor]
    *p++ = 0xCA;
    *p++ = 0x59;
    *p++ = 0x35;
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, reinterpret_cast<std::uintptr_t>(&g_shared->factor)));
    *ja = static_cast<std::uint8_t>(p - (ja + 1));
    *p++ = 0x9D; // done: popfq
    *p++ = 0x58; // pop rax
    jmp_back();
    *j = static_cast<std::uint8_t>(p - (j + 1));
    *j0 = static_cast<std::uint8_t>(p - (j0 + 1));
    *p++ = 0x9D;
    *p++ = 0x58;
    std::memcpy(p, kAnimCtxBytes, 8);
    p += 8;
    jmp_back();
    FlushInstructionCache(GetCurrentProcess(), stub, static_cast<SIZE_T>(p - stub));
    std::uint8_t code[8]{0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const std::int32_t rel = rel32_to(site + 5, reinterpret_cast<std::uintptr_t>(stub));
    std::memcpy(code + 1, &rel, 4);
    if (patch_site(g_anim_patch, site, 8, code))
        logf("quicksilver: anim dt patch installed at %llX", static_cast<unsigned long long>(site));
    return p;
}


std::uint64_t resolve_phys(std::uint64_t ped);

// BEGIN_PHYS_STUB
constexpr std::uintptr_t kPhysSiteRva = 0x0023777Bu;
constexpr std::uint8_t kPhysBytes[13] = {0xC5, 0xF9, 0x6F, 0x45, 0x00, 0x48, 0x8D,
                                         0x94, 0x24, 0xC0, 0x00, 0x00, 0x00};
PatchRecord g_phys_patch{};
std::atomic<std::uint64_t> g_phys_hits{0};
std::atomic<std::uint64_t> g_phys_grav{0};
float g_phys_last_vz = 0.0f; // his vz after the previous step (only his collider runs this path)
int g_phys_have_last = 0;
std::atomic<std::uint64_t> g_contact_steps{0}; // steps whose velocity came scaled from the controller
std::atomic<std::uint64_t> g_contact_touch{0}; // ... of which the solver changed his horizontal velocity
float g_contact_maxdv = 0.0f;                  // largest such change this window (real m/s)
float g_air_last = 0.0f;                       // airborne vz drop per step (diagnostics)
int g_air_have = 0;
float g_air_dvz = 0.0f;
int g_air_n = 0;

constexpr std::uintptr_t kStepMaxRva = 0x06159EC0u; // vminss frame dt clamp in the timer (0x2226833)
float g_step_max = 1.0f / 15.0f;           // the game's frame dt clamp (read from 0x6159EC0 at load)
bool g_cfg_groundfix = true;
std::atomic<std::uint64_t> g_gfix_h{0};    // steps whose horizontal speed-up was cut
std::atomic<std::uint64_t> g_gfix_v{0};    // steps whose upward push was scaled down
float g_gfix_hmax = 0.0f;                  // largest cut this window (real m/s)
float g_gfix_vmax = 0.0f;
float g_cmd_hmax = 0.0f;                   // largest horizontal speed the controller set this window
float g_req_hmax = 0.0f;                   // 5.7: ... it asked for, before the run speed limit

// 5.8 ground stick (hook side). on_tick publishes where he is (x0..z0, entity coords),
// the ground where this step ends (g*, shape test hit, n = its normal, nz >= 0.5) and
// his standing height; the next contact step (6.15: every scaled step) caps vz so that
// z0 + vz x step <= ground plane at the step's end + stand + margin. Consumed once.
struct StickData {
    float x0, y0, z0;
    float gx, gy, gz;
    float nx, ny, nz;
    float stand;
};
constexpr float kStickMargin = 0.03f;
bool g_cfg_stick = true;
StickData g_stick{};
std::atomic<int> g_stick_valid{0};
std::atomic<std::uint32_t> g_stick_used{0};  // contact steps that had stick data
std::atomic<std::uint32_t> g_stick_held{0};  // ... whose upward vz was capped
std::atomic<std::uint32_t> g_stick_pull{0};  // ... that were pulled down (cap < 0)
float g_stick_maxcut = 0.0f;                 // largest vz cut this window (his m/s)
float g_stick_gap = 0.0f;                    // largest |collider +0xC8 - published z| (diag)
// tick side (stick_tick)
double g_jump_t = -10.0;           // last time X (jump) was down, g_state.time
float g_stand = 0.0f;              // his coords z above the ground below him, measured while grounded
int g_ray_mode = 0;                // 0 shape test, 1 ground z native (shape test gave no result 5x running)
int g_ray_fail = 0;
std::uint32_t g_stick_pub = 0, g_stick_busy = 0, g_stick_high = 0, g_stick_nog = 0, g_stick_ledge = 0;

extern "C" void qs_phys_hook(std::uint64_t col, float* dt4)
{
    SharedSlots* s = g_shared;
    if (s->contact_flag != 0) {
        // the controller's velocity was put in real-time units (x f, horizontal)
        // so the solver saw the distance he really covers this step; back to
        // game units before the integrator, which scales dt instead
        s->contact_flag = 0;
        float* v = reinterpret_cast<float*>(col + 0xD0);
        float* c = reinterpret_cast<float*>(col + 0x150);
        const float dx = v[0] - s->contact_v4[0], dy = v[1] - s->contact_v4[1], dz = v[2] - s->contact_v4[2];
        const float dv = std::sqrt(dx * dx + dy * dy + dz * dz) * s->contact_inv;
        if (dv > 0.05f) {
            g_contact_touch.fetch_add(1, std::memory_order_relaxed);
            if (dv > g_contact_maxdv)
                g_contact_maxdv = dv;
        }
        if (s->hreq2 > g_req_hmax * g_req_hmax)
            g_req_hmax = std::sqrt(s->hreq2);
        const float* pv = s->contact_v4;
        const float ph = std::sqrt(pv[0] * pv[0] + pv[1] * pv[1]);
        if (ph * s->contact_inv > g_cmd_hmax)
            g_cmd_hmax = ph * s->contact_inv;
        const float pf = s->phys_factor;
        const float step = dt4[0] * pf;
        const bool longstep = pf > 1.0f && std::isfinite(pf) && dt4[0] <= s->anim_lim && step > g_step_max;
        // 6.15: every step the hook scales (was long steps only: never at his lowest speed)
        const bool scaled = pf > 1.0f && std::isfinite(pf) && dt4[0] <= s->anim_lim && step > 0.0f;
        const bool stick = g_stick_valid.exchange(0, std::memory_order_acquire) != 0 && g_cfg_stick && scaled;
        if (g_cfg_groundfix && longstep) {
            const float hs = std::sqrt(v[0] * v[0] + v[1] * v[1]);
            if (hs > ph) {
                const float k = ph / hs;
                const float cut = (hs - ph) * s->contact_inv;
                v[0] *= k;
                v[1] *= k;
                g_gfix_h.fetch_add(1, std::memory_order_relaxed);
                if (cut > g_gfix_hmax)
                    g_gfix_hmax = cut;
            }
            const float base = (std::max)(pv[2], 0.0f);
            if (!stick && v[2] > base) {
                const float nz = base + (v[2] - base) * (g_step_max / step);
                const float cut = (v[2] - nz) * s->contact_inv;
                v[2] = nz;
                g_gfix_v.fetch_add(1, std::memory_order_relaxed);
                if (cut > g_gfix_vmax)
                    g_gfix_vmax = cut;
            }
        }
        for (int i = 0; i < 3; ++i) {
            v[i] *= s->contact_inv;
            c[i] *= s->contact_inv;
        }
        if (stick) {
            const StickData& k = g_stick;
            const float ex = k.x0 + v[0] * step, ey = k.y0 + v[1] * step;
            const float gz = k.gz - (k.nx * (ex - k.gx) + k.ny * (ey - k.gy)) / k.nz;
            const float cap = (gz + k.stand + kStickMargin - k.z0) / step;
            const float gap = std::fabs(reinterpret_cast<const float*>(col + 0xC0)[2] - k.z0);
            if (gap > g_stick_gap && std::isfinite(gap))
                g_stick_gap = gap;
            g_stick_used.fetch_add(1, std::memory_order_relaxed);
            if (std::isfinite(cap) && v[2] > cap) {
                const float cut = v[2] - cap;
                (cap < 0.0f ? g_stick_pull : g_stick_held).fetch_add(1, std::memory_order_relaxed);
                if (cut > g_stick_maxcut)
                    g_stick_maxcut = cut;
                v[2] = cap;
            }
        }
        g_contact_steps.fetch_add(1, std::memory_order_relaxed);
    }
    if (s->air_seen != 0) {
        // vertical velocity change per step while airborne (gravity check)
        const float vz = reinterpret_cast<const float*>(col + 0xD0)[2];
        if (g_air_have != 0 && vz < g_air_last) {
            g_air_dvz += g_air_last - vz;
            ++g_air_n;
        }
        g_air_last = vz;
        g_air_have = 1;
    } else {
        g_air_have = 0;
    }
    const float f = s->phys_factor;
    if (!(f > 1.0f) || !std::isfinite(f)) {
        g_phys_have_last = 0;
        return;
    }
    if (dt4[0] > s->anim_lim) { // the step is already real-time long (5.2 time source test frame): leave it
        g_phys_have_last = 0;
        return;
    }
    float* v = reinterpret_cast<float*>(col + 0xD0);
    if (s->air != 0) {
        if (g_phys_have_last != 0) {
            const float dvz = v[2] - g_phys_last_vz;
            if (dvz < 0.0f && dvz > -3.0f) {
                v[2] = g_phys_last_vz + dvz * f;
                g_phys_grav.fetch_add(1, std::memory_order_relaxed);
            }
        }
        g_phys_last_vz = v[2];
        g_phys_have_last = 1;
    } else {
        g_phys_have_last = 0;
    }
    for (int i = 0; i < 4; ++i)
        dt4[i] *= f;
    g_phys_hits.fetch_add(1, std::memory_order_relaxed);
}

std::uint8_t* install_phys_patch(std::uint8_t* p, std::uint8_t* end)
{
    const std::uintptr_t site = g_state.image_base + kPhysSiteRva;
    std::uint8_t cur[13]{};
    if (!safe_copy(cur, reinterpret_cast<const void*>(site), 13) || std::memcmp(cur, kPhysBytes, 13) != 0) {
        logf("quicksilver: physics dt site bytes differ, not installed");
        return p;
    }
    if (p + 0x80 > end || !fits_rel32(site + 5, reinterpret_cast<std::uintptr_t>(p))) {
        logf("quicksilver: physics dt stub out of range, not installed");
        return p;
    }
    std::uint8_t* stub = p;
    auto put32 = [&p](std::int32_t v) {
        std::memcpy(p, &v, 4);
        p += 4;
    };
    auto emit = [&p](std::initializer_list<std::uint8_t> bytes) {
        for (const std::uint8_t b : bytes)
            *p++ = b;
    };
    std::memcpy(p, kPhysBytes, 13); // vmovdqa xmm0,[rbp] ; lea rdx,[rsp+0xC0]
    p += 13;
    emit({0x50});                   // push rax
    emit({0x48, 0x8B, 0x46, 0x08}); // mov rax,[rsi+8]
    emit({0x48, 0x3B, 0x05});       // cmp rax,[rip+jphys]
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, reinterpret_cast<std::uintptr_t>(&g_shared->jphys)));
    emit({0x58});                   // pop rax
    emit({0x75});                   // jne back
    std::uint8_t* j = p++;
    emit({0xC5, 0xF9, 0x7F, 0x02}); // vmovdqa [rdx],xmm0
    emit({0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53, 0x50, 0x51}); // push rdx r8 r9 r10 r11 rax rcx
    emit({0x48, 0x83, 0xEC, 0x28}); // sub rsp,0x28
    emit({0x48, 0x89, 0xF1});       // mov rcx,rsi
    emit({0x48, 0xB8});             // mov rax,imm64
    const std::uint64_t fn = reinterpret_cast<std::uint64_t>(&qs_phys_hook);
    std::memcpy(p, &fn, 8);
    p += 8;
    emit({0xFF, 0xD0});             // call rax
    emit({0x48, 0x83, 0xC4, 0x28}); // add rsp,0x28
    emit({0x59, 0x58, 0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A}); // pop rcx rax r11 r10 r9 r8 rdx
    emit({0xC5, 0xF9, 0x6F, 0x02}); // vmovdqa xmm0,[rdx]
    *j = static_cast<std::uint8_t>(p - (j + 1));
    emit({0xE9});                   // jmp site+13
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, site + 13));
    FlushInstructionCache(GetCurrentProcess(), stub, static_cast<SIZE_T>(p - stub));
    std::uint8_t code[13]{0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    const std::int32_t rel = rel32_to(site + 5, reinterpret_cast<std::uintptr_t>(stub));
    std::memcpy(code + 1, &rel, 4);
    if (patch_site(g_phys_patch, site, 13, code))
        logf("quicksilver: physics dt patch installed at %llX", static_cast<unsigned long long>(site));
    return p;
}

constexpr std::uintptr_t kRotSiteRva = 0x04447440u;
constexpr std::uint8_t kRotBytes[8] = {0xC5, 0x80, 0x59, 0xDA, 0xC5, 0xE8, 0x57, 0xD2};
PatchRecord g_rot_patch{};

std::uint8_t* install_rot_patch(std::uint8_t* p, std::uint8_t* end)
{
    if (!g_phys_patch.active)
        return p; // the rotation fix only undoes the physics dt scale
    const std::uintptr_t site = g_state.image_base + kRotSiteRva;
    std::uint8_t cur[8]{};
    if (!safe_copy(cur, reinterpret_cast<const void*>(site), 8) || std::memcmp(cur, kRotBytes, 8) != 0) {
        logf("quicksilver: rotation site bytes differ, not installed");
        return p;
    }
    if (p + 0x40 > end || !fits_rel32(site + 5, reinterpret_cast<std::uintptr_t>(p))) {
        logf("quicksilver: rotation stub out of range, not installed");
        return p;
    }
    std::uint8_t* stub = p;
    auto put32 = [&p](std::int32_t v) {
        std::memcpy(p, &v, 4);
        p += 4;
    };
    auto emit = [&p](std::initializer_list<std::uint8_t> bytes) {
        for (const std::uint8_t b : bytes)
            *p++ = b;
    };
    emit({0xC5, 0x80, 0x59, 0xDA}); // vmulps xmm3,xmm15,xmm2
    emit({0x50});                   // push rax
    emit({0x48, 0x8B, 0x46, 0x08}); // mov rax,[rsi+8]
    emit({0x48, 0x3B, 0x05});       // cmp rax,[rip+jphys]
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, reinterpret_cast<std::uintptr_t>(&g_shared->jphys)));
    emit({0x58});                   // pop rax
    emit({0x75, 0x08});             // jne skip
    emit({0xC5, 0xE0, 0x59, 0x1D}); // vmulps xmm3,xmm3,[rip+rot_mul4]
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, reinterpret_cast<std::uintptr_t>(g_shared->rot_mul4)));
    emit({0xC5, 0xE8, 0x57, 0xD2}); // skip: vxorps xmm2,xmm2,xmm2
    emit({0xE9});                   // jmp site+8
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, site + 8));
    FlushInstructionCache(GetCurrentProcess(), stub, static_cast<SIZE_T>(p - stub));
    std::uint8_t code[8]{0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const std::int32_t rel = rel32_to(site + 5, reinterpret_cast<std::uintptr_t>(stub));
    std::memcpy(code + 1, &rel, 4);
    if (patch_site(g_rot_patch, site, 8, code))
        logf("quicksilver: rotation patch installed at %llX (rotation step x%d)", static_cast<unsigned long long>(site),
             g_cfg_rot);
    return p;
}

constexpr std::uintptr_t kContactSiteRva = 0x00399287u;
constexpr std::uint8_t kContactBytes[6] = {0xC5, 0xF8, 0x28, 0x74, 0x24, 0x40};
PatchRecord g_contact_patch{};

std::uint8_t* install_contact_patch(std::uint8_t* p, std::uint8_t* end)
{
    if (!g_phys_patch.active || !g_cfg_contact)
        return p;
    const std::uintptr_t site = g_state.image_base + kContactSiteRva;
    std::uint8_t cur[6]{};
    if (!safe_copy(cur, reinterpret_cast<const void*>(site), 6) || std::memcmp(cur, kContactBytes, 6) != 0) {
        logf("quicksilver: contact site bytes differ, not installed");
        return p;
    }
    if (p + 0xC0 > end || !fits_rel32(site + 5, reinterpret_cast<std::uintptr_t>(p))) {
        logf("quicksilver: contact stub out of range, not installed");
        return p;
    }
    std::uint8_t* stub = p;
    auto put32 = [&p](std::int32_t v) {
        std::memcpy(p, &v, 4);
        p += 4;
    };
    auto emit = [&p](std::initializer_list<std::uint8_t> bytes) {
        for (const std::uint8_t b : bytes)
            *p++ = b;
    };
    auto rip = [&p, &put32](const void* target, int tail) {
        put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4 + tail, reinterpret_cast<std::uintptr_t>(target)));
    };
    emit({0x50});                   // push rax
    emit({0x48, 0x8B, 0x46, 0x08}); // mov rax,[rsi+8]
    emit({0x48, 0x3B, 0x05});       // cmp rax,[rip+jphys]
    rip(&g_shared->jphys, 0);
    emit({0x0F, 0x85});             // jne done (rel32: the body is past 127 bytes since 5.7)
    std::uint8_t* j = p;
    p += 4;
    emit({0xC5, 0xF8, 0x10, 0xB6, 0xD0, 0x00, 0x00, 0x00}); // vmovups xmm6,[rsi+0xD0]
    // 5.7 horizontal limit: xmm2 = (k,k,1,1), k = hcap/|v_xy| when |v_xy| > hcap, else ones
    // (xmm1/xmm2 are volatile at this point: 0x398ED0 returns right after the restore)
    emit({0xC5, 0xC8, 0x59, 0xCE});                         // vmulps xmm1,xmm6,xmm6
    emit({0xC5, 0xFA, 0x16, 0xD1});                         // vmovshdup xmm2,xmm1
    emit({0xC5, 0xF2, 0x58, 0xCA});                         // vaddss xmm1,xmm1,xmm2
    emit({0xC5, 0xFA, 0x11, 0x0D});                         // vmovss [rip+hreq2],xmm1
    rip(&g_shared->hreq2, 0);
    emit({0xC5, 0xF8, 0x10, 0x15});                         // vmovups xmm2,[rip+ones4]
    rip(g_shared->ones4, 0);
    emit({0xC5, 0xF8, 0x2E, 0x0D});                         // vucomiss xmm1,[rip+hcap2]
    rip(&g_shared->hcap2, 0);
    emit({0x76});                                           // jbe keep (NaN too)
    std::uint8_t* jk = p++;
    emit({0xC5, 0xF2, 0x51, 0xC9});                         // vsqrtss xmm1,xmm1,xmm1
    emit({0xC5, 0xFA, 0x10, 0x15});                         // vmovss xmm2,[rip+hcap]
    rip(&g_shared->hcap, 0);
    emit({0xC5, 0xEA, 0x5E, 0xD1});                         // vdivss xmm2,xmm2,xmm1
    emit({0xC5, 0xE8, 0xC6, 0xD2, 0x00});                   // vshufps xmm2,xmm2,xmm2,0
    emit({0xC4, 0xE3, 0x69, 0x0C, 0x15});                   // vblendps xmm2,xmm2,[rip+ones4],0x0C
    rip(g_shared->ones4, 1);
    emit({0x0C});
    emit({0xFF, 0x05});                                     // inc dword [rip+hcap_hits]
    rip(&g_shared->hcap_hits, 0);
    *jk = static_cast<std::uint8_t>(p - (jk + 1));
    emit({0xC5, 0xC8, 0x59, 0xF2});                         // keep: vmulps xmm6,xmm6,xmm2
    emit({0xC5, 0xC8, 0x59, 0x35});                         // vmulps xmm6,xmm6,[rip+contact_mul4]
    rip(g_shared->contact_mul4, 0);
    emit({0xC5, 0xF8, 0x11, 0xB6, 0xD0, 0x00, 0x00, 0x00}); // vmovups [rsi+0xD0],xmm6
    emit({0xC5, 0xF8, 0x11, 0x35});                         // vmovups [rip+contact_v4],xmm6
    rip(g_shared->contact_v4, 0);
    emit({0xC5, 0xF8, 0x10, 0xB6, 0x50, 0x01, 0x00, 0x00}); // vmovups xmm6,[rsi+0x150]
    emit({0xC5, 0xC8, 0x59, 0xF2});                         // vmulps xmm6,xmm6,xmm2
    emit({0xC5, 0xC8, 0x59, 0x35});                         // vmulps xmm6,xmm6,[rip+contact_mul4]
    rip(g_shared->contact_mul4, 0);
    emit({0xC5, 0xF8, 0x11, 0xB6, 0x50, 0x01, 0x00, 0x00}); // vmovups [rsi+0x150],xmm6
    emit({0xC7, 0x05});                                     // mov dword [rip+contact_flag],1
    rip(&g_shared->contact_flag, 4);
    put32(1);
    {
        const std::int32_t d = static_cast<std::int32_t>(p - (j + 4));
        std::memcpy(j, &d, 4);
    }
    emit({0x58});                           // done: pop rax
    std::memcpy(p, kContactBytes, 6);       // vmovaps xmm6,[rsp+0x40]
    p += 6;
    emit({0xE9});                           // jmp site+6
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, site + 6));
    FlushInstructionCache(GetCurrentProcess(), stub, static_cast<SIZE_T>(p - stub));
    std::uint8_t code[6]{0xE9, 0, 0, 0, 0, 0x90};
    const std::int32_t rel = rel32_to(site + 5, reinterpret_cast<std::uintptr_t>(stub));
    std::memcpy(code + 1, &rel, 4);
    if (patch_site(g_contact_patch, site, 6, code))
        logf("quicksilver: contact patch installed at %llX (velocity x%.0f during the solve)",
             static_cast<unsigned long long>(site), static_cast<double>(g_factor));
    return p;
}

constexpr std::uintptr_t kSpeedCapRva = 0x051EE9B0u;
constexpr std::uint32_t kSpeedCapCalls[] = {
    0x001E4A3Fu, 0x001E4B50u, 0x002C5E64u, 0x002C5F75u, 0x002E170Au, 0x003342C1u, 0x003990CCu,
    0x003991DDu, 0x013AD5EBu, 0x013AD6FFu, 0x0197C1D6u, 0x0197C2E7u, 0x044470F7u, 0x0444791Du,
    0x0444844Eu, 0x0444BB11u, 0x0444BC22u, 0x0444FA72u, 0x0444FB76u, 0x047BC357u, 0x047BC754u,
    0x047BCCC1u, 0x047C15E9u, 0x047C16FDu, 0x05323B99u};
constexpr std::size_t kNumCapCalls = sizeof(kSpeedCapCalls) / sizeof(kSpeedCapCalls[0]);
PatchRecord g_cap_patch[kNumCapCalls];
int g_cap_installed = 0;
std::uintptr_t g_cap_stub = 0;

std::uint8_t* emit_speedcap_stub(std::uint8_t* p, std::uintptr_t getter, bool reg_unwind)
{
    SharedSlots* const s = g_shared;
    auto at = [](const void* x) { return reinterpret_cast<std::uintptr_t>(x); };
    auto put32 = [&p](std::int32_t v) {
        std::memcpy(p, &v, 4);
        p += 4;
    };
    auto emit = [&p](std::initializer_list<std::uint8_t> b) {
        for (std::uint8_t x : b)
            *p++ = x;
    };
    auto rip = [&p, &put32](std::uintptr_t target) { put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, target)); };
    std::uint8_t* const stub = p;
    emit({0x48, 0x8B, 0x05}); // mov rax,[rip+jphys]
    rip(at(&s->jphys));
    emit({0x48, 0x85, 0xC0}); // test rax,rax
    emit({0x74});             // jz J
    std::uint8_t* j1 = p++;
    emit({0x48, 0x3B, 0x48, 0x08}); // cmp rcx,[rax+8]
    emit({0x75});                   // jne J
    std::uint8_t* j2 = p++;
    std::uint8_t* const f = p; // F
    emit({0x53});                   // push rbx
    emit({0x48, 0x83, 0xEC, 0x20}); // sub rsp,0x20
    emit({0x48, 0x89, 0xD3});       // mov rbx,rdx
    emit({0xE8});                   // call getter
    rip(getter);
    emit({0xC4, 0xE2, 0x79, 0x18, 0x0D}); // vbroadcastss xmm1,[rip+phys_factor]
    rip(at(&s->phys_factor));
    emit({0xC5, 0xF0, 0x59, 0x03});       // vmulps xmm0,xmm1,[rbx]
    emit({0xC5, 0xF8, 0x11, 0x03});       // vmovups [rbx],xmm0
    emit({0x48, 0x83, 0xC4, 0x20});       // add rsp,0x20
    emit({0x5B, 0xC3});                   // pop rbx; ret
    std::uint8_t* const f_end = p;
    *j1 = static_cast<std::uint8_t>(p - (j1 + 1));
    *j2 = static_cast<std::uint8_t>(p - (j2 + 1));
    emit({0xE9}); // J: jmp getter
    rip(getter);
    while ((reinterpret_cast<std::uintptr_t>(p) & 7) != 0)
        *p++ = 0xCC;
    std::uint8_t* uw = p; // push rbx (ends at 1); sub rsp,0x20 (ends at 5)
    emit({0x01, 0x05, 0x02, 0x00, 0x05, 0x32, 0x01, 0x30});
    auto* rf = reinterpret_cast<RUNTIME_FUNCTION*>(p);
    p += sizeof(RUNTIME_FUNCTION);
    rf->BeginAddress = static_cast<DWORD>(f - stub);
    rf->EndAddress = static_cast<DWORD>(f_end - stub);
    rf->UnwindData = static_cast<DWORD>(uw - stub);
    if (reg_unwind && !RtlAddFunctionTable(rf, 1, reinterpret_cast<DWORD64>(stub)))
        logf("quicksilver: speed cap stub unwind not registered");
    FlushInstructionCache(GetCurrentProcess(), stub, static_cast<SIZE_T>(p - stub));
    g_cap_stub = reinterpret_cast<std::uintptr_t>(stub);
    return p;
}

std::uint8_t* install_speedcap_patch(std::uint8_t* p, std::uint8_t* end)
{
    const std::uintptr_t b = g_state.image_base;
    const std::uintptr_t getter = b + kSpeedCapRva;
    if (!g_contact_patch.active) // the cap is only wrong while the contact window scales his velocity
        return p;
    if (p + 0x80 > end || !fits_rel32(reinterpret_cast<std::uintptr_t>(p), getter)) {
        logf("quicksilver: speed cap stub out of range, not installed");
        return p;
    }
    p = emit_speedcap_stub(p, getter, true);
    int differ = 0;
    for (std::size_t k = 0; k < kNumCapCalls; ++k) {
        const std::uintptr_t site = b + kSpeedCapCalls[k];
        std::uint8_t cur[5]{};
        std::int32_t r = 0;
        if (!safe_copy(cur, reinterpret_cast<const void*>(site), 5) || cur[0] != 0xE8 ||
            (std::memcpy(&r, cur + 1, 4), site + 5 + static_cast<std::intptr_t>(r)) != getter ||
            !fits_rel32(site + 5, g_cap_stub)) {
            ++differ;
            continue;
        }
        std::uint8_t code[5]{0xE8, 0, 0, 0, 0};
        const std::int32_t rel = rel32_to(site + 5, g_cap_stub);
        std::memcpy(code + 1, &rel, 4);
        if (patch_site(g_cap_patch[k], site, 5, code))
            ++g_cap_installed;
    }
    logf("quicksilver: speed cap: %d/%zu calls of the collider max speed go through his stub (%d differ)",
         g_cap_installed, kNumCapCalls, differ);
    return p;
}

constexpr std::uintptr_t kMotionSiteRva = 0x0395D73Bu;
constexpr std::uintptr_t kMotionDtRva = 0x06BD1664u;
PatchRecord g_motion_patch{};

PatchRecord g_dtwin_exit{};

void emit_tid(std::uint8_t*& p) // mov eax,gs:[0x48] (TEB ClientId.UniqueThread)
{
    static const std::uint8_t b[8] = {0x65, 0x8B, 0x04, 0x25, 0x48, 0x00, 0x00, 0x00};
    std::memcpy(p, b, 8);
    p += 8;
}

// 5.0: the anim phase window is a TLS flag (worker threads run his anim phases).
DWORD g_tls_idx = TLS_OUT_OF_INDEXES;
std::uint32_t g_tls_off = 0; // gs: offset of the flag's TEB slot; 0 = no anim window

bool in_jason_window()
{
    const SharedSlots* sh = g_shared;
    if (sh == nullptr)
        return false;
    const auto tid = static_cast<std::uint32_t>(GetCurrentThreadId());
    if (tid == sh->jthread || tid == sh->jthread2 || tid == sh->jthread3 || tid == sh->jthread4)
        return true;
    return g_tls_off != 0 && __readgsqword(g_tls_off) != 0;
}

bool dt_is_game(float dt)
{
    return g_shared == nullptr || dt < g_shared->anim_lim;
}

constexpr std::uintptr_t kGameTimesetRva = 0x0ABBEF40u; // ms, frame, ?, dt, dt ms, 1/dt, ?, ?

// 5.3: the shadow timeset his contexts read: his clock (hms / hframe / hprev, kept by the timer hook),
// his dt, his dt in ms, his 1/dt, the game's tail. Uses rax only (the stubs saved rax and flags).
std::uintptr_t g_ts_fill = 0;
bool g_ts_clock = false; // the timer hook keeps his clock (else the shadow copies the game clock)
std::uint8_t* emit_ts_fill_body(std::uint8_t* p)
{
    const std::uintptr_t tset = g_state.image_base + kGameTimesetRva;
    const auto shadow = reinterpret_cast<std::uintptr_t>(g_shared->tshadow);
    auto at = [](const void* x) { return reinterpret_cast<std::uintptr_t>(x); };
    auto rip = [&p](std::uintptr_t target) {
        const std::int32_t r = rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, target);
        std::memcpy(p, &r, 4);
        p += 4;
    };
    auto mov_rax_from = [&](std::uintptr_t x) { *p++ = 0x48; *p++ = 0x8B; *p++ = 0x05; rip(x); };
    auto mov_rax_to = [&](std::uintptr_t x) { *p++ = 0x48; *p++ = 0x89; *p++ = 0x05; rip(x); };
    auto mov_eax_from = [&](std::uintptr_t x) { *p++ = 0x8B; *p++ = 0x05; rip(x); };
    auto mov_eax_to = [&](std::uintptr_t x) { *p++ = 0x89; *p++ = 0x05; rip(x); };
    mov_rax_from(g_ts_clock ? at(&g_shared->hms) : tset + 0x00); // ms, frame
    mov_rax_to(shadow + 0x00);
    mov_eax_from(g_ts_clock ? at(&g_shared->hprev) : tset + 0x08);
    mov_eax_to(shadow + 0x08);
    mov_eax_from(at(&g_shared->jdt));
    mov_eax_to(shadow + 0x0C);
    mov_eax_from(at(&g_shared->jdtms));
    mov_eax_to(shadow + 0x10);
    mov_eax_from(at(&g_shared->jinv));
    mov_eax_to(shadow + 0x14);
    mov_rax_from(tset + 0x18);
    mov_rax_to(shadow + 0x18);
    return p;
}

std::uint8_t* emit_ts_fill(std::uint8_t* p, std::uint8_t* end)
{
    if (p + 0x80 > end)
        return p;
    g_ts_fill = reinterpret_cast<std::uintptr_t>(p);
    p = emit_ts_fill_body(p);
    *p++ = 0xC3; // ret
    return p;
}

std::uint8_t* emit_dt_stub(std::uint8_t* p, const DtSite& s, std::uintptr_t site, const std::uintptr_t* cnt,
                           const DtCtx* cx, std::uintptr_t tflag)
{
    std::int32_t disp = 0;
    std::memcpy(&disp, s.bytes + s.disp, 4);
    const std::uintptr_t orig = site + s.len + static_cast<std::intptr_t>(disp);
    const std::uintptr_t tset = g_state.image_base + kGameTimesetRva;
    const auto shadow = reinterpret_cast<std::uintptr_t>(g_shared->tshadow);
    auto at = [](const void* x) { return reinterpret_cast<std::uintptr_t>(x); };
    const bool tsl = s.which == 2 || s.which == 6 || s.which == 8; // read through the shadow timeset
    const std::uintptr_t jtarget = tsl                             ? shadow + (orig - tset)
                                   : s.which == 9                  ? at(&g_shared->msk[s.pad & 15])
                                   : s.which == 5                  ? at(&g_shared->tsec)
                                   : (s.which == 1 || s.which == 4) ? at(&g_shared->jinv)
                                                                    : at(&g_shared->jdt);
    auto rip = [&p](std::uintptr_t target) {
        const std::int32_t r = rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, target);
        std::memcpy(p, &r, 4);
        p += 4;
    };
    auto copy_ins = [&](std::uintptr_t target) {
        std::memcpy(p, s.bytes, s.len);
        const std::int32_t r = rel32_to(reinterpret_cast<std::uintptr_t>(p) + s.len, target);
        std::memcpy(p + s.disp, &r, 4);
        p += s.len;
    };
    auto jmp_back = [&]() {
        *p++ = 0xE9;
        rip(site + s.len);
    };
    auto link = [&p](std::uint8_t* j) {
        const std::ptrdiff_t d = p - (j + 1);
        if (d < 0 || d > 127)
            logf("quicksilver: dt stub short jump out of range (%lld)", static_cast<long long>(d));
        *j = static_cast<std::uint8_t>(d);
    };
    auto cmp_tid = [&](const std::uint32_t* slot) { // cmp eax,[rip+slot]
        *p++ = 0x3B;
        *p++ = 0x05;
        rip(at(slot));
    };
    auto inc = [&](std::uintptr_t c) { // inc dword [rip+c]
        *p++ = 0xFF;
        *p++ = 0x05;
        rip(c);
    };
    *p++ = 0x50; // push rax
    *p++ = 0x9C; // pushfq
    std::uint8_t* jo[3]{}; // rel32 jumps to T (the test check, else other)
    int njo = 0;
    const bool his = true; // 5.3: every class has a his value (the seconds reads: his clock)
    if (his) {
        emit_tid(p);
        cmp_tid(&g_shared->jthread);
        *p++ = 0x74; // je M
        std::uint8_t* jm = p++;
        cmp_tid(&g_shared->jthread2);
        *p++ = 0x74; // je F
        std::uint8_t* jf = p++;
        cmp_tid(&g_shared->jthread3);
        *p++ = 0x74; // je G
        std::uint8_t* jg = p++;
        cmp_tid(&g_shared->jthread4);
        *p++ = 0x74; // je E
        std::uint8_t* je = p++;
        std::uint8_t* ja = nullptr;
        if (g_tls_off != 0) {
            static const std::uint8_t c[5] = {0x65, 0x48, 0x83, 0x3C, 0x25}; // cmp qword gs:[disp32],imm8
            std::memcpy(p, c, 5);
            p += 5;
            std::memcpy(p, &g_tls_off, 4);
            p += 4;
            *p++ = 0x00;
            *p++ = 0x75; // jne A
            ja = p++;
        }
        std::uint8_t* cxc = nullptr;
        if (cx != nullptr && (cx->reg & 15) != 4 && cx->obj < kObjSlots) {
            const int r = cx->reg & 15;
            if (r == 0) { // mov rax,[rsp+8]
                static const std::uint8_t m[5] = {0x48, 0x8B, 0x44, 0x24, 0x08};
                std::memcpy(p, m, 5);
                p += 5;
            }
            auto cmp_slot = [&](const std::uint64_t* slot) { // cmp r64,[rip+slot]
                *p++ = static_cast<std::uint8_t>(0x48 | (r >= 8 ? 4 : 0));
                *p++ = 0x3B;
                *p++ = static_cast<std::uint8_t>(0x05 | ((r & 7) << 3));
                rip(at(slot));
            };
            cmp_slot(&g_shared->lo[cx->obj]);
            *p++ = 0x0F; // jb T
            *p++ = 0x82;
            jo[njo++] = p;
            p += 4;
            cmp_slot(&g_shared->hi[cx->obj]);
            *p++ = 0x0F; // jae T
            *p++ = 0x83;
            jo[njo++] = p;
            p += 4;
            inc(cnt[5]); // X
            *p++ = 0xEB;
            cxc = p++;
        } else {
            *p++ = 0xE9; // jmp T
            jo[njo++] = p;
            p += 4;
        }
        link(je);
        inc(cnt[3]); // E
        *p++ = 0xEB;
        std::uint8_t* c0 = p++;
        std::uint8_t* c1 = nullptr;
        if (ja != nullptr) {
            link(ja);
            inc(cnt[4]); // A
            *p++ = 0xEB;
            c1 = p++;
        }
        link(jg);
        inc(cnt[2]); // G
        *p++ = 0xEB;
        std::uint8_t* c2 = p++;
        link(jf);
        inc(cnt[1]); // F
        *p++ = 0xEB;
        std::uint8_t* c3 = p++;
        link(jm);
        inc(cnt[0]); // M
        link(c0);
        if (c1 != nullptr)
            link(c1);
        link(c2);
        link(c3);
        if (cxc != nullptr)
            link(cxc);
    } else {
        *p++ = 0xE9; // jmp T
        jo[njo++] = p;
        p += 4;
    }
    std::uint8_t* const clabel = p; // C
    if (tsl) { // fill the shadow timeset (rax and flags are saved)
        if (g_ts_fill != 0) {
            *p++ = 0xE8; // call fill
            rip(g_ts_fill);
        } else {
            p = emit_ts_fill_body(p);
        }
    }
    *p++ = 0x9D; // popfq
    *p++ = 0x58; // pop rax
    copy_ins(jtarget);
    jmp_back();
    std::uint8_t* const tchk = p; // T
    if (tflag != 0) {
        *p++ = 0x80; // cmp byte [rip+tflag],0
        *p++ = 0x3D;
        const std::int32_t r = rel32_to(reinterpret_cast<std::uintptr_t>(p) + 5, tflag);
        std::memcpy(p, &r, 4);
        p += 4;
        *p++ = 0x00;
        *p++ = 0x74; // je other
        std::uint8_t* jz = p++;
        inc(cnt[6]);
        const std::ptrdiff_t back = clabel - (p + 2);
        if (back >= -128) {
            *p++ = 0xEB; // jmp C
            *p++ = static_cast<std::uint8_t>(static_cast<std::int8_t>(back));
        } else {
            *p++ = 0xE9;
            rip(at(clabel));
        }
        link(jz);
    }
    for (int k = 0; k < njo; ++k) {
        const std::int32_t r = rel32_to(at(jo[k]) + 4, at(tchk));
        std::memcpy(jo[k], &r, 4);
    }
    *p++ = 0x9D; // other: popfq
    *p++ = 0x58;
    copy_ins(orig);
    jmp_back();
    return p;
}

// Window exit on the return of a call: if this thread holds *slot, clear it;
// then replay the (non rip-relative) instruction at the return site.
// push rax; mov eax,gs:[0x48]; cmp eax,[slot]; jne s; mov dword [slot],0; s: pop rax; <insn>; jmp site+len
std::uint8_t* install_slot_exit(std::uint8_t* p, std::uint8_t* end, std::uintptr_t rva, const std::uint8_t* bytes,
                                int len, std::uint32_t* slot, PatchRecord& rec, const char* name)
{
    const std::uintptr_t site = g_state.image_base + rva;
    std::uint8_t cur[16]{};
    if (len < 5 || len > 15 || !safe_copy(cur, reinterpret_cast<const void*>(site), len) ||
        std::memcmp(cur, bytes, len) != 0) {
        logf("quicksilver: %s exit site bytes differ, not installed", name);
        return p;
    }
    const auto sl = reinterpret_cast<std::uintptr_t>(slot);
    if (p + 0x40 > end || !fits_rel32(site + 5, reinterpret_cast<std::uintptr_t>(p)) ||
        !fits_rel32(reinterpret_cast<std::uintptr_t>(p), sl)) {
        logf("quicksilver: %s exit stub out of range, not installed", name);
        return p;
    }
    std::uint8_t* stub = p;
    auto put32 = [&p](std::int32_t v) {
        std::memcpy(p, &v, 4);
        p += 4;
    };
    *p++ = 0x50; // push rax
    emit_tid(p);
    *p++ = 0x3B; // cmp eax,[rip+slot]
    *p++ = 0x05;
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, sl));
    *p++ = 0x75; // jne s
    *p++ = 0x0A;
    *p++ = 0xC7; // mov dword [rip+slot],0
    *p++ = 0x05;
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 8, sl));
    put32(0);
    *p++ = 0x58; // s: pop rax
    std::memcpy(p, bytes, len);
    p += len;
    *p++ = 0xE9; // jmp site+len
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, site + len));
    FlushInstructionCache(GetCurrentProcess(), stub, static_cast<SIZE_T>(p - stub));
    std::uint8_t code[16];
    std::memset(code, 0x90, sizeof(code));
    code[0] = 0xE9;
    const std::int32_t rel = rel32_to(site + 5, reinterpret_cast<std::uintptr_t>(stub));
    std::memcpy(code + 1, &rel, 4);
    if (patch_site(rec, site, len, code))
        logf("quicksilver: %s exit installed at %llX", name, static_cast<unsigned long long>(site));
    return p;
}

// Window exit on the return of the motion call (any ped):
//     0x395D74B  cmp byte [rip -> flag],1
// push rax; mov eax,gs:[0x48]; cmp eax,[jthread]; jne s; mov dword [jthread],0;
// s: pop rax; cmp byte [flag],1; jmp site+7
std::uint8_t* install_dtwin_exit(std::uint8_t* p, std::uint8_t* end)
{
    const std::uintptr_t site = g_state.image_base + kDtWinExitRva;
    const std::uintptr_t flag = g_state.image_base + kDtWinFlagRva;
    std::uint8_t want[7]{0x80, 0x3D, 0, 0, 0, 0, 0x01};
    const std::int32_t frel = rel32_to(site + 7, flag);
    std::memcpy(want + 2, &frel, 4);
    std::uint8_t cur[7]{};
    if (!safe_copy(cur, reinterpret_cast<const void*>(site), 7) || std::memcmp(cur, want, 7) != 0) {
        logf("quicksilver: dt window exit site bytes differ, not installed");
        return p;
    }
    const auto sh = reinterpret_cast<std::uintptr_t>(g_shared);
    if (p + 0x40 > end || !fits_rel32(site + 5, reinterpret_cast<std::uintptr_t>(p)) ||
        !fits_rel32(reinterpret_cast<std::uintptr_t>(p), flag) || !fits_rel32(reinterpret_cast<std::uintptr_t>(p), sh)) {
        logf("quicksilver: dt window exit stub out of range, not installed");
        return p;
    }
    std::uint8_t* stub = p;
    auto put32 = [&p](std::int32_t v) {
        std::memcpy(p, &v, 4);
        p += 4;
    };
    const auto jt = reinterpret_cast<std::uintptr_t>(&g_shared->jthread);
    *p++ = 0x50; // push rax
    emit_tid(p);
    *p++ = 0x3B; // cmp eax,[rip+jthread]
    *p++ = 0x05;
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, jt));
    *p++ = 0x75; // jne s
    *p++ = 0x0A;
    *p++ = 0xC7; // mov dword [rip+jthread],0
    *p++ = 0x05;
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 8, jt));
    put32(0);
    *p++ = 0x58; // s: pop rax
    *p++ = 0x80; // cmp byte [rip+flag],1
    *p++ = 0x3D;
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 5, flag));
    *p++ = 0x01;
    *p++ = 0xE9; // jmp site+7
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, site + 7));
    FlushInstructionCache(GetCurrentProcess(), stub, static_cast<SIZE_T>(p - stub));
    std::uint8_t code[7]{0xE9, 0, 0, 0, 0, 0x90, 0x90};
    const std::int32_t rel = rel32_to(site + 5, reinterpret_cast<std::uintptr_t>(stub));
    std::memcpy(code + 1, &rel, 4);
    if (patch_site(g_dtwin_exit, site, 7, code))
        logf("quicksilver: dt window exit installed at %llX", static_cast<unsigned long long>(site));
    return p;
}

std::uint8_t* install_motion_patch(std::uint8_t* p, std::uint8_t* end)
{
    if (!g_phys_patch.active || !g_cfg_motion)
        return p;
    const std::uintptr_t site = g_state.image_base + kMotionSiteRva;
    std::uint8_t cur[11]{};
    std::uint8_t want[11]{0xC5, 0xFA, 0x10, 0x0D, 0, 0, 0, 0, 0x48, 0x89, 0xF1};
    const std::int32_t drel = rel32_to(site + 8, g_state.image_base + kMotionDtRva);
    std::memcpy(want + 4, &drel, 4);
    if (!safe_copy(cur, reinterpret_cast<const void*>(site), 11) || std::memcmp(cur, want, 11) != 0) {
        logf("quicksilver: motion site bytes differ, not installed");
        return p;
    }
    const bool win = g_dtwin_exit.active;
    if (p + 0xC0 > end || !fits_rel32(site + 5, reinterpret_cast<std::uintptr_t>(p)) ||
        !fits_rel32(reinterpret_cast<std::uintptr_t>(p), g_state.image_base + kMotionDtRva) ||
        (win && !fits_rel32(reinterpret_cast<std::uintptr_t>(p), g_state.image_base + kGameInvDtRva))) {
        logf("quicksilver: motion stub out of range, not installed");
        return p;
    }
    std::uint8_t* stub = p;
    auto put32 = [&p](std::int32_t v) {
        std::memcpy(p, &v, 4);
        p += 4;
    };
    auto emit = [&p](std::initializer_list<std::uint8_t> bytes) {
        for (const std::uint8_t b : bytes)
            *p++ = b;
    };
    auto rip = [&p, &put32](std::uintptr_t target) {
        put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, target));
    };
    emit({0xC5, 0xFA, 0x10, 0x0D}); // vmovss xmm1,[game dt copy]
    rip(g_state.image_base + kMotionDtRva);
    emit({0x50});                   // push rax
    emit({0x48, 0x8B, 0x46, 0x08}); // mov rax,[rsi+8]
    emit({0x48, 0x83, 0xE0, 0xF0}); // and rax,-16
    emit({0x48, 0x3B, 0x05});       // cmp rax,[rip+jped]
    rip(reinterpret_cast<std::uintptr_t>(&g_shared->jped));
    emit({0x75});                   // jne other
    std::uint8_t* jo = p++;
    emit({0xC5, 0xF2, 0x59, 0x0D}); // vmulss xmm1,xmm1,[rip+motion_factor]
    rip(reinterpret_cast<std::uintptr_t>(&g_shared->motion_factor));
    if (win) {
        emit({0xC5, 0xFA, 0x11, 0x0D}); // vmovss [rip+jdt],xmm1
        rip(reinterpret_cast<std::uintptr_t>(&g_shared->jdt));
        emit({0xC5, 0xFA, 0x10, 0x0D}); // vmovss xmm1,[game 1/dt]
        rip(g_state.image_base + kGameInvDtRva);
        emit({0xC5, 0xF2, 0x59, 0x0D}); // vmulss xmm1,xmm1,[rip+motion_inv]
        rip(reinterpret_cast<std::uintptr_t>(&g_shared->motion_inv));
        emit({0xC5, 0xFA, 0x11, 0x0D}); // vmovss [rip+jinv],xmm1
        rip(reinterpret_cast<std::uintptr_t>(&g_shared->jinv));
        emit({0xC5, 0xFA, 0x10, 0x0D}); // vmovss xmm1,[rip+jdt]
        rip(reinterpret_cast<std::uintptr_t>(&g_shared->jdt));
        emit_tid(p);                    // mov eax,gs:[0x48]
        emit({0x89, 0x05});             // mov [rip+jthread],eax
        rip(reinterpret_cast<std::uintptr_t>(&g_shared->jthread));
        emit({0xFF, 0x05});             // inc dword [rip+win_open]
        rip(reinterpret_cast<std::uintptr_t>(&g_shared->win_open));
    }
    emit({0x58});                   // pop rax
    emit({0x48, 0x89, 0xF1});       // mov rcx,rsi
    emit({0xE9});                   // jmp site+11
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, site + 11));
    *jo = static_cast<std::uint8_t>(p - (jo + 1));
    if (win) {                      // other: close a window this thread left open
        emit_tid(p);                // mov eax,gs:[0x48]
        emit({0x3B, 0x05});         // cmp eax,[rip+jthread]
        rip(reinterpret_cast<std::uintptr_t>(&g_shared->jthread));
        emit({0x75, 0x10});         // jne done
        emit({0xC7, 0x05});         // mov dword [rip+jthread],0
        put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 8, reinterpret_cast<std::uintptr_t>(&g_shared->jthread)));
        put32(0);
        emit({0xFF, 0x05});         // inc dword [rip+win_stale]
        rip(reinterpret_cast<std::uintptr_t>(&g_shared->win_stale));
    }
    emit({0x58});                   // done: pop rax
    emit({0x48, 0x89, 0xF1});       // mov rcx,rsi
    emit({0xE9});                   // jmp site+11
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, site + 11));
    FlushInstructionCache(GetCurrentProcess(), stub, static_cast<SIZE_T>(p - stub));
    std::uint8_t code[11]{0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    const std::int32_t rel = rel32_to(site + 5, reinterpret_cast<std::uintptr_t>(stub));
    std::memcpy(code + 1, &rel, 4);
    if (patch_site(g_motion_patch, site, 11, code))
        logf("quicksilver: motion patch installed at %llX (his motion update dt x%.0f%s)",
             static_cast<unsigned long long>(site), static_cast<double>(g_factor), win ? ", dt window" : "");
    return p;
}

// Rotation step: with the motion fix his angular velocity is in real units, so
// the integrator's (scaled) step is kept (x1); without it, back to the game step.
void set_rot_mul()
{
    const int rot = g_cfg_rot >= 0 ? g_cfg_rot : (g_motion_patch.active ? static_cast<int>(g_factor) : 1);
    for (float& m : g_shared->rot_mul4)
        m = static_cast<float>(rot) / g_factor;
    logf("quicksilver: rotation step x%d of the game step", rot);
}
constexpr std::uintptr_t kGroupRunRva = 0x025706F0u;
constexpr std::uintptr_t kGroupVtRva = 0x063CBE70u;
constexpr std::uint8_t kGroupRunBytes[8] = {0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28};
PatchRecord g_group_patch{};
std::uintptr_t g_grp_body_lo = 0; // group wrapper rip range with the full frame (0x80 bytes, ret at +0x78)
std::uintptr_t g_grp_body_hi = 0;
bool g_grp_unwind_reg = false;
constexpr int kMaxWraps = 8;       // every window wrapper (group, entities): same frame layout
std::uintptr_t g_wrap_lo[kMaxWraps]{};
std::uintptr_t g_wrap_hi[kMaxWraps]{};
int g_nwraps = 0;

void add_wrap_range(std::uintptr_t lo, std::uintptr_t hi)
{
    if (g_nwraps < kMaxWraps) {
        g_wrap_lo[g_nwraps] = lo;
        g_wrap_hi[g_nwraps] = hi;
        ++g_nwraps;
    }
}


bool group_scaled_here()
{
    const SharedSlots* sh = g_shared;
    return sh != nullptr && g_group_patch.active && sh->grp_mul != 1.0f &&
           sh->jthread3 == static_cast<std::uint32_t>(GetCurrentThreadId());
}

std::uint8_t* install_group_window(std::uint8_t* p, std::uint8_t* end, std::uintptr_t rva)
{
    const std::uintptr_t b = g_state.image_base;
    const std::uintptr_t site = b + rva;
    std::uint8_t cur[8]{};
    if (!safe_copy(cur, reinterpret_cast<const void*>(site), 8) || std::memcmp(cur, kGroupRunBytes, 8) != 0) {
        logf("quicksilver: group runner bytes differ, group window not installed");
        return p;
    }
    while ((reinterpret_cast<std::uintptr_t>(p) & 15) != 0 && p < end)
        *p++ = 0xCC;
    const auto sh = reinterpret_cast<std::uintptr_t>(g_shared);
    const auto pp = reinterpret_cast<std::uintptr_t>(p);
    if (p + 0x180 > end || !fits_rel32(site + 5, pp) || !fits_rel32(pp, sh) || !fits_rel32(pp + 0x100, site + 8) ||
        !fits_rel32(pp, b + kGameDtRva) || !fits_rel32(pp + 0x100, b + kGameInvDtRva)) {
        logf("quicksilver: group window stub out of range, not installed");
        return p;
    }
    std::uint8_t* stub = p;
    auto put32 = [&p](std::int32_t v) {
        std::memcpy(p, &v, 4);
        p += 4;
    };
    auto emit = [&p](std::initializer_list<std::uint8_t> bytes) {
        for (const std::uint8_t x : bytes)
            *p++ = x;
    };
    auto rip = [&p, &put32](std::uintptr_t target) { put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, target)); };
    auto at = [](const void* x) { return reinterpret_cast<std::uintptr_t>(x); };
    bool short_ok = true;
    auto link = [&p, &short_ok](std::uint8_t* j) { // rel8 jump to here
        const std::ptrdiff_t d = p - (j + 1);
        short_ok = short_ok && d >= 0 && d <= 127;
        *j = static_cast<std::uint8_t>(d);
    };
    auto link32 = [&p](std::uint8_t* j) { // rel32 jump to here
        const std::int32_t d = static_cast<std::int32_t>(p - (j + 4));
        std::memcpy(j, &d, 4);
    };
    auto jcc32 = [&p](std::uint8_t cc) { // jcc rel32, returns the field
        *p++ = 0x0F;
        *p++ = cc;
        std::uint8_t* j = p;
        p += 4;
        return j;
    };
    SharedSlots* const s = g_shared;
    emit({0x53, 0x56, 0x57});       // push rbx; push rsi; push rdi
    emit({0x48, 0x83, 0xEC, 0x60}); // sub rsp,0x60
    std::uint8_t* body = p;
    emit_tid(p);                    // mov eax,gs:[0x48]
    emit({0x89, 0xC3});             // mov ebx,eax
    emit({0x8B, 0x35});             // mov esi,[rip+jthread3]
    rip(at(&s->jthread3));
    emit({0x48, 0x89, 0xCF});       // mov rdi,rcx
    emit({0x48, 0x8B, 0x01});       // mov rax,[rcx]        group
    emit({0x48, 0x85, 0xC0});       // test rax,rax
    std::uint8_t* j1 = jcc32(0x84); // jz other
    emit({0x48, 0x8B, 0x10});       // mov rdx,[rax]        vtable
    emit({0x48, 0x3B, 0x15});       // cmp rdx,[rip+grp_vt]
    rip(at(&s->grp_vt));
    std::uint8_t* j2 = jcc32(0x85); // jne other
    emit({0x48, 0x8B, 0x80, 0x38, 0x07, 0x00, 0x00}); // mov rax,[rax+0x738]  ped
    emit({0x48, 0x83, 0xE0, 0xF0}); // and rax,-16
    emit({0x48, 0x85, 0xC0});       // test rax,rax
    std::uint8_t* j3 = jcc32(0x84); // jz other
    emit({0x48, 0x3B, 0x05});       // cmp rax,[rip+jped]
    rip(at(&s->jped));
    std::uint8_t* j4 = jcc32(0x85); // jne other
    emit({0xC5, 0xF8, 0x10, 0x07});             // vmovups xmm0,[rdi]
    emit({0xC5, 0xF8, 0x11, 0x44, 0x24, 0x20}); // vmovups [rsp+0x20],xmm0
    emit({0xC5, 0xF8, 0x10, 0x47, 0x10});       // vmovups xmm0,[rdi+0x10]
    emit({0xC5, 0xF8, 0x11, 0x44, 0x24, 0x30}); // vmovups [rsp+0x30],xmm0
    emit({0x48, 0x8B, 0x47, 0x20});             // mov rax,[rdi+0x20]
    emit({0x48, 0x89, 0x44, 0x24, 0x40});       // mov [rsp+0x40],rax
    emit({0xC5, 0xFA, 0x10, 0x44, 0x24, 0x30}); // vmovss xmm0,[rsp+0x30]   job dt
    emit({0xC5, 0xF8, 0x2E, 0x05});             // vucomiss xmm0,[rip+anim_lim]   (5.2: already real time?)
    rip(at(&s->anim_lim));
    emit({0x77, 0x08});                         // ja over the multiply
    emit({0xC5, 0xFA, 0x59, 0x05});             // vmulss xmm0,xmm0,[rip+grp_mul]
    rip(at(&s->grp_mul));
    emit({0xC5, 0xFA, 0x11, 0x44, 0x24, 0x30}); // vmovss [rsp+0x30],xmm0
    emit({0xC5, 0xFA, 0x10, 0x05});             // vmovss xmm0,[game dt]
    rip(b + kGameDtRva);
    emit({0xC5, 0xFA, 0x59, 0x05});             // vmulss xmm0,xmm0,[rip+motion_factor]
    rip(at(&s->motion_factor));
    emit({0xC5, 0xFA, 0x11, 0x05});             // vmovss [rip+jdt],xmm0
    rip(at(&s->jdt));
    emit({0xC5, 0xFA, 0x10, 0x05});             // vmovss xmm0,[game 1/dt]
    rip(b + kGameInvDtRva);
    emit({0xC5, 0xFA, 0x59, 0x05});             // vmulss xmm0,xmm0,[rip+motion_inv]
    rip(at(&s->motion_inv));
    emit({0xC5, 0xFA, 0x11, 0x05});             // vmovss [rip+jinv],xmm0
    rip(at(&s->jinv));
    emit({0x89, 0x1D});                         // mov [rip+jthread3],ebx
    rip(at(&s->jthread3));
    emit({0xFF, 0x05});                         // inc dword [rip+win3_open]
    rip(at(&s->win3_open));
    emit({0x48, 0x8D, 0x4C, 0x24, 0x20});       // lea rcx,[rsp+0x20]
    emit({0xE8});                               // call tramp
    std::uint8_t* c1 = p;
    p += 4;
    emit({0xEB});                               // jmp restore
    std::uint8_t* jr = p++;
    link32(j1); // other:
    link32(j2);
    link32(j3);
    link32(j4);
    emit({0x39, 0xDE});                         // cmp esi,ebx
    emit({0x75});                               // jne plain
    std::uint8_t* jp = p++;
    emit({0xC7, 0x05});                         // mov dword [rip+jthread3],0
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 8, at(&s->jthread3)));
    put32(0);
    emit({0xFF, 0x05});                         // inc dword [rip+win3_nested]
    rip(at(&s->win3_nested));
    link(jp); // plain:
    emit({0x48, 0x89, 0xF9});                   // mov rcx,rdi
    emit({0xE8});                               // call tramp
    std::uint8_t* c2 = p;
    p += 4;
    link(jr); // restore:
    emit({0x39, 0xDE});                         // cmp esi,ebx
    emit({0x75});                               // jne r1
    std::uint8_t* jn = p++;
    emit({0x89, 0x1D});                         // mov [rip+jthread3],ebx
    rip(at(&s->jthread3));
    emit({0xEB});                               // jmp done
    std::uint8_t* jd1 = p++;
    link(jn); // r1:
    emit({0x39, 0x1D});                         // cmp [rip+jthread3],ebx
    rip(at(&s->jthread3));
    emit({0x75});                               // jne done
    std::uint8_t* jd2 = p++;
    emit({0xC7, 0x05});                         // mov dword [rip+jthread3],0
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 8, at(&s->jthread3)));
    put32(0);
    link(jd1); // done:
    link(jd2);
    std::uint8_t* body_end = p;
    emit({0x48, 0x83, 0xC4, 0x60});             // add rsp,0x60
    emit({0x5F, 0x5E, 0x5B, 0xC3});             // pop rdi; pop rsi; pop rbx; ret
    std::uint8_t* wrap_end = p;
    std::uint8_t* tramp = p;                    // tramp: the runner's prologue, then its body
    std::memcpy(p, kGroupRunBytes, 8);
    p += 8;
    emit({0xE9});
    rip(site + 8);
    const std::int32_t r1 = rel32_to(at(c1) + 4, at(tramp));
    const std::int32_t r2 = rel32_to(at(c2) + 4, at(tramp));
    std::memcpy(c1, &r1, 4);
    std::memcpy(c2, &r2, 4);
    // unwind data for the OS (an exception unwinding through his group's frames)
    while ((reinterpret_cast<std::uintptr_t>(p) & 7) != 0)
        *p++ = 0xCC;
    std::uint8_t* uw = p;
    emit({0x01, 0x07, 0x04, 0x00,  // version 1, prolog 7 bytes, 4 codes, no frame register
          0x07, 0xB2,              // @7 UWOP_ALLOC_SMALL 0x60
          0x03, 0x70,              // @3 UWOP_PUSH_NONVOL rdi
          0x02, 0x60,              // @2 UWOP_PUSH_NONVOL rsi
          0x01, 0x30});            // @1 UWOP_PUSH_NONVOL rbx
    while ((reinterpret_cast<std::uintptr_t>(p) & 7) != 0)
        *p++ = 0;
    auto* rf = reinterpret_cast<RUNTIME_FUNCTION*>(p);
    p += sizeof(RUNTIME_FUNCTION);
    rf->BeginAddress = 0;
    rf->EndAddress = static_cast<DWORD>(wrap_end - stub);
    rf->UnwindData = static_cast<DWORD>(uw - stub);
    if (!short_ok) {
        logf("quicksilver: group window stub has a short jump out of range, not installed");
        return stub;
    }
    g_grp_unwind_reg = RtlAddFunctionTable(rf, 1, reinterpret_cast<DWORD64>(stub)) != FALSE;
    g_grp_body_lo = at(body);
    g_grp_body_hi = at(body_end);
    add_wrap_range(g_grp_body_lo, g_grp_body_hi);
    FlushInstructionCache(GetCurrentProcess(), stub, static_cast<SIZE_T>(p - stub));
    std::uint8_t code[8]{0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const std::int32_t rel = rel32_to(site + 5, at(stub));
    std::memcpy(code + 1, &rel, 4);
    if (patch_site(g_group_patch, site, 8, code))
        logf("quicksilver: group window installed at %llX (his group's dt x%.0f%s, unwind %d)",
             static_cast<unsigned long long>(site), static_cast<double>(s->grp_mul),
             s->grp_mul != 1.0f ? " + global dt reads" : ": global dt reads only", g_grp_unwind_reg ? 1 : 0);
    return p;
}
// 4.8: per-entity windows. Functions called once per entity with the entity's
// component in rcx ([rcx+8] & ~0xF == its ped): the wrapper opens the fourth dt
// window (jthread4) around the call when it is his, so every global dt read
// under it reads his real dt. rcx/rdx/r8/r9 and xmm0-3 are passed through
// untouched (no stack arguments: only functions with at most 4 arguments).
// Same frame as the group wrapper; other entities close a window this thread
// holds around them.
struct EntityWinDef {
    std::uint32_t rva;
    std::uint8_t len; // whole instructions, position independent, >= 5
    std::uint8_t bytes[8];
    const char* name;
};
constexpr EntityWinDef kEntityWins[] = {
    // movement state update per comp2C (0x3925790 job): |velocity| -> comp2C+0x1490, 127 global dt reads below
    {0x03C92130u, 6, {0x41, 0x57, 0x41, 0x56, 0x41, 0x55}, "movement state 0x3C92130"},
};
constexpr int kNumEntityWins = static_cast<int>(sizeof(kEntityWins) / sizeof(kEntityWins[0]));
PatchRecord g_entity_patch[kNumEntityWins];

std::uint8_t* install_entity_window(std::uint8_t* p, std::uint8_t* end, std::uintptr_t rva, const std::uint8_t* bytes,
                                    int len, PatchRecord& rec, const char* name)
{
    const std::uintptr_t b = g_state.image_base;
    const std::uintptr_t site = b + rva;
    std::uint8_t cur[8]{};
    if (len < 5 || len > 8 || !safe_copy(cur, reinterpret_cast<const void*>(site), len) ||
        std::memcmp(cur, bytes, len) != 0) {
        logf("quicksilver: %s bytes differ, entity window not installed", name);
        return p;
    }
    while ((reinterpret_cast<std::uintptr_t>(p) & 15) != 0 && p < end)
        *p++ = 0xCC;
    const auto sh = reinterpret_cast<std::uintptr_t>(g_shared);
    const auto pp = reinterpret_cast<std::uintptr_t>(p);
    if (p + 0x180 > end || !fits_rel32(site + 5, pp) || !fits_rel32(pp, sh) || !fits_rel32(pp + 0x100, site + len) ||
        !fits_rel32(pp, b + kGameDtRva) || !fits_rel32(pp + 0x100, b + kGameInvDtRva)) {
        logf("quicksilver: %s entity window stub out of range, not installed", name);
        return p;
    }
    std::uint8_t* stub = p;
    auto put32 = [&p](std::int32_t v) {
        std::memcpy(p, &v, 4);
        p += 4;
    };
    auto emit = [&p](std::initializer_list<std::uint8_t> xs) {
        for (const std::uint8_t x : xs)
            *p++ = x;
    };
    auto rip = [&p, &put32](std::uintptr_t target) { put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, target)); };
    auto at = [](const void* x) { return reinterpret_cast<std::uintptr_t>(x); };
    bool short_ok = true;
    auto link = [&p, &short_ok](std::uint8_t* j) {
        const std::ptrdiff_t d = p - (j + 1);
        short_ok = short_ok && d >= 0 && d <= 127;
        *j = static_cast<std::uint8_t>(d);
    };
    auto link32 = [&p](std::uint8_t* j) {
        const std::int32_t d = static_cast<std::int32_t>(p - (j + 4));
        std::memcpy(j, &d, 4);
    };
    auto jcc32 = [&p](std::uint8_t cc) {
        *p++ = 0x0F;
        *p++ = cc;
        std::uint8_t* j = p;
        p += 4;
        return j;
    };
    SharedSlots* const s = g_shared;
    emit({0x53, 0x56, 0x57});       // push rbx; push rsi; push rdi
    emit({0x48, 0x83, 0xEC, 0x60}); // sub rsp,0x60
    std::uint8_t* body = p;
    emit_tid(p);                    // mov eax,gs:[0x48]
    emit({0x89, 0xC3});             // mov ebx,eax
    emit({0x8B, 0x35});             // mov esi,[rip+jthread4]
    rip(at(&s->jthread4));
    emit({0x48, 0x89, 0xCF});       // mov rdi,rcx
    emit({0x48, 0x8B, 0x41, 0x08}); // mov rax,[rcx+8]
    emit({0x48, 0x83, 0xE0, 0xF0}); // and rax,-16
    emit({0x48, 0x85, 0xC0});       // test rax,rax
    std::uint8_t* j1 = jcc32(0x84); // jz other
    emit({0x48, 0x3B, 0x05});       // cmp rax,[rip+jped]
    rip(at(&s->jped));
    std::uint8_t* j2 = jcc32(0x85); // jne other
    emit({0xC5, 0xFA, 0x10, 0x25}); // vmovss xmm4,[game dt]
    rip(b + kGameDtRva);
    emit({0xC5, 0xDA, 0x59, 0x25}); // vmulss xmm4,xmm4,[rip+motion_factor]
    rip(at(&s->motion_factor));
    emit({0xC5, 0xFA, 0x11, 0x25}); // vmovss [rip+jdt],xmm4
    rip(at(&s->jdt));
    emit({0xC5, 0xFA, 0x10, 0x25}); // vmovss xmm4,[game 1/dt]
    rip(b + kGameInvDtRva);
    emit({0xC5, 0xDA, 0x59, 0x25}); // vmulss xmm4,xmm4,[rip+motion_inv]
    rip(at(&s->motion_inv));
    emit({0xC5, 0xFA, 0x11, 0x25}); // vmovss [rip+jinv],xmm4
    rip(at(&s->jinv));
    emit({0x89, 0x1D});             // mov [rip+jthread4],ebx
    rip(at(&s->jthread4));
    emit({0xFF, 0x05});             // inc dword [rip+win4_open]
    rip(at(&s->win4_open));
    emit({0x48, 0x89, 0xF9});       // mov rcx,rdi
    emit({0xE8});                   // call tramp
    std::uint8_t* c1 = p;
    p += 4;
    emit({0xEB});                   // jmp restore
    std::uint8_t* jr = p++;
    link32(j1); // other:
    link32(j2);
    emit({0x39, 0xDE});             // cmp esi,ebx
    emit({0x75});                   // jne plain
    std::uint8_t* jp = p++;
    emit({0xC7, 0x05});             // mov dword [rip+jthread4],0
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 8, at(&s->jthread4)));
    put32(0);
    emit({0xFF, 0x05});             // inc dword [rip+win4_nested]
    rip(at(&s->win4_nested));
    link(jp); // plain:
    emit({0x48, 0x89, 0xF9});       // mov rcx,rdi
    emit({0xE8});                   // call tramp
    std::uint8_t* c2 = p;
    p += 4;
    link(jr); // restore:
    emit({0x39, 0xDE});             // cmp esi,ebx
    emit({0x75});                   // jne r1
    std::uint8_t* jn = p++;
    emit({0x89, 0x1D});             // mov [rip+jthread4],ebx
    rip(at(&s->jthread4));
    emit({0xEB});                   // jmp done
    std::uint8_t* jd1 = p++;
    link(jn); // r1:
    emit({0x39, 0x1D});             // cmp [rip+jthread4],ebx
    rip(at(&s->jthread4));
    emit({0x75});                   // jne done
    std::uint8_t* jd2 = p++;
    emit({0xC7, 0x05});             // mov dword [rip+jthread4],0
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 8, at(&s->jthread4)));
    put32(0);
    link(jd1); // done:
    link(jd2);
    std::uint8_t* body_end = p;
    emit({0x48, 0x83, 0xC4, 0x60}); // add rsp,0x60
    emit({0x5F, 0x5E, 0x5B, 0xC3}); // pop rdi; pop rsi; pop rbx; ret
    std::uint8_t* wrap_end = p;
    std::uint8_t* tramp = p;        // tramp: the function's first instructions, then the rest of it
    std::memcpy(p, bytes, len);
    p += len;
    emit({0xE9});
    rip(site + len);
    const std::int32_t r1 = rel32_to(at(c1) + 4, at(tramp));
    const std::int32_t r2 = rel32_to(at(c2) + 4, at(tramp));
    std::memcpy(c1, &r1, 4);
    std::memcpy(c2, &r2, 4);
    while ((reinterpret_cast<std::uintptr_t>(p) & 7) != 0)
        *p++ = 0xCC;
    std::uint8_t* uw = p;
    emit({0x01, 0x07, 0x04, 0x00, 0x07, 0xB2, 0x03, 0x70, 0x02, 0x60, 0x01, 0x30}); // as the group wrapper
    while ((reinterpret_cast<std::uintptr_t>(p) & 7) != 0)
        *p++ = 0;
    auto* rf = reinterpret_cast<RUNTIME_FUNCTION*>(p);
    p += sizeof(RUNTIME_FUNCTION);
    rf->BeginAddress = 0;
    rf->EndAddress = static_cast<DWORD>(wrap_end - stub);
    rf->UnwindData = static_cast<DWORD>(uw - stub);
    if (!short_ok) {
        logf("quicksilver: %s entity window has a short jump out of range, not installed", name);
        return stub;
    }
    const bool unw = RtlAddFunctionTable(rf, 1, reinterpret_cast<DWORD64>(stub)) != FALSE;
    add_wrap_range(at(body), at(body_end));
    FlushInstructionCache(GetCurrentProcess(), stub, static_cast<SIZE_T>(p - stub));
    std::uint8_t code[8]{0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const std::int32_t rel = rel32_to(site + 5, at(stub));
    std::memcpy(code + 1, &rel, 4);
    if (patch_site(rec, site, len, code))
        logf("quicksilver: entity window installed at %llX: %s (unwind %d)", static_cast<unsigned long long>(site), name,
             unw ? 1 : 0);
    return p;
}
// 5.2: frame-start hook in the timer update 0x22264D0, right after the scaled
// timesets (game, 0xAB5D010, 0x74FA558, 0x856C6B4) were updated and before the
// copy block (0xABCE278..) is written from the game timeset:
//     0x22267B8  mov dil,byte [rip -> 0xABBE2E0]      40 8A 3D rel32
// stub: sub rsp,0x20; call [rip+fn]; add rsp,0x20; mov dil,[rip -> flag]; jmp site+7
// (rsp is 16-aligned in the function body; the code after the site sets every
// volatile register it uses before reading it and reads no flags)
constexpr std::uintptr_t kTimerHookRva = 0x022267B8u;
constexpr std::uintptr_t kTimerFlagRva = 0x0ABBE2E0u;
PatchRecord g_timer_patch{};

std::uint8_t* install_timer_hook(std::uint8_t* p, std::uint8_t* end, std::uintptr_t rva, std::uintptr_t flag_rva,
                                 void (*fn)())
{
    const std::uintptr_t site = g_state.image_base + rva;
    const std::uintptr_t flag = g_state.image_base + flag_rva;
    std::uint8_t cur[7]{};
    std::int32_t d = 0;
    if (!safe_copy(cur, reinterpret_cast<const void*>(site), 7) || cur[0] != 0x40 || cur[1] != 0x8A ||
        cur[2] != 0x3D) {
        logf("quicksilver: timer hook site bytes differ, not installed");
        return p;
    }
    std::memcpy(&d, cur + 3, 4);
    if (site + 7 + static_cast<std::intptr_t>(d) != flag) {
        logf("quicksilver: timer hook site target differs, not installed");
        return p;
    }
    while ((reinterpret_cast<std::uintptr_t>(p) & 15) != 0 && p < end)
        *p++ = 0xCC;
    if (p + 0x40 > end || !fits_rel32(site + 5, reinterpret_cast<std::uintptr_t>(p)) ||
        !fits_rel32(reinterpret_cast<std::uintptr_t>(p), flag) || !fits_rel32(reinterpret_cast<std::uintptr_t>(p), site)) {
        logf("quicksilver: timer hook stub out of range, not installed");
        return p;
    }
    auto put32 = [&p](std::int32_t v) {
        std::memcpy(p, &v, 4);
        p += 4;
    };
    std::uint8_t* const stub = p;
    auto* slot = reinterpret_cast<std::uint64_t*>(p); // the hook's address
    *slot = reinterpret_cast<std::uint64_t>(fn);
    p += 8;
    std::uint8_t* const entry = p;
    *p++ = 0x48; *p++ = 0x83; *p++ = 0xEC; *p++ = 0x20; // sub rsp,0x20
    *p++ = 0xFF; *p++ = 0x15;                           // call [rip+slot]
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, reinterpret_cast<std::uintptr_t>(slot)));
    *p++ = 0x48; *p++ = 0x83; *p++ = 0xC4; *p++ = 0x20; // add rsp,0x20
    *p++ = 0x40; *p++ = 0x8A; *p++ = 0x3D;              // mov dil,[rip+flag]
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, flag));
    *p++ = 0xE9;                                        // jmp site+7
    put32(rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, site + 7));
    FlushInstructionCache(GetCurrentProcess(), stub, static_cast<SIZE_T>(p - stub));
    std::uint8_t code[7]{0xE9, 0, 0, 0, 0, 0x90, 0x90};
    const std::int32_t rel = rel32_to(site + 5, reinterpret_cast<std::uintptr_t>(entry));
    std::memcpy(code + 1, &rel, 4);
    if (patch_site(g_timer_patch, site, 7, code))
        logf("quicksilver: timer hook installed at %llX", static_cast<unsigned long long>(site));
    return p;
}
// END_PHYS_STUB

void read_step_max()
{
    float m = 0.0f;
    if (safe_copy(&m, reinterpret_cast<const void*>(g_state.image_base + kStepMaxRva), 4) && m > 0.01f && m < 0.5f)
        g_step_max = m;
    logf("quicksilver: ground fix %s (game's largest step %.4f s)", g_cfg_groundfix ? "on" : "off",
         static_cast<double>(g_step_max));
}

constexpr std::size_t kNumDtWord = kNumDtSites + kNumDtLeafSites; // dword dt / 1/dt reads
constexpr std::size_t kNumAllDt = kNumDtWord + kNumDtPtrSites + kNumDtLeafPtrSites;
constexpr std::size_t kFirstClock = kNumAllDt + kNumDtCopySites;      // + the timer's copy block reads (5.2)
constexpr std::size_t kFirstMs = kFirstClock + kNumClockSites;       // + the game clock / dt ms reads (5.3)
constexpr std::size_t kNumAllSites = kFirstMs + kNumMsSites;         // + his clock-delta -> seconds constants (5.4)
static_assert(kNumMsSites <= 16, "msk slots");
constexpr std::size_t kCntStride = (kNumAllSites + 0xFF) & ~std::size_t{0xFF};
constexpr std::size_t kDtCntFsm = kCntStride;      // index of the task tree window counters in g_dt_count
constexpr std::size_t kDtCntGrp = 2 * kCntStride;  // index of the group window counters
constexpr std::size_t kDtCntEnt = 3 * kCntStride;  // index of the entity window counters
constexpr std::size_t kDtCntAnim = 4 * kCntStride; // index of the anim phase window counters (5.0)
constexpr std::size_t kDtCntCtx = 5 * kCntStride;  // index of the his-context counters (5.1)
constexpr std::size_t kDtCntTest = 6 * kCntStride; // index of the test-frame counters (5.2)
constexpr std::size_t kDtFlagOff = 7 * kCntStride * 4; // byte offset of the per-site test flags in the cave (5.2)
constexpr std::size_t kDtCntBytes = (kDtFlagOff + kCntStride + 0xFFF) & ~std::size_t{0xFFF};
constexpr std::size_t kDtCave = kDtCntBytes + 0x1E0000; // counters, then the exit stubs and the site stubs
constexpr std::uintptr_t kCopyDtRva = 0x0ABCE278u;  // timer copy block: game dt
constexpr std::uintptr_t kCopyInvRva = 0x0ABCE27Cu; // game 1/dt
constexpr std::uintptr_t kCopySecRva = 0x0ABCE284u; // game time in seconds
const DtSite& dt_site(std::size_t i)
{
    if (i < kNumDtSites)
        return kDtSites[i];
    i -= kNumDtSites;
    if (i < kNumDtLeafSites)
        return kDtLeafSites[i];
    i -= kNumDtLeafSites;
    if (i < kNumDtPtrSites)
        return kDtPtrSites[i];
    i -= kNumDtPtrSites;
    if (i < kNumDtLeafPtrSites)
        return kDtLeafPtrSites[i];
    i -= kNumDtLeafPtrSites;
    if (i < kNumDtCopySites)
        return kDtCopySites[i];
    i -= kNumDtCopySites;
    if (i < kNumClockSites)
        return kClockSites[i];
    return kMsSites[i - kNumClockSites];
}
// The site's context register / object (5.1), nullptr = none.
const DtCtx* dt_ctx(std::uint32_t rva)
{
    auto find = [rva](const DtCtx* tab, std::size_t n) -> const DtCtx* {
        std::size_t lo = 0, hi = n;
        while (lo < hi) {
            const std::size_t mid = (lo + hi) / 2;
            if (tab[mid].rva < rva)
                lo = mid + 1;
            else
                hi = mid;
        }
        return lo < n && tab[lo].rva == rva ? &tab[lo] : nullptr;
    };
    const DtCtx* c = find(kDtCtx, kNumDtCtx);
    if (c == nullptr)
        c = find(kClkCtx, kNumClkCtx);
    return c != nullptr ? c : find(kMsCtx, kNumMsCtx);
}
int g_dt_ctx_sites = 0;
std::uint32_t* g_dt_count = nullptr;       // redirected reads per site (in the cave: the stubs count rip-relative)
PatchRecord g_dt_patch[kNumAllSites];
int g_dt_installed = 0;
int g_dt_ptr_installed = 0;
int g_dt_copy_installed = 0;
int g_dt_clock_installed = 0;
int g_dt_ms_installed = 0;
float g_ms_orig[16]{};        // the ms sites' original constants by slot (install_dtwin)
std::uint8_t g_ms_pad[16]{};  // slot | 0x10 per-frame dt, by slot; 0 = slot unused
std::uint32_t g_dt_stub_idx[kNumAllSites]{};
std::size_t g_ndt_stubs = 0;
std::uintptr_t g_dt_cave_lo = 0, g_dt_cave_hi = 0;
std::uintptr_t g_dt_stubs_end = 0; // end of the last site stub (window code follows)

struct SlotExitDef {
    std::uint32_t rva;
    std::uint8_t len;
    std::uint8_t bytes[8];
    const char* name;
};
// returns of the task tree FSM update call (0x5281F90 -> 0x5281FA0)
constexpr SlotExitDef kFsmExits[2] = {
    {0x05281F0Du, 8, {0x48, 0x83, 0xBE, 0xC0, 0x00, 0x00, 0x00, 0x00}, "task tree window (0x5281EB0)"},
    {0x0044BD91u, 7, {0x80, 0xA6, 0xC9, 0x00, 0x00, 0x00, 0xBD}, "task tree window (0x44BD70)"},
};
PatchRecord g_fsm_exit[2];
bool g_dtwin_fsm_ok = false;

struct AnimLeaDef {
    std::uint32_t rva;
    std::uint8_t pre[3];
    std::uint32_t target;
};
constexpr AnimLeaDef kAnimLeas[10] = {
    {0x04EDEC0Fu, {0x48, 0x8D, 0x05}, 0x04E74890u}, {0x04EDEC26u, {0x48, 0x8D, 0x05}, 0x0556DEB0u},
    {0x04EDEC3Du, {0x48, 0x8D, 0x05}, 0x050BC930u}, {0x04EDEC49u, {0x48, 0x8D, 0x05}, 0x02BA91A0u},
    {0x04EDEC55u, {0x48, 0x8D, 0x05}, 0x04F80E40u}, {0x04EDEDDFu, {0x48, 0x8D, 0x0D}, 0x04E74890u},
    {0x04EDEDE9u, {0x4C, 0x8D, 0x0D}, 0x0556DEB0u}, {0x04EDEE14u, {0x48, 0x8D, 0x15}, 0x050BC930u},
    {0x04EDEE2Bu, {0x4C, 0x8D, 0x0D}, 0x02BA91A0u}, {0x04EDEE3Cu, {0x48, 0x8D, 0x15}, 0x04F80E40u},
};
constexpr std::uint32_t kAnimTargets[5] = {0x04E74890u, 0x0556DEB0u, 0x050BC930u, 0x02BA91A0u, 0x04F80E40u};
PatchRecord g_animwin_patch[10];
int g_animwin_installed = 0;

std::uint8_t* install_anim_window(std::uint8_t* p, std::uint8_t* end)
{
    const std::uintptr_t b = g_state.image_base;
    auto at = [](const void* x) { return reinterpret_cast<std::uintptr_t>(x); };
    // verify every lea first
    for (const auto& d : kAnimLeas) {
        std::uint8_t cur[7]{};
        std::int32_t disp = 0;
        if (!safe_copy(cur, reinterpret_cast<const void*>(b + d.rva), 7) || std::memcmp(cur, d.pre, 3) != 0) {
            logf("quicksilver: anim window lea %07X bytes differ, not installed", d.rva);
            return p;
        }
        std::memcpy(&disp, cur + 3, 4);
        if (b + d.rva + 7 + static_cast<std::intptr_t>(disp) != b + d.target) {
            logf("quicksilver: anim window lea %07X target differs, not installed", d.rva);
            return p;
        }
    }
    p = reinterpret_cast<std::uint8_t*>((at(p) + 15) & ~std::uintptr_t{15});
    if (p + 0x400 > end) {
        logf("quicksilver: anim window: no room in the stub cave");
        return p;
    }
    std::uint8_t* const base = p;
    auto* origs = reinterpret_cast<std::uint64_t*>(p); // 5 callback addresses
    p += 5 * 8;
    std::uint8_t* uw = p; // UNWIND_INFO shared by the five J bodies: push rbx; sub rsp,0x20
    static const std::uint8_t kUw[8] = {0x01, 0x05, 0x02, 0x00, 0x05, 0x32, 0x01, 0x30};
    std::memcpy(uw, kUw, 8);
    p += 8;
    auto* rf = reinterpret_cast<RUNTIME_FUNCTION*>(p);
    p += 5 * sizeof(RUNTIME_FUNCTION);
    std::uintptr_t wrap[5]{};
    auto rip = [&p](std::uintptr_t target) {
        const std::int32_t r = rel32_to(reinterpret_cast<std::uintptr_t>(p) + 4, target);
        std::memcpy(p, &r, 4);
        p += 4;
    };
    auto gs_disp = [&p]() {
        std::memcpy(p, &g_tls_off, 4);
        p += 4;
    };
    for (int k = 0; k < 5; ++k) {
        origs[k] = b + kAnimTargets[k];
        p = reinterpret_cast<std::uint8_t*>((at(p) + 15) & ~std::uintptr_t{15});
        wrap[k] = at(p);
        // W
        *p++ = 0x48; *p++ = 0x8B; *p++ = 0x41; *p++ = 0x08;     // mov rax,[rcx+8]
        *p++ = 0x48; *p++ = 0x3B; *p++ = 0x05;                   // cmp rax,[rip+anim_node]
        rip(at(&g_shared->anim_node));
        *p++ = 0x74; *p++ = 0x06;                                // je J (skips the 6-byte jmp)
        *p++ = 0xFF; *p++ = 0x25;                                // jmp [rip+orig]
        rip(at(&origs[k]));
        // J
        std::uint8_t* j = p;
        *p++ = 0x53;                                             // push rbx
        *p++ = 0x48; *p++ = 0x83; *p++ = 0xEC; *p++ = 0x20;     // sub rsp,0x20
        *p++ = 0x65; *p++ = 0x48; *p++ = 0x8B; *p++ = 0x1C; *p++ = 0x25; gs_disp(); // mov rbx,gs:[tls]
        *p++ = 0x65; *p++ = 0x48; *p++ = 0xC7; *p++ = 0x04; *p++ = 0x25; gs_disp(); // mov qword gs:[tls],1
        *p++ = 0x01; *p++ = 0x00; *p++ = 0x00; *p++ = 0x00;
        *p++ = 0xFF; *p++ = 0x05;                                // inc dword [rip+win5_open]
        rip(at(&g_shared->win5_open));
        *p++ = 0xFF; *p++ = 0x15;                                // call [rip+orig]
        rip(at(&origs[k]));
        *p++ = 0x65; *p++ = 0x48; *p++ = 0x89; *p++ = 0x1C; *p++ = 0x25; gs_disp(); // mov gs:[tls],rbx
        *p++ = 0x48; *p++ = 0x83; *p++ = 0xC4; *p++ = 0x20;     // add rsp,0x20
        *p++ = 0x5B;                                             // pop rbx
        *p++ = 0xC3;                                             // ret
        rf[k].BeginAddress = static_cast<DWORD>(j - base);
        rf[k].EndAddress = static_cast<DWORD>(p - base);
        rf[k].UnwindData = static_cast<DWORD>(uw - base);
    }
    FlushInstructionCache(GetCurrentProcess(), base, static_cast<SIZE_T>(p - base));
    const bool unw = RtlAddFunctionTable(rf, 5, reinterpret_cast<DWORD64>(base)) != FALSE;
    for (int i = 0; i < 10; ++i) {
        const auto& d = kAnimLeas[i];
        int k = 0;
        while (k < 5 && kAnimTargets[k] != d.target)
            ++k;
        const std::uintptr_t site = b + d.rva;
        if (k == 5 || !fits_rel32(site + 7, wrap[k]))
            continue;
        std::uint8_t code[7];
        std::memcpy(code, d.pre, 3);
        const std::int32_t r = rel32_to(site + 7, wrap[k]);
        std::memcpy(code + 3, &r, 4);
        if (patch_site(g_animwin_patch[i], site, 7, code))
            ++g_animwin_installed;
    }
    logf("quicksilver: anim phase window: %d/10 callback loads wrapped (tls slot %lu, unwind %d)", g_animwin_installed,
         g_tls_idx, unw ? 1 : 0);
    return p;
}

enum : int { kTNone = 0, kTSites = 1, kTClock = 2, kTAlt = 3 };
constexpr std::uintptr_t kAltTimesets[3] = {0x0AB5D010u, 0x074FA558u, 0x0856C6B4u};
std::atomic<int> g_treq{0};               // test for the next frame (probe -> hook)
std::atomic<std::uint32_t> g_tframe{0};   // frames seen by the timer hook
std::atomic<std::uint32_t> g_tapplied{0}; // frame the last test ran in
std::atomic<int> g_tapplied_kind{0};
int g_tactive = 0;                        // timer thread only: the test running this frame
std::uint8_t* g_tflags = nullptr;         // per-site test flags (in the stub cave, read by the stubs)
std::uint8_t g_tmask[kNumAllSites]{};     // flags for the next sites test (probe)
// his clock (5.3, clock=1 only): game ms + off. off grows by (f - 1) x the game frame time while slow-mo is on
// for him; when it ends off drops to 0. The game clock itself is never moved (5.4).
std::uint32_t g_clk_off = 0;  // timer thread only
double g_clk_acc = 0.0;       // fractional ms
std::atomic<std::uint32_t> g_clk_seen{0};   // his clock offset (ms), for the diag line

extern "C" void qs_timer_hook()
{
    const std::uint32_t fr = g_tframe.fetch_add(1, std::memory_order_acq_rel) + 1;
    SharedSlots* const sh = g_shared;
    const std::uintptr_t b = g_state.image_base;
    if (g_tactive == kTSites && g_tflags != nullptr)
        std::memset(g_tflags, 0, kNumAllSites);
    g_tactive = 0;
    const int r = g_treq.exchange(0, std::memory_order_acq_rel);
    const float f = g_factor;
    const float dt = *reinterpret_cast<const float*>(b + kGameDtRva);
    float extra_s = 0.0f;
    if (r == kTSites && g_tflags != nullptr) {
        std::memcpy(g_tflags, g_tmask, kNumAllSites);
        extra_s = (f - 1.0f) * dt;
    } else if (r == kTClock) {
        *reinterpret_cast<std::uint32_t*>(b + kGameTimesetRva) +=
            static_cast<std::uint32_t>((f - 1.0f) * dt * 1000.0f + 0.5f);
    } else if (r == kTAlt) {
        for (const std::uintptr_t ta : kAltTimesets) {
            auto* ts = reinterpret_cast<std::uint8_t*>(b + ta);
            float* tdt = reinterpret_cast<float*>(ts + 0xC);
            const float d = *tdt;
            if (!(d > 0.0f) || d > 1.0f)
                continue;
            *tdt = d * f;
            *reinterpret_cast<std::int32_t*>(ts + 0x10) = static_cast<std::int32_t>(d * f * 1000.0f);
            *reinterpret_cast<float*>(ts + 0x14) = 1.0f / (d * f);
            *reinterpret_cast<std::uint32_t*>(ts) += static_cast<std::uint32_t>((f - 1.0f) * d * 1000.0f + 0.5f);
        }
    }
    if (sh != nullptr) {
        auto* ts = reinterpret_cast<std::uint32_t*>(b + kGameTimesetRva); // ms, frame, previous ms
        // his time scale (5.4): elapsed game ms x the ms sites' constants -> his seconds. Spans of several
        // frames: f. Per-frame dt sites: this frame's exact ratio, his dt / this frame's game ms (the clock
        // steps in whole ms: 2 or 3 per frame at 0.05x).
        const bool him = sh->clk_on != 0 && dt > 0.0f && dt < 1.0f;
        const std::uint32_t dms = ts[0] - ts[2];
        const float sc = him ? f : 1.0f;
        const float se = !him ? 1.0f : dms != 0 && dms < 1000 ? f * dt * 1000.0f / static_cast<float>(dms) : f;
        sh->ms_scale = se;
        for (int k = 0; k < 16; ++k)
            if (g_ms_pad[k] != 0)
                sh->msk[k] = g_ms_orig[k] * ((g_ms_pad[k] & 0x10) != 0 ? se : sc);
        const bool on = g_ts_clock && sh->clk_on != 0;
        if (!on && g_clk_off != 0) {
            g_clk_off = 0;
            g_clk_acc = 0.0;
        }
        const std::uint32_t off0 = g_clk_off;
        if (on && dt > 0.0f && dt < 1.0f) {
            g_clk_acc += static_cast<double>(f - 1.0f) * static_cast<double>(dt) * 1000.0;
            const auto w = static_cast<std::uint32_t>(g_clk_acc);
            g_clk_acc -= w;
            g_clk_off += w;
        }
        const std::uint32_t hms = ts[0] + g_clk_off;
        g_clk_seen.store(g_clk_off, std::memory_order_relaxed);
        sh->hframe = ts[1];
        sh->hprev = ts[2] + off0;
        sh->hms = hms;
        sh->tsec = static_cast<float>(hms) * 0.001f + extra_s;
    }
    if (r != kTNone) {
        g_tactive = r;
        g_tapplied_kind.store(r, std::memory_order_relaxed);
        g_tapplied.store(fr, std::memory_order_release);
    }
}

void install_dtwin()
{
    if (!g_phys_patch.active || !g_cfg_motion || !g_cfg_dtwin)
        return;
    const std::uintptr_t b = g_state.image_base;
    auto* cave = static_cast<std::uint8_t*>(alloc_near(b + g_state.image_size / 2, kDtCave));
    const auto sh = reinterpret_cast<std::uintptr_t>(g_shared);
    if (cave == nullptr || !fits_rel32(reinterpret_cast<std::uintptr_t>(cave), sh) ||
        !fits_rel32(reinterpret_cast<std::uintptr_t>(cave) + kDtCave, sh)) {
        logf("quicksilver: no memory for the dt window stubs");
        return;
    }
    static_assert(kNumAllSites <= kDtCntFsm && kDtCntFsm + kNumAllSites <= kDtCntGrp &&
                      kDtCntGrp + kNumAllSites <= kDtCntEnt && kDtCntEnt + kNumAllSites <= kDtCntAnim &&
                      kDtCntAnim + kNumAllSites <= kDtCntCtx && kDtCntCtx + kNumAllSites <= kDtCntTest &&
                      (kDtCntTest + kNumAllSites) * 4 <= kDtFlagOff && kDtFlagOff + kNumAllSites <= kDtCntBytes,
                  "dt site counters");
    if (g_cfg_animwin && g_tls_idx == TLS_OUT_OF_INDEXES) {
        g_tls_idx = TlsAlloc();
        if (g_tls_idx != TLS_OUT_OF_INDEXES && g_tls_idx < 64) {
            g_tls_off = 0x1480u + 8u * g_tls_idx; // TEB TlsSlots
        } else {
            logf("quicksilver: no TLS slot below 64 (%lu): anim phase window off", g_tls_idx);
            if (g_tls_idx != TLS_OUT_OF_INDEXES)
                TlsFree(g_tls_idx);
            g_tls_idx = TLS_OUT_OF_INDEXES;
        }
    }
    g_dt_cave_lo = reinterpret_cast<std::uintptr_t>(cave);
    g_dt_cave_hi = g_dt_cave_lo + kDtCave;
    std::memset(cave, 0, kDtCntBytes);
    g_dt_count = reinterpret_cast<std::uint32_t*>(cave);
    g_tflags = cave + kDtFlagOff;
    std::uint8_t* p = cave + kDtCntBytes;
    std::uint8_t* const end = cave + kDtCave;
    p = install_dtwin_exit(p, end);
    if (!g_dtwin_exit.active)
        return;
    {   // his clock state before any stub reads it (5.3)
        const auto* ts = reinterpret_cast<const std::uint32_t*>(b + kGameTimesetRva);
        g_shared->hms = ts[0];
        g_shared->hframe = ts[1];
        g_shared->hprev = ts[2];
        g_shared->tsec = static_cast<float>(ts[0]) * 0.001f;
        float dt = 0.0f;
        rd(b + kGameDtRva, dt);
        g_shared->jdtms = static_cast<std::uint32_t>(dt * 1000.0f + 0.5f);
        g_shared->clk_on = 0;
        g_shared->ms_scale = 1.0f;
    }
    p = install_timer_hook(p, end, kTimerHookRva, kTimerFlagRva, &qs_timer_hook);
    g_ts_clock = g_cfg_clock && g_timer_patch.active;
    p = emit_ts_fill(p, end);
    if (g_ts_fill == 0)
        return;
    if (g_fsm_patch.active)
        for (int k = 0; k < 2; ++k)
            p = install_slot_exit(p, end, kFsmExits[k].rva, kFsmExits[k].bytes, kFsmExits[k].len,
                                  &g_shared->jthread2, g_fsm_exit[k], kFsmExits[k].name);
    struct Pending {
        std::uint32_t i;
        std::uint8_t code[16];
    };
    static Pending pend[kNumAllSites];
    std::size_t npend = 0;
    int differ = 0, range = 0;
    const std::size_t nsites = kNumAllSites;
    for (std::size_t i = 0; i < nsites; ++i) {
        if ((!g_cfg_ptrsites && i >= kNumDtWord && i < kNumAllDt) ||
            (!g_cfg_copysites && i >= kNumAllDt && i < kFirstClock) ||
            (!g_ts_clock && i >= kFirstClock && i < kFirstMs))
            continue;
        if (i >= kFirstMs && (!g_cfg_msdt || g_ts_clock || !g_timer_patch.active)) // his clock already scales them
            continue;
        if (!g_ts_clock && dt_site(i).which == 5) // the seconds reads need his clock
            continue;
        const DtSite& s = dt_site(i);
        const std::uintptr_t site = b + s.rva;
        std::uint8_t cur[16]{};
        if (s.len < 6 || s.len > 15 || s.disp + 4 > s.len ||
            !safe_copy(cur, reinterpret_cast<const void*>(site), s.len) || std::memcmp(cur, s.bytes, s.len) != 0) {
            ++differ;
            continue;
        }
        std::int32_t disp = 0;
        std::memcpy(&disp, s.bytes + s.disp, 4);
        const std::uintptr_t orig = site + s.len + static_cast<std::intptr_t>(disp);
        const std::uintptr_t want = s.which == 3   ? kCopyDtRva
                                    : s.which == 4 ? kCopyInvRva
                                    : s.which == 5 ? kCopySecRva
                                    : s.which == 1 ? kGameInvDtRva
                                                   : kGameDtRva;
        const bool tsl = s.which == 2 || s.which == 6 || s.which == 8;
        const bool orig_ok = tsl           ? (orig >= b + kGameTimesetRva && orig < b + kGameTimesetRva + 0x20)
                             : s.which == 9 ? (orig > b && orig + 4 <= b + g_state.image_size) // bytes matched
                                            : orig == b + want;
        if (!orig_ok) {
            ++differ;
            continue;
        }
        const auto sp = reinterpret_cast<std::uintptr_t>(p);
        if (p + 0x180 > end || !fits_rel32(site + 5, sp) || !fits_rel32(sp + 0x180, orig) ||
            !fits_rel32(sp + 0x180, site + s.len) || !fits_rel32(sp, b + kGameTimesetRva)) {
            ++range;
            continue;
        }
        const std::uintptr_t cnt[7] = {reinterpret_cast<std::uintptr_t>(&g_dt_count[i]),
                                       reinterpret_cast<std::uintptr_t>(&g_dt_count[kDtCntFsm + i]),
                                       reinterpret_cast<std::uintptr_t>(&g_dt_count[kDtCntGrp + i]),
                                       reinterpret_cast<std::uintptr_t>(&g_dt_count[kDtCntEnt + i]),
                                       reinterpret_cast<std::uintptr_t>(&g_dt_count[kDtCntAnim + i]),
                                       reinterpret_cast<std::uintptr_t>(&g_dt_count[kDtCntCtx + i]),
                                       reinterpret_cast<std::uintptr_t>(&g_dt_count[kDtCntTest + i])};
        const DtCtx* cx = g_cfg_ctx ? dt_ctx(s.rva) : nullptr;
        if (cx != nullptr)
            ++g_dt_ctx_sites;
        if (s.which == 9) { // the slot starts at the original constant
            float v = 0.0f;
            std::memcpy(&v, reinterpret_cast<const void*>(orig), 4);
            g_ms_orig[s.pad & 15] = v;
            g_shared->msk[s.pad & 15] = v;
        }
        g_dt_stub_idx[g_ndt_stubs] = static_cast<std::uint32_t>(i);
        ++g_ndt_stubs;
        p = emit_dt_stub(p, s, site, cnt, cx, reinterpret_cast<std::uintptr_t>(g_tflags + i));
        Pending& pe = pend[npend++];
        pe.i = static_cast<std::uint32_t>(i);
        std::memset(pe.code, 0x90, sizeof(pe.code));
        pe.code[0] = 0xE9;
        const std::int32_t rel = rel32_to(site + 5, sp);
        std::memcpy(pe.code + 1, &rel, 4);
    }
    g_dt_stubs_end = reinterpret_cast<std::uintptr_t>(p);
    FlushInstructionCache(GetCurrentProcess(), cave, static_cast<SIZE_T>(p - cave));
    freeze_other_threads(g_freeze);
    for (std::size_t k = 0; k < npend; ++k) {
        const DtSite& s = dt_site(pend[k].i);
        const std::uintptr_t site = b + s.rva;
        PatchRecord& rec = g_dt_patch[pend[k].i];
        DWORD old_protect = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(site), s.len, PAGE_EXECUTE_READWRITE, &old_protect))
            continue;
        std::memcpy(rec.saved, reinterpret_cast<void*>(site), s.len);
        rec.site = site;
        rec.len = s.len;
        std::memcpy(reinterpret_cast<void*>(site), pend[k].code, s.len);
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), s.len);
        VirtualProtect(reinterpret_cast<void*>(site), s.len, old_protect, &old_protect);
        rec.active = true;
        ++g_dt_installed;
        if (pend[k].i >= kFirstMs) {
            ++g_dt_ms_installed;
            g_ms_pad[s.pad & 15] = static_cast<std::uint8_t>(s.pad | 0x20); // nonzero = in use
        } else if (pend[k].i >= kFirstClock)
            ++g_dt_clock_installed;
        else if (pend[k].i >= kNumAllDt)
            ++g_dt_copy_installed;
        else if (pend[k].i >= kNumDtWord)
            ++g_dt_ptr_installed;
    }
    thaw_threads(g_freeze);
    g_dtwin_fsm_ok = g_dt_installed > 0 && g_fsm_exit[0].active;
    if (g_cfg_group > 0 && g_dt_installed > 0) {
        g_shared->grp_vt = b + kGroupVtRva;
        g_shared->grp_mul = g_cfg_group >= 2 ? g_factor : 1.0f;
        p = install_group_window(p, end, kGroupRunRva);
    }
    if (g_cfg_entity && g_dt_installed > 0)
        for (int k = 0; k < kNumEntityWins; ++k)
            p = install_entity_window(p, end, kEntityWins[k].rva, kEntityWins[k].bytes, kEntityWins[k].len,
                                      g_entity_patch[k], kEntityWins[k].name);
    if (g_tls_off != 0 && g_dt_installed > 0)
        p = install_anim_window(p, end);
    logf("quicksilver: dt window: %d/%zu global dt reads redirected inside his windows (%d pointer / wide timeset "
         "reads, %zu leaf reads, %d copy-block reads, %d game clock / dt ms reads, his clock %s, %d/%zu clock-delta "
         "seconds constants, %d with his-context check)%s (%d differ, %d out of range, stubs %llu/%zu bytes)",
         g_dt_installed, nsites, g_dt_ptr_installed, kNumDtLeafSites + kNumDtLeafPtrSites, g_dt_copy_installed,
         g_dt_clock_installed, g_ts_clock ? "on" : "off", g_dt_ms_installed, kNumMsSites, g_dt_ctx_sites,
         g_dtwin_fsm_ok ? ", task tree window on" : "", differ, range,
         static_cast<unsigned long long>(p - cave), kDtCave);
}

// Task tree window: called from qs_fsm_hook on every FSM update entry.
void dtwin_fsm(bool jason)
{
    if (!g_dtwin_fsm_ok)
        return;
    SharedSlots* const sh = g_shared;
    const auto tid = static_cast<std::uint32_t>(GetCurrentThreadId());
    if (jason && sh->jped != 0) {
        const float dt = *reinterpret_cast<const float*>(g_state.image_base + kGameDtRva);
        const float inv = *reinterpret_cast<const float*>(g_state.image_base + kGameInvDtRva);
        sh->jdt = dt * g_factor;
        sh->jinv = inv / g_factor;
        sh->jthread2 = tid;
        ++sh->win2_open;
    } else if (sh->jthread2 == tid) {
        sh->jthread2 = 0;
        ++sh->win2_stale;
    }
}

void remove_dtwin()
{
    restore_patch(g_timer_patch);
    g_treq.store(0);
    if (g_tflags != nullptr)
        std::memset(g_tflags, 0, kNumAllSites);
    for (auto& rec : g_animwin_patch)
        restore_patch(rec);
    restore_patch(g_group_patch);
    for (auto& rec : g_entity_patch)
        restore_patch(rec);
    g_dtwin_fsm_ok = false;
    if (g_shared) {
        g_shared->jthread2 = 0;
        g_shared->jthread3 = 0;
        g_shared->jthread4 = 0;
    }
    restore_patch(g_fsm_exit[0]);
    restore_patch(g_fsm_exit[1]);
    if (g_dt_installed == 0)
        return;
    freeze_other_threads(g_freeze);
    for (auto& rec : g_dt_patch) {
        if (!rec.active)
            continue;
        DWORD old_protect = 0;
        if (VirtualProtect(reinterpret_cast<void*>(rec.site), rec.len, PAGE_EXECUTE_READWRITE, &old_protect)) {
            std::memcpy(reinterpret_cast<void*>(rec.site), rec.saved, rec.len);
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(rec.site), rec.len);
            VirtualProtect(reinterpret_cast<void*>(rec.site), rec.len, old_protect, &old_protect);
        }
        rec.active = false;
    }
    thaw_threads(g_freeze);
    g_dt_installed = 0;
}

std::size_t dtwin_base(int win)
{
    return win == 5 ? kDtCntCtx : win == 4 ? kDtCntAnim : win == 3 ? kDtCntEnt : win == 2 ? kDtCntGrp : win ? kDtCntFsm : 0;
}

const char* dtwin_name(int win)
{
    return win == 5 ? "his context" : win == 4 ? "anim phase" : win == 3 ? "entity" : win == 2 ? "group" : win ? "task tree" : "motion";
}

std::uint64_t dtwin_reads(int win)
{
    std::uint64_t n = 0;
    if (g_dt_count != nullptr)
        for (std::size_t i = 0; i < kNumAllSites; ++i)
            n += g_dt_count[dtwin_base(win) + i];
    return n;
}

const char* dt_which_name(const DtSite& s)
{
    static const char* const n[10] = {"dt",     "1/dt",  "timeset", "dt copy", "1/dt copy",
                                      "time s", "clock", "?",       "dt ms",   "ms->s"};
    return s.which < 10 ? n[s.which] : "?";
}

// Top sites by redirected reads since load (which code reads the dt inside his updates).
void dtwin_top()
{
    if (g_dt_count == nullptr || g_shared == nullptr)
        return;
    logf("quicksilver: dt windows: motion %u (%u stale), task trees %u (%u stale), his group %u (%u nested), his "
         "entity updates %u (%u nested), anim phases %u; reads redirected motion %llu, task trees %llu, group %llu, "
         "entity %llu, anim phases %llu, his context (outside windows) %llu",
         g_shared->win_open, g_shared->win_stale, g_shared->win2_open, g_shared->win2_stale, g_shared->win3_open,
         g_shared->win3_nested, g_shared->win4_open, g_shared->win4_nested, g_shared->win5_open,
         static_cast<unsigned long long>(dtwin_reads(0)), static_cast<unsigned long long>(dtwin_reads(1)),
         static_cast<unsigned long long>(dtwin_reads(2)), static_cast<unsigned long long>(dtwin_reads(3)),
         static_cast<unsigned long long>(dtwin_reads(4)), static_cast<unsigned long long>(dtwin_reads(5)));
    for (int win = 0; win < 6; ++win) {
        const std::uint32_t* cnt = g_dt_count + dtwin_base(win);
        constexpr int kTop = 16;
        std::uint32_t top[kTop];
        int ntop = 0, hit = 0;
        for (std::size_t i = 0; i < kNumAllSites; ++i) {
            const std::uint32_t c = cnt[i];
            if (c == 0)
                continue;
            ++hit;
            int k;
            if (ntop < kTop) {
                k = ntop++;
            } else {
                if (cnt[top[kTop - 1]] >= c)
                    continue;
                k = kTop - 1;
            }
            while (k > 0 && cnt[top[k - 1]] < c) {
                top[k] = top[k - 1];
                --k;
            }
            top[k] = static_cast<std::uint32_t>(i);
        }
        logf("quicksilver:   %s window: %d sites read the dt", dtwin_name(win), hit);
        for (int k = 0; k < ntop; ++k)
            logf("quicksilver:     dt read %07X %s x%u", dt_site(top[k]).rva, dt_which_name(dt_site(top[k])),
                 cnt[top[k]]);
    }
}

// X is valid for Jason when [X+8] is an update node whose first qword is his ped
// and X+0x190 holds a plausible dt.
bool anim_ctx_valid(std::uint64_t x, std::uint64_t ped)
{
    std::uint64_t node = 0, ent = 0;
    float dt = 0.0f;
    if (x < 0x10000 || (x & 7) != 0 || in_image(x) || !rd(x + 8, node) || node < 0x10000 || !rd(node, ent))
        return false;
    if ((ent & ~0xFull) != ped)
        return false;
    return rd(x + 0x190, dt) && dt >= 0.0f && dt < 1.0f;
}

std::uint64_t find_anim_ctx(const PlayerInfo& p)
{
    std::uint64_t x = 0;
    if (p.comp[0x1C] && rd(p.comp[0x1C] + 0x60, x) && anim_ctx_valid(x, p.ped)) {
        g_anim_how = 1;
        return x;
    }
    for (int id = 0; id < kMaxComps; ++id) {
        const std::uint64_t c = p.comp[id];
        if (c == 0)
            continue;
        std::uint64_t sz = p.comp_size[id] ? p.comp_size[id] : 0x100;
        if (sz > 0x4000)
            sz = 0x4000;
        for (std::uint64_t off = 0; off + 8 <= sz; off += 8) {
            std::uint64_t q = 0;
            if (rd(c + off, q) && anim_ctx_valid(q, p.ped)) {
                g_anim_how = 2;
                logf("quicksilver: anim context found at comp%02X+%llX", id, static_cast<unsigned long long>(off));
                return q;
            }
        }
    }
    return 0;
}

std::atomic<std::uint32_t> g_c3_scaled{0};
std::atomic<std::uint32_t> g_c3_skipped{0};
float g_c3_last_raw = 0.0f;

void c3_fix(std::uint64_t a)
{
    const SharedSlots* sh = g_shared;
    if (sh == nullptr || a == 0)
        return;
    __try {
        auto* v = reinterpret_cast<float*>(a);
        const float x = *v;
        const float rdt = sh->real_dt;
        if (x > 0.0f && rdt > 0.0f && std::fabs(x * g_factor - rdt) <= 0.05f * rdt) {
            *v = x * g_factor;
            g_c3_last_raw = x;
            g_c3_scaled.fetch_add(1, std::memory_order_relaxed);
        } else if (std::fabs(x - rdt) > 0.05f * rdt) {
            g_c3_last_raw = x;
            g_c3_skipped.fetch_add(1, std::memory_order_relaxed);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void c3_arm(std::uint64_t a)
{
    g_c3_addr.store(a, std::memory_order_relaxed);
    if (a == 0 && g_dr_gen.load(std::memory_order_acquire) < 0)
        return;
    if (g_veh == nullptr)
        g_veh = AddVectoredExceptionHandler(1, &veh_handler);
    DWORD64 dr[4]{};
    DWORD64 dr7 = 0;
    if (a != 0) {
        dr[0] = a;
        dr7 = dr7_bits(0, 1, 4);
    }
    if (!apply_debug_regs(dr, dr7))
        logf("quicksilver: comp3 timestep fix: no debug register set left");
    else
        logf("quicksilver: comp3 timestep fix %s (%llX)", a != 0 ? "armed" : "off", static_cast<unsigned long long>(a));
}

void c3_maintain(std::uint64_t c3)
{
    std::uint64_t want = (g_cfg_c3 && c3 != 0) ? c3 + 0x54 : 0;
    if ((want & 3) != 0) {
        static bool once = false;
        if (!once)
            logf("quicksilver: comp3 timestep %llX not aligned, fix off", static_cast<unsigned long long>(want));
        once = true;
        want = 0;
    }
    if (want != g_c3_addr.load(std::memory_order_relaxed))
        c3_arm(want);
}

// Publishes Jason's object ranges and the real-time dt for the stubs and the
// FSM hook; clears them when the slow-mo is off.
void update_jason_time(bool active)
{
    PlayerInfo p{};
    const bool ok = active && resolve_player(p) && p.ped != 0;
    if (!ok) {
        g_jason_ped.store(0, std::memory_order_relaxed);
        g_state.phys_on = false;
        if (g_shared) {
            if (!active) // a transient resolve miss keeps his clock running; only the release syncs
                g_shared->clk_on = 0;
            g_shared->jphys = 0;
            g_shared->jped = 0;
            g_shared->jthread = 0;
            g_shared->jthread2 = 0;
            g_shared->jthread3 = 0;
            g_shared->jthread4 = 0;
            g_shared->anim_lim = 1e9f;
            g_shared->air_seen = 0;
            g_shared->phys_factor = 1.0f;
            g_shared->anim_node = 0;
            for (int i = 0; i < kObjSlots; ++i) {
                g_shared->hi[i] = 0;
                g_shared->lo[i] = 0;
            }
        }
        g_state.anim_on = false;
        g_cls_x = 0;
        g_cls_node = 0;
        c3_maintain(0);
        return;
    }
    if (g_shared) {
        float dt = 0.0f, inv = 0.0f;
        rd(g_state.image_base + kGameDtRva, dt);
        rd(g_state.image_base + kGameInvDtRva, inv);
        g_shared->real_dt = dt * g_factor;
        g_shared->real_inv = inv / g_factor;
        g_shared->jdt = dt * g_factor; // context reads can come before any window this frame (5.1)
        g_shared->jinv = inv / g_factor;
        g_shared->jdtms = static_cast<std::uint32_t>(dt * g_factor * 1000.0f + 0.5f);
        g_shared->clk_on = 1;
        g_shared->anim_lim = dt > 0.0f ? dt * 2.5f : 1e9f;
        const bool sites = g_cfg_sites || g_cfg_ctx;
        for (int id = 0; id < kMaxComps && id < 0x80; ++id) {
            const std::uint64_t c = sites ? p.comp[id] : 0;
            const std::uint64_t sz = p.comp_size[id] ? p.comp_size[id] : 0x100;
            g_shared->lo[id] = c;
            g_shared->hi[id] = c ? c + sz : 0;
        }
        g_shared->lo[0x80] = sites ? p.ped : 0;
        g_shared->hi[0x80] = sites ? p.ped + kPedSize : 0;

        // anim context: re-validate every tick, search again at most once a second
        if (g_anim_x != 0 && !anim_ctx_valid(g_anim_x, p.ped))
            g_anim_x = 0;
        if (g_anim_x == 0 && g_state.time >= g_anim_retry) {
            g_anim_retry = g_state.time + 1.0;
            g_anim_x = find_anim_ctx(p);
            g_anim_node = 0;
            if (g_anim_x != 0)
                rd(g_anim_x + 8, g_anim_node);
            static std::uint64_t logged = ~0ull;
            if (g_anim_x != logged) {
                logged = g_anim_x;
                logf("quicksilver: anim context %llX node %llX (%s)", static_cast<unsigned long long>(g_anim_x),
                     static_cast<unsigned long long>(g_anim_node),
                     g_anim_x == 0 ? "not found" : (g_anim_how == 1 ? "comp1C+60" : "scan"));
                std::uint32_t n = 0;
                if (g_anim_node != 0 && rd(g_anim_node + 0x190, n) && n <= 32) {
                    for (std::uint32_t i = 0; i < n; ++i) {
                        std::uint64_t c = 0, back = 0, vt = 0;
                        float d190 = 0.0f, d1c0 = 0.0f;
                        if (!rd(g_anim_node + 0xA0 + 8ull * i, c) || c == 0)
                            continue;
                        rd(c, vt);
                        rd(c + 8, back);
                        rd(c + 0x190, d190);
                        rd(c + 0x1C0, d1c0);
                        logf("quicksilver:   node comp %u %llX vt %llX back %d dt190 %.5f dt1c0 %.5f", i,
                             static_cast<unsigned long long>(c),
                             static_cast<unsigned long long>(in_image(vt) ? vt - g_state.image_base : vt),
                             back == g_anim_node ? 1 : 0, static_cast<double>(d190), static_cast<double>(d1c0));
                    }
                }
            }
        }
        // A/B windows: 0 phys+anim, 1 phys only; afterwards both
        bool anim = g_cfg_anim && g_anim_patch.active && g_anim_x != 0 && g_anim_node != 0;
        bool phys = g_cfg_phys && g_phys_patch.active && !g_state.phys_blocked;
        const std::uint64_t jphys = phys ? resolve_phys(p.ped) : 0;
        phys = phys && jphys != 0;
        g_shared->factor = g_anim_factor; // 5.9: anim factor (= g_factor at 1x)
        g_shared->anim_node = anim ? g_anim_node : 0;
        // with the motion fix gravity is already real-time in his commanded velocity
        g_shared->air = (g_state.air && !g_motion_patch.active) ? 1 : 0;
        g_shared->air_seen = g_state.air ? 1 : 0;
        // factor before inst when turning on, inst cleared before factor when turning off;
        // motion (real-unit commands) on before the physics step, off after it
        if (phys) {
            g_shared->phys_factor = g_factor;
            g_shared->jped = g_motion_patch.active ? p.ped : 0;
            g_shared->jphys = jphys;
        } else {
            g_shared->jphys = 0;
            g_shared->jped = 0;
            g_shared->phys_factor = 1.0f;
        }
        g_state.anim_on = anim;
        g_state.phys_on = phys;
    }
    g_cls_x = g_anim_x;
    g_cls_node = g_anim_node;
    if (g_shared) { // anim node / context ranges for the context checks (as classify_ptr)
        const bool fill = g_cfg_sites || g_cfg_ctx;
        g_shared->lo[0x81] = fill ? g_anim_node : 0;
        g_shared->hi[0x81] = fill && g_anim_node ? g_anim_node + 0x800 : 0;
        g_shared->lo[0x82] = fill ? g_anim_x : 0;
        g_shared->hi[0x82] = fill && g_anim_x ? g_anim_x + 0x200 : 0;
    }
    c3_maintain(p.comp[3]);
    g_jason_ped.store(p.ped, std::memory_order_relaxed);
}

// ------------------------------------------------------------- natives

void clear_time_scale_lock()
{
    if (g_state.image_base == 0)
        return;
    auto* lock = reinterpret_cast<std::uint8_t*>(g_state.image_base + kTimeScaleLockRva);
    DWORD old_protect = 0;
    if (VirtualProtect(lock, 1, PAGE_READWRITE, &old_protect)) {
        *lock = 0;
        VirtualProtect(lock, 1, old_protect, &old_protect);
    }
}

void set_time_scale(float scale)
{
    g_state.inv.invoke_void(vise::natives::MISC::SET_TIME_SCALE, scale);
}

vise::NativeHandle player_ped()
{
    return vise::game::Player::local(g_state.inv).ped_handle();
}


std::uint64_t g_phys_obj = 0; // Jason's physics-level object

// Same lookup as GET_ENTITY_VELOCITY (0xA9D5A0 -> 0x4E43940 -> 0xE21D0).
std::uint64_t resolve_phys(std::uint64_t ped)
{
    std::uint64_t h = 0, lvl = 0, tbl = 0, obj = 0;
    std::uint32_t v = 0;
    std::uint16_t gen = 0;
    if (!rd(ped + 0x38, h) || h == 0 || !rd(h + 0x10, v))
        return 0;
    if (v < 1)
        v = 1;
    if (!rd(g_state.image_base + kPhysLevelRva, lvl) || lvl == 0 || !rd(lvl + 0x28, tbl) || tbl == 0)
        return 0;
    const std::uint64_t e = tbl + 16ull * (v & 0xFFFFu);
    if (!rd(e + 8, gen) || gen != static_cast<std::uint16_t>(v >> 16) || !rd(e, obj))
        return 0;
    return obj;
}

// 6.5 mass override. A ped's collider is [inst+0x20]; mass / inverse mass is the
// float pair at collider+0x28/+0x2C. Everything is checked before a single write and
// the pointers are re-checked every tick, so a respawn or a freed object cannot make
// us write into unrelated memory. The collider is per-instance: only Jason changes.
bool sane_mass(float m)
{
    return m >= 0.5f && m <= 5000.0f; // peds and vehicles only
}

std::size_t readable_span(std::uint64_t a, std::size_t want)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(a), &mbi, sizeof(mbi)) == 0)
        return 0;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
        return 0;
    if ((mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) == 0)
        return 0; // writable data only
    const std::uint64_t end = reinterpret_cast<std::uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
    const std::uint64_t n = end - a;
    return static_cast<std::size_t>(n < want ? n : want);
}

// Still ours: it holds the scaled value we wrote, or it is his collider and still
// holds its untouched base. A rebuilt / re-linked collider can keep the value
// without the back pointer, so the value is the primary test; a collider whose mass
// changed to something else is left alone.
bool mass_ours(std::uint64_t col, std::uint64_t inst)
{
    float cur = 0.0f;
    if (!rd(col + 0x28, cur) || !(cur > 0.0f))
        return false;
    if (g_mass_applied > 0.0f && cur >= g_mass_applied * 0.99f && cur <= g_mass_applied * 1.01f)
        return true;
    std::uint64_t back = 0;
    return rd(col + 8, back) && back == inst && g_mass_base > 0.0f && cur >= g_mass_base * 0.99f &&
           cur <= g_mass_base * 1.01f;
}

void mass_restore_at(std::uint64_t col, std::uint64_t inst)
{
    if (col == 0 || readable_span(col + 0x28, 8) < 8 || !mass_ours(col, inst))
        return;
    *reinterpret_cast<float*>(col + 0x28) = g_mass_base;
    *reinterpret_cast<float*>(col + 0x2C) = g_mass_inv;
}

void mass_off()
{
    if (g_mass_on) {
        mass_restore_at(g_mass_col, g_mass_inst);
        // a collider rebuilt between the last on-tick and this release: restore the
        // one his ped has now as well (the ped is still published on the release tick)
        const std::uint64_t ped = g_jason_ped.load(std::memory_order_relaxed);
        const std::uint64_t inst = ped != 0 ? resolve_phys(ped) : 0;
        std::uint64_t col = 0;
        if (inst != 0 && rd(inst + 0x20, col) && col != 0 && col != g_mass_col)
            mass_restore_at(col, inst);
    }
    g_mass_on = false;
    g_mass_inst = 0;
    g_mass_col = 0;
    g_mass_base = 0.0f;
    g_mass_inv = 0.0f;
    g_mass_applied = 0.0f;
}

// Takes the untouched mass of a new collider as the base. A collider that was built
// while an older override was still applied is already base x k: divide it out and
// put the base back, so a rebuild cannot leave Jason heavy after the release.
bool mass_attach(std::uint64_t inst, std::uint64_t col, float k)
{
    float m = 0.0f;
    if (!rd(col + 0x28, m))
        return false;
    if (!sane_mass(m)) {
        const float raw = m / k;
        if (!sane_mass(raw))
            return false;
        m = raw;
        if (readable_span(col + 0x28, 8) >= 8) {
            *reinterpret_cast<float*>(col + 0x28) = m;
            *reinterpret_cast<float*>(col + 0x2C) = 1.0f / m;
        }
    }
    float inv = 0.0f;
    if (!rd(col + 0x2C, inv) || !(inv > 0.0f) || inv > 1.0f)
        inv = 1.0f / m;
    g_mass_inst = inst;
    g_mass_col = col;
    g_mass_base = m;
    g_mass_inv = inv;
    return true;
}

// on = slow-mo on. While it is on, every tick re-asserts the scaled values in case
// the game rewrites them; off restores the originals. A failed player lookup keeps
// the running override (same rule as his clock): only a deliberate release restores.
void mass_guard(bool on)
{
    if (!on || !g_cfg_mass || g_cfg_massmul <= 1) {
        mass_off();
        return;
    }
    const std::uint64_t ped = g_jason_ped.load(std::memory_order_relaxed);
    if (ped == 0)
        return;
    const std::uint64_t inst = resolve_phys(ped);
    std::uint64_t col = 0;
    if (inst == 0 || !rd(inst + 0x20, col) || col == 0)
        return;
    const float k = static_cast<float>(g_cfg_massmul);
    if (col != g_mass_col) {
        mass_off(); // his physics object was recreated: put the old one back first
        if (!mass_attach(inst, col, k))
            return;
    }
    if (readable_span(g_mass_col + 0x28, 8) < 8) {
        mass_off(); // dangling: the object is gone, nothing safe to write or restore
        return;
    }
    const float nm = g_mass_base * k;
    if (!(nm > 0.0f) || nm > 3.0e7f)
        return;
    *reinterpret_cast<float*>(g_mass_col + 0x28) = nm;
    *reinterpret_cast<float*>(g_mass_col + 0x2C) = 1.0f / nm;
    g_mass_applied = nm;
    if (!g_mass_on) {
        g_mass_on = true;
        logf("quicksilver: Jason mass %.1f -> %.0f kg (x%d, collider %llX) while slow-mo is on",
             static_cast<double>(g_mass_base), static_cast<double>(nm), g_cfg_massmul,
             static_cast<unsigned long long>(g_mass_col));
    }
}

// 6.8 hand trail: one looped emitter per hand bone, started and stopped by us.
using PtfxStartFn = std::int32_t(__fastcall*)(std::uint32_t effect, void* entity, std::int32_t bone,
                                              const float* offset, const float* rot, float scale,
                                              bool inv_x, bool inv_y, bool inv_z, std::int32_t extra);
using PtfxStopFn = void(__fastcall*)(std::int32_t id);
using HandleToEntityFn = void*(__fastcall*)(const vise::NativeHandle* handle);

void* fx_entity(const vise::NativeHandle* h)
{
    __try {
        auto fn = reinterpret_cast<HandleToEntityFn>(g_state.image_base + kRvaHandleToEntity);
        auto* e = static_cast<std::uint8_t*>(fn(h));
        if (e == nullptr)
            return nullptr;
        // same checks as the native (0x3C22EE0): the entity needs its drawable / skeleton
        const std::uint64_t d = *reinterpret_cast<std::uint64_t*>(e + 0x28);
        if (d == 0 || *reinterpret_cast<std::uint64_t*>(d + 8) == 0)
            return nullptr;
        return e;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

std::int32_t fx_start(void* ent, std::int32_t bone)
{
    alignas(16) float off[4]{0.0f, 0.0f, 0.0f, 0.0f};
    alignas(16) float rot[4]{0.0f, 0.0f, 0.0f, 0.0f};
    __try {
        auto fn = reinterpret_cast<PtfxStartFn>(g_state.image_base + kRvaPtfxStartLooped);
        return fn(kFxEffect, ent, bone, off, rot, kFxScale, false, false, false, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void fx_stop(std::int32_t id)
{
    if (id <= 0 || g_state.image_base == 0)
        return;
    __try {
        reinterpret_cast<PtfxStopFn>(g_state.image_base + kRvaPtfxStopLooped)(id);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void fx_stop_all()
{
    for (auto& id : g_fx_id) {
        fx_stop(id);
        id = 0;
    }
}

// 6.9 keyframe patches (see the globals). Plain data only in here: __try needs no unwinding.
using PtfxRuleFn = std::uint8_t*(__fastcall*)(std::uint32_t hash);

std::uint8_t* fx_rule()
{
    if (g_state.image_base == 0)
        return nullptr;
    __try {
        return reinterpret_cast<PtfxRuleFn>(g_state.image_base + kRvaPtfxRuleByHash)(kFxEffect);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

template <class T> T fx_rd(const std::uint8_t* p)
{
    return *reinterpret_cast<const T*>(p);
}

void fxp_set(float* v, float x, float y, float z)
{
    if (g_fxp_n >= kFxPatchMax)
        return;
    FxPatch& e = g_fxp[g_fxp_n++];
    e.p = v;
    e.orig[0] = v[0];
    e.orig[1] = v[1];
    e.orig[2] = v[2];
    v[0] = x;
    v[1] = y;
    v[2] = z;
}

bool fx_name_is(const std::uint8_t* s, const char* want)
{
    if (s == nullptr)
        return false;
    for (int i = 0; i < 64; ++i) {
        if (s[i] != static_cast<std::uint8_t>(want[i]))
            return false;
        if (want[i] == 0)
            return true;
    }
    return false;
}

// Rewrites the keyframes of the loaded effect `rule`. Returns false if its data faulted
// (whatever was written before the fault is recorded and gets put back).
bool fx_patch_write(std::uint8_t* rule, int* colours, int* sizes, bool* dist)
{
    __try {
        auto* const* evs = fx_rd<std::uint8_t* const*>(rule + 0x38);
        const unsigned nev = fx_rd<std::uint16_t>(rule + 0x40);
        for (unsigned i = 0; evs != nullptr && i < nev && i < 16; ++i) {
            std::uint8_t* ev = evs[i];
            if (ev == nullptr)
                continue;
            if (std::uint8_t* pr = fx_rd<std::uint8_t*>(ev + 0x58)) { // particle rule: colour keyframes
                auto* const* beh = fx_rd<std::uint8_t* const*>(pr + 0x188);
                const unsigned nb = fx_rd<std::uint16_t>(pr + 0x190);
                for (unsigned j = 0; beh != nullptr && j < nb && j < 64; ++j) {
                    std::uint8_t* b = beh[j];
                    if (b == nullptr || fx_rd<std::uint32_t>(b + 0x30) != kKfpEmissive ||
                        fx_rd<std::uint32_t>(b + 0x70) != kKfpRgbaA || fx_rd<std::uint32_t>(b + 0xB0) != kKfpRgbaB)
                        continue;
                    // GPU-simulated rule (keyframe texture at +0x1B8): the GPU never reads these
                    // keyframes, so take the tint that turns its baked colour sky blue (before the
                    // CPU copy is overwritten below)
                    const float wgt = fx_rd<float>(b + 0x1BC);
                    std::uint8_t* e0 = fx_rd<std::uint8_t*>(b + 0x50);
                    if (fx_rd<std::uint8_t*>(pr + 0x1B8) != nullptr && wgt > 0.0f && e0 != nullptr &&
                        fx_rd<std::uint16_t>(b + 0x58) > 0) {
                        const float* o = reinterpret_cast<const float*>(e0 + 0x10);
                        const float sky[3]{kFxR, kFxG, kFxB};
                        bool ok = true;
                        float t[3];
                        for (int c = 0; c < 3; ++c) {
                            ok = ok && o[c] > 0.05f;
                            t[c] = ok ? (sky[c] / o[c] - 1.0f) / wgt + 1.0f : 1.0f;
                            ok = ok && t[c] > 0.0f;
                        }
                        if (ok) {
                            g_fx_tint[0] = t[0];
                            g_fx_tint[1] = t[1];
                            g_fx_tint[2] = t[2];
                            g_fx_tint_ok = true;
                        }
                    }
                    for (int k = 1; k <= 2; ++k) {
                        std::uint8_t* kp = b + k * 0x40;
                        std::uint8_t* ents = fx_rd<std::uint8_t*>(kp + 0x10);
                        const unsigned n = fx_rd<std::uint16_t>(kp + 0x18);
                        for (unsigned m = 0; ents != nullptr && m < n && m < 32; ++m) {
                            fxp_set(reinterpret_cast<float*>(ents + m * 0x20 + 0x10), kFxR, kFxG, kFxB);
                            ++*colours;
                        }
                    }
                }
            }
            std::uint8_t* em = fx_rd<std::uint8_t*>(ev + 0x50); // emitter rule: the smoke ribbon
            if (em == nullptr || !fx_name_is(fx_rd<const std::uint8_t*>(em + 0x20), "sp_ent_electric_smoke_trail"))
                continue;
            std::uint8_t* sk = em + 0x180; // size scalar held at its peak
            if (fx_rd<std::uint32_t>(sk + 0x30) == kKfpSizeScalar) {
                std::uint8_t* ents = fx_rd<std::uint8_t*>(sk + 0x10);
                const unsigned n = fx_rd<std::uint16_t>(sk + 0x18);
                float mx[3]{0.0f, 0.0f, 0.0f};
                for (unsigned m = 0; ents != nullptr && m < n && m < 32; ++m) {
                    const float* v = reinterpret_cast<const float*>(ents + m * 0x20 + 0x10);
                    for (int c = 0; c < 3; ++c)
                        mx[c] = (std::max)(mx[c], v[c]);
                }
                for (unsigned m = 0; ents != nullptr && m < n && m < 32 && mx[0] > 0.0f; ++m) {
                    fxp_set(reinterpret_cast<float*>(ents + m * 0x20 + 0x10), mx[0], mx[1], mx[2]);
                    ++*sizes;
                }
            }
            std::uint8_t* dk = em + 0x80; // spawn over distance: our one-entry keyframe
            if (g_fxp_buf != nullptr && g_fxp_dist == nullptr && fx_rd<std::uint32_t>(dk + 0x30) == kKfpSpawnDist) {
                std::uint64_t old_ptr = fx_rd<std::uint64_t>(dk + 0x10);
                if (g_fxp_unhook == dk) { // put back last time but its pointer is still ours
                    old_ptr = g_fxp_unhook_ptr;
                    g_fxp_unhook = nullptr;
                }
                const std::uint32_t old_cnt = fx_rd<std::uint32_t>(dk + 0x18);
                if ((old_cnt & 0xFFFFu) == 0) { // only where the effect has none of its own
                    g_fxp_dist_ptr = old_ptr;
                    g_fxp_dist_cnt = old_cnt;
                    *reinterpret_cast<volatile std::uint64_t*>(dk + 0x10) = reinterpret_cast<std::uint64_t>(g_fxp_buf);
                    std::atomic_thread_fence(std::memory_order_release);
                    *reinterpret_cast<volatile std::uint32_t*>(dk + 0x18) = 0x00010001u; // count 1, cap 1
                    g_fxp_dist = dk;
                    *dist = true;
                }
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void fx_patch_apply()
{
    g_fxp_restore_in = -1.0f;
    if (g_fxp_rule != nullptr)
        return; // still on from the last slow-mo
    std::uint8_t* rule = fx_rule();
    if (rule == nullptr) {
        logf("quicksilver: hand trail recolour - effect rule not found (trail keeps its own colours)");
        return;
    }
    if (g_fxp_buf == nullptr) {
        g_fxp_buf = static_cast<float*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (g_fxp_buf != nullptr) { // (time 0, 1/dt 0, -, -, min, max, -, -)
            g_fxp_buf[4] = kFxSmokePerMetre;
            g_fxp_buf[5] = kFxSmokePerMetre;
        }
    }
    g_fxp_n = 0;
    g_fxp_dist = nullptr;
    g_fxp_rule = rule;
    g_fxp_check = 2.0f;
    int colours = 0, sizes = 0;
    bool dist = false;
    g_fx_tint_ok = false;
    const bool ok = fx_patch_write(rule, &colours, &sizes, &dist);
    logf("quicksilver: hand trail recolour%s - %d colour keyframes sky blue, spark tint %s %.3f %.3f %.3f, "
         "smoke ribbon %s (%.0f points per metre), %d size keyframes held (rule %p)",
         ok ? "" : " FAULTED part way", colours, g_fx_tint_ok ? "set" : "NOT set",
         static_cast<double>(g_fx_tint[0]), static_cast<double>(g_fx_tint[1]), static_cast<double>(g_fx_tint[2]),
         dist ? "spawn over distance set" : "spawn over distance NOT set", static_cast<double>(kFxSmokePerMetre),
         sizes, static_cast<void*>(rule));
}

// Puts the keyframes back (if their effect is still the loaded one).
void fx_patch_restore()
{
    g_fxp_restore_in = -1.0f;
    if (g_fxp_rule == nullptr)
        return;
    std::uint8_t* const rule = g_fxp_rule;
    g_fxp_rule = nullptr;
    if (fx_rule() != rule) { // the asset was reloaded: those addresses are not ours any more
        g_fxp_n = 0;
        g_fxp_dist = nullptr;
        logf("quicksilver: hand trail recolour - effect data reloaded, nothing to put back");
        return;
    }
    __try {
        for (int i = 0; i < g_fxp_n; ++i) {
            float* v = g_fxp[i].p;
            v[0] = g_fxp[i].orig[0];
            v[1] = g_fxp[i].orig[1];
            v[2] = g_fxp[i].orig[2];
        }
        if (g_fxp_dist != nullptr) {
            // count first; the pointer goes back a couple of ticks later, so a reader that took
            // the old count never meets a missing array
            *reinterpret_cast<volatile std::uint32_t*>(g_fxp_dist + 0x18) = g_fxp_dist_cnt;
            g_fxp_unhook = g_fxp_dist;
            g_fxp_unhook_rule = rule;
            g_fxp_unhook_ptr = g_fxp_dist_ptr;
            g_fxp_unhook_ticks = 3;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_fxp_n = 0;
    g_fxp_dist = nullptr;
    logf("quicksilver: hand trail recolour put back");
}

void fx_unhook_now()
{
    if (g_fxp_unhook == nullptr)
        return;
    std::uint8_t* const kp = g_fxp_unhook;
    g_fxp_unhook = nullptr;
    if (fx_rule() != g_fxp_unhook_rule)
        return;
    __try {
        if ((fx_rd<std::uint32_t>(kp + 0x18) & 0xFFFFu) == 0)
            *reinterpret_cast<volatile std::uint64_t*>(kp + 0x10) = g_fxp_unhook_ptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Every tick, slow-mo or not: the delayed put-back and the pointer unhook.
void fx_patch_tick(float step)
{
    if (g_fxp_unhook != nullptr && --g_fxp_unhook_ticks <= 0)
        fx_unhook_now();
    if (g_fxp_restore_in >= 0.0f && !g_state.slow) {
        g_fxp_restore_in -= step;
        if (g_fxp_restore_in < 0.0f)
            fx_patch_restore();
    }
}

void fx_patch_shutdown()
{
    fx_patch_restore();
    if (g_fxp_unhook != nullptr) {
        Sleep(30);
        fx_unhook_now();
    }
}

void hand_trail_reset()
{
    bool any = false;
    for (const std::int32_t id : g_fx_id)
        any = any || id != 0;
    if (any) {
        fx_stop_all();
        logf("quicksilver: hand trail stopped");
    }
    g_fxp_tried = false;
    if (g_fxp_rule != nullptr && g_fxp_restore_in < 0.0f)
        g_fxp_restore_in = 2.0f; // its last particles (life <= 1 s) die blue, then the data goes back
    g_fx_state = 0;
    g_fx_retry = 0.0f;
    g_fx_logged = false;
    g_fx_fail_logged = false;
    g_fx_ped = {};
}

void hand_trail_tick(const vise::NativeHandle& ped, float step)
{
    if (!g_cfg_fx || !g_state.slow || !ped.valid())
        return;
    auto& inv = g_state.inv;
    if (g_fx_state == 0) {
        const bool loaded = inv.call<bool>(vise::natives::STREAMING::HAS_NAMED_PTFX_ASSET_LOADED, kFxAsset);
        g_fx_state = loaded ? 1 : 2;
        logf("quicksilver: hand trail - ent_core PTFX asset %s", loaded ? "loaded" : "NOT loaded (no trail)");
    }
    if (g_fx_state != 1)
        return;
    if (!g_fxp_tried) { // colour + smoke keyframes, before the emitters start
        g_fxp_tried = true;
        fx_patch_apply();
    } else if (g_fxp_rule != nullptr && (g_fxp_check -= step) <= 0.0f) {
        g_fxp_check = 2.0f;
        if (fx_rule() != g_fxp_rule) { // ent_core was reloaded: drop the old addresses, patch the new data
            g_fxp_rule = nullptr;
            g_fxp_n = 0;
            g_fxp_dist = nullptr;
            g_fxp_unhook = nullptr;
            fx_patch_apply();
        }
    }
    if (g_fx_ped.lo != ped.lo || g_fx_ped.hi != ped.hi) { // a new ped (respawn): move the emitters
        fx_stop_all();
        g_fx_ped = ped;
    }
    bool all = true;
    for (int k = 0; k < kFxLimbs; ++k) {
        if (g_fx_id[k] > 0 && !inv.call<bool>(vise::natives::GRAPHICS::DOES_PARTICLE_FX_LOOPED_EXIST, g_fx_id[k]))
            g_fx_id[k] = 0;
        all = all && g_fx_id[k] > 0;
    }
    if (all)
        return;
    if (g_fx_retry > 0.0f) {
        g_fx_retry -= step;
        return;
    }
    const std::int32_t hash[kFxLimbs]{kBoneLHandHash, kBoneRHandHash, kBoneLFootHash, kBoneRFootHash};
    void* ent = fx_entity(&ped);
    bool failed = ent == nullptr;
    for (int k = 0; k < kFxLimbs && ent != nullptr; ++k) {
        if (g_fx_id[k] > 0)
            continue;
        const auto bone = inv.try_call<std::int32_t>(vise::natives::ENTITY::GET_ENTITY_BONE_INDEX_BY_NAME, ped, hash[k]);
        if (!bone || *bone < 0) {
            failed = true;
            continue;
        }
        const std::int32_t id = fx_start(ent, *bone);
        if (id <= 0) {
            failed = true;
            continue;
        }
        g_fx_id[k] = id;
        ++g_fx_bursts;
        if (g_fx_tint_ok) // sparks only (tint weight beh+0x1BC: spark 1, smoke 0)
            inv.invoke_void(vise::natives::GRAPHICS::SET_PARTICLE_FX_LOOPED_COLOUR, id, g_fx_tint[0], g_fx_tint[1],
                            g_fx_tint[2], false);
    }
    if (failed) {
        g_fx_retry = 1.0f;
        if (!g_fx_fail_logged) {
            g_fx_fail_logged = true;
            logf("quicksilver: hand trail start failed (entity %p, ids %d/%d/%d/%d), retrying every 1 s", ent,
                 g_fx_id[0], g_fx_id[1], g_fx_id[2], g_fx_id[3]);
        }
    }
    if (!g_fx_logged && g_fx_id[0] > 0 && g_fx_id[1] > 0 && g_fx_id[2] > 0 && g_fx_id[3] > 0) {
        g_fx_logged = true;
        logf("quicksilver: hand trail on - sp_ent_electric_spark_trail on both hands and feet (ids %d/%d/%d/%d)",
             g_fx_id[0], g_fx_id[1], g_fx_id[2], g_fx_id[3]);
    }
}

// 6.13 touch -> ragdoll (see the globals note). Plain data only in the __try helpers.
using UnpackPosFn = void(__fastcall*)(const void* packed, float* out);
using EntityToHandleFn = void(__fastcall*)(void* ent, vise::NativeHandle* out, int mode);

struct KnockCand {
    void* ent;
    float dh; // horizontal distance to Jason
    float dz;
};

bool knock_pos(const std::uint8_t* e, float* out)
{
    alignas(16) std::uint8_t pk[16];
    std::memcpy(pk, e + 0x70, 16);
    reinterpret_cast<UnpackPosFn>(g_state.image_base + kRvaUnpackPos)(pk, out);
    return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
}

int knock_candidates(void* self, KnockCand* out)
{
    __try {
        const std::uintptr_t b = g_state.image_base;
        auto* pool = *reinterpret_cast<std::uint8_t**>(b + kRvaEntityPools + kPedPoolType * 8);
        if (pool == nullptr)
            return 0;
        std::uint8_t* base = *reinterpret_cast<std::uint8_t**>(pool);
        const std::uint32_t stride = *reinterpret_cast<const std::uint32_t*>(pool + 0x08);
        const std::uint32_t cap = *reinterpret_cast<const std::uint32_t*>(pool + 0x0C);
        const auto* slot = *reinterpret_cast<const std::uint32_t* const*>(pool + 0x28);
        const std::uint32_t used = *reinterpret_cast<const std::uint32_t*>(pool + 0x30);
        if (base == nullptr || slot == nullptr || stride < 0xA0 || cap == 0 || cap > 8192 || used == 0)
            return 0;
        alignas(16) float me[4];
        if (!knock_pos(static_cast<const std::uint8_t*>(self), me))
            return 0;
        const std::uint32_t self_id = *reinterpret_cast<const std::uint32_t*>(static_cast<const std::uint8_t*>(self) + 0x9C);
        int n = 0;
        for (std::uint32_t i = 0; i < cap && n < kKnockCandMax; ++i) {
            if ((slot[i] & used) != used)
                continue;
            std::uint8_t* e = base + static_cast<std::uint64_t>(i) * stride;
            const std::uint32_t id = *reinterpret_cast<const std::uint32_t*>(e + 0x9C);
            if (e == self || id == self_id || ((id >> 17) & 0x1Fu) != kPedPoolType)
                continue;
            alignas(16) float p[4];
            if (!knock_pos(e, p))
                continue;
            const float dx = p[0] - me[0], dy = p[1] - me[1], dz = p[2] - me[2];
            const float dh = std::sqrt(dx * dx + dy * dy);
            if (dh > kKnockNear || std::fabs(dz) > 2.5f)
                continue;
            out[n++] = KnockCand{e, dh, dz};
        }
        return n;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool knock_handle(void* ent, vise::NativeHandle* h)
{
    __try {
        reinterpret_cast<EntityToHandleFn>(g_state.image_base + kRvaEntityToHandle)(ent, h, 2);
        return h->valid();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void knock_tick(const vise::NativeHandle& ped, float step)
{
    for (auto& r : g_knock_recent)
        if (r.ent != nullptr && (r.left -= step) <= 0.0f)
            r.ent = nullptr;
    if (g_state.image_base == 0)
        return;
    void* self = fx_entity(&ped);
    if (self == nullptr)
        return;
    KnockCand cand[kKnockCandMax];
    const int n = knock_candidates(self, cand);
    auto& inv = g_state.inv;
    for (int i = 0; i < n; ++i) {
        bool recent = false;
        for (const auto& r : g_knock_recent)
            recent = recent || r.ent == cand[i].ent;
        if (recent)
            continue;
        vise::NativeHandle h{};
        if (!knock_handle(cand[i].ent, &h) || (h.lo == ped.lo && h.hi == ped.hi)) // never Jason himself
            continue;
        if (!inv.call<bool>(vise::natives::ENTITY::IS_ENTITY_A_PED, h) || inv.call<bool>(vise::natives::PED::IS_PED_RAGDOLL, h))
            continue;
        const bool body = cand[i].dh <= kKnockBody && std::fabs(cand[i].dz) < 1.0f;
        if (!body && !inv.call<bool>(vise::natives::ENTITY::IS_ENTITY_TOUCHING_ENTITY, ped, h))
            continue;
        inv.invoke_void(vise::natives::PED::SET_PED_CAN_RAGDOLL, h, true);
        inv.invoke_void(vise::natives::PED::CLEAR_RAGDOLL_BLOCKING_FLAGS, h, static_cast<int>(kRagdollBlockMask));
        g_knock_req[0] = static_cast<std::int32_t>(kRagdollRelax);
        g_knock_req[1] = kKnockMinMs;
        g_knock_req[2] = kKnockMaxMs;
        const bool ok = inv.call<bool>(vise::natives::PED::_REQUEST_RAGDOLL_FOR_PED, h, static_cast<void*>(g_knock_req));
        if (ok)
            ++g_knock_n;
        else
            ++g_knock_refused;
        for (auto& r : g_knock_recent)
            if (r.ent == nullptr) {
                r = KnockRecent{cand[i].ent, 1.0f};
                break;
            }
        if (g_knock_logged < 12) {
            ++g_knock_logged;
            logf("quicksilver: touch ragdoll - ped %p %s (%s, %.2f m), %s", cand[i].ent, body ? "body contact" : "touching",
                 body ? "centre distance" : "bounds overlap", static_cast<double>(cand[i].dh),
                 ok ? "limp" : "REFUSED by the game");
        }
    }
}

// 6.14 smash-through (see the globals note).
bool smash_recent(const vise::NativeHandle& h)
{
    for (const auto& r : g_smash_recent)
        if (r.left > 0.0f && r.lo == h.lo && r.hi == h.hi)
            return true;
    return false;
}

void smash_object(const vise::NativeHandle& ped, const vise::NativeHandle& h, const vise::Vec3& vel,
                  const vise::Vec3& at)
{
    auto& inv = g_state.inv;
    inv.invoke_void(vise::natives::ENTITY::FREEZE_ENTITY_POSITION, h, false);
    inv.invoke_void(vise::natives::ENTITY::SET_ENTITY_DYNAMIC, h, true);
    inv.invoke_void(vise::natives::OBJECT::BREAK_ALL_OBJECT_FRAGMENT_BONES, h);
    inv.invoke_void(vise::natives::PHYSICS::ACTIVATE_PHYSICS, h);
    inv.invoke_void(vise::natives::ENTITY::SET_ENTITY_VELOCITY, h, vel);
    ++g_smash_n;
    SmashRecent* slot = &g_smash_recent[0];
    for (auto& r : g_smash_recent)
        if (r.left < slot->left)
            slot = &r;
    *slot = SmashRecent{h.lo, h.hi, 1.0f};
    if (g_smash_logged < 16) {
        ++g_smash_logged;
        const auto model = inv.call<std::uint64_t>(vise::natives::ENTITY::GET_ENTITY_MODEL, h);
        logf("quicksilver: smash - object %llX:%llX model %llX at %.1f %.1f %.1f, launched at %.1f m/s",
             static_cast<unsigned long long>(h.hi), static_cast<unsigned long long>(h.lo),
             static_cast<unsigned long long>(model), static_cast<double>(at.x), static_cast<double>(at.y),
             static_cast<double>(at.z),
             static_cast<double>(std::sqrt(vel.x * vel.x + vel.y * vel.y + vel.z * vel.z)));
    }
    (void)ped;
}

void smash_tick(const vise::NativeHandle& ped, float step)
{
    for (auto& r : g_smash_recent)
        if (r.left > 0.0f)
            r.left -= step;
    auto& inv = g_state.inv;
    const auto pos = inv.call<vise::Vec3>(vise::natives::ENTITY::GET_ENTITY_COORDS, ped, true);
    const auto vel = inv.call<vise::Vec3>(vise::natives::ENTITY::GET_ENTITY_VELOCITY, ped);
    if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z) || !std::isfinite(vel.x) ||
        !std::isfinite(vel.y) || !std::isfinite(vel.z))
        return;
    const float sh = std::sqrt(vel.x * vel.x + vel.y * vel.y);
    if (sh < kSmashMinSpeed)
        return;
    const float fx = vel.x / sh, fy = vel.y / sh; // along his path
    const float rx = fy, ry = -fx;                // across it
    const float ahead = sh * step * kSmashSteps;
    const float reach = kSmashStart + (ahead > kSmashMinReach ? ahead : kSmashMinReach);
    const vise::game::World w(inv);
    for (int row = 0; row < kSmashRows; ++row)
        for (int col = 0; col < kSmashCols; ++col) {
            const float ox = pos.x + rx * kSmashSide[col], oy = pos.y + ry * kSmashSide[col];
            const float z = pos.z + kSmashZ[row];
            const vise::Vec3 to{ox + fx * reach, oy + fy * reach, z};
            vise::Vec3 from{ox + fx * kSmashStart, oy + fy * kSmashStart, z};
            vise::NativeHandle ignore = ped;
            for (int pass = 0; pass < kSmashPass; ++pass) {
                const auto r = w.raycast(from, to, -1, ignore, 4);
                if (!r.has_value() || !r->hit || !r->entity.valid())
                    break;
                const vise::NativeHandle h = r->entity;
                if ((h.lo == ped.lo && h.hi == ped.hi) ||
                    !inv.call<bool>(vise::natives::ENTITY::IS_ENTITY_AN_OBJECT, h) ||
                    inv.call<bool>(vise::natives::ENTITY::IS_ENTITY_ATTACHED, h))
                    break;
                if (!smash_recent(h))
                    smash_object(ped, h, vel, r->coords);
                // on past it, ignoring it
                const float left = (to.x - r->coords.x) * fx + (to.y - r->coords.y) * fy;
                if (!(left > 0.05f))
                    break;
                from = vise::Vec3{r->coords.x + fx * 0.05f, r->coords.y + fy * 0.05f, z};
                ignore = h;
            }
        }
}

// 6.17 melee launch (see the globals note).
bool hit_pos(void* e, float* out)
{
    __try {
        return knock_pos(static_cast<const std::uint8_t*>(e), out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// strike velocity: the limb's fastest sample in the last kHitPeakWin, real m/s -> world units
bool strike_velocity(int limb, vise::Vec3& lv, vise::Vec3& wv, float& m2best)
{
    const LimbTrack& l = g_limb[limb];
    int best = -1;
    m2best = -1.0f;
    for (int s = 0; s < 4; ++s) {
        if (l.age[s] > kHitPeakWin)
            continue;
        const float m2 = l.v[s].x * l.v[s].x + l.v[s].y * l.v[s].y + l.v[s].z * l.v[s].z;
        if (m2 > m2best) {
            m2best = m2;
            best = s;
        }
    }
    if (best < 0 || !std::isfinite(m2best))
        return false;
    lv = l.v[best];
    wv = vise::Vec3{lv.x / kSlowScale, lv.y / kSlowScale, lv.z / kSlowScale};
    return true;
}

HitLaunch* hit_slot()
{
    for (auto& hl : g_hit)
        if (!hl.on)
            return &hl;
    return nullptr;
}

const char* const kLimbName[kHitLimbs]{"left hand", "right hand", "left foot", "right foot"};

// 6.18: vehicles and objects on a limb's path this tick, during a melee action
void melee_props(const vise::NativeHandle& ped, const vise::Vec3* a, const vise::Vec3* b, const bool* seg)
{
    auto& inv = g_state.inv;
    const vise::game::World w(inv);
    for (int k = 0; k < kHitLimbs; ++k) {
        if (!seg[k])
            continue;
        const float dx = b[k].x - a[k].x, dy = b[k].y - a[k].y, dz = b[k].z - a[k].z;
        const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (!(len > 0.005f) || !std::isfinite(len))
            continue;
        const vise::Vec3 to{b[k].x + dx / len * kHitReach, b[k].y + dy / len * kHitReach, b[k].z + dz / len * kHitReach};
        const auto r = w.raycast(a[k], to, -1, ped, 4);
        if (!r.has_value() || !r->hit || !r->entity.valid())
            continue;
        const vise::NativeHandle h = r->entity;
        if (h.lo == ped.lo && h.hi == ped.hi)
            continue;
        bool recent = false;
        for (const auto& e : g_hit_recent)
            recent = recent || (e.left > 0.0f && e.lo == h.lo && e.hi == h.hi);
        if (recent)
            continue;
        int kind = 0;
        if (inv.call<bool>(vise::natives::ENTITY::IS_ENTITY_A_VEHICLE, h))
            kind = 1;
        else if (inv.call<bool>(vise::natives::ENTITY::IS_ENTITY_AN_OBJECT, h) &&
                 !inv.call<bool>(vise::natives::ENTITY::IS_ENTITY_ATTACHED, h))
            kind = 2;
        if (kind == 0)
            continue; // peds: the body test in melee_tick; map: nothing to launch
        vise::Vec3 lv{}, wv{};
        float m2 = 0.0f;
        if (!strike_velocity(k, lv, wv, m2))
            continue;
        if (kind == 2) {
            inv.invoke_void(vise::natives::ENTITY::FREEZE_ENTITY_POSITION, h, false);
            inv.invoke_void(vise::natives::ENTITY::SET_ENTITY_DYNAMIC, h, true);
            inv.invoke_void(vise::natives::OBJECT::BREAK_ALL_OBJECT_FRAGMENT_BONES, h);
            inv.invoke_void(vise::natives::PHYSICS::ACTIVATE_PHYSICS, h);
            SmashRecent* old = &g_smash_recent[0]; // 6.14's sweep keeps off it
            for (auto& e : g_smash_recent)
                if (e.left < old->left)
                    old = &e;
            *old = SmashRecent{h.lo, h.hi, 1.0f};
            ++g_hit_obj;
        } else {
            ++g_hit_veh;
        }
        inv.invoke_void(vise::natives::ENTITY::SET_ENTITY_VELOCITY, h, wv);
        SmashRecent* old = &g_hit_recent[0];
        for (auto& e : g_hit_recent)
            if (e.left < old->left)
                old = &e;
        *old = SmashRecent{h.lo, h.hi, kHitRepeat};
        int log = -1;
        if (g_hit_logged < 12) {
            log = ++g_hit_logged;
            const float ls = std::sqrt(m2);
            const auto model = inv.call<std::uint64_t>(vise::natives::ENTITY::GET_ENTITY_MODEL, h);
            logf("quicksilver: melee launch #%d - %s hit %s %llX (model %llX) at %.1f m/s real -> %.0f m/s world "
                 "(dir %.2f %.2f %.2f)",
                 log, kLimbName[k], kind == 1 ? "vehicle" : "object", static_cast<unsigned long long>(h.lo),
                 static_cast<unsigned long long>(model), static_cast<double>(ls), static_cast<double>(ls / kSlowScale),
                 ls > 0.0f ? static_cast<double>(lv.x / ls) : 0.0, ls > 0.0f ? static_cast<double>(lv.y / ls) : 0.0,
                 ls > 0.0f ? static_cast<double>(lv.z / ls) : 0.0);
        }
        if (HitLaunch* slot = hit_slot(); slot != nullptr && log >= 0)
            *slot = HitLaunch{true, kind, nullptr, h, wv, 0.0f, 1, log};
    }
}

void melee_tick(const vise::NativeHandle& ped, float step)
{
    auto& inv = g_state.inv;
    if (g_state.image_base == 0 || !(step > 0.0f))
        return;
    if (ped.lo != g_limb_ped_lo || ped.hi != g_limb_ped_hi) {
        g_limb_ped_lo = ped.lo;
        g_limb_ped_hi = ped.hi;
        for (auto& b : g_limb_bone)
            b = -1;
        for (auto& l : g_limb)
            l.have = false;
    }
    if (g_state.time - g_limb_t > 0.3) // first tick of this slow-mo: no previous positions
        for (auto& l : g_limb)
            l.have = false;
    g_limb_t = g_state.time;

    // limbs: this tick's path a -> b and recent velocities
    const std::int32_t hash[kHitLimbs]{kBoneLHandHash, kBoneRHandHash, kBoneLFootHash, kBoneRFootHash};
    vise::Vec3 a[kHitLimbs]{}, b[kHitLimbs]{};
    bool seg[kHitLimbs]{};
    for (int k = 0; k < kHitLimbs; ++k) {
        if (g_limb_bone[k] < 0) {
            const auto bone = inv.try_call<std::int32_t>(vise::natives::ENTITY::GET_ENTITY_BONE_INDEX_BY_NAME, ped, hash[k]);
            if (!bone || *bone < 0)
                continue;
            g_limb_bone[k] = *bone;
        }
        const auto p = inv.call<vise::Vec3>(vise::natives::ENTITY::GET_WORLD_POSITION_OF_ENTITY_BONE, ped, g_limb_bone[k]);
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) || (p.x == 0.0f && p.y == 0.0f)) {
            g_limb[k].have = false;
            continue;
        }
        LimbTrack& l = g_limb[k];
        for (float& t : l.age)
            t += step;
        if (l.have) {
            for (int i = 3; i > 0; --i) {
                l.v[i] = l.v[i - 1];
                l.age[i] = l.age[i - 1];
            }
            l.v[0] = vise::Vec3{(p.x - l.p.x) / step, (p.y - l.p.y) / step, (p.z - l.p.z) / step};
            l.age[0] = 0.0f;
            a[k] = l.p;
            b[k] = p;
            seg[k] = true;
        } else {
            for (float& t : l.age)
                t = 1e9f;
        }
        l.p = p;
        l.have = true;
    }

    // victims waiting for their ragdoll: launch on its first ticks
    for (auto& r : g_hit_recent)
        if (r.left > 0.0f)
            r.left -= step;
    for (auto& hl : g_hit) {
        if (!hl.on)
            continue;
        if (hl.kind != 0) { // vehicle / object: velocity set at the hit, read back once
            if (hl.log >= 0) {
                const auto rv = inv.call<vise::Vec3>(vise::natives::ENTITY::GET_ENTITY_VELOCITY, hl.h);
                logf("quicksilver: melee launch #%d - velocity a tick after setting it %.1f m/s (set %.1f)", hl.log,
                     static_cast<double>(std::sqrt(rv.x * rv.x + rv.y * rv.y + rv.z * rv.z)),
                     static_cast<double>(std::sqrt(hl.v.x * hl.v.x + hl.v.y * hl.v.y + hl.v.z * hl.v.z)));
            }
            hl.on = false;
            continue;
        }
        if (!inv.call<bool>(vise::natives::PED::IS_PED_RAGDOLL, hl.h)) {
            if (hl.applied > 0 || (hl.left -= step) <= 0.0f) {
                if (hl.applied == 0)
                    ++g_hit_lost;
                hl.on = false;
            }
            continue;
        }
        if (hl.applied == 1 && hl.log >= 0) {
            const auto rv = inv.call<vise::Vec3>(vise::natives::ENTITY::GET_ENTITY_VELOCITY, hl.h);
            logf("quicksilver: melee launch #%d - velocity a tick after setting it %.1f m/s (set %.1f)", hl.log,
                 static_cast<double>(std::sqrt(rv.x * rv.x + rv.y * rv.y + rv.z * rv.z)),
                 static_cast<double>(std::sqrt(hl.v.x * hl.v.x + hl.v.y * hl.v.y + hl.v.z * hl.v.z)));
        }
        inv.invoke_void(vise::natives::ENTITY::SET_ENTITY_VELOCITY, hl.h, hl.v);
        if (++hl.applied >= kHitApply)
            hl.on = false;
    }

    void* self = fx_entity(&ped);
    if (self == nullptr)
        return;
    const bool melee = inv.call<bool>(vise::natives::PED::IS_PED_PERFORMING_MELEE_ACTION, ped, -1, 0);
    if (melee && g_cfg_melee_cars)
        melee_props(ped, a, b, seg);
    if (g_cfg_melee_peds) {
    KnockCand cand[kKnockCandMax];
    const int n = knock_candidates(self, cand);
    for (int i = 0; i < n; ++i) {
        bool pending = false;
        for (const auto& hl : g_hit)
            pending = pending || (hl.on && hl.kind == 0 && hl.ent == cand[i].ent);
        if (pending)
            continue;
        alignas(16) float c[4];
        if (!hit_pos(cand[i].ent, c))
            continue;
        int limb = -1;
        for (int k = 0; k < kHitLimbs && limb < 0; ++k) {
            if (!seg[k])
                continue;
            // the point of this tick's limb path closest to the victim's centre line
            const float dx = b[k].x - a[k].x, dy = b[k].y - a[k].y;
            const float dd = dx * dx + dy * dy;
            float t = dd > 1e-8f ? ((c[0] - a[k].x) * dx + (c[1] - a[k].y) * dy) / dd : 1.0f;
            t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
            const float qx = a[k].x + dx * t, qy = a[k].y + dy * t, qz = a[k].z + (b[k].z - a[k].z) * t;
            const float hx = qx - c[0], hy = qy - c[1];
            if (hx * hx + hy * hy <= kHitRadius * kHitRadius && qz >= c[2] - kHitBelow && qz <= c[2] + kHitAbove)
                limb = k;
        }
        if (limb < 0)
            continue;
        if (!melee) {
            ++g_hit_free;
            continue;
        }
        vise::NativeHandle h{};
        if (!knock_handle(cand[i].ent, &h) || (h.lo == ped.lo && h.hi == ped.hi))
            continue;
        if (!inv.call<bool>(vise::natives::ENTITY::IS_ENTITY_A_PED, h))
            continue;
        vise::Vec3 lv{}, wv{};
        float best2 = 0.0f;
        if (!strike_velocity(limb, lv, wv, best2))
            continue;
        HitLaunch* slot = hit_slot();
        if (slot == nullptr)
            break;
        inv.invoke_void(vise::natives::PED::SET_PED_CAN_RAGDOLL, h, true);
        inv.invoke_void(vise::natives::PED::CLEAR_RAGDOLL_BLOCKING_FLAGS, h, static_cast<int>(kRagdollBlockMask));
        bool asked = true;
        if (!inv.call<bool>(vise::natives::PED::IS_PED_RAGDOLL, h)) {
            g_knock_req[0] = static_cast<std::int32_t>(kRagdollRelax);
            g_knock_req[1] = kKnockMinMs;
            g_knock_req[2] = kKnockMaxMs;
            asked = inv.call<bool>(vise::natives::PED::_REQUEST_RAGDOLL_FOR_PED, h, static_cast<void*>(g_knock_req));
        }
        // 6.13's touch test must not ask again meanwhile
        bool marked = false;
        for (auto& r : g_knock_recent)
            if (r.ent == cand[i].ent) {
                r.left = 1.0f;
                marked = true;
            }
        for (auto& r : g_knock_recent)
            if (!marked && r.ent == nullptr) {
                r = KnockRecent{cand[i].ent, 1.0f};
                marked = true;
            }
        *slot = HitLaunch{true, 0, cand[i].ent, h, wv, kHitWait, 0, -1};
        ++g_hit_n;
        if (g_hit_logged < 12) {
            slot->log = ++g_hit_logged;
            const float ls = std::sqrt(best2);
            logf("quicksilver: melee launch #%d - %s hit ped %p at %.1f m/s real -> %.0f m/s world (dir %.2f %.2f %.2f), "
                 "ragdoll %s",
                 slot->log, kLimbName[limb], cand[i].ent, static_cast<double>(ls), static_cast<double>(ls / kSlowScale),
                 ls > 0.0f ? static_cast<double>(lv.x / ls) : 0.0, ls > 0.0f ? static_cast<double>(lv.y / ls) : 0.0,
                 ls > 0.0f ? static_cast<double>(lv.z / ls) : 0.0, asked ? "requested" : "REFUSED by the game");
        }
    }
    }
}

// bin\quicksilver.ini, section [quicksilver]: ExtremeMass, MassMultiplier, ElectricTrail, ShowHud, Knockback,
// PunchKickCars, PunchKickPeds, Logging, ActivateKey, SpeedUpKey, SpeedDownKey, SpeedResetKey, ActivateButton,
// ActivateTapButton, SpeedUpButton, SpeedDownButton, SpeedResetButton.
bool read_bool(const char* path, const char* key, bool def)
{
    char buf[64]{};
    GetPrivateProfileStringA("quicksilver", key, def ? "true" : "false", buf, sizeof(buf), path);
    char* semi = std::strchr(buf, ';');
    if (semi)
        *semi = 0;
    char* s = buf;
    while (*s == ' ' || *s == '\t')
        ++s;
    char* e = s + std::strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        --e;
    *e = 0;
    if (*s == 0)
        return def;
    return _stricmp(s, "true") == 0 || _stricmp(s, "yes") == 0 || _stricmp(s, "on") == 0 || std::strcmp(s, "1") == 0;
}

int read_int(const char* path, const char* key, int def)
{
    char buf[64]{};
    char defbuf[16]{};
    std::snprintf(defbuf, sizeof(defbuf), "%d", def);
    GetPrivateProfileStringA("quicksilver", key, defbuf, buf, sizeof(buf), path);
    char* semi = std::strchr(buf, ';');
    if (semi)
        *semi = 0;
    char* s = buf;
    while (*s == ' ' || *s == '\t')
        ++s;
    char* e = s + std::strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        --e;
    *e = 0;
    return *s ? std::atoi(s) : def;
}

int key_from_name(const char* s)
{
    if (s[0] != 0 && s[1] == 0) {
        const SHORT vk = VkKeyScanA(s[0]);
        if (vk != -1)
            return vk & 0xFF;
    }
    static const struct {
        const char* name;
        int vk;
    } kNames[] = {
        {"SPACE", VK_SPACE}, {"ENTER", VK_RETURN}, {"RETURN", VK_RETURN}, {"ESC", VK_ESCAPE},
        {"ESCAPE", VK_ESCAPE}, {"TAB", VK_TAB}, {"BACKSPACE", VK_BACK}, {"INSERT", VK_INSERT},
        {"DELETE", VK_DELETE}, {"DEL", VK_DELETE}, {"HOME", VK_HOME}, {"END", VK_END},
        {"PAGEUP", VK_PRIOR}, {"PGUP", VK_PRIOR}, {"PAGEDOWN", VK_NEXT}, {"PGDN", VK_NEXT},
        {"UP", VK_UP}, {"DOWN", VK_DOWN}, {"LEFT", VK_LEFT}, {"RIGHT", VK_RIGHT},
        {"SHIFT", VK_SHIFT}, {"CTRL", VK_CONTROL}, {"CONTROL", VK_CONTROL}, {"ALT", VK_MENU},
        {"CAPSLOCK", VK_CAPITAL}, {"NUMLOCK", VK_NUMLOCK}, {"SCROLLLOCK", VK_SCROLL},
        {"PAUSE", VK_PAUSE}, {"PRINTSCREEN", VK_SNAPSHOT}, {"PRTSC", VK_SNAPSHOT},
        {"SEMICOLON", VK_OEM_1}, {"EQUAL", VK_OEM_PLUS}, {"EQUALS", VK_OEM_PLUS},
        {"COMMA", VK_OEM_COMMA}, {"MINUS", VK_OEM_MINUS}, {"PERIOD", VK_OEM_PERIOD},
        {"SLASH", VK_OEM_2}, {"BACKSLASH", VK_OEM_5}, {"LBRACKET", VK_OEM_4},
        {"RBRACKET", VK_OEM_6}, {"QUOTE", VK_OEM_7}, {"TILDE", VK_OEM_3},
        {"NUMPLUS", VK_ADD}, {"NUMMINUS", VK_SUBTRACT}, {"NUMMULTIPLY", VK_MULTIPLY},
        {"NUMDIVIDE", VK_DIVIDE}, {"NUMDECIMAL", VK_DECIMAL},
    };
    for (const auto& k : kNames)
        if (_stricmp(s, k.name) == 0)
            return k.vk;
    if ((s[0] == 'F' || s[0] == 'f') && s[1] != 0) {
        char* end = nullptr;
        const long n = std::strtol(s + 1, &end, 10);
        if (end != nullptr && *end == 0 && n >= 1 && n <= 24)
            return VK_F1 + static_cast<int>(n) - 1;
    }
    if (!_strnicmp(s, "NUM", 3)) {
        const char* p = s + 3;
        if (!_strnicmp(p, "PAD", 3))
            p += 3;
        if (p[0] >= '0' && p[0] <= '9' && p[1] == 0)
            return VK_NUMPAD0 + (p[0] - '0');
    }
    return 0;
}

void key_name(int vk, char* out, size_t n)
{
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        std::snprintf(out, n, "%c", vk);
        return;
    }
    const UINT scan = MapVirtualKeyA(static_cast<UINT>(vk), MAPVK_VK_TO_VSC);
    if (scan != 0 && GetKeyNameTextA(static_cast<LONG>(scan) << 16, out, static_cast<int>(n)) > 0)
        return;
    std::snprintf(out, n, "VK 0x%02X", static_cast<unsigned>(vk));
}

int read_key(const char* path, const char* key, const char* def_name, int def_vk)
{
    char buf[64]{};
    GetPrivateProfileStringA("quicksilver", key, def_name, buf, sizeof(buf), path);
    char* semi = std::strchr(buf, ';');
    if (semi)
        *semi = 0;
    char* s = buf;
    while (*s == ' ' || *s == '\t')
        ++s;
    char* e = s + std::strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        --e;
    *e = 0;
    if (*s == 0)
        return def_vk;
    const int vk = key_from_name(s);
    return vk != 0 ? vk : def_vk;
}

WORD pad_button_from_name(const char* s)
{
    static const struct {
        const char* name;
        WORD mask;
    } kNames[] = {
        {"A", kPadA}, {"B", kPadB}, {"X", kPadX}, {"Y", kPadY},
        {"LB", kPadLB}, {"RB", kPadRB}, {"BACK", kPadBack}, {"START", kPadStart},
        {"DPADLEFT", kPadDpadLeft}, {"DPADRIGHT", kPadDpadRight},
        {"DPADUP", kPadDpadUp}, {"DPADDOWN", kPadDpadDown},
        {"LS", kPadLS}, {"RS", kPadRS},
    };
    for (const auto& k : kNames)
        if (_stricmp(s, k.name) == 0)
            return k.mask;
    return 0;
}

const char* pad_button_name(WORD mask)
{
    switch (mask) {
    case kPadA:
        return "A";
    case kPadB:
        return "B";
    case kPadX:
        return "X";
    case kPadY:
        return "Y";
    case kPadLB:
        return "LB";
    case kPadRB:
        return "RB";
    case kPadBack:
        return "Back";
    case kPadStart:
        return "Start";
    case kPadDpadLeft:
        return "DpadLeft";
    case kPadDpadRight:
        return "DpadRight";
    case kPadDpadUp:
        return "DpadUp";
    case kPadDpadDown:
        return "DpadDown";
    case kPadLS:
        return "LS";
    case kPadRS:
        return "RS";
    }
    return "?";
}

WORD read_pad_button(const char* path, const char* key, const char* def_name, WORD def)
{
    char buf[64]{};
    GetPrivateProfileStringA("quicksilver", key, def_name, buf, sizeof(buf), path);
    char* semi = std::strchr(buf, ';');
    if (semi)
        *semi = 0;
    char* s = buf;
    while (*s == ' ' || *s == '\t')
        ++s;
    char* e = s + std::strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        --e;
    *e = 0;
    if (*s == 0)
        return def;
    const WORD mask = pad_button_from_name(s);
    return mask != 0 ? mask : def;
}

bool key_pressed(int vk, bool& prev)
{
    const bool down = key_down(vk);
    const bool pressed = down && !prev;
    prev = down;
    return pressed;
}

void read_config()
{
    char path[MAX_PATH]{};
    GetModuleFileNameA(reinterpret_cast<HMODULE>(&__ImageBase), path, MAX_PATH);
    char* slash = std::strrchr(path, '\\');
    if (slash)
        *slash = 0;
    slash = std::strrchr(path, '\\');
    if (slash)
        *slash = 0;
    strncat_s(path, MAX_PATH, "\\quicksilver.ini", _TRUNCATE);
    g_cfg_mass = read_bool(path, "ExtremeMass", true);
    g_cfg_massmul = read_int(path, "MassMultiplier", 1000);
    if (g_cfg_massmul < 1)
        g_cfg_massmul = 1;
    if (g_cfg_massmul > kMassMulMax)
        g_cfg_massmul = kMassMulMax;
    g_cfg_fx = read_bool(path, "ElectricTrail", true);
    g_cfg_hud = read_bool(path, "ShowHud", true);
    g_cfg_knock = read_bool(path, "Knockback", true);
    g_cfg_melee_cars = read_bool(path, "PunchKickCars", true);
    g_cfg_melee_peds = read_bool(path, "PunchKickPeds", true);
    g_cfg_log = read_bool(path, "Logging", false);
    g_cfg_key_activate = read_key(path, "ActivateKey", "E", 'E');
    g_cfg_key_speed_up = read_key(path, "SpeedUpKey", "T", 'T');
    g_cfg_key_speed_down = read_key(path, "SpeedDownKey", "G", 'G');
    g_cfg_key_reset = read_key(path, "SpeedResetKey", "Y", 'Y');
    g_cfg_pad_activate = read_pad_button(path, "ActivateButton", "A", kPadA);
    g_cfg_pad_activate_tap = read_pad_button(path, "ActivateTapButton", "DpadLeft", kPadDpadLeft);
    g_cfg_pad_speed_up = read_pad_button(path, "SpeedUpButton", "DpadRight", kPadDpadRight);
    g_cfg_pad_speed_down = read_pad_button(path, "SpeedDownButton", "DpadLeft", kPadDpadLeft);
    g_cfg_pad_speed_reset = read_pad_button(path, "SpeedResetButton", "DpadDown", kPadDpadDown);
    char k_activate[32]{}, k_up[32]{}, k_down[32]{}, k_reset[32]{};
    key_name(g_cfg_key_activate, k_activate, sizeof(k_activate));
    key_name(g_cfg_key_speed_up, k_up, sizeof(k_up));
    key_name(g_cfg_key_speed_down, k_down, sizeof(k_down));
    key_name(g_cfg_key_reset, k_reset, sizeof(k_reset));
    logf("quicksilver: config ExtremeMass %d MassMultiplier %d ElectricTrail %d ShowHud %d Knockback %d "
         "PunchKickCars %d PunchKickPeds %d Logging %d ActivateKey %s SpeedUpKey %s SpeedDownKey %s "
         "SpeedResetKey %s ActivateButton %s ActivateTapButton %s SpeedUpButton %s SpeedDownButton %s "
         "SpeedResetButton %s",
         g_cfg_mass ? 1 : 0, g_cfg_massmul, g_cfg_fx ? 1 : 0, g_cfg_hud ? 1 : 0, g_cfg_knock ? 1 : 0,
         g_cfg_melee_cars ? 1 : 0, g_cfg_melee_peds ? 1 : 0, g_cfg_log ? 1 : 0, k_activate, k_up, k_down,
         k_reset, pad_button_name(g_cfg_pad_activate), pad_button_name(g_cfg_pad_activate_tap),
         pad_button_name(g_cfg_pad_speed_up), pad_button_name(g_cfg_pad_speed_down),
         pad_button_name(g_cfg_pad_speed_reset));
}

// ------------------------------------------------------------- tick

void update_flags(vise::NativeHandle ped)
{
    auto& inv = g_state.inv;
    const bool jump = inv.call<bool>(vise::natives::PED::IS_PED_JUMPING, ped);
    const bool fall = inv.call<bool>(vise::natives::PED::IS_PED_FALLING, ped);
    const bool in_air = inv.call<bool>(vise::natives::ENTITY::IS_ENTITY_IN_AIR, ped);
    const bool chute = inv.call<bool>(vise::natives::PED::IS_PED_IN_PARACHUTE_FREE_FALL, ped);
    g_state.air = jump || fall || in_air || chute;
    const bool rag = inv.call<bool>(vise::natives::PED::IS_PED_RAGDOLL, ped);
    const bool veh = inv.call<bool>(vise::natives::PED::IS_PED_IN_ANY_VEHICLE, ped, false);
    g_state.phys_blocked = rag || veh;
}

struct FootSrc {
    int kind; // 0 = bone index by name, 1 = bone id via GET_PED_BONE_COORDS
    const char* l;
    const char* r;
    std::int32_t lid, rid;
};
constexpr FootSrc kFootSrc[] = {
    {0, "SKEL_L_Foot", "SKEL_R_Foot", 0, 0},
    {0, "skel_l_foot", "skel_r_foot", 0, 0},
    {1, nullptr, nullptr, 45454, 33646}, // RDR2 skeleton ids
    {1, nullptr, nullptr, 14201, 52301}, // GTA V skeleton ids
};
int g_foot_src = -1;   // index into kFootSrc once one works, -2 = none works
int g_foot_tries = 0;

bool foot_read(vise::NativeHandle ped, int k, vise::Vec3& l, vise::Vec3& r)
{
    auto& inv = g_state.inv;
    const FootSrc& f = kFootSrc[k];
    if (f.kind == 0) {
        const std::int32_t li = inv.call<std::int32_t>(vise::natives::ENTITY::GET_ENTITY_BONE_INDEX_BY_NAME, ped, f.l);
        const std::int32_t ri = inv.call<std::int32_t>(vise::natives::ENTITY::GET_ENTITY_BONE_INDEX_BY_NAME, ped, f.r);
        if (li < 0 || ri < 0 || li == ri)
            return false;
        l = inv.call<vise::Vec3>(vise::natives::ENTITY::GET_WORLD_POSITION_OF_ENTITY_BONE, ped, li);
        r = inv.call<vise::Vec3>(vise::natives::ENTITY::GET_WORLD_POSITION_OF_ENTITY_BONE, ped, ri);
    } else {
        l = inv.call<vise::Vec3>(vise::natives::PED::GET_PED_BONE_COORDS, ped, f.lid, 0.0f, 0.0f, 0.0f);
        r = inv.call<vise::Vec3>(vise::natives::PED::GET_PED_BONE_COORDS, ped, f.rid, 0.0f, 0.0f, 0.0f);
    }
    const float d = std::fabs(l.x - r.x) + std::fabs(l.y - r.y) + std::fabs(l.z - r.z);
    return std::isfinite(d) && d > 0.02f && d < 3.0f;
}

struct RawPadState {
    DWORD packet;
    WORD buttons;
    BYTE lt, rt;
    SHORT lx, ly, rx, ry;
};
using PadGetStateFn = DWORD(WINAPI*)(DWORD, RawPadState*);

PadGetStateFn g_pad_get = nullptr;
bool g_pad_tried = false;
DWORD g_pad_slot = 4; // 4 = none found yet
ULONGLONG g_pad_scan = 0;
bool g_pad_activate_prev = false;
bool g_pad_up_prev = false;
bool g_pad_lower_prev = false;
bool g_pad_reset_prev = false;

// 5.5: his factor changed (D-pad in slow-mo). The stubs read the factor from the shared slots; these are the
// slots written once at install, the rest (factor, phys_factor, jdt / jinv, his ms scale) follow g_factor
// every tick / frame.
void apply_speed_mul()
{
    g_factor = g_speed_mul / kSlowScale;
    g_anim_mul = 1.0f + (g_speed_mul - kSpeedMin) / kSpeedStep * kAnimStep;
    g_anim_factor = g_anim_mul / kSlowScale;
    SharedSlots* const s = g_shared;
    if (s == nullptr)
        return;
    s->factor = g_anim_factor;
    s->motion_inv = 1.0f / g_factor;
    s->motion_factor = g_factor;
    s->contact_inv = 1.0f / g_factor;
    s->contact_mul4[0] = g_factor;
    s->contact_mul4[1] = g_factor;
    s->contact_mul4[2] = g_factor;
    const float rot = g_cfg_rot >= 0 ? static_cast<float>(g_cfg_rot) : (g_motion_patch.active ? g_factor : 1.0f);
    for (float& m : s->rot_mul4)
        m = rot / g_factor;
    if (s->grp_mul != 1.0f) // group=2: his group job's dt x factor
        s->grp_mul = g_factor;
}

bool pad_buttons(WORD& out)
{
    out = 0;
    if (!g_pad_tried) {
        g_pad_tried = true;
        static const wchar_t* kDlls[] = {L"xinput1_4.dll", L"xinput9_1_0.dll", L"xinput1_3.dll"};
        for (const wchar_t* dll : kDlls) {
            HMODULE m = GetModuleHandleW(dll);
            if (m == nullptr)
                m = LoadLibraryW(dll);
            if (m == nullptr)
                continue;
            g_pad_get = reinterpret_cast<PadGetStateFn>(GetProcAddress(m, "vise_xinput_get_raw_state"));
            const bool raw = g_pad_get != nullptr;
            if (g_pad_get == nullptr)
                g_pad_get = reinterpret_cast<PadGetStateFn>(GetProcAddress(m, "XInputGetState"));
            if (g_pad_get != nullptr) {
                char name[64]{};
                WideCharToMultiByte(CP_UTF8, 0, dll, -1, name, sizeof(name), nullptr, nullptr);
                logf("quicksilver: chord A + D-pad Left via %s (%s)", name, raw ? "raw" : "XInputGetState");
                break;
            }
        }

    }
    if (g_pad_get == nullptr)
        return false;
    RawPadState st{};
    if (g_pad_slot < 4) {
        if (g_pad_get(g_pad_slot, &st) == ERROR_SUCCESS) {
            out = st.buttons;
            return true;
        }
        g_pad_slot = 4;
    }
    const ULONGLONG now = GetTickCount64();
    if (now - g_pad_scan < 500)
        return true; // no pad connected: nothing pressed
    g_pad_scan = now;
    for (DWORD slot = 0; slot < 4; ++slot) {
        if (g_pad_get(slot, &st) == ERROR_SUCCESS) {
            g_pad_slot = slot;
            out = st.buttons;
            return true;
        }
    }
    return true;
}

// 5.8 ground stick, tick side (hook side: qs_phys_hook). Shape test straight down
// (him ignored) under him and where this step ends; published for the next contact step.
constexpr double kStickJumpHold = 0.6; // s after X before sticking again
constexpr float kStickHigh = 2.0f;     // m above standing height: not stuck (falling); 6.15: was 1
constexpr float kStickStep = 0.6f;     // ground ahead may differ by the step + this (stairs, kerbs)

bool ground_below(const vise::NativeHandle& ped, float x, float y, float ztop, float zbot, vise::Vec3& hit,
                  vise::Vec3& n)
{
    const vise::game::World w(g_state.inv);
    if (g_ray_mode == 0) {
        const auto r = w.raycast(vise::Vec3{x, y, ztop}, vise::Vec3{x, y, zbot}, -1, ped, 4);
        if (r.has_value()) {
            g_ray_fail = 0;
            if (!r->hit)
                return false;
            hit = r->coords;
            n = r->normal;
            return std::isfinite(hit.z) && hit.z <= ztop + 0.01f && hit.z >= zbot - 0.01f;
        }
        if (++g_ray_fail < 5)
            return false;
        g_ray_mode = 1;
        logf("quicksilver: ground stick: shape test gives no result, using the ground z native");
    }
    vise::Vec3 nn{0.0f, 0.0f, 1.0f};
    const auto z = w.get_ground_z(vise::Vec3{x, y, ztop}, &nn);
    if (!z.has_value() || !std::isfinite(*z) || *z < zbot || *z > ztop)
        return false;
    hit = vise::Vec3{x, y, *z};
    n = nn;
    return true;
}

void stick_tick(const vise::NativeHandle& ped)
{
    auto& inv = g_state.inv;
    if (!g_cfg_stick || !g_state.phys_on || g_state.phys_blocked || g_state.image_base == 0)
        return;
    float gdt = 0.0f;
    rd(g_state.image_base + kGameDtRva, gdt);
    const float step = gdt * g_factor;
    if (!std::isfinite(step) || !(step > 0.0f) || !(g_factor > 1.0f))
        return; // 6.15: every step he takes in slow-mo (was steps longer than 1/15 s only)
    if (g_state.time - g_jump_t < kStickJumpHold || inv.call<bool>(vise::natives::PED::IS_PED_JUMPING, ped) ||
        inv.call<bool>(vise::natives::PED::IS_PED_CLIMBING, ped) ||
        inv.call<bool>(vise::natives::PED::IS_PED_VAULTING, ped) ||
        inv.call<bool>(vise::natives::PED::_IS_PED_CLIMBING_LADDER, ped) ||
        inv.call<bool>(vise::natives::PED::IS_PED_SWIMMING, ped) ||
        inv.call<bool>(vise::natives::PED::IS_PED_IN_PARACHUTE_FREE_FALL, ped)) {
        ++g_stick_busy;
        return;
    }
    const auto pos = inv.call<vise::Vec3>(vise::natives::ENTITY::GET_ENTITY_COORDS, ped, true);
    const auto vel = inv.call<vise::Vec3>(vise::natives::ENTITY::GET_ENTITY_VELOCITY, ped);
    if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z) || !std::isfinite(vel.x) ||
        !std::isfinite(vel.y))
        return;
    const float stand = g_stand > 0.0f ? g_stand : 1.0f;
    vise::Vec3 g0{}, n0{};
    if (!ground_below(ped, pos.x, pos.y, pos.z + 0.5f, pos.z - stand - kStickHigh - 1.0f, g0, n0)) {
        ++g_stick_nog;
        return;
    }
    const float above = pos.z - g0.z;
    if (!g_state.air && n0.z > 0.9f && above > 0.3f && above < 1.6f)
        g_stand = g_stand > 0.0f ? g_stand + 0.2f * (above - g_stand) : above;
    if (g_stand <= 0.0f) {
        ++g_stick_nog;
        return;
    }
    if (above - g_stand > kStickHigh) {
        ++g_stick_high;
        return;
    }
    const float d = std::sqrt(vel.x * vel.x + vel.y * vel.y) * step;
    const float ax = pos.x + vel.x * step, ay = pos.y + vel.y * step;
    vise::Vec3 g1{}, n1{};
    if (!ground_below(ped, ax, ay, pos.z + d + 1.0f, pos.z - g_stand - d - kStickHigh - 1.0f, g1, n1)) {
        ++g_stick_nog;
        return;
    }
    if (std::fabs(g1.z - g0.z) > d + kStickStep) {
        ++g_stick_ledge;
        return;
    }
    if (!(n1.z >= 0.5f) || !std::isfinite(n1.x) || !std::isfinite(n1.y))
        n1 = vise::Vec3{0.0f, 0.0f, 1.0f};
    g_stick = StickData{pos.x, pos.y, pos.z, g1.x, g1.y, g1.z, n1.x, n1.y, n1.z, g_stand};
    g_stick_valid.store(1, std::memory_order_release);
    ++g_stick_pub;
}
std::atomic<int> g_hud_on{0};
std::atomic<float> g_hud_mul{1.0f};
std::atomic<float> g_hud_mps{0.0f};
std::atomic<int> g_hud_quit{0};
HANDLE g_hud_thread = nullptr;
bool g_hud_have = false;
float g_hud_lx = 0.0f, g_hud_ly = 0.0f, g_hud_lz = 0.0f;
float g_hud_dist = 0.0f;
double g_hud_t = 0.0;
LARGE_INTEGER g_hud_last{};
constexpr double kHudSample = 0.25; // s of real time per speed sample

void hud_tick(const vise::NativeHandle& ped)
{
    g_hud_mul.store(g_speed_mul, std::memory_order_relaxed);
    if (!g_state.slow) {
        g_hud_on.store(0, std::memory_order_relaxed);
        g_hud_have = false;
        g_hud_dist = 0.0f;
        g_hud_t = 0.0;
        g_hud_mps.store(0.0f, std::memory_order_relaxed);
        return;
    }
    g_hud_on.store(1, std::memory_order_relaxed);
    if (!ped.valid()) {
        g_hud_have = false;
        return;
    }
    const auto pos = g_state.inv.call<vise::Vec3>(vise::natives::ENTITY::GET_ENTITY_COORDS, ped, true);
    if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z))
        return;
    LARGE_INTEGER now{}, freq{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    if (g_hud_have && freq.QuadPart > 0) {
        const double dt = static_cast<double>(now.QuadPart - g_hud_last.QuadPart) / static_cast<double>(freq.QuadPart);
        const float dx = pos.x - g_hud_lx, dy = pos.y - g_hud_ly, dz = pos.z - g_hud_lz;
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (std::isfinite(d) && d < 50.0f && dt > 0.0 && dt < 1.0) { // < 50 m: not a teleport
            g_hud_dist += d;
            g_hud_t += dt;
        }
        if (g_hud_t >= kHudSample) {
            // per second of world time: the world runs at kSlowScale of real time
            g_hud_mps.store(static_cast<float>(g_hud_dist / (g_hud_t * kSlowScale)), std::memory_order_relaxed);
            g_hud_dist = 0.0f;
            g_hud_t = 0.0;
        }
    }
    g_hud_lx = pos.x;
    g_hud_ly = pos.y;
    g_hud_lz = pos.z;
    g_hud_last = now;
    g_hud_have = true;
}

struct HudFind {
    DWORD pid;
    HWND self;
    HWND best;
    long long area;
    HWND best_owned;
    long long area_owned;
};

BOOL CALLBACK hud_enum(HWND h, LPARAM lp)
{
    auto* f = reinterpret_cast<HudFind*>(lp);
    if (h == f->self || !IsWindowVisible(h) || IsIconic(h))
        return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != f->pid)
        return TRUE;
    if ((GetWindowLongPtrW(h, GWL_STYLE) & WS_CHILD) != 0)
        return TRUE;
    constexpr LONG_PTR kSkip = WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
    if ((GetWindowLongPtrW(h, GWL_EXSTYLE) & kSkip) != 0) // overlays (vise-menu, ours)
        return TRUE;
    RECT rc{};
    if (!GetClientRect(h, &rc) || rc.right < 320 || rc.bottom < 200)
        return TRUE;
    const long long a = static_cast<long long>(rc.right) * rc.bottom;
    if (GetWindow(h, GW_OWNER) == nullptr) {
        if (a > f->area) {
            f->area = a;
            f->best = h;
        }
    } else if (a > f->area_owned) {
        f->area_owned = a;
        f->best_owned = h;
    }
    return TRUE;
}

HWND hud_find_game(HWND self)
{
    HudFind f{GetCurrentProcessId(), self, nullptr, 0, nullptr, 0};
    EnumWindows(hud_enum, reinterpret_cast<LPARAM>(&f));
    return f.best ? f.best : f.best_owned;
}

bool hud_client_rect(HWND h, RECT& out)
{
    RECT c{};
    if (GetClientRect(h, &c)) {
        POINT tl{c.left, c.top}, br{c.right, c.bottom};
        if (ClientToScreen(h, &tl) && ClientToScreen(h, &br) && br.x > tl.x && br.y > tl.y) {
            out = RECT{tl.x, tl.y, br.x, br.y};
            return true;
        }
    }
    return GetWindowRect(h, &out) && out.right > out.left && out.bottom > out.top;
}

struct HudGdi {
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old_bmp = nullptr;
    std::uint32_t* bits = nullptr;
    int w = 0, h = 0;
    HFONT font = nullptr;
    HGDIOBJ old_font = nullptr;
    int font_px = 0;
    std::uint8_t* mask = nullptr;
};

void hud_free(HudGdi& g)
{
    if (g.dc != nullptr) {
        if (g.old_font != nullptr)
            SelectObject(g.dc, g.old_font);
        if (g.old_bmp != nullptr)
            SelectObject(g.dc, g.old_bmp);
        DeleteDC(g.dc);
    }
    if (g.bmp != nullptr)
        DeleteObject(g.bmp);
    if (g.font != nullptr)
        DeleteObject(g.font);
    if (g.mask != nullptr)
        VirtualFree(g.mask, 0, MEM_RELEASE);
    g = HudGdi{};
}

// text centred in a strip (client width x 2 font heights) whose bottom sits 4% of the client height above
// the client's bottom edge
bool hud_draw(HudGdi& g, HWND hwnd, const RECT& rc, const wchar_t* text, int len)
{
    const int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
    const int px = (std::max)(12, ch / 64);
    if (g.dc == nullptr) {
        g.dc = CreateCompatibleDC(nullptr);
        if (g.dc == nullptr)
            return false;
    }
    if (px != g.font_px || g.font == nullptr) {
        HFONT f = CreateFontW(-px, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                              CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        if (f == nullptr)
            return false;
        HGDIOBJ prev = SelectObject(g.dc, f);
        if (g.old_font == nullptr)
            g.old_font = prev;
        if (g.font != nullptr)
            DeleteObject(g.font);
        g.font = f;
        g.font_px = px;
    }
    const int w = cw, h = px * 2;
    if (w != g.w || h != g.h || g.bmp == nullptr) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h; // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP b = CreateDIBSection(g.dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (b == nullptr || bits == nullptr)
            return false;
        HGDIOBJ prev = SelectObject(g.dc, b);
        if (g.old_bmp == nullptr)
            g.old_bmp = prev;
        if (g.bmp != nullptr)
            DeleteObject(g.bmp);
        if (g.mask != nullptr)
            VirtualFree(g.mask, 0, MEM_RELEASE);
        g.mask = static_cast<std::uint8_t*>(
            VirtualAlloc(nullptr, static_cast<SIZE_T>(w) * h, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (g.mask == nullptr) {
            DeleteObject(b);
            g.bmp = nullptr;
            return false;
        }
        g.bmp = b;
        g.bits = static_cast<std::uint32_t*>(bits);
        g.w = w;
        g.h = h;
    }
    const std::size_t n = static_cast<std::size_t>(w) * h;
    SetBkMode(g.dc, TRANSPARENT);
    SetTextColor(g.dc, RGB(255, 255, 255));
    SIZE ts{};
    GetTextExtentPoint32W(g.dc, text, len, &ts);
    const int x = (w - ts.cx) / 2, y = (h - ts.cy) / 2;
    const int so = (std::max)(1, px / 18); // shadow offset
    std::memset(g.bits, 0, n * 4);
    TextOutW(g.dc, x + so, y + so, text, len);
    GdiFlush();
    for (std::size_t i = 0; i < n; ++i)
        g.mask[i] = static_cast<std::uint8_t>((g.bits[i] >> 8) & 0xFF);
    std::memset(g.bits, 0, n * 4);
    TextOutW(g.dc, x, y, text, len);
    GdiFlush();
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t t = (g.bits[i] >> 8) & 0xFF, o = g.mask[i] * 180 / 255; // shadow at 70%
        const std::uint32_t a = t + o * (255 - t) / 255;
        g.bits[i] = (a << 24) | (t << 16) | (t << 8) | t; // premultiplied white over a black shadow
    }
    POINT dst{rc.left, rc.bottom - h - ch / 25};
    SIZE sz{w, h};
    POINT src{0, 0};
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    return UpdateLayeredWindow(hwnd, nullptr, &dst, &sz, g.dc, &src, 0, &bf, ULW_ALPHA) != FALSE;
}

DWORD WINAPI hud_main(void*)
{
    using DpiFn = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
    if (HMODULE u = GetModuleHandleW(L"user32.dll"))
        if (auto f = reinterpret_cast<DpiFn>(GetProcAddress(u, "SetThreadDpiAwarenessContext")))
            f(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2); // physical pixels, this thread only
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&hud_main), &self);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = self;
    wc.lpszClassName = L"QuicksilverHud";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOPMOST |
                                    WS_EX_TOOLWINDOW,
                                L"QuicksilverHud", L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, self, nullptr);
    if (hwnd == nullptr) {
        logf("quicksilver: HUD window not created (error %lu)", GetLastError());
        UnregisterClassW(L"QuicksilverHud", self);
        return 0;
    }
    HudGdi g{};
    HWND game = nullptr;
    ULONGLONG last_scan = 0, last_top = 0;
    bool shown = false, logged = false, failed = false;
    wchar_t last_text[64]{};
    RECT last_rc{};
    while (g_hud_quit.load(std::memory_order_relaxed) == 0) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        const ULONGLONG now = GetTickCount64();
        if (game == nullptr || !IsWindow(game) || now - last_scan > 500) {
            game = hud_find_game(hwnd);
            last_scan = now;
        }
        bool want = g_hud_on.load(std::memory_order_relaxed) != 0 && game != nullptr;
        if (want) {
            DWORD fg_pid = 0;
            const HWND fg = GetForegroundWindow();
            if (fg != nullptr)
                GetWindowThreadProcessId(fg, &fg_pid);
            want = fg_pid == GetCurrentProcessId() && !IsIconic(game);
        }
        RECT rc{};
        if (want)
            want = hud_client_rect(game, rc);
        if (!want) {
            if (shown) {
                ShowWindow(hwnd, SW_HIDE);
                shown = false;
            }
            continue;
        }
        wchar_t text[64];
        const int len = swprintf_s(text, L"%.1fx  |  %.0f m/s",
                                   static_cast<double>(g_hud_mul.load(std::memory_order_relaxed)),
                                   static_cast<double>(g_hud_mps.load(std::memory_order_relaxed)));
        if (len <= 0)
            continue;
        if (!shown || std::wcscmp(text, last_text) != 0 || std::memcmp(&rc, &last_rc, sizeof(rc)) != 0) {
            if (!hud_draw(g, hwnd, rc, text, len)) {
                if (!failed)
                    logf("quicksilver: HUD draw failed (error %lu)", GetLastError());
                failed = true;
                continue;
            }
            wcscpy_s(last_text, text);
            last_rc = rc;
        }
        if (!shown) {
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            shown = true;
            if (!logged)
                logf("quicksilver: HUD shown over the game window (%ldx%ld)", rc.right - rc.left, rc.bottom - rc.top);
            logged = true;
        }
        if (now - last_top > 500) {
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            last_top = now;
        }
    }
    DestroyWindow(hwnd);
    hud_free(g);
    UnregisterClassW(L"QuicksilverHud", self);
    return 0;
}

void hud_start()
{
    if (!g_cfg_hud)
        return;
    if (g_hud_thread != nullptr)
        return;
    g_hud_quit.store(0);
    g_hud_thread = CreateThread(nullptr, 0, hud_main, nullptr, 0, nullptr);
    if (g_hud_thread == nullptr)
        logf("quicksilver: HUD thread not started (error %lu)", GetLastError());
}

void hud_stop()
{
    g_hud_on.store(0);
    g_hud_quit.store(1);
    if (g_hud_thread != nullptr) {
        WaitForSingleObject(g_hud_thread, 1000);
        CloseHandle(g_hud_thread);
        g_hud_thread = nullptr;
    }
}

void change_speed(int dir)
{
    const float m = dir == 0 ? kSpeedMin
                    : dir > 0 ? g_speed_mul + kSpeedStep
                              : (std::max)(g_speed_mul - kSpeedStep, kSpeedMin);
    if (m == g_speed_mul)
        return;
    g_speed_mul = m;
    apply_speed_mul();
    logf("quicksilver: Jason speed %.1fx real time (%.0fx the world), anim %.1fx",
         static_cast<double>(g_speed_mul), static_cast<double>(g_factor), static_cast<double>(g_anim_mul));
}

void toggle_slow()
{
    g_state.slow = !g_state.slow;
    g_state.cooldown = kChordLock;
    clear_time_scale_lock();
    set_time_scale(g_state.slow ? kSlowScale : 1.0f);
    if (!g_state.slow)
        dtwin_top();
    logf("quicksilver: slow world %s at %.2fx", g_state.slow ? "ON" : "OFF", static_cast<double>(kSlowScale));
}

void VISE_CALL on_tick(void* /*user*/, double dt_seconds)
{
    if (dt_seconds <= 0.0 || !g_state.inv.ready())
        return;

    const double step = (dt_seconds > 0.25) ? 0.25 : dt_seconds;
    g_state.time += step;
    if (g_state.cooldown > 0.0)
        g_state.cooldown -= step;

    static bool prev_activate = false;
    static bool prev_speed_up = false;
    static bool prev_speed_down = false;
    static bool prev_speed_reset = false;
    const bool key_activate = key_pressed(g_cfg_key_activate, prev_activate);
    const bool key_speed_up = key_pressed(g_cfg_key_speed_up, prev_speed_up);
    const bool key_speed_down = key_pressed(g_cfg_key_speed_down, prev_speed_down);
    const bool key_speed_reset = key_pressed(g_cfg_key_reset, prev_speed_reset);
    const bool raw_activate = key_down(g_cfg_key_activate);
    const bool raw_speed_up = key_down(g_cfg_key_speed_up);
    const bool raw_speed_down = key_down(g_cfg_key_speed_down);
    const bool raw_speed_reset = key_down(g_cfg_key_reset);
    static bool key_raw_logged = false;
    const bool key_any = raw_activate || raw_speed_up || raw_speed_down || raw_speed_reset;
    if (g_cfg_log && key_any && !key_raw_logged) {
        DWORD fg_pid = 0;
        const HWND fg = GetForegroundWindow();
        if (fg != nullptr)
            GetWindowThreadProcessId(fg, &fg_pid);
        logf("quicksilver: keyboard raw E %d T %d G %d Y %d, foreground pid %lu, plugin pid %lu",
             raw_activate ? 1 : 0, raw_speed_up ? 1 : 0, raw_speed_down ? 1 : 0, raw_speed_reset ? 1 : 0,
             static_cast<unsigned long>(fg_pid), static_cast<unsigned long>(GetCurrentProcessId()));
    }
    key_raw_logged = key_any;

    WORD pad = 0;
    bool a_down = false, chord_key = false, up_key = false, lower_key = false, reset_key = false;
    if (pad_buttons(pad)) {
        a_down = (pad & g_cfg_pad_activate) != 0;
        if ((pad & kPadX) != 0)
            g_jump_t = g_state.time;
        const bool tap = (pad & g_cfg_pad_activate_tap) != 0;
        const bool up = (pad & g_cfg_pad_speed_up) != 0;
        const bool lower = (pad & g_cfg_pad_speed_down) != 0;
        const bool reset = (pad & g_cfg_pad_speed_reset) != 0;
        chord_key = tap && !g_pad_activate_prev;
        up_key = up && !g_pad_up_prev;
        lower_key = lower && !g_pad_lower_prev;
        reset_key = reset && !g_pad_reset_prev;
        g_pad_activate_prev = tap;
        g_pad_up_prev = up;
        g_pad_lower_prev = lower;
        g_pad_reset_prev = reset;
    }
    if (key_activate && g_state.cooldown <= 0.0)
        toggle_slow();
    if (!a_down)
        g_state.latched = false;
    if (a_down && !g_state.latched && g_state.cooldown <= 0.0) {
        if (chord_key) {
            g_state.latched = true;
            toggle_slow();
        }
    }
    // 5.5: in slow-mo, the speed buttons change his speed in 0.5x steps.
    // The activation chord's hold button keeps the toggle separate from the speed down button.
    if (g_state.slow && g_pad_get != nullptr) {
        if (reset_key)
            change_speed(0);
        else if (up_key)
            change_speed(1);
        else if (lower_key && !a_down)
            change_speed(-1);
    }
    if (g_state.slow) {
        if (key_speed_reset)
            change_speed(0);
        else if (key_speed_up)
            change_speed(1);
        else if (key_speed_down)
            change_speed(-1);
    }

    float speed = 0.0f;
    const auto ped = player_ped();
    if (ped.valid())
        speed = g_state.inv.call<float>(vise::natives::ENTITY::GET_ENTITY_SPEED, ped);

    if (g_state.slow) {
        if (ped.valid()) {
            update_flags(ped);
            if (g_cfg_runonly) {
                g_state.inv.invoke_void(vise::natives::PED::SET_PED_MAX_MOVE_BLEND_RATIO, ped, 2.0f);
                g_mbr_capped = true;
            }
            ragdoll_guard(ped, true);
            if (!g_ragdoll_off)
                logf("quicksilver: Jason's ragdoll, impact reactions and collision damage off for slow-mo (blocking mask %X, proof %s)",
                     kRagdollBlockMask, g_proof_added ? "added" : "already set");
            g_ragdoll_off = true;
        }
    } else {
        g_state.air = false;
        g_state.phys_blocked = false;
        if (g_mbr_capped && ped.valid()) {
            g_state.inv.invoke_void(vise::natives::PED::_CLEAR_PED_MAX_MOVE_BLEND_RATIO, ped);
            g_mbr_capped = false;
        }
        if (g_ragdoll_off && ped.valid()) {
            ragdoll_guard(ped, false);
            g_ragdoll_off = false;
            logf("quicksilver: Jason's ragdoll and collision damage back on");
        }
        hand_trail_reset();
    }
    fx_patch_tick(step);
    if (!g_state.slow)
        mass_guard(false); // release while his ped is still published
    update_jason_time(g_state.slow);
    if (g_state.slow)
        mass_guard(true);
    if (g_state.slow && ped.valid())
        stick_tick(ped);
    if (g_cfg_hud)
        hud_tick(ped);

    if (!g_state.slow)
        return;

    if (ped.valid()) {
        hand_trail_tick(ped, step);
        if (g_cfg_melee_peds || g_cfg_melee_cars)
            melee_tick(ped, step);
        if (g_cfg_knock)
            knock_tick(ped, step);
        if (g_cfg_smash)
            smash_tick(ped, step);
    }
    set_time_scale(kSlowScale);

}

} // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    const vise::Host api(host);
    const auto status = api.check();
    if (status != VISE_OK)
        return status;
    if (g_state.host.get() != nullptr)
        return VISE_ERR_ALREADY_REGISTERED;
    if (!api.has_capability("script_tick"))
        return VISE_ERR_NOT_SUPPORTED;

    if (const auto fill = vise::fill_info(info, "Quicksilver", "0.1.0", "local"); fill != VISE_OK)
        return fill;

    const std::uintptr_t base = find_image_base();
    if (base == 0) {
        api.log(VISE_LOG_INFO, "Quicksilver: game image not found");
        return VISE_ERR_NOT_SUPPORTED;
    }
    g_state.image_base = base;
    g_state.host = api;
    {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(&__ImageBase);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(reinterpret_cast<const std::uint8_t*>(dos) +
                                                                     dos->e_lfanew);
    }
    g_state.inv.bind(api);

    if (!init_image_size())
        api.log(VISE_LOG_INFO, "Quicksilver: game image headers not found");

    clear_time_scale_lock();
    set_time_scale(1.0f);

    read_config();
    keyboard_hook_start();
    g_veh = AddVectoredExceptionHandler(1, &veh_handler);
    if (!install_fsm_hook())
        api.log(VISE_LOG_INFO, "Quicksilver: task FSM hook not installed");
    {
        const auto* dos = &__ImageBase;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const std::uint8_t*>(dos) +
                                                                   dos->e_lfanew);
        g_self_size = nt->OptionalHeader.SizeOfImage;
    }
    install_site_patches();

    vise_handle_t handle{};
    if (const auto reg = api.register_tick(&on_tick, nullptr, &handle); reg != VISE_OK) {
        restore_patch(g_fsm_patch);
        restore_patch(g_motion_patch);
        restore_patch(g_dtwin_exit);
        remove_dtwin();
        for (PatchRecord& r : g_cap_patch)
            restore_patch(r);
        restore_patch(g_contact_patch);
        restore_patch(g_rot_patch);
        restore_patch(g_phys_patch);
        restore_patch(g_anim_patch);
        remove_site_patches();
        if (g_veh)
            RemoveVectoredExceptionHandler(g_veh);
        g_state = State{};
        return reg;
    }
    g_state.tick = handle;
    hud_start();

    logf("Quicksilver 0.1.0: loaded (image %llX size %llX)",
         static_cast<unsigned long long>(base), static_cast<unsigned long long>(g_state.image_size));
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host)
{
    if (g_state.host.get() != host)
        return;
    if (vise_handle_valid(g_state.tick))
        g_state.host.unregister_tick(g_state.tick);
    hud_stop();
    keyboard_hook_stop();
    mass_off(); // put Jason's mass back before anything is unloaded
    fx_stop_all();
    fx_patch_shutdown(); // ent_core's keyframes back as they were
    c3_arm(0);
    update_jason_time(false);
    restore_patch(g_motion_patch);
    restore_patch(g_dtwin_exit);
    remove_dtwin();
    for (PatchRecord& r : g_cap_patch)
        restore_patch(r);
    restore_patch(g_contact_patch);
    restore_patch(g_rot_patch);
    restore_patch(g_phys_patch);
    restore_patch(g_anim_patch);
    remove_site_patches();
    restore_patch(g_fsm_patch);
    if (g_veh)
        RemoveVectoredExceptionHandler(g_veh);
    if (g_state.slow && g_state.inv.ready())
        set_time_scale(1.0f);
    if (g_mbr_capped && g_state.inv.ready()) {
        const auto ped = player_ped();
        if (ped.valid())
            g_state.inv.invoke_void(vise::natives::PED::_CLEAR_PED_MAX_MOVE_BLEND_RATIO, ped);
        g_mbr_capped = false;
    }
    if (g_ragdoll_off && g_state.inv.ready()) {
        const auto ped = player_ped();
        if (ped.valid())
            ragdoll_guard(ped, false);
        g_ragdoll_off = false;
    }
    g_state = State{};
}
