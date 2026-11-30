/* SPDX-License-Identifier: GPL-2.0 */
#include <dt-bindings/interrupt-controller/arm-gic.h>
#include <linux/bitfield.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irqdomain.h>
#include <linux/kfifo.h>
#include <linux/mfd/syscon.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>

#define SCO_INFRA_MISC 0xf00
#define SCO_INFRA_MASK BIT(11)
#define SCO_PACKET_READ 0x140
#define SCO_PACKET_WRITE 0x144
#define SCO_PACKET_CTRL 0x148
#define SCO_PACKET_IRQ BIT(31)
#define SCO_PACKET_ACK (GENMASK(24, 21) | SCO_PACKET_IRQ)
#define SCO_SRAM_SIZE 0x10000
#define SCO_SRAM_ASLEEP 0xdeadfeed
#define SCO_SRAM_MAX_BURST 180
#define SCO_RX_BLOCK 30

struct stp_sco {
	struct hci_dev *hdev;
	struct regmap *infra;
	void __iomem *regs;
	void __iomem *sram;
	unsigned int irq;
	unsigned int previous_mask;
	int handle;
	bool seen_data;
	spinlock_t tx_lock;
	DECLARE_KFIFO(tx, u8, 1024);
};

/* Layout and validity masks are shared with the MediaTek BTCVSD ALSA driver. */
static const struct {
	u8 length;
	u8 count;
	u32 valid[6];
} stp_sco_layout[] = {
	{ 30, 6, { 1, 2, 4, 8, 16, 32 } },
	{ 60, 3, { 1, 1, 2, 2, 4, 4 } },
	{ 90, 2, { 1, 1, 1, 2, 2, 2 } },
	{ 120, 1, { 1, 1, 1, 1 } },
	{ 10, 18, { 7, 7 << 3, 7 << 6, 7 << 9, 7 << 12, 7 << 15 } },
	{ 20, 9, { 3, 3 << 1, 3 << 3, 3 << 4, 3 << 6, 3 << 7 } },
};

static void __iomem *stp_sco_buffer(struct stp_sco *sco, int offset,
				     unsigned int stride, unsigned int count)
{
	u32 address = readl(sco->regs + offset);

	if (address == SCO_SRAM_ASLEEP)
		return NULL;
	address &= 0xffff;
	if (!IS_ALIGNED(address, 2) || stride * count > SCO_SRAM_SIZE - address)
		return NULL;
	return sco->sram + address;
}

static void stp_sco_receive(struct stp_sco *sco, int handle,
			    const u8 *data, bool valid)
{
	struct sk_buff *skb = bt_skb_alloc(HCI_SCO_HDR_SIZE + SCO_RX_BLOCK, GFP_KERNEL);
	struct hci_sco_hdr *header;

	if (!skb)
		return;
	header = skb_put(skb, HCI_SCO_HDR_SIZE);
	header->handle = cpu_to_le16(hci_handle_pack(handle, valid ? 0 : 1));
	header->dlen = SCO_RX_BLOCK;
	skb_put_data(skb, data, SCO_RX_BLOCK);
	hci_skb_pkt_type(skb) = HCI_SCODATA_PKT;
	hci_recv_frame(sco->hdev, skb);
}

static irqreturn_t stp_sco_interrupt(int irq, void *arg)
{
	struct stp_sco *sco = arg;
	u8 data[SCO_SRAM_MAX_BURST];
	void __iomem *buffer;
	u32 ctrl = readl(sco->regs + SCO_PACKET_CTRL);
	unsigned int type, length, stride, count, size, i, j;
	int handle = READ_ONCE(sco->handle);

	if (ctrl == SCO_SRAM_ASLEEP || ctrl == U32_MAX || !(ctrl & SCO_PACKET_IRQ))
		return IRQ_NONE;
	type = FIELD_GET(GENMASK(20, 18), ctrl);
	if (handle < 0 || type >= ARRAY_SIZE(stp_sco_layout))
		goto acknowledge;

	length = stp_sco_layout[type].length;
	count = stp_sco_layout[type].count;
	size = length * count;
	stride = ALIGN(length, 4);
	buffer = stp_sco_buffer(sco, SCO_PACKET_READ, stride, count);
	if (buffer) {
		if (stride == length && IS_ALIGNED((unsigned long)buffer, 4)) {
			for (i = 0; i < size; i += 4)
				put_unaligned_le32(readl(buffer + i), data + i);
		} else {
			for (i = 0; i < count; i++)
				for (j = 0; j < length; j += 2)
					put_unaligned_le16(readw(buffer + i * stride + j),
							   data + i * length + j);
		}
		for (i = 0; i < size / SCO_RX_BLOCK; i++) {
			u32 mask = stp_sco_layout[type].valid[i];

			stp_sco_receive(sco, handle, data + i * SCO_RX_BLOCK,
					(ctrl & mask) == mask);
		}
		if (!sco->seen_data) {
			sco->seen_data = true;
			bt_dev_info(sco->hdev, "MT6785 SCO SRAM received %u-byte burst", size);
		}
	}

	buffer = stp_sco_buffer(sco, SCO_PACKET_WRITE, stride, count);
	if (buffer) {
		unsigned int written = kfifo_out_spinlocked(&sco->tx, data, size,
							   &sco->tx_lock);

		memset(data + written, 0, size - written);
		if (stride == length && IS_ALIGNED((unsigned long)buffer, 4)) {
			for (i = 0; i < size; i += 4)
				writel(get_unaligned_le32(data + i), buffer + i);
		} else {
			for (i = 0; i < count; i++)
				for (j = 0; j < length; j += 2)
					writew(get_unaligned_le16(data + i * length + j),
					       buffer + i * stride + j);
		}
	}

acknowledge:
	writel(ctrl & ~SCO_PACKET_ACK, sco->regs + SCO_PACKET_CTRL);
	return IRQ_HANDLED;
}

static void stp_sco_stop(struct stp_sco *sco)
{
	if (sco->handle < 0)
		return;
	WRITE_ONCE(sco->handle, -1);
	regmap_update_bits(sco->infra, SCO_INFRA_MISC, SCO_INFRA_MASK,
			   sco->previous_mask);
	disable_irq(sco->irq);
}

static void stp_sco_start(struct stp_sco *sco, int handle)
{
	unsigned int mask;

	if (!sco->irq || sco->handle >= 0)
		return;
	if (regmap_read(sco->infra, SCO_INFRA_MISC, &mask))
		return;
	sco->previous_mask = mask & SCO_INFRA_MASK;
	sco->seen_data = false;
	spin_lock_bh(&sco->tx_lock);
	kfifo_reset(&sco->tx);
	WRITE_ONCE(sco->handle, handle);
	spin_unlock_bh(&sco->tx_lock);
	enable_irq(sco->irq);
	if (regmap_update_bits(sco->infra, SCO_INFRA_MISC, SCO_INFRA_MASK, 0))
		stp_sco_stop(sco);
	else
		bt_dev_info(sco->hdev, "Enabled MT6785 SCO SRAM transport");
}

static bool stp_sco_send(struct stp_sco *sco, struct sk_buff *skb)
{
	const struct hci_sco_hdr *header;
	bool routed = false;

	if (skb->len < HCI_SCO_HDR_SIZE)
		return false;
	header = hci_sco_hdr(skb);
	spin_lock_bh(&sco->tx_lock);
	if (hci_handle(le16_to_cpu(header->handle)) == READ_ONCE(sco->handle)) {
		if (kfifo_avail(&sco->tx) >= skb->len - HCI_SCO_HDR_SIZE)
			kfifo_in(&sco->tx, skb->data + HCI_SCO_HDR_SIZE,
				 skb->len - HCI_SCO_HDR_SIZE);
		routed = true;
	}
	spin_unlock_bh(&sco->tx_lock);
	return routed;
}

static void stp_sco_release(struct stp_sco *sco)
{
	if (sco->irq) {
		stp_sco_stop(sco);
		free_irq(sco->irq, sco);
		irq_dispose_mapping(sco->irq);
		sco->irq = 0;
	}
	if (sco->sram) {
		iounmap(sco->sram);
		sco->sram = NULL;
	}
	if (sco->regs) {
		iounmap(sco->regs);
		sco->regs = NULL;
	}
}

static int stp_sco_init(struct stp_sco *sco, struct hci_dev *hdev)
{
	struct irq_fwspec spec = {
		.param_count = 3,
		.param = { GIC_SPI, 320, IRQ_TYPE_LEVEL_LOW },
	};
	struct device_node *sysirq;
	int ret = -ENODEV;

	sco->handle = -1;
	sco->hdev = hdev;
	spin_lock_init(&sco->tx_lock);
	INIT_KFIFO(sco->tx);
	if (!of_machine_is_compatible("xiaomi,begonia"))
		return 0;
	sco->infra = syscon_regmap_lookup_by_compatible("mediatek,mt6785-infracfg");
	if (IS_ERR(sco->infra))
		return PTR_ERR(sco->infra);
	sysirq = of_find_compatible_node(NULL, NULL, "mediatek,mt6785-sysirq");
	if (!sysirq)
		return -ENODEV;
	spec.fwnode = of_fwnode_handle(sysirq);
	sco->irq = irq_create_fwspec_mapping(&spec);
	of_node_put(sysirq);
	if (!sco->irq)
		return -ENODEV;

	sco->regs = ioremap(0x18050000, 0x1000);
	sco->sram = ioremap(0x18080000, SCO_SRAM_SIZE);
	if (sco->regs && sco->sram) {
		ret = request_threaded_irq(sco->irq, NULL, stp_sco_interrupt,
					   IRQF_ONESHOT | IRQF_NO_AUTOEN,
					   "begonia-bt-sco", sco);
		if (!ret)
			return 0;
	}
	irq_dispose_mapping(sco->irq);
	sco->irq = 0;
	stp_sco_release(sco);
	return ret;
}
