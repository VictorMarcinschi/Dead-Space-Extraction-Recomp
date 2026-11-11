// libvdec / cellAdec: the video (H.264) and audio (AC3) decoders used by the
// game's movie player.
//
// Access units are queued, a decoder thread consumes them and reports AUDONE / PICOUT
// (PCMOUT) / SEQDONE through the game's callback, and pictures / PCM blocks wait in an
// output queue until the game fetches them. Decoding uses Windows' Media Foundation
// decoders (media_decode.cpp): H.264 pictures come out in display order with the PTS of
// their access unit; AC3 is decoded to float, downmixed to the layout the game asked for
// and delivered in 1536-sample blocks. Without a system decoder the old "null" output
// remains: black pictures at the stream's size, silent PCM.
#include "modules.hpp"
#include "media_decode.hpp"
#include <rfom/lv2.hpp>
#include <algorithm>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace rfom::hle {

namespace {

using namespace lv2;

constexpr u32 kMaxPending = 4;  // decoded outputs waiting for the game before the decoder blocks

// --- Bit reader for H.264 headers ------------------------------------------------------------
struct BitReader {
    std::vector<u8> d;
    size_t pos = 0;
    u32 bit() { if (pos >= d.size() * 8) return 0; u32 b = (d[pos / 8] >> (7 - pos % 8)) & 1; pos++; return b; }
    u32 bits(int n) { u32 v = 0; while (n--) v = (v << 1) | bit(); return v; }
    u32 ue() { int z = 0; while (!bit() && z < 32) z++; return z ? ((1u << z) - 1 + bits(z)) : 0; }
    s32 se() { u32 v = ue(); return (v & 1) ? s32((v + 1) / 2) : -s32(v / 2); }
};

// Finds the first SPS in an Annex-B access unit and returns the cropped frame size.
bool parse_sps(const u8* p, u32 n, u16& w, u16& h) {
    for (u32 i = 0; i + 4 < n; i++) {
        if (!(p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1)) continue;
        if ((p[i + 3] & 0x1F) != 7) continue;
        BitReader r;
        for (u32 k = i + 4; k < n; k++) {  // strip emulation prevention bytes
            if (k + 2 < n && p[k] == 0 && p[k + 1] == 0 && p[k + 2] == 3) { r.d.push_back(0); r.d.push_back(0); k += 2; continue; }
            if (k + 2 < n && p[k] == 0 && p[k + 1] == 0 && p[k + 2] == 1) break;
            r.d.push_back(p[k]);
        }
        u32 profile = r.bits(8);
        r.bits(16);  // constraint flags, level
        r.ue();      // seq_parameter_set_id
        u32 chroma = 1;
        if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 ||
            profile == 86 || profile == 118 || profile == 128) {
            chroma = r.ue();
            if (chroma == 3) r.bit();
            r.ue();
            r.ue();
            r.bit();
            if (r.bit()) return false;  // scaling matrices: not expected in these streams
        }
        r.ue();  // log2_max_frame_num_minus4
        u32 poc = r.ue();
        if (poc == 0) r.ue();
        else if (poc == 1) {
            r.bit();
            r.se();
            r.se();
            u32 cycle = r.ue();
            for (u32 k = 0; k < cycle && k < 256; k++) r.se();
        }
        r.ue();  // max_num_ref_frames
        r.bit();
        u32 wmb = r.ue() + 1, hmu = r.ue() + 1, frame_mbs_only = r.bit();
        if (!frame_mbs_only) r.bit();
        r.bit();
        u32 cl = 0, cr = 0, ct = 0, cb = 0;
        if (r.bit()) { cl = r.ue(); cr = r.ue(); ct = r.ue(); cb = r.ue(); }
        u32 sx = chroma == 0 || chroma == 3 ? 1 : 2, sy = (chroma == 1 ? 2 : 1) * (2 - frame_mbs_only);
        w = u16(wmb * 16 - (cl + cr) * sx);
        h = u16((2 - frame_mbs_only) * hmu * 16 - (ct + cb) * sy);
        return w && h;
    }
    return false;
}

// --- Shared decoder plumbing -------------------------------------------------------------------
struct Output {
    u32 pts_hi, pts_lo, dts_hi, dts_lo;
    u64 user_data;
    u32 au_addr, au_size;
    u32 au_info;  // guest CellAdecAuInfo / CellVdecAuInfo passed to DecodeAu
    u32 submitter = 0;     // PPU thread that called DecodeAu
    u64 submit_seq = 0;    // its blocking-call count at that time
};

struct Decoder {
    bool video;
    u32 handle;
    u32 cb_func, cb_arg;
    std::mutex m;
    std::condition_variable cv;
    struct Job { enum { Start, Au, End, Close } kind; Output au; };
    std::deque<Job> jobs;
    std::deque<Output> out;
    // video
    u16 width = 0, height = 0;
    u32 pic_item = 0, avc_info = 0;
    // audio: the stream's layout (from the AC3 header) and the output the game asked for
    u32 codec = 0;
    u32 channels = 2, rate = 48000;
    u32 fscod = 0, frmsizecod = 0, acmod = 7, lfe = 1;
    u32 word_size = 1;       // CellAdecParamAc3.wordSize: 0 = int16, 1 = float
    u32 out_channels = 0;    // from outputMode + outLfeOn; 0 = the stream's own layout
    u32 out_mode = 0;
    u32 pcm_item = 0, pcm_info = 0, pcm_buf = 0;
    u32 pcm_handle = 1;
    PPUContext ctx{};
    // real decoding (outputs below are parallel to `out`)
    std::unique_ptr<media::H264Decoder> h264;
    std::unique_ptr<media::Ac3Decoder> ac3;
    bool decoder_failed = false;
    std::map<s64, Output> au_by_time;     // video: access units by the sample time given to the decoder
    s64 next_time = 0;
    std::deque<media::Picture> pictures;  // video outputs (empty picture: black)
    std::vector<float> pcm_fifo;          // audio: decoded samples not yet in a block
    std::deque<std::vector<float>> pcm_blocks;
};

std::mutex g_mutex;
std::map<u32, std::shared_ptr<Decoder>> g_decoders;
u32 g_next_handle = 0x00050001;
u32 g_next_cb_thread = 0x01FF0100;

std::shared_ptr<Decoder> find(u32 h) {
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_decoders.find(h);
    return it == g_decoders.end() ? nullptr : it->second;
}

void callback(Decoder& d, u32 msg, s32 data) {
    d.ctx.r[3] = d.handle;
    d.ctx.r[4] = msg;
    d.ctx.r[5] = u64(s64(data));
    d.ctx.r[6] = d.cb_arg;
    call_guest_opd(d.ctx, d.cb_func);
}

// Inspects an access unit before "decoding": stream parameters for the null outputs.
u32 decode(Decoder& d, const Output& au) {
    u8* base = mem::base();
    if (d.video) {
        u16 w, h;
        if (au.au_size && parse_sps(base + au.au_addr, au.au_size, w, h) && (w != d.width || h != d.height)) {
            d.width = w;
            d.height = h;
            log(Log::Info, "vdec %08X: H.264 stream %ux%u (null decoder: black pictures)", d.handle, w, h);
        }
        return d.width ? 1 : 0;  // one picture per access unit once the size is known
    }
    // AC3: count sync frames; take the layout from the first header.
    static const u32 kAcmodChannels[8] = {2, 1, 2, 3, 3, 4, 4, 5};
    const u8* p = base + au.au_addr;
    u32 frames = 0;
    for (u32 i = 0; i + 7 < au.au_size; i++) {
        if (p[i] != 0x0B || p[i + 1] != 0x77) continue;
        u32 fscod = p[i + 4] >> 6, frmsizecod = p[i + 4] & 0x3F;
        if (fscod == 3 || frmsizecod > 37) continue;
        u32 acmod = p[i + 6] >> 5;
        // lfeon follows acmod after optional 2-bit fields
        u32 bitpos = 3 + ((acmod & 1) && acmod != 1 ? 2 : 0) + ((acmod & 4) ? 2 : 0) + (acmod == 2 ? 2 : 0);
        u32 lfe = (u32(p[i + 6]) << 8 | p[i + 7]) >> (15 - (bitpos + 0)) & 1;
        u32 ch = kAcmodChannels[acmod] + lfe;
        u32 rate = fscod == 0 ? 48000 : fscod == 1 ? 44100 : 32000;
        d.fscod = fscod;
        d.frmsizecod = frmsizecod;
        d.acmod = acmod;
        d.lfe = lfe;
        if (ch != d.channels || rate != d.rate) {
            d.channels = ch;
            d.rate = rate;
            log(Log::Info, "adec %08X: AC3 stream %u channels, %u Hz (null decoder: silence)", d.handle, ch, rate);
        }
        frames++;
        static const u16 kFrameWords48[38] = {64, 64, 80, 80, 96, 96, 112, 112, 128, 128, 160, 160, 192, 192, 224, 224, 256, 256, 320,
                                              320, 384, 384, 448, 448, 512, 512, 640, 640, 768, 768, 896, 896, 1024, 1024, 1152, 1152, 1280, 1280};
        if (fscod == 0) i += 2 * kFrameWords48[frmsizecod] - 1;
    }
    return frames ? frames : 1;
}

constexpr u32 kAc3Samples = 1536;
constexpr u32 CELL_ADEC_TYPE_AC3 = 2;
constexpr u32 kPcmItemSize = 48, kAc3InfoSize = 80, kMaxPcmBytes = kAc3Samples * 8 * 4;
// PCM layout of the delivered blocks: what the game requested in cellAdecStartSeq,
// else the stream's own channel count. RFOM_ADEC_STEREO=1 forces stereo for experiments.
u32 pcm_channels(const Decoder& d) {
    static const bool stereo = [] { const char* e = std::getenv("RFOM_ADEC_STEREO"); return e && *e == '1'; }();
    return stereo ? 2 : d.out_channels ? d.out_channels : d.channels;
}
u32 pcm_bytes(const Decoder& d) { return kAc3Samples * pcm_channels(d) * (d.word_size == 0 ? 2 : 4); }

// Hands one output to the game: waits while kMaxPending outputs are unfetched (back-pressure).
template <class F> void deliver(Decoder& d, const Output& o, F&& store) {
    {
        std::unique_lock<std::mutex> lk(d.m);
        d.cv.wait(lk, [&] { return d.out.size() < kMaxPending || (!d.jobs.empty() && d.jobs.front().kind == Decoder::Job::Close); });
        d.out.push_back(o);
        store();
    }
    callback(d, 1, CELL_OK);  // PICOUT / PCMOUT
}

void deliver_pictures(Decoder& d, std::vector<media::Picture>& pics) {
    for (media::Picture& p : pics) {
        auto it = d.au_by_time.find(p.time);
        Output o = it != d.au_by_time.end() ? it->second : Output{};
        if (it != d.au_by_time.end()) d.au_by_time.erase(it);
        deliver(d, o, [&] { d.pictures.push_back(std::move(p)); });
    }
    pics.clear();
}

void decoder_thread(std::shared_ptr<Decoder> d) {
    set_crash_context(&d->ctx);
    prof::thread_begin("codec decoder");
    u8* base = mem::base();
    for (;;) {
        Decoder::Job job;
        {
            std::unique_lock<std::mutex> lk(d->m);
            d->cv.wait(lk, [&] { return !d->jobs.empty(); });
            job = d->jobs.front();
            d->jobs.pop_front();
        }
        if (job.kind == Decoder::Job::Close) break;
        if (job.kind == Decoder::Job::Start) continue;
        if (job.kind == Decoder::Job::End) {
            if (d->h264) {
                std::vector<media::Picture> pics;
                d->h264->drain(pics);
                deliver_pictures(*d, pics);
            }
            callback(*d, d->video ? 2 : 3, CELL_OK);  // SEQDONE
            continue;
        }
        // A real decoder takes time: let the submitting thread reach its next wait first.
        if (job.au.submitter) ppu_thread_wait_blocked(job.au.submitter, job.au.submit_seq, 5000);
        u32 n = decode(*d, job.au);  // stream parameters (and the null decoder's output count)
        const u8* data = base + job.au.au_addr;
        if (d->video) {
            if (!d->h264 && !d->decoder_failed && d->width) {
                d->h264 = media::H264Decoder::create();
                d->decoder_failed = !d->h264;
                if (d->decoder_failed) log(Log::Warn, "vdec %08X: no H.264 decoder: pictures stay black", d->handle);
            }
            // vdec reports the AU as consumed before its pictures come out
            if (d->h264) {
                std::vector<media::Picture> pics;
                s64 t = d->next_time++;
                d->au_by_time[t] = job.au;
                d->h264->decode(data, job.au.au_size, t, pics);
                callback(*d, 0, CELL_OK);  // AUDONE
                deliver_pictures(*d, pics);
            } else {
                callback(*d, 0, CELL_OK);
                for (u32 k = 0; k < n; k++) deliver(*d, job.au, [&] { d->pictures.push_back({}); });
            }
            continue;
        }
        // adec delivers the PCM first and then releases the AU (msgData = its AU info)
        u32 ch = pcm_channels(*d), block = kAc3Samples * ch;
        if (!d->ac3 && !d->decoder_failed) {
            d->ac3 = media::Ac3Decoder::create(ch, d->rate);
            d->decoder_failed = !d->ac3;
            if (d->decoder_failed) log(Log::Warn, "adec %08X: no AC3 decoder: silence", d->handle);
        }
        if (d->ac3) {
            size_t before = d->pcm_fifo.size();
            d->ac3->decode(data, job.au.au_size, d->pcm_fifo);
            if (static bool logged = false; !logged && d->pcm_fifo.size() > before) {
                float peak = 0;
                for (size_t i = before; i < d->pcm_fifo.size(); i++) peak = std::max(peak, std::fabs(d->pcm_fifo[i]));
                logged = true;
                log(Log::Info, "adec %08X: AC3 decoded with liba52 (%zu samples from the first frames, peak %.3f)", d->handle, d->pcm_fifo.size() - before, peak);
            }
            while (d->pcm_fifo.size() >= block) {
                std::vector<float> b(d->pcm_fifo.begin(), d->pcm_fifo.begin() + block);
                d->pcm_fifo.erase(d->pcm_fifo.begin(), d->pcm_fifo.begin() + block);
                deliver(*d, job.au, [&] { d->pcm_blocks.push_back(std::move(b)); });
            }
        } else {
            for (u32 k = 0; k < n; k++) deliver(*d, job.au, [&] { d->pcm_blocks.push_back({}); });
        }
        callback(*d, 0, s32(job.au.au_info));  // AUDONE
    }
    clear_crash_context();
}
std::shared_ptr<Decoder> open_decoder(bool video, u32 cb, u8* base) {
    auto d = std::make_shared<Decoder>();
    d->video = video;
    d->cb_func = read_be32(base + cb);
    d->cb_arg = read_be32(base + cb + 4);
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        d->handle = g_next_handle++;
        init_callback_context(d->ctx, g_next_cb_thread++, 0x10000, video ? "vdec" : "adec");
        g_decoders[d->handle] = d;
    }
    std::thread(decoder_thread, d).detach();
    return d;
}

void push(Decoder& d, Decoder::Job j) {
    std::lock_guard<std::mutex> lk(d.m);
    d.jobs.push_back(j);
    d.cv.notify_all();
}

void close_decoder(u32 h) {
    auto d = find(h);
    if (!d) return;
    push(*d, {Decoder::Job::Close, {}});
    std::lock_guard<std::mutex> lk(g_mutex);
    g_decoders.erase(h);
}

// --- libvdec -------------------------------------------------------------------------------------
constexpr u32 CELL_VDEC_ERROR_ARG = 0x80610101, CELL_VDEC_ERROR_EMPTY = 0x80610104;
enum : u32 { VDEC_ARGB32 = 0, VDEC_RGBA32 = 1, VDEC_UYVY422 = 2, VDEC_YUV420_PLANAR = 3 };

// cellVdecQueryAttr(CellVdecType*, CellVdecAttr* {u32 memSize, u8 cmdDepth, u32 verUpper, u32 verLower})
void cellVdecQueryAttr(PPUContext& ctx, u8* base) {
    u32 type = u32(ctx.r[3]), attr = u32(ctx.r[4]);
    if (!type || !attr) { ctx.r[3] = CELL_VDEC_ERROR_ARG; return; }
    st32(base, attr + 0, 4 * 1024 * 1024);
    st8(base, attr + 4, 4);
    st32(base, attr + 8, 0x04840010);
    st32(base, attr + 12, 0x00280000);
    ctx.r[3] = CELL_OK;
}

// cellVdecOpen(CellVdecType*, CellVdecResource*, CellVdecCb*, u32* handle)
void cellVdecOpen(PPUContext& ctx, u8* base) {
    u32 type = u32(ctx.r[3]), res = u32(ctx.r[4]), cb = u32(ctx.r[5]), out = u32(ctx.r[6]);
    if (!type || !res || !cb || !out) { ctx.r[3] = CELL_VDEC_ERROR_ARG; return; }
    auto d = open_decoder(true, cb, base);
    d->pic_item = user_alloc(80 + 312, 16);
    d->avc_info = d->pic_item + 80;
    st32(base, out, d->handle);
    log(Log::Info, "cellVdecOpen: codec %d, memory %08X+0x%X -> handle %08X", s32(ld32(base, type)), ld32(base, res),
        ld32(base, res + 4), d->handle);
    ctx.r[3] = CELL_OK;
}

// The Ex forms (Killzone 2): CellVdecTypeEx {u32 codecType, CellVdecAvcSpecificInfo* codecSpecificInfo} has the
// codec where CellVdecType has it; CellVdecResourceEx starts {u32 totalMemSize, u32 startAddr, ...} and adds the
// SPURS resource. Neither is read beyond that, so they are the plain functions. The decoder is H.264 only.
constexpr u32 CELL_VDEC_CODEC_TYPE_AVC = 1;
void warn_vdec_codec(const char* what, u32 codec) {
    if (codec != CELL_VDEC_CODEC_TYPE_AVC) log(Log::Warn, "%s: codec type %u (only H.264 / AVC is decoded)", what, codec);
}
void cellVdecQueryAttrEx(PPUContext& ctx, u8* base) {
    if (u32(ctx.r[3])) warn_vdec_codec("cellVdecQueryAttrEx", ld32(base, u32(ctx.r[3])));
    cellVdecQueryAttr(ctx, base);
}
void cellVdecOpenEx(PPUContext& ctx, u8* base) {
    if (u32(ctx.r[3])) warn_vdec_codec("cellVdecOpenEx", ld32(base, u32(ctx.r[3])));
    cellVdecOpen(ctx, base);
}
// cellVdecSetFrameRate(handle, CellVdecFrameRate): pictures keep their access units' time stamps here.
void cellVdecSetFrameRate(PPUContext& ctx, u8*) {
    if (!find(u32(ctx.r[3]))) { ctx.r[3] = CELL_VDEC_ERROR_ARG; return; }
    log(Log::Info, "cellVdecSetFrameRate(%08X, %u)", u32(ctx.r[3]), u32(ctx.r[4]));
    ctx.r[3] = CELL_OK;
}

void cellVdecClose(PPUContext& ctx, u8*) { close_decoder(u32(ctx.r[3])); ctx.r[3] = CELL_OK; }
void cellVdecStartSeq(PPUContext& ctx, u8*) {
    auto d = find(u32(ctx.r[3]));
    if (!d) { ctx.r[3] = CELL_VDEC_ERROR_ARG; return; }
    push(*d, {Decoder::Job::Start, {}});
    ctx.r[3] = CELL_OK;
}
void cellVdecEndSeq(PPUContext& ctx, u8*) {
    auto d = find(u32(ctx.r[3]));
    if (!d) { ctx.r[3] = CELL_VDEC_ERROR_ARG; return; }
    push(*d, {Decoder::Job::End, {}});
    ctx.r[3] = CELL_OK;
}

// cellVdecDecodeAu(handle, mode, CellVdecAuInfo* {startAddr, size, pts{hi,lo}, dts{hi,lo}, u64 userData, u64 codecSpecific})
void cellVdecDecodeAu(PPUContext& ctx, u8* base) {
    auto d = find(u32(ctx.r[3]));
    u32 au = u32(ctx.r[5]);
    if (!d || !au) { ctx.r[3] = CELL_VDEC_ERROR_ARG; return; }
    Output o{ld32(base, au + 8), ld32(base, au + 12), ld32(base, au + 16), ld32(base, au + 20), ld64(base, au + 24),
             ld32(base, au), ld32(base, au + 4), au, ctx.thread_id, ppu_thread_block_seq(ctx.thread_id)};
    push(*d, {Decoder::Job::Au, o});
    ctx.r[3] = CELL_OK;
}

// cellVdecGetPicItem(handle, CellVdecPicItem** item)
void cellVdecGetPicItem(PPUContext& ctx, u8* base) {
    auto d = find(u32(ctx.r[3]));
    u32 pp = u32(ctx.r[4]);
    if (!d || !pp) { ctx.r[3] = CELL_VDEC_ERROR_ARG; return; }
    Output o;
    {
        std::lock_guard<std::mutex> lk(d->m);
        if (d->out.empty()) { ctx.r[3] = CELL_VDEC_ERROR_EMPTY; return; }
        o = d->out.front();
    }
    u32 it = d->pic_item, info = d->avc_info;
    std::memset(base + it, 0, 80 + 312);
    st32(base, it + 0, 1);  // codec type: AVC
    st32(base, it + 4, 0);
    st32(base, it + 8, u32(d->width) * d->height * 3 / 2);
    st8(base, it + 12, 1);  // one AU
    st32(base, it + 16, o.pts_hi);
    st32(base, it + 20, o.pts_lo);
    st32(base, it + 24, 0xFFFFFFFF);
    st32(base, it + 28, 0xFFFFFFFF);
    st32(base, it + 32, o.dts_hi);
    st32(base, it + 36, o.dts_lo);
    st32(base, it + 40, 0xFFFFFFFF);
    st32(base, it + 44, 0xFFFFFFFF);
    st64(base, it + 48, o.user_data);
    st32(base, it + 72, info);
    // CellVdecAvcInfo
    st16(base, info + 0, d->width);
    st16(base, info + 2, d->height);
    st8(base, info + 6, 1);      // idrPictureFlag
    st8(base, info + 19, 1);     // frame_mbs_only_flag
    st8(base, info + 28, 0x83);  // frameRateCode: 29.97
    st32(base, pp, it);
    ctx.r[3] = CELL_OK;
}

// NV12 picture -> the format the game asked for: YUV420 planar (Y, U, V), UYVY 4:2:2, or ARGB /
// RGBA bytes (limited-range YUV with the BT.601 or BT.709 matrix).
void convert_picture(const media::Picture& pic, u32 type, u32 matrix, u8 alpha, u8* p) {
    u32 w = pic.width, h = pic.height;
    const u8* Y = pic.nv12.data();
    const u8* UV = Y + size_t(w) * h;
    if (type == VDEC_YUV420_PLANAR) {
        std::memcpy(p, Y, size_t(w) * h);
        u8 *U = p + size_t(w) * h, *V = U + size_t(w / 2) * (h / 2);
        for (u32 y = 0; y < h / 2; y++)
            for (u32 x = 0; x < w / 2; x++) {
                U[y * (w / 2) + x] = UV[y * w + 2 * x];
                V[y * (w / 2) + x] = UV[y * w + 2 * x + 1];
            }
        return;
    }
    if (type == VDEC_UYVY422) {
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x += 2) {
                const u8* c = UV + (y / 2) * w + x;
                u8* o = p + (size_t(y) * w + x) * 2;
                o[0] = c[0];
                o[1] = Y[y * w + x];
                o[2] = c[1];
                o[3] = Y[y * w + x + 1];
            }
        return;
    }
    // fixed point (x 1024): R = Y' + rv V', G = Y' - gu U' - gv V', B = Y' + bu U'
    const s32 ky = 1192;
    s32 rv, gu, gv, bu;
    if (matrix) rv = 1836, gu = 218, gv = 546, bu = 2163;   // BT.709
    else rv = 1634, gu = 401, gv = 832, bu = 2066;          // BT.601
    bool argb = type == VDEC_ARGB32;
    for (u32 y = 0; y < h; y++) {
        const u8* yr = Y + size_t(y) * w;
        const u8* cr = UV + size_t(y / 2) * w;
        u8* o = p + size_t(y) * w * 4;
        for (u32 x = 0; x < w; x++, o += 4) {
            s32 yy = (s32(yr[x]) - 16) * ky, u = s32(cr[x & ~1u]) - 128, v = s32(cr[x | 1u]) - 128;
            auto clamp8 = [](s32 c) { c = (c + 512) >> 10; return u8(c < 0 ? 0 : c > 255 ? 255 : c); };
            u8 r = clamp8(yy + rv * v), g = clamp8(yy - gu * u - gv * v), b = clamp8(yy + bu * u);
            if (argb) { o[0] = alpha; o[1] = r; o[2] = g; o[3] = b; }
            else { o[0] = r; o[1] = g; o[2] = b; o[3] = alpha; }
        }
    }
}

// cellVdecGetPicture(handle, CellVdecPicFormat* {formatType, colorMatrixType, u8 alpha}, u8* outBuff)
void cellVdecGetPicture(PPUContext& ctx, u8* base) {
    auto d = find(u32(ctx.r[3]));
    u32 fmt = u32(ctx.r[4]), outb = u32(ctx.r[5]);
    if (!d || !fmt) { ctx.r[3] = CELL_VDEC_ERROR_ARG; return; }
    media::Picture pic;
    {
        std::lock_guard<std::mutex> lk(d->m);
        if (d->out.empty()) { ctx.r[3] = CELL_VDEC_ERROR_EMPTY; return; }
        d->out.pop_front();
        if (!d->pictures.empty()) { pic = std::move(d->pictures.front()); d->pictures.pop_front(); }
        d->cv.notify_all();
    }
    if (outb) {
        u32 type = ld32(base, fmt), matrix = ld32(base, fmt + 4), w = d->width, h = d->height;
        u8 alpha = ld8(base, fmt + 8);
        u8* p = base + outb;
        static bool logged = false;
        if (!logged) {
            logged = true;
            log(Log::Info, "cellVdecGetPicture: format %u, colour matrix %s, alpha %u", type, matrix ? "BT.709" : "BT.601", alpha);
        }
        if (!pic.nv12.empty()) {
            convert_picture(pic, type, matrix, alpha, p);
        } else if (type == VDEC_YUV420_PLANAR) {
            std::memset(p, 16, w * h);
            std::memset(p + w * h, 128, w * h / 2);
        } else if (type == VDEC_UYVY422) {
            for (u32 i = 0; i < w * h / 2; i++) { p[4 * i] = 128; p[4 * i + 1] = 16; p[4 * i + 2] = 128; p[4 * i + 3] = 16; }
        } else {
            std::memset(p, 0, w * h * 4);
            for (u32 i = 0; i < w * h; i++) p[4 * i + (type == VDEC_ARGB32 ? 0 : 3)] = alpha;
        }
    }
    ctx.r[3] = CELL_OK;
}

// --- cellAdec --------------------------------------------------------------------------------------
constexpr u32 CELL_ADEC_ERROR_ARG = 0x80610003, CELL_ADEC_ERROR_EMPTY = 0x80610005;

// cellAdecQueryAttr(CellAdecType*, CellAdecAttr* {u32 workMemSize, u32 verUpper, u32 verLower})
void cellAdecQueryAttr(PPUContext& ctx, u8* base) {
    u32 type = u32(ctx.r[3]), attr = u32(ctx.r[4]);
    if (!type || !attr) { ctx.r[3] = CELL_ADEC_ERROR_ARG; return; }
    st32(base, attr + 0, 4 * 1024 * 1024);
    st32(base, attr + 4, 0x00010000);
    st32(base, attr + 8, 0x00000000);
    ctx.r[3] = CELL_OK;
}

// cellAdecOpen(CellAdecType*, CellAdecResource*, CellAdecCb*, u32* handle)
void cellAdecOpen(PPUContext& ctx, u8* base) {
    u32 type = u32(ctx.r[3]), res = u32(ctx.r[4]), cb = u32(ctx.r[5]), out = u32(ctx.r[6]);
    if (!type || !res || !cb || !out) { ctx.r[3] = CELL_ADEC_ERROR_ARG; return; }
    auto d = open_decoder(false, cb, base);
    d->codec = ld32(base, type);
    d->pcm_item = user_alloc(kPcmItemSize + kAc3InfoSize, 16);
    d->pcm_info = d->pcm_item + kPcmItemSize;
    d->pcm_buf = user_alloc(kMaxPcmBytes, 128);
    std::memset(base + d->pcm_buf, 0, kMaxPcmBytes);
    st32(base, out, d->handle);
    log(Log::Info, "cellAdecOpen: codec %d, memory %08X+0x%X -> handle %08X", s32(ld32(base, type)), ld32(base, res + 4),
        ld32(base, res), d->handle);
    ctx.r[3] = CELL_OK;
}
// cellAdecOpenEx (Killzone 2): CellAdecResourceEx starts like CellAdecResource {u32 totalMemSize, u32 startAddr}
// and adds the SPURS resource; the decoder is AC3 only.
void cellAdecOpenEx(PPUContext& ctx, u8* base) {
    if (u32(ctx.r[3]) && ld32(base, u32(ctx.r[3])) != CELL_ADEC_TYPE_AC3)
        log(Log::Warn, "cellAdecOpenEx: codec type %u (only AC3 is decoded)", ld32(base, u32(ctx.r[3])));
    cellAdecOpen(ctx, base);
}
void cellAdecClose(PPUContext& ctx, u8*) { close_decoder(u32(ctx.r[3])); ctx.r[3] = CELL_OK; }
// cellAdecStartSeq(handle, param*): for AC3, CellAdecParamAc3 with byte-sized enums:
//   u8 wordSize 0, u8 outputMode 1, u8 outLfeOn 2, float drcCut 4, float drcBoost 8,
//   u8 compressionMode 12, numberOfChannels 13, stereoMode 14, dualmonoMode 15,
//   u8 karaokeCapableMode 16, float pcmScaleFactor 20, s32 channelPointer0..5 24..44
void cellAdecStartSeq(PPUContext& ctx, u8* base) {
    auto d = find(u32(ctx.r[3]));
    u32 param = u32(ctx.r[4]);
    if (!d) { ctx.r[3] = CELL_ADEC_ERROR_ARG; return; }
    if (d->codec == CELL_ADEC_TYPE_AC3 && param) {
        static const u32 kModeChannels[8] = {0, 1, 2, 3, 3, 4, 4, 5};
        u32 word = ld8(base, param), mode = ld8(base, param + 1), lfe = ld8(base, param + 2);
        std::lock_guard<std::mutex> lk(d->m);
        d->word_size = word;
        d->out_mode = mode;
        d->out_channels = mode < 8 && kModeChannels[mode] ? kModeChannels[mode] + (lfe ? 1 : 0) : 0;
        log(Log::Info, "cellAdecStartSeq %08X: AC3 output %s, mode %u, LFE %u -> %u channels", d->handle,
            word == 0 ? "int16" : "float", mode, lfe, d->out_channels);
    }
    push(*d, {Decoder::Job::Start, {}});
    ctx.r[3] = CELL_OK;
}
void cellAdecEndSeq(PPUContext& ctx, u8*) {
    auto d = find(u32(ctx.r[3]));
    if (!d) { ctx.r[3] = CELL_ADEC_ERROR_ARG; return; }
    push(*d, {Decoder::Job::End, {}});
    ctx.r[3] = CELL_OK;
}
// cellAdecDecodeAu(handle, CellAdecAuInfo* {startAddr, size, pts{hi,lo}, u64 userData})
void cellAdecDecodeAu(PPUContext& ctx, u8* base) {
    auto d = find(u32(ctx.r[3]));
    u32 au = u32(ctx.r[4]);
    if (!d || !au) { ctx.r[3] = CELL_ADEC_ERROR_ARG; return; }
    Output o{ld32(base, au + 8), ld32(base, au + 12), 0, 0, ld64(base, au + 16), ld32(base, au), ld32(base, au + 4), au,
             ctx.thread_id, ppu_thread_block_seq(ctx.thread_id)};
    push(*d, {Decoder::Job::Au, o});
    ctx.r[3] = CELL_OK;
}
// cellAdecGetPcmItem(handle, CellAdecPcmItem** item). CellAdecPcmItem (48 bytes):
//   pcmHandle 0, status 4, startAddr 8, size 12, pcmAttr {bsiInfo*} 16,
//   auInfo {startAddr 24, size 28, pts {upper 32, lower 36}, u64 userData 40}
// bsiInfo points to CellAdecAc3Info for AC3: codecType 0, versionInfo 4, totalCallCarryRun 8,
//   totalCallNum 12, bitrateValue 16, pcmSize 20, esSizeBit 24, errorCode 28, libInfoFlag 32,
//   validity 33, channelValue 34, fsIndex 35, outputQuantization 36, outputChannel 37, monoFlag 38,
//   bsi[2] 40, frmSizeCod 48 (u16), acmod 50, lfeOn 51, ...
void cellAdecGetPcmItem(PPUContext& ctx, u8* base) {
    auto d = find(u32(ctx.r[3]));
    u32 pp = u32(ctx.r[4]);
    if (!d || !pp) { ctx.r[3] = CELL_ADEC_ERROR_ARG; return; }
    Output o;
    {
        std::lock_guard<std::mutex> lk(d->m);
        if (d->out.empty()) { ctx.r[3] = CELL_ADEC_ERROR_EMPTY; return; }
        o = d->out.front();
    }
    static const u16 kAc3Kbps[19] = {32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512, 576, 640};
    u32 it = d->pcm_item, info = d->pcm_info, bytes = pcm_bytes(*d), n = d->pcm_handle++;
    std::memset(base + it, 0, kPcmItemSize + kAc3InfoSize);
    st32(base, it + 0, n);
    st32(base, it + 4, CELL_OK);
    st32(base, it + 8, d->pcm_buf);
    st32(base, it + 12, bytes);
    st32(base, it + 16, info);
    st32(base, it + 24, o.au_addr);
    st32(base, it + 28, o.au_size);
    st32(base, it + 32, o.pts_hi);
    st32(base, it + 36, o.pts_lo);
    st64(base, it + 40, o.user_data);
    st32(base, info + 0, d->codec);
    st32(base, info + 12, n);
    st32(base, info + 16, u32(kAc3Kbps[std::min<u32>(d->frmsizecod / 2, 18)]) * 1000);
    st32(base, info + 20, bytes);
    st32(base, info + 24, o.au_size * 8);
    st8(base, info + 34, u8(pcm_channels(*d)));
    st8(base, info + 35, u8(d->fscod));
    st8(base, info + 36, u8(d->word_size));
    st8(base, info + 37, u8(d->out_mode));
    st16(base, info + 48, u16(d->frmsizecod));
    st8(base, info + 50, u8(d->acmod));
    st8(base, info + 51, u8(d->lfe));
    st32(base, pp, it);
    ctx.r[3] = CELL_OK;
}
// cellAdecGetPcm(handle, float* outBuffer)
void cellAdecGetPcm(PPUContext& ctx, u8* base) {
    auto d = find(u32(ctx.r[3]));
    u32 outb = u32(ctx.r[4]);
    if (!d) { ctx.r[3] = CELL_ADEC_ERROR_ARG; return; }
    std::vector<float> block;
    {
        std::lock_guard<std::mutex> lk(d->m);
        if (d->out.empty()) { ctx.r[3] = CELL_ADEC_ERROR_EMPTY; return; }
        d->out.pop_front();
        if (!d->pcm_blocks.empty()) { block = std::move(d->pcm_blocks.front()); d->pcm_blocks.pop_front(); }
        d->cv.notify_all();
    }
    if (outb) {
        u32 n = kAc3Samples * pcm_channels(*d);
        u8* p = base + outb;
        if (block.size() < n) std::memset(p, 0, pcm_bytes(*d));
        else if (d->word_size == 0)  // big-endian int16
            for (u32 i = 0; i < n; i++) {
                float f = std::clamp(block[i], -1.0f, 1.0f) * 32767.0f;
                write_be16(p + 2 * i, u16(s16(f)));
            }
        else  // big-endian float
            for (u32 i = 0; i < n; i++) write_be32(p + 4 * i, std::bit_cast<u32>(block[i]));
    }
    ctx.r[3] = CELL_OK;
}

} // namespace

void register_cell_codec() {
    const char* v = "libvdec";
    register_import(v, "cellVdecQueryAttr", cellVdecQueryAttr);
    register_import(v, "cellVdecOpen", cellVdecOpen);
    register_import(v, "cellVdecQueryAttrEx", cellVdecQueryAttrEx);
    register_import(v, "cellVdecOpenEx", cellVdecOpenEx);
    register_import(v, "cellVdecSetFrameRate", cellVdecSetFrameRate);
    register_import(v, "cellVdecClose", cellVdecClose);
    register_import(v, "cellVdecStartSeq", cellVdecStartSeq);
    register_import(v, "cellVdecEndSeq", cellVdecEndSeq);
    register_import(v, "cellVdecDecodeAu", cellVdecDecodeAu);
    register_import(v, "cellVdecGetPicItem", cellVdecGetPicItem);
    register_import(v, "cellVdecGetPicture", cellVdecGetPicture);
    const char* a = "cellAdec";
    register_import(a, "cellAdecQueryAttr", cellAdecQueryAttr);
    register_import(a, "cellAdecOpen", cellAdecOpen);
    register_import(a, "cellAdecOpenEx", cellAdecOpenEx);
    register_import(a, "cellAdecClose", cellAdecClose);
    register_import(a, "cellAdecStartSeq", cellAdecStartSeq);
    register_import(a, "cellAdecEndSeq", cellAdecEndSeq);
    register_import(a, "cellAdecDecodeAu", cellAdecDecodeAu);
    register_import(a, "cellAdecGetPcmItem", cellAdecGetPcmItem);
    register_import(a, "cellAdecGetPcm", cellAdecGetPcm);
}

} // namespace rfom::hle
