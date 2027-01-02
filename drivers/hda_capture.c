/* HDA recording: one input stream into a cyclic buffer of 10 ms periods, read by the audio task through the
 * sound device of hda_stream.c. The position is the stream's LPIB register, as for playback. See hda_hw.h.
 * Every call comes from the audio task. */
#include "hda_hw.h"

static uint32_t sd_reg(unsigned reg) { return HDA_SD(hda.in_sd) + reg; }

void hda_capture_alloc(unsigned dma)
{
    hda.in_sd = 0;                                      /* input streams come first */
    hda.in_bdl = dma_alloc(HDA_PERIODS * sizeof(*hda.in_bdl), 128, dma, &hda.in_bdl_phys);
    hda.in_buf = dma_alloc(HDA_PERIODS * HDA_PERIOD_BYTES, 128, dma, &hda.in_buf_phys);
    if (!hda.in_bdl || !hda.in_buf) {
        kprintf("[hda] out of memory: no recording\n");
        hda.has_input = false;
        return;
    }
    for (unsigned i = 0; i < HDA_PERIODS; i++)
        hda.in_bdl[i] = (struct hda_bdl){ hda.in_buf_phys + (uint64_t)i * HDA_PERIOD_BYTES, HDA_PERIOD_BYTES, 1 };
}

int hda_capture_start(void)
{
    hda.dead &= (uint16_t)~(1u << hda.cad);
    if (!hda_stream_reset(hda.in_sd)) return -1;
    memset(hda.in_buf, 0, HDA_PERIODS * HDA_PERIOD_BYTES);
    hda_ring_reset(&hda.in_ring, HDA_PERIODS, HDA_PERIOD_BYTES);
    hda.in_ring.next = 0;                               /* the first period holds sound, unlike in playback */
    hda_w32(sd_reg(SD_CTL), SDCTL_TAG(HDA_IN_TAG));
    hda_w32(sd_reg(SD_CBL), HDA_PERIODS * HDA_PERIOD_BYTES);
    hda_w16(sd_reg(SD_LVI), HDA_PERIODS - 1);
    hda_w16(sd_reg(SD_FMT), HDA_FORMAT_48K_16_2);
    hda_w32(sd_reg(SD_BDPL), (uint32_t)hda.in_bdl_phys);
    hda_w32(sd_reg(SD_BDPU), (uint32_t)(hda.in_bdl_phys >> 32));
    hda_w8(sd_reg(SD_STS), SDSTS_ALL);

    if (hda_in_setup(&hda.codec, &hda.in, HDA_IN_TAG, hda_verb, &hda.cad)) return -1;
    hda_wait_awake();
    __sync_synchronize();
    hda_stream_irq(hda.in_sd, true);
    hda.in_read_us = platform_time_us();
    hda_w32(sd_reg(SD_CTL), SDCTL_TAG(HDA_IN_TAG) | SDCTL_RUN | SDCTL_IOCE);
    return 0;
}

void hda_capture_stop(void)
{
    hda_stream_irq(hda.in_sd, false);
    if (!hda_stream_reset(hda.in_sd)) kprintf("[hda] the input stream did not stop\n");
    hda_in_off(&hda.codec, &hda.in, hda_verb, &hda.cad);
}

int hda_capture_read(int16_t *period)
{
    uint64_t now = platform_time_us(), first;
    uint8_t status = hda_r8(sd_reg(SD_STS));
    if (status & (SDSTS_FIFOE | SDSTS_DESE)) {
        hda.in_errors++;
        hda_w8(sd_reg(SD_STS), status & (SDSTS_FIFOE | SDSTS_DESE));
    }
    hda_ring_advance(&hda.in_ring, hda_r32(sd_reg(SD_LPIB)), now - hda.in_read_us, &first);
    hda.in_read_us = now;
    unsigned slot;
    if (!hda_ring_take(&hda.in_ring, &slot)) return 0;
    __sync_synchronize();
    memcpy(period, hda.in_buf + slot * AUDIO_PERIOD_SAMPLES, HDA_PERIOD_BYTES);
    if (hda.in.mono)
        for (unsigned i = 0; i < AUDIO_PERIOD_SAMPLES; i += 2) period[i + 1] = period[i];
    return 1;
}
