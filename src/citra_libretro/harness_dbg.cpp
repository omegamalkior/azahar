// OoT3D 60 FPS harness (job 1, 2026-11-25): debug memory exports for the headless host.
// Only compiled into the libretro core (build-libretro), never into the Qt azahar.exe.
#include "core/arm/arm_interface.h"
#include "core/core.h"
#include "core/hle/kernel/process.h"
#include "core/memory.h"

#define DBG_EXPORT extern "C" __declspec(dllexport)

static bool valid(u32 addr) {
    auto& sys = Core::System::GetInstance();
    auto proc = sys.Kernel().GetCurrentProcess();
    return proc && sys.Memory().IsValidVirtualAddress(*proc, addr);
}
DBG_EXPORT unsigned retro_dbg_read32(unsigned addr, int* ok) {
    if (!valid(addr) || !valid(addr + 3)) { if (ok) *ok = 0; return 0; }
    if (ok) *ok = 1;
    return Core::System::GetInstance().Memory().Read32(addr);
}
DBG_EXPORT unsigned char retro_dbg_read8(unsigned addr) {
    return valid(addr) ? Core::System::GetInstance().Memory().Read8(addr) : 0;
}
DBG_EXPORT void retro_dbg_write8(unsigned addr, unsigned char v) {
    if (!valid(addr)) return;
    auto& sys = Core::System::GetInstance();
    sys.Memory().Write8(addr, v);
    for (u32 i = 0; i < sys.GetNumCores(); i++) sys.GetCore(i).InvalidateCacheRange(addr & ~3u, 4);
}
DBG_EXPORT void retro_dbg_write32(unsigned addr, unsigned v) {
    if (!valid(addr)) return;
    auto& sys = Core::System::GetInstance();
    sys.Memory().Write32(addr, v);
    for (u32 i = 0; i < sys.GetNumCores(); i++) sys.GetCore(i).InvalidateCacheRange(addr & ~3u, 4);
}
DBG_EXPORT void retro_dbg_write_block(unsigned addr, const unsigned char* p, unsigned n) {
    auto& sys = Core::System::GetInstance();
    for (unsigned i = 0; i < n; i++) if (valid(addr + i)) sys.Memory().Write8(addr + i, p[i]);
    for (u32 i = 0; i < sys.GetNumCores(); i++) sys.GetCore(i).ClearInstructionCache();
}
DBG_EXPORT unsigned long long retro_dbg_app_frames(void) { return 0; }

// write watchpoint (interpreter only: JIT fastmem bypasses MemorySystem::Write)
u32 harness_watch_lo = 0, harness_watch_hi = 0;
static unsigned g_wlog[256][5]; static unsigned g_wn = 0;
void harness_watch_hit(u32 vaddr, u32 size, u32 val) {
    auto& c = Core::System::GetInstance().GetRunningCore();
    unsigned* e = g_wlog[g_wn & 255]; g_wn++;
    e[0] = vaddr; e[1] = size; e[2] = val; e[3] = c.GetPC(); e[4] = c.GetReg(14);
}
DBG_EXPORT void retro_dbg_watch(unsigned lo, unsigned hi) { harness_watch_lo = lo; harness_watch_hi = hi; g_wn = 0; }
// copies up to 256 entries of {addr,size,val,pc,lr}; returns total hits since last call
DBG_EXPORT unsigned retro_dbg_watch_log(unsigned* out) {
    unsigned n = g_wn, m = n < 256 ? n : 256;
    for (unsigned i = 0; i < m; i++) for (int k = 0; k < 5; k++) out[i * 5 + k] = g_wlog[(n - m + i) & 255][k];
    g_wn = 0; return n;
}

DBG_EXPORT void retro_dbg_read_block(unsigned addr, unsigned char* out, unsigned n) {
    auto& sys = Core::System::GetInstance();
    for (unsigned i = 0; i < n; i++) out[i] = valid(addr + i) ? sys.Memory().Read8(addr + i) : 0;
}

// ---- profiler (2026-11-29, interpreter only): per-thread ticks with the JIT's tick table, flat per-PC ticks and
// inclusive ticks per called function (shadow call stack: a jump with lr == previous pc + 4 is a call).
#include <cstdio>
#include <unordered_map>
#include <vector>
#include "core/arm/dynarmic/arm_tick_counts.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/thread.h"
bool harness_prof_on = false;
namespace {
constexpr u32 P_LO = 0x100000, P_HI = 0x700000;
struct PFrame { u32 func, ret, sp; u64 start; };
struct PThread { u64 total = 0, svc = 0; u32 prev_pc = 0; std::vector<PFrame> stack; std::unordered_map<u32, std::pair<u64, u64>> incl; };
std::unordered_map<u32, PThread> g_pt;
std::vector<u32> g_flat; std::vector<u8> g_tk; u64 g_svc[256][2];
u32 g_cur_tid = ~0u; PThread* g_cur = nullptr; const void* g_cur_thr = nullptr;
PThread& cur_thread() {
    auto& sys = Core::System::GetInstance();
    const auto* t = sys.Kernel().GetCurrentThreadManager().GetCurrentThread();
    if (t != g_cur_thr || !g_cur) { g_cur_thr = t; g_cur_tid = t ? t->GetThreadId() : 0; g_cur = &g_pt[g_cur_tid]; }
    return *g_cur;
}
}
void harness_prof_step(u32 pc, u32 lr, u32 sp) {
    PThread& t = cur_thread();
    u32 tk = 1;
    if (pc >= P_LO && pc < P_HI) {
        const u32 i = (pc - P_LO) >> 2;
        if (!g_tk[i]) { u64 v = Core::TicksForInstruction(false, Core::System::GetInstance().Memory().Read32(pc)); g_tk[i] = static_cast<u8>(v ? (v > 255 ? 255 : v) : 1); }
        tk = g_tk[i]; g_flat[i] += tk;
    }
    if (pc != t.prev_pc + 4) {
        while (!t.stack.empty() && t.stack.back().sp < sp) t.stack.pop_back();
        if (!t.stack.empty() && t.stack.back().ret == pc && t.stack.back().sp == sp) {
            auto& f = t.stack.back(); auto& e = t.incl[f.func]; e.first += t.total - f.start; e.second++; t.stack.pop_back();
        } else if (lr == t.prev_pc + 4 && t.stack.size() < 512) {
            t.stack.push_back({pc, lr, sp, t.total});
        }
    }
    t.prev_pc = pc; t.total += tk;
}
void harness_prof_svc(u32 id, u32 cycles) {
    PThread& t = cur_thread(); t.total += cycles; t.svc += cycles; g_svc[id & 255][0]++; g_svc[id & 255][1] += cycles;
}
DBG_EXPORT void retro_dbg_prof(int on) {
    g_pt.clear(); g_cur = nullptr; g_cur_thr = nullptr; g_flat.assign((P_HI - P_LO) >> 2, 0); if (g_tk.empty()) g_tk.assign((P_HI - P_LO) >> 2, 0);
    std::memset(g_svc, 0, sizeof(g_svc)); harness_prof_on = on != 0;
}
DBG_EXPORT void retro_dbg_prof_dump(const char* path) {
    FILE* f = std::fopen(path, "w"); if (!f) return;
    for (auto& [tid, t] : g_pt) {
        std::fprintf(f, "T %u %llu %llu\n", tid, (unsigned long long)t.total, (unsigned long long)t.svc);
        for (auto& [fn, e] : t.incl) std::fprintf(f, "I %u %08x %llu %llu\n", tid, fn, (unsigned long long)e.first, (unsigned long long)e.second);
    }
    for (u32 i = 0; i < g_flat.size(); i++) if (g_flat[i]) std::fprintf(f, "F %08x %u\n", P_LO + i * 4, g_flat[i]);
    for (int i = 0; i < 256; i++) if (g_svc[i][0]) std::fprintf(f, "S %02x %llu %llu\n", i, (unsigned long long)g_svc[i][0], (unsigned long long)g_svc[i][1]);
    std::fclose(f);
}
DBG_EXPORT unsigned long long retro_dbg_prof_total(unsigned tid) { auto it = g_pt.find(tid); return it == g_pt.end() ? 0 : it->second.total; }

// 2026-11-29: accept save states made by an older revision (set by the host before retro_unserialize)
bool harness_allow_state_rev = false;
DBG_EXPORT void retro_dbg_allow_state_rev(int on) { harness_allow_state_rev = on != 0; }
