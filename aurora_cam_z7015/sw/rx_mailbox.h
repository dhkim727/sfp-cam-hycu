/******************************************************************************
 * rx_mailbox.h  -  Z7015 수신 펌웨어 (z7015_rx_fw.c) <-> 호스트 앱 (host/xdma_rx_host.c) 공유 정의
 *
 *   Z7015 DDR 에 고정 주소로 메일박스 1 개와 프레임 버퍼 RXMB_SLOTS 개를 둔다.
 *     PS     : AXI DMA S2MM 으로 프레임 버퍼를 채우고 메일박스에 기록한다 (S_AXI_HP0).
 *     호스트 : XDMA C2H 로 메일박스와 프레임을 읽고, H2C 로 rd_seq 를 쓴다 (S_AXI_HP2).
 *   양쪽 모두 DDR 을 직접 보므로 PS 는 이 영역을 non-cacheable 로 매핑한다.
 *   인터럽트는 쓰지 않는다 (PS 폴링, 호스트 폴링).
 *
 *   seq : 받은 순서대로 1, 2, 3 ... (수신 실패도 번호를 받는다). slot = (seq - 1) % RXMB_SLOTS
 *     PS     : (wr_seq - rd_seq) < RXMB_SLOTS 이면 seq = wr_seq + 1 의 slot 에 S2MM 을 건다.
 *              완료되면 slot 을 먼저 채우고 그다음 wr_seq 를 올린다.
 *     호스트 : rd_seq != wr_seq 이면 seq = rd_seq + 1 의 slot 을 읽고, 다 읽으면 rd_seq 를 올려 쓴다.
 *   펌웨어가 다시 시작하면 boot_id 가 바뀐다. 호스트는 이것을 보고 자기 rd_seq 를 다시 맞춘다.
 *   두 CPU 모두 little-endian 이고 필드는 모두 32-bit 이다.
 ******************************************************************************/
#ifndef RX_MAILBOX_H
#define RX_MAILBOX_H

#include <stddef.h>
#include <stdint.h>

#define RXMB_BASE        0x0FF00000u     /* 메일박스 (DDR, PS: 1 MB 구역 non-cacheable) */
#define RXMB_MAGIC       0x52584D42u     /* "RXMB" : 펌웨어가 초기화를 마친 뒤에 쓴다 */
#define RXMB_VERSION     1u
#define RXMB_SLOTS       4u              /* 2 의 거듭제곱 (seq 가 2^32 에서 돌아도 slot 이 이어진다) */
#define RXMB_BUF_BASE    0x10000000u     /* 프레임 버퍼 0 */
#define RXMB_BUF_STRIDE  0x00200000u     /* 2 MB 간격 (1280x720 YUYV 1,843,200 B + 여유) */

/* fw state */
#define RXMB_ST_INIT     0u
#define RXMB_ST_PRBS     1u              /* VIO PRBS 시험 모드 : DMA 경로가 막혀 있다 */
#define RXMB_ST_LINKWAIT 2u              /* Aurora channel_up 대기 */
#define RXMB_ST_RUN      3u

/* slot status */
#define RXF_OK           (1u << 0)       /* 길이 = frame_bytes, 끝 표시 없음, 링크 데이터 오류 없음 */
#define RXF_SHORT        (1u << 1)       /* frame_bytes 보다 짧다 */
#define RXF_LONG         (1u << 2)       /* frame_bytes 보다 길다 (TLAST 는 버퍼 안에 있었다) */
#define RXF_OVERRUN      (1u << 3)       /* 버퍼 끝까지 TLAST 가 없었다 */
#define RXF_TERM         (1u << 4)       /* 마지막 word 가 depacketizer 종료 표시 0xDEADBEEF */
#define RXF_LINK_ERR     (1u << 5)       /* 수신 중 sticky : frame / crc / rx_seq / rx_len / rx_ovf */
#define RXF_DMA_ERR      (1u << 6)       /* S2MM 오류 (bytes 는 의미 없음) */

typedef struct {                         /* 32 B, PS 가 쓴다 */
    uint32_t seq;                        /* 0 = 아직 안 씀 */
    uint32_t addr;                       /* 프레임 데이터 DDR 주소 */
    uint32_t bytes;                      /* S2MM 이 쓴 바이트 수 */
    uint32_t status;                     /* RXF_* */
    uint32_t link_status;                /* 완료 시점의 링크 상태 word (GPIO ch1) */
    uint32_t t_ms;                       /* 완료 시각 (펌웨어 시작 후 ms) */
    uint32_t rsvd[2];
} rxmb_slot_t;

typedef struct {
    /* 0x00 .. 0x3F : PS 가 쓴다 */
    uint32_t magic;                      /* 0x00 */
    uint32_t version;                    /* 0x04 */
    uint32_t boot_id;                    /* 0x08 펌웨어 시작마다 바뀐다 */
    uint32_t frame_bytes;                /* 0x0C H_BEATS * V_LINES * 4 */
    uint32_t h_beats;                    /* 0x10 라인당 32-bit word (YUYV 폭 = h_beats * 2) */
    uint32_t v_lines;                    /* 0x14 */
    uint32_t n_slots;                    /* 0x18 */
    uint32_t buf_base;                   /* 0x1C */
    uint32_t buf_stride;                 /* 0x20 */
    uint32_t state;                      /* 0x24 RXMB_ST_* */
    uint32_t wr_seq;                     /* 0x28 마지막으로 완료한 seq */
    uint32_t heartbeat;                  /* 0x2C 100 ms 마다 +1 */
    uint32_t link_status;                /* 0x30 최근 링크 상태 word */
    uint32_t ring_full;                  /* 0x34 호스트가 가져가지 않아 DMA 를 못 건 횟수 */
    uint32_t dma_errors;                 /* 0x38 */
    uint32_t flushed;                    /* 0x3C 버린 잔여 데이터 (수신 경로 비우기) 횟수 */
    /* 0x40 .. 0x7F : 호스트가 64 B 한 번에 쓴다 (펌웨어 시작 시 0) */
    uint32_t rd_seq;                     /* 0x40 호스트가 다 읽은 마지막 seq */
    uint32_t host_id;                    /* 0x44 호스트 앱 PID (참고용) */
    uint32_t host_rsvd[14];              /* 0x48 */
    /* 0x80 .. : PS 가 쓴다 */
    rxmb_slot_t slot[RXMB_SLOTS];        /* 0x80 */
} rxmb_t;

#define RXMB_HOST_OFF    0x40u
#define RXMB_HOST_SIZE   0x40u

_Static_assert(sizeof(rxmb_slot_t) == 32u, "rxmb_slot_t layout");
_Static_assert(offsetof(rxmb_t, rd_seq) == RXMB_HOST_OFF, "rxmb_t host block offset");
_Static_assert(offsetof(rxmb_t, slot) == 0x80u, "rxmb_t slot offset");
_Static_assert(sizeof(rxmb_t) == 0x80u + RXMB_SLOTS * 32u, "rxmb_t size");
_Static_assert((RXMB_SLOTS & (RXMB_SLOTS - 1u)) == 0u, "RXMB_SLOTS must be a power of two");

static inline uint32_t rxmb_slot_of(uint32_t seq)  { return (seq - 1u) % RXMB_SLOTS; }
static inline uint32_t rxmb_buf_addr(uint32_t idx) { return RXMB_BUF_BASE + idx * RXMB_BUF_STRIDE; }

#endif /* RX_MAILBOX_H */
