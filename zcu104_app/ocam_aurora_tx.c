/******************************************************************************
 * ocam_aurora_tx.c  -  ZCU104 (Ubuntu 22.04) : oCam-5CRO-U 1장 캡처 -> /dev/pl_mm2s -> Aurora TX
 *
 *   oCam (USB 3.0, UVC) -V4L2-> 앱 MMAP 버퍼 -memcpy-> /dev/pl_mm2s 버퍼 (CMA, dma_alloc_coherent)
 *     -ioctl START-> AXI DMA MM2S -> fifo_tx -> line_packetizer -> prbs_gen -> Aurora TX -> 광
 *
 *   실행 1번 = 트리거 1번 = 카메라 1장 (기본). -n N : N장, -i : Enter 마다 1장.
 *
 *   프레임 형식은 TX BD 의 line_packetizer 파라미터와 같아야 한다.
 *     H_BEATS 640 (32-bit word/라인 = 1280 px YUYV) x V_LINES 720  ->  1,843,200 B
 *   카메라 1280x720 YUYV 1장이 정확히 이 크기라서 변환 없이 그대로 보낸다 (라인 헤더는 PL 이 붙인다).
 *   메모리 바이트 순서 그대로 32-bit word 로 나가고 Z7015 S2MM 도 같은 순서로 쓰므로,
 *   수신 DDR 의 프레임은 여기서 보낸 바이트열과 같다 (출력하는 CRC32 로 비교 가능).
 *
 *   필요 : zcu104_pl_mm2s_kernel_requirements.md 의 pl_mm2s 드라이버 + DT overlay (/dev/pl_mm2s)
 *   선택 : axi_gpio_link (0xA001_0000, ch1 = 링크 상태, ch2 = 링크 제어) 접근
 *          UIO 노드가 있으면 UIO, 없으면 /dev/mem 으로 읽는다 (--gpio none 으로 끌 수 있음).
 *          -> 송신 전 channel_up 확인, 송신 후 TX 프레임 카운터로 패킷타이저 송신 완료 확인
 *
 *   빌드 (보드) : gcc -O2 -Wall -o ocam_aurora_tx ocam_aurora_tx.c
 *                 (pl_mm2s_ioctl.h 가 같은 폴더에 있으면 그것을 쓰고, 없으면 같은 값을 직접 정의)
 *   실행 예     : sudo ./ocam_aurora_tx                       카메라 1장 송신
 *                 sudo ./ocam_aurora_tx --png tx.png --raw tx.yuv   + 보낸 프레임 저장
 *                 sudo ./ocam_aurora_tx --pattern 0           시험 패턴 n=0 (Z7015 z7015_rx_test 가 검사)
 *                 sudo ./ocam_aurora_tx -i                    Enter 마다 1장, q 로 종료
 *                 sudo ./ocam_aurora_tx --no-send --png cam.png   카메라만 시험 (DMA 사용 안 함)
 *                 sudo ./ocam_aurora_tx --status              링크 상태만 출력
 *                 ./ocam_aurora_tx --list                     카메라 형식 / 해상도 / fps 목록
 *
 *   카메라 프레임을 보내면 Z7015 의 z7015_rx_test 는 길이(1,843,200 B)는 맞고 패턴 불일치로 표시한다
 *   (패턴 검사기이므로 정상). 바이트 비교는 여기서 출력하는 crc32 / --raw 파일로 한다.
 ******************************************************************************/
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <linux/types.h>
#include <linux/videodev2.h>

/* ---- /dev/pl_mm2s ioctl (요구사항 문서 3.3 pl_mm2s_ioctl.h 와 같은 값) */
#if defined(__has_include)
#if __has_include("pl_mm2s_ioctl.h")
#include "pl_mm2s_ioctl.h"
#endif
#endif
#ifndef PL_MM2S_IOC_START
#include <linux/ioctl.h>
#define PL_MM2S_IOC_MAGIC    'M'
#define PL_MM2S_IOC_START    _IOW(PL_MM2S_IOC_MAGIC, 1, __u32)
#define PL_MM2S_IOC_GET_SIZE _IOR(PL_MM2S_IOC_MAGIC, 2, __u32)
#endif

/* ---- defaults (TX BD : line_packetizer H_BEATS 640, V_LINES 720) */
#define DEF_WIDTH        1280u
#define DEF_HEIGHT       720u
#define DEF_FPS          30u
#define DEF_SKIP         10u            /* frames dropped after STREAMON (auto exposure) */
#define DEF_INTERVAL_MS  1000u
#define DEF_LINK_TO_MS   2000u
#define DMA_DEV_DEFAULT  "/dev/pl_mm2s"
#define CAM_NBUF         4u
#define CAM_TIMEOUT_MS   2000
#define CAM_MAX_BAD      30u
#define TXCNT_TIMEOUT_MS 200u

/* ---- axi_gpio_link (bd_zcu104_tx.tcl : 0xA001_0000, 64 KB) */
#define GPIO_BASE_DEFAULT 0xA0010000UL
#define GPIO_SPAN         0x10000UL
#define GPIO_STATUS       0x00u          /* ch1 data : link status (input)  */
#define GPIO_CTRL         0x08u          /* ch2 data : link control (output) */

/* status / control bits : sw/aurora_cam_common.h 와 같다 */
#define ST_CH_UP        (1u << 0)
#define ST_LANE_UP      (1u << 1)
#define ST_PLL          (1u << 2)
#define ST_SYSRST       (1u << 3)
#define ST_HARD         (1u << 4)
#define ST_SOFT         (1u << 5)
#define ST_FRAME        (1u << 6)
#define ST_CRC          (1u << 7)
#define ST_TX_LEN       (1u << 8)        /* sticky : DMA length != H_BEATS*V_LINES */
#define ST_RUN_ACK      (1u << 13)
#define ST_VIO_CTRL     (1u << 14)
#define ST_PRBS         (1u << 15)       /* PRBS test active : DMA path blocked */
#define ST_TXCNT(s)     (((s) >> 16) & 0xFFu)
#define ST_RETRAINS(s)  (((s) >> 24) & 0x7Fu)
#define ST_BC_RX_UP(s)  (((s) >> 31) & 1u)
#define CTRL_RUN        (1u << 0)
#define CTRL_CLR        (1u << 8)
#define CTRL_RESTART    (1u << 9)

/* ---- test pattern (sw/aurora_cam_common.h, z7015_rx_test 가 검사하는 식) */
#define PAT_MUL  2654435761u
#define SEED_MUL 0x9E3779B9u

/* ======================================================================== */
static volatile sig_atomic_t g_stop;
static int g_verbose;

static void on_signal(int sig) { (void)sig; g_stop = 1; }

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static double ms_since(uint64_t t0) { return (double)(now_ns() - t0) / 1e6; }

static void sleep_ms(unsigned ms)
{
    struct timespec t = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    while (nanosleep(&t, &t) != 0 && errno == EINTR && !g_stop)
        ;
}

static int xioctl(int fd, unsigned long req, void *arg)
{
    int r;
    do {
        r = ioctl(fd, req, arg);
    } while (r < 0 && errno == EINTR);
    return r;
}

/* ---- CRC32 (zlib / IEEE 802.3 와 같은 값) */
static uint32_t crc_tab[256];

static void crc_init(void)
{
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++)
            c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_tab[n] = c;
    }
}

static uint32_t crc32_upd(uint32_t crc, const uint8_t *p, size_t n)
{
    crc = ~crc;
    while (n--)
        crc = crc_tab[(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

static uint32_t adler32(const uint8_t *p, size_t n)
{
    uint32_t a = 1, b = 0;
    while (n) {
        size_t k = n < 5552 ? n : 5552;
        n -= k;
        while (k--) {
            a += *p++;
            b += a;
        }
        a %= 65521u;
        b %= 65521u;
    }
    return (b << 16) | a;
}

/* "%d" (첫 번째만) 를 번호로 바꾼다. 다른 % 는 그대로 둔다 (format string 으로 쓰지 않음) */
static void fmt_path(char *out, size_t n, const char *tmpl, unsigned idx)
{
    const char *p = strstr(tmpl, "%d");
    if (!p)
        snprintf(out, n, "%s", tmpl);
    else
        snprintf(out, n, "%.*s%u%s", (int)(p - tmpl), tmpl, idx, p + 2);
}

/* ======================================================================== options */
enum {
    OPT_PATTERN = 1000, OPT_IN, OPT_RAW, OPT_PNG, OPT_NOSEND, OPT_DMA, OPT_GPIO,
    OPT_WAITRX, OPT_LTO, OPT_RETRAIN, OPT_CLEAR, OPT_STATUS, OPT_LIST
};

struct opts {
    const char *dev;            /* NULL = auto-detect the oCam */
    unsigned width, height, fps, skip, count, interval_ms, link_to_ms;
    int interactive, no_send, wait_rx, retrain, clear, status_only, list;
    long pattern;               /* -1 = camera */
    const char *in_file, *raw_out, *png_out, *dma_dev, *gpio_spec;
};

static void usage(const char *prog)
{
    printf("usage: %s [options]\n"
           "  기본 : 카메라 1장 캡처 -> /dev/pl_mm2s -> Aurora TX\n"
           "  -d, --device PATH     V4L2 장치 (기본: oCam 자동 탐색, 없으면 첫 캡처 장치)\n"
           "  -W, --width N         기본 %u   (BD H_BEATS = width/2)\n"
           "  -H, --height N        기본 %u   (BD V_LINES = height)\n"
           "  -f, --fps N           기본 %u\n"
           "  -s, --skip N          스트림 시작 후 버릴 프레임 수 (자동 노출 안정), 기본 %u\n"
           "  -n, --count N         보낼 프레임 수, 기본 1\n"
           "  -I, --interval MS     -n 사이 간격, 기본 %u ms\n"
           "  -i, --interactive     Enter 마다 1장 (q + Enter 또는 Ctrl-C 로 종료)\n"
           "      --pattern N       카메라 대신 시험 패턴 프레임 N..N+count-1 (z7015_rx_test 검사용)\n"
           "      --in FILE         카메라 대신 raw YUYV 파일 1장\n"
           "      --raw FILE        보낸 프레임을 raw 로 저장 (%%d -> 프레임 번호)\n"
           "      --png FILE        보낸 프레임을 PNG 로 저장 (%%d -> 프레임 번호)\n"
           "      --no-send         캡처 / 저장만 (DMA, 링크 사용 안 함)\n"
           "      --dma PATH        DMA 장치, 기본 %s\n"
           "      --gpio SPEC       링크 GPIO : auto | none | uio:NAME | /dev/uioN | mem[:ADDR] (기본 auto)\n"
           "      --wait-rx         송신 전 backchannel bc_rx_up=1 대기 (BC_RX_UP 결선 필요)\n"
           "      --link-timeout MS channel_up / bc_rx_up 대기 시간, 기본 %u ms\n"
           "      --retrain         송신 전에 링크 재초기화 요청 (GPIO2[9])\n"
           "      --clear           sticky 에러 지우기 (GPIO2[8])\n"
           "      --status          링크 상태만 출력하고 끝\n"
           "      --list            카메라 형식 / 해상도 / fps 목록\n"
           "  -v, --verbose\n"
           "  -h, --help\n",
           prog, DEF_WIDTH, DEF_HEIGHT, DEF_FPS, DEF_SKIP, DEF_INTERVAL_MS, DMA_DEV_DEFAULT, DEF_LINK_TO_MS);
}

static int parse_uint(const char *s, unsigned *out, unsigned lo, unsigned hi, const char *what)
{
    char *end;
    errno = 0;
    unsigned long v = strtoul(s, &end, 0);
    if (errno || end == s || *end || v < lo || v > hi) {
        fprintf(stderr, "invalid %s '%s' (%u..%u)\n", what, s, lo, hi);
        return -1;
    }
    *out = (unsigned)v;
    return 0;
}

static int parse_opts(int argc, char **argv, struct opts *o)
{
    static const struct option lo[] = {
        { "device", 1, 0, 'd' }, { "width", 1, 0, 'W' }, { "height", 1, 0, 'H' }, { "fps", 1, 0, 'f' },
        { "skip", 1, 0, 's' }, { "count", 1, 0, 'n' }, { "interval", 1, 0, 'I' }, { "interactive", 0, 0, 'i' },
        { "pattern", 1, 0, OPT_PATTERN }, { "in", 1, 0, OPT_IN }, { "raw", 1, 0, OPT_RAW },
        { "png", 1, 0, OPT_PNG }, { "no-send", 0, 0, OPT_NOSEND }, { "dma", 1, 0, OPT_DMA },
        { "gpio", 1, 0, OPT_GPIO }, { "wait-rx", 0, 0, OPT_WAITRX }, { "link-timeout", 1, 0, OPT_LTO },
        { "retrain", 0, 0, OPT_RETRAIN }, { "clear", 0, 0, OPT_CLEAR }, { "status", 0, 0, OPT_STATUS },
        { "list", 0, 0, OPT_LIST }, { "verbose", 0, 0, 'v' }, { "help", 0, 0, 'h' }, { 0, 0, 0, 0 }
    };
    unsigned u;
    int c;

    memset(o, 0, sizeof(*o));
    o->width = DEF_WIDTH;
    o->height = DEF_HEIGHT;
    o->fps = DEF_FPS;
    o->skip = DEF_SKIP;
    o->count = 1;
    o->interval_ms = DEF_INTERVAL_MS;
    o->link_to_ms = DEF_LINK_TO_MS;
    o->pattern = -1;
    o->dma_dev = DMA_DEV_DEFAULT;
    o->gpio_spec = "auto";

    while ((c = getopt_long(argc, argv, "d:W:H:f:s:n:I:ivh", lo, NULL)) != -1) {
        switch (c) {
        case 'd': o->dev = optarg; break;
        case 'W': if (parse_uint(optarg, &o->width, 2, 8192, "width")) return -1; break;
        case 'H': if (parse_uint(optarg, &o->height, 1, 2047, "height")) return -1; break;
        case 'f': if (parse_uint(optarg, &o->fps, 1, 240, "fps")) return -1; break;
        case 's': if (parse_uint(optarg, &o->skip, 0, 1000, "skip")) return -1; break;
        case 'n': if (parse_uint(optarg, &o->count, 1, 1000000, "count")) return -1; break;
        case 'I': if (parse_uint(optarg, &o->interval_ms, 0, 3600000, "interval")) return -1; break;
        case 'i': o->interactive = 1; break;
        case OPT_PATTERN: if (parse_uint(optarg, &u, 0, 0x7FFFFFFF, "pattern")) return -1; o->pattern = u; break;
        case OPT_IN: o->in_file = optarg; break;
        case OPT_RAW: o->raw_out = optarg; break;
        case OPT_PNG: o->png_out = optarg; break;
        case OPT_NOSEND: o->no_send = 1; break;
        case OPT_DMA: o->dma_dev = optarg; break;
        case OPT_GPIO: o->gpio_spec = optarg; break;
        case OPT_WAITRX: o->wait_rx = 1; break;
        case OPT_LTO: if (parse_uint(optarg, &o->link_to_ms, 1, 600000, "link-timeout")) return -1; break;
        case OPT_RETRAIN: o->retrain = 1; break;
        case OPT_CLEAR: o->clear = 1; break;
        case OPT_STATUS: o->status_only = 1; break;
        case OPT_LIST: o->list = 1; break;
        case 'v': g_verbose++; break;
        case 'h': usage(argv[0]); exit(0);
        default: return -1;
        }
    }
    if (optind < argc) {
        fprintf(stderr, "unexpected argument '%s'\n", argv[optind]);
        return -1;
    }
    if (o->width % 2u) {
        fprintf(stderr, "width must be even (YUYV, 2 px per 32-bit word)\n");
        return -1;
    }
    if (o->pattern >= 0 && o->in_file) {
        fprintf(stderr, "--pattern and --in cannot be combined\n");
        return -1;
    }
    if (o->in_file && o->count > 1 && !o->interactive)
        fprintf(stderr, "note: --in sends the same file %u times\n", o->count);
    return 0;
}

/* ======================================================================== link GPIO */
struct link {
    volatile uint32_t *r;       /* NULL = not available */
    void *map;
    size_t maplen;
    int fd;
    char how[128];
};

static uint32_t lk_status(const struct link *l) { return l->r[GPIO_STATUS / 4u]; }
static uint32_t lk_ctrl(const struct link *l) { return l->r[GPIO_CTRL / 4u]; }
static void lk_ctrl_write(struct link *l, uint32_t v) { l->r[GPIO_CTRL / 4u] = v; }

static int read_sysfs(const char *path, char *buf, size_t n)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t r = read(fd, buf, n - 1);
    close(fd);
    if (r <= 0)
        return -1;
    buf[r] = 0;
    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == ' '))
        buf[--r] = 0;
    return 0;
}

static int link_map(struct link *l, const char *path, off_t off, size_t len, int sync)
{
    l->fd = open(path, O_RDWR | O_CLOEXEC | (sync ? O_SYNC : 0));
    if (l->fd < 0)
        return -1;
    l->map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, l->fd, off);
    if (l->map == MAP_FAILED) {
        int e = errno;
        close(l->fd);
        l->fd = -1;
        l->map = NULL;
        errno = e;
        return -1;
    }
    l->maplen = len;
    l->r = (volatile uint32_t *)l->map;
    return 0;
}

/* /sys/class/uio/uioN : name 이 want 와 같거나 (want == NULL 이면) map0 주소가 GPIO 주소인 장치 */
static int link_open_uio(struct link *l, const char *want)
{
    char path[256], name[128], addr[64], size[64];

    for (int n = 0; n < 32; n++) {
        snprintf(path, sizeof(path), "/sys/class/uio/uio%d/name", n);
        if (read_sysfs(path, name, sizeof(name)))
            continue;
        snprintf(path, sizeof(path), "/sys/class/uio/uio%d/maps/map0/addr", n);
        if (read_sysfs(path, addr, sizeof(addr)))
            continue;
        snprintf(path, sizeof(path), "/sys/class/uio/uio%d/maps/map0/size", n);
        if (read_sysfs(path, size, sizeof(size)))
            continue;
        unsigned long a = strtoul(addr, NULL, 0), sz = strtoul(size, NULL, 0);
        int hit = want ? (strcmp(name, want) == 0) : (a == GPIO_BASE_DEFAULT);
        if (!hit || sz < 0x10u)
            continue;
        snprintf(path, sizeof(path), "/dev/uio%d", n);
        if (link_map(l, path, 0, sz, 0) == 0) {
            snprintf(l->how, sizeof(l->how), "%.32s (%.64s, 0x%lx)", path, name, a);
            return 0;
        }
        fprintf(stderr, "[link] %s: %s\n", path, strerror(errno));
    }
    return -1;
}

static int link_open_devmem(struct link *l, unsigned long addr)
{
    if (link_map(l, "/dev/mem", (off_t)addr, GPIO_SPAN, 1) == 0) {
        snprintf(l->how, sizeof(l->how), "/dev/mem 0x%lx", addr);
        return 0;
    }
    fprintf(stderr, "[link] /dev/mem 0x%lx: %s%s\n", addr, strerror(errno),
            (errno == EPERM || errno == EBUSY) ?
            " (다른 드라이버가 이 영역을 잡고 있거나 STRICT_DEVMEM, overlay 의 pl-mm2s reg 확인)" : "");
    return -1;
}

/* spec : auto | none | uio:NAME | /dev/uioN | mem[:ADDR]
 * auto 에서 /dev/mem 은 pl_ok (= /dev/pl_mm2s 존재 : overlay 적용, PL 클럭 동작) 일 때만 시도한다 */
static int link_open(struct link *l, const char *spec, int pl_ok)
{
    memset(l, 0, sizeof(*l));
    l->fd = -1;
    if (!strcmp(spec, "none"))
        return 0;
    if (!strncmp(spec, "uio:", 4)) {
        if (link_open_uio(l, spec + 4) == 0)
            return 0;
        fprintf(stderr, "[link] UIO device named '%s' not found\n", spec + 4);
        return -1;
    }
    if (!strncmp(spec, "/dev/uio", 8)) {
        if (link_map(l, spec, 0, 0x1000, 0) == 0) {
            snprintf(l->how, sizeof(l->how), "%s", spec);
            return 0;
        }
        fprintf(stderr, "[link] %s: %s\n", spec, strerror(errno));
        return -1;
    }
    if (!strncmp(spec, "mem", 3)) {
        unsigned long a = GPIO_BASE_DEFAULT;
        if (spec[3] == ':')
            a = strtoul(spec + 4, NULL, 0);
        else if (spec[3]) {
            fprintf(stderr, "[link] bad --gpio '%s'\n", spec);
            return -1;
        }
        return link_open_devmem(l, a);
    }
    if (strcmp(spec, "auto")) {
        fprintf(stderr, "[link] bad --gpio '%s'\n", spec);
        return -1;
    }
    if (link_open_uio(l, NULL) == 0)
        return 0;
    if (pl_ok && link_open_devmem(l, GPIO_BASE_DEFAULT) == 0)
        return 0;
    fprintf(stderr, "[link] axi_gpio_link not accessible - link checks skipped (--gpio 로 지정 가능)\n");
    return 0;
}

static void link_close(struct link *l)
{
    if (l->map)
        munmap(l->map, l->maplen);
    if (l->fd >= 0)
        close(l->fd);
    l->r = NULL;
}

static void link_print(const char *tag, uint32_t s)
{
#define B(m) ((s & (m)) ? 1u : 0u)
    printf("%s status=0x%08x ch_up=%u lane_up=%u pll=%u sysrst=%u run_ack=%u vio_ctrl=%u prbs=%u\n",
           tag, s, B(ST_CH_UP), B(ST_LANE_UP), B(ST_PLL), B(ST_SYSRST), B(ST_RUN_ACK), B(ST_VIO_CTRL), B(ST_PRBS));
    printf("%s   sticky: hard=%u soft=%u frame=%u crc=%u tx_len=%u   tx_frames=%u retrains=%u bc_rx_up=%u\n",
           tag, B(ST_HARD), B(ST_SOFT), B(ST_FRAME), B(ST_CRC), B(ST_TX_LEN), ST_TXCNT(s), ST_RETRAINS(s),
           ST_BC_RX_UP(s));
#undef B
}

/* mask 비트가 1 이 될 때까지 대기. 1 = ok, 0 = timeout */
static int link_wait(const struct link *l, uint32_t mask, unsigned to_ms, const char *what)
{
    uint64_t t0 = now_ns();
    int said = 0;
    while (!(lk_status(l) & mask)) {
        if (g_stop || ms_since(t0) > to_ms)
            return 0;
        if (!said && ms_since(t0) > 20.0) {
            printf("[link] waiting for %s ...\n", what);
            fflush(stdout);
            said = 1;
        }
        sleep_ms(1);
    }
    return 1;
}

static void link_pulse(struct link *l, uint32_t bit, unsigned hold_us)
{
    uint32_t c = lk_ctrl(l);
    if (!(c & CTRL_RUN) && !(lk_status(l) & ST_VIO_CTRL))
        fprintf(stderr, "[link] warning: GPIO2 run bit is 0 (ctrl=0x%08x)\n", c);
    lk_ctrl_write(l, c | bit);
    usleep(hold_us);
    lk_ctrl_write(l, c & ~bit);
}

/* ======================================================================== DMA (/dev/pl_mm2s) */
struct dma {
    int fd;
    uint8_t *buf;
    size_t size;
};

static int dma_open(struct dma *d, const char *path)
{
    __u32 sz = 0;

    d->fd = open(path, O_RDWR | O_CLOEXEC);
    if (d->fd < 0) {
        fprintf(stderr, "[dma] %s: %s - overlay 적용 / insmod pl_mm2s.ko / sudo 확인\n", path, strerror(errno));
        return -1;
    }
    if (xioctl(d->fd, PL_MM2S_IOC_GET_SIZE, &sz) < 0 || sz == 0) {
        fprintf(stderr, "[dma] GET_SIZE: %s\n", strerror(errno));
        goto fail;
    }
    d->buf = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, 0);
    if (d->buf == MAP_FAILED) {
        fprintf(stderr, "[dma] mmap %u B: %s\n", (unsigned)sz, strerror(errno));
        d->buf = NULL;
        goto fail;
    }
    d->size = sz;
    return 0;
fail:
    close(d->fd);
    d->fd = -1;
    return -1;
}

static void dma_close(struct dma *d)
{
    if (d->buf)
        munmap(d->buf, d->size);
    if (d->fd >= 0)
        close(d->fd);
    d->buf = NULL;
    d->fd = -1;
}

/* ======================================================================== camera (V4L2 MMAP) */
struct cam {
    int fd;
    char path[64];
    char card[40];
    unsigned w, h, bpl, size;
    unsigned nbuf;
    struct { void *p; size_t len; } buf[CAM_NBUF];
    int streaming;
    unsigned since_on;          /* frames dequeued since STREAMON */
};

static int cam_caps_ok(int fd, struct v4l2_capability *cap)
{
    memset(cap, 0, sizeof(*cap));
    if (xioctl(fd, VIDIOC_QUERYCAP, cap) < 0)
        return 0;
    uint32_t caps = (cap->capabilities & V4L2_CAP_DEVICE_CAPS) ? cap->device_caps : cap->capabilities;
    return (caps & V4L2_CAP_VIDEO_CAPTURE) && (caps & V4L2_CAP_STREAMING);
}

/* /dev/video0..63 에서 card 이름에 "ocam" 이 들어간 캡처 장치, 없으면 첫 캡처 장치 */
static int cam_find(char *out, size_t n)
{
    char path[64], first[64] = "";
    struct v4l2_capability cap;

    for (int i = 0; i < 64; i++) {
        snprintf(path, sizeof(path), "/dev/video%d", i);
        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        int ok = cam_caps_ok(fd, &cap);
        close(fd);
        if (!ok)
            continue;
        if (strcasestr((const char *)cap.card, "ocam")) {
            snprintf(out, n, "%s", path);
            return 0;
        }
        if (!first[0])
            snprintf(first, sizeof(first), "%s", path);
    }
    if (!first[0])
        return -1;
    snprintf(out, n, "%s", first);
    return 0;
}

static int cam_open(struct cam *c, const char *dev)
{
    struct v4l2_capability cap;

    memset(c, 0, sizeof(*c));
    c->fd = -1;
    if (dev)
        snprintf(c->path, sizeof(c->path), "%s", dev);
    else if (cam_find(c->path, sizeof(c->path))) {
        fprintf(stderr, "[cam] no V4L2 capture device (lsusb, dmesg | grep -i uvc 확인)\n");
        return -1;
    }
    c->fd = open(c->path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (c->fd < 0) {
        fprintf(stderr, "[cam] %s: %s\n", c->path, strerror(errno));
        return -1;
    }
    if (!cam_caps_ok(c->fd, &cap)) {
        fprintf(stderr, "[cam] %s is not a streaming capture device\n", c->path);
        close(c->fd);
        c->fd = -1;
        return -1;
    }
    snprintf(c->card, sizeof(c->card), "%.32s", (const char *)cap.card);
    printf("[cam] %s : %s (driver %.16s, %.32s)\n", c->path, c->card, (const char *)cap.driver,
           (const char *)cap.bus_info);
    return 0;
}

static void fourcc_str(uint32_t f, char s[5])
{
    for (int i = 0; i < 4; i++) {
        char ch = (char)((f >> (8 * i)) & 0xFFu);
        s[i] = (ch >= 32 && ch < 127) ? ch : '.';
    }
    s[4] = 0;
}

static void cam_list(int fd)
{
    struct v4l2_fmtdesc fd_ = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    char fc[5];

    for (fd_.index = 0; xioctl(fd, VIDIOC_ENUM_FMT, &fd_) == 0; fd_.index++) {
        fourcc_str(fd_.pixelformat, fc);
        printf("  [%s] %.32s\n", fc, (const char *)fd_.description);
        struct v4l2_frmsizeenum fs = { .pixel_format = fd_.pixelformat };
        for (fs.index = 0; xioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fs) == 0; fs.index++) {
            if (fs.type != V4L2_FRMSIZE_TYPE_DISCRETE) {
                printf("      %ux%u .. %ux%u\n", fs.stepwise.min_width, fs.stepwise.min_height,
                       fs.stepwise.max_width, fs.stepwise.max_height);
                break;
            }
            printf("      %4ux%-4u :", fs.discrete.width, fs.discrete.height);
            struct v4l2_frmivalenum fi = { .pixel_format = fd_.pixelformat,
                                           .width = fs.discrete.width, .height = fs.discrete.height };
            for (fi.index = 0; xioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &fi) == 0; fi.index++) {
                if (fi.type != V4L2_FRMIVAL_TYPE_DISCRETE)
                    break;
                printf(" %.2f", fi.discrete.numerator ? (double)fi.discrete.denominator / fi.discrete.numerator : 0.0);
            }
            printf(" fps\n");
        }
    }
}

static int cam_setup(struct cam *c, unsigned w, unsigned h, unsigned fps)
{
    struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    char fc[5];

    f.fmt.pix.width = w;
    f.fmt.pix.height = h;
    f.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    f.fmt.pix.field = V4L2_FIELD_NONE;
    if (xioctl(c->fd, VIDIOC_S_FMT, &f) < 0) {
        fprintf(stderr, "[cam] VIDIOC_S_FMT: %s\n", strerror(errno));
        return -1;
    }
    if (f.fmt.pix.pixelformat != V4L2_PIX_FMT_YUYV || f.fmt.pix.width != w || f.fmt.pix.height != h) {
        fourcc_str(f.fmt.pix.pixelformat, fc);
        fprintf(stderr, "[cam] camera gave %ux%u %s, need %ux%u YUYV (BD H_BEATS/V_LINES). Supported:\n",
                f.fmt.pix.width, f.fmt.pix.height, fc, w, h);
        cam_list(c->fd);
        return -1;
    }
    c->w = w;
    c->h = h;
    c->bpl = f.fmt.pix.bytesperline ? f.fmt.pix.bytesperline : w * 2u;
    c->size = f.fmt.pix.sizeimage ? f.fmt.pix.sizeimage : c->bpl * h;
    if (c->bpl < w * 2u || c->size < c->bpl * h) {
        fprintf(stderr, "[cam] odd format: bytesperline %u sizeimage %u\n", c->bpl, c->size);
        return -1;
    }

    struct v4l2_streamparm p = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    p.parm.capture.timeperframe.numerator = 1;
    p.parm.capture.timeperframe.denominator = fps;
    if (xioctl(c->fd, VIDIOC_S_PARM, &p) < 0)
        fprintf(stderr, "[cam] VIDIOC_S_PARM (%u fps): %s - camera default rate\n", fps, strerror(errno));
    double got = p.parm.capture.timeperframe.numerator ?
                 (double)p.parm.capture.timeperframe.denominator / p.parm.capture.timeperframe.numerator : 0.0;
    printf("[cam] format %ux%u YUYV, bytesperline %u, sizeimage %u, %.2f fps\n", w, h, c->bpl, c->size, got);
    return 0;
}

static int cam_start(struct cam *c)
{
    struct v4l2_requestbuffers rb = { .count = CAM_NBUF, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                      .memory = V4L2_MEMORY_MMAP };
    if (xioctl(c->fd, VIDIOC_REQBUFS, &rb) < 0 || rb.count < 2) {
        fprintf(stderr, "[cam] VIDIOC_REQBUFS: %s (count %u)\n", strerror(errno), rb.count);
        return -1;
    }
    c->nbuf = rb.count < CAM_NBUF ? rb.count : CAM_NBUF;
    for (unsigned i = 0; i < c->nbuf; i++) {
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = i };
        if (xioctl(c->fd, VIDIOC_QUERYBUF, &b) < 0) {
            fprintf(stderr, "[cam] VIDIOC_QUERYBUF %u: %s\n", i, strerror(errno));
            return -1;
        }
        c->buf[i].len = b.length;
        c->buf[i].p = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, c->fd, b.m.offset);
        if (c->buf[i].p == MAP_FAILED) {
            c->buf[i].p = NULL;
            fprintf(stderr, "[cam] mmap buffer %u: %s\n", i, strerror(errno));
            return -1;
        }
        if (b.length < c->bpl * c->h) {
            fprintf(stderr, "[cam] buffer %u too small (%u B)\n", i, b.length);
            return -1;
        }
        if (xioctl(c->fd, VIDIOC_QBUF, &b) < 0) {
            fprintf(stderr, "[cam] VIDIOC_QBUF %u: %s\n", i, strerror(errno));
            return -1;
        }
    }
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(c->fd, VIDIOC_STREAMON, &t) < 0) {
        fprintf(stderr, "[cam] VIDIOC_STREAMON: %s\n", strerror(errno));
        return -1;
    }
    c->streaming = 1;
    c->since_on = 0;
    if (g_verbose)
        printf("[cam] streaming, %u buffers\n", c->nbuf);
    return 0;
}

static void cam_close(struct cam *c)
{
    if (c->fd < 0)
        return;
    if (c->streaming) {
        enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        xioctl(c->fd, VIDIOC_STREAMOFF, &t);
        c->streaming = 0;
    }
    for (unsigned i = 0; i < CAM_NBUF; i++)
        if (c->buf[i].p)
            munmap(c->buf[i].p, c->buf[i].len);
    struct v4l2_requestbuffers rb = { .count = 0, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                      .memory = V4L2_MEMORY_MMAP };
    xioctl(c->fd, VIDIOC_REQBUFS, &rb);
    close(c->fd);
    c->fd = -1;
}

/* 1 = got a buffer, 0 = timeout, -1 = error */
static int cam_dq(struct cam *c, int to_ms, struct v4l2_buffer *b)
{
    struct pollfd pfd = { .fd = c->fd, .events = POLLIN };
    int r = poll(&pfd, 1, to_ms);
    if (r < 0)
        return errno == EINTR ? 0 : -1;
    if (r == 0)
        return 0;
    memset(b, 0, sizeof(*b));
    b->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b->memory = V4L2_MEMORY_MMAP;
    if (xioctl(c->fd, VIDIOC_DQBUF, b) < 0)
        return errno == EAGAIN ? 0 : -1;
    c->since_on++;
    return 1;
}

static int cam_q(struct cam *c, unsigned index)
{
    struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = index };
    if (xioctl(c->fd, VIDIOC_QBUF, &b) < 0) {
        fprintf(stderr, "[cam] VIDIOC_QBUF: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

/* 트리거 시각 t_trig 이후에 시작된, 오류 없는 완전한 프레임 1장을 꺼낸다.
 * 반환 : buffer index (사용 후 cam_q 로 돌려줄 것), -1 = 실패 */
static int cam_grab(struct cam *c, uint64_t t_trig, unsigned skip, unsigned *drained, unsigned *bad_out)
{
    struct v4l2_buffer b;
    unsigned bad = 0, old = 0;
    int r;

    *drained = 0;
    while ((r = cam_dq(c, 0, &b)) == 1) {          /* frames already captured before the trigger */
        (*drained)++;
        if (cam_q(c, b.index))
            return -1;
    }
    if (r < 0)
        goto err;
    for (;;) {
        if (g_stop)
            return -1;
        r = cam_dq(c, CAM_TIMEOUT_MS, &b);
        if (r < 0)
            goto err;
        if (r == 0) {
            if (g_stop)
                return -1;
            fprintf(stderr, "[cam] no frame for %d ms\n", CAM_TIMEOUT_MS);
            return -1;
        }
        int mono = (b.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
        uint64_t ts = (uint64_t)b.timestamp.tv_sec * 1000000000ull + (uint64_t)b.timestamp.tv_usec * 1000ull;
        const char *why = NULL;
        if (c->since_on <= skip)
            why = "skip";
        else if (mono && ts < t_trig) {
            why = "old";
            old++;
        } else if ((b.flags & V4L2_BUF_FLAG_ERROR) || b.bytesused < c->bpl * c->h) {
            why = "bad";
            bad++;
        }
        if (!why) {
            *bad_out = bad;
            if (g_verbose)
                printf("[cam] buffer %u seq %u bytesused %u (dropped: %u skip/old, %u bad)\n", b.index, b.sequence,
                       b.bytesused, c->since_on - 1u - bad, bad);
            return (int)b.index;
        }
        if (g_verbose > 1)
            printf("[cam] drop %s: seq %u bytesused %u flags 0x%x\n", why, b.sequence, b.bytesused, b.flags);
        if (cam_q(c, b.index))
            return -1;
        if (bad > CAM_MAX_BAD) {
            fprintf(stderr, "[cam] %u incomplete / error frames in a row (USB 3.0 대역폭, 케이블 확인)\n", bad);
            return -1;
        }
        (void)old;
    }
err:
    fprintf(stderr, "[cam] capture: %s\n", strerror(errno));
    return -1;
}

/* ======================================================================== save */
static int save_raw(const char *path, const uint8_t *p, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "[save] %s: %s\n", path, strerror(errno));
        return -1;
    }
    size_t w = fwrite(p, 1, n, f);
    if (fclose(f) != 0 || w != n) {
        fprintf(stderr, "[save] %s: write failed\n", path);
        return -1;
    }
    return 0;
}

static uint8_t clip8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static int png_chunk(FILE *f, const char type[4], const uint8_t *data, uint32_t len)
{
    uint8_t hdr[8], crcb[4];
    put_be32(hdr, len);
    memcpy(hdr + 4, type, 4);
    uint32_t crc = crc32_upd(0, (const uint8_t *)type, 4);
    if (len)
        crc = crc32_upd(crc, data, len);
    put_be32(crcb, crc);
    return (fwrite(hdr, 1, 8, f) == 8 && (!len || fwrite(data, 1, len, f) == len) && fwrite(crcb, 1, 4, f) == 4) ? 0 : -1;
}

/* YUYV (BT.601 limited range) -> RGB 8-bit PNG. 외부 라이브러리 없이 deflate stored block 으로 쓴다 */
static int save_png_yuyv(const char *path, const uint8_t *yuyv, unsigned w, unsigned h, unsigned bpl)
{
    size_t row = 1u + (size_t)w * 3u;
    size_t raw_len = row * h;
    size_t nblk = (raw_len + 65534u) / 65535u;
    size_t idat_len = 2u + raw_len + 5u * nblk + 4u;
    uint8_t *raw = malloc(raw_len), *idat = malloc(idat_len);
    int ret = -1;

    if (!raw || !idat) {
        fprintf(stderr, "[save] out of memory\n");
        goto out;
    }
    for (unsigned y = 0; y < h; y++) {
        const uint8_t *s = yuyv + (size_t)y * bpl;
        uint8_t *d = raw + (size_t)y * row;
        *d++ = 0;                                    /* filter type 0 */
        for (unsigned x = 0; x < w; x += 2, s += 4) {
            int u = s[1] - 128, v = s[3] - 128;
            for (int k = 0; k < 2; k++) {
                int cy = 298 * ((k ? s[2] : s[0]) - 16);
                *d++ = clip8((cy + 409 * v + 128) >> 8);
                *d++ = clip8((cy - 100 * u - 208 * v + 128) >> 8);
                *d++ = clip8((cy + 516 * u + 128) >> 8);
            }
        }
    }
    uint8_t *q = idat;
    *q++ = 0x78;                                     /* zlib header : deflate, 32K window */
    *q++ = 0x01;
    for (size_t off = 0; off < raw_len;) {
        size_t n = raw_len - off < 65535u ? raw_len - off : 65535u;
        *q++ = (off + n == raw_len) ? 1 : 0;         /* BFINAL, BTYPE = 00 (stored) */
        *q++ = (uint8_t)n;
        *q++ = (uint8_t)(n >> 8);
        *q++ = (uint8_t)~n;
        *q++ = (uint8_t)(~n >> 8);
        memcpy(q, raw + off, n);
        q += n;
        off += n;
    }
    put_be32(q, adler32(raw, raw_len));
    q += 4;

    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "[save] %s: %s\n", path, strerror(errno));
        goto out;
    }
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    uint8_t ihdr[13];
    put_be32(ihdr, w);
    put_be32(ihdr + 4, h);
    ihdr[8] = 8;                                     /* bit depth */
    ihdr[9] = 2;                                     /* RGB */
    ihdr[10] = ihdr[11] = ihdr[12] = 0;
    int ok = fwrite(sig, 1, 8, f) == 8 && !png_chunk(f, "IHDR", ihdr, 13) &&
             !png_chunk(f, "IDAT", idat, (uint32_t)(q - idat)) && !png_chunk(f, "IEND", NULL, 0);
    if (fclose(f) != 0 || !ok)
        fprintf(stderr, "[save] %s: write failed\n", path);
    else
        ret = 0;
out:
    free(raw);
    free(idat);
    return ret;
}

/* ======================================================================== main */
static void fill_pattern(uint8_t *dst, size_t len, uint32_t n)
{
    uint32_t seed = SEED_MUL * (n + 1u);
    uint32_t *w = (uint32_t *)dst;
    for (size_t i = 0; i < len / 4u; i++)
        w[i] = ((uint32_t)i * PAT_MUL) ^ seed;
}

static int read_file(const char *path, uint8_t *dst, size_t len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "[in] %s: %s\n", path, strerror(errno));
        return -1;
    }
    size_t r = fread(dst, 1, len, f);
    fclose(f);
    if (r != len) {
        fprintf(stderr, "[in] %s: %zu B, need %zu B (1 frame)\n", path, r, len);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct opts o;
    struct cam cam = { .fd = -1 };
    struct dma dma = { .fd = -1 };
    struct link lk = { .fd = -1 };
    uint8_t *stage = NULL;
    unsigned sent = 0, failed = 0;
    int rc = 1;

    if (parse_opts(argc, argv, &o)) {
        fprintf(stderr, "try --help\n");
        return 2;
    }
    crc_init();

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;                       /* no SA_RESTART : Ctrl-C breaks blocking reads */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    setvbuf(stdout, NULL, _IOLBF, 0);

    const size_t frame_len = (size_t)o.width * o.height * 2u;   /* YUYV : 2 B/px */
    const int use_cam = (o.pattern < 0 && !o.in_file);

    if (o.list) {
        if (cam_open(&cam, o.dev))
            return 1;
        cam_list(cam.fd);
        cam_close(&cam);
        return 0;
    }

    if (!o.status_only)
        printf("[app] frame %ux%u YUYV = %zu B (BD H_BEATS %u x V_LINES %u), source %s\n", o.width, o.height,
               frame_len, o.width / 2u, o.height,
               use_cam ? "camera" : (o.in_file ? o.in_file : "test pattern"));

    /* ---- DMA first : /dev/pl_mm2s 가 있으면 overlay 적용, xilinx_dma 가 PL 클럭을 켠 상태 */
    int need_dma = !o.no_send && !o.status_only;
    if (need_dma) {
        if (dma_open(&dma, o.dma_dev))
            goto out;
        if (dma.size < frame_len) {
            fprintf(stderr, "[dma] buffer %zu B < frame %zu B : insmod pl_mm2s.ko buf_size=%zu\n", dma.size,
                    frame_len, (frame_len + 0xFFFFFu) & ~(size_t)0xFFFFFu);
            goto out;
        }
        printf("[dma] %s : buffer %zu B\n", o.dma_dev, dma.size);
    }
    if (!o.no_send) {
        struct stat st;
        int pl_ok = need_dma || stat(o.dma_dev, &st) == 0;
        if (link_open(&lk, o.gpio_spec, pl_ok))
            goto out;
        if (lk.r) {
            uint32_t s = lk_status(&lk);
            printf("[link] axi_gpio_link via %s : ch_up=%u bc_rx_up=%u tx_frames=%u retrains=%u\n", lk.how,
                   s & ST_CH_UP, ST_BC_RX_UP(s), ST_TXCNT(s), ST_RETRAINS(s));
        }
    }
    if (o.status_only) {
        if (!lk.r) {
            fprintf(stderr, "[link] status not available\n");
            goto out;
        }
        link_print("[link]", lk_status(&lk));
        rc = 0;
        goto out;
    }
    if (lk.r && o.clear) {
        link_pulse(&lk, CTRL_CLR, 10);
        printf("[link] sticky errors cleared\n");
    }
    if (lk.r && o.retrain) {
        link_pulse(&lk, CTRL_RESTART, 100);
        printf("[link] retrain requested\n");
        sleep_ms(5);
    }
    if (lk.r && g_verbose)
        link_print("[link]", lk_status(&lk));

    /* ---- source */
    if (use_cam) {
        if (cam_open(&cam, o.dev) || cam_setup(&cam, o.width, o.height, o.fps) || cam_start(&cam))
            goto out;
    }
    if (!use_cam || cam.bpl != o.width * 2u) {
        stage = malloc(frame_len);
        if (!stage) {
            fprintf(stderr, "out of memory\n");
            goto out;
        }
    }
    if (o.in_file && read_file(o.in_file, stage, frame_len))
        goto out;

    for (unsigned k = 0; !g_stop && (o.interactive || k < o.count); k++) {
        /* ---- trigger */
        if (o.interactive) {
            char line[64];
            printf("[app] Enter = 1장 송신, q = 종료 > ");
            fflush(stdout);
            if (!fgets(line, sizeof(line), stdin) || line[0] == 'q' || line[0] == 'Q')
                break;
        } else if (k > 0 && o.interval_ms) {
            sleep_ms(o.interval_ms);
            if (g_stop)
                break;
        }
        uint64_t t_trig = now_ns();

        /* ---- one frame */
        const uint8_t *src;
        int cam_idx = -1;
        unsigned drained = 0, bad = 0;
        if (use_cam) {
            cam_idx = cam_grab(&cam, t_trig, o.skip, &drained, &bad);
            if (cam_idx < 0) {
                if (!g_stop)
                    failed++;
                break;
            }
            const uint8_t *cb = cam.buf[cam_idx].p;
            if (cam.bpl == o.width * 2u) {
                src = cb;
            } else {                                 /* drop line padding */
                for (unsigned y = 0; y < o.height; y++)
                    memcpy(stage + (size_t)y * o.width * 2u, cb + (size_t)y * cam.bpl, o.width * 2u);
                src = stage;
            }
        } else {
            if (o.pattern >= 0)
                fill_pattern(stage, frame_len, (uint32_t)o.pattern + k);
            src = stage;
        }
        double t_cap = ms_since(t_trig);
        uint32_t crc = crc32_upd(0, src, frame_len);

        /* ---- send */
        int ok = 1;
        double t_copy = 0, t_dma = 0;
        if (!o.no_send) {
            uint32_t s0 = 0;
            if (lk.r) {
                s0 = lk_status(&lk);
                if (s0 & ST_PRBS) {
                    fprintf(stderr, "[link] PRBS test is on (VIO vio_prbs_en=1) : DMA path blocked\n");
                    ok = 0;
                } else if (!link_wait(&lk, ST_CH_UP, o.link_to_ms, "TX channel_up")) {
                    fprintf(stderr, "[link] TX channel_up timeout (%u ms)\n", o.link_to_ms);
                    link_print("[link]", lk_status(&lk));
                    ok = 0;
                } else if (o.wait_rx && !link_wait(&lk, 1u << 31, o.link_to_ms, "bc_rx_up (RX ready)")) {
                    fprintf(stderr, "[link] bc_rx_up timeout (BC_RX_UP 결선 / Z7015 상태 확인)\n");
                    ok = 0;
                }
                s0 = lk_status(&lk);
            }
            if (ok) {
                uint64_t t0 = now_ns();
                memcpy(dma.buf, src, frame_len);     /* sequential writes into the coherent (uncached) buffer */
                t_copy = ms_since(t0);
                __u32 len = (__u32)frame_len;
                t0 = now_ns();
                if (xioctl(dma.fd, PL_MM2S_IOC_START, &len) < 0) {
                    fprintf(stderr, "[dma] START: %s%s\n", strerror(errno),
                            errno == ETIMEDOUT ? " (TX 링크 다운 / PRBS 모드 / overlay 값 확인)" : "");
                    ok = 0;
                }
                t_dma = ms_since(t0);
            }
            if (ok && lk.r) {
                /* MM2S 완료 = DDR 에서 다 읽음. 패킷타이저가 720 라인을 다 보내면 TX 프레임 카운터가 증가 */
                uint64_t t0 = now_ns();
                uint32_t want = (ST_TXCNT(s0) + 1u) & 0xFFu, s;
                while (ST_TXCNT(s = lk_status(&lk)) != want && ms_since(t0) < TXCNT_TIMEOUT_MS)
                    sleep_ms(1);
                if (ST_TXCNT(s) != want) {
                    fprintf(stderr, "[tx] TX frame counter did not advance%s\n",
                            (s & ST_TX_LEN) ? " : tx_len sticky = DMA 길이와 BD H_BEATS x V_LINES 불일치" :
                            !(s & ST_CH_UP) ? " : channel down" : "");
                    link_print("[link]", s);
                    ok = 0;
                }
            }
        }

        unsigned idx = (o.pattern >= 0) ? (unsigned)o.pattern + k : k;
        if (ok) {
            sent++;
            printf("[tx] frame %u : %zu B crc32=0x%08x  capture %.1f ms  copy %.1f ms  dma %.1f ms%s\n", idx, frame_len,
                   crc, t_cap, t_copy, t_dma, o.no_send ? "  (not sent)" : "");
            if (use_cam && (drained || bad) && g_verbose)
                printf("[cam]   drained %u stale, %u bad frames\n", drained, bad);
        } else {
            failed++;
        }

        /* ---- save (after sending, so the trigger -> send latency stays short) */
        char path[512];
        if (o.raw_out) {
            fmt_path(path, sizeof(path), o.raw_out, idx);
            if (save_raw(path, src, frame_len) == 0)
                printf("[save] %s\n", path);
        }
        if (o.png_out) {
            fmt_path(path, sizeof(path), o.png_out, idx);
            if (save_png_yuyv(path, src, o.width, o.height, o.width * 2u) == 0)
                printf("[save] %s\n", path);
        }
        if (cam_idx >= 0 && cam_q(&cam, (unsigned)cam_idx))
            break;
        if (!ok && !o.interactive)
            break;
    }
    rc = failed ? 1 : 0;
    printf("[app] done : %u %s, %u failed\n", sent, o.no_send ? "captured" : "sent", failed);
out:
    cam_close(&cam);
    free(stage);
    link_close(&lk);
    dma_close(&dma);
    return rc;
}
