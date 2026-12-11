/******************************************************************************
 * xdma_rx_host.c  -  호스트 PC (Linux) : Z7015 RX 보드가 받은 프레임을 XDMA 로 가져와 저장
 *
 *   Z7015 펌웨어 (sw/z7015_rx_fw.c) 가 DDR 메일박스 (sw/rx_mailbox.h) 에 받은 프레임을 기록한다.
 *   이 앱은 XDMA C2H 로 메일박스를 폴링하다가 새 프레임이 있으면 읽어서 PNG / raw 로 저장하고,
 *   H2C 로 rd_seq 를 써서 버퍼를 돌려준다. 인터럽트 (/dev/xdma0_events_*) 는 쓰지 않는다.
 *
 *   필요 : Xilinx XDMA 드라이버 (github.com/Xilinx/dma_ip_drivers, XDMA/linux-kernel)
 *          -> /dev/xdma0_c2h_0, /dev/xdma0_h2c_0
 *   빌드 : cd sw/host && gcc -O2 -Wall -o xdma_rx_host xdma_rx_host.c
 *   실행 : sudo ./xdma_rx_host                     받을 때마다 rx_<번호>.png 저장, Ctrl-C 로 끝
 *          sudo ./xdma_rx_host -n 1                1 장 받고 끝
 *          sudo ./xdma_rx_host --raw rx_%d.yuv     raw (YUYV) 도 저장
 *          sudo ./xdma_rx_host --pattern           ocam_aurora_tx --pattern 프레임 검사
 *          sudo ./xdma_rx_host --status            메일박스 상태만 출력
 *   ZCU104 의 ocam_aurora_tx 가 출력한 crc32 와 여기서 출력한 crc32 가 같으면 보낸 프레임과 비트 단위로 같다.
 ******************************************************************************/
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../rx_mailbox.h"

/* aurora_cam_common.h 와 같은 시험 패턴 : word i = (i * PAT_MUL) ^ seed, seed = 0x9E3779B9 * (n + 1)
 * SEED_INV = 0x9E3779B9 의 mod 2^32 역원 -> n = seed * SEED_INV - 1 */
#define PAT_MUL    2654435761u
#define SEED_INV   0x144CBC89u

#define DEF_DEV      "/dev/xdma0"
#define DEF_PNG      "rx_%d.png"
#define DEF_POLL_MS  5u
#define HB_STALL_MS  1000.0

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

/* ---- CRC32 (zlib / IEEE 802.3, ocam_aurora_tx 와 같은 값) */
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

/* 파일 이름 틀의 첫 "%d" 또는 "%0Nd" 를 번호로 바꾼다 (format string 으로 쓰지 않음) */
static void fmt_path(char *out, size_t n, const char *tmpl, unsigned idx)
{
    for (const char *p = strchr(tmpl, '%'); p; p = strchr(p + 1, '%')) {
        const char *q = p + 1;
        int width = 0, zero = 0;
        if (*q == '0') {
            zero = 1;
            q++;
        }
        while (*q >= '0' && *q <= '9' && width < 20)
            width = width * 10 + (*q++ - '0');
        if (*q == 'd') {
            snprintf(out, n, "%.*s%0*u%s", (int)(p - tmpl), tmpl, zero ? width : 0, idx, q + 1);
            return;
        }
    }
    snprintf(out, n, "%s", tmpl);
}

/* ======================================================================== XDMA */
struct xdma {
    int  c2h, h2c;
    char c2h_path[256], h2c_path[256];
};

static int xdma_open(struct xdma *x, const char *prefix)
{
    snprintf(x->c2h_path, sizeof(x->c2h_path), "%s_c2h_0", prefix);
    snprintf(x->h2c_path, sizeof(x->h2c_path), "%s_h2c_0", prefix);
    x->h2c = -1;
    x->c2h = open(x->c2h_path, O_RDONLY | O_CLOEXEC);
    if (x->c2h < 0) {
        fprintf(stderr, "[xdma] %s: %s - XDMA 드라이버 로드 / sudo / -d 확인\n", x->c2h_path, strerror(errno));
        return -1;
    }
    x->h2c = open(x->h2c_path, O_WRONLY | O_CLOEXEC);
    if (x->h2c < 0) {
        fprintf(stderr, "[xdma] %s: %s\n", x->h2c_path, strerror(errno));
        close(x->c2h);
        x->c2h = -1;
        return -1;
    }
    return 0;
}

static void xdma_close(struct xdma *x)
{
    if (x->c2h >= 0)
        close(x->c2h);
    if (x->h2c >= 0)
        close(x->h2c);
    x->c2h = x->h2c = -1;
}

/* 드라이버는 파일 위치를 Z7015 쪽 AXI 주소로 쓴다 (pread / pwrite 의 offset) */
static int xdma_read(const struct xdma *x, void *buf, size_t len, uint64_t addr)
{
    size_t done = 0;
    while (done < len) {
        ssize_t r = pread(x->c2h, (uint8_t *)buf + done, len - done, (off_t)(addr + done));
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0) {
            fprintf(stderr, "[xdma] read 0x%llx (%zu B): %s\n", (unsigned long long)(addr + done), len - done,
                    r < 0 ? strerror(errno) : "short read");
            return -1;
        }
        done += (size_t)r;
    }
    return 0;
}

static int xdma_write(const struct xdma *x, const void *buf, size_t len, uint64_t addr)
{
    size_t done = 0;
    while (done < len) {
        ssize_t r = pwrite(x->h2c, (const uint8_t *)buf + done, len - done, (off_t)(addr + done));
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0) {
            fprintf(stderr, "[xdma] write 0x%llx (%zu B): %s\n", (unsigned long long)(addr + done), len - done,
                    r < 0 ? strerror(errno) : "short write");
            return -1;
        }
        done += (size_t)r;
    }
    return 0;
}

/* 메일박스의 호스트 구역 (64 B) 을 한 번에 쓴다 */
static int host_write(const struct xdma *x, uint32_t mbox, uint32_t rd_seq)
{
    static uint32_t blk[RXMB_HOST_SIZE / 4u] __attribute__((aligned(64)));
    memset(blk, 0, sizeof(blk));
    blk[0] = rd_seq;
    blk[1] = (uint32_t)getpid();
    return xdma_write(x, blk, sizeof(blk), (uint64_t)mbox + RXMB_HOST_OFF);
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

/* ======================================================================== report */
static const char *state_str(uint32_t st)
{
    switch (st) {
    case RXMB_ST_INIT:     return "INIT";
    case RXMB_ST_PRBS:     return "PRBS (VIO PRBS 시험 모드, 수신 막힘)";
    case RXMB_ST_LINKWAIT: return "LINKWAIT (channel_up 대기)";
    case RXMB_ST_RUN:      return "RUN";
    default:               return "?";
    }
}

static void flags_str(uint32_t fl, char *out, size_t n)
{
    static const struct { uint32_t bit; const char *name; } tab[] = {
        { RXF_OK, "OK" }, { RXF_SHORT, "SHORT" }, { RXF_LONG, "LONG" }, { RXF_OVERRUN, "OVERRUN" },
        { RXF_TERM, "TERM" }, { RXF_LINK_ERR, "LINK_ERR" }, { RXF_DMA_ERR, "DMA_ERR" },
    };
    size_t len = 0;
    out[0] = 0;
    for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++)
        if ((fl & tab[i].bit) && len < n)
            len += (size_t)snprintf(out + len, n - len, "%s%s", len ? " " : "", tab[i].name);
    if (!len)
        snprintf(out, n, "status=0x%x", fl);
}

static void link_str(uint32_t s, char *out, size_t n)
{
    snprintf(out, n,
             "status=0x%08x ch_up=%u lane_up=%u pll=%u  sticky hard=%u soft=%u frame=%u crc=%u rx_seq=%u rx_len=%u "
             "rx_ovf=%u  prbs=%u",
             s, s & 1u, (s >> 1) & 1u, (s >> 2) & 1u, (s >> 4) & 1u, (s >> 5) & 1u, (s >> 6) & 1u, (s >> 7) & 1u,
             (s >> 9) & 1u, (s >> 10) & 1u, (s >> 11) & 1u, (s >> 15) & 1u);
}

/* 패턴 프레임 검사 (z7015_rx_test 와 같은 방법) : 프레임 번호 n 과 틀린 word 수 */
static uint32_t pattern_check(const uint8_t *buf, uint32_t bytes, uint32_t *n_out)
{
    const uint32_t *w = (const uint32_t *)(const void *)buf;   /* buf 는 4096 B 정렬 */
    uint32_t words = bytes / 4u, bad = 0;
    uint32_t s0 = w[0], s1 = w[1] ^ PAT_MUL, s2 = w[2] ^ (2u * PAT_MUL);
    uint32_t seed = (s0 == s1 || s0 == s2) ? s0 : (s1 == s2) ? s1 : s0;
    for (uint32_t i = 0; i < words; i++)
        if (w[i] != ((i * PAT_MUL) ^ seed))
            bad++;
    *n_out = seed * SEED_INV - 1u;
    return bad;
}

static void print_mbox(const rxmb_t *mb, uint32_t mbox, int alive)
{
    char ls[256], fl[96];
    printf("[mbox] 0x%08x  magic %s  version %u  boot_id 0x%08x  state %s\n", mbox,
           mb->magic == RXMB_MAGIC ? "OK" : "없음 (펌웨어 미실행)", mb->version, mb->boot_id, state_str(mb->state));
    if (mb->magic != RXMB_MAGIC)
        return;
    printf("[mbox] frame %u B (%ux%u YUYV, %u words x %u lines)  %u buffers @ 0x%08x + n * 0x%x\n", mb->frame_bytes,
           mb->h_beats * 2u, mb->v_lines, mb->h_beats, mb->v_lines, mb->n_slots, mb->buf_base, mb->buf_stride);
    printf("[mbox] wr_seq %u  rd_seq %u  heartbeat %u (%s)  ring_full %u  dma_errors %u  flushed %u\n", mb->wr_seq,
           mb->rd_seq, mb->heartbeat, alive ? "펌웨어 동작 중" : "멈춤", mb->ring_full, mb->dma_errors, mb->flushed);
    link_str(mb->link_status, ls, sizeof(ls));
    printf("[mbox] link %s\n", ls);
    for (uint32_t i = 0; i < RXMB_SLOTS; i++) {
        const rxmb_slot_t *s = &mb->slot[i];
        if (!s->seq) {
            printf("[mbox] slot %u : -\n", i);
            continue;
        }
        flags_str(s->status, fl, sizeof(fl));
        printf("[mbox] slot %u : #%u  %u B @ 0x%08x  %s  t=%u ms\n", i, s->seq, s->bytes, s->addr, fl, s->t_ms);
    }
}

/* ======================================================================== options */
enum { OPT_NOPNG = 1000, OPT_PATTERN, OPT_KEEP, OPT_POLL, OPT_STATUS, OPT_MBOX };

struct opts {
    const char *dev, *png, *raw;
    unsigned count, poll_ms, timeout_s;
    int pattern, keep_old, status_only;
    uint32_t mbox;
};

static void usage(const char *prog)
{
    printf("usage: %s [options]\n"
           "  Z7015 RX 보드가 받은 프레임을 XDMA 로 가져와 저장한다 (메일박스 폴링)\n"
           "  -d, --dev PREFIX      XDMA 장치 접두어 (기본 %s -> _c2h_0 / _h2c_0)\n"
           "  -n, --count N         N 장 받고 끝 (기본 0 = Ctrl-C 까지)\n"
           "  -p, --png FILE        PNG 파일 이름 틀, %%d / %%04d = 프레임 번호 (기본 %s)\n"
           "      --no-png          PNG 저장 안 함\n"
           "  -r, --raw FILE        YUYV raw 저장 (예: rx_%%d.yuv)\n"
           "      --pattern         ocam_aurora_tx --pattern 프레임 검사 (프레임 번호, 틀린 word 수)\n"
           "      --keep-old        시작 전에 이미 받아 둔 프레임도 처리 (기본: 건너뜀)\n"
           "      --poll-ms MS      메일박스 폴링 간격 (기본 %u ms)\n"
           "  -t, --timeout SEC     SEC 초 동안 새 프레임이 없으면 실패로 끝 (기본 0 = 계속 기다림)\n"
           "      --status          메일박스 상태만 출력\n"
           "      --mbox ADDR       메일박스 주소 (기본 0x%08x)\n"
           "  -v, --verbose\n"
           "  -h, --help\n",
           prog, DEF_DEV, DEF_PNG, DEF_POLL_MS, RXMB_BASE);
}

static int parse_uint(const char *s, unsigned long *out, unsigned long lo, unsigned long hi, const char *what)
{
    char *e;
    errno = 0;
    unsigned long v = strtoul(s, &e, 0);
    if (errno || e == s || *e || v < lo || v > hi) {
        fprintf(stderr, "bad %s '%s' (%lu..%lu)\n", what, s, lo, hi);
        return -1;
    }
    *out = v;
    return 0;
}

static int parse_opts(int argc, char **argv, struct opts *o)
{
    static const struct option lo[] = {
        { "dev", required_argument, 0, 'd' },      { "count", required_argument, 0, 'n' },
        { "png", required_argument, 0, 'p' },      { "no-png", no_argument, 0, OPT_NOPNG },
        { "raw", required_argument, 0, 'r' },      { "pattern", no_argument, 0, OPT_PATTERN },
        { "keep-old", no_argument, 0, OPT_KEEP },  { "poll-ms", required_argument, 0, OPT_POLL },
        { "timeout", required_argument, 0, 't' },  { "status", no_argument, 0, OPT_STATUS },
        { "mbox", required_argument, 0, OPT_MBOX }, { "verbose", no_argument, 0, 'v' },
        { "help", no_argument, 0, 'h' },           { 0, 0, 0, 0 }
    };
    unsigned long v;
    int c;

    memset(o, 0, sizeof(*o));
    o->dev = DEF_DEV;
    o->png = DEF_PNG;
    o->poll_ms = DEF_POLL_MS;
    o->mbox = RXMB_BASE;
    while ((c = getopt_long(argc, argv, "d:n:p:r:t:vh", lo, NULL)) != -1) {
        switch (c) {
        case 'd': o->dev = optarg; break;
        case 'n': if (parse_uint(optarg, &v, 0, 1000000, "count")) return -1; o->count = (unsigned)v; break;
        case 'p': o->png = optarg; break;
        case OPT_NOPNG: o->png = NULL; break;
        case 'r': o->raw = optarg; break;
        case OPT_PATTERN: o->pattern = 1; break;
        case OPT_KEEP: o->keep_old = 1; break;
        case OPT_POLL: if (parse_uint(optarg, &v, 1, 1000, "poll-ms")) return -1; o->poll_ms = (unsigned)v; break;
        case 't': if (parse_uint(optarg, &v, 0, 86400, "timeout")) return -1; o->timeout_s = (unsigned)v; break;
        case OPT_STATUS: o->status_only = 1; break;
        case OPT_MBOX:
            if (parse_uint(optarg, &v, 0, 0x3FFFFF00ul, "mbox") || (v & 0xFFu)) {
                fprintf(stderr, "--mbox must be 256-byte aligned\n");
                return -1;
            }
            o->mbox = (uint32_t)v;
            break;
        case 'v': g_verbose = 1; break;
        case 'h': usage(argv[0]); exit(0);
        default: usage(argv[0]); return -1;
        }
    }
    if (optind < argc) {
        fprintf(stderr, "unexpected argument '%s'\n", argv[optind]);
        return -1;
    }
    return 0;
}

/* ======================================================================== frame */
struct stats {
    unsigned frames, ok, bad, missed;
};

/* seq 프레임 1 장을 읽어서 검사 / 저장. XDMA 읽기 실패면 -1 */
static int process(const struct opts *o, const struct xdma *x, const rxmb_t *mb, uint32_t seq, uint8_t *buf,
                   struct stats *st)
{
    const rxmb_slot_t *s = &mb->slot[rxmb_slot_of(seq)];
    char fl[96], path[512], extra[160] = "";
    uint32_t bytes = s->bytes, crc = 0, mism = 0, pn = 0;
    unsigned w = mb->h_beats * 2u, h = mb->v_lines;
    double t_read = 0;
    int good;

    if (s->seq != seq) {
        fprintf(stderr, "[rx] #%u : slot %u 에 #%u 이 들어 있음 (메일박스 불일치) - 건너뜀\n", seq, rxmb_slot_of(seq),
                s->seq);
        st->missed++;
        return 0;
    }
    if (bytes > mb->buf_stride)
        bytes = mb->buf_stride;
    if (bytes > RXMB_BUF_STRIDE)                       /* 호스트 버퍼 크기 */
        bytes = RXMB_BUF_STRIDE;
    if (bytes) {
        uint64_t t0 = now_ns();
        if (xdma_read(x, buf, (bytes + 3u) & ~3u, s->addr))
            return -1;
        t_read = ms_since(t0);
        crc = crc32_upd(0, buf, bytes);
    }
    flags_str(s->status, fl, sizeof(fl));
    good = (s->status == RXF_OK);
    if (o->pattern && bytes >= 12u) {
        mism = pattern_check(buf, bytes, &pn);
        snprintf(extra, sizeof(extra), "  pattern n=%u mismatch=%u", pn, mism);
        if (mism)
            good = 0;
    }
    st->frames++;
    if (good)
        st->ok++;
    else
        st->bad++;

    printf("[rx] #%u  %u B  crc32=0x%08x  %s  read %.1f ms%s\n", seq, bytes, crc, fl, t_read, extra);
    if (s->status & RXF_LINK_ERR) {
        char ls[256];
        link_str(s->link_status, ls, sizeof(ls));
        printf("[rx]   link %s\n", ls);
    }
    if (g_verbose)
        printf("[rx]   slot %u @ 0x%08x  fw t=%u ms\n", rxmb_slot_of(seq), s->addr, s->t_ms);

    if (o->png && bytes >= mb->frame_bytes && w && h && (size_t)w * h * 2u == mb->frame_bytes) {
        fmt_path(path, sizeof(path), o->png, seq);
        if (!save_png_yuyv(path, buf, w, h, w * 2u))
            printf("[save] %s\n", path);
    }
    if (o->raw && bytes) {
        fmt_path(path, sizeof(path), o->raw, seq);
        if (!save_raw(path, buf, bytes))
            printf("[save] %s\n", path);
    }
    fflush(stdout);
    return 0;
}

/* ======================================================================== main */
int main(int argc, char **argv)
{
    struct opts o;
    struct xdma x = { -1, -1, "", "" };
    struct stats st = { 0, 0, 0, 0 };
    rxmb_t *mb = NULL;
    uint8_t *buf = NULL;
    int rc = 1;

    if (parse_opts(argc, argv, &o))
        return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);                /* tee / 파일로 보낼 때도 줄마다 바로 출력 */
    crc_init();

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (posix_memalign((void **)&mb, 4096, 4096) || posix_memalign((void **)&buf, 4096, RXMB_BUF_STRIDE)) {
        fprintf(stderr, "out of memory\n");
        return 1;
    }
    memset(mb, 0, 4096);
    if (xdma_open(&x, o.dev))
        goto out;

    /* ---- 상태만 출력 */
    if (o.status_only) {
        if (xdma_read(&x, mb, sizeof(*mb), o.mbox))
            goto out;
        uint32_t hb = mb->heartbeat;
        sleep_ms(300);
        rxmb_t mb2;
        if (xdma_read(&x, &mb2, sizeof(mb2), o.mbox))
            goto out;
        print_mbox(&mb2, o.mbox, mb2.magic == RXMB_MAGIC && mb2.heartbeat != hb);
        rc = (mb2.magic == RXMB_MAGIC) ? 0 : 1;
        goto out;
    }

    printf("[host] %s / %s  mailbox 0x%08x  poll %u ms  png %s%s%s\n", x.c2h_path, x.h2c_path, o.mbox, o.poll_ms,
           o.png ? o.png : "off", o.raw ? "  raw " : "", o.raw ? o.raw : "");

    uint32_t host_rd = 0, boot_id = 0, last_hb = 0;
    int synced = 0, first_sync = 1, warned_fw = 0, warned_hb = 0, failed = 0;
    uint64_t t_hb = now_ns(), t_frame = now_ns();

    while (!g_stop) {
        if (xdma_read(&x, mb, sizeof(*mb), o.mbox)) {
            failed = 1;
            break;
        }
        if (mb->magic != RXMB_MAGIC || mb->version != RXMB_VERSION) {
            if (!warned_fw)
                printf("[host] Z7015 펌웨어를 기다리는 중 (메일박스 magic=0x%08x version=%u) - z7015_rx_fw 실행 확인\n",
                       mb->magic, mb->version);
            warned_fw = 1;
            synced = 0;
            goto next;
        }
        warned_fw = 0;

        /* ---- 처음, 또는 펌웨어가 다시 시작했을 때 rd_seq 를 맞춘다 */
        if (!synced || mb->boot_id != boot_id) {
            uint32_t oldest = mb->wr_seq > RXMB_SLOTS ? mb->wr_seq - RXMB_SLOTS : 0u;
            if (first_sync && !o.keep_old) {
                if (mb->wr_seq != mb->rd_seq && mb->wr_seq - mb->rd_seq <= RXMB_SLOTS)
                    printf("[host] 이전에 받아 둔 프레임 %u 장은 건너뜀 (--keep-old 로 처리)\n",
                           mb->wr_seq - mb->rd_seq);
                host_rd = mb->wr_seq;
            } else if (first_sync) {
                host_rd = mb->rd_seq;                      /* --keep-old : 펌웨어가 아직 갖고 있는 것부터 */
                if (mb->wr_seq - host_rd > RXMB_SLOTS)
                    host_rd = oldest;
            } else if (mb->boot_id != boot_id) {
                printf("[host] Z7015 펌웨어가 다시 시작됨 (boot_id 0x%08x -> 0x%08x)\n", boot_id, mb->boot_id);
                host_rd = oldest;                          /* 재시작 뒤에 받은 프레임은 모두 새 것 */
            }                                              /* 같은 펌웨어 : host_rd 그대로 */
            boot_id = mb->boot_id;
            if (host_write(&x, o.mbox, host_rd)) {
                failed = 1;
                break;
            }
            char ls[256];
            link_str(mb->link_status, ls, sizeof(ls));
            printf("[host] Z7015 펌웨어 boot_id 0x%08x  state %s  frame %u B (%ux%u)  wr_seq %u\n", mb->boot_id,
                   state_str(mb->state), mb->frame_bytes, mb->h_beats * 2u, mb->v_lines, mb->wr_seq);
            printf("[host] link %s\n", ls);
            printf("[host] 수신 대기 중 - ZCU104 에서 트리거\n");
            fflush(stdout);
            synced = 1;
            first_sync = 0;
            last_hb = mb->heartbeat;
            t_hb = now_ns();
        }

        /* ---- 펌웨어 heartbeat (100 ms 마다 증가) */
        if (mb->heartbeat != last_hb) {
            last_hb = mb->heartbeat;
            t_hb = now_ns();
            if (warned_hb)
                printf("[host] 펌웨어 heartbeat 다시 들어옴\n");
            warned_hb = 0;
        } else if (!warned_hb && ms_since(t_hb) > HB_STALL_MS) {
            printf("[host] 펌웨어 heartbeat 가 1 초 넘게 멈춤 (Z7015 펌웨어가 멈췄거나 JTAG 로 정지됨)\n");
            warned_hb = 1;
        }

        /* ---- 새 프레임 */
        if (mb->wr_seq - host_rd > RXMB_SLOTS) {           /* 정상 동작에서는 생기지 않는다 */
            unsigned lost = mb->wr_seq - host_rd - RXMB_SLOTS;
            printf("[host] 프레임 %u 장을 놓침 (ring 을 넘음)\n", lost);
            st.missed += lost;
            host_rd = mb->wr_seq - RXMB_SLOTS;
        }
        while (host_rd != mb->wr_seq && !g_stop) {
            uint32_t seq = host_rd + 1u;
            if (process(&o, &x, mb, seq, buf, &st)) {
                failed = 1;
                break;
            }
            host_rd = seq;
            if (host_write(&x, o.mbox, host_rd)) {
                failed = 1;
                break;
            }
            t_frame = now_ns();
            if (o.count && st.frames >= o.count) {
                g_stop = 1;
                break;
            }
        }
        if (failed)
            break;
next:
        if (o.timeout_s && !g_stop && ms_since(t_frame) > o.timeout_s * 1000.0) {
            fprintf(stderr, "[host] %u 초 동안 새 프레임 없음 - 끝\n", o.timeout_s);
            failed = 1;
            break;
        }
        if (!g_stop)
            sleep_ms(o.poll_ms);
    }

    printf("[host] done : %u frames (%u ok, %u bad%s)\n", st.frames, st.ok, st.bad,
           st.missed ? ", 놓친 프레임 있음" : "");
    rc = (failed || st.bad || st.missed || (o.count && st.frames < o.count)) ? 1 : 0;
out:
    xdma_close(&x);
    free(mb);
    free(buf);
    return rc;
}
