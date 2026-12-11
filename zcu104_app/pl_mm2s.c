// SPDX-License-Identifier: GPL-2.0
/*
 * pl_mm2s.c - PL AXI DMA MM2S 클라이언트 드라이버 (dmaengine 사용)
 *
 * DT overlay 의 compatible = "acme,pl-mm2s" 노드에 바인딩한다.
 *   dmas = <&axi_dma_0 0>;  dma-names = "tx";
 *   reg  = <...>;           (선택) PL 소비자 제어 레지스터
 *
 * 사용자 인터페이스: /dev/pl_mm2s
 *   mmap  : DMA 버퍼 (오프셋 0부터, coherent 매핑)
 *   ioctl : PL_MM2S_IOC_GET_SIZE, PL_MM2S_IOC_START
 *
 * 대상 커널: 5.15 (Ubuntu 22.04 xilinx-zynqmp)
 */
#include <linux/completion.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/uaccess.h>

#include "pl_mm2s_ioctl.h"

#define DRV_NAME		"pl_mm2s"

/* (선택) PL 소비자 로직 제어 레지스터 - 실제 PL 설계에 맞게 수정 */
#define PL_CTRL_START		0x00	/* 1 쓰기 = 수신 시작 */
#define PL_CTRL_LENGTH		0x04	/* 이번 전송 바이트 수 */

static unsigned int buf_size = 4 * 1024 * 1024;
module_param(buf_size, uint, 0444);
MODULE_PARM_DESC(buf_size, "DMA buffer size in bytes");

/* AXI DMA 'Width of Buffer Length Register' 와 일치시킬 것 (26비트 기준) */
static unsigned int max_len = (1U << 26) - 1;
module_param(max_len, uint, 0444);
MODULE_PARM_DESC(max_len, "Max bytes per transfer (2^LengthWidth - 1)");

static unsigned int timeout_ms = 1000;
module_param(timeout_ms, uint, 0644);
MODULE_PARM_DESC(timeout_ms, "Transfer timeout in ms");

struct pl_mm2s {
	struct device		*dev;
	struct dma_chan		*chan;
	struct device		*dma_dev;	/* 실제 DMA를 수행하는 AXI DMA 디바이스 */
	void			*buf;		/* 커널 가상 주소 */
	dma_addr_t		buf_dma;	/* AXI DMA가 사용할 버스 주소 */
	size_t			buf_size;
	void __iomem		*ctrl;		/* (선택) PL 제어 레지스터 */
	struct completion	done;
	struct mutex		lock;		/* 전송은 한 번에 하나 */
	struct miscdevice	misc;
};

static void pl_mm2s_dma_done(void *param)
{
	struct pl_mm2s *p = param;

	complete(&p->done);
}

static int pl_mm2s_xfer(struct pl_mm2s *p, u32 len)
{
	struct dma_async_tx_descriptor *desc;
	dma_cookie_t cookie;
	enum dma_status status;

	if (!len || len > p->buf_size || len > max_len)
		return -EINVAL;

	desc = dmaengine_prep_slave_single(p->chan, p->buf_dma, len,
					   DMA_MEM_TO_DEV,
					   DMA_PREP_INTERRUPT | DMA_CTRL_ACK);
	if (!desc) {
		dev_err(p->dev, "prep_slave_single failed (len=%u)\n", len);
		return -EIO;
	}

	desc->callback = pl_mm2s_dma_done;
	desc->callback_param = p;
	reinit_completion(&p->done);

	cookie = dmaengine_submit(desc);
	if (dma_submit_error(cookie))
		return -EIO;

	/* PL 소비자를 먼저 준비시킨 뒤 DMA를 시작한다 (START 레지스터가 있는 설계) */
	if (p->ctrl) {
		iowrite32(len, p->ctrl + PL_CTRL_LENGTH);
		iowrite32(1, p->ctrl + PL_CTRL_START);
	}

	dma_async_issue_pending(p->chan);

	if (!wait_for_completion_timeout(&p->done,
					 msecs_to_jiffies(timeout_ms))) {
		dev_err(p->dev, "MM2S timeout (len=%u)\n", len);
		dmaengine_terminate_sync(p->chan);
		return -ETIMEDOUT;
	}

	status = dmaengine_tx_status(p->chan, cookie, NULL);
	if (status != DMA_COMPLETE) {
		dev_err(p->dev, "MM2S failed (status=%d)\n", status);
		return -EIO;
	}
	return 0;
}

static struct pl_mm2s *to_pl_mm2s(struct file *f)
{
	/* misc 코어가 open 시 file->private_data 에 miscdevice 포인터를 넣어 준다 */
	return container_of(f->private_data, struct pl_mm2s, misc);
}

static long pl_mm2s_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct pl_mm2s *p = to_pl_mm2s(f);
	u32 val;
	int ret;

	switch (cmd) {
	case PL_MM2S_IOC_START:
		if (copy_from_user(&val, (void __user *)arg, sizeof(val)))
			return -EFAULT;
		if (mutex_lock_interruptible(&p->lock))
			return -ERESTARTSYS;
		ret = pl_mm2s_xfer(p, val);
		mutex_unlock(&p->lock);
		return ret;

	case PL_MM2S_IOC_GET_SIZE:
		val = p->buf_size;
		if (copy_to_user((void __user *)arg, &val, sizeof(val)))
			return -EFAULT;
		return 0;

	default:
		return -ENOTTY;
	}
}

static int pl_mm2s_mmap(struct file *f, struct vm_area_struct *vma)
{
	struct pl_mm2s *p = to_pl_mm2s(f);
	size_t size = vma->vm_end - vma->vm_start;

	if (vma->vm_pgoff != 0 || size > PAGE_ALIGN(p->buf_size))
		return -EINVAL;

	/* 커널 쪽과 같은 메모리 속성으로 사용자 공간에 매핑한다 */
	return dma_mmap_coherent(p->dma_dev, vma, p->buf, p->buf_dma, size);
}

static const struct file_operations pl_mm2s_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= pl_mm2s_ioctl,
	.mmap		= pl_mm2s_mmap,
};

static int pl_mm2s_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *res;
	struct pl_mm2s *p;
	int ret;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	p->dev = dev;
	mutex_init(&p->lock);
	init_completion(&p->done);

	/* 선택: reg 가 있으면 PL 제어 레지스터로 사용 */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (res) {
		p->ctrl = devm_ioremap_resource(dev, res);
		if (IS_ERR(p->ctrl))
			return PTR_ERR(p->ctrl);
	}

	/* DT 의 dmas / dma-names = "tx" 로 AXI DMA MM2S 채널 획득 */
	p->chan = dma_request_chan(dev, "tx");
	if (IS_ERR(p->chan))
		return dev_err_probe(dev, PTR_ERR(p->chan),
				     "failed to get 'tx' DMA channel\n");

	/*
	 * 버퍼는 반드시 실제 DMA를 수행하는 AXI DMA 디바이스 기준으로 할당한다.
	 * DMA 마스크(xlnx,addrwidth)와 캐시 일관성 속성이 이 디바이스에 붙어 있다.
	 */
	p->dma_dev = p->chan->device->dev;
	p->buf_size = PAGE_ALIGN(buf_size);
	p->buf = dma_alloc_coherent(p->dma_dev, p->buf_size, &p->buf_dma,
				    GFP_KERNEL);
	if (!p->buf) {
		ret = -ENOMEM;
		goto err_release;
	}

	p->misc.minor	= MISC_DYNAMIC_MINOR;
	p->misc.name	= DRV_NAME;
	p->misc.fops	= &pl_mm2s_fops;
	p->misc.parent	= dev;
	ret = misc_register(&p->misc);
	if (ret)
		goto err_free;

	platform_set_drvdata(pdev, p);
	dev_info(dev, "MM2S ready: buf=%zu bytes, dma=%pad, chan=%s\n",
		 p->buf_size, &p->buf_dma, dma_chan_name(p->chan));
	return 0;

err_free:
	dma_free_coherent(p->dma_dev, p->buf_size, p->buf, p->buf_dma);
err_release:
	dma_release_channel(p->chan);
	return ret;
}

static int pl_mm2s_remove(struct platform_device *pdev)
{
	struct pl_mm2s *p = platform_get_drvdata(pdev);

	misc_deregister(&p->misc);
	dmaengine_terminate_sync(p->chan);
	dma_free_coherent(p->dma_dev, p->buf_size, p->buf, p->buf_dma);
	dma_release_channel(p->chan);
	return 0;
}

static const struct of_device_id pl_mm2s_of_match[] = {
	{ .compatible = "acme,pl-mm2s" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, pl_mm2s_of_match);

static struct platform_driver pl_mm2s_driver = {
	.probe	= pl_mm2s_probe,
	.remove	= pl_mm2s_remove,
	.driver	= {
		.name		= DRV_NAME,
		.of_match_table	= pl_mm2s_of_match,
	},
};
module_platform_driver(pl_mm2s_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("PL AXI DMA MM2S client (dmaengine)");
