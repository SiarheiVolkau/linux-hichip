// SPDX-License-Identifier: GPL-2.0-only
/*
 * Generic fixed-capability playback-only ASoC DAC endpoint.
 *
 * This driver does not control the DAC.  It only advertises the playback
 * capabilities described by firmware to the ASoC core.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>

#include <sound/pcm.h>
#include <sound/soc.h>

struct simple_dac_format {
	const char *name;
	u64 mask;
};

static const struct simple_dac_format simple_dac_formats[] = {
	{ "S8",		SNDRV_PCM_FMTBIT_S8 },
	{ "U8",		SNDRV_PCM_FMTBIT_U8 },
	{ "S16_LE",	SNDRV_PCM_FMTBIT_S16_LE },
	{ "S16_BE", 	SNDRV_PCM_FMTBIT_S16_BE },
	{ "U16_LE", 	SNDRV_PCM_FMTBIT_U16_LE },
	{ "U16_BE", 	SNDRV_PCM_FMTBIT_U16_BE },
	{ "S24_LE", 	SNDRV_PCM_FMTBIT_S24_LE },
	{ "S24_BE", 	SNDRV_PCM_FMTBIT_S24_BE },
	{ "U24_LE", 	SNDRV_PCM_FMTBIT_U24_LE },
	{ "U24_BE", 	SNDRV_PCM_FMTBIT_U24_BE },
	{ "S24_3LE", 	SNDRV_PCM_FMTBIT_S24_3LE },
	{ "S24_3BE", 	SNDRV_PCM_FMTBIT_S24_3BE },
	{ "U24_3LE", 	SNDRV_PCM_FMTBIT_U24_3LE },
	{ "U24_3BE", 	SNDRV_PCM_FMTBIT_U24_3BE },
	{ "S32_LE", 	SNDRV_PCM_FMTBIT_S32_LE },
	{ "S32_BE", 	SNDRV_PCM_FMTBIT_S32_BE },
	{ "U32_LE", 	SNDRV_PCM_FMTBIT_U32_LE },
	{ "U32_BE", 	SNDRV_PCM_FMTBIT_U32_BE },
};

struct simple_dac {
	struct snd_soc_dai_driver dai;
};

static int simple_dac_parse_formats(struct device *dev, u64 *formats)
{
	int count, i, j, ret;
	bool found;
	const char *name;

	count = of_property_count_strings(dev->of_node, "formats");
	if (count <= 0) {
		dev_err(dev, "missing or empty 'formats' property\n");
		return count < 0 ? count : -EINVAL;
	}

	*formats = 0;
	for (i = 0; i < count; i++) {
		ret = of_property_read_string_index(dev->of_node, "formats",
						     i, &name);
		if (ret)
			return ret;

		found = false;
		for (j = 0; j < ARRAY_SIZE(simple_dac_formats); j++) {
			if (!strcmp(name, simple_dac_formats[j].name)) {
				*formats |= simple_dac_formats[j].mask;
				found = true;
				break;
			}
		}

		if (!found) {
			dev_err(dev, "unsupported PCM format '%s'\n", name);
			return -EINVAL;
		}
	}

	return 0;
}

static const struct snd_soc_component_driver simple_dac_component = {
	.name = "simple-dac",
};

static int simple_dac_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct simple_dac *dac;
	struct snd_soc_pcm_stream *playback;
	u32 val;
	int ret;

	dac = devm_kzalloc(dev, sizeof(*dac), GFP_KERNEL);
	if (!dac)
		return -ENOMEM;

	playback = &dac->dai.playback;
	playback->stream_name = "Playback";

	ret = device_property_read_u32(dev, "channels-min", &val);
	if (ret)
		return dev_err_probe(dev, ret, "missing 'channels-min'\n");
	playback->channels_min = val;

	ret = device_property_read_u32(dev, "channels-max", &val);
	if (ret)
		return dev_err_probe(dev, ret, "missing 'channels-max'\n");
	playback->channels_max = val;

	ret = device_property_read_u32(dev, "rate-min", &val);
	if (ret)
		return dev_err_probe(dev, ret, "missing 'rate-min'\n");
	playback->rate_min = val;

	ret = device_property_read_u32(dev, "rate-max", &val);
	if (ret)
		return dev_err_probe(dev, ret, "missing 'rate-max'\n");
	playback->rate_max = val;

	if (!playback->channels_min ||
	    playback->channels_min > playback->channels_max ||
	    playback->channels_max > 32) {
		dev_err(dev, "invalid channel range %u..%u\n",
			playback->channels_min, playback->channels_max);
		return -EINVAL;
	}

	if (!playback->rate_min || playback->rate_min > playback->rate_max) {
		dev_err(dev, "invalid sample-rate range %u..%u\n",
			playback->rate_min, playback->rate_max);
		return -EINVAL;
	}

	ret = simple_dac_parse_formats(dev, &playback->formats);
	if (ret)
		return ret;

	/* The endpoint accepts any rate in the declared inclusive range. */
	playback->rates = SNDRV_PCM_RATE_CONTINUOUS;

	dac->dai.name = "simple-dac-hifi";

	return devm_snd_soc_register_component(dev, &simple_dac_component,
					       &dac->dai, 1);
}

static const struct of_device_id simple_dac_of_match[] = {
	{ .compatible = "linux,simple-dac" },
	{ }
};
MODULE_DEVICE_TABLE(of, simple_dac_of_match);

static struct platform_driver simple_dac_driver = {
	.probe = simple_dac_probe,
	.driver = {
		.name = "simple-dac",
		.of_match_table = simple_dac_of_match,
	},
};
module_platform_driver(simple_dac_driver);

MODULE_DESCRIPTION("Generic fixed-capability ASoC DAC endpoint");
MODULE_AUTHOR("Siarhei Volkau <lis8215@gmail.com>");
MODULE_LICENSE("GPL");
