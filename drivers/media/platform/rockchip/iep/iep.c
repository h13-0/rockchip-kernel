// SPDX-License-Identifier: GPL-2.0-only
/*
 * Rockchip Image Enhancement Processor (IEP) driver
 *
 * Copyright (C) 2020 Alex Bee <knaerzche@gmail.com>
 *
 * Based on Allwinner sun8i deinterlacer with scaler driver
 *  Copyright (C) 2019 Jernej Skrabec <jernej.skrabec@siol.net>
 *
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>
#include <soc/rockchip/pm_domains.h>
#include <soc/rockchip/rockchip_iommu.h>

#include <media/v4l2-device.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-v4l2.h>
#include <media/videobuf2-core.h>
#include <media/videobuf2-dma-contig.h>
#include <linux/videodev2.h>

#include "iep-regs.h"
#include "iep.h"

static struct iep_fmt formats[] = {
	{
		.fourcc = V4L2_PIX_FMT_NV12,
		.color_swap = IEP_YUV_SWP_SP_UV,
		.hw_format = IEP_COLOR_FMT_YUV420,
		.depth = 12,
		.uv_factor = 4,
	},
	{
		.fourcc = V4L2_PIX_FMT_NV21,
		.color_swap = IEP_YUV_SWP_SP_VU,
		.hw_format = IEP_COLOR_FMT_YUV420,
		.depth = 12,
		.uv_factor = 4,
	},
	{
		.fourcc = V4L2_PIX_FMT_NV16,
		.color_swap = IEP_YUV_SWP_SP_UV,
		.hw_format = IEP_COLOR_FMT_YUV422,
		.depth = 16,
		.uv_factor = 2,
	},
	{
		.fourcc = V4L2_PIX_FMT_NV61,
		.color_swap = IEP_YUV_SWP_SP_VU,
		.hw_format = IEP_COLOR_FMT_YUV422,
		.depth = 16,
		.uv_factor = 2,
	},
	{
		.fourcc = V4L2_PIX_FMT_YUV420,
		.color_swap = IEP_YUV_SWP_P,
		.hw_format = IEP_COLOR_FMT_YUV420,
		.depth = 12,
		.uv_factor = 4,
	},
	{
		.fourcc = V4L2_PIX_FMT_YUV422P,
		.color_swap = IEP_YUV_SWP_P,
		.hw_format = IEP_COLOR_FMT_YUV422,
		.depth = 16,
		.uv_factor = 2,
	},
};

static struct iep_fmt *iep_fmt_find(u32 fourcc)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(formats); i++) {
		if (formats[i].fourcc == fourcc)
			return &formats[i];
	}

	return NULL;
}

static struct vb2_v4l2_buffer *iep_m2m_next_dst_buf(struct iep_ctx *ctx)
{
	struct vb2_v4l2_buffer *dst_buf = v4l2_m2m_next_dst_buf(ctx->fh.m2m_ctx);

	dst_buf->sequence = ctx->dst_sequence++;

	return dst_buf;
}

static void iep_m2m_dst_bufs_done(struct iep_ctx *ctx, enum vb2_buffer_state state)
{
	if (ctx->dst0_buf) {
		v4l2_m2m_buf_done(ctx->dst0_buf, state);
		ctx->dst_buffs_done++;
		ctx->dst0_buf = NULL;
	}

	if (ctx->dst1_buf) {
		v4l2_m2m_buf_done(ctx->dst1_buf, state);
		ctx->dst_buffs_done++;
		ctx->dst1_buf = NULL;
	}
}

static void iep_setup_formats(struct iep_ctx *ctx)
{
	/* setup src dimensions */
	iep_write(ctx->iep, IEP_SRC_IMG_SIZE,
		  IEP_IMG_SIZE(ctx->src_fmt.pix.width, ctx->src_fmt.pix.height));

	/* setup dst dimensions */
	iep_write(ctx->iep, IEP_DST_IMG_SIZE,
		  IEP_IMG_SIZE(ctx->dst_fmt.pix.width, ctx->dst_fmt.pix.height));

	/* setup virtual width */
	iep_write(ctx->iep, IEP_VIR_IMG_WIDTH,
		  IEP_VIR_WIDTH(ctx->src_fmt.pix.width, ctx->dst_fmt.pix.width));

	/* setup src format */
	iep_shadow_mod(ctx->iep, IEP_CONFIG1, IEP_RAW_CONFIG1,
		       IEP_SRC_FMT_MASK | IEP_SRC_FMT_SWP_MASK(ctx->src_fmt.hw_fmt->hw_format),
		       IEP_SRC_FMT(ctx->src_fmt.hw_fmt->hw_format,
				   ctx->src_fmt.hw_fmt->color_swap));
	/* setup dst format */
	iep_shadow_mod(ctx->iep, IEP_CONFIG1, IEP_RAW_CONFIG1,
		       IEP_DST_FMT_MASK | IEP_DST_FMT_SWP_MASK(ctx->dst_fmt.hw_fmt->hw_format),
		       IEP_DST_FMT(ctx->dst_fmt.hw_fmt->hw_format,
				   ctx->dst_fmt.hw_fmt->color_swap));
}

static void iep_dein_init(struct rockchip_iep *iep)
{
	unsigned int i;

	/* values taken from BSP driver */
	iep_shadow_mod(iep, IEP_CONFIG0, IEP_RAW_CONFIG0,
		       (IEP_DEIN_EDGE_INTPOL_SMTH_EN |
		       IEP_DEIN_EDGE_INTPOL_RADIUS_MASK |
		       IEP_DEIN_HIGH_FREQ_EN |
		       IEP_DEIN_HIGH_FREQ_MASK),
		       (IEP_DEIN_EDGE_INTPOL_SMTH_EN |
		       IEP_DEIN_EDGE_INTPOL_RADIUS(3) |
		       IEP_DEIN_HIGH_FREQ_EN |
		       IEP_DEIN_HIGH_FREQ(64)));

	for (i = 0; i < ARRAY_SIZE(default_dein_motion_tbl); i++)
		iep_write(iep, default_dein_motion_tbl[i][0],
			  default_dein_motion_tbl[i][1]);
}

static void iep_init(struct rockchip_iep *iep)
{
	iep_write(iep, IEP_CONFIG0, IEP_DEIN_MODE(IEP_DEIN_MODE_BYPASS));
	/* reset frame counter */
	iep_write(iep, IEP_FRM_CNT, 0);
	iep_dein_init(iep);
}

static void iep_start_frame(struct iep_ctx *ctx)
{
	struct rockchip_iep *iep = ctx->iep;
	struct vb2_v4l2_buffer *src, *dst;
	unsigned int dein_mode;
	dma_addr_t addr;

	if (ctx->prev_src_buf)
		dein_mode = IEP_DEIN_MODE_I4O2;
	else
		dein_mode = ctx->field_bff ? IEP_DEIN_MODE_I2O1B : IEP_DEIN_MODE_I2O1T;

	iep_shadow_mod(iep, IEP_CONFIG0, IEP_RAW_CONFIG0,
		       IEP_DEIN_MODE_MASK, IEP_DEIN_MODE(dein_mode));

	/* sync RAW_xxx registers with actual used */
	iep_write(iep, IEP_CONFIG_DONE, 1);

	/* setup src buff(s)/addresses */
	src = v4l2_m2m_next_src_buf(ctx->fh.m2m_ctx);
	addr = vb2_dma_contig_plane_dma_addr(&src->vb2_buf, 0);

	iep_write(iep, IEP_DEIN_IN_IMG0_Y(ctx->field_bff), addr);

	iep_write(iep, IEP_DEIN_IN_IMG0_CBCR(ctx->field_bff),
		  addr + ctx->src_fmt.y_stride);

	iep_write(iep, IEP_DEIN_IN_IMG0_CR(ctx->field_bff),
		  addr + ctx->src_fmt.uv_stride);

	if (IEP_DEIN_IN_MODE_FIELDS(dein_mode) == IEP_DEIN_IN_FIELDS_4)
		addr = vb2_dma_contig_plane_dma_addr(&ctx->prev_src_buf->vb2_buf, 0);

	iep_write(iep, IEP_DEIN_IN_IMG1_Y(ctx->field_bff), addr);

	iep_write(iep, IEP_DEIN_IN_IMG1_CBCR(ctx->field_bff),
		  addr + ctx->src_fmt.y_stride);

	iep_write(iep, IEP_DEIN_IN_IMG1_CR(ctx->field_bff),
		  addr + ctx->src_fmt.uv_stride);

	/* setup dst buff(s)/addresses */
	dst = iep_m2m_next_dst_buf(ctx);
	addr = vb2_dma_contig_plane_dma_addr(&dst->vb2_buf, 0);

	if (IEP_DEIN_OUT_MODE_FRAMES(dein_mode) == IEP_DEIN_OUT_FRAMES_2) {
		v4l2_m2m_buf_copy_metadata(ctx->prev_src_buf, dst, true);
		dst->field = V4L2_FIELD_NONE;

		iep_write(iep, IEP_DEIN_OUT_IMG0_Y(ctx->field_bff), addr);

		iep_write(iep, IEP_DEIN_OUT_IMG0_CBCR(ctx->field_bff),
			  addr + ctx->dst_fmt.y_stride);

		iep_write(iep, IEP_DEIN_OUT_IMG0_CR(ctx->field_bff),
			  addr + ctx->dst_fmt.uv_stride);

		ctx->dst0_buf = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);

		dst = iep_m2m_next_dst_buf(ctx);
		addr = vb2_dma_contig_plane_dma_addr(&dst->vb2_buf, 0);
	}

	v4l2_m2m_buf_copy_metadata(src, dst, true);
	dst->field = V4L2_FIELD_NONE;

	iep_write(iep, IEP_DEIN_OUT_IMG1_Y(ctx->field_bff), addr);

	iep_write(iep, IEP_DEIN_OUT_IMG1_CBCR(ctx->field_bff),
		  addr + ctx->dst_fmt.y_stride);

	iep_write(iep, IEP_DEIN_OUT_IMG1_CR(ctx->field_bff),
		  addr + ctx->dst_fmt.uv_stride);

	ctx->dst1_buf = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);

	/* The OUTPUT stream holds the PM reference until job_finish. */
	spin_lock_irq(&iep->irq_lock);
	reinit_completion(&iep->frame_done);
	iep_write(iep, IEP_INT, IEP_INT_FRAME_DONE_CLR);
	iep->armed = true;
	iep_write(iep, IEP_INT, IEP_INT_FRAME_DONE_EN);
	iep_write(iep, IEP_FRM_START, 1);
	spin_unlock_irq(&iep->irq_lock);
}

static void iep_device_run(void *priv)
{
	struct iep_ctx *ctx = priv;

	/* One owner for both fields, including lost-IRQ and STREAMOFF paths. */
	schedule_work(&ctx->job_work);
}

static int iep_job_ready(void *priv)
{
	struct iep_ctx *ctx = priv;

	return !v4l2_m2m_get_src_vq(ctx->fh.m2m_ctx)->error &&
	       v4l2_m2m_num_dst_bufs_ready(ctx->fh.m2m_ctx) >= 2 &&
	       v4l2_m2m_num_src_bufs_ready(ctx->fh.m2m_ctx) >= 1;
}

static void iep_job_abort(void *priv)
{
	struct iep_ctx *ctx = priv;

	/* Do not return buffers until DMA has stopped. */
	WRITE_ONCE(ctx->job_abort, true);
}

static const struct v4l2_m2m_ops iep_m2m_ops = {
	.device_run	= iep_device_run,
	.job_ready	= iep_job_ready,
	.job_abort	= iep_job_abort,
};

static int iep_queue_setup(struct vb2_queue *vq, unsigned int *nbuffers,
			   unsigned int *nplanes, unsigned int sizes[],
				   struct device *alloc_devs[])
{
	struct iep_ctx *ctx = vb2_get_drv_priv(vq);
	struct v4l2_pix_format *pix_fmt;

	if (V4L2_TYPE_IS_OUTPUT(vq->type))
		pix_fmt = &ctx->src_fmt.pix;
	else
		pix_fmt = &ctx->dst_fmt.pix;

	if (*nplanes) {
		if (sizes[0] < pix_fmt->sizeimage)
			return -EINVAL;
	} else {
		sizes[0] = pix_fmt->sizeimage;
		*nplanes = 1;
	}

	return 0;
}

static int iep_buf_prepare(struct vb2_buffer *vb)
{
	struct vb2_queue *vq = vb->vb2_queue;
	struct iep_ctx *ctx = vb2_get_drv_priv(vq);
	struct v4l2_pix_format *pix_fmt;

	if (V4L2_TYPE_IS_OUTPUT(vq->type))
		pix_fmt = &ctx->src_fmt.pix;
	else
		pix_fmt = &ctx->dst_fmt.pix;

	if (vb2_plane_size(vb, 0) < pix_fmt->sizeimage)
		return -EINVAL;

	/* set bytesused for capture buffers */
	if (!V4L2_TYPE_IS_OUTPUT(vq->type))
		vb2_set_plane_payload(vb, 0, pix_fmt->sizeimage);

	return 0;
}

static void iep_buf_queue(struct vb2_buffer *vb)
{
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
	struct iep_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, vbuf);
}

static void iep_queue_cleanup(struct vb2_queue *vq, u32 state)
{
	struct iep_ctx *ctx = vb2_get_drv_priv(vq);
	struct vb2_v4l2_buffer *vbuf;

	do {
		if (V4L2_TYPE_IS_OUTPUT(vq->type))
			vbuf = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
		else
			vbuf = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);

		if (vbuf)
			v4l2_m2m_buf_done(vbuf, state);
	} while (vbuf);

	if (V4L2_TYPE_IS_OUTPUT(vq->type)) {
		if (ctx->prev_src_buf) {
			v4l2_m2m_buf_done(ctx->prev_src_buf, state);
			ctx->prev_src_buf = NULL;
		}
	} else {
		iep_m2m_dst_bufs_done(ctx, state);
	}
}

static int iep_start_streaming(struct vb2_queue *vq, unsigned int count)
{
	struct iep_ctx *ctx = vb2_get_drv_priv(vq);
	struct device *dev = ctx->iep->dev;
	int ret;

	if (V4L2_TYPE_IS_OUTPUT(vq->type)) {
		ret = pm_runtime_resume_and_get(dev);
		if (ret < 0) {
			dev_err(dev, "Failed to enable module\n");
			goto err_runtime_get;
		}

		ctx->field_order_bff =
			ctx->src_fmt.pix.field == V4L2_FIELD_INTERLACED_BT;
		ctx->field_bff = ctx->field_order_bff;

		ctx->dst_sequence = 0;

		ctx->prev_src_buf = NULL;

		ctx->dst0_buf = NULL;
		ctx->dst1_buf = NULL;
		ctx->dst_buffs_done = 0;
	}

	return 0;

err_runtime_get:
	iep_queue_cleanup(vq, VB2_BUF_STATE_QUEUED);

	return ret;
}

static void iep_stop_streaming(struct vb2_queue *vq)
{
	struct iep_ctx *ctx = vb2_get_drv_priv(vq);

	/* job_finish wakes STREAMOFF before its final scheduler access. */
	flush_work(&ctx->job_work);
	if (V4L2_TYPE_IS_OUTPUT(vq->type)) {
		pm_runtime_mark_last_busy(ctx->iep->dev);
		pm_runtime_put_autosuspend(ctx->iep->dev);
	}

	iep_queue_cleanup(vq, VB2_BUF_STATE_ERROR);
	WRITE_ONCE(ctx->job_abort, false);
}

static const struct vb2_ops iep_qops = {
	.queue_setup		= iep_queue_setup,
	.buf_prepare		= iep_buf_prepare,
	.buf_queue		= iep_buf_queue,
	.start_streaming	= iep_start_streaming,
	.stop_streaming		= iep_stop_streaming,
	.wait_prepare		= vb2_ops_wait_prepare,
	.wait_finish		= vb2_ops_wait_finish,
};

static int iep_queue_init(void *priv, struct vb2_queue *src_vq,
			  struct vb2_queue *dst_vq)
{
	struct iep_ctx *ctx = priv;
	int ret;

	src_vq->type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	src_vq->dma_attrs = DMA_ATTR_ALLOC_SINGLE_PAGES |
			    DMA_ATTR_NO_KERNEL_MAPPING;
	src_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	src_vq->drv_priv = ctx;
	src_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	src_vq->min_queued_buffers = 1;
	src_vq->ops = &iep_qops;
	src_vq->mem_ops = &vb2_dma_contig_memops;
	src_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src_vq->lock = &ctx->iep->mutex;
	src_vq->dev = ctx->iep->v4l2_dev.dev;

	ret = vb2_queue_init(src_vq);
	if (ret)
		return ret;

	dst_vq->dma_attrs = DMA_ATTR_ALLOC_SINGLE_PAGES |
			    DMA_ATTR_NO_KERNEL_MAPPING;
	dst_vq->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	dst_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	dst_vq->drv_priv = ctx;
	dst_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	dst_vq->min_queued_buffers = 2;
	dst_vq->ops = &iep_qops;
	dst_vq->mem_ops = &vb2_dma_contig_memops;
	dst_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst_vq->lock = &ctx->iep->mutex;
	dst_vq->dev = ctx->iep->v4l2_dev.dev;

	ret = vb2_queue_init(dst_vq);
	if (ret)
		return ret;

	return 0;
}

static void iep_prepare_format(struct v4l2_pix_format *pix_fmt)
{
	unsigned int height = pix_fmt->height;
	unsigned int width = pix_fmt->width;
	unsigned int sizeimage, bytesperline;

	struct iep_fmt *hw_fmt = iep_fmt_find(pix_fmt->pixelformat);

	if (!hw_fmt) {
		hw_fmt = &formats[0];
		pix_fmt->pixelformat = hw_fmt->fourcc;
	}

	width = ALIGN(clamp(width, IEP_MIN_WIDTH,
			    IEP_MAX_WIDTH), 16);
	height = ALIGN(clamp(height, IEP_MIN_HEIGHT,
			     IEP_MAX_HEIGHT), 16);

	bytesperline = FMT_IS_YUV(hw_fmt->hw_format)
		       ? width : (width * hw_fmt->depth) >> 3;

	sizeimage = height * (width * hw_fmt->depth) >> 3;

	pix_fmt->width = width;
	pix_fmt->height = height;
	pix_fmt->bytesperline = bytesperline;
	pix_fmt->sizeimage = sizeimage;
}

static void iep_job_work(struct work_struct *work);

static int iep_open(struct file *file)
{
	struct rockchip_iep *iep = video_drvdata(file);
	struct iep_ctx *ctx = NULL;

	int ret;

	if (mutex_lock_interruptible(&iep->mutex))
		return -ERESTARTSYS;

	if (!video_is_registered(&iep->vfd) || READ_ONCE(iep->offline)) {
		mutex_unlock(&iep->mutex);
		return -ENODEV;
	}

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx) {
		mutex_unlock(&iep->mutex);
		return -ENOMEM;
	}

	/* default output format */
	ctx->src_fmt.pix.pixelformat = formats[0].fourcc;
	ctx->src_fmt.pix.field = V4L2_FIELD_INTERLACED;
	ctx->src_fmt.pix.width = IEP_DEFAULT_WIDTH;
	ctx->src_fmt.pix.height = IEP_DEFAULT_HEIGHT;
	iep_prepare_format(&ctx->src_fmt.pix);
	ctx->src_fmt.hw_fmt = &formats[0];
	ctx->src_fmt.y_stride = IEP_Y_STRIDE(ctx->src_fmt.pix.width, ctx->src_fmt.pix.height);
	ctx->src_fmt.uv_stride = IEP_UV_STRIDE(ctx->src_fmt.pix.width, ctx->src_fmt.pix.height,
					       ctx->src_fmt.hw_fmt->uv_factor);

	/* default capture format */
	ctx->dst_fmt.pix.pixelformat = formats[0].fourcc;
	ctx->dst_fmt.pix.field = V4L2_FIELD_NONE;
	ctx->dst_fmt.pix.width = IEP_DEFAULT_WIDTH;
	ctx->dst_fmt.pix.height = IEP_DEFAULT_HEIGHT;
	iep_prepare_format(&ctx->dst_fmt.pix);
	ctx->dst_fmt.hw_fmt = &formats[0];
	ctx->dst_fmt.y_stride = IEP_Y_STRIDE(ctx->dst_fmt.pix.width, ctx->dst_fmt.pix.height);
	ctx->dst_fmt.uv_stride = IEP_UV_STRIDE(ctx->dst_fmt.pix.width, ctx->dst_fmt.pix.height,
					       ctx->dst_fmt.hw_fmt->uv_factor);

	v4l2_fh_init(&ctx->fh, video_devdata(file));
	file->private_data = &ctx->fh;
	ctx->iep = iep;
	INIT_WORK(&ctx->job_work, iep_job_work);

	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(iep->m2m_dev, ctx,
					    &iep_queue_init);

	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		goto err_free;
	}

	v4l2_fh_add(&ctx->fh);

	mutex_unlock(&iep->mutex);

	return 0;

err_free:
	v4l2_fh_exit(&ctx->fh);
	file->private_data = NULL;
	kfree(ctx);
	mutex_unlock(&iep->mutex);

	return ret;
}

static int iep_release(struct file *file)
{
	struct rockchip_iep *iep = video_drvdata(file);
	struct iep_ctx *ctx = container_of(file->private_data,
						   struct iep_ctx, fh);

	mutex_lock(&iep->mutex);

	v4l2_fh_del(&ctx->fh);
	v4l2_fh_exit(&ctx->fh);
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
	kfree(ctx);

	mutex_unlock(&iep->mutex);
	return 0;
}

static const struct v4l2_file_operations iep_fops = {
	.owner		= THIS_MODULE,
	.open		= iep_open,
	.release	= iep_release,
	.poll		= v4l2_m2m_fop_poll,
	.unlocked_ioctl	= video_ioctl2,
	.mmap		= v4l2_m2m_fop_mmap,
};

static int iep_querycap(struct file *file, void *priv,
			struct v4l2_capability *cap)
{
	strscpy(cap->driver, IEP_NAME, sizeof(cap->driver));
	strscpy(cap->card, IEP_NAME, sizeof(cap->card));
	snprintf(cap->bus_info, sizeof(cap->bus_info),
		 "platform:%s", IEP_NAME);

	return 0;
}

static int iep_enum_fmt(struct file *file, void *priv,
			struct v4l2_fmtdesc *f)
{
	struct iep_fmt *fmt;

	if (f->index < ARRAY_SIZE(formats)) {
		fmt = &formats[f->index];
		f->pixelformat = fmt->fourcc;

		return 0;
	}

	return -EINVAL;
}

static int iep_enum_framesizes(struct file *file, void *priv,
			       struct v4l2_frmsizeenum *fsize)
{
	if (fsize->index != 0)
		return -EINVAL;

	if (!iep_fmt_find(fsize->pixel_format))
		return -EINVAL;

	fsize->type = V4L2_FRMSIZE_TYPE_STEPWISE;

	fsize->stepwise.min_width = IEP_MIN_WIDTH;
	fsize->stepwise.max_width = IEP_MAX_WIDTH;
	fsize->stepwise.step_width = 16;

	fsize->stepwise.min_height = IEP_MIN_HEIGHT;
	fsize->stepwise.max_height = IEP_MAX_HEIGHT;
	fsize->stepwise.step_height = 16;

	return 0;
}

static inline struct iep_ctx *iep_file2ctx(struct file *file)
{
	return container_of(file->private_data, struct iep_ctx, fh);
}

static int iep_g_fmt_vid_cap(struct file *file, void *priv,
			     struct v4l2_format *f)
{
	struct iep_ctx *ctx = iep_file2ctx(file);

	f->fmt.pix = ctx->dst_fmt.pix;

	return 0;
}

static int iep_g_fmt_vid_out(struct file *file, void *priv,
			     struct v4l2_format *f)
{
	struct iep_ctx *ctx = iep_file2ctx(file);

	f->fmt.pix = ctx->src_fmt.pix;

	return 0;
}

static int iep_try_fmt_vid_cap(struct file *file, void *priv,
			       struct v4l2_format *f)
{
	struct iep_ctx *ctx = iep_file2ctx(file);

	/* The capture buffer always has the source dimensions. */
	f->fmt.pix.width = ctx->src_fmt.pix.width;
	f->fmt.pix.height = ctx->src_fmt.pix.height;
	f->fmt.pix.field = V4L2_FIELD_NONE;
	iep_prepare_format(&f->fmt.pix);

	return 0;
}

static int iep_try_fmt_vid_out(struct file *file, void *priv,
			       struct v4l2_format *f)
{
	if (f->fmt.pix.field != V4L2_FIELD_INTERLACED_TB &&
	    f->fmt.pix.field != V4L2_FIELD_INTERLACED_BT &&
	    f->fmt.pix.field != V4L2_FIELD_INTERLACED)
		f->fmt.pix.field = V4L2_FIELD_INTERLACED;

	iep_prepare_format(&f->fmt.pix);

	return 0;
}

static int iep_s_fmt_vid_out(struct file *file, void *priv,
			     struct v4l2_format *f)
{
	struct iep_ctx *ctx = iep_file2ctx(file);
	struct vb2_queue *vq;

	int ret;

	ret = iep_try_fmt_vid_out(file, priv, f);
	if (ret)
		return ret;

	vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, f->type);
	if (vb2_is_busy(vq))
		return -EBUSY;

	if (vb2_is_busy(v4l2_m2m_get_vq(ctx->fh.m2m_ctx, V4L2_BUF_TYPE_VIDEO_CAPTURE)))
		return -EBUSY;

	ctx->src_fmt.pix = f->fmt.pix;
	ctx->src_fmt.hw_fmt = iep_fmt_find(f->fmt.pix.pixelformat);
	ctx->src_fmt.y_stride = IEP_Y_STRIDE(f->fmt.pix.width, f->fmt.pix.height);
	ctx->src_fmt.uv_stride = IEP_UV_STRIDE(f->fmt.pix.width, f->fmt.pix.height,
					       ctx->src_fmt.hw_fmt->uv_factor);

	/* Propagate colorspace information to capture. */
	ctx->dst_fmt.pix.colorspace = f->fmt.pix.colorspace;
	ctx->dst_fmt.pix.xfer_func = f->fmt.pix.xfer_func;
	ctx->dst_fmt.pix.ycbcr_enc = f->fmt.pix.ycbcr_enc;
	ctx->dst_fmt.pix.quantization = f->fmt.pix.quantization;

	/* scaling is not supported */
	ctx->dst_fmt.pix.width = f->fmt.pix.width;
	ctx->dst_fmt.pix.height = f->fmt.pix.height;
	iep_prepare_format(&ctx->dst_fmt.pix);
	ctx->dst_fmt.y_stride = IEP_Y_STRIDE(f->fmt.pix.width, f->fmt.pix.height);
	ctx->dst_fmt.uv_stride = IEP_UV_STRIDE(f->fmt.pix.width, f->fmt.pix.height,
					       ctx->dst_fmt.hw_fmt->uv_factor);

	return 0;
}

static int iep_s_fmt_vid_cap(struct file *file, void *priv,
			     struct v4l2_format *f)
{
	struct iep_ctx *ctx = iep_file2ctx(file);
	struct vb2_queue *vq;
	int ret;

	ret = iep_try_fmt_vid_cap(file, priv, f);
	if (ret)
		return ret;

	vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, f->type);
	if (vb2_is_busy(vq))
		return -EBUSY;

	ctx->dst_fmt.pix = f->fmt.pix;
	ctx->dst_fmt.hw_fmt = iep_fmt_find(f->fmt.pix.pixelformat);

	ctx->dst_fmt.y_stride = IEP_Y_STRIDE(f->fmt.pix.width, f->fmt.pix.height);
	ctx->dst_fmt.uv_stride = IEP_UV_STRIDE(f->fmt.pix.width, f->fmt.pix.height,
					       ctx->dst_fmt.hw_fmt->uv_factor);

	return 0;
}

static const struct v4l2_ioctl_ops iep_ioctl_ops = {
	.vidioc_querycap		= iep_querycap,

	.vidioc_enum_framesizes		= iep_enum_framesizes,

	.vidioc_enum_fmt_vid_cap	= iep_enum_fmt,
	.vidioc_g_fmt_vid_cap		= iep_g_fmt_vid_cap,
	.vidioc_try_fmt_vid_cap		= iep_try_fmt_vid_cap,
	.vidioc_s_fmt_vid_cap		= iep_s_fmt_vid_cap,

	.vidioc_enum_fmt_vid_out	= iep_enum_fmt,
	.vidioc_g_fmt_vid_out		= iep_g_fmt_vid_out,
	.vidioc_try_fmt_vid_out		= iep_try_fmt_vid_out,
	.vidioc_s_fmt_vid_out		= iep_s_fmt_vid_out,

	.vidioc_reqbufs			= v4l2_m2m_ioctl_reqbufs,
	.vidioc_querybuf		= v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf			= v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf			= v4l2_m2m_ioctl_dqbuf,
	.vidioc_prepare_buf		= v4l2_m2m_ioctl_prepare_buf,
	.vidioc_create_bufs		= v4l2_m2m_ioctl_create_bufs,
	.vidioc_expbuf			= v4l2_m2m_ioctl_expbuf,

	.vidioc_streamon		= v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff		= v4l2_m2m_ioctl_streamoff,
};

static const struct video_device iep_video_device = {
	.name		= IEP_NAME,
	.vfl_dir	= VFL_DIR_M2M,
	.fops		= &iep_fops,
	.ioctl_ops	= &iep_ioctl_ops,
	.minor		= -1,
	.release	= video_device_release_empty,
	.device_caps	= V4L2_CAP_VIDEO_M2M | V4L2_CAP_STREAMING,
};

static int iep_parse_dt(struct rockchip_iep *iep)
{
	iep->axi_clk = devm_clk_get(iep->dev, "axi");
	if (IS_ERR(iep->axi_clk))
		return PTR_ERR(iep->axi_clk);

	iep->ahb_clk = devm_clk_get(iep->dev, "ahb");
	if (IS_ERR(iep->ahb_clk))
		return PTR_ERR(iep->ahb_clk);

	iep->rst = devm_reset_control_array_get_exclusive(iep->dev);
	if (IS_ERR(iep->rst))
		return PTR_ERR(iep->rst);

	return clk_set_rate(iep->axi_clk, 300000000);
}

/* The IOMMU shares this line. Never mask the entire IRQ or poll here. */
static irqreturn_t iep_isr(int irq, void *prv)
{
	struct rockchip_iep *iep = prv;
	irqreturn_t handled = IRQ_NONE;

	spin_lock(&iep->irq_lock);
	if (iep->armed && (iep_read(iep, IEP_INT) & IEP_INT_FRAME_DONE)) {
		iep_write(iep, IEP_INT, IEP_INT_FRAME_DONE_CLR);
		iep->armed = false;
		complete(&iep->frame_done);
		handled = IRQ_HANDLED;
	}
	spin_unlock(&iep->irq_lock);
	return handled;
}

/*
 * A timed-out reset is not a DMA fence. Isolate the IEP bus before
 * resetting its AXI/AHB interfaces. The IOMMU shares the power domain,
 * so restore its translation tables before submitting another frame.
 */
static int iep_reset(struct rockchip_iep *iep)
{
	struct device *dev = iep->dev;
	u32 status;
	int ret;

	iep_write(iep, IEP_SRST, 2);
	iep_write(iep, IEP_SRST, 1);
	ret = readl_poll_timeout(iep->regs + IEP_STATUS, status,
				 status & IEP_STATUS_RESET_ACK, 10,
				 IEP_RESET_TIMEOUT_US);
	iep_write(iep, IEP_SRST, 2);
	iep_write(iep, IEP_INT, IEP_INT_FRAME_DONE_CLR);
	if (!ret && !(status & ~IEP_STATUS_RESET_ACK))
		goto init;

	ret = rockchip_pmu_try_idle_request(dev, true);
	if (ret) {
		WRITE_ONCE(iep->offline, true);
		dev_crit(dev, "DMA not quiesced, retaining buffers: %d\n", ret);
		return -EBUSY;
	}

	/* Keep the bus isolated if either reset line cannot be driven. */
	ret = reset_control_assert(iep->rst);
	if (ret)
		goto offline;
	usleep_range(5, 10);
	ret = reset_control_deassert(iep->rst);
	if (ret)
		goto offline;
	ret = rockchip_pmu_try_idle_request(dev, false);
	if (ret)
		goto offline;
	ret = rockchip_iommu_enable(dev);
	if (ret)
		goto offline;
init:
	iep_init(iep);
	return -ETIMEDOUT;
offline:
	dev_err(dev, "cannot restart IEP: %d\n", ret);
	WRITE_ONCE(iep->offline, true);
	return -ETIMEDOUT;
}

static int iep_wait_frame(struct rockchip_iep *iep)
{
	unsigned long left;
	u32 status;
	int ret;

	left = wait_for_completion_timeout(&iep->frame_done,
					   msecs_to_jiffies(IEP_FRAME_TIMEOUT_MS));
	/* Serialize a late interrupt with disarming and the next reinit. */
	spin_lock_irq(&iep->irq_lock);
	if (iep->armed) {
		iep->armed = false;
		iep_write(iep, IEP_INT, IEP_INT_FRAME_DONE_CLR);
	}
	spin_unlock_irq(&iep->irq_lock);

	if (left) {
		ret = readl_poll_timeout(iep->regs + IEP_STATUS, status, !status,
					 100, jiffies_to_usecs(left));
		if (!ret)
			return 0;
	} else {
		status = iep_read(iep, IEP_STATUS);
	}

	dev_err_ratelimited(iep->dev, "frame timeout: status=%#x\n", status);
	return status ? iep_reset(iep) : -ETIMEDOUT;
}

/* v4l2_m2m_cancel_job waits for job_finish. Never take the vfd mutex
 * here: STREAMOFF/release can hold it while waiting for this work.
 */
static void iep_job_work(struct work_struct *work)
{
	struct iep_ctx *ctx = container_of(work, struct iep_ctx, job_work);
	struct rockchip_iep *iep = ctx->iep;
	enum vb2_buffer_state state = VB2_BUF_STATE_DONE;
	struct vb2_v4l2_buffer *src;
	int ret = 0;

	if (READ_ONCE(iep->offline))
		goto error;
	iep_setup_formats(ctx);
	do {
		if (READ_ONCE(ctx->job_abort)) {
			state = VB2_BUF_STATE_ERROR;
			break;
		}
		iep_start_frame(ctx);
		ret = iep_wait_frame(iep);
		if (ret == -EBUSY)
			goto error;
		if (ret || READ_ONCE(ctx->job_abort))
			state = VB2_BUF_STATE_ERROR;

		iep_m2m_dst_bufs_done(ctx, state);
		ctx->field_bff = ctx->dst_buffs_done % 2 ?
				 !ctx->field_order_bff : ctx->field_order_bff;
	} while (state == VB2_BUF_STATE_DONE && ctx->dst_buffs_done < 2);

	if (ctx->prev_src_buf)
		v4l2_m2m_buf_done(ctx->prev_src_buf, state);
	src = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
	if (state == VB2_BUF_STATE_ERROR) {
		if (src)
			v4l2_m2m_buf_done(src, state);
		ctx->prev_src_buf = NULL;
		ctx->field_bff = ctx->field_order_bff;
	} else {
		ctx->prev_src_buf = src;
	}
	ctx->dst_buffs_done = 0;
	v4l2_m2m_job_finish(iep->m2m_dev, ctx->fh.m2m_ctx);
	return;

error:
	vb2_queue_error(v4l2_m2m_get_src_vq(ctx->fh.m2m_ctx));
	vb2_queue_error(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx));
	/* No bus fence: the running job must retain its buffers and PM
	 * reference. Only a system reset can safely release this job.
	 */
	if (ret == -EBUSY)
		return;
	v4l2_m2m_job_finish(iep->m2m_dev, ctx->fh.m2m_ctx);
}

static void iep_release_device(struct v4l2_device *v4l2_dev)
{
	struct rockchip_iep *iep = container_of(v4l2_dev, struct rockchip_iep, v4l2_dev);

	v4l2_m2m_release(iep->m2m_dev);
	kfree(iep);
}

static int iep_probe(struct platform_device *pdev)
{
	struct rockchip_iep *iep;
	struct video_device *vfd;
	int ret;

	iep = kzalloc(sizeof(*iep), GFP_KERNEL);
	if (!iep)
		return -ENOMEM;

	platform_set_drvdata(pdev, iep);
	iep->dev = &pdev->dev;
	iep->vfd = iep_video_device;
	ret = iep_parse_dt(iep);
	if (ret)
		goto err_free;

	iep->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(iep->regs)) {
		ret = PTR_ERR(iep->regs);
		goto err_free;
	}

	ret = dma_set_mask_and_coherent(iep->dev, DMA_BIT_MASK(32));
	if (ret)
		goto err_free;
	ret = vb2_dma_contig_set_max_seg_size(iep->dev, DMA_BIT_MASK(32));
	if (ret)
		goto err_free;
	iep->irq = platform_get_irq(pdev, 0);
	if (iep->irq < 0) {
		ret = iep->irq;
		goto err_free;
	}

	spin_lock_init(&iep->irq_lock);
	init_completion(&iep->frame_done);

	/* IRQ is shared with IOMMU */
	ret = request_irq(iep->irq, iep_isr, IRQF_SHARED, dev_name(iep->dev), iep);
	if (ret)
		goto err_free;

	mutex_init(&iep->mutex);

	ret = v4l2_device_register(&pdev->dev, &iep->v4l2_dev);
	if (ret)
		goto err_irq;

	iep->v4l2_dev.release = iep_release_device;
	vfd = &iep->vfd;
	vfd->lock = &iep->mutex;
	vfd->v4l2_dev = &iep->v4l2_dev;

	video_set_drvdata(vfd, iep);

	iep->m2m_dev = v4l2_m2m_init(&iep_m2m_ops);
	if (IS_ERR(iep->m2m_dev)) {
		v4l2_err(&iep->v4l2_dev,
			 "Failed to initialize V4L2 M2M device\n");
		ret = PTR_ERR(iep->m2m_dev);

		goto err_v4l2;
	}

	pm_runtime_set_autosuspend_delay(iep->dev, 100);
	pm_runtime_use_autosuspend(iep->dev);
	pm_runtime_enable(iep->dev);

	ret = video_register_device(vfd, VFL_TYPE_VIDEO, -1);
	if (ret) {
		v4l2_err(&iep->v4l2_dev, "Failed to register video device\n");

		goto err_m2m;
	}

	v4l2_info(&iep->v4l2_dev,
		  "Device %s registered as /dev/video%d\n", vfd->name, vfd->num);

	return 0;

err_m2m:
	pm_runtime_disable(iep->dev);
	pm_runtime_dont_use_autosuspend(iep->dev);
	v4l2_m2m_release(iep->m2m_dev);
err_v4l2:
	v4l2_device_unregister(&iep->v4l2_dev);
err_irq:
	free_irq(iep->irq, iep);
err_free:
	kfree(iep);
	return dev_err_probe(&pdev->dev, ret, "IEP probe failed\n");
}

static void iep_remove(struct platform_device *pdev)
{
	struct rockchip_iep *iep = platform_get_drvdata(pdev);
	struct v4l2_fh *fh;

	video_unregister_device(&iep->vfd);
	/* Open and close serialize fh_list changes with the video mutex. */
	mutex_lock(&iep->mutex);
	v4l2_m2m_suspend(iep->m2m_dev);
	list_for_each_entry(fh, &iep->vfd.fh_list, list) {
		v4l2_m2m_streamoff(NULL, fh->m2m_ctx, V4L2_BUF_TYPE_VIDEO_OUTPUT);
		v4l2_m2m_streamoff(NULL, fh->m2m_ctx, V4L2_BUF_TYPE_VIDEO_CAPTURE);
	}
	mutex_unlock(&iep->mutex);
	free_irq(iep->irq, iep);
	pm_runtime_get_noresume(iep->dev);
	pm_runtime_put_sync_suspend(iep->dev);
	pm_runtime_disable(iep->dev);
	pm_runtime_dont_use_autosuspend(iep->dev);
	v4l2_device_unregister(&iep->v4l2_dev);
	v4l2_device_put(&iep->v4l2_dev);
}

static int __maybe_unused iep_runtime_suspend(struct device *dev)
{
	struct rockchip_iep *iep = dev_get_drvdata(dev);

	clk_disable_unprepare(iep->ahb_clk);
	clk_disable_unprepare(iep->axi_clk);

	return 0;
}

static int __maybe_unused iep_runtime_resume(struct device *dev)
{
	struct rockchip_iep *iep;
	int ret = 0;

	iep = dev_get_drvdata(dev);

	ret = clk_prepare_enable(iep->axi_clk);
	if (ret) {
		dev_err(iep->dev, "Cannot enable axi clock: %d\n", ret);
		return ret;
	}

	ret = clk_prepare_enable(iep->ahb_clk);
	if (ret) {
		dev_err(iep->dev, "Cannot enable ahb clock: %d\n", ret);
		goto err_disable_axi_clk;
	}

	iep_init(iep);
	return 0;

err_disable_axi_clk:
	clk_disable_unprepare(iep->axi_clk);
	return ret;
}

static int __maybe_unused iep_suspend(struct device *dev)
{
	struct rockchip_iep *iep = dev_get_drvdata(dev);
	int ret;

	v4l2_m2m_suspend(iep->m2m_dev);
	ret = pm_runtime_force_suspend(dev);
	if (ret)
		v4l2_m2m_resume(iep->m2m_dev);
	return ret;
}

static int __maybe_unused iep_resume(struct device *dev)
{
	struct rockchip_iep *iep = dev_get_drvdata(dev);
	int ret;

	ret = pm_runtime_force_resume(dev);
	if (!ret)
		v4l2_m2m_resume(iep->m2m_dev);
	return ret;
}

static const struct dev_pm_ops iep_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(iep_suspend, iep_resume)
	SET_RUNTIME_PM_OPS(iep_runtime_suspend,
			   iep_runtime_resume, NULL)
};

static const struct of_device_id rockchip_iep_match[] = {
	{
		.compatible = "rockchip,rk3399-iep",
	},
	{},
};

MODULE_DEVICE_TABLE(of, rockchip_iep_match);

static struct platform_driver iep_pdrv = {
	.probe = iep_probe,
	.remove = iep_remove,
	.driver = {
		.name = IEP_NAME,
		.pm = &iep_pm_ops,
		.of_match_table = rockchip_iep_match,
	},
};

module_platform_driver(iep_pdrv);

MODULE_AUTHOR("Alex Bee <knaerzche@gmail.com>");
MODULE_DESCRIPTION("Rockchip Image Enhancement Processor");
MODULE_LICENSE("GPL v2");
