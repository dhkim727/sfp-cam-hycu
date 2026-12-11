#!/bin/bash
#==============================================================================
# zcu104_tx_setup.sh  -  ZCU104 (Ubuntu 22.04) : 부팅 후 1 번 실행하면 ocam_aurora_tx 를 바로 쓸 수 있게 한다
#
#   sudo ./zcu104_tx_setup.sh            준비 (이미 준비돼 있으면 확인만 한다)
#   sudo ./zcu104_tx_setup.sh --reload   overlay 와 pl_mm2s 를 내렸다가 다시 올린다
#   sudo ./zcu104_tx_setup.sh --down     overlay 와 pl_mm2s 를 내린다 (앱을 먼저 끝낼 것)
#   sudo ./zcu104_tx_setup.sh --check    아무것도 바꾸지 않고 상태만 출력한다
#
#   이 스크립트와 같은 폴더에 둔다 (PC 의 sw/zcu104_linux 폴더를 통째로 보드에 복사):
#     zcu104_aurora_tx.dtso                      -> zcu104_aurora_tx.dtbo  (dtc)
#     pl_mm2s/pl_mm2s.c, pl_mm2s/pl_mm2s_ioctl.h -> pl_mm2s/pl_mm2s.ko     (커널 헤더, 커널이 바뀌면 다시)
#     ocam_aurora_tx.c                           -> ocam_aurora_tx         (gcc)
#   빌드는 필요할 때만, sudo 를 실행한 사용자 권한으로 한다 (파일이 root 소유가 되지 않게).
#   필요 패키지 : device-tree-compiler, build-essential, linux-headers-$(uname -r)
#
#   순서 : 점검 (PL 구성, configfs, 커널 인자, PL 클럭) -> 빌드 -> 예전 overlay / pl_mm2s 정리
#          -> uio_pdrv_genirq -> overlay 적용 -> pl_mm2s 로드 -> 확인 (/dev/pl_mm2s, UIO, 링크, 카메라)
#==============================================================================
set -u -o pipefail

BUF_SIZE=8388608                 # pl_mm2s DMA 버퍼 (1280x720 YUYV 1,843,200 B 이상)
MAX_LEN=16777215                 # AXI DMA Buffer Length Register 24-bit -> 1 회 전송 한도
OVL_NAME=aurora_tx               # configfs overlay 디렉터리 이름
OLD_OVLS="pl_mm2s"               # 요구사항 문서 예제 overlay 이름 (있으면 내린다)
DMA_DEV=a0000000.dma             # overlay 가 만드는 플랫폼 장치
GPIO_DEV=a0010000.gpio

R=${AURORA_TEST_ROOT:-}          # 시험용 가짜 루트 (평소에는 비어 있다)
DIR=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
DTSO=$DIR/zcu104_aurora_tx.dtso
DTBO=$DIR/zcu104_aurora_tx.dtbo
DRV=$DIR/pl_mm2s
KO=$DRV/pl_mm2s.ko
APP_SRC=$DIR/ocam_aurora_tx.c
APP=$DIR/ocam_aurora_tx
OVL_ROOT=$R/sys/kernel/config/device-tree/overlays
OVL=$OVL_ROOT/$OVL_NAME
PLAT=$R/sys/bus/platform
KREL=$(uname -r)
KBUILD=$R/lib/modules/$KREL/build
WARNS=0

usage()
{
    sed -n '3,8p' "$0" | sed 's/^#//'
}

ok()   { printf '[ OK ] %s\n' "$*"; }
info() { printf '[    ] %s\n' "$*"; }
warn() { printf '[WARN] %s\n' "$*"; WARNS=$((WARNS + 1)); }
die()  { printf '[FAIL] %s\n' "$*" >&2; exit 1; }

case "${1:-}" in
    "" | --up) MODE=up ;;
    --reload)  MODE=reload ;;
    --down)    MODE=down ;;
    --check)   MODE=check ;;
    -h | --help) usage; exit 0 ;;
    *) echo "unknown option: $1" >&2; usage; exit 2 ;;
esac

if [ "$(id -u)" -ne 0 ] && [ -z "$R" ]; then
    exec sudo bash "$0" "$@"                # root 권한으로 다시 실행
fi

# sudo 를 실행한 사용자 권한으로 (빌드 산출물이 root 소유가 되지 않게)
as_user()
{
    if [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != root ] && [ -z "$R" ]; then
        sudo -u "$SUDO_USER" -- "$@"
    else
        "$@"
    fi
}

# 경로가 생길 때까지 최대 $2 초 기다린다
wait_for()
{
    local i
    for ((i = 0; i < $2 * 10; i++)); do
        [ -e "$1" ] && return 0
        sleep 0.1
    done
    [ -e "$1" ]
}

dmesg_tail()
{
    dmesg 2>/dev/null | tail -n "${1:-15}" | sed 's/^/         /'
}

ovl_applied() { [ "$(cat "$OVL/status" 2>/dev/null)" = applied ]; }
mod_loaded()  { [ -d "$R/sys/module/pl_mm2s" ]; }
mod_param()   { cat "$R/sys/module/pl_mm2s/parameters/$1" 2>/dev/null; }

# /dev/pl_mm2s 를 열고 있는 프로세스가 있는가
dev_in_use()
{
    [ -e "$R/dev/pl_mm2s" ] || return 1
    if command -v fuser >/dev/null 2>&1; then
        fuser -s "$R/dev/pl_mm2s" 2>/dev/null
        return
    fi
    find "$R"/proc/[0-9]*/fd -lname "*pl_mm2s*" 2>/dev/null | grep -q .
}

# axi_gpio_link UIO 장치 이름 (map0 주소 0xa0010000)
uio_name()
{
    local u
    for u in "$R"/sys/class/uio/uio*; do
        [ -r "$u/maps/map0/addr" ] || continue
        case "$(cat "$u/maps/map0/addr")" in
            0x00000000a0010000 | 0xa0010000) echo "$(basename "$u") ($(cat "$u/name"))"; return 0 ;;
        esac
    done
    return 1
}

#------------------------------------------------------------------------------ 점검
check_pl()
{
    local st
    st=$(cat "$R/sys/class/fpga_manager/fpga0/state" 2>/dev/null || echo "?")
    [ "$st" = operating ] ||
        die "PL 이 구성되지 않음 (fpga0 state=$st). 커스텀 부트 이미지로 부팅했는지 xlnx-config -q 로 확인 (이 상태로 overlay 를 올리면 멈춘다)"
    ok "PL 구성됨 (fpga0 operating)"
}

check_configfs()
{
    if [ ! -d "$OVL_ROOT" ] && [ -z "$R" ] && [ "$MODE" != check ]; then
        mountpoint -q /sys/kernel/config || mount -t configfs none /sys/kernel/config 2>/dev/null
    fi
    [ -d "$OVL_ROOT" ] || die "$OVL_ROOT 없음 - 커널에 configfs overlay (CONFIG_OF_CONFIGFS) 가 없다"
    ok "configfs overlay 사용 가능"
}

check_cmdline()
{
    local c
    c=" $(cat "$R/proc/cmdline" 2>/dev/null) "
    case "$c" in
        *" uio_pdrv_genirq.of_id=generic-uio "*) ok "커널 인자 uio_pdrv_genirq.of_id=generic-uio" ;;
        *) info "커널 인자에 uio_pdrv_genirq.of_id=generic-uio 없음 - UIO 는 driver_override 로 붙인다" ;;
    esac
    case "$c" in
        *" clk_ignore_unused "*) ok "커널 인자 clk_ignore_unused" ;;
        *) info "커널 인자에 clk_ignore_unused 없음 (권장 : 부팅 직후 PL 클럭 차단 방지)" ;;
    esac
}

check_clock()
{
    local d=$R/sys/kernel/debug/clk/pl0_ref rate cnt
    if [ ! -d "$d" ] && [ -z "$R" ] && [ "$MODE" != check ]; then
        mountpoint -q /sys/kernel/debug || mount -t debugfs none /sys/kernel/debug 2>/dev/null
    fi
    if [ ! -r "$d/clk_rate" ]; then
        info "pl0_ref 클럭 정보 없음 (debugfs) - 건너뜀"
        return
    fi
    rate=$(cat "$d/clk_rate")
    cnt=$(cat "$d/clk_enable_count" 2>/dev/null || echo "?")
    if [ "$rate" -ge 99000000 ] && [ "$rate" -le 101000000 ]; then
        ok "pl_clk0 (pl0_ref) $rate Hz, enable_count $cnt"
    else
        warn "pl_clk0 (pl0_ref) $rate Hz - 설계 값 100 MHz 와 다르다 (FSBL / XSA 확인)"
    fi
}

# overlay 가 아닌 곳 (골든 dtb 등) 에 같은 주소의 노드가 있는가
check_dt_conflict()
{
    local d n=""
    while IFS= read -r d; do
        [ -n "$d" ] || continue
        case "$(tr -d '\0' < "$d/status" 2>/dev/null)" in disabled*) continue ;; esac
        n="$n         ${d#"$R"}"$'\n'
    done < <(find "$R/proc/device-tree/" -maxdepth 3 -type d \( -name '*@a0000000' -o -name '*@a0010000' \) \
                 ! -name 'dma-channel@*' 2>/dev/null)
    [ -z "$n" ] && return 0
    die "overlay 를 내렸는데도 같은 PL 주소의 노드가 남아 있다 (골든 dtb 또는 다른 overlay):
${n}         다른 overlay 는 ls $OVL_ROOT 로 확인해서 내리고, 골든 dtb 노드는 status 를 disabled 로 (요구사항 문서 2.3.6)"
}

#------------------------------------------------------------------------------ 빌드
ko_ok()
{
    local vm
    [ -f "$KO" ] || return 1
    vm=$(modinfo -F vermagic "$KO" 2>/dev/null | awk '{print $1}')
    [ "$vm" = "$KREL" ]
}

build_dtbo()
{
    if [ -f "$DTSO" ]; then
        if [ -f "$DTBO" ] && [ ! "$DTSO" -nt "$DTBO" ]; then
            ok "overlay $(basename "$DTBO") (최신)"
            return
        fi
        command -v dtc >/dev/null 2>&1 || die "dtc 없음 - sudo apt install device-tree-compiler"
        as_user dtc -@ -q -I dts -O dtb -o "$DTBO" "$DTSO" || die "dtc 실패 : $DTSO"
        ok "overlay 빌드 : $(basename "$DTBO")"
    elif [ -f "$DTBO" ]; then
        ok "overlay $(basename "$DTBO") (소스 없음, 있는 파일 사용)"
    elif [ -f /opt/pl/zcu104_aurora_tx.dtbo ]; then
        DTBO=/opt/pl/zcu104_aurora_tx.dtbo
        ok "overlay $DTBO"
    else
        die "zcu104_aurora_tx.dtso / .dtbo 가 $DIR 에 없다"
    fi
}

build_ko()
{
    if [ ! -f "$DRV/pl_mm2s.c" ]; then
        if ko_ok; then
            ok "pl_mm2s.ko (소스 없음, 있는 파일 사용)"
            return
        fi
        if [ -f /opt/pl/pl_mm2s.ko ]; then
            KO=/opt/pl/pl_mm2s.ko
            ko_ok && { ok "pl_mm2s.ko : $KO"; return; }
        fi
        die "pl_mm2s 소스 ($DRV/pl_mm2s.c) 도, 지금 커널 ($KREL) 용 pl_mm2s.ko 도 없다"
    fi
    if ko_ok && [ ! "$DRV/pl_mm2s.c" -nt "$KO" ] && [ ! "$DRV/pl_mm2s_ioctl.h" -nt "$KO" ]; then
        ok "pl_mm2s.ko (커널 $KREL, 최신)"
        return
    fi
    [ -d "$KBUILD" ] || die "커널 헤더 없음 ($KBUILD) - sudo apt install linux-headers-$KREL"
    if [ ! -f "$DRV/Makefile" ] && [ ! -f "$DRV/Kbuild" ]; then
        # shellcheck disable=SC2016   # $1 은 안쪽 sh 의 인자
        as_user sh -c 'echo "obj-m := pl_mm2s.o" > "$1"' sh "$DRV/Kbuild" || die "$DRV/Kbuild 생성 실패"
        info "pl_mm2s/Kbuild 생성 (Makefile 대신)"
    fi
    info "pl_mm2s.ko 빌드 중 (커널 $KREL) ..."
    # shellcheck disable=SC2016   # $1, $@ 는 안쪽 sh 의 인자
    if ! as_user sh -c 'log=$1; shift; "$@" > "$log" 2>&1' sh "$DRV/build.log" \
            make -C "$KBUILD" M="$DRV" modules; then
        tail -n 20 "$DRV/build.log" | sed 's/^/         /'
        die "pl_mm2s.ko 빌드 실패 ($DRV/build.log)"
    fi
    ko_ok || die "빌드한 pl_mm2s.ko 가 지금 커널 ($KREL) 용이 아니다"
    ok "pl_mm2s.ko 빌드 (커널 $KREL)"
}

build_app()
{
    if [ -f "$APP_SRC" ]; then
        if [ -x "$APP" ] && [ ! "$APP_SRC" -nt "$APP" ]; then
            ok "ocam_aurora_tx (최신)"
            return
        fi
        command -v gcc >/dev/null 2>&1 || die "gcc 없음 - sudo apt install build-essential"
        as_user gcc -O2 -Wall -I "$DRV" -o "$APP" "$APP_SRC" || die "ocam_aurora_tx 빌드 실패"
        ok "ocam_aurora_tx 빌드"
    elif [ -x "$APP" ]; then
        ok "ocam_aurora_tx (소스 없음, 있는 파일 사용)"
    else
        die "ocam_aurora_tx.c / ocam_aurora_tx 가 $DIR 에 없다"
    fi
}

#------------------------------------------------------------------------------ 내리기 / 올리기
bring_down()
{
    local o
    if dev_in_use; then
        die "/dev/pl_mm2s 를 쓰는 프로세스가 있다 - ocam_aurora_tx 를 끝낸 뒤 다시 실행"
    fi
    if mod_loaded; then
        rmmod pl_mm2s || die "rmmod pl_mm2s 실패"
        ok "pl_mm2s 내림"
    fi
    for o in "$OVL_NAME" $OLD_OVLS; do
        [ -d "$OVL_ROOT/$o" ] || continue
        rmdir "$OVL_ROOT/$o" || die "overlay $o 제거 실패 (ls $OVL_ROOT 로 다른 overlay 확인)"
        ok "overlay $o 제거"
    done
}

uio_bind()
{
    local d=$PLAT/devices/$GPIO_DEV n
    if [ ! -e "$d" ]; then
        warn "$GPIO_DEV 장치 없음 - 앱은 링크 상태 확인 없이 동작한다"
        return
    fi
    if ! wait_for "$d/driver" 2 && [ -d "$PLAT/drivers/uio_pdrv_genirq" ]; then
        echo uio_pdrv_genirq > "$d/driver_override" 2>/dev/null
        echo "$GPIO_DEV" > "$PLAT/drivers/uio_pdrv_genirq/bind" 2>/dev/null
        wait_for "$d/driver" 2 && info "UIO 를 driver_override 로 붙임"
    fi
    if n=$(uio_name); then
        ok "UIO $n = axi_gpio_link (링크 상태 / 제어)"
    else
        warn "axi_gpio_link 에 UIO 가 붙지 않음 - 앱은 /dev/mem 으로 링크 상태를 읽는다"
    fi
}

bring_up()
{
    local need=0 o
    ovl_applied || need=1
    if ovl_applied && ! cmp -s "$OVL/dtbo" "$DTBO"; then
        info "적용된 overlay 가 $(basename "$DTBO") 와 다르다 - 다시 올린다"
        need=1
    fi
    if mod_loaded && { [ "$(mod_param max_len)" != "$MAX_LEN" ] || [ "$(mod_param buf_size)" != "$BUF_SIZE" ]; }; then
        info "pl_mm2s 파라미터가 다르다 (buf_size=$(mod_param buf_size) max_len=$(mod_param max_len)) - 다시 올린다"
        need=1
    fi
    mod_loaded && [ -e "$R/dev/pl_mm2s" ] || need=1
    for o in $OLD_OVLS; do
        [ -d "$OVL_ROOT/$o" ] && { info "예전 overlay $o 가 있다 - 내리고 새로 올린다"; need=1; }
    done
    [ "$MODE" = reload ] && need=1
    if [ "$need" -eq 0 ]; then
        ok "이미 올라가 있음 (overlay $OVL_NAME, pl_mm2s buf_size=$BUF_SIZE max_len=$MAX_LEN)"
        return
    fi

    bring_down
    check_dt_conflict

    modprobe uio_pdrv_genirq 2>/dev/null || info "uio_pdrv_genirq 모듈 없음 (커널 내장이면 정상)"
    mkdir "$OVL" || die "mkdir $OVL 실패"
    if ! cat "$DTBO" > "$OVL/dtbo"; then
        dmesg_tail
        rmdir "$OVL" 2>/dev/null
        die "overlay 적용 실패 (base dtb 에 __symbols__ 가 없으면 요구사항 문서 2.3.2)"
    fi
    for ((o = 0; o < 20; o++)); do
        ovl_applied && break
        sleep 0.1
    done
    if ! ovl_applied; then
        dmesg_tail
        rmdir "$OVL" 2>/dev/null
        die "overlay 상태가 applied 가 아니다"
    fi
    ok "overlay $OVL_NAME 적용 ($(basename "$DTBO"))"

    [ -z "$R" ] && command -v udevadm >/dev/null 2>&1 && udevadm settle -t 5 2>/dev/null
    if ! wait_for "$PLAT/devices/$DMA_DEV/driver" 5; then
        dmesg_tail
        die "AXI DMA ($DMA_DEV) 에 xilinx_dma 드라이버가 붙지 않음"
    fi
    ok "AXI DMA $DMA_DEV -> $(basename "$(readlink -f "$PLAT/devices/$DMA_DEV/driver")")"
    uio_bind

    insmod "$KO" buf_size="$BUF_SIZE" max_len="$MAX_LEN" || { dmesg_tail 5; die "insmod $KO 실패"; }
    if ! wait_for "$R/dev/pl_mm2s" 5; then
        dmesg_tail 8
        die "/dev/pl_mm2s 가 생기지 않음 (pl_mm2s probe 실패 : compatible / dmas 확인)"
    fi
    ok "pl_mm2s 로드 : /dev/pl_mm2s (buf_size $BUF_SIZE, max_len $MAX_LEN)"
}

#------------------------------------------------------------------------------ 확인
verify()
{
    local out n
    if [ -e "$R/dev/pl_mm2s" ]; then
        ok "/dev/pl_mm2s 있음 (pl_mm2s buf_size=$(mod_param buf_size) max_len=$(mod_param max_len))"
    else
        warn "/dev/pl_mm2s 없음 - 준비되지 않았다 (sudo $0)"
    fi
    if [ "$MODE" = check ]; then
        if ovl_applied; then ok "overlay $OVL_NAME applied"; else warn "overlay $OVL_NAME 없음"; fi
        if n=$(uio_name); then ok "UIO $n"; else info "axi_gpio_link UIO 없음"; fi
    fi

    if [ -x "$APP" ] && [ -e "$R/dev/pl_mm2s" ]; then          # PL 클럭이 켜진 뒤에만 링크 레지스터를 읽는다
        out=$("$APP" --status 2>&1)
        while IFS= read -r n; do printf '         %s\n' "$n"; done <<< "$out"
        case "$out" in
            *"ch_up=1"*) ok "Aurora TX channel_up" ;;
            *) warn "Aurora TX channel_up 아님 - 광 연결, Z7015 전원과 PL 구성 확인 (TX 는 1 초마다 링크를 다시 맞춘다)" ;;
        esac
    fi

    if command -v lsusb >/dev/null 2>&1; then
        out=$(lsusb -t 2>/dev/null | grep -i 'Driver=uvcvideo')
        case "$out" in
            *5000M*) ok "카메라 (uvcvideo) USB 3.0 (5000M)" ;;
            "")      warn "UVC 카메라가 보이지 않음 - oCam USB 연결 확인" ;;
            *)       warn "카메라가 USB 3.0 이 아닌 속도로 연결됨 : $(echo "$out" | grep -o '[0-9]*M$' | head -n 1) - 1280x720 30 fps 가 안 될 수 있다" ;;
        esac
    fi
    if [ -x "$APP" ] && [ "$MODE" != down ]; then
        out=$("$APP" --list 2>&1)
        case "$out" in
            *"1280x720"*) ok "카메라 형식 1280x720 지원 ($(echo "$out" | head -n 1 | sed 's/^\[cam\] //'))" ;;
            *"no V4L2"*)  warn "V4L2 카메라 장치 없음" ;;
            *)            warn "카메라가 1280x720 을 지원하지 않는다 (ocam_aurora_tx --list 확인)" ;;
        esac
    fi
}

#------------------------------------------------------------------------------ main
echo "=== zcu104_tx_setup ($MODE)  kernel $KREL  folder $DIR"
case "$MODE" in
    down)
        bring_down
        ok "내림 완료 (PL 클럭을 다른 드라이버가 잡고 있지 않으면 DMA / GPIO 는 멈춘 상태)"
        exit 0
        ;;
    check)
        check_pl
        check_configfs
        check_cmdline
        check_clock
        verify
        ;;
    up | reload)
        check_pl
        check_configfs
        check_cmdline
        check_clock
        build_dtbo
        build_ko
        build_app
        bring_up
        verify
        ;;
esac

if [ "$MODE" != check ]; then
    echo
    if [ "$WARNS" -eq 0 ]; then
        ok "준비 완료. 실행 예 :"
    else
        printf '[WARN] 준비는 끝났지만 경고 %d 개 (위 내용 확인). 실행 예 :\n' "$WARNS"
    fi
    echo "         sudo $APP                    카메라 1장 송신"
    echo "         sudo $APP --pattern 0        시험 패턴 1장 (RX --pattern 으로 검사)"
    echo "         sudo $APP --raw tx.yuv --png tx.png   보낸 프레임도 저장"
fi
exit 0
