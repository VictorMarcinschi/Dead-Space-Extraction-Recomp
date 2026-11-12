// cellAudio: the audio output clock and mixer. Games write float PCM into per-port ring
// buffers of 256-sample blocks; the audio system consumes one block per port every 256
// samples at 48 kHz, mixes the running ports (8-channel ports downmixed) to stereo for the
// host (WASAPI, audio_out_wasapi.cpp), advances each port's read index, timestamps the block
// and notifies the attached event queues. A steady timer drives the block clock (trimmed to
// the device's rate when there is one).
#include "modules.hpp"
#include "audio_out.hpp"
#include <rfom/lv2.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace rfom::hle {

namespace {

using namespace lv2;
using Clock = std::chrono::steady_clock;

constexpr u32 CELL_AUDIO_ERROR_ALREADY_INIT = 0x80310701, CELL_AUDIO_ERROR_NOT_INIT = 0x80310702,
              CELL_AUDIO_ERROR_PARAM = 0x80310703, CELL_AUDIO_ERROR_PORT_FULL = 0x80310704,
              CELL_AUDIO_ERROR_PORT_ALREADY_RUN = 0x80310705, CELL_AUDIO_ERROR_PORT_NOT_OPEN = 0x80310706,
              CELL_AUDIO_ERROR_PORT_NOT_RUN = 0x80310707, CELL_AUDIO_ERROR_EVENT_QUEUE = 0x8031070C,
              CELL_AUDIO_ERROR_TAG_NOT_FOUND = 0x8031070E;
constexpr u32 CELL_AUDIO_STATUS_READY = 1, CELL_AUDIO_STATUS_RUN = 2, CELL_AUDIO_STATUS_CLOSE = 0x1010;
constexpr u64 CELL_AUDIO_PORTATTR_INITLEVEL = 0x1000;
constexpr u32 kPorts = 8, kBlockSamples = 256, kRate = 48000;

struct Port {
    u32 status = CELL_AUDIO_STATUS_CLOSE;
    u32 channels = 0, blocks = 0;
    u32 addr = 0, size = 0;
    u32 index_addr = 0;  // big-endian u64 read index (block number) visible to the game
    float level = 1.0f;
    u64 tag_counter = 0;
    std::vector<u64> tags, stamps;  // per block
    bool had_sound = false;         // the last consumed block was not silent
    float channel_peak[8] = {};     // per channel, for the 10 s statistics
};

std::mutex g_mutex;
bool g_initialised = false;
std::array<Port, kPorts> g_ports;
u32 g_index_area = 0;
std::vector<std::pair<u64, u32>> g_notify;  // (ipc key, queue id)
u64 g_start_us = 0;

u64 now_us() {
    return u64(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

std::atomic<u32> g_downmixer{0};

// Adds one port block (big-endian floats, 2 or 8 channels) to the stereo mix. 8 channels are
// L R C LFE Ls Rs Lb Rb. Without a down-mixer (what the game configures for stereo) only the
// front pair is heard, as on the console: the game sends movie sound to the surrounds too, and
// folding them in sounded like reverb. Down-mixer types A / B fold centre and surrounds in at
// -3 dB (LFE dropped).
void mix_block(const u8* src, u32 channels, float level, float* out) {
    bool fold = g_downmixer.load(std::memory_order_relaxed) != 0;
    for (u32 i = 0; i < kBlockSamples; i++) {
        auto f = [&](u32 c) { return bit_cast<f32>(read_be32(src + 4 * (i * channels + c))); };
        float l, r;
        if (channels == 2 || !fold) { l = f(0); r = f(1); }
        else {
            float c = f(2) * 0.7071f;
            l = f(0) + c + (f(4) + f(6)) * 0.7071f;
            r = f(1) + c + (f(5) + f(7)) * 0.7071f;
        }
        out[2 * i] += l * level;
        out[2 * i + 1] += r * level;
    }
}

std::string fmt_peak(float v) {
    char b[16];
    std::snprintf(b, sizeof b, " %.3f", v);
    return b;
}

std::atomic<bool> g_audio_paused{false};

// Output limiter (RFOM_AUDIO_LIMITER=0: off, hard clip as before). R2's own stereo mix goes over
// full scale in loud scenes (owner run live109: peaks 1.0-1.44 every few 10 s windows); the console
// clips those at the DAC. Here the gain drops smoothly instead: each block's peak sets a target
// gain (0.97 / peak), reached by a ramp up to the peak's sample (the whole block is known before
// it is played, so the attack is look-ahead), released back to 1 with a ~120 ms time constant; a
// soft knee above 0.97 catches what the ramp leaves. Below full scale the signal is untouched.
struct Limiter {
    float gain = 1.0f;
    u64 engaged_blocks = 0;
    void process(float* s, u32 frames) {
        constexpr float kCeil = 0.97f;
        float peak = 0.0f;
        u32 at = 0;
        for (u32 i = 0; i < frames; i++) {
            const float a = std::max(std::fabs(s[2 * i]), std::fabs(s[2 * i + 1]));
            if (a > peak) { peak = a; at = i; }
        }
        const float target = peak * gain > kCeil ? kCeil / peak : 1.0f;
        if (target < gain) {
            const float g0 = gain;
            for (u32 i = 0; i < frames; i++) {
                const float g = i < at ? g0 + (target - g0) * float(i + 1) / float(at + 1) : target;
                s[2 * i] *= g;
                s[2 * i + 1] *= g;
            }
            gain = target;
            engaged_blocks++;
        } else {
            // release: one pole toward 1 (5.33 ms blocks, ~120 ms), never above the target
            float next = gain + (1.0f - gain) * 0.044f;
            if (peak * next > kCeil) next = std::max(gain, kCeil / peak);
            for (u32 i = 0; i < frames; i++) {
                const float g = gain + (next - gain) * float(i + 1) / float(frames);
                s[2 * i] *= g;
                s[2 * i + 1] *= g;
            }
            if (gain < 0.999f) engaged_blocks++;
            gain = next;
        }
        for (u32 i = 0; i < 2 * frames; i++) {
            const float a = std::fabs(s[i]);
            if (a > kCeil) s[i] = std::copysign(kCeil + (1.0f - kCeil) * std::tanh((a - kCeil) / (1.0f - kCeil)), s[i]);
        }
    }
};

void audio_thread() {
    prof::thread_begin("audio clock");
#ifdef _WIN32
    // the block clock must not be delayed by the emulator's busy threads (device underruns)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
#endif
    const auto period = std::chrono::microseconds(1000000ull * kBlockSamples / kRate);  // 5333 us
    // The block clock is a steady timer, as on the console: the game fills its blocks just in
    // time (consuming them in the device's 10 ms bursts left ~46% of the blocks still empty).
    // The period is trimmed by up to 1% to keep RFOM_AUDIO_QUEUE_MS queued in the device (clock drift).
    const u32 kQueued = audio_out::queue_frames();  // 1,200 frames = 25 ms by default
    bool device = audio_out::open();
    if (device) {
        std::vector<float> silence(kQueued * 2, 0.0f);
        audio_out::write(silence.data(), kQueued);
    }
    auto trimmed = period;
    // RFOM_MUTE=2: the device clock and mixer run but silence is written (quiet timing tests)
    const char* mute = std::getenv("RFOM_MUTE");
    bool silent = mute && *mute == '2';
    auto next = Clock::now();
    u8* base = mem::base();
    std::vector<float> mix(kBlockSamples * 2);
    u32 dropouts = 0, q_min = ~0u, q_max = 0;
    u64 q_sum = 0, q_n = 0;
    // RFOM_AUDIO_LOG=1 logs each dropout with its time. (A wait for the empty block was tried here and removed,
    // 2026-11-12: the block is not late, the mixer had no data for it, so it never came during the wait and the
    // clock only lost time. The cause is upstream: see the audio thread priorities in lv2_thread.cpp.)
    static const bool late_log = [] { const char* e = std::getenv("RFOM_AUDIO_LOG"); return e && *e == '1'; }();
    u32 tick_late_max_us = 0;
    for (;;) {
        next += trimmed;
        precise_sleep_until(next);
        {
            const auto woke = Clock::now();
            if (woke > next) tick_late_max_us = std::max(tick_late_max_us, u32(std::chrono::duration_cast<std::chrono::microseconds>(woke - next).count()));
        }
        if (device) {
            u32 q = audio_out::queued_frames();
            q_min = std::min(q_min, q);
            q_max = std::max(q_max, q);
            q_sum += q;
            q_n++;
            double err = (double(q) - kQueued) / kQueued;  // > 0: too much queued
            // (a surplus is drained fast: the device sometimes stops taking frames for a moment —
            // the Bluetooth headset in live run 132 — and the queue then sat near the whole
            // 100 ms buffer for tens of seconds under a 1 % trim: the sound trailed the lips. A
            // longer period only delays the game's next blocks; nothing is resampled.)
            double trim = std::clamp(err * 0.02, -0.01, 0.08);
            trimmed = std::chrono::duration_cast<std::chrono::microseconds>(period * (1.0 + trim));
        }
        std::fill(mix.begin(), mix.end(), 0.0f);
        if (g_audio_paused.load(std::memory_order_relaxed)) {
            // paused (audio_set_paused): no block is consumed and no event sent, so the game's
            // audio threads wait where they are; the device keeps getting silence
            if (device) audio_out::write(mix.data(), kBlockSamples);
            continue;
        }
        std::vector<u32> queues;
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            if (!g_initialised) { audio_out::close(); return; }
            u64 t = now_us() - g_start_us;
            for (auto& p : g_ports) {
                if (p.status != CELL_AUDIO_STATUS_RUN) continue;
                u64 idx = read_be64(base + p.index_addr);
                u32 b = u32(idx % p.blocks);
                p.tags[b] = ++p.tag_counter;
                p.stamps[b] = t;
                const u8* blk = base + p.addr + b * p.channels * kBlockSamples * 4;
                // dropout check: an empty block right after one with sound (the game was late)
                bool empty = true;
                for (u32 k = 0; k < p.channels * kBlockSamples && empty; k++) empty = read_be32(blk + 4 * k) == 0;
                if (empty && p.had_sound) {
                    dropouts++;
                    if (late_log) log(Log::Info, "audio: dropout at %.3f s (an empty block after sound)", double(t) / 1e6);
                }
                for (u32 k = 0; k < p.channels * kBlockSamples; k++)
                    p.channel_peak[k % p.channels] = std::max(p.channel_peak[k % p.channels], std::fabs(bit_cast<f32>(read_be32(blk + 4 * k))));
                p.had_sound = !empty;
                mix_block(blk, p.channels, p.level, mix.data());
                // The consumed block is cleared, as the console does after mixing it.
                std::memset(base + p.addr + b * p.channels * kBlockSamples * 4, 0, p.channels * kBlockSamples * 4);
                write_be64(base + p.index_addr, (idx + 1) % p.blocks);
            }
            for (auto& [key, q] : g_notify) queues.push_back(q);
        }
        // output level and dropouts every ~10 s (a check that sound is produced in time)
        static float peak = 0;
        static u32 blocks = 0;
        for (float v : mix) peak = std::max(peak, std::fabs(v));
        static Limiter limiter;
        static const bool limit = [] { const char* e = std::getenv("RFOM_AUDIO_LIMITER"); return !(e && *e == '0'); }();
        if (limit) limiter.process(mix.data(), kBlockSamples);
        if (++blocks == kRate / kBlockSamples * 10) {
            log(Log::Info, "audio: output peak %.3f, %u dropouts, device queue %u..%u frames (mean %.1f ms) over the last 10 s; limiter active %.1f%% of blocks",
                peak, dropouts, device ? q_min : 0u, device ? q_max : 0u, q_n ? double(q_sum) / double(q_n) / 48.0 : 0.0,
                100.0 * double(limiter.engaged_blocks) / double(blocks));
            if (late_log) log(Log::Info, "audio:   the block clock woke up to %.2f ms late", tick_late_max_us / 1000.0);
            tick_late_max_us = 0;
            limiter.engaged_blocks = 0;
            q_min = ~0u;
            q_max = 0;
            q_sum = q_n = 0;
            std::lock_guard<std::mutex> lk(g_mutex);
            for (u32 n = 0; n < kPorts; n++) {
                Port& p = g_ports[n];
                if (p.status != CELL_AUDIO_STATUS_RUN) continue;
                std::string t;
                for (u32 c = 0; c < p.channels; c++) t += fmt_peak(p.channel_peak[c]);
                log(Log::Info, "audio:   port %u channel peaks:%s", n, t.c_str());
                std::fill(std::begin(p.channel_peak), std::end(p.channel_peak), 0.0f);
            }
            dropouts = 0;
            peak = 0;
            blocks = 0;
        }
        if (device) {
            for (float& v : mix) v = silent ? 0.0f : std::clamp(v, -1.0f, 1.0f);
            audio_out::write(mix.data(), kBlockSamples);
        }
        // Only queues registered with cellAudioSetNotifyEventQueue: the game's surround mixer
        // creates its queue (key 0x8000CAFE02460300) first and registers it once it is ready;
        // an event in between makes it read a null pointer.
        for (u32 q : queues) event_queue_send(q, 0, 0, 0, 0);
    }
}

void cellAudioInit(PPUContext& ctx, u8* base) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_initialised) { ctx.r[3] = CELL_AUDIO_ERROR_ALREADY_INIT; return; }
    if (!g_index_area) g_index_area = mem::alloc(kPorts * 8, 128);
    std::memset(base + g_index_area, 0, kPorts * 8);
    for (auto& p : g_ports) p = Port{};
    g_start_us = now_us();
    g_initialised = true;
    std::thread(audio_thread).detach();
    log(Log::Info, "cellAudioInit: 48 kHz, 256-sample blocks");
    ctx.r[3] = CELL_OK;
}

void cellAudioQuit(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_AUDIO_ERROR_NOT_INIT; return; }
    g_initialised = false;  // the audio thread exits on its next period
    g_notify.clear();
    ctx.r[3] = CELL_OK;
}

// cellAudioPortOpen(CellAudioPortParam* {u64 nChannel, u64 nBlock, u64 attr, f32 level}, u32* portNum)
void cellAudioPortOpen(PPUContext& ctx, u8* base) {
    u32 param = u32(ctx.r[3]), out = u32(ctx.r[4]);
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_AUDIO_ERROR_NOT_INIT; return; }
    if (!param || !out) { ctx.r[3] = CELL_AUDIO_ERROR_PARAM; return; }
    u64 ch = read_be64(base + param), blocks = read_be64(base + param + 8), attr = read_be64(base + param + 16);
    if ((ch != 2 && ch != 8) || (blocks != 8 && blocks != 16 && blocks != 32)) { ctx.r[3] = CELL_AUDIO_ERROR_PARAM; return; }
    u32 n = 0;
    while (n < kPorts && g_ports[n].status != CELL_AUDIO_STATUS_CLOSE) n++;
    if (n == kPorts) { ctx.r[3] = CELL_AUDIO_ERROR_PORT_FULL; return; }
    Port& p = g_ports[n];
    p = Port{};
    p.channels = u32(ch);
    p.blocks = u32(blocks);
    p.size = p.channels * p.blocks * kBlockSamples * 4;
    p.addr = mem::alloc(p.size, 0x100);
    std::memset(base + p.addr, 0, p.size);
    p.index_addr = g_index_area + 8 * n;
    write_be64(base + p.index_addr, 0);
    if (attr & CELL_AUDIO_PORTATTR_INITLEVEL) p.level = bit_cast<f32>(read_be32(base + param + 24));
    p.tags.assign(p.blocks, 0);
    p.stamps.assign(p.blocks, 0);
    p.status = CELL_AUDIO_STATUS_READY;
    st32(base, out, n);
    log(Log::Info, "cellAudioPortOpen: port %u, %u channels, %u blocks, buffer %08X", n, p.channels, p.blocks, p.addr);
    ctx.r[3] = CELL_OK;
}

Port* port(u32 n) { return n < kPorts && g_ports[n].status != CELL_AUDIO_STATUS_CLOSE ? &g_ports[n] : nullptr; }

// cellAudioGetPortConfig(portNum, CellAudioPortConfig* {u32 readIndexAddr, u32 status, u64 nChannel, u64 nBlock, u32 portSize, u32 portAddr})
void cellAudioGetPortConfig(PPUContext& ctx, u8* base) {
    u32 n = u32(ctx.r[3]), cfg = u32(ctx.r[4]);
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_AUDIO_ERROR_NOT_INIT; return; }
    if (!cfg || n >= kPorts) { ctx.r[3] = CELL_AUDIO_ERROR_PARAM; return; }
    const Port& p = g_ports[n];
    st32(base, cfg + 0, p.index_addr);
    st32(base, cfg + 4, p.status);
    st64(base, cfg + 8, p.channels);
    st64(base, cfg + 16, p.blocks);
    st32(base, cfg + 24, p.size);
    st32(base, cfg + 28, p.addr);
    ctx.r[3] = CELL_OK;
}

void cellAudioPortStart(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_AUDIO_ERROR_NOT_INIT; return; }
    Port* p = port(u32(ctx.r[3]));
    if (!p) { ctx.r[3] = CELL_AUDIO_ERROR_PORT_NOT_OPEN; return; }
    if (p->status == CELL_AUDIO_STATUS_RUN) { ctx.r[3] = CELL_AUDIO_ERROR_PORT_ALREADY_RUN; return; }
    p->status = CELL_AUDIO_STATUS_RUN;
    log(Log::Info, "cellAudioPortStart(%u)", u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}

void cellAudioPortStop(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_AUDIO_ERROR_NOT_INIT; return; }
    Port* p = port(u32(ctx.r[3]));
    if (!p) { ctx.r[3] = CELL_AUDIO_ERROR_PORT_NOT_OPEN; return; }
    if (p->status != CELL_AUDIO_STATUS_RUN) { ctx.r[3] = CELL_AUDIO_ERROR_PORT_NOT_RUN; return; }
    p->status = CELL_AUDIO_STATUS_READY;
    ctx.r[3] = CELL_OK;
}

void cellAudioPortClose(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_AUDIO_ERROR_NOT_INIT; return; }
    Port* p = port(u32(ctx.r[3]));
    if (!p) { ctx.r[3] = CELL_AUDIO_ERROR_PORT_NOT_OPEN; return; }
    p->status = CELL_AUDIO_STATUS_CLOSE;  // the buffer stays allocated in the runtime region
    ctx.r[3] = CELL_OK;
}

// cellAudioSetPortLevel(portNum, f32 level)
void cellAudioSetPortLevel(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_AUDIO_ERROR_NOT_INIT; return; }
    Port* p = port(u32(ctx.r[3]));
    if (!p) { ctx.r[3] = CELL_AUDIO_ERROR_PORT_NOT_OPEN; return; }
    p->level = f32(ctx.f[1]);
    ctx.r[3] = CELL_OK;
}

// cellAudioGetPortTimestamp(portNum, u64 tag, u64* stamp)
void cellAudioGetPortTimestamp(PPUContext& ctx, u8* base) {
    u64 tag = ctx.r[4];
    u32 out = u32(ctx.r[5]);
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_AUDIO_ERROR_NOT_INIT; return; }
    Port* p = port(u32(ctx.r[3]));
    if (!p) { ctx.r[3] = CELL_AUDIO_ERROR_PORT_NOT_OPEN; return; }
    if (!out) { ctx.r[3] = CELL_AUDIO_ERROR_PARAM; return; }
    for (u32 b = 0; b < p->blocks; b++)
        if (p->tags[b] == tag) { st64(base, out, p->stamps[b]); ctx.r[3] = CELL_OK; return; }
    ctx.r[3] = CELL_AUDIO_ERROR_TAG_NOT_FOUND;
}

// cellAudioGetPortBlockTag(portNum, u64 blockNo, u64* tag)
void cellAudioGetPortBlockTag(PPUContext& ctx, u8* base) {
    u64 block = ctx.r[4];
    u32 out = u32(ctx.r[5]);
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_AUDIO_ERROR_NOT_INIT; return; }
    Port* p = port(u32(ctx.r[3]));
    if (!p) { ctx.r[3] = CELL_AUDIO_ERROR_PORT_NOT_OPEN; return; }
    if (!out || block >= p->blocks) { ctx.r[3] = CELL_AUDIO_ERROR_PARAM; return; }
    st64(base, out, p->tags[block]);
    ctx.r[3] = CELL_OK;
}

// cellAudioSetNotifyEventQueue(u64 key): attach the event queue created with this IPC key
void cellAudioSetNotifyEventQueue(PPUContext& ctx, u8*) {
    u64 key = ctx.r[3];
    u32 q = event_queue_by_key(key);
    std::lock_guard<std::mutex> lk(g_mutex);
    log(Log::Info, "cellAudioSetNotifyEventQueue(key %016llX) -> queue %08X", (unsigned long long)key, q);
    if (!g_initialised) { ctx.r[3] = CELL_AUDIO_ERROR_NOT_INIT; return; }
    if (!q) { ctx.r[3] = CELL_AUDIO_ERROR_EVENT_QUEUE; return; }
    for (auto& [k, id] : g_notify)
        if (k == key) { ctx.r[3] = CELL_AUDIO_ERROR_EVENT_QUEUE; return; }
    g_notify.push_back({key, q});
    ctx.r[3] = CELL_OK;
}

void cellAudioRemoveNotifyEventQueue(PPUContext& ctx, u8*) {
    u64 key = ctx.r[3];
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_AUDIO_ERROR_NOT_INIT; return; }
    for (auto it = g_notify.begin(); it != g_notify.end(); ++it)
        if (it->first == key) { g_notify.erase(it); ctx.r[3] = CELL_OK; return; }
    ctx.r[3] = CELL_AUDIO_ERROR_EVENT_QUEUE;
}

} // namespace

void audio_set_downmixer(u32 type) { g_downmixer = type; }
void audio_set_paused(bool on) { g_audio_paused.store(on, std::memory_order_relaxed); }

void register_cell_audio() {
    const char* m = "cellAudio";
    register_import(m, "cellAudioInit", cellAudioInit);
    register_import(m, "cellAudioQuit", cellAudioQuit);
    register_import(m, "cellAudioPortOpen", cellAudioPortOpen);
    register_import(m, "cellAudioGetPortConfig", cellAudioGetPortConfig);
    register_import(m, "cellAudioPortStart", cellAudioPortStart);
    register_import(m, "cellAudioPortStop", cellAudioPortStop);
    register_import(m, "cellAudioPortClose", cellAudioPortClose);
    register_import(m, "cellAudioSetPortLevel", cellAudioSetPortLevel);
    register_import(m, "cellAudioGetPortTimestamp", cellAudioGetPortTimestamp);
    register_import(m, "cellAudioGetPortBlockTag", cellAudioGetPortBlockTag);
    register_import(m, "cellAudioSetNotifyEventQueue", cellAudioSetNotifyEventQueue);
    register_import(m, "cellAudioRemoveNotifyEventQueue", cellAudioRemoveNotifyEventQueue);
}

} // namespace rfom::hle
