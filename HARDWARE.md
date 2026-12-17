# DeckLink Quad HDMI Recorder (bdbd:a14e) hardware notes

Derived from MMIO traces of the vendor driver (Desktop Video 16.6, card FW 0x012c,
FW date 09-04 17:14) and static analysis of its kernel blob. Only this card is
described. "Input N" below is the 1-based connector index; "bank" is 0-based.

## PCI

- One function, BAR0 = 1 MiB MMIO (64-bit, non-prefetchable). No other BARs.
- Single MSI vector (no MSI-X). Gen3 x8.
- All registers are 32-bit, little endian.

## Register banks

BAR0 holds four identical 8 KiB register banks, one per HDMI input:

    bank b base = b * 0x2000        (b = 0..3, input = b + 1)

Every register below is an offset inside a bank. Each bank is independent:
own IRQ status/mask, own DMA engine, own on-card memory region.

| off   | name            | notes |
|-------|-----------------|-------|
| 0x000 | DMA0_DESC_HI    | DMA channel n: DESC_HI at n*8, DESC_LO at n*8+4 |
| 0x004 | DMA0_DESC_LO    | |
| 0x008 | DMA1_DESC_HI    | channel 1 = video frames card->host |
| 0x00c | DMA1_DESC_LO    | |
| 0x018 | DMA3_DESC_HI    | channel 3 = audio ring card->host (runs forever) |
| 0x01c | DMA3_DESC_LO    | |
| 0x020 | DMA_CTRL        | bit (0x10<<n): channel n enable; bit (1<<n): start / busy (reads 1 while running) |
| 0x030 | DMA0_TABLE_SIZE | channel n at 0x30 + 4n: descriptor table size in bytes (headers included) |
| 0x034 | DMA1_TABLE_SIZE | |
| 0x03c | DMA3_TABLE_SIZE | |
| 0x040 | IRQ_STATUS      | read-to-clear |
| 0x044 | IRQ_MASK        | 1 = enabled |
| 0x048 | LINK            | bit 31: source drives an HDMI link (rises ~1 s before DETECT lock on plug-in, falls on unplug); bits 23..8: CRC error count |
| 0x050 | SERIAL          | persistent ID, e.g. cd2d5c70 + bank |
| 0x064 | AUDIO_CTRL      | audio input source/scale; vendor default 0x00004040 |
| 0x074 | NEXT_FRAME_ANC  | on-card byte address of per-frame trailer (= slot + video size) |
| 0x080 | ?               | vendor ORs 0x00c00000 at config time |
| 0x084 | INPUT_CTRL      | 0x10 = HDMI input source; capture enable ORs 0x06 |
| 0x08c | FW_DATE         | 0x09041714 = 09-04 17:14 |
| 0x090 | NEXT_FRAME      | on-card byte address the next frame is written to (sampled between frames) |
| 0x094 | INPUT_MODE      | bits 0..15 mode code, bits 16.. pixel format (0x1 = 8-bit YUV) |
| 0x098 | ?               | vendor ORs 0x08 at config; bit 28 forces HDMI link to TMDS |
| 0x09c | DETECT          | bit 25 = locked; detected mode fields, see below |
| 0x0a0 | AUDIO_WRPTR     | bits 31..16: audio ring write position in frames, 0..47999 |
| 0x0ac | TEMPERATURE     | |
| 0x0e4 | FW_VERSION      | low 16 bits (used when 0x224 & 0xff == 0xf0) |
| 0x1bc | METADATA        | colorspace / HDR infoframe window, indexed read via bits 16.. |
| 0x224 | FW_ID           | 0x0001d1f0; reads 0xffffffff if the card is gone |
| 0x228 | DETECT2         | low 5 bits: extra mode-detect field |
| 0x24c | AUDIO_DETECT    | vendor: bit 7 valid, bits 6..0 channels (loop-through cards only); always 0 here, even with audio present |
| 0x250 | EDID            | byte-wise EDID RAM access, see below |
| 0x268 | LINK_RATE       | bits 4..0: HDMI 2.1 FRL rate (0 = TMDS); other bits nonzero while a link is up |
| 0x2c8 | AUDIO_CHANNELS  | bits 6..0: audio channel count, vendor sets 16 |

## Interrupts

IRQ_STATUS bits observed:

| bit       | meaning |
|-----------|---------|
| 0x00000002 | DMA channel 1 (video) complete |
| 0x00000400 | end of frame: the last active line is in card memory |
| 0x00000800 | middle of the active picture, ~8.1 ms before 0x400 at 2160p60 |
| 0x00001000 | free-running 50 Hz tick (all banks, even with no signal) |
| 0x00020000 | precedes 0x2 by ~50 us on every video DMA |

IRQ_MASK: vendor writes 0xc67f300f at bring-up and 0xc67f3c0f while capturing
(adds end of frame/mid-frame). The MSI is shared by all four banks; the
handler reads IRQ_STATUS of all four banks.

## Signal detection (DETECT, +0x9c)

- bit 25: input locked. Without lock the low bits keep the last detected mode.
- bit 17: source is RGB 4:4:4 (clear: YCbCr). bit 16: 8 bits per component,
  bit 21: 12 bits (neither: 10 bits).
- `mode = v & 0x1ff`, `a = (v >> 10) & 3`, `b = (v >> 12) & 3`, `c = (v >> 14) & 3`,
  `d = DETECT2 & 0x1f` feed the vendor's hw-mode -> display-mode table.
- bit 5: progressive-frame related flag, bit 17: alternate rate flag.
- 2160p60 from a Mac: DETECT = 0x4a010450, DETECT2 = 0x10, programmed INPUT_MODE = 0x40e.

## Pixel formats (INPUT_MODE bits 16..23)

The card does no RGB <-> YCbCr conversion in either direction: the code only
selects the packing within the source's family (DETECT bit 17). A YCbCr
source captured with an RGB code still arrives as 2-byte 4:2:2; the vendor
API flags such frames as "no input". 0x98 bit 24 ("ConvertHDMIInputRGBToYUV"
in the vendor blob) has no visible effect on input.

| code | memory order | V4L2 | family |
|------|--------------|------|--------|
| 0x00 | v210 | (none upstream) | YCbCr |
| 0x01 | U Y V Y | UYVY | YCbCr |
| 0x03 | B G R A(0xff) | XBGR32 | RGB |
| 0x07 | A(0xff) R G B | XRGB32 | RGB |
| 0x16 | r210 (10-bit RGB) | (none) | RGB |

Verified on hardware: 0x01 (Mac, 2160p60), 0x03 and 0x07 (console, 1080p60 RGB).

## On-card frame memory

Card addresses are byte addresses. Each bank owns a region:

| bank | region base |
|------|-------------|
| 0    | 0x04000000  |
| 1    | 0x23000000  |
| 2    | 0x42000000  |
| 3    | 0x61000000 (by stride, unverified) |

The vendor carves slots of (video size + 5,760,000) bytes: at 2160p UYVY the
slot stride is 0x1550400 and NEXT_FRAME_ANC = slot + 0xFD2000.

Per frame: at IRQ 0x800 (mid-frame) write NEXT_FRAME (and NEXT_FRAME_ANC);
the card uses it for the frame that starts after the next 0x400. At IRQ 0x400
the frame in the slot programmed one mid-frame earlier is complete and may be
DMA'd. At 0x800 only its first half is there: the vendor DMAs the first half
at 0x800 and the second half at 0x400. Reading a whole slot at 0x800 returns
the top ~60% of the new frame and stale data below.

## DMA descriptors

Little-endian 16-byte entries `{ ctl, card_addr, host_hi, host_lo }` in a
table built of 4 KiB pages. The table need not be physically contiguous:

- Entry 0 of every page is a header: `ctl = 0x03000000` (bit 25 = link) with
  host address of the next table page. Last page header: `ctl = 0x01000000`,
  host address 0, or (ring mode) the first page's address.
- Data entry: `ctl = length | flags`. Flag 0x08000000 = card_addr valid
  (first data entry carries the on-card source address; following entries
  continue sequentially). Flag 0x04000000 = last data entry.
- DMAn_TABLE_SIZE = 16 * (data entries + page headers).

Start: write DESC_HI, DESC_LO, TABLE_SIZE, then DMA_CTRL |= (1 << n)
(keeping enable bits). Completion raises IRQ bit (1 << n) and clears the
busy bit.

Throughput observed: 8.3 MB half-frame in ~1.35 ms (about 6 GB/s).

## Audio

Card -> host ring on DMA channel 3, started once and left running: one
table page whose header (ctl 0x01000000, no link bit) points back to the
same page. Host ring = 3,072,000 bytes = 48000 frames of 16 ch x 32-bit
(1 s at 48 kHz); the card wraps at 48000 frames, so the ring size is fixed.
Each word holds one 24-bit two's complement sample in bits 23..0 with bits
31..24 zero (ALSA S32 = word << 8, S16 = word >> 8). HDMI left and right
land on ring channels 0 and 1; unused channels are zero (multichannel layout
untested). The ring runs on the card's
own 48 kHz clock whether or not a source is present, and carries zeros when
the source sends none, so silence alone says nothing about the capture path.
AUDIO_WRPTR >> 16 is the ring frame the card writes next. There is no audio
interrupt and no audio status register used by the vendor driver; positions
are sampled from other interrupts. Start: DMA_CTRL |= ENABLE(3), then
|= START(3). Stop: clear both.

No +5 V detect was found: unplugging a cable changes only LINK, LINK_RATE and
DETECT, and the vendor's plug-detect (0x1ac) is disabled for this model.

## EDID (+0x250)

Byte access to the 256-byte sink EDID RAM: set bit 31 to own the window, then
per byte

- read:  write `(v & 0x9f00ff00) | addr | 0xa0000000`, read back, data in bits 16..23
- write: `(v & 0xdf000000) | byte << 8 | addr | 0xc0000000`

Clear bit 31 when done. The vendor keeps bit 31 set for at least 100 ms
around writes, which makes sources re-read the EDID (hot-plug pulse).
Default EDID: "BMD HDMI", CTA extension with 8 ch LPCM 32/44.1/48 kHz 24-bit;
a copy is in bmd-default.edid.

## Vendor bring-up writes (per bank)

1. read 0x224, 0xe4 (FW), 0x50 (serial), 0xa4, 0x8c
2. 0x2c8 |= 0x10
3. 0x94 &= ..., 0x90 = region base (default 1080p slot)
4. 0x44 = 0xc67f300f
5. 0x20 |= 0x20, then |= 0x10 (enable DMA channels 1 and 0)

Config pushed by DesktopVideoHelper (needed before the vendor API accepts the
card; for our driver these are the relevant defaults):
0x84 = 0x10, 0x98 |= 0x08, 0x64 = 0x00004040, 0x80 |= 0x00c00000.
