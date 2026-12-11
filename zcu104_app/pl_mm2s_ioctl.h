/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef PL_MM2S_IOCTL_H
#define PL_MM2S_IOCTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define PL_MM2S_IOC_MAGIC	'M'

/* 버퍼 오프셋 0부터 len 바이트를 MM2S로 전송하고 완료까지 대기 */
#define PL_MM2S_IOC_START	_IOW(PL_MM2S_IOC_MAGIC, 1, __u32)

/* 드라이버가 할당한 DMA 버퍼 크기 조회 (mmap 크기 결정용) */
#define PL_MM2S_IOC_GET_SIZE	_IOR(PL_MM2S_IOC_MAGIC, 2, __u32)

#endif /* PL_MM2S_IOCTL_H */
