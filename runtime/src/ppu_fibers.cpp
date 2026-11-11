// Guest context switching on host fibers (Killzone 2, 2026-11-10).
//
// Some games run coroutines on one PPU thread with their own swapcontext: a "save" routine stores the
// callee-saved registers, r1, r2 and a resume address into a context block and returns; a "restore"
// routine loads a block, sets LR to its resume address and branches there. Recompiled code turns guest
// calls into host calls, so the host call stack cannot follow a restore into another context: it unwinds
// its own way while the registers come from the other one. Here every guest context gets a host fiber
// (one host thread, as one PPU thread): the title's hooks call guest_context_saved() at the save routine's
// entry and guest_context_restore() at the restore routine's entry.
//
// - A fiber that saved into a block and then restores another one is suspended there; restoring that block
//   later switches back to it, its restore hook returns, and the guest restore code loads the block and
//   returns along the fiber's own host call chain: exactly where the guest resumes (the resume address is
//   the return address the save recorded).
// - A block no suspended fiber owns is a fresh coroutine: a new fiber runs the guest restore routine on it
//   and then calls the entry at its LR.
// - A block saved again by another fiber is being re-initialised: the fiber that owned it is abandoned (its
//   coroutine had ended) and deleted once it is not running.
// All fibers of a thread share its PPUContext; only what the save / restore pair keeps survives a switch, as
// on the PPU (volatile registers are clobbered by the call anyway). MXCSR (the guest FPSCR's rounding) is not
// switched: it belongs to the guest thread, not to a coroutine.
#include "modules.hpp"
#include <rfom/runtime.hpp>
#include <unordered_map>
#include <vector>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace rfom::hle {

namespace {

struct ThreadFibers {
    void* main = nullptr;                       // this host thread as a fiber
    std::unordered_map<u32, void*> owner;       // context block -> suspended fiber resumable through it
    std::unordered_map<void*, u32> last_saved;  // fiber -> the block it saved last
    std::vector<void*> abandoned;               // fibers whose coroutine ended, to delete when not running
    u32 resume_block = 0;                       // the block the fiber switched to restores
    bool starting = false;                      // a new fiber runs the guest restore routine (no switch there)
    u32 created = 0, switches = 0, restarts_logged = 0;
};
thread_local ThreadFibers t;

struct Start {
    PPUContext* ctx;
    u8* base;
    u32 restore_fn;
};

void* current_fiber() {
    if (!t.main) {
        t.main = ConvertThreadToFiberEx(nullptr, 0);
        if (!t.main) fatal("guest coroutines: ConvertThreadToFiberEx failed (%lu)", GetLastError());
    }
    return GetCurrentFiber();
}

void delete_abandoned(void* cur) {
    for (size_t k = 0; k < t.abandoned.size();) {
        void* f = t.abandoned[k];
        if (f == cur || f == t.main) { k++; continue; }
        t.last_saved.erase(f);
        DeleteFiber(f);
        t.abandoned.erase(t.abandoned.begin() + std::ptrdiff_t(k));
    }
}

void WINAPI fiber_main(void* p) {
    const Start s = *static_cast<Start*>(p);
    delete static_cast<Start*>(p);
    PPUContext& ctx = *s.ctx;
    const u32 block = t.resume_block;
    ctx.r[3] = block;
    t.starting = true;
    call_indirect(ctx, s.base, s.restore_fn);  // loads the block; LR = the coroutine's entry
    t.starting = false;
    const u32 entry = u32(ctx.lr);
    // The restore left LR = the entry itself, so on the PPU the entry's blr branches to its own start again (with
    // r1 back at the stack top): Killzone 2's worker coroutines (entry 0x0066E420) restart their loop that way.
    for (u64 runs = 1;; runs++) {
        ctx.lr = entry;
        call_indirect(ctx, s.base, entry);
        if (runs == 1 && t.restarts_logged++ < 8)
            log(Log::Info, "guest coroutine (block %08X): entry %08X returned; restarts at its LR, as on the PPU", block, entry);
    }
}

} // namespace

void guest_context_saved(u32 block) {
    void* cur = current_fiber();
    if (auto it = t.owner.find(block); it != t.owner.end() && it->second != cur) {
        t.abandoned.push_back(it->second);
        t.owner.erase(it);
    }
    t.last_saved[cur] = block;
}

void guest_context_restore(PPUContext& ctx, u8* base, u32 restore_fn) {
    if (t.starting) return;  // (fiber_main's own call of the restore routine)
    void* cur = current_fiber();
    const u32 target = u32(ctx.r[3]);
    if (auto ls = t.last_saved.find(cur); ls != t.last_saved.end()) t.owner[ls->second] = cur;
    void* to;
    if (auto it = t.owner.find(target); it != t.owner.end()) {
        to = it->second;
        t.owner.erase(it);
    } else {
        // 16 MB of host stack reserved per coroutine (recompiled frames are larger than the guest's 64 KB)
        to = CreateFiberEx(64 * 1024, 16 * 1024 * 1024, 0, fiber_main, new Start{&ctx, base, restore_fn});
        if (!to) fatal("guest coroutines: CreateFiberEx failed (%lu)", GetLastError());
        if (t.created++ < 16) log(Log::Info, "guest coroutine: new fiber for context %08X (entry %08X)", target, ld32(base, target + 0xA0));
    }
    if (to == cur) return;  // (restoring its own block: the guest restore runs in place)
    t.resume_block = target;
    t.switches++;
    SwitchToFiber(to);
    // resumed: the fiber that switched here set the block this fiber restores (its own)
    delete_abandoned(GetCurrentFiber());
    ctx.r[3] = t.resume_block;
}

}  // namespace rfom::hle
