// SPDX-License-Identifier: GPL-2.0-only
/*
 * Blackmagic Design DeckLink Quad HDMI Recorder
 *
 * Four independent HDMI inputs behind one PCIe function. Each input has its
 * own register bank, DMA engine and on-card frame memory; they share a
 * single MSI.
 */

#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>

#include "decklink.h"

#define PCI_VENDOR_ID_BLACKMAGIC	0xbdbd
#define PCI_DEVICE_ID_QUAD_HDMI_REC	0xa14e

static irqreturn_t decklink_irq(int irq, void *data)
{
	struct decklink *dev = data;
	irqreturn_t ret = IRQ_NONE;
	unsigned int i;

	for (i = 0; i < DECKLINK_INPUTS; i++) {
		struct decklink_input *in = &dev->in[i];
		u32 status = decklink_rd(in, DECKLINK_IRQ_STATUS);

		if (!status || status == ~0u)
			continue;
		decklink_video_irq(in, status);
		decklink_audio_irq(in);
		ret = IRQ_HANDLED;
	}
	return ret;
}

/* Input setup the vendor driver and its helper daemon perform at load. */
static void decklink_input_hw_init(struct decklink_input *in)
{
	decklink_wr(in, DECKLINK_IRQ_MASK, 0);
	decklink_wr(in, DECKLINK_DMA_CTRL, 0);
	decklink_rd(in, DECKLINK_IRQ_STATUS);

	decklink_rmw(in, DECKLINK_MISC_2C8, 0, 0x10);
	decklink_wr(in, DECKLINK_INPUT_CTRL, DECKLINK_INPUT_HDMI);
	decklink_rmw(in, DECKLINK_MISC_098, 0, 0x08);
	decklink_rmw(in, DECKLINK_MISC_080, 0, 0x00c00000);
	decklink_rmw(in, DECKLINK_AUDIO_CTRL, 0, 0x4040);

	decklink_wr(in, DECKLINK_DMA_CTRL, DECKLINK_DMA_ENABLE(DECKLINK_DMA_VIDEO));
}

static void decklink_input_hw_stop(struct decklink_input *in)
{
	decklink_wr(in, DECKLINK_IRQ_MASK, 0);
	decklink_wr(in, DECKLINK_INPUT_CTRL, DECKLINK_INPUT_HDMI);
	decklink_wr(in, DECKLINK_DMA_CTRL, 0);
}

static void decklink_v4l2_release(struct v4l2_device *v4l2)
{
	struct decklink *dev = container_of(v4l2, struct decklink, v4l2);
	unsigned int i;

	for (i = 0; i < DECKLINK_INPUTS; i++)
		decklink_video_release(&dev->in[i]);
	v4l2_device_unregister(v4l2);
	kfree(dev);
}

static int decklink_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct decklink *dev;
	unsigned int i;
	u32 fw;
	int ret;

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;
	pci_set_master(pdev);

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret)
		return ret;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;
	dev->pdev = pdev;

	dev->mmio = pcim_iomap_region(pdev, 0, KBUILD_MODNAME);
	if (IS_ERR(dev->mmio)) {
		ret = PTR_ERR(dev->mmio);
		goto err_free;
	}

	for (i = 0; i < DECKLINK_INPUTS; i++) {
		dev->in[i].dev = dev;
		dev->in[i].idx = i;
		dev->in[i].regs = dev->mmio + i * DECKLINK_BANK_STRIDE;
	}

	fw = decklink_rd(&dev->in[0], DECKLINK_FW_ID);
	if (fw == ~0u) {
		dev_err(&pdev->dev, "card does not respond\n");
		ret = -ENODEV;
		goto err_free;
	}
	dev_info(&pdev->dev, "firmware %08x date %08x serial %08x\n", fw,
		 decklink_rd(&dev->in[0], DECKLINK_FW_DATE),
		 decklink_rd(&dev->in[0], DECKLINK_SERIAL));

	ret = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI | PCI_IRQ_INTX);
	if (ret < 0)
		goto err_free;

	dev->v4l2.release = decklink_v4l2_release;
	ret = v4l2_device_register(&pdev->dev, &dev->v4l2);
	if (ret)
		goto err_irq_vectors;

	for (i = 0; i < DECKLINK_INPUTS; i++)
		decklink_input_hw_init(&dev->in[i]);

	ret = request_irq(pci_irq_vector(pdev, 0), decklink_irq, IRQF_SHARED,
			  KBUILD_MODNAME, dev);
	if (ret)
		goto err_v4l2;

	for (i = 0; i < DECKLINK_INPUTS; i++) {
		ret = decklink_video_register(&dev->in[i]);
		if (ret)
			goto err_video;
	}

	ret = decklink_alsa_register(dev);
	if (ret)
		goto err_video;

	pci_set_drvdata(pdev, dev);
	return 0;

err_video:
	while (i--)
		decklink_video_unregister(&dev->in[i]);
	for (i = 0; i < DECKLINK_INPUTS; i++)
		decklink_input_hw_stop(&dev->in[i]);
	free_irq(pci_irq_vector(pdev, 0), dev);
err_v4l2:
	for (i = 0; i < DECKLINK_INPUTS; i++)
		decklink_video_release(&dev->in[i]);
	v4l2_device_unregister(&dev->v4l2);
err_irq_vectors:
	pci_free_irq_vectors(pdev);
err_free:
	kfree(dev);
	return ret;
}

static void decklink_remove(struct pci_dev *pdev)
{
	struct decklink *dev = pci_get_drvdata(pdev);
	unsigned int i;

	decklink_alsa_unregister(dev);
	for (i = 0; i < DECKLINK_INPUTS; i++)
		decklink_video_unregister(&dev->in[i]);
	for (i = 0; i < DECKLINK_INPUTS; i++)
		decklink_input_hw_stop(&dev->in[i]);
	free_irq(pci_irq_vector(pdev, 0), dev);
	pci_free_irq_vectors(pdev);
	v4l2_device_disconnect(&dev->v4l2);
	v4l2_device_put(&dev->v4l2);
}

static const struct pci_device_id decklink_pci_ids[] = {
	{ PCI_DEVICE(PCI_VENDOR_ID_BLACKMAGIC, PCI_DEVICE_ID_QUAD_HDMI_REC) },
	{ }
};
MODULE_DEVICE_TABLE(pci, decklink_pci_ids);

static struct pci_driver decklink_pci_driver = {
	.name = KBUILD_MODNAME,
	.id_table = decklink_pci_ids,
	.probe = decklink_probe,
	.remove = decklink_remove,
};
module_pci_driver(decklink_pci_driver);

MODULE_DESCRIPTION("Blackmagic Design DeckLink Quad HDMI Recorder");
MODULE_LICENSE("GPL");
