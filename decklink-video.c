// SPDX-License-Identifier: GPL-2.0-only
/*
 * Blackmagic Design DeckLink Quad HDMI Recorder: V4L2 capture
 *
 * The card writes each incoming frame into a slot in its own memory. At the
 * frame interrupt the slot for the next frame is programmed and the slot that
 * was just completed is DMA'd straight into the oldest queued vb2 buffer.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/v4l2-dv-timings.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-dma-sg.h>

#include "decklink.h"

/* Signal identity: mode key in the low 16 bits plus the RGB flag. */
#define DECKLINK_SIGNAL_KEY	GENMASK(15, 0)
#define DECKLINK_SIGNAL_RGB	BIT(16)
#define DECKLINK_NO_SIGNAL		U32_MAX

/* Modes the HDMI inputs accept, keyed by the card's mode encoding. */
static const struct {
	u16 key;
	bool reduced_fps;
	struct v4l2_dv_timings timings;
} decklink_modes[] = {
	{ 0x040a, false, V4L2_DV_BT_CEA_1280X720P50 },
	{ 0x0809, true,  V4L2_DV_BT_CEA_1280X720P60 },
	{ 0x0408, false, V4L2_DV_BT_CEA_1280X720P60 },
	{ 0x0805, true,  V4L2_DV_BT_CEA_1920X1080P24 },
	{ 0x0404, false, V4L2_DV_BT_CEA_1920X1080P24 },
	{ 0x0403, false, V4L2_DV_BT_CEA_1920X1080P25 },
	{ 0x080f, true,  V4L2_DV_BT_CEA_1920X1080P30 },
	{ 0x040e, false, V4L2_DV_BT_CEA_1920X1080P30 },
	{ 0x0412, false, V4L2_DV_BT_CEA_1920X1080P50 },
	{ 0x0811, true,  V4L2_DV_BT_CEA_1920X1080P60 },
	{ 0x0410, false, V4L2_DV_BT_CEA_1920X1080P60 },
	{ 0x0845, true,  V4L2_DV_BT_CEA_3840X2160P24 },
	{ 0x0444, false, V4L2_DV_BT_CEA_3840X2160P24 },
	{ 0x0443, false, V4L2_DV_BT_CEA_3840X2160P25 },
	{ 0x084f, true,  V4L2_DV_BT_CEA_3840X2160P30 },
	{ 0x044e, false, V4L2_DV_BT_CEA_3840X2160P30 },
	{ 0x0452, false, V4L2_DV_BT_CEA_3840X2160P50 },
	{ 0x0851, true,  V4L2_DV_BT_CEA_3840X2160P60 },
	{ 0x0450, false, V4L2_DV_BT_CEA_3840X2160P60 },
	{ 0x0854, true,  V4L2_DV_BT_CEA_4096X2160P24 },
	{ 0x0453, false, V4L2_DV_BT_CEA_4096X2160P24 },
	{ 0x0457, false, V4L2_DV_BT_CEA_4096X2160P25 },
	{ 0x085a, true,  V4L2_DV_BT_CEA_4096X2160P30 },
	{ 0x0459, false, V4L2_DV_BT_CEA_4096X2160P30 },
	{ 0x4457, false, V4L2_DV_BT_CEA_4096X2160P50 },
	{ 0x485a, true,  V4L2_DV_BT_CEA_4096X2160P60 },
	{ 0x4459, false, V4L2_DV_BT_CEA_4096X2160P60 },
};

#define DECKLINK_DEFAULT_MODE	10	/* 1080p60 */

static const struct decklink_format decklink_formats[] = {
	{ V4L2_PIX_FMT_UYVY, 0x01, 2, false },
	{ V4L2_PIX_FMT_XBGR32, 0x03, 4, true },
	{ V4L2_PIX_FMT_XRGB32, 0x07, 4, true },
};

static const struct v4l2_dv_timings_cap decklink_timings_cap = {
	.type = V4L2_DV_BT_656_1120,
	V4L2_INIT_BT_TIMINGS(1280, 4096, 720, 2160, 74250000, 594000000,
			     V4L2_DV_BT_STD_CEA861, V4L2_DV_BT_CAP_PROGRESSIVE)
};

static struct decklink_input *to_input(struct vb2_queue *q)
{
	return vb2_get_drv_priv(q);
}

static struct decklink_buf *to_buf(struct vb2_buffer *vb)
{
	return container_of(to_vb2_v4l2_buffer(vb), struct decklink_buf, vb);
}

static u32 decklink_detect_key(struct decklink_input *in, u32 d)
{
	u32 kind = (d >> 10) & 3;
	u32 code = d & 0x1ff;

	if (kind == 0)
		return ((d >> 12) & 3) << 12;
	if (kind == 3)
		return 0xc00 | (decklink_rd(in, DECKLINK_DETECT2) & 0x1f);
	if ((code & 0x120) == 0x120)
		code &= ~0x20;
	return code | kind << 10 | ((d >> 14) & 3) << 14;
}

/* Identity of the incoming signal, or DECKLINK_NO_SIGNAL. */
static u32 decklink_signal(struct decklink_input *in)
{
	u32 d = decklink_rd(in, DECKLINK_DETECT);

	if (!(d & DECKLINK_DETECT_LOCKED))
		return DECKLINK_NO_SIGNAL;
	return decklink_detect_key(in, d) | (d & DECKLINK_DETECT_RGB ? DECKLINK_SIGNAL_RGB : 0);
}

static int decklink_mode_by_key(u32 key)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(decklink_modes); i++)
		if (decklink_modes[i].key == key)
			return i;
	return -1;
}

static void decklink_mode_timings(unsigned int mode, struct v4l2_dv_timings *t)
{
	*t = decklink_modes[mode].timings;
	if (decklink_modes[mode].reduced_fps)
		t->bt.flags |= V4L2_DV_FL_REDUCED_FPS;
}

static int decklink_mode_by_timings(const struct v4l2_dv_timings *t)
{
	bool reduced = t->bt.flags & V4L2_DV_FL_REDUCED_FPS;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(decklink_modes); i++)
		if (decklink_modes[i].reduced_fps == reduced &&
		    v4l2_match_dv_timings(t, &decklink_modes[i].timings, 0, false))
			return i;
	return -1;
}

static bool decklink_timings_supported(const struct v4l2_dv_timings *t, void *arg)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(decklink_modes); i++)
		if (v4l2_match_dv_timings(t, &decklink_modes[i].timings, 0, false))
			return true;
	return false;
}

/* The format of the given family matching fourcc, else the family's first. */
static const struct decklink_format *decklink_find_format(u32 fourcc, bool rgb)
{
	const struct decklink_format *first = NULL;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(decklink_formats); i++) {
		if (decklink_formats[i].rgb != rgb)
			continue;
		if (decklink_formats[i].fourcc == fourcc)
			return &decklink_formats[i];
		if (!first)
			first = &decklink_formats[i];
	}
	return first;
}

static const struct decklink_format *decklink_cur_format(struct decklink_input *in)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(decklink_formats); i++)
		if (decklink_formats[i].fourcc == in->pix.pixelformat)
			return &decklink_formats[i];
	return NULL;
}

/* The signal identity the configured mode and format capture. */
static u32 decklink_cur_signal(struct decklink_input *in)
{
	return decklink_modes[in->mode].key |
	       (decklink_cur_format(in)->rgb ? DECKLINK_SIGNAL_RGB : 0);
}

static void decklink_fill_pix(unsigned int mode, u32 fourcc, bool rgb, struct v4l2_pix_format *pix)
{
	const struct v4l2_bt_timings *bt = &decklink_modes[mode].timings.bt;
	const struct decklink_format *fmt = decklink_find_format(fourcc, rgb);

	pix->width = bt->width;
	pix->height = bt->height;
	pix->pixelformat = fmt->fourcc;
	pix->field = V4L2_FIELD_NONE;
	pix->bytesperline = bt->width * fmt->bpp;
	pix->sizeimage = pix->bytesperline * bt->height;
	pix->colorspace = rgb ? V4L2_COLORSPACE_SRGB : V4L2_COLORSPACE_REC709;
	pix->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	pix->quantization = V4L2_QUANTIZATION_DEFAULT;
	pix->xfer_func = V4L2_XFER_FUNC_DEFAULT;
}

static u32 decklink_slot_addr(struct decklink_input *in, int slot)
{
	u32 stride = ALIGN(in->pix.sizeimage + DECKLINK_ANC_BYTES, SZ_4K);

	return DECKLINK_CARD_MEM_BASE + in->idx * DECKLINK_CARD_MEM_STRIDE + slot * stride;
}

/* Called with irqlock held. */
static void decklink_start_dma(struct decklink_input *in, struct decklink_buf *buf, u32 card_addr)
{
	u32 ctrl;

	buf->desc[1].card_addr = cpu_to_le32(card_addr);
	decklink_wr(in, DECKLINK_DMA_DESC_HI(DECKLINK_DMA_VIDEO), upper_32_bits(buf->desc_dma));
	decklink_wr(in, DECKLINK_DMA_DESC_LO(DECKLINK_DMA_VIDEO), lower_32_bits(buf->desc_dma));
	decklink_wr(in, DECKLINK_DMA_TABLE_SIZE(DECKLINK_DMA_VIDEO), buf->table_bytes);
	ctrl = decklink_rd(in, DECKLINK_DMA_CTRL) & ~DECKLINK_DMA_START_ALL;
	decklink_wr(in, DECKLINK_DMA_CTRL, ctrl | DECKLINK_DMA_START(DECKLINK_DMA_VIDEO));
}

/*
 * The card samples NEXT_FRAME between two frames, so it is written in the
 * middle of a frame, where the write cannot race the sampling.
 */
static void decklink_irq_frame_mid(struct decklink_input *in)
{
	u32 addr;

	if (!in->streaming)
		return;

	in->next_slot = (in->fill_slot + 1) % DECKLINK_SLOTS;
	addr = decklink_slot_addr(in, in->next_slot);
	decklink_wr(in, DECKLINK_NEXT_FRAME, addr);
	decklink_wr(in, DECKLINK_NEXT_FRAME_ANC, addr + in->pix.sizeimage);
}

static void decklink_irq_frame_end(struct decklink_input *in)
{
	int done = in->fill_slot;
	struct decklink_buf *buf;
	u32 sequence;

	if (!in->streaming)
		return;

	in->fill_slot = in->next_slot;
	if (done < 0)
		return;

	sequence = in->sequence++;
	/* Without a new NEXT_FRAME the card is writing over the finished frame. */
	if (done == in->fill_slot)
		return;
	if (decklink_signal(in) != decklink_cur_signal(in) || in->dma_buf)
		return;
	buf = list_first_entry_or_null(&in->bufs, struct decklink_buf, list);
	if (!buf)
		return;
	list_del(&buf->list);

	buf->vb.sequence = sequence;
	buf->vb.field = V4L2_FIELD_NONE;
	buf->vb.vb2_buf.timestamp = ktime_get_ns();
	in->dma_buf = buf;
	decklink_start_dma(in, buf, decklink_slot_addr(in, done));
}

static void decklink_irq_dma_done(struct decklink_input *in)
{
	struct decklink_buf *buf = in->dma_buf;

	if (!buf)
		return;
	in->dma_buf = NULL;
	vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_DONE);
	wake_up(&in->dma_wait);
}

static void decklink_irq_tick(struct decklink_input *in)
{
	static const struct v4l2_event ev = {
		.type = V4L2_EVENT_SOURCE_CHANGE,
		.u.src_change.changes = V4L2_EVENT_SRC_CH_RESOLUTION,
	};
	u32 signal = decklink_signal(in);
	bool link = decklink_rd(in, DECKLINK_LINK) & DECKLINK_LINK_ACTIVE;

	if (link != in->link) {
		in->link = link;
		schedule_work(&in->power_work);
	}
	if (signal == in->signal)
		return;
	in->signal = signal;
	v4l2_event_queue(&in->vdev, &ev);
}

static void decklink_power_work(struct work_struct *work)
{
	struct decklink_input *in = container_of(work, struct decklink_input, power_work);

	v4l2_ctrl_s_ctrl(in->power_present, READ_ONCE(in->link));
}

void decklink_video_irq(struct decklink_input *in, u32 status)
{
	spin_lock(&in->irqlock);
	if (status & DECKLINK_IRQ_DMA_DONE(DECKLINK_DMA_VIDEO))
		decklink_irq_dma_done(in);
	/* If both are pending, the end of the frame came first. */
	if (status & DECKLINK_IRQ_FRAME_END)
		decklink_irq_frame_end(in);
	if (status & DECKLINK_IRQ_FRAME_MID)
		decklink_irq_frame_mid(in);
	if (status & DECKLINK_IRQ_TICK)
		decklink_irq_tick(in);
	spin_unlock(&in->irqlock);
}

static int decklink_queue_setup(struct vb2_queue *q, unsigned int *nbuffers,
			     unsigned int *nplanes, unsigned int sizes[],
			     struct device *alloc_devs[])
{
	struct decklink_input *in = to_input(q);

	if (*nplanes)
		return sizes[0] < in->pix.sizeimage ? -EINVAL : 0;
	*nplanes = 1;
	sizes[0] = in->pix.sizeimage;
	return 0;
}

/*
 * Build the descriptor table for sizeimage bytes of this buffer once; only
 * the on-card source address changes per frame.
 */
static int decklink_buf_init(struct vb2_buffer *vb)
{
	struct decklink_input *in = to_input(vb->vb2_queue);
	struct sg_table *sgt = vb2_dma_sg_plane_desc(vb, 0);
	struct decklink_buf *buf = to_buf(vb);
	struct device *dev = &in->dev->pdev->dev;
	unsigned int ndata = 0, npages, i, n;
	struct scatterlist *sg;
	u32 left;

	left = in->pix.sizeimage;
	for_each_sgtable_dma_sg(sgt, sg, i) {
		u32 len = min(sg_dma_len(sg), left);

		ndata += DIV_ROUND_UP(len, DECKLINK_DESC_MAX_LEN);
		left -= len;
		if (!left)
			break;
	}
	if (left)
		return -EINVAL;

	npages = DIV_ROUND_UP(ndata, DECKLINK_DESC_PER_PAGE - 1);
	buf->desc_size = npages * DECKLINK_DESC_PAGE;
	buf->desc = dma_alloc_coherent(dev, buf->desc_size, &buf->desc_dma, GFP_KERNEL);
	if (!buf->desc)
		return -ENOMEM;
	buf->table_bytes = (ndata + npages) * sizeof(struct decklink_desc);

	for (i = 0; i < npages; i++) {
		struct decklink_desc *hdr = &buf->desc[i * DECKLINK_DESC_PER_PAGE];
		dma_addr_t next = buf->desc_dma + (i + 1) * DECKLINK_DESC_PAGE;
		bool more = i + 1 < npages;

		hdr->ctl = cpu_to_le32(DECKLINK_DESC_HEADER | (more ? DECKLINK_DESC_LINK : 0));
		hdr->card_addr = 0;
		hdr->host_hi = cpu_to_le32(more ? upper_32_bits(next) : 0);
		hdr->host_lo = cpu_to_le32(more ? lower_32_bits(next) : 0);
	}

	n = 0;
	left = in->pix.sizeimage;
	for_each_sgtable_dma_sg(sgt, sg, i) {
		dma_addr_t addr = sg_dma_address(sg);
		u32 seg = min(sg_dma_len(sg), left);

		while (seg) {
			u32 len = min_t(u32, seg, DECKLINK_DESC_MAX_LEN);
			struct decklink_desc *d =
				&buf->desc[n + n / (DECKLINK_DESC_PER_PAGE - 1) + 1];
			u32 ctl = len;

			if (n == 0)
				ctl |= DECKLINK_DESC_CARD_ADDR;
			if (n == ndata - 1)
				ctl |= DECKLINK_DESC_LAST;
			d->ctl = cpu_to_le32(ctl);
			d->card_addr = 0;
			d->host_hi = cpu_to_le32(upper_32_bits(addr));
			d->host_lo = cpu_to_le32(lower_32_bits(addr));
			addr += len;
			seg -= len;
			left -= len;
			n++;
		}
		if (!left)
			break;
	}
	return 0;
}

static void decklink_buf_cleanup(struct vb2_buffer *vb)
{
	struct decklink_input *in = to_input(vb->vb2_queue);
	struct decklink_buf *buf = to_buf(vb);

	if (buf->desc)
		dma_free_coherent(&in->dev->pdev->dev, buf->desc_size, buf->desc, buf->desc_dma);
	buf->desc = NULL;
}

static int decklink_buf_prepare(struct vb2_buffer *vb)
{
	struct decklink_input *in = to_input(vb->vb2_queue);

	if (vb2_plane_size(vb, 0) < in->pix.sizeimage)
		return -EINVAL;
	vb2_set_plane_payload(vb, 0, in->pix.sizeimage);
	return 0;
}

static void decklink_buf_queue(struct vb2_buffer *vb)
{
	struct decklink_input *in = to_input(vb->vb2_queue);
	struct decklink_buf *buf = to_buf(vb);
	unsigned long flags;

	spin_lock_irqsave(&in->irqlock, flags);
	list_add_tail(&buf->list, &in->bufs);
	spin_unlock_irqrestore(&in->irqlock, flags);
}

static void decklink_return_bufs(struct decklink_input *in, enum vb2_buffer_state state)
{
	struct decklink_buf *buf, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&in->irqlock, flags);
	list_for_each_entry_safe(buf, tmp, &in->bufs, list) {
		list_del(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
	spin_unlock_irqrestore(&in->irqlock, flags);
}

static int decklink_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct decklink_input *in = to_input(q);
	unsigned long flags;

	spin_lock_irqsave(&in->irqlock, flags);
	in->sequence = 0;
	in->fill_slot = -1;
	in->next_slot = -1;
	in->streaming = true;
	decklink_rmw(in, DECKLINK_INPUT_MODE, DECKLINK_INPUT_MODE_KEY | DECKLINK_INPUT_MODE_FMT,
		  decklink_modes[in->mode].key | decklink_cur_format(in)->code << 16);
	decklink_rmw(in, DECKLINK_IRQ_MASK, 0, DECKLINK_IRQ_FRAME_END | DECKLINK_IRQ_FRAME_MID |
		  DECKLINK_IRQ_DMA_DONE(DECKLINK_DMA_VIDEO));
	decklink_rmw(in, DECKLINK_INPUT_CTRL, 0, DECKLINK_INPUT_CAPTURE);
	spin_unlock_irqrestore(&in->irqlock, flags);
	return 0;
}

static bool decklink_dma_idle(struct decklink_input *in)
{
	unsigned long flags;
	bool idle;

	spin_lock_irqsave(&in->irqlock, flags);
	idle = !in->dma_buf;
	spin_unlock_irqrestore(&in->irqlock, flags);
	return idle;
}

static void decklink_stop_streaming(struct vb2_queue *q)
{
	struct decklink_input *in = to_input(q);
	unsigned long flags;

	spin_lock_irqsave(&in->irqlock, flags);
	in->streaming = false;
	if (!decklink_audio_running(in))
		decklink_rmw(in, DECKLINK_INPUT_CTRL, DECKLINK_INPUT_CAPTURE, 0);
	decklink_rmw(in, DECKLINK_IRQ_MASK, DECKLINK_IRQ_FRAME_END | DECKLINK_IRQ_FRAME_MID, 0);
	spin_unlock_irqrestore(&in->irqlock, flags);

	/* The largest frame transfers in a few milliseconds. */
	if (!wait_event_timeout(in->dma_wait, decklink_dma_idle(in), msecs_to_jiffies(200))) {
		v4l2_err(&in->dev->v4l2, "input %u: video DMA did not complete\n", in->idx + 1);
		spin_lock_irqsave(&in->irqlock, flags);
		decklink_rmw(in, DECKLINK_DMA_CTRL, DECKLINK_DMA_ENABLE(DECKLINK_DMA_VIDEO), 0);
		decklink_rmw(in, DECKLINK_DMA_CTRL, 0, DECKLINK_DMA_ENABLE(DECKLINK_DMA_VIDEO));
		if (in->dma_buf)
			vb2_buffer_done(&in->dma_buf->vb.vb2_buf, VB2_BUF_STATE_ERROR);
		in->dma_buf = NULL;
		spin_unlock_irqrestore(&in->irqlock, flags);
	}
	spin_lock_irqsave(&in->irqlock, flags);
	decklink_rmw(in, DECKLINK_IRQ_MASK, DECKLINK_IRQ_DMA_DONE(DECKLINK_DMA_VIDEO), 0);
	spin_unlock_irqrestore(&in->irqlock, flags);
	decklink_return_bufs(in, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops decklink_qops = {
	.queue_setup = decklink_queue_setup,
	.buf_init = decklink_buf_init,
	.buf_cleanup = decklink_buf_cleanup,
	.buf_prepare = decklink_buf_prepare,
	.buf_queue = decklink_buf_queue,
	.start_streaming = decklink_start_streaming,
	.stop_streaming = decklink_stop_streaming,
};

static int decklink_querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
	struct decklink_input *in = video_drvdata(file);

	strscpy(cap->driver, KBUILD_MODNAME, sizeof(cap->driver));
	snprintf(cap->card, sizeof(cap->card), "DeckLink Quad HDMI Recorder %u", in->idx + 1);
	return 0;
}

static int decklink_enum_fmt(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	struct decklink_input *in = video_drvdata(file);
	bool rgb = decklink_cur_format(in)->rgb;
	unsigned int i, n = 0;

	for (i = 0; i < ARRAY_SIZE(decklink_formats); i++) {
		if (decklink_formats[i].rgb != rgb)
			continue;
		if (n++ == f->index) {
			f->pixelformat = decklink_formats[i].fourcc;
			return 0;
		}
	}
	return -EINVAL;
}

static int decklink_g_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct decklink_input *in = video_drvdata(file);

	f->fmt.pix = in->pix;
	return 0;
}

static int decklink_try_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct decklink_input *in = video_drvdata(file);

	decklink_fill_pix(in->mode, f->fmt.pix.pixelformat, decklink_cur_format(in)->rgb,
			  &f->fmt.pix);
	return 0;
}

static int decklink_s_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct decklink_input *in = video_drvdata(file);

	if (vb2_is_busy(&in->queue))
		return -EBUSY;
	decklink_fill_pix(in->mode, f->fmt.pix.pixelformat, decklink_cur_format(in)->rgb,
			  &f->fmt.pix);
	in->pix = f->fmt.pix;
	return 0;
}

static int decklink_enum_input(struct file *file, void *priv, struct v4l2_input *inp)
{
	struct decklink_input *in = video_drvdata(file);

	if (inp->index)
		return -EINVAL;
	snprintf(inp->name, sizeof(inp->name), "HDMI %u", in->idx + 1);
	inp->type = V4L2_INPUT_TYPE_CAMERA;
	inp->capabilities = V4L2_IN_CAP_DV_TIMINGS;
	if (decklink_signal(in) == DECKLINK_NO_SIGNAL)
		inp->status = V4L2_IN_ST_NO_SIGNAL;
	return 0;
}

static int decklink_g_input(struct file *file, void *priv, unsigned int *i)
{
	*i = 0;
	return 0;
}

static int decklink_s_input(struct file *file, void *priv, unsigned int i)
{
	return i ? -EINVAL : 0;
}

static int decklink_s_dv_timings(struct file *file, void *priv, struct v4l2_dv_timings *t)
{
	struct decklink_input *in = video_drvdata(file);
	bool rgb = decklink_cur_format(in)->rgb;
	u32 signal;
	int mode;

	if (!v4l2_find_dv_timings_cap(t, &decklink_timings_cap, 0,
				      decklink_timings_supported, NULL))
		return -EINVAL;
	mode = decklink_mode_by_timings(t);
	if (mode < 0)
		return -EINVAL;

	/* Timings of the incoming signal also select its RGB/YCbCr family. */
	signal = decklink_signal(in);
	if (signal != DECKLINK_NO_SIGNAL &&
	    (signal & DECKLINK_SIGNAL_KEY) == decklink_modes[mode].key)
		rgb = signal & DECKLINK_SIGNAL_RGB;

	decklink_mode_timings(mode, t);
	if (mode == in->mode && rgb == decklink_cur_format(in)->rgb)
		return 0;
	if (vb2_is_busy(&in->queue))
		return -EBUSY;
	in->mode = mode;
	decklink_fill_pix(mode, in->pix.pixelformat, rgb, &in->pix);
	return 0;
}

static int decklink_g_dv_timings(struct file *file, void *priv, struct v4l2_dv_timings *t)
{
	struct decklink_input *in = video_drvdata(file);

	decklink_mode_timings(in->mode, t);
	return 0;
}

static int decklink_query_dv_timings(struct file *file, void *priv, struct v4l2_dv_timings *t)
{
	struct decklink_input *in = video_drvdata(file);
	u32 signal = decklink_signal(in);
	int mode;

	if (signal == DECKLINK_NO_SIGNAL)
		return -ENOLINK;
	mode = decklink_mode_by_key(signal & DECKLINK_SIGNAL_KEY);
	if (mode < 0)
		return -ERANGE;
	decklink_mode_timings(mode, t);
	return 0;
}

static int decklink_enum_dv_timings(struct file *file, void *priv, struct v4l2_enum_dv_timings *t)
{
	if (t->pad)
		return -EINVAL;
	return v4l2_enum_dv_timings_cap(t, &decklink_timings_cap,
					decklink_timings_supported, NULL);
}

static int decklink_dv_timings_cap(struct file *file, void *priv, struct v4l2_dv_timings_cap *cap)
{
	if (cap->pad)
		return -EINVAL;
	*cap = decklink_timings_cap;
	return 0;
}

static void decklink_edid_read(struct decklink_input *in, u8 *edid)
{
	unsigned int i;
	u32 v;

	decklink_rmw(in, DECKLINK_EDID, 0, DECKLINK_EDID_OWN);
	v = decklink_rd(in, DECKLINK_EDID);
	for (i = 0; i < DECKLINK_EDID_BLOCKS * DECKLINK_EDID_BLOCK; i++) {
		v &= ~(DECKLINK_EDID_RDATA | DECKLINK_EDID_ADDR | DECKLINK_EDID_WRITE);
		decklink_wr(in, DECKLINK_EDID, v | DECKLINK_EDID_OWN | DECKLINK_EDID_READ | i);
		v = decklink_rd(in, DECKLINK_EDID);
		edid[i] = FIELD_GET(DECKLINK_EDID_RDATA, v);
	}
	decklink_rmw(in, DECKLINK_EDID, DECKLINK_EDID_OWN, 0);
}

static int decklink_g_edid(struct file *file, void *priv, struct v4l2_edid *e)
{
	struct decklink_input *in = video_drvdata(file);
	u8 edid[DECKLINK_EDID_BLOCKS * DECKLINK_EDID_BLOCK];
	u32 blocks;

	if (e->pad)
		return -EINVAL;
	memset(e->reserved, 0, sizeof(e->reserved));
	decklink_edid_read(in, edid);
	blocks = min(edid[126] + 1, DECKLINK_EDID_BLOCKS);
	if (e->start_block == 0 && e->blocks == 0) {
		e->blocks = blocks;
		return 0;
	}
	if (e->start_block >= blocks)
		return -EINVAL;
	e->blocks = min(e->blocks, blocks - e->start_block);
	memcpy(e->edid, edid + e->start_block * DECKLINK_EDID_BLOCK,
	       e->blocks * DECKLINK_EDID_BLOCK);
	return 0;
}

/* Holding the window for 100 ms is what makes sources re-read the EDID. */
static int decklink_s_edid(struct file *file, void *priv, struct v4l2_edid *e)
{
	struct decklink_input *in = video_drvdata(file);
	unsigned int i, n = e->blocks * DECKLINK_EDID_BLOCK;
	u32 v;

	memset(e->reserved, 0, sizeof(e->reserved));
	if (e->pad || e->start_block)
		return -EINVAL;
	if (e->blocks > DECKLINK_EDID_BLOCKS) {
		e->blocks = DECKLINK_EDID_BLOCKS;
		return -E2BIG;
	}

	decklink_rmw(in, DECKLINK_EDID, 0, DECKLINK_EDID_OWN);
	v = decklink_rd(in, DECKLINK_EDID);
	for (i = 0; i < DECKLINK_EDID_BLOCKS * DECKLINK_EDID_BLOCK; i++)
		decklink_wr(in, DECKLINK_EDID, (v & ~(DECKLINK_EDID_RDATA | DECKLINK_EDID_WDATA |
						 DECKLINK_EDID_ADDR | DECKLINK_EDID_READ)) |
			 DECKLINK_EDID_OWN | DECKLINK_EDID_WRITE |
			 FIELD_PREP(DECKLINK_EDID_WDATA, i < n ? e->edid[i] : 0) | i);
	msleep(100);
	decklink_rmw(in, DECKLINK_EDID, DECKLINK_EDID_OWN, 0);
	return 0;
}

/* The frame rate follows the timings and cannot be set. */
static int decklink_g_parm(struct file *file, void *priv, struct v4l2_streamparm *a)
{
	struct decklink_input *in = video_drvdata(file);
	struct v4l2_dv_timings t;

	if (a->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	decklink_mode_timings(in->mode, &t);
	memset(&a->parm.capture, 0, sizeof(a->parm.capture));
	a->parm.capture.timeperframe = v4l2_calc_timeperframe(&t);
	a->parm.capture.readbuffers = 2;
	return 0;
}

static int decklink_log_status(struct file *file, void *priv)
{
	struct decklink_input *in = video_drvdata(file);

	v4l2_info(&in->dev->v4l2, "input %u: detect %08x %08x link %08x mode %08x dma %08x\n",
		  in->idx + 1, decklink_rd(in, DECKLINK_DETECT), decklink_rd(in, DECKLINK_DETECT2),
		  decklink_rd(in, DECKLINK_LINK), decklink_rd(in, DECKLINK_INPUT_MODE),
		  decklink_rd(in, DECKLINK_DMA_CTRL));
	v4l2_ctrl_handler_log_status(&in->ctrls, in->vdev.name);
	return 0;
}

static int decklink_subscribe_event(struct v4l2_fh *fh, const struct v4l2_event_subscription *sub)
{
	if (sub->type == V4L2_EVENT_SOURCE_CHANGE)
		return v4l2_src_change_event_subscribe(fh, sub);
	return v4l2_ctrl_subscribe_event(fh, sub);
}

static const struct v4l2_ioctl_ops decklink_ioctl_ops = {
	.vidioc_querycap = decklink_querycap,
	.vidioc_enum_fmt_vid_cap = decklink_enum_fmt,
	.vidioc_g_fmt_vid_cap = decklink_g_fmt,
	.vidioc_s_fmt_vid_cap = decklink_s_fmt,
	.vidioc_try_fmt_vid_cap = decklink_try_fmt,
	.vidioc_enum_input = decklink_enum_input,
	.vidioc_g_input = decklink_g_input,
	.vidioc_s_input = decklink_s_input,
	.vidioc_s_dv_timings = decklink_s_dv_timings,
	.vidioc_g_dv_timings = decklink_g_dv_timings,
	.vidioc_query_dv_timings = decklink_query_dv_timings,
	.vidioc_enum_dv_timings = decklink_enum_dv_timings,
	.vidioc_dv_timings_cap = decklink_dv_timings_cap,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
	.vidioc_g_parm = decklink_g_parm,
	.vidioc_g_edid = decklink_g_edid,
	.vidioc_s_edid = decklink_s_edid,
	.vidioc_log_status = decklink_log_status,
	.vidioc_subscribe_event = decklink_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static const struct v4l2_file_operations decklink_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.read = vb2_fop_read,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

int decklink_video_register(struct decklink_input *in)
{
	struct video_device *vdev = &in->vdev;
	struct vb2_queue *q = &in->queue;
	unsigned long flags;
	int ret;

	mutex_init(&in->lock);
	spin_lock_init(&in->irqlock);
	INIT_LIST_HEAD(&in->bufs);
	init_waitqueue_head(&in->dma_wait);
	in->mode = DECKLINK_DEFAULT_MODE;
	decklink_fill_pix(in->mode, decklink_formats[0].fourcc, false, &in->pix);

	INIT_WORK(&in->power_work, decklink_power_work);
	in->link = decklink_rd(in, DECKLINK_LINK) & DECKLINK_LINK_ACTIVE;
	v4l2_ctrl_handler_init(&in->ctrls, 1);
	in->power_present = v4l2_ctrl_new_std(&in->ctrls, NULL, V4L2_CID_DV_RX_POWER_PRESENT,
					      0, 1, 0, in->link);
	if (in->ctrls.error)
		return in->ctrls.error;

	q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	q->io_modes = VB2_MMAP | VB2_DMABUF | VB2_READ;
	q->drv_priv = in;
	q->buf_struct_size = sizeof(struct decklink_buf);
	q->ops = &decklink_qops;
	q->mem_ops = &vb2_dma_sg_memops;
	q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC | V4L2_BUF_FLAG_TSTAMP_SRC_EOF;
	q->min_queued_buffers = 2;
	q->lock = &in->lock;
	q->dev = &in->dev->pdev->dev;
	ret = vb2_queue_init(q);
	if (ret)
		return ret;

	snprintf(vdev->name, sizeof(vdev->name), "DeckLink Quad HDMI Recorder %u", in->idx + 1);
	vdev->v4l2_dev = &in->dev->v4l2;
	vdev->fops = &decklink_fops;
	vdev->ioctl_ops = &decklink_ioctl_ops;
	vdev->release = video_device_release_empty;
	vdev->lock = &in->lock;
	vdev->queue = q;
	vdev->ctrl_handler = &in->ctrls;
	vdev->vfl_dir = VFL_DIR_RX;
	vdev->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_READWRITE;
	video_set_drvdata(vdev, in);

	ret = video_register_device(vdev, VFL_TYPE_VIDEO, -1);
	if (ret)
		return ret;

	/* The tick queues events, which needs a registered device. */
	spin_lock_irqsave(&in->irqlock, flags);
	in->signal = decklink_signal(in);
	decklink_rmw(in, DECKLINK_IRQ_MASK, 0, DECKLINK_IRQ_TICK);
	spin_unlock_irqrestore(&in->irqlock, flags);
	return 0;
}

void decklink_video_unregister(struct decklink_input *in)
{
	vb2_video_unregister_device(&in->vdev);
}

/* After the IRQ is gone and the last file handle is closed. */
void decklink_video_release(struct decklink_input *in)
{
	if (in->power_present)
		cancel_work_sync(&in->power_work);
	v4l2_ctrl_handler_free(&in->ctrls);
}
