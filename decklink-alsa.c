// SPDX-License-Identifier: GPL-2.0-only
/*
 * Blackmagic Design DeckLink Quad HDMI Recorder: ALSA capture
 *
 * The card streams embedded HDMI audio into a host ring of one second of
 * 16 channel, 48 kHz frames and reports its write position. Each sample is
 * 24 bits in the low end of a 32-bit word. Every interrupt of the input
 * copies the new frames, reduced to the channel count and sample width the
 * application asked for, into the ALSA buffer.
 */

#include <linux/dma-mapping.h>
#include <sound/core.h>
#include <sound/pcm.h>

#include "decklink.h"

#define DECKLINK_AUDIO_RATE	48000
#define DECKLINK_AUDIO_CHANNELS	16
#define DECKLINK_AUDIO_SAMPLE_BITS	24
#define DECKLINK_AUDIO_FRAME	(DECKLINK_AUDIO_CHANNELS * sizeof(u32))
#define DECKLINK_AUDIO_RING	(DECKLINK_AUDIO_RATE * DECKLINK_AUDIO_FRAME)
#define DECKLINK_AUDIO_CHUNK	SZ_64K
#define DECKLINK_AUDIO_CHUNKS	DIV_ROUND_UP(DECKLINK_AUDIO_RING, DECKLINK_AUDIO_CHUNK)
/* Longest gap between interrupts is the 50 Hz tick. */
#define DECKLINK_AUDIO_MIN_PERIOD	1024

static_assert(DECKLINK_AUDIO_CHUNK % DECKLINK_AUDIO_FRAME == 0);
static_assert(DECKLINK_AUDIO_CHUNKS + 1 <= DECKLINK_DESC_PER_PAGE);

struct decklink_audio {
	struct decklink_input *in;
	struct snd_pcm_substream *substream;	/* non-NULL while running */

	void *chunk[DECKLINK_AUDIO_CHUNKS];
	dma_addr_t chunk_dma[DECKLINK_AUDIO_CHUNKS];
	struct decklink_desc *desc;
	dma_addr_t desc_dma;

	u32 ring_pos;		/* next ring frame to copy */
	u32 buf_pos;		/* next ALSA buffer frame to fill */
	u32 period_fill;	/* frames since the last period boundary */
};

static const struct snd_pcm_hardware decklink_pcm_hw = {
	.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S32_LE,
	.rates = SNDRV_PCM_RATE_48000,
	.rate_min = DECKLINK_AUDIO_RATE,
	.rate_max = DECKLINK_AUDIO_RATE,
	.channels_min = 2,
	.channels_max = DECKLINK_AUDIO_CHANNELS,
	.buffer_bytes_max = DECKLINK_AUDIO_RING,
	.period_bytes_min = 2 * sizeof(s16) * DECKLINK_AUDIO_MIN_PERIOD,
	.period_bytes_max = DECKLINK_AUDIO_RING / 2,
	.periods_min = 2,
	.periods_max = 1024,
};

static void decklink_audio_free_ring(struct decklink_audio *au)
{
	struct device *dev = &au->in->dev->pdev->dev;
	unsigned int i;

	for (i = 0; i < DECKLINK_AUDIO_CHUNKS; i++)
		if (au->chunk[i])
			dma_free_coherent(dev, DECKLINK_AUDIO_CHUNK, au->chunk[i],
					  au->chunk_dma[i]);
	if (au->desc)
		dma_free_coherent(dev, DECKLINK_DESC_PAGE, au->desc, au->desc_dma);
	memset(au->chunk, 0, sizeof(au->chunk));
	au->desc = NULL;
}

/* One table page whose header points back to itself makes the DMA loop. */
static int decklink_audio_alloc_ring(struct decklink_audio *au)
{
	struct device *dev = &au->in->dev->pdev->dev;
	unsigned int i;

	au->desc = dma_alloc_coherent(dev, DECKLINK_DESC_PAGE, &au->desc_dma, GFP_KERNEL);
	if (!au->desc)
		return -ENOMEM;
	au->desc[0].ctl = cpu_to_le32(DECKLINK_DESC_HEADER);
	au->desc[0].host_hi = cpu_to_le32(upper_32_bits(au->desc_dma));
	au->desc[0].host_lo = cpu_to_le32(lower_32_bits(au->desc_dma));

	for (i = 0; i < DECKLINK_AUDIO_CHUNKS; i++) {
		u32 len = min_t(u32, DECKLINK_AUDIO_CHUNK,
				DECKLINK_AUDIO_RING - i * DECKLINK_AUDIO_CHUNK);
		struct decklink_desc *d = &au->desc[i + 1];

		au->chunk[i] = dma_alloc_coherent(dev, DECKLINK_AUDIO_CHUNK, &au->chunk_dma[i],
						  GFP_KERNEL);
		if (!au->chunk[i]) {
			decklink_audio_free_ring(au);
			return -ENOMEM;
		}
		d->ctl = cpu_to_le32(len |
				     (i == DECKLINK_AUDIO_CHUNKS - 1 ? DECKLINK_DESC_LAST : 0));
		d->host_hi = cpu_to_le32(upper_32_bits(au->chunk_dma[i]));
		d->host_lo = cpu_to_le32(lower_32_bits(au->chunk_dma[i]));
	}
	return 0;
}

static const __le32 *decklink_audio_frame(struct decklink_audio *au, u32 pos)
{
	u32 off = pos * DECKLINK_AUDIO_FRAME;

	return au->chunk[off / DECKLINK_AUDIO_CHUNK] + off % DECKLINK_AUDIO_CHUNK;
}

static u32 decklink_audio_hw_pos(struct decklink_input *in)
{
	u32 pos = decklink_rd(in, DECKLINK_AUDIO_WRPTR) >> 16;

	return pos < DECKLINK_AUDIO_RATE ? pos : 0;
}

/* Copy new ring frames into the ALSA buffer. Returns true on a period boundary. */
static bool decklink_audio_copy(struct decklink_audio *au, struct snd_pcm_runtime *rt)
{
	u32 hw = decklink_audio_hw_pos(au->in);
	u32 n = (hw + DECKLINK_AUDIO_RATE - au->ring_pos) % DECKLINK_AUDIO_RATE;
	unsigned int ch, channels = rt->channels;
	bool to_s16 = rt->format == SNDRV_PCM_FORMAT_S16_LE;
	unsigned int shift = to_s16 ? DECKLINK_AUDIO_SAMPLE_BITS - 16 :
				      32 - DECKLINK_AUDIO_SAMPLE_BITS;

	while (n--) {
		const __le32 *src = decklink_audio_frame(au, au->ring_pos);
		void *dst = rt->dma_area + frames_to_bytes(rt, au->buf_pos);

		for (ch = 0; ch < channels; ch++) {
			u32 sample = le32_to_cpu(src[ch]);

			if (to_s16)
				((__le16 *)dst)[ch] = cpu_to_le16(sample >> shift);
			else
				((__le32 *)dst)[ch] = cpu_to_le32(sample << shift);
		}
		au->ring_pos = (au->ring_pos + 1) % DECKLINK_AUDIO_RATE;
		au->buf_pos = (au->buf_pos + 1) % rt->buffer_size;
		au->period_fill++;
	}
	if (au->period_fill < rt->period_size)
		return false;
	au->period_fill %= rt->period_size;
	return true;
}

/* Called with irqlock held. */
bool decklink_audio_running(struct decklink_input *in)
{
	return in->audio && in->audio->substream;
}

void decklink_audio_irq(struct decklink_input *in)
{
	struct decklink_audio *au = in->audio;
	struct snd_pcm_substream *ss;
	bool elapsed = false;

	if (!au)
		return;
	spin_lock(&in->irqlock);
	ss = au->substream;
	if (ss)
		elapsed = decklink_audio_copy(au, ss->runtime);
	spin_unlock(&in->irqlock);
	if (elapsed)
		snd_pcm_period_elapsed(ss);
}

static int decklink_pcm_open(struct snd_pcm_substream *ss)
{
	struct decklink_audio *au = snd_pcm_substream_chip(ss);
	struct snd_pcm_runtime *rt = ss->runtime;
	int ret;

	rt->hw = decklink_pcm_hw;
	ret = snd_pcm_hw_constraint_step(rt, 0, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_minmax(rt, SNDRV_PCM_HW_PARAM_PERIOD_SIZE,
					   DECKLINK_AUDIO_MIN_PERIOD, UINT_MAX);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_msbits(rt, 0, 32, DECKLINK_AUDIO_SAMPLE_BITS);
	if (ret < 0)
		return ret;
	return decklink_audio_alloc_ring(au);
}

static int decklink_pcm_close(struct snd_pcm_substream *ss)
{
	struct decklink_audio *au = snd_pcm_substream_chip(ss);

	/* The DMA was stopped by the trigger; make sure no handler still reads the ring. */
	synchronize_irq(pci_irq_vector(au->in->dev->pdev, 0));
	decklink_audio_free_ring(au);
	return 0;
}

static int decklink_pcm_prepare(struct snd_pcm_substream *ss)
{
	struct decklink_audio *au = snd_pcm_substream_chip(ss);

	au->buf_pos = 0;
	au->period_fill = 0;
	return 0;
}

static int decklink_pcm_trigger(struct snd_pcm_substream *ss, int cmd)
{
	struct decklink_audio *au = snd_pcm_substream_chip(ss);
	struct decklink_input *in = au->in;
	unsigned long flags;
	u32 ctrl;

	spin_lock_irqsave(&in->irqlock, flags);
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		decklink_wr(in, DECKLINK_DMA_DESC_HI(DECKLINK_DMA_AUDIO),
			    upper_32_bits(au->desc_dma));
		decklink_wr(in, DECKLINK_DMA_DESC_LO(DECKLINK_DMA_AUDIO),
			    lower_32_bits(au->desc_dma));
		decklink_wr(in, DECKLINK_DMA_TABLE_SIZE(DECKLINK_DMA_AUDIO),
			 (DECKLINK_AUDIO_CHUNKS + 1) * sizeof(struct decklink_desc));
		ctrl = (decklink_rd(in, DECKLINK_DMA_CTRL) & ~DECKLINK_DMA_START_ALL) |
		       DECKLINK_DMA_ENABLE(DECKLINK_DMA_AUDIO);
		decklink_wr(in, DECKLINK_DMA_CTRL, ctrl);
		decklink_wr(in, DECKLINK_DMA_CTRL, ctrl | DECKLINK_DMA_START(DECKLINK_DMA_AUDIO));
		decklink_rmw(in, DECKLINK_INPUT_CTRL, 0, DECKLINK_INPUT_CAPTURE);
		au->ring_pos = decklink_audio_hw_pos(in);
		au->substream = ss;
		break;
	case SNDRV_PCM_TRIGGER_STOP:
		au->substream = NULL;
		decklink_rmw(in, DECKLINK_DMA_CTRL,
			  DECKLINK_DMA_START_ALL | DECKLINK_DMA_ENABLE(DECKLINK_DMA_AUDIO), 0);
		if (!in->streaming)
			decklink_rmw(in, DECKLINK_INPUT_CTRL, DECKLINK_INPUT_CAPTURE, 0);
		break;
	default:
		spin_unlock_irqrestore(&in->irqlock, flags);
		return -EINVAL;
	}
	spin_unlock_irqrestore(&in->irqlock, flags);
	return 0;
}

static snd_pcm_uframes_t decklink_pcm_pointer(struct snd_pcm_substream *ss)
{
	struct decklink_audio *au = snd_pcm_substream_chip(ss);

	return READ_ONCE(au->buf_pos);
}

static const struct snd_pcm_ops decklink_pcm_ops = {
	.open = decklink_pcm_open,
	.close = decklink_pcm_close,
	.prepare = decklink_pcm_prepare,
	.trigger = decklink_pcm_trigger,
	.pointer = decklink_pcm_pointer,
};

int decklink_alsa_register(struct decklink *dev)
{
	struct snd_card *card;
	unsigned int i;
	int ret;

	ret = snd_card_new(&dev->pdev->dev, -1, KBUILD_MODNAME,
			   THIS_MODULE, 0, &card);
	if (ret)
		return ret;
	strscpy(card->driver, KBUILD_MODNAME, sizeof(card->driver));
	strscpy(card->shortname, "DeckLink Quad HDMI", sizeof(card->shortname));
	snprintf(card->longname, sizeof(card->longname),
		 "Blackmagic DeckLink Quad HDMI Recorder at %s", pci_name(dev->pdev));

	for (i = 0; i < DECKLINK_INPUTS; i++) {
		struct decklink_input *in = &dev->in[i];
		struct decklink_audio *au;
		struct snd_pcm *pcm;

		au = devm_kzalloc(&dev->pdev->dev, sizeof(*au), GFP_KERNEL);
		if (!au) {
			ret = -ENOMEM;
			goto err;
		}
		au->in = in;

		ret = snd_pcm_new(card, "HDMI", i, 0, 1, &pcm);
		if (ret)
			goto err;
		pcm->private_data = au;
		snprintf(pcm->name, sizeof(pcm->name), "HDMI %u", i + 1);
		snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_CAPTURE, &decklink_pcm_ops);
		snd_pcm_set_managed_buffer_all(pcm, SNDRV_DMA_TYPE_VMALLOC, NULL, 0, 0);
		in->audio = au;
	}

	ret = snd_card_register(card);
	if (ret)
		goto err;
	dev->card = card;
	return 0;

err:
	for (i = 0; i < DECKLINK_INPUTS; i++)
		dev->in[i].audio = NULL;
	snd_card_free(card);
	return ret;
}

void decklink_alsa_unregister(struct decklink *dev)
{
	unsigned int i;

	if (!dev->card)
		return;
	snd_card_free(dev->card);
	for (i = 0; i < DECKLINK_INPUTS; i++)
		dev->in[i].audio = NULL;
}
