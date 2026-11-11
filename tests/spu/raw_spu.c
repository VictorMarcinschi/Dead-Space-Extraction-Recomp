// Raw SPU test program (driven by raw_spu_test.cpp through problem-state MMIO).
// Inbound mailbox commands:
//   1, ea, n : DMA n words from ea, reply with their sum (outbound mailbox), write
//              word*2+1 back to ea+256, return (crt0 then executes "stop 0x2001")
//   2        : spin forever (the host stops the SPU with SPU_RunCntl = 0)
//   3, ea    : getllar the line at ea, reply 1, wait for a go word (the host writes the line
//              meanwhile), putllc (must fail), then wait for the lock-line-reservation-lost
//              event (must already be pending) and reply atomic status << 16 | event status
#include <spu_mfcio.h>

typedef unsigned int u32;

static u32 buf[64] __attribute__((aligned(128)));
static u32 line[32] __attribute__((aligned(128)));

int raw_main(void) {
    u32 cmd = spu_read_in_mbox();
    if (cmd == 1) {
        u32 ea = spu_read_in_mbox(), n = spu_read_in_mbox();
        u32 bytes = (n * 4 + 15) & ~15u;
        mfc_get(buf, ea, bytes, 0, 0, 0);
        mfc_write_tag_mask(1);
        mfc_read_tag_status_all();
        u32 sum = 0;
        for (u32 i = 0; i < n; i++) {
            sum += buf[i];
            buf[i] = buf[i] * 2 + 1;
        }
        mfc_put(buf, ea + 256, bytes, 0, 0, 0);
        mfc_read_tag_status_all();
        spu_write_out_mbox(sum);
        return 0;
    }
    if (cmd == 2) {
        volatile u32 x = 0;
        for (;;) x++;
    }
    if (cmd == 3) {
        u32 ea = spu_read_in_mbox();
        mfc_getllar(line, ea, 0, 0);
        mfc_read_atomic_status();
        spu_write_out_mbox(1);
        spu_read_in_mbox();  // go: the host has written the line
        line[0] += 1;
        mfc_putllc(line, ea, 0, 0);
        u32 st = mfc_read_atomic_status();
        spu_writech(SPU_WrEventMask, MFC_LLR_LOST_EVENT);
        u32 ev = spu_readch(SPU_RdEventStat);
        spu_writech(SPU_WrEventAck, ev);
        spu_write_out_mbox(st << 16 | ev);
        return 0;
    }
    return 0;
}
