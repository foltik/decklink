/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Blackmagic Design DeckLink Quad HDMI Recorder
 */
#ifndef DECKLINK_H
#define DECKLINK_H

#include <linux/bits.h>
#include <linux/io.h>
#include <linux/pci.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-dv-timings.h>
#include <media/videobuf2-v4l2.h>

#define DECKLINK_INPUTS		4
#define DECKLINK_BANK_STRIDE	0x2000

/*
 * Each input has its own register bank at BAR0 + input * DECKLINK_BANK_STRIDE.
 * All offsets below are relative to that bank.
 */
#define DECKLINK_DMA_DESC_HI(ch)	((ch) * 8)
#define DECKLINK_DMA_DESC_LO(ch)	((ch) * 8 + 4)
#define DECKLINK_DMA_CTRL		0x020
/* Writing 0 to a start bit has no effect; it reads 1 while the channel runs. */
#define  DECKLINK_DMA_START(ch)		BIT(ch)
#define  DECKLINK_DMA_START_ALL		GENMASK(3, 0)
#define  DECKLINK_DMA_ENABLE(ch)	BIT((ch) + 4)
#define DECKLINK_DMA_TABLE_SIZE(ch)	(0x030 + (ch) * 4)
#define DECKLINK_IRQ_STATUS		0x040	/* read to clear */
#define DECKLINK_LINK			0x048
#define  DECKLINK_LINK_ACTIVE		BIT(31)	/* source drives a link; there is no 5 V detect */
#define  DECKLINK_LINK_CRC_ERRORS	GENMASK(23, 8)
#define DECKLINK_IRQ_MASK		0x044
#define  DECKLINK_IRQ_DMA_DONE(ch)	BIT(ch)
#define  DECKLINK_IRQ_FRAME_END		BIT(10)	/* last active line is in card memory */
#define  DECKLINK_IRQ_FRAME_MID		BIT(11)	/* middle of the active picture */
#define  DECKLINK_IRQ_TICK		BIT(12)	/* free running, 50 Hz */
#define DECKLINK_SERIAL			0x050
#define DECKLINK_AUDIO_CTRL		0x064
#define DECKLINK_NEXT_FRAME_ANC		0x074
#define DECKLINK_MISC_080		0x080	/* purpose unknown */
#define DECKLINK_INPUT_CTRL		0x084
#define  DECKLINK_INPUT_HDMI		0x10
#define  DECKLINK_INPUT_CAPTURE		0x06
#define DECKLINK_FW_DATE		0x08c
#define DECKLINK_NEXT_FRAME		0x090
#define DECKLINK_INPUT_MODE		0x094
#define  DECKLINK_INPUT_MODE_KEY	(GENMASK(15, 0) & ~BIT(9))
#define  DECKLINK_INPUT_MODE_FMT	GENMASK(23, 16)
#define DECKLINK_MISC_098		0x098	/* purpose unknown */
#define DECKLINK_DETECT			0x09c
#define  DECKLINK_DETECT_RGB		BIT(17)
#define  DECKLINK_DETECT_LOCKED		BIT(25)
#define DECKLINK_AUDIO_WRPTR		0x0a0
#define DECKLINK_FW_ID			0x224	/* all ones when the card stops responding */
#define DECKLINK_DETECT2		0x228
#define DECKLINK_EDID			0x250	/* byte window into the sink EDID RAM */
#define  DECKLINK_EDID_OWN		BIT(31)	/* held >= 100 ms around writes */
#define  DECKLINK_EDID_WRITE		BIT(30)
#define  DECKLINK_EDID_READ		BIT(29)
#define  DECKLINK_EDID_RDATA		GENMASK(23, 16)
#define  DECKLINK_EDID_WDATA		GENMASK(15, 8)
#define  DECKLINK_EDID_ADDR		GENMASK(7, 0)
#define DECKLINK_EDID_BLOCK		128
#define DECKLINK_EDID_BLOCKS		2
#define DECKLINK_MISC_2C8		0x2c8	/* purpose unknown */

#define DECKLINK_DMA_VIDEO	1
#define DECKLINK_DMA_AUDIO	3

/*
 * On-card frame memory. Each input owns a region; frames are written to
 * "slots" in it, each followed by an ancillary data area of fixed size.
 */
#define DECKLINK_CARD_MEM_BASE		0x04000000
#define DECKLINK_CARD_MEM_STRIDE	0x1f000000
#define DECKLINK_ANC_BYTES		5760000
/* A 4K frame takes ~13 ms to DMA out, so a slot must survive one more frame. */
#define DECKLINK_SLOTS	3

/*
 * DMA descriptor table: 4 KiB pages of 16-byte entries. Entry 0 of each page
 * is a header linking to the next page, so pages need not be contiguous.
 */
struct decklink_desc {
	__le32 ctl;
	__le32 card_addr;
	__le32 host_hi;
	__le32 host_lo;
};

#define DECKLINK_DESC_PAGE	SZ_4K
#define DECKLINK_DESC_PER_PAGE	(DECKLINK_DESC_PAGE / sizeof(struct decklink_desc))
#define DECKLINK_DESC_HEADER	BIT(24)
#define DECKLINK_DESC_LINK	BIT(25)
#define DECKLINK_DESC_LAST	BIT(26)
#define DECKLINK_DESC_CARD_ADDR	BIT(27)
#define DECKLINK_DESC_MAX_LEN	SZ_8M

/*
 * The card does no RGB <-> YCbCr conversion: a capture format must be of the
 * same family as the incoming signal.
 */
struct decklink_format {
	u32 fourcc;
	u8 code;			/* INPUT_MODE pixel format field */
	u8 bpp;				/* bytes per pixel */
	bool rgb;
};

struct decklink_buf {
	struct vb2_v4l2_buffer vb;	/* must be first */
	struct list_head list;
	struct decklink_desc *desc;
	dma_addr_t desc_dma;
	size_t desc_size;
	u32 table_bytes;
};

struct decklink;
struct decklink_audio;

struct decklink_input {
	struct decklink *dev;
	unsigned int idx;
	void __iomem *regs;

	struct video_device vdev;
	struct vb2_queue queue;
	struct mutex lock;		/* serialises ioctls and vb2 */
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *power_present;
	struct work_struct power_work;	/* moves link state from IRQ into the control */

	/* Configured capture format; changes only while the queue is idle. */
	unsigned int mode;		/* index into the mode table */
	struct v4l2_pix_format pix;

	/* Everything below is shared with the interrupt handler. */
	spinlock_t irqlock;
	struct list_head bufs;
	struct decklink_buf *dma_buf;	/* buffer the video DMA is writing */
	wait_queue_head_t dma_wait;
	bool streaming;
	int fill_slot;			/* slot the frame in progress goes to */
	int next_slot;			/* slot programmed for the frame after it */
	u32 sequence;
	u32 signal;			/* last signal state, for change events */
	bool link;			/* last DECKLINK_LINK_ACTIVE state */

	struct decklink_audio *audio;
};

struct decklink {
	struct pci_dev *pdev;
	void __iomem *mmio;
	struct v4l2_device v4l2;
	struct decklink_input in[DECKLINK_INPUTS];
	struct snd_card *card;
};

static inline u32 decklink_rd(struct decklink_input *in, u32 reg)
{
	return readl(in->regs + reg);
}

static inline void decklink_wr(struct decklink_input *in, u32 reg, u32 val)
{
	writel(val, in->regs + reg);
}

static inline void decklink_rmw(struct decklink_input *in, u32 reg, u32 clear, u32 set)
{
	decklink_wr(in, reg, (decklink_rd(in, reg) & ~clear) | set);
}

int decklink_video_register(struct decklink_input *in);
void decklink_video_unregister(struct decklink_input *in);
void decklink_video_release(struct decklink_input *in);
void decklink_video_irq(struct decklink_input *in, u32 status);

int decklink_alsa_register(struct decklink *dev);
void decklink_alsa_unregister(struct decklink *dev);
void decklink_audio_irq(struct decklink_input *in);
bool decklink_audio_running(struct decklink_input *in);

#endif
