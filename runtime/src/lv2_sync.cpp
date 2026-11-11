// Lv-2 kernel synchronisation and IPC objects: mutex, condition variable,
// semaphore, event flag, event queue and event port.
//
// All objects share one lock; each has its own condition variable. Owners are
// identified by PPU thread id (PPUContext::thread_id).
#include <rfom/lv2.hpp>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>

namespace rfom::lv2 {

namespace {

constexpr u32 CELL_ECANCELED = 0x80010013, CELL_EISCONN = 0x80010015, CELL_ENOTCONN = 0x80010016;
constexpr u32 SYS_SYNC_RECURSIVE = 0x10, SYS_SYNC_NOT_RECURSIVE = 0x20;

using Clock = std::chrono::steady_clock;
std::mutex g_lock;

struct Object {
    virtual ~Object() = default;
    std::condition_variable cv;
    u32 waiters = 0;
};

enum class Kind : u8 { Mutex = 0x85, Cond = 0x86, RwLock = 0x88, Semaphore = 0x96, EventFlag = 0x98, Queue = 0x8D, Port = 0x0E };
std::map<u32, std::shared_ptr<Object>> g_objects;
u32 g_counter = 0x100;

u32 add(Kind k, std::shared_ptr<Object> o) {
    u32 id = (u32(k) << 24) | g_counter++;
    g_objects[id] = std::move(o);
    return id;
}
template <class T> std::shared_ptr<T> get(u32 id) {
    auto it = g_objects.find(id);
    return it == g_objects.end() ? nullptr : std::dynamic_pointer_cast<T>(it->second);
}

// Waits for `pred`; timeout_us == 0 means forever. Returns false on timeout. A timeout beyond
// what the clock can add (R2's Scaleform loader passes 0xFFFFFFFF80000000: a sign-extended
// "huge" value) is forever too, not an overflow into the past (that timed the loader out at once
// and left the front end on its loading screen).
constexpr u64 kForeverUs = u64(1) << 50;  // ~35 years
template <class Pred> bool wait_for(std::unique_lock<std::mutex>& lk, Object& o, u64 timeout_us, Pred pred) {
    if (pred()) return true;
    ppu_thread_will_block();
    if (!timeout_us || timeout_us >= kForeverUs) { o.cv.wait(lk, pred); return true; }
    return o.cv.wait_until(lk, Clock::now() + std::chrono::microseconds(timeout_us), pred);
}

// --- Mutex ---------------------------------------------------------------------------
// sys_mutex_attribute_t: protocol, recursive, pshared, adaptive, u64 ipc_key, s32 flags, pad, char name[8]
// Unlocking hands ownership straight to the next waiter (by the mutex's
// protocol), so the unlocking thread cannot immediately re-take it.
u64 g_wait_seq = 0;

struct Mutex : Object {
    u32 owner = 0, count = 0, cond_refs = 0;
    u32 protocol = SYS_SYNC_PRIORITY;
    bool recursive = false;
    std::vector<SleepWaiter> queue;  // data = recursion count to restore on hand-off
};

void mutex_handoff(Mutex& m) {
    int i = pick_waiter(m.queue, m.protocol);
    if (i < 0) {
        m.owner = 0;
        m.count = 0;
        return;
    }
    m.owner = m.queue[i].tid;
    m.count = m.queue[i].data;
    m.queue.erase(m.queue.begin() + i);
    m.cv.notify_all();
}

u32 mutex_acquire(std::unique_lock<std::mutex>& lk, Mutex& m, u32 tid, u64 timeout_us, bool try_only, u32 count = 1) {
    if (m.owner == tid) {
        if (!m.recursive) return CELL_EDEADLK;
        if (m.count == 0xFFFFFFFF) return CELL_EKRESOURCE;
        m.count++;
        return CELL_OK;
    }
    if (!m.owner) {
        m.owner = tid;
        m.count = count;
        return CELL_OK;
    }
    if (try_only) return CELL_EBUSY;
    m.queue.push_back({tid, ppu_thread_priority(tid), g_wait_seq++, count});
    m.waiters++;
    bool ok = wait_for(lk, m, timeout_us, [&] { return m.owner == tid; });
    m.waiters--;
    if (!ok) {
        for (auto it = m.queue.begin(); it != m.queue.end(); ++it)
            if (it->tid == tid) { m.queue.erase(it); break; }
        return CELL_ETIMEDOUT;
    }
    return CELL_OK;  // owner and count were set by the releasing thread
}
void mutex_release(Mutex& m) { mutex_handoff(m); }

void sys_mutex_create(PPUContext& ctx, u8* base) {
    u32 pid = u32(ctx.r[3]), attr = u32(ctx.r[4]);
    if (!pid || !attr) { ctx.r[3] = CELL_EFAULT; return; }
    u32 protocol = ld32(base, attr), recursive = ld32(base, attr + 4);
    if (recursive != SYS_SYNC_RECURSIVE && recursive != SYS_SYNC_NOT_RECURSIVE) { ctx.r[3] = CELL_EINVAL; return; }
    auto m = std::make_shared<Mutex>();
    m->recursive = recursive == SYS_SYNC_RECURSIVE;
    m->protocol = protocol;
    std::lock_guard<std::mutex> lk(g_lock);
    st32(base, pid, add(Kind::Mutex, m));
    ctx.r[3] = CELL_OK;
}
void sys_mutex_destroy(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto m = get<Mutex>(u32(ctx.r[3]));
    if (!m) { ctx.r[3] = CELL_ESRCH; return; }
    if (m->owner || m->waiters || m->cond_refs) { ctx.r[3] = CELL_EBUSY; return; }
    g_objects.erase(u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}
void sys_mutex_lock(PPUContext& ctx, u8*) {
    std::unique_lock<std::mutex> lk(g_lock);
    auto m = get<Mutex>(u32(ctx.r[3]));
    ctx.r[3] = m ? mutex_acquire(lk, *m, ctx.thread_id, ctx.r[4], false) : CELL_ESRCH;
}
void sys_mutex_trylock(PPUContext& ctx, u8*) {
    std::unique_lock<std::mutex> lk(g_lock);
    auto m = get<Mutex>(u32(ctx.r[3]));
    ctx.r[3] = m ? mutex_acquire(lk, *m, ctx.thread_id, 0, true) : CELL_ESRCH;
}
void sys_mutex_unlock(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto m = get<Mutex>(u32(ctx.r[3]));
    if (!m) { ctx.r[3] = CELL_ESRCH; return; }
    if (m->owner != ctx.thread_id) { ctx.r[3] = CELL_EPERM; return; }
    if (--m->count == 0) mutex_release(*m);
    ctx.r[3] = CELL_OK;
}

// --- Condition variable ----------------------------------------------------------------
// Waiters are queued; a signal marks one (by the mutex's protocol) as woken.
struct Cond : Object {
    std::shared_ptr<Mutex> mutex;
    std::vector<SleepWaiter> queue;  // data = 1 once signalled
};

// sys_cond_create(u32* id, mutex_id, attr*)
void sys_cond_create(PPUContext& ctx, u8* base) {
    u32 pid = u32(ctx.r[3]);
    if (!pid) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(g_lock);
    auto m = get<Mutex>(u32(ctx.r[4]));
    if (!m) { ctx.r[3] = CELL_ESRCH; return; }
    auto c = std::make_shared<Cond>();
    c->mutex = m;
    m->cond_refs++;
    st32(base, pid, add(Kind::Cond, c));
    ctx.r[3] = CELL_OK;
}
void sys_cond_destroy(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto c = get<Cond>(u32(ctx.r[3]));
    if (!c) { ctx.r[3] = CELL_ESRCH; return; }
    if (c->waiters) { ctx.r[3] = CELL_EBUSY; return; }
    c->mutex->cond_refs--;
    g_objects.erase(u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}
// sys_cond_wait(id, timeout): releases the mutex, waits for a signal, re-acquires it.
void sys_cond_wait(PPUContext& ctx, u8*) {
    std::unique_lock<std::mutex> lk(g_lock);
    auto c = get<Cond>(u32(ctx.r[3]));
    if (!c) { ctx.r[3] = CELL_ESRCH; return; }
    Mutex& m = *c->mutex;
    if (m.owner != ctx.thread_id) { ctx.r[3] = CELL_EPERM; return; }
    u32 tid = ctx.thread_id, saved = m.count;
    mutex_release(m);
    c->queue.push_back({tid, ppu_thread_priority(tid), g_wait_seq++, 0});
    c->waiters++;
    auto signalled = [&] {
        for (auto& w : c->queue)
            if (w.tid == tid) return w.data != 0;
        return true;
    };
    bool ok = wait_for(lk, *c, ctx.r[4], signalled);
    ok = signalled();  // a signal may race with the timeout
    for (auto it = c->queue.begin(); it != c->queue.end(); ++it)
        if (it->tid == tid) { c->queue.erase(it); break; }
    c->waiters--;
    u32 r = mutex_acquire(lk, m, tid, 0, false, saved);
    ctx.r[3] = r != CELL_OK ? r : ok ? CELL_OK : CELL_ETIMEDOUT;
}
// Marks the next unsignalled waiter (or a specific thread) as woken.
u32 cond_wake(Cond& c, bool all, u32 target = 0) {
    if (target) {
        for (auto& w : c.queue)
            if (w.tid == target && !w.data) { w.data = 1; c.cv.notify_all(); return CELL_OK; }
        return CELL_EPERM;  // that thread is not waiting on this condition variable
    }
    std::vector<SleepWaiter> pending;
    for (auto& w : c.queue)
        if (!w.data) pending.push_back(w);
    if (all) {
        for (auto& w : c.queue) w.data = 1;
    } else if (int i = pick_waiter(pending, c.mutex->protocol); i >= 0) {
        for (auto& w : c.queue)
            if (w.tid == pending[i].tid) w.data = 1;
    }
    c.cv.notify_all();
    return CELL_OK;
}
void sys_cond_signal(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto c = get<Cond>(u32(ctx.r[3]));
    ctx.r[3] = c ? cond_wake(*c, false) : CELL_ESRCH;
}
void sys_cond_signal_all(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto c = get<Cond>(u32(ctx.r[3]));
    ctx.r[3] = c ? cond_wake(*c, true) : CELL_ESRCH;
}
// sys_cond_signal_to(cond, thread_id)
void sys_cond_signal_to(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto c = get<Cond>(u32(ctx.r[3]));
    ctx.r[3] = c ? cond_wake(*c, false, u32(ctx.r[4])) : CELL_ESRCH;
}

// --- Semaphore -----------------------------------------------------------------------
struct Semaphore : Object {
    s32 value = 0, max = 0;
};

// sys_semaphore_create(u32* id, attr*, s32 initial, s32 max)
void sys_semaphore_create(PPUContext& ctx, u8* base) {
    u32 pid = u32(ctx.r[3]);
    s32 initial = s32(ctx.r[5]), max = s32(ctx.r[6]);
    if (!pid || !ctx.r[4]) { ctx.r[3] = CELL_EFAULT; return; }
    if (max <= 0 || initial < 0 || initial > max) { ctx.r[3] = CELL_EINVAL; return; }
    auto s = std::make_shared<Semaphore>();
    s->value = initial;
    s->max = max;
    std::lock_guard<std::mutex> lk(g_lock);
    st32(base, pid, add(Kind::Semaphore, s));
    ctx.r[3] = CELL_OK;
}
void sys_semaphore_destroy(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto s = get<Semaphore>(u32(ctx.r[3]));
    if (!s) { ctx.r[3] = CELL_ESRCH; return; }
    if (s->waiters) { ctx.r[3] = CELL_EBUSY; return; }
    g_objects.erase(u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}
void sys_semaphore_wait(PPUContext& ctx, u8*) {
    std::unique_lock<std::mutex> lk(g_lock);
    auto s = get<Semaphore>(u32(ctx.r[3]));
    if (!s) { ctx.r[3] = CELL_ESRCH; return; }
    s->waiters++;
    bool ok = wait_for(lk, *s, ctx.r[4], [&] { return s->value > 0; });
    s->waiters--;
    if (!ok) { ctx.r[3] = CELL_ETIMEDOUT; return; }
    s->value--;
    ctx.r[3] = CELL_OK;
}
void sys_semaphore_trywait(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto s = get<Semaphore>(u32(ctx.r[3]));
    if (!s) { ctx.r[3] = CELL_ESRCH; return; }
    if (s->value <= 0) { ctx.r[3] = CELL_EBUSY; return; }
    s->value--;
    ctx.r[3] = CELL_OK;
}
void sys_semaphore_post(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto s = get<Semaphore>(u32(ctx.r[3]));
    s32 n = s32(ctx.r[4]);
    if (!s) { ctx.r[3] = CELL_ESRCH; return; }
    if (n < 0) { ctx.r[3] = CELL_EINVAL; return; }
    if (s64(s->value) + n > s->max) { ctx.r[3] = CELL_EBUSY; return; }
    s->value += n;
    s->cv.notify_all();
    ctx.r[3] = CELL_OK;
}
void sys_semaphore_get_value(PPUContext& ctx, u8* base) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto s = get<Semaphore>(u32(ctx.r[3]));
    if (!s) { ctx.r[3] = CELL_ESRCH; return; }
    if (!ctx.r[4]) { ctx.r[3] = CELL_EFAULT; return; }
    st32(base, ctx.r[4], u32(s->value));
    ctx.r[3] = CELL_OK;
}

// --- Event flag ----------------------------------------------------------------------
// sys_event_flag_attribute_t: protocol, pshared, u64 ipc_key, s32 flags, s32 type, char name[8]
constexpr u32 SYS_EVENT_FLAG_WAIT_AND = 0x01, SYS_EVENT_FLAG_WAIT_OR = 0x02, SYS_EVENT_FLAG_WAIT_CLEAR = 0x10,
              SYS_EVENT_FLAG_WAIT_CLEAR_ALL = 0x20, SYS_SYNC_WAITER_SINGLE = 0x10000;
struct EventFlag : Object {
    u64 pattern = 0;
    bool single_waiter = true;
    u64 cancel_gen = 0;
};

bool flag_test(u64 pattern, u64 bits, u32 mode) {
    return (mode & SYS_EVENT_FLAG_WAIT_AND) ? (pattern & bits) == bits : (pattern & bits) != 0;
}
void flag_consume(EventFlag& f, u64 bits, u32 mode) {
    if (mode & SYS_EVENT_FLAG_WAIT_CLEAR) f.pattern &= ~bits;
    else if (mode & SYS_EVENT_FLAG_WAIT_CLEAR_ALL) f.pattern = 0;
}
bool flag_mode_valid(u32 mode) {
    u32 w = mode & 0xF, c = mode & 0xF0;
    return (w == SYS_EVENT_FLAG_WAIT_AND || w == SYS_EVENT_FLAG_WAIT_OR) &&
           (c == 0 || c == SYS_EVENT_FLAG_WAIT_CLEAR || c == SYS_EVENT_FLAG_WAIT_CLEAR_ALL) && !(mode & ~0xFFu);
}

// sys_event_flag_create(u32* id, attr*, u64 init)
void sys_event_flag_create(PPUContext& ctx, u8* base) {
    u32 pid = u32(ctx.r[3]), attr = u32(ctx.r[4]);
    if (!pid || !attr) { ctx.r[3] = CELL_EFAULT; return; }
    auto f = std::make_shared<EventFlag>();
    f->pattern = ctx.r[5];
    f->single_waiter = ld32(base, attr + 20) == SYS_SYNC_WAITER_SINGLE;
    std::lock_guard<std::mutex> lk(g_lock);
    st32(base, pid, add(Kind::EventFlag, f));
    ctx.r[3] = CELL_OK;
}
void sys_event_flag_destroy(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto f = get<EventFlag>(u32(ctx.r[3]));
    if (!f) { ctx.r[3] = CELL_ESRCH; return; }
    if (f->waiters) { ctx.r[3] = CELL_EBUSY; return; }
    g_objects.erase(u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}
// sys_event_flag_wait(id, u64 bitptn, u32 mode, u64* result, u64 timeout)
void sys_event_flag_wait(PPUContext& ctx, u8* base) {
    u64 bits = ctx.r[4];
    u32 mode = u32(ctx.r[5]), result = u32(ctx.r[6]);
    if (!flag_mode_valid(mode)) { ctx.r[3] = CELL_EINVAL; return; }
    std::unique_lock<std::mutex> lk(g_lock);
    auto f = get<EventFlag>(u32(ctx.r[3]));
    if (!f) { ctx.r[3] = CELL_ESRCH; return; }
    if (f->single_waiter && f->waiters) { ctx.r[3] = CELL_EPERM; return; }
    u64 gen = f->cancel_gen;
    f->waiters++;
    bool ok = wait_for(lk, *f, ctx.r[7], [&] { return flag_test(f->pattern, bits, mode) || f->cancel_gen != gen; });
    f->waiters--;
    if (result) st64(base, result, f->pattern);
    if (f->cancel_gen != gen) { ctx.r[3] = CELL_ECANCELED; return; }
    if (!ok) { ctx.r[3] = CELL_ETIMEDOUT; return; }
    flag_consume(*f, bits, mode);
    ctx.r[3] = CELL_OK;
}
void sys_event_flag_trywait(PPUContext& ctx, u8* base) {
    u64 bits = ctx.r[4];
    u32 mode = u32(ctx.r[5]), result = u32(ctx.r[6]);
    if (!flag_mode_valid(mode)) { ctx.r[3] = CELL_EINVAL; return; }
    std::lock_guard<std::mutex> lk(g_lock);
    auto f = get<EventFlag>(u32(ctx.r[3]));
    if (!f) { ctx.r[3] = CELL_ESRCH; return; }
    if (result) st64(base, result, f->pattern);
    if (!flag_test(f->pattern, bits, mode)) { ctx.r[3] = CELL_EBUSY; return; }
    flag_consume(*f, bits, mode);
    ctx.r[3] = CELL_OK;
}
void sys_event_flag_set(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto f = get<EventFlag>(u32(ctx.r[3]));
    if (!f) { ctx.r[3] = CELL_ESRCH; return; }
    f->pattern |= ctx.r[4];
    f->cv.notify_all();
    ctx.r[3] = CELL_OK;
}
void sys_event_flag_clear(PPUContext& ctx, u8*) {  // keeps only the bits in bitptn
    std::lock_guard<std::mutex> lk(g_lock);
    auto f = get<EventFlag>(u32(ctx.r[3]));
    if (!f) { ctx.r[3] = CELL_ESRCH; return; }
    f->pattern &= ctx.r[4];
    ctx.r[3] = CELL_OK;
}
void sys_event_flag_cancel(PPUContext& ctx, u8* base) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto f = get<EventFlag>(u32(ctx.r[3]));
    if (!f) { ctx.r[3] = CELL_ESRCH; return; }
    if (ctx.r[4]) st32(base, ctx.r[4], f->waiters);
    f->cancel_gen++;
    f->cv.notify_all();
    ctx.r[3] = CELL_OK;
}
void sys_event_flag_get(PPUContext& ctx, u8* base) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto f = get<EventFlag>(u32(ctx.r[3]));
    if (!ctx.r[4]) { ctx.r[3] = CELL_EFAULT; return; }
    if (!f) { st64(base, ctx.r[4], 0); ctx.r[3] = CELL_ESRCH; return; }
    st64(base, ctx.r[4], f->pattern);
    ctx.r[3] = CELL_OK;
}

// --- Reader/writer lock ------------------------------------------------------------------
struct RwLock : Object {
    u32 readers = 0;
    u32 writer = 0;          // owning thread id
    u32 writers_waiting = 0;  // writers get priority over new readers
};

void sys_rwlock_create(PPUContext& ctx, u8* base) {
    u32 pid = u32(ctx.r[3]);
    if (!pid || !ctx.r[4]) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(g_lock);
    st32(base, pid, add(Kind::RwLock, std::make_shared<RwLock>()));
    ctx.r[3] = CELL_OK;
}
void sys_rwlock_destroy(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto l = get<RwLock>(u32(ctx.r[3]));
    if (!l) { ctx.r[3] = CELL_ESRCH; return; }
    if (l->readers || l->writer || l->waiters) { ctx.r[3] = CELL_EBUSY; return; }
    g_objects.erase(u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}
u32 rwlock_read(std::unique_lock<std::mutex>& lk, RwLock& l, u32 tid, u64 timeout_us, bool try_only) {
    if (l.writer == tid) return CELL_EDEADLK;
    auto can = [&] { return !l.writer && !l.writers_waiting; };
    if (!can()) {
        if (try_only) return CELL_EBUSY;
        l.waiters++;
        bool ok = wait_for(lk, l, timeout_us, can);
        l.waiters--;
        if (!ok) return CELL_ETIMEDOUT;
    }
    l.readers++;
    return CELL_OK;
}
u32 rwlock_write(std::unique_lock<std::mutex>& lk, RwLock& l, u32 tid, u64 timeout_us, bool try_only) {
    if (l.writer == tid) return CELL_EDEADLK;
    auto can = [&] { return !l.writer && !l.readers; };
    if (!can()) {
        if (try_only) return CELL_EBUSY;
        l.waiters++;
        l.writers_waiting++;
        bool ok = wait_for(lk, l, timeout_us, can);
        l.writers_waiting--;
        l.waiters--;
        if (!ok) { l.cv.notify_all(); return CELL_ETIMEDOUT; }
    }
    l.writer = tid;
    return CELL_OK;
}
void sys_rwlock_rlock(PPUContext& ctx, u8*) {
    std::unique_lock<std::mutex> lk(g_lock);
    auto l = get<RwLock>(u32(ctx.r[3]));
    ctx.r[3] = l ? rwlock_read(lk, *l, ctx.thread_id, ctx.r[4], false) : CELL_ESRCH;
}
void sys_rwlock_tryrlock(PPUContext& ctx, u8*) {
    std::unique_lock<std::mutex> lk(g_lock);
    auto l = get<RwLock>(u32(ctx.r[3]));
    ctx.r[3] = l ? rwlock_read(lk, *l, ctx.thread_id, 0, true) : CELL_ESRCH;
}
void sys_rwlock_runlock(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto l = get<RwLock>(u32(ctx.r[3]));
    if (!l) { ctx.r[3] = CELL_ESRCH; return; }
    if (!l->readers) { ctx.r[3] = CELL_EPERM; return; }
    if (--l->readers == 0) l->cv.notify_all();
    ctx.r[3] = CELL_OK;
}
void sys_rwlock_wlock(PPUContext& ctx, u8*) {
    std::unique_lock<std::mutex> lk(g_lock);
    auto l = get<RwLock>(u32(ctx.r[3]));
    ctx.r[3] = l ? rwlock_write(lk, *l, ctx.thread_id, ctx.r[4], false) : CELL_ESRCH;
}
void sys_rwlock_trywlock(PPUContext& ctx, u8*) {
    std::unique_lock<std::mutex> lk(g_lock);
    auto l = get<RwLock>(u32(ctx.r[3]));
    ctx.r[3] = l ? rwlock_write(lk, *l, ctx.thread_id, 0, true) : CELL_ESRCH;
}
void sys_rwlock_wunlock(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto l = get<RwLock>(u32(ctx.r[3]));
    if (!l) { ctx.r[3] = CELL_ESRCH; return; }
    if (l->writer != ctx.thread_id) { ctx.r[3] = CELL_EPERM; return; }
    l->writer = 0;
    l->cv.notify_all();
    ctx.r[3] = CELL_OK;
}

// --- Event queue / port ----------------------------------------------------------------
struct Event {
    u64 source, d1, d2, d3;
    s64 sent_us = 0;  // (host time of the send: RFOM_EQ_STATS)
};
struct EventQueue : Object {
    std::deque<Event> events;
    u32 size = 0;
    u64 key = 0;
    bool destroyed = false;
    // RFOM_EQ_STATS=1: receives, time blocked in them and send-to-return latency of events a waiter got
    u64 st_n = 0, st_wait_us = 0, st_wait_max = 0, st_lat_us = 0, st_lat_max = 0, st_lat_n = 0;
    u32 st_lr = 0;
};

s64 now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
thread_local s64 t_received_sent_us = 0;  // send time of the event this thread received last
bool eq_stats_on() { static const bool v = [] { const char* e = std::getenv("RFOM_EQ_STATS"); return e && *e == '1'; }(); return v; }
// Every 10 s (called with g_lock held, from a receive): queues that blocked for more than 1 % of the window.
void eq_stats_report() {
    static s64 t_last = now_us();
    const s64 t = now_us();
    if (t - t_last < 10000000) return;
    const double win = double(t - t_last);
    t_last = t;
    for (auto& [id, o] : g_objects) {
        auto q = std::dynamic_pointer_cast<EventQueue>(o);
        if (!q || !q->st_n) continue;
        if (double(q->st_wait_us) > 0.01 * win)
            log(Log::Info, "eq stats %08X (lr %08X): %llu receives, blocked %.1f %% (%.0f us mean, %llu max); wake latency %.0f us mean, %llu max over %llu",
                id, q->st_lr, (unsigned long long)q->st_n, 100.0 * double(q->st_wait_us) / win, double(q->st_wait_us) / double(q->st_n),
                (unsigned long long)q->st_wait_max, q->st_lat_n ? double(q->st_lat_us) / double(q->st_lat_n) : 0.0, (unsigned long long)q->st_lat_max,
                (unsigned long long)q->st_lat_n);
        q->st_n = q->st_wait_us = q->st_wait_max = q->st_lat_us = q->st_lat_max = q->st_lat_n = 0;
    }
}

struct EventPort : Object {
    u64 name = 0;
    u32 queue = 0;  // connected queue id, 0 if none
};
std::map<u64, u32> g_queue_keys;  // ipc key -> queue id
constexpr u64 SYS_EVENT_QUEUE_LOCAL = 0;
constexpr s32 SYS_EVENT_PORT_LOCAL = 1;
constexpr u32 kProcessId = 0x01000500;

u32 queue_push(u32 queue_id, const Event& e) {  // caller holds g_lock
    auto q = get<EventQueue>(queue_id);
    if (!q) return CELL_ESRCH;
    if (q->events.size() >= q->size) return CELL_EBUSY;
    q->events.push_back(e);
    q->events.back().sent_us = now_us();  // (RFOM_EQ_STATS, last_received_event_sent_us)
    q->cv.notify_all();
    return CELL_OK;
}

// sys_event_queue_create(u32* id, attr*, u64 key, s32 size)
void sys_event_queue_create(PPUContext& ctx, u8* base) {
    u32 pid = u32(ctx.r[3]);
    u64 key = ctx.r[5];
    s32 size = s32(ctx.r[6]);
    if (!pid || !ctx.r[4]) { ctx.r[3] = CELL_EFAULT; return; }
    if (size <= 0 || size > 127) { ctx.r[3] = CELL_EINVAL; return; }
    std::lock_guard<std::mutex> lk(g_lock);
    if (key != SYS_EVENT_QUEUE_LOCAL && g_queue_keys.count(key)) { ctx.r[3] = CELL_EEXIST; return; }
    auto q = std::make_shared<EventQueue>();
    q->size = u32(size);
    q->key = key;
    u32 id = add(Kind::Queue, q);
    if (key != SYS_EVENT_QUEUE_LOCAL) {
        g_queue_keys[key] = id;
        log(Log::Info, "sys_event_queue_create: queue %08X with IPC key %016llX (size %d)", id, (unsigned long long)key, size);
    }
    st32(base, pid, id);
    ctx.r[3] = CELL_OK;
}
// sys_event_queue_destroy(id, s32 mode): mode 1 forces destruction while threads wait
void sys_event_queue_destroy(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto q = get<EventQueue>(u32(ctx.r[3]));
    if (!q) { ctx.r[3] = CELL_ESRCH; return; }
    if (q->waiters && ctx.r[4] != 1) { ctx.r[3] = CELL_EBUSY; return; }
    q->destroyed = true;
    q->cv.notify_all();
    if (q->key != SYS_EVENT_QUEUE_LOCAL) g_queue_keys.erase(q->key);
    g_objects.erase(u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}
// sys_event_queue_receive(id, sys_event_t* unused, u64 timeout): event returned in r4-r7
void sys_event_queue_receive(PPUContext& ctx, u8*) {
    std::unique_lock<std::mutex> lk(g_lock);
    auto q = get<EventQueue>(u32(ctx.r[3]));
    if (!q) { ctx.r[3] = CELL_ESRCH; return; }
    q->waiters++;
    const bool stats = eq_stats_on();
    const s64 t0 = stats ? now_us() : 0;
    const bool had = !q->events.empty();
    bool ok = wait_for(lk, *q, ctx.r[5], [&] { return !q->events.empty() || q->destroyed; });
    q->waiters--;
    if (q->destroyed) { ctx.r[3] = CELL_ECANCELED; return; }
    if (!ok) { ctx.r[3] = CELL_ETIMEDOUT; return; }
    Event e = q->events.front();
    q->events.pop_front();
    t_received_sent_us = e.sent_us;
    if (stats) {
        const s64 t1 = now_us();
        const u64 w = u64(t1 - t0);
        q->st_n++, q->st_wait_us += w, q->st_wait_max = std::max(q->st_wait_max, w), q->st_lr = u32(ctx.lr);
        if (!had && e.sent_us) {
            const u64 l = u64(t1 - e.sent_us);
            q->st_lat_n++, q->st_lat_us += l, q->st_lat_max = std::max(q->st_lat_max, l);
        }
        eq_stats_report();
    }
    ctx.r[4] = e.source;
    ctx.r[5] = e.d1;
    ctx.r[6] = e.d2;
    ctx.r[7] = e.d3;
    ctx.r[3] = CELL_OK;
}
// sys_event_queue_tryreceive(id, sys_event_t* array, s32 size, s32* number)
void sys_event_queue_tryreceive(PPUContext& ctx, u8* base) {
    u32 arr = u32(ctx.r[4]), out = u32(ctx.r[6]);
    s32 size = s32(ctx.r[5]);
    std::lock_guard<std::mutex> lk(g_lock);
    auto q = get<EventQueue>(u32(ctx.r[3]));
    if (!q) { ctx.r[3] = CELL_ESRCH; return; }
    if (!arr || !out) { ctx.r[3] = CELL_EFAULT; return; }
    s32 n = 0;
    while (n < size && !q->events.empty()) {
        const Event& e = q->events.front();
        st64(base, arr + 32 * n + 0, e.source);
        st64(base, arr + 32 * n + 8, e.d1);
        st64(base, arr + 32 * n + 16, e.d2);
        st64(base, arr + 32 * n + 24, e.d3);
        q->events.pop_front();
        n++;
    }
    st32(base, out, u32(n));
    ctx.r[3] = CELL_OK;
}
void sys_event_queue_drain(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto q = get<EventQueue>(u32(ctx.r[3]));
    if (!q) { ctx.r[3] = CELL_ESRCH; return; }
    q->events.clear();
    ctx.r[3] = CELL_OK;
}

// sys_event_port_create(u32* id, s32 type, u64 name)
void sys_event_port_create(PPUContext& ctx, u8* base) {
    u32 pid = u32(ctx.r[3]);
    if (!pid) { ctx.r[3] = CELL_EFAULT; return; }
    if (s32(ctx.r[4]) != SYS_EVENT_PORT_LOCAL) { ctx.r[3] = CELL_EINVAL; return; }
    auto p = std::make_shared<EventPort>();
    p->name = ctx.r[5];
    std::lock_guard<std::mutex> lk(g_lock);
    st32(base, pid, add(Kind::Port, p));
    ctx.r[3] = CELL_OK;
}
void sys_event_port_destroy(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto p = get<EventPort>(u32(ctx.r[3]));
    if (!p) { ctx.r[3] = CELL_ESRCH; return; }
    if (p->queue) { ctx.r[3] = CELL_EISCONN; return; }
    g_objects.erase(u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}
void sys_event_port_connect_local(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto p = get<EventPort>(u32(ctx.r[3]));
    if (!p || !get<EventQueue>(u32(ctx.r[4]))) { ctx.r[3] = CELL_ESRCH; return; }
    if (p->queue) { ctx.r[3] = CELL_EISCONN; return; }
    p->queue = u32(ctx.r[4]);
    ctx.r[3] = CELL_OK;
}
void sys_event_port_disconnect(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto p = get<EventPort>(u32(ctx.r[3]));
    if (!p) { ctx.r[3] = CELL_ESRCH; return; }
    if (!p->queue) { ctx.r[3] = CELL_ENOTCONN; return; }
    p->queue = 0;
    ctx.r[3] = CELL_OK;
}
// sys_event_port_send(port, u64 d1, u64 d2, u64 d3)
void sys_event_port_send(PPUContext& ctx, u8*) {
    u32 id = u32(ctx.r[3]);
    std::lock_guard<std::mutex> lk(g_lock);
    auto p = get<EventPort>(id);
    if (!p) { ctx.r[3] = CELL_ESRCH; return; }
    if (!p->queue || !get<EventQueue>(p->queue)) { ctx.r[3] = CELL_ENOTCONN; return; }
    u64 source = p->name ? p->name : (u64(kProcessId) << 32) | id;
    ctx.r[3] = queue_push(p->queue, {source, ctx.r[4], ctx.r[5], ctx.r[6]});
}

} // namespace

void register_sync_syscalls() {
    register_syscall(82, "sys_event_flag_create", sys_event_flag_create);
    register_syscall(83, "sys_event_flag_destroy", sys_event_flag_destroy);
    register_syscall(85, "sys_event_flag_wait", sys_event_flag_wait);
    register_syscall(86, "sys_event_flag_trywait", sys_event_flag_trywait);
    register_syscall(87, "sys_event_flag_set", sys_event_flag_set);
    register_syscall(118, "sys_event_flag_clear", sys_event_flag_clear);
    register_syscall(132, "sys_event_flag_cancel", sys_event_flag_cancel);
    register_syscall(139, "sys_event_flag_get", sys_event_flag_get);
    register_syscall(90, "sys_semaphore_create", sys_semaphore_create);
    register_syscall(91, "sys_semaphore_destroy", sys_semaphore_destroy);
    register_syscall(92, "sys_semaphore_wait", sys_semaphore_wait);
    register_syscall(93, "sys_semaphore_trywait", sys_semaphore_trywait);
    register_syscall(94, "sys_semaphore_post", sys_semaphore_post);
    register_syscall(114, "sys_semaphore_get_value", sys_semaphore_get_value);
    register_syscall(100, "sys_mutex_create", sys_mutex_create);
    register_syscall(101, "sys_mutex_destroy", sys_mutex_destroy);
    register_syscall(102, "sys_mutex_lock", sys_mutex_lock);
    register_syscall(103, "sys_mutex_trylock", sys_mutex_trylock);
    register_syscall(104, "sys_mutex_unlock", sys_mutex_unlock);
    register_syscall(105, "sys_cond_create", sys_cond_create);
    register_syscall(106, "sys_cond_destroy", sys_cond_destroy);
    register_syscall(107, "sys_cond_wait", sys_cond_wait);
    register_syscall(108, "sys_cond_signal", sys_cond_signal);
    register_syscall(109, "sys_cond_signal_all", sys_cond_signal_all);
    register_syscall(110, "sys_cond_signal_to", sys_cond_signal_to);
    register_syscall(120, "sys_rwlock_create", sys_rwlock_create);
    register_syscall(121, "sys_rwlock_destroy", sys_rwlock_destroy);
    register_syscall(122, "sys_rwlock_rlock", sys_rwlock_rlock);
    register_syscall(123, "sys_rwlock_tryrlock", sys_rwlock_tryrlock);
    register_syscall(124, "sys_rwlock_runlock", sys_rwlock_runlock);
    register_syscall(125, "sys_rwlock_wlock", sys_rwlock_wlock);
    register_syscall(126, "sys_rwlock_trywlock", sys_rwlock_trywlock);
    register_syscall(127, "sys_rwlock_wunlock", sys_rwlock_wunlock);
    register_syscall(128, "sys_event_queue_create", sys_event_queue_create);
    register_syscall(129, "sys_event_queue_destroy", sys_event_queue_destroy);
    register_syscall(130, "sys_event_queue_receive", sys_event_queue_receive);
    register_syscall(131, "sys_event_queue_tryreceive", sys_event_queue_tryreceive);
    register_syscall(133, "sys_event_queue_drain", sys_event_queue_drain);
    register_syscall(134, "sys_event_port_create", sys_event_port_create);
    register_syscall(135, "sys_event_port_destroy", sys_event_port_destroy);
    register_syscall(136, "sys_event_port_connect_local", sys_event_port_connect_local);
    register_syscall(137, "sys_event_port_disconnect", sys_event_port_disconnect);
    register_syscall(138, "sys_event_port_send", sys_event_port_send);
}

s64 last_received_event_sent_us() { return t_received_sent_us; }
s64 host_time_us() { return now_us(); }

u32 event_queue_send(u32 queue_id, u64 source, u64 d1, u64 d2, u64 d3) {
    std::lock_guard<std::mutex> lk(g_lock);
    return queue_push(queue_id, {source, d1, d2, d3});
}

u32 event_queue_receive_host(u32 queue_id, bool block, const std::atomic<bool>* cancel, u64 out[4]) {
    std::unique_lock<std::mutex> lk(g_lock);
    auto q = get<EventQueue>(queue_id);
    if (!q) return CELL_ESRCH;
    q->waiters++;
    while (q->events.empty() && !q->destroyed && block && !(cancel && cancel->load(std::memory_order_relaxed)))
        q->cv.wait_for(lk, std::chrono::milliseconds(50));
    q->waiters--;
    if (q->destroyed) return CELL_ECANCELED;
    if (q->events.empty()) return block ? CELL_ECANCELED : CELL_EBUSY;
    const Event e = q->events.front();
    q->events.pop_front();
    out[0] = e.source; out[1] = e.d1; out[2] = e.d2; out[3] = e.d3;
    return CELL_OK;
}

void dump_sync_objects() {
    std::unique_lock<std::mutex> lk(g_lock, std::try_to_lock);
    if (!lk.owns_lock()) { std::fprintf(stderr, "[dump] sync objects: lock busy\n"); return; }
    std::fprintf(stderr, "[dump] contended sync objects:\n");
    for (auto& [id, o] : g_objects) {
        if (auto m = std::dynamic_pointer_cast<Mutex>(o); m && (m->owner || !m->queue.empty())) {
            std::fprintf(stderr, "  mutex %08X owner %08X count %u waiters:", id, m->owner, m->count);
            for (auto& w : m->queue) std::fprintf(stderr, " %08X", w.tid);
            std::fputc('\n', stderr);
        } else if (auto c = std::dynamic_pointer_cast<Cond>(o); c && !c->queue.empty()) {
            std::fprintf(stderr, "  cond %08X (mutex owner %08X) waiters:", id, c->mutex->owner);
            for (auto& w : c->queue) std::fprintf(stderr, " %08X%s", w.tid, w.data ? "*" : "");
            std::fputc('\n', stderr);
        } else if (auto q = std::dynamic_pointer_cast<EventQueue>(o); q && (!q->events.empty() || q->waiters)) {
            std::fprintf(stderr, "  queue %08X: %zu events, %u waiters\n", id, q->events.size(), q->waiters);
        }
    }
}

u32 event_queue_by_key(u64 key) {
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_queue_keys.find(key);
    return it == g_queue_keys.end() ? 0 : it->second;
}

bool event_queue_exists(u32 queue_id) {
    std::lock_guard<std::mutex> lk(g_lock);
    return get<EventQueue>(queue_id) != nullptr;
}

} // namespace rfom::lv2
