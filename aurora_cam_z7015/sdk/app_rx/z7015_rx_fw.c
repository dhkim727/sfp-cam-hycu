/******************************************************************************
 * z7015_rx_fw.c  -  Z7015 RX 보드 수신 펌웨어 : Aurora RX -> S2MM -> DDR 프레임 버퍼 -> 호스트 (XDMA)
 *
 *   z7015_rx_test.c (패턴 검사) 대신 실제 수신에 쓴다. 비트스트림과 XSA 는 그대로다.
 *     - DDR 0x1000_0000 부터 2 MB 간격 프레임 버퍼 4 개를 돌려 쓴다 (rx_mailbox.h).
 *     - 프레임마다 길이, 종료 표시 (0xDEADBEEF), 링크 데이터 오류를 확인해 메일박스에 기록한다.
 *     - 호스트 앱 (host/xdma_rx_host.c) 이 XDMA 로 메일박스를 폴링해서 프레임을 가져간다.
 *       가져가지 않은 프레임이 4 개 차면 DMA 를 걸지 않는다 (ring full, 그동안 오는 프레임은 버려진다).
 *     - DMA 를 걸지 않았던 동안 수신 경로 (fifo_rx) 에 남은 데이터는 다음 수신 전에 비운다.
 *   인터럽트를 쓰지 않는다 (PS 폴링 + 호스트 폴링) -> BD 의 usr_irq_req 연결이 필요 없다.
 *
 *   Vitis 2025.2 : platform_rx (standalone, ps7_cortexa9_0)
 *                  소스 = 이 파일, include = aurora_cam_common.h, rx_mailbox.h (같은 sw 폴더)
 *                  app_rx 의 UserConfig.cmake 에서 USER_COMPILE_SOURCES 를 이 파일로 바꾸면 된다.
 *   실행 순서   : 이 펌웨어 -> 호스트 앱 -> ZCU104 트리거
 *   UART       : 프레임마다 1 줄, 프레임이 없으면 10 초마다 상태 1 줄
 ******************************************************************************/
#include <stddef.h>
#include "xparameters.h"
#include "xil_io.h"
#include "xil_cache.h"
#include "xil_mmu.h"
#include "xil_printf.h"
#include "xpseudo_asm.h"
#if defined(__has_include)
#if __has_include("xiltimer.h")
#include "xiltimer.h"
#endif
#endif
#ifndef COUNTS_PER_SECOND
#include "xtime_l.h"
#endif
#include "sleep.h"
#include "aurora_cam_common.h"
#include "rx_mailbox.h"

/* ---- base addresses : bd_z7015_rx.tcl 이 0x4040_0000 / 0x4120_0000 으로 고정 */
#if   defined(XPAR_AXI_DMA_0_BASEADDR)
#define DMA_BASE   XPAR_AXI_DMA_0_BASEADDR
#elif defined(XPAR_XAXIDMA_0_BASEADDR)
#define DMA_BASE   XPAR_XAXIDMA_0_BASEADDR
#else
#define DMA_BASE   0x40400000U
#endif
#if   defined(XPAR_AXI_GPIO_LINK_BASEADDR)
#define GPIO_BASE  XPAR_AXI_GPIO_LINK_BASEADDR
#elif defined(XPAR_XGPIO_0_BASEADDR)
#define GPIO_BASE  XPAR_XGPIO_0_BASEADDR
#else
#define GPIO_BASE  0x41200000U
#endif

/* ---- settings */
#define BUF_BYTES       (FRAME_BYTES + 256U)   /* 프레임보다 긴 수신을 잡아내기 위한 여유 */
#define TERM_WORD       0xDEADBEEFU            /* line_depacketizer 가 프레임을 중간에 닫을 때 붙이는 word */
#define SENTINEL        0xA5C35A3CU            /* 수신 경로 비우기 확인용 표시 */
#define ST_DATA_ERR     0x00000EC0U            /* sticky frame(6) crc(7) rx_seq(9) rx_len(10) rx_ovf(11) */
#define HEARTBEAT_MS    100U
#define IDLE_REPORT_MS  10000U
#define LINK_REPORT_MS  5000U
#define DRAIN_MS        20U
#define DRAIN_TRIES     8
#define MMU_SECTION     0x00100000U

_Static_assert(BUF_BYTES <= RXMB_BUF_STRIDE, "frame buffer stride too small");

/* 메일박스 필드 주소 */
#define MB(f)          ((UINTPTR)RXMB_BASE + (UINTPTR)offsetof(rxmb_t, f))
#define MB_SLOT(i, f)  ((UINTPTR)RXMB_BASE + (UINTPTR)offsetof(rxmb_t, slot) + \
                        (UINTPTR)(i) * (UINTPTR)sizeof(rxmb_slot_t) + (UINTPTR)offsetof(rxmb_slot_t, f))

typedef struct {
    u32   frames, ok, bad, ring_full, dma_errors, flushed, heartbeat;
    XTime t_boot, t_hb;
} fw_t;

typedef struct {
    u32 pending, seq, idx, bytes, fl, ls, sr;
} report_t;

static fw_t g;
static u32  g_ctrl = CTRL_RUN;                 /* GPIO2 shadow (BD default 0x1 = run) */

static inline void wr(UINTPTR a, u32 v) { Xil_Out32(a, v); }
static inline u32  rd(UINTPTR a)        { return Xil_In32(a); }

static u32 ms_since(XTime t0)
{
    XTime t;
    XTime_GetTime(&t);
    return (u32)(((u64)(t - t0) * 1000ULL) / (u64)COUNTS_PER_SECOND);
}

static u32 now_ms(void)      { return ms_since(g.t_boot); }
static u32 link_status(void) { return rd(GPIO_BASE + GPIO_STATUS); }

static void sticky_clear(void)
{
    wr(GPIO_BASE + GPIO_CTRL, g_ctrl | CTRL_CLR);
    usleep(10);
    wr(GPIO_BASE + GPIO_CTRL, g_ctrl);
}

/* 메일박스와 프레임 버퍼 구역을 strongly-ordered 로 바꾼다.
 * PS 는 여기에 word 단위로만 접근하고, 쓴 값이 바로 DDR 에 닿아야 HP0 (DMA), HP2 (호스트) 와 순서가 맞는다. */
static void mmu_setup(void)
{
    UINTPTR a;

    Xil_DCacheFlush();
    Xil_SetTlbAttributes((UINTPTR)RXMB_BASE, STRONG_ORDERED);
    for (a = RXMB_BUF_BASE; a < RXMB_BUF_BASE + RXMB_SLOTS * RXMB_BUF_STRIDE; a += MMU_SECTION)
        Xil_SetTlbAttributes(a, STRONG_ORDERED);
}

static u32 mbox_init(void)
{
    u32 i, old = rd(MB(boot_id)), id;
    XTime t;

    XTime_GetTime(&t);
    id = (old * 1664525U + 1013904223U) ^ (u32)t ^ (u32)(t >> 32);
    if (id == old)
        id = old + 1U;
    if (id == 0U)
        id = 1U;

    wr(MB(magic), 0U);                         /* 호스트가 초기화 중인 메일박스를 보지 않게 */
    dsb();
    for (i = 1U; i < (u32)(sizeof(rxmb_t) / 4U); i++)
        wr((UINTPTR)RXMB_BASE + i * 4U, 0U);
    wr(MB(version), RXMB_VERSION);
    wr(MB(boot_id), id);
    wr(MB(frame_bytes), FRAME_BYTES);
    wr(MB(h_beats), H_BEATS);
    wr(MB(v_lines), V_LINES);
    wr(MB(n_slots), RXMB_SLOTS);
    wr(MB(buf_base), RXMB_BUF_BASE);
    wr(MB(buf_stride), RXMB_BUF_STRIDE);
    wr(MB(state), RXMB_ST_INIT);
    wr(MB(link_status), link_status());
    dsb();
    wr(MB(magic), RXMB_MAGIC);
    dsb();
    return id;
}

static void mbox_state(u32 st)
{
    wr(MB(state), st);
    dsb();
}

static void mbox_tick(void)
{
    if (ms_since(g.t_hb) < HEARTBEAT_MS)
        return;
    XTime_GetTime(&g.t_hb);
    wr(MB(heartbeat), ++g.heartbeat);
    wr(MB(link_status), link_status());
}

/* slot 을 먼저 채우고 wr_seq 를 나중에 쓴다 */
static void publish(u32 seq, u32 idx, u32 addr, u32 bytes, u32 fl, u32 ls)
{
    wr(MB_SLOT(idx, seq), seq);
    wr(MB_SLOT(idx, addr), addr);
    wr(MB_SLOT(idx, bytes), bytes);
    wr(MB_SLOT(idx, status), fl);
    wr(MB_SLOT(idx, link_status), ls);
    wr(MB_SLOT(idx, t_ms), now_ms());
    dsb();
    wr(MB(wr_seq), seq);
    dsb();
}

/* ---- AXI DMA S2MM (simple mode) */
static void s2mm_reset(void)
{
    int i;
    wr(DMA_BASE + S2MM_DMACR, CR_RESET);
    for (i = 0; i < 1000 && (rd(DMA_BASE + S2MM_DMACR) & CR_RESET); i++)
        usleep(1);
}

static void s2mm_arm(u32 addr)
{
    wr(DMA_BASE + S2MM_DMASR, SR_IOC | SR_ERR_IRQ);                 /* W1C */
    wr(DMA_BASE + S2MM_DMACR, CR_RS | CR_IOC_IRQEN | CR_ERR_IRQEN);
    wr(DMA_BASE + S2MM_DA, addr);
    wr(DMA_BASE + S2MM_LENGTH, BUF_BYTES);                          /* 전송 시작 */
}

/* DMA 를 걸지 않았던 동안 수신 경로 (fifo_rx) 에 남은 데이터를 버린다.
 * 버퍼 첫 word 에 표시를 써 두고 DRAIN_MS 동안 DMA 를 걸어 본다.
 * TLAST 로 끝났거나 (IOC / 오류) 표시가 덮어써졌으면 남은 데이터가 있었던 것이므로 한 번 더 한다.
 * 아무것도 오지 않으면 DMA 를 리셋해서 걸어 둔 전송을 취소한다. 버린 횟수를 돌려준다. */
static u32 s2mm_drain(u32 addr)
{
    u32 n = 0U, sr, stale;
    int i;
    XTime t;

    for (i = 0; i < DRAIN_TRIES; i++) {
        wr(addr, SENTINEL);
        dsb();
        s2mm_arm(addr);
        XTime_GetTime(&t);
        do {
            sr = rd(DMA_BASE + S2MM_DMASR);
        } while (!(sr & (SR_IOC | SR_ERR)) && ms_since(t) < DRAIN_MS);
        stale = (sr & (SR_IOC | SR_ERR)) != 0U || rd(addr) != SENTINEL;
        s2mm_reset();
        if (!stale)
            break;
        n++;
    }
    return n;
}

static u32 frame_status(u32 addr, u32 bytes, u32 ls)
{
    u32 fl = 0U;

    if (bytes >= BUF_BYTES)
        fl |= RXF_OVERRUN;
    else if (bytes < FRAME_BYTES)
        fl |= RXF_SHORT;
    else if (bytes > FRAME_BYTES)
        fl |= RXF_LONG;
    if (bytes != FRAME_BYTES && bytes >= 4U && bytes <= BUF_BYTES &&
        rd(addr + ((bytes - 4U) & ~3U)) == TERM_WORD)
        fl |= RXF_TERM;
    if (ls & ST_DATA_ERR)
        fl |= RXF_LINK_ERR;
    return fl ? fl : RXF_OK;
}

static void report(const report_t *r)
{
    xil_printf("[rx] #%d slot %d  %d B ", (int)r->seq, (int)r->idx, (int)r->bytes);
    if (r->fl & RXF_OK)       xil_printf(" OK");
    if (r->fl & RXF_SHORT)    xil_printf(" SHORT");
    if (r->fl & RXF_LONG)     xil_printf(" LONG");
    if (r->fl & RXF_OVERRUN)  xil_printf(" OVERRUN");
    if (r->fl & RXF_TERM)     xil_printf(" TERM");
    if (r->fl & RXF_LINK_ERR) xil_printf(" LINK_ERR(sticky 0x%03x)", (int)(r->ls & ST_ERR_MASK));
    if (r->fl & RXF_DMA_ERR)  xil_printf(" DMA_ERR(s2mm_sr 0x%08x)", (int)r->sr);
    xil_printf("  [ok %d bad %d]\r\n", (int)g.ok, (int)g.bad);
}

/* PRBS 시험 모드가 꺼지고 Aurora channel_up 이 될 때까지 기다린다 */
static void wait_ready(void)
{
    XTime t;
    u32 s = link_status();

    if (s & ST_PRBS) {
        mbox_state(RXMB_ST_PRBS);
        xil_printf("[link] PRBS check is on (VIO vio_prbs_en=1): frames do not reach the DMA - waiting for 0\r\n");
        while (link_status() & ST_PRBS)
            mbox_tick();
    }
    mbox_state(RXMB_ST_LINKWAIT);
    if (!(link_status() & ST_VIO_CTRL)) {
        g_ctrl = CTRL_RUN;                                          /* loopback off, run */
        wr(GPIO_BASE + GPIO_CTRL, g_ctrl);
        xil_printf("[link] GPIO owns link control: run=1\r\n");
    }
    XTime_GetTime(&t);
    while (!(link_status() & ST_CH_UP)) {
        mbox_tick();
        if (ms_since(t) >= LINK_REPORT_MS) {
            print_status("[link] waiting for TX (ZCU104)", link_status(), 0);
            XTime_GetTime(&t);
        }
    }
    usleep(10000);
    sticky_clear();
    print_status("[link] channel_up", link_status(), 0);
}

int main(void)
{
    u32 wr_seq = 0U, idx = 0U, addr = 0U, armed = 0U, blocked = 0U, need_drain = 0U, id, n;
    report_t rep = { 0 };
    XTime t_idle;

    XTime_GetTime(&g.t_boot);
    g.t_hb = g.t_boot;
    xil_printf("\r\n=== aurora_cam Z7015 RX firmware  DMA=0x%08x GPIO=0x%08x  frame %d B (%dx%d words) ===\r\n",
               (u32)DMA_BASE, (u32)GPIO_BASE, (int)FRAME_BYTES, (int)H_BEATS, (int)V_LINES);
    mmu_setup();
    id = mbox_init();
    xil_printf("mailbox 0x%08x  boot_id 0x%08x  %d buffers @ 0x%08x + n * 0x%08x\r\n",
               (u32)RXMB_BASE, id, (int)RXMB_SLOTS, (u32)RXMB_BUF_BASE, (u32)RXMB_BUF_STRIDE);
    print_status("[boot]", link_status(), 0);

    wait_ready();
    s2mm_reset();
    n = s2mm_drain(rxmb_buf_addr(rxmb_slot_of(1U)));
    if (n) {
        g.flushed += n;
        wr(MB(flushed), g.flushed);
        xil_printf("[rx] flushed %d stale transfer(s) left in the RX path\r\n", (int)n);
    }
    mbox_state(RXMB_ST_RUN);
    xil_printf("[rx] ready - run the host app (xdma_rx_host), then trigger the ZCU104\r\n");
    XTime_GetTime(&t_idle);

    for (;;) {
        mbox_tick();

        /* ---- 비어 있는 slot 이 있으면 다음 프레임용 DMA 를 건다 */
        if (!armed) {
            u32 used = wr_seq - rd(MB(rd_seq));
            if (used > RXMB_SLOTS)                 /* 이전 boot 의 rd_seq : 호스트가 곧 다시 맞춘다 */
                used = 0U;
            if (used < RXMB_SLOTS) {
                idx  = rxmb_slot_of(wr_seq + 1U);
                addr = rxmb_buf_addr(idx);
                if (blocked || need_drain) {
                    if (rep.pending) {             /* 비우기 메시지보다 앞 프레임 결과를 먼저 */
                        report(&rep);
                        rep.pending = 0U;
                    }
                    n = s2mm_drain(addr);
                    if (n) {
                        g.flushed += n;
                        wr(MB(flushed), g.flushed);
                        xil_printf("[rx] flushed %d stale transfer(s)\r\n", (int)n);
                    }
                    if (blocked)
                        xil_printf("[rx] host took frames - DMA resumed\r\n");
                    blocked = need_drain = 0U;
                }
                s2mm_arm(addr);
                sticky_clear();                    /* 이 프레임 동안의 링크 데이터 오류만 남긴다 */
                armed = 1U;
            } else if (!blocked) {
                if (rep.pending) {
                    report(&rep);
                    rep.pending = 0U;
                }
                blocked = 1U;
                wr(MB(ring_full), ++g.ring_full);
                xil_printf("[rx] ring full: host has not taken %d frames - DMA paused, new frames are dropped\r\n",
                           (int)RXMB_SLOTS);
            }
        }

        /* ---- 앞 프레임 결과 출력 (다음 DMA 를 건 뒤에 해야 UART 출력 시간 동안 놓치지 않는다) */
        if (rep.pending) {
            report(&rep);
            rep.pending = 0U;
        }

        /* ---- 수신 완료 확인 */
        if (armed) {
            u32 sr = rd(DMA_BASE + S2MM_DMASR);
            if (sr & (SR_IOC | SR_ERR)) {
                u32 ls = link_status(), bytes, fl;
                if (sr & SR_ERR) {                 /* 예: 버퍼보다 긴 패킷 (simple mode DMAIntErr) */
                    bytes = 0U;
                    fl = RXF_DMA_ERR;
                    wr(MB(dma_errors), ++g.dma_errors);
                    s2mm_reset();
                    need_drain = 1U;
                } else {
                    bytes = rd(DMA_BASE + S2MM_LENGTH);
                    wr(DMA_BASE + S2MM_DMASR, SR_IOC);          /* W1C */
                    fl = frame_status(addr, bytes, ls);
                    if (fl & RXF_OVERRUN)
                        need_drain = 1U;
                }
                wr_seq++;
                publish(wr_seq, idx, addr, bytes, fl, ls);
                g.frames++;
                if (fl == RXF_OK)
                    g.ok++;
                else
                    g.bad++;
                rep.pending = 1U;
                rep.seq = wr_seq;
                rep.idx = idx;
                rep.bytes = bytes;
                rep.fl = fl;
                rep.ls = ls;
                rep.sr = sr;
                armed = 0U;
                XTime_GetTime(&t_idle);
            }
        }

        if (ms_since(t_idle) >= IDLE_REPORT_MS) {
            u32 s = link_status();
            xil_printf("[rx] waiting  frames=%d ok=%d bad=%d  host rd_seq=%d  ch_up=%d%s\r\n",
                       (int)g.frames, (int)g.ok, (int)g.bad, (int)rd(MB(rd_seq)), (int)(s & ST_CH_UP),
                       blocked ? "  (ring full)" : "");
            XTime_GetTime(&t_idle);
        }
    }
    return 0;
}
