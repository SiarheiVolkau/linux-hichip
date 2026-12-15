// SPDX-License-Identifier: GPL-2.0
/*
 * HiChip HC16xx I2S playback driver
 *
 * The SND0 block has its own ring-buffer engine.  It is not a conventional
 * DMAengine device: the PCM buffer is programmed directly into SND_RING and
 * the software write pointer is updated through SND_WR.  SND_RD is the
 * hardware read pointer.
 *
 * This driver registers one ASoC component and one CPU DAI.  The component
 * implements the PCM side (including the hardware ring and period polling),
 * while the DAI implements the serial interface and clock configuration.
 *
 * Playback is stereo S16_LE.  The supported sample rates and serial-clock
 * divider values follow the vendor HC16xx I2S implementation.  System-
 * controller registers are deliberately not accessed here: clocks, reset
 * and pin mux are consumed through their frameworks.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/hrtimer.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/slab.h>

#include <sound/control.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#define DRV_NAME        "hc16xx-i2s"

/* SND0 register offsets */
#define SND_CTRL        0x04    /* bit 0/8 setup, bit 16 GO */
#define SND_IRQ_PERIOD  0x08    /* bit 0 enable, upper bits W1C status */
#define SND_IRQ_UNDER   0x0c    /* bit 0 enable, upper bits W1C status */
#define SND_RING        0x30    /* DMA address */
#define SND_RINGCFG     0x34    /* size in 16-byte units and format */
#define SND_WR          0x38    /* software write index, 16-byte units */
#define SND_RD          0x3a    /* hardware read index, 16-byte units */
#define SND_FMT         0x50    /* serial format */
#define SND_PERIOD      0x5c    /* period size in frames */
#define SND_FADE        0x90
#define SND_FADESTEP    0x91
#define SND_VOL         0x92
#define SND_FADESTEP2   0x98

#define HC16XX_DEFAULT_VOLUME   64
#define HC16XX_POLL_NS	   (4 * NSEC_PER_MSEC)
#define HC16XX_BUFFER_BYTES_MAX  (64 * 1024)
#define HC16XX_DMA_BITS	  29

/* Register-access clocks stay enabled while the DAI is open. */
#define HC16XX_REG_CLK_COUNT       3
#define HC16XX_STREAM_CLK_COUNT    3

/*
 * The audio clock provider owns the PLL and divider registers.  The last
 * three clocks are prepared at startup, but enabled only while the PCM stream
 * is running.  Divider values below reproduce the vendor's S16 stereo setup.
 */
enum hc16xx_clk_id {
	HC16XX_CLK_AUDIO,
	HC16XX_CLK_SPO,
	HC16XX_CLK_DDP_SPO,
	HC16XX_CLK_AUDIO_PLL,
	HC16XX_CLK_MCLK,
	HC16XX_CLK_BCLK,
	HC16XX_NUM_CLKS,
};

static const char * const hc16xx_clk_names[HC16XX_NUM_CLKS] = {
	[HC16XX_CLK_AUDIO]  = "audio",
	[HC16XX_CLK_SPO]    = "spo",
	[HC16XX_CLK_DDP_SPO] = "ddp-spo",
	[HC16XX_CLK_AUDIO_PLL] = "audio-pll",
	[HC16XX_CLK_MCLK]     = "mclk",
	[HC16XX_CLK_BCLK]     = "bclk",
};

struct hc16xx_i2s {
	struct device *dev;
	void __iomem *regs;

	struct clk_bulk_data clks[HC16XX_NUM_CLKS];
	struct reset_control *rst;
	struct pinctrl *pinctrl;
	struct pinctrl_state *pins_default;

	struct mutex lock;
	struct hrtimer poll_timer;
	struct snd_pcm_substream *substream;

	bool reg_clocks_enabled;
	bool stream_clocks_prepared;
	bool stream_clocks_enabled;
	bool running;
	unsigned int rate;
	unsigned int volume;

	unsigned int ring_bytes;
	unsigned int period_bytes;
	unsigned int last_pos;
	unsigned int elapsed;
};

static inline void __iomem *hc16xx_reg(struct hc16xx_i2s *i2s,
				       unsigned int reg)
{
	return i2s->regs + reg;
}

static void hc16xx_update_bits(struct hc16xx_i2s *i2s, unsigned int reg,
			       u32 mask, u32 value)
{
	u32 old, new;

	old = readl(hc16xx_reg(i2s, reg));
	new = (old & ~mask) | (value & mask);
	if (new != old)
		writel(new, hc16xx_reg(i2s, reg));
}

struct hc16xx_rate_config {
	unsigned int rate;
	unsigned long pll_rate;
	unsigned int mclk_div;
	unsigned int bclk_div;
};

/*
 * Values recovered from i2s_dai_hw_params().  The PLL output is u3;
 * MCLK_DIV is u3 / u2 and BCLK_DIV is u3 / (rate * 32) for S16 stereo.
 */
static const struct hc16xx_rate_config hc16xx_rate_configs[] = {
	{  5512, 135475200, 12, 768 },
	{  8000, 147456000, 36, 576 },
	{ 11025, 270950400, 21, 768 },
	{ 12000, 294912000, 32, 768 },
	{ 16000, 294912000, 24, 576 },
	{ 22050, 270950400, 16, 384 },
	{ 24000, 294912000, 16, 384 },
	{ 32000, 294912000, 24, 288 },
	{ 44100, 270950400, 16, 192 },
	{ 48000, 294912000, 16, 192 },
	{ 64000, 294912000, 24, 144 },
	{ 88200, 270950400,  8,  96 },
	{ 96000, 294912000,  8,  96 },
	{128000, 294912000,  6,  72 },
	{176400, 270950400,  8,  48 },
	{192000, 294912000,  8,  48 },
};

static const unsigned int hc16xx_rates[] = {
	5512, 8000, 11025, 12000, 16000, 22050, 24000, 32000,
	44100, 48000, 64000, 88200, 96000, 128000, 176400, 192000,
};

static const struct snd_pcm_hw_constraint_list hc16xx_rate_constraints = {
	.count = ARRAY_SIZE(hc16xx_rates),
	.list = hc16xx_rates,
};

static const struct hc16xx_rate_config *
hc16xx_find_rate_config(unsigned int rate)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(hc16xx_rate_configs); i++)
		if (hc16xx_rate_configs[i].rate == rate)
			return &hc16xx_rate_configs[i];

	return NULL;
}

static int hc16xx_enable_clocks(struct hc16xx_i2s *i2s)
{
	int ret;

	if (i2s->reg_clocks_enabled)
		return 0;

	ret = reset_control_assert(i2s->rst);
	if (ret)
		return ret;

	ret = clk_bulk_prepare_enable(HC16XX_REG_CLK_COUNT, i2s->clks);
	if (ret)
		return ret;

	usleep_range(1000, 2000);
	ret = reset_control_deassert(i2s->rst);
	if (ret)
		goto err_reg_clks;

	if (i2s->pins_default) {
		ret = pinctrl_select_state(i2s->pinctrl,
					   i2s->pins_default);
		if (ret)
			goto err_reset;
	}

	ret = clk_bulk_prepare(HC16XX_STREAM_CLK_COUNT,
			       &i2s->clks[HC16XX_CLK_AUDIO_PLL]);
	if (ret)
		goto err_reset;

	i2s->stream_clocks_prepared = true;
	i2s->reg_clocks_enabled = true;
	return 0;

err_reset:
	reset_control_assert(i2s->rst);
err_reg_clks:
	clk_bulk_disable_unprepare(HC16XX_REG_CLK_COUNT, i2s->clks);
	return ret;
}

static void hc16xx_disable_stream_clocks(struct hc16xx_i2s *i2s)
{
	if (!i2s->stream_clocks_enabled)
		return;

	clk_bulk_disable(HC16XX_STREAM_CLK_COUNT,
			 &i2s->clks[HC16XX_CLK_AUDIO_PLL]);
	i2s->stream_clocks_enabled = false;
}

static int hc16xx_enable_stream_clocks(struct hc16xx_i2s *i2s)
{
	int ret;

	if (i2s->stream_clocks_enabled)
		return 0;
	if (!i2s->stream_clocks_prepared)
		return -EIO;

	ret = clk_bulk_enable(HC16XX_STREAM_CLK_COUNT,
			      &i2s->clks[HC16XX_CLK_AUDIO_PLL]);
	if (!ret)
		i2s->stream_clocks_enabled = true;

	return ret;
}

static void hc16xx_disable_clocks(struct hc16xx_i2s *i2s)
{
	if (!i2s->reg_clocks_enabled)
		return;

	hc16xx_disable_stream_clocks(i2s);
	if (i2s->stream_clocks_prepared) {
		clk_bulk_unprepare(HC16XX_STREAM_CLK_COUNT,
				   &i2s->clks[HC16XX_CLK_AUDIO_PLL]);
		i2s->stream_clocks_prepared = false;
	}

	reset_control_assert(i2s->rst);
	clk_bulk_disable_unprepare(HC16XX_REG_CLK_COUNT, i2s->clks);
	i2s->reg_clocks_enabled = false;
	i2s->rate = 0;
}

static int hc16xx_set_clock_rates(struct hc16xx_i2s *i2s,
				  unsigned int rate)
{
	const struct hc16xx_rate_config *cfg;
	unsigned long pll_rate, mclk_rate, bclk_rate;
	int ret;

	cfg = hc16xx_find_rate_config(rate);
	if (!cfg)
		return -EINVAL;

	ret = clk_set_rate(i2s->clks[HC16XX_CLK_AUDIO_PLL].clk,
			   cfg->pll_rate);
	if (ret)
		return ret;

	pll_rate = clk_get_rate(i2s->clks[HC16XX_CLK_AUDIO_PLL].clk);
	if (pll_rate != cfg->pll_rate)
		goto err_rate;

	/* Request exact parent/divisor rates so CCF selects vendor divisors. */
	mclk_rate = pll_rate / cfg->mclk_div;
	bclk_rate = pll_rate / cfg->bclk_div;

	ret = clk_set_rate(i2s->clks[HC16XX_CLK_MCLK].clk, mclk_rate);
	if (ret)
		return ret;

	ret = clk_set_rate(i2s->clks[HC16XX_CLK_BCLK].clk, bclk_rate);
	if (ret)
		return ret;

	if (clk_get_rate(i2s->clks[HC16XX_CLK_MCLK].clk) != mclk_rate ||
	    clk_get_rate(i2s->clks[HC16XX_CLK_BCLK].clk) != bclk_rate)
		goto err_rate;

	dev_dbg(i2s->dev,
		"%u Hz: PLL %lu, MCLK %lu (/ %u), BCLK %lu (/ %u)\n",
		rate, pll_rate, mclk_rate, cfg->mclk_div,
		bclk_rate, cfg->bclk_div);
	return 0;

err_rate:
	dev_err(i2s->dev,
		"clock configuration mismatch for %u Hz (PLL %lu, MCLK %lu, BCLK %lu)\n",
		rate,
		clk_get_rate(i2s->clks[HC16XX_CLK_AUDIO_PLL].clk),
		clk_get_rate(i2s->clks[HC16XX_CLK_MCLK].clk),
		clk_get_rate(i2s->clks[HC16XX_CLK_BCLK].clk));
	return -EINVAL;
}

static int hc16xx_hw_init(struct hc16xx_i2s *i2s, unsigned int rate)
{
	int ret;

	if (!i2s->reg_clocks_enabled)
		return -EIO;

	ret = hc16xx_set_clock_rates(i2s, rate);
	if (ret)
		return ret;

	/* 16-bit, stereo, CPU clock provider, left-justified serial format. */
	hc16xx_update_bits(i2s, SND_FMT,
			   0x30 | BIT(10) | BIT(11) | BIT(29), 0);
	hc16xx_update_bits(i2s, SND_CTRL,
			   BIT(16) | BIT(0) | BIT(8), BIT(0) | BIT(8));
	hc16xx_update_bits(i2s, SND_FMT, GENMASK(1, 0), 1);

	/* Disable period/underrun IRQs without writing back W1C status bits. */
	writel(readl(hc16xx_reg(i2s, SND_IRQ_PERIOD)) &
	       ~(BIT(0) | GENMASK(31, 8)),
	       hc16xx_reg(i2s, SND_IRQ_PERIOD));
	writel(readl(hc16xx_reg(i2s, SND_IRQ_UNDER)) &
	       ~(BIT(0) | GENMASK(31, 8)),
	       hc16xx_reg(i2s, SND_IRQ_UNDER));

	/* No fade; keep the two hardware fade step registers deterministic. */
	writeb(readb(hc16xx_reg(i2s, SND_FADE)) & ~BIT(0),
	       hc16xx_reg(i2s, SND_FADE));
	writeb(10, hc16xx_reg(i2s, SND_FADESTEP));
	writeb(10, hc16xx_reg(i2s, SND_FADESTEP2));
	writeb(i2s->volume, hc16xx_reg(i2s, SND_VOL));

	i2s->rate = rate;
	dev_dbg(i2s->dev, "SND0 configured for %u Hz\n", rate);
	return 0;
}

/* Publish the end of the queued application data in 16-byte units. */
static void hc16xx_set_wr(struct hc16xx_i2s *i2s,
			  struct snd_pcm_runtime *runtime)
{
	snd_pcm_uframes_t queued;
	snd_pcm_uframes_t hw_ptr;
	unsigned int bytes, units;

	queued = snd_pcm_playback_hw_avail(runtime);
	if (queued >= runtime->buffer_size)
		queued = runtime->buffer_size - 4; /* one 16-byte unit */

	hw_ptr = READ_ONCE(runtime->status->hw_ptr);
	bytes = frames_to_bytes(runtime,
			(hw_ptr + queued) % runtime->buffer_size);
	units = i2s->ring_bytes / 16;
	writew((bytes / 16) % units, hc16xx_reg(i2s, SND_WR));
}

static enum hrtimer_restart hc16xx_poll(struct hrtimer *timer)
{
	struct hc16xx_i2s *i2s = container_of(timer, struct hc16xx_i2s,
					       poll_timer);
	struct snd_pcm_substream *substream = READ_ONCE(i2s->substream);
	struct snd_pcm_runtime *runtime;
	unsigned long flags;
	unsigned int pos, delta;
	bool elapsed = false;

	if (!READ_ONCE(i2s->running) || !substream)
		return HRTIMER_NORESTART;

	runtime = substream->runtime;
	snd_pcm_stream_lock_irqsave(substream, flags);
	if (i2s->running && i2s->reg_clocks_enabled) {
		pos = readw(hc16xx_reg(i2s, SND_RD));
		pos = (pos * 16) % i2s->ring_bytes;
		delta = (pos + i2s->ring_bytes - i2s->last_pos) %
			i2s->ring_bytes;
		i2s->last_pos = pos;
		i2s->elapsed += delta;
		if (i2s->elapsed >= i2s->period_bytes) {
			i2s->elapsed %= i2s->period_bytes;
			elapsed = true;
		}

		/* Preserve the original driver's stopped-reader detection. */
		if (!delta && !snd_pcm_playback_hw_avail(runtime))
			elapsed = true;

		hc16xx_set_wr(i2s, runtime);
	}
	snd_pcm_stream_unlock_irqrestore(substream, flags);

	if (elapsed)
		snd_pcm_period_elapsed(substream);

	if (!READ_ONCE(i2s->running))
		return HRTIMER_NORESTART;

	hrtimer_forward_now(timer, ns_to_ktime(HC16XX_POLL_NS));
	return HRTIMER_RESTART;
}

static const struct snd_pcm_hardware hc16xx_pcm_hardware = {
	.info = SNDRV_PCM_INFO_INTERLEAVED |
		SNDRV_PCM_INFO_MMAP |
		SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_KNOT,
	.rate_min = 5512,
	.rate_max = 192000,
	.channels_min = 2,
	.channels_max = 2,
	.buffer_bytes_max = HC16XX_BUFFER_BYTES_MAX,
	.period_bytes_min = 512,
	.period_bytes_max = 16 * 1024,
	.periods_min = 2,
	.periods_max = 64,
};

static int hc16xx_pcm_open(struct snd_soc_component *component,
			   struct snd_pcm_substream *substream)
{
	struct hc16xx_i2s *i2s = snd_soc_component_get_drvdata(component);
	struct snd_pcm_runtime *runtime = substream->runtime;
	int ret;

	if (substream->stream != SNDRV_PCM_STREAM_PLAYBACK)
		return -EINVAL;

	runtime->hw = hc16xx_pcm_hardware;
	ret = snd_pcm_hw_constraint_step(runtime, 0,
					 SNDRV_PCM_HW_PARAM_PERIOD_BYTES, 32);
	if (!ret)
		ret = snd_pcm_hw_constraint_step(runtime, 0,
					 SNDRV_PCM_HW_PARAM_BUFFER_BYTES, 32);
	if (!ret)
		ret = snd_pcm_hw_constraint_list(runtime, 0,
					 SNDRV_PCM_HW_PARAM_RATE,
					 &hc16xx_rate_constraints);
	if (!ret)
		ret = snd_pcm_hw_constraint_integer(runtime,
					 SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;

	return 0;
}

static int hc16xx_pcm_close(struct snd_soc_component *component,
			    struct snd_pcm_substream *substream)
{
	struct hc16xx_i2s *i2s = snd_soc_component_get_drvdata(component);

	WRITE_ONCE(i2s->running, false);
	hrtimer_cancel(&i2s->poll_timer);
	if (i2s->reg_clocks_enabled)
		hc16xx_update_bits(i2s, SND_CTRL, BIT(16), 0);
	hc16xx_disable_stream_clocks(i2s);
	return 0;
}

static int hc16xx_pcm_prepare(struct snd_soc_component *component,
			      struct snd_pcm_substream *substream)
{
	struct hc16xx_i2s *i2s = snd_soc_component_get_drvdata(component);
	struct snd_pcm_runtime *runtime = substream->runtime;
	dma_addr_t dma_addr = runtime->dma_addr;

	if (!i2s->reg_clocks_enabled || !i2s->rate)
		return -EIO;

	i2s->ring_bytes = snd_pcm_lib_buffer_bytes(substream);
	i2s->period_bytes = snd_pcm_lib_period_bytes(substream);
	if (!i2s->ring_bytes || !i2s->period_bytes ||
	    (i2s->ring_bytes & 31) || (i2s->period_bytes & 31) ||
	    i2s->ring_bytes > HC16XX_BUFFER_BYTES_MAX ||
	    i2s->ring_bytes / 16 > U16_MAX)
		return -EINVAL;

	/* The SND0 address field is 29-bit; the DMA mask enforces this. */
	if (upper_32_bits(dma_addr) ||
	    (dma_addr & ~DMA_BIT_MASK(HC16XX_DMA_BITS)))
		return -ERANGE;

	i2s->last_pos = 0;
	i2s->elapsed = 0;

	writel(lower_32_bits(dma_addr), hc16xx_reg(i2s, SND_RING));
	writel(BIT(27) | BIT(25) | BIT(24) | BIT(20) | BIT(16) |
	       (i2s->ring_bytes / 16), hc16xx_reg(i2s, SND_RINGCFG));
	writew(runtime->period_size, hc16xx_reg(i2s, SND_PERIOD));
	writew(0, hc16xx_reg(i2s, SND_WR));
	writeb(i2s->volume, hc16xx_reg(i2s, SND_VOL));

	return 0;
}

static int hc16xx_pcm_trigger(struct snd_soc_component *component,
			      struct snd_pcm_substream *substream, int cmd)
{
	struct hc16xx_i2s *i2s = snd_soc_component_get_drvdata(component);
	int ret;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		if (!i2s->reg_clocks_enabled || !i2s->rate || !i2s->ring_bytes)
			return -EIO;

		ret = hc16xx_enable_stream_clocks(i2s);
		if (ret)
			return ret;

		hc16xx_set_wr(i2s, substream->runtime);
		hc16xx_update_bits(i2s, SND_CTRL, BIT(16), BIT(16));
		WRITE_ONCE(i2s->running, true);
		i2s->substream = substream;
		hrtimer_start(&i2s->poll_timer,
			      ns_to_ktime(HC16XX_POLL_NS), HRTIMER_MODE_REL);
		return 0;

	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		WRITE_ONCE(i2s->running, false);
		i2s->substream = NULL;
		if (i2s->reg_clocks_enabled)
			hc16xx_update_bits(i2s, SND_CTRL, BIT(16), 0);
		hrtimer_try_to_cancel(&i2s->poll_timer);
		hc16xx_disable_stream_clocks(i2s);
		return 0;
	default:
		return -EINVAL;
	}
}

static int hc16xx_pcm_sync_stop(struct snd_soc_component *component,
				struct snd_pcm_substream *substream)
{
	struct hc16xx_i2s *i2s = snd_soc_component_get_drvdata(component);

	hrtimer_cancel(&i2s->poll_timer);
	return 0;
}

static snd_pcm_uframes_t
hc16xx_pcm_pointer(struct snd_soc_component *component,
		   struct snd_pcm_substream *substream)
{
	struct hc16xx_i2s *i2s = snd_soc_component_get_drvdata(component);
	unsigned int pos;

	if (!i2s->reg_clocks_enabled || !i2s->ring_bytes)
		return bytes_to_frames(substream->runtime, i2s->last_pos);

	pos = (readw(hc16xx_reg(i2s, SND_RD)) * 16) % i2s->ring_bytes;
	return bytes_to_frames(substream->runtime, pos);
}

static int hc16xx_pcm_ack(struct snd_soc_component *component,
			  struct snd_pcm_substream *substream)
{
	struct hc16xx_i2s *i2s = snd_soc_component_get_drvdata(component);

	if (READ_ONCE(i2s->running) && i2s->reg_clocks_enabled)
		hc16xx_set_wr(i2s, substream->runtime);
	return 0;
}

static int hc16xx_pcm_new(struct snd_soc_component *component,
			  struct snd_soc_pcm_runtime *rtd)
{
	struct hc16xx_i2s *i2s = snd_soc_component_get_drvdata(component);

	return snd_pcm_set_managed_buffer_all(rtd->pcm, SNDRV_DMA_TYPE_DEV,
					      i2s->dev,
					      HC16XX_BUFFER_BYTES_MAX,
					      HC16XX_BUFFER_BYTES_MAX);
}

/* Master Playback Volume is the SND0 hardware volume byte, not codec volume. */
static int hc16xx_volume_info(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = 255;
	return 0;
}

static int hc16xx_volume_get(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct hc16xx_i2s *i2s = snd_soc_component_get_drvdata(component);

	ucontrol->value.integer.value[0] = READ_ONCE(i2s->volume);
	return 0;
}

static int hc16xx_volume_put(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct hc16xx_i2s *i2s = snd_soc_component_get_drvdata(component);
	long value = ucontrol->value.integer.value[0];
	int changed;

	if (value < 0 || value > 255)
		return -EINVAL;

	mutex_lock(&i2s->lock);
	changed = i2s->volume != value;
	if (changed) {
		i2s->volume = value;
		if (i2s->reg_clocks_enabled)
			writeb(value, hc16xx_reg(i2s, SND_VOL));
	}
	mutex_unlock(&i2s->lock);

	return changed;
}

static const struct snd_kcontrol_new hc16xx_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Master Playback Volume",
		.info = hc16xx_volume_info,
		.get = hc16xx_volume_get,
		.put = hc16xx_volume_put,
	},
};

static const struct snd_soc_component_driver hc16xx_component = {
	.name         = DRV_NAME,
	.controls     = hc16xx_controls,
	.num_controls = ARRAY_SIZE(hc16xx_controls),
	.pcm_new      = hc16xx_pcm_new,
	.open         = hc16xx_pcm_open,
	.close        = hc16xx_pcm_close,
	.prepare      = hc16xx_pcm_prepare,
	.trigger      = hc16xx_pcm_trigger,
	.sync_stop    = hc16xx_pcm_sync_stop,
	.pointer      = hc16xx_pcm_pointer,
	.ack          = hc16xx_pcm_ack,
};

static int hc16xx_dai_startup(struct snd_pcm_substream *substream,
			      struct snd_soc_dai *dai)
{
	struct hc16xx_i2s *i2s = snd_soc_dai_get_drvdata(dai);
	int ret;

	mutex_lock(&i2s->lock);
	ret = hc16xx_enable_clocks(i2s);
	mutex_unlock(&i2s->lock);
	return ret;
}

static void hc16xx_dai_shutdown(struct snd_pcm_substream *substream,
				struct snd_soc_dai *dai)
{
	struct hc16xx_i2s *i2s = snd_soc_dai_get_drvdata(dai);

	hrtimer_cancel(&i2s->poll_timer);
	WRITE_ONCE(i2s->running, false);

	mutex_lock(&i2s->lock);
	if (i2s->reg_clocks_enabled) {
		hc16xx_update_bits(i2s, SND_CTRL, BIT(16), 0);
		hc16xx_disable_clocks(i2s);
	}
	mutex_unlock(&i2s->lock);
}

static int hc16xx_dai_hw_params(struct snd_pcm_substream *substream,
				struct snd_pcm_hw_params *params,
				struct snd_soc_dai *dai)
{
	struct hc16xx_i2s *i2s = snd_soc_dai_get_drvdata(dai);
	unsigned int rate = params_rate(params);
	int ret;

	if (params_format(params) != SNDRV_PCM_FORMAT_S16_LE ||
	    params_channels(params) != 2 ||
	    !hc16xx_find_rate_config(rate))
		return -EINVAL;

	mutex_lock(&i2s->lock);
	ret = hc16xx_hw_init(i2s, rate);
	mutex_unlock(&i2s->lock);
	return ret;
}

static int hc16xx_dai_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	if ((fmt & SND_SOC_DAIFMT_FORMAT_MASK) != SND_SOC_DAIFMT_LEFT_J)
		return -EINVAL;

	/* Codec is clock consumer: the HC16xx supplies BCLK and frame clock. */
	if ((fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_BP_FP)
		return -EINVAL;

	if ((fmt & SND_SOC_DAIFMT_INV_MASK) != SND_SOC_DAIFMT_NB_NF)
		return -EINVAL;

	return 0;
}

static const struct snd_soc_dai_ops hc16xx_dai_ops = {
	.startup	 = hc16xx_dai_startup,
	.shutdown	= hc16xx_dai_shutdown,
	.hw_params       = hc16xx_dai_hw_params,
	.set_fmt	 = hc16xx_dai_set_fmt,
};

static struct snd_soc_dai_driver hc16xx_dai = {
	.name = "hc16xx-i2s-dai",
	.playback = {
		.stream_name    = "Playback",
		.channels_min   = 2,
		.channels_max   = 2,
		.rates	  = SNDRV_PCM_RATE_KNOT,
		.rate_min       = 5512,
		.rate_max       = 192000,
		.formats	= SNDRV_PCM_FMTBIT_S16_LE,
	},
	.ops = &hc16xx_dai_ops,
};

static int hc16xx_i2s_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct hc16xx_i2s *i2s;
	int i, ret;

	i2s = devm_kzalloc(dev, sizeof(*i2s), GFP_KERNEL);
	if (!i2s)
		return -ENOMEM;

	i2s->dev = dev;
	i2s->volume = HC16XX_DEFAULT_VOLUME;
	mutex_init(&i2s->lock);
	hrtimer_setup(&i2s->poll_timer, hc16xx_poll,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);

	i2s->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(i2s->regs))
		return PTR_ERR(i2s->regs);

	for (i = 0; i < HC16XX_NUM_CLKS; i++)
		i2s->clks[i].id = hc16xx_clk_names[i];
	ret = devm_clk_bulk_get(dev, HC16XX_NUM_CLKS, i2s->clks);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get audio clocks\n");

	i2s->rst = devm_reset_control_get_exclusive(dev, NULL);
	if (IS_ERR(i2s->rst))
		return dev_err_probe(dev, PTR_ERR(i2s->rst),
				     "failed to get audio reset\n");

	i2s->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(i2s->pinctrl))
		return dev_err_probe(dev, PTR_ERR(i2s->pinctrl),
				     "failed to get pinctrl\n");
	i2s->pins_default = pinctrl_lookup_state(i2s->pinctrl,
						 PINCTRL_STATE_DEFAULT);
	if (IS_ERR(i2s->pins_default))
		return dev_err_probe(dev, PTR_ERR(i2s->pins_default),
				     "failed to lookup default pin state\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(HC16XX_DMA_BITS));
	if (ret)
		return dev_err_probe(dev, ret, "unsupported DMA mask\n");

	platform_set_drvdata(pdev, i2s);

	ret = devm_snd_soc_register_component(dev, &hc16xx_component,
					      &hc16xx_dai, 1);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to register ASoC component\n");

	dev_info(dev, "HC16xx I2S playback DAI registered\n");
	return 0;
}

static const struct of_device_id hc16xx_i2s_of_match[] = {
	{ .compatible = "hichip,hc16xx-i2s" },
	{ }
};
MODULE_DEVICE_TABLE(of, hc16xx_i2s_of_match);

static struct platform_driver hc16xx_i2s_driver = {
	.probe = hc16xx_i2s_probe,
	.driver = {
		.name = DRV_NAME,
		.of_match_table = hc16xx_i2s_of_match,
	},
};
module_platform_driver(hc16xx_i2s_driver);

MODULE_DESCRIPTION("HiChip HC16xx I2S playback ASoC CPU DAI and PCM driver");
MODULE_AUTHOR("Siarhei Volkau <lis8215@gmail.com>");
MODULE_LICENSE("GPL");
