// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2020, Linaro Limited

#include <dt-bindings/sound/qcom,q6afe.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pinctrl/consumer.h>
#include <sound/cs35l41.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <linux/soundwire/sdw.h>
#include <sound/jack.h>
#include <linux/input-event-codes.h>
#include "qdsp6/q6afe.h"
#include "../codecs/rt5514.h"
#include "common.h"
#include "usb_offload_utils.h"
#include "sdw.h"

#define MI2S_BCLK_RATE		1536000

/*
 * TDM back ends (Google Pixel 5, as its downstream kona.c): 8 slots of
 * 32 bits at 48 kHz on each interface. Codec i of a link uses slot i.
 */
#define TDM_SLOTS		8
#define TDM_SLOT_WIDTH		32
#define TDM_BCLK_RATE		(48000 * TDM_SLOTS * TDM_SLOT_WIDTH)
#define TDM_INTERFACES		5
#define RT5514_SYSCLK_RATE	(48000 * 512)

static const unsigned int sm8250_tdm_slot_offset[TDM_SLOTS] = {
	0, 4, 8, 12, 16, 20, 24, 28,
};

static bool sm8250_is_tdm(unsigned int id)
{
	return id >= PRIMARY_TDM_RX_0 && id <= QUINARY_TDM_TX_7;
}

/* 16 port ids (8 RX, 8 TX) per interface, primary first */
static unsigned int sm8250_tdm_interface(unsigned int id)
{
	return (id - PRIMARY_TDM_RX_0) / 16;
}

struct sm8250_snd_data {
	bool stream_prepared[AFE_PORT_MAX];
	struct snd_soc_card *card;
	struct snd_soc_jack jack;
	struct snd_soc_jack usb_offload_jack;
	bool usb_offload_jack_setup;
	struct snd_soc_jack dp_jack;
	bool jack_setup;
	unsigned int tdm_clk_count[TDM_INTERFACES];
	unsigned int tdm_users;
	struct pinctrl *pinctrl;
	struct pinctrl_state *pins_default;
	struct pinctrl_state *pins_sleep;
};

/*
 * TDM pins (Pixel 5): "default" while any TDM bit clock runs, "sleep"
 * otherwise, as downstream kona.c does. Switching states writes the pin
 * registers on every stream; the speaker TDM pins are LPASS LPI pins,
 * which an ADSP restart resets, so this also restores them.
 */
static void sm8250_tdm_pins(struct sm8250_snd_data *data, bool active)
{
	struct pinctrl_state *st = active ? data->pins_default : data->pins_sleep;
	int ret;

	if (!data->pins_sleep)
		return;
	ret = pinctrl_select_state(data->pinctrl, st);
	if (ret)
		dev_err(data->card->dev, "TDM pins %s: %d\n",
			active ? "default" : "sleep", ret);
}

static int sm8250_snd_init(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	switch (cpu_dai->id) {
	case DISPLAY_PORT_RX:
		return qcom_snd_dp_jack_setup(rtd, &data->dp_jack, 0);
	case USB_RX:
		return qcom_snd_usb_offload_jack_setup(rtd, &data->usb_offload_jack,
						       &data->usb_offload_jack_setup);
	default:
		return qcom_snd_wcd_jack_setup(rtd, &data->jack, &data->jack_setup);
	}
}

static void sm8250_snd_exit(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	if (cpu_dai->id == USB_RX)
		qcom_snd_usb_offload_jack_remove(rtd,
						 &data->usb_offload_jack_setup);

}

static int sm8250_be_hw_params_fixup(struct snd_soc_pcm_runtime *rtd,
				     struct snd_pcm_hw_params *params)
{
	struct snd_interval *rate = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_mask *fmt = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	rate->min = rate->max = 48000;
	channels->min = channels->max = 2;

	/*
	 * TDM: full 32-bit slots to and from the amplifiers, S16_LE from
	 * the microphone codec (downstream mixer paths).
	 */
	if (sm8250_is_tdm(cpu_dai->id)) {
		snd_mask_none(fmt);
		snd_mask_set_format(fmt, cpu_dai->id == PRIMARY_TDM_TX_0 ?
				    SNDRV_PCM_FORMAT_S16_LE :
				    SNDRV_PCM_FORMAT_S32_LE);
		return 0;
	}

	snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);

	return 0;
}

static int sm8250_snd_startup(struct snd_pcm_substream *substream)
{
	unsigned int fmt = SND_SOC_DAIFMT_BP_FP;
	unsigned int codec_dai_fmt = SND_SOC_DAIFMT_BC_FC;
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	if (sm8250_is_tdm(cpu_dai->id)) {
		unsigned int iface = sm8250_tdm_interface(cpu_dai->id);
		int ret;

		/* RX and TX of an interface share one bit clock */
		if (data->tdm_clk_count[iface]++)
			return 0;

		if (!data->tdm_users++)
			sm8250_tdm_pins(data, true);
		ret = snd_soc_dai_set_sysclk(cpu_dai,
				Q6AFE_LPASS_CLK_ID_PRI_TDM_IBIT + 2 * iface,
				TDM_BCLK_RATE, SND_SOC_CLOCK_OUT);
		if (ret) {
			data->tdm_clk_count[iface]--;
			if (!--data->tdm_users)
				sm8250_tdm_pins(data, false);
		}
		return ret;
	}

	switch (cpu_dai->id) {
	case PRIMARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case SECONDARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case TERTIARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_TER_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case QUINARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_QUI_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case SENARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_SEN_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case LPI_MI2S_RX_0:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_INT0_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case LPI_MI2S_TX_3:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_INT3_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_CAPTURE);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	default:
		break;
	}

	return qcom_snd_sdw_startup(substream);
}

static void sm8250_snd_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	if (sm8250_is_tdm(cpu_dai->id)) {
		unsigned int iface = sm8250_tdm_interface(cpu_dai->id);

		if (data->tdm_clk_count[iface] && !--data->tdm_clk_count[iface]) {
			snd_soc_dai_set_sysclk(cpu_dai,
				Q6AFE_LPASS_CLK_ID_PRI_TDM_IBIT + 2 * iface,
				0, SND_SOC_CLOCK_OUT);
			if (data->tdm_users && !--data->tdm_users)
				sm8250_tdm_pins(data, false);
		}
		return;
	}

	qcom_snd_sdw_shutdown(substream);
}

static int sm8250_tdm_codec_setup(struct snd_soc_dai *codec_dai,
				  int stream, unsigned int index)
{
	unsigned int slot = index;
	int ret;

	ret = snd_soc_dai_set_fmt(codec_dai, SND_SOC_DAIFMT_CBC_CFC |
				  SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_DSP_A);
	if (ret && ret != -ENOTSUPP)
		return ret;

	if (strstr(codec_dai->name, "cs35l41")) {
		/* SCLK is the amp PLL reference; one slot per amp */
		ret = snd_soc_dai_set_sysclk(codec_dai, CS35L41_CLKID_SCLK,
					     TDM_BCLK_RATE, SND_SOC_CLOCK_IN);
		if (ret)
			return ret;
		ret = snd_soc_component_set_sysclk(codec_dai->component,
						   CS35L41_CLKID_SCLK, 0,
						   TDM_BCLK_RATE,
						   SND_SOC_CLOCK_IN);
		if (ret)
			return ret;
		/* playback: amp i plays slot i; capture: sends in slot i */
		if (stream == SNDRV_PCM_STREAM_PLAYBACK)
			return snd_soc_dai_set_channel_map(codec_dai, 0, NULL,
							   1, &slot);
		return snd_soc_dai_set_channel_map(codec_dai, 1, &slot,
						   0, NULL);
	}

	if (strstr(codec_dai->name, "rt5514")) {
		/* system clock from BCLK through PLL1 */
		ret = snd_soc_dai_set_pll(codec_dai, 0, RT5514_PLL1_S_BCLK,
					  TDM_BCLK_RATE, RT5514_SYSCLK_RATE);
		if (ret)
			return ret;
		ret = snd_soc_dai_set_sysclk(codec_dai, RT5514_SCLK_S_PLL1,
					     RT5514_SYSCLK_RATE,
					     SND_SOC_CLOCK_IN);
		if (ret)
			return ret;
		/* as downstream: one TX slot mask bit, 8 x 32 */
		return snd_soc_dai_set_tdm_slot(codec_dai, 1, 0, TDM_SLOTS,
						TDM_SLOT_WIDTH);
	}

	return 0;
}

static int sm8250_snd_hw_params(struct snd_pcm_substream *substream,
				struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	unsigned int channels = params_channels(params);
	unsigned int mask = GENMASK(channels - 1, 0);
	struct snd_soc_dai *codec_dai;
	int ret, i;

	if (!sm8250_is_tdm(cpu_dai->id))
		return 0;

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		ret = snd_soc_dai_set_tdm_slot(cpu_dai, 0, mask, TDM_SLOTS,
					       TDM_SLOT_WIDTH);
		if (ret)
			return ret;
		ret = snd_soc_dai_set_channel_map(cpu_dai, 0, NULL, channels,
						  sm8250_tdm_slot_offset);
	} else {
		ret = snd_soc_dai_set_tdm_slot(cpu_dai, mask, 0, TDM_SLOTS,
					       TDM_SLOT_WIDTH);
		if (ret)
			return ret;
		ret = snd_soc_dai_set_channel_map(cpu_dai, channels,
						  sm8250_tdm_slot_offset,
						  0, NULL);
	}
	if (ret)
		return ret;

	for_each_rtd_codec_dais(rtd, i, codec_dai) {
		ret = sm8250_tdm_codec_setup(codec_dai, substream->stream, i);
		if (ret) {
			dev_err(rtd->dev, "%s: TDM setup failed: %d\n",
				codec_dai->name, ret);
			return ret;
		}
	}

	return 0;
}

static int sm8250_snd_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	return qcom_snd_sdw_prepare(substream, &data->stream_prepared[cpu_dai->id]);
}

static int sm8250_snd_hw_free(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	return qcom_snd_sdw_hw_free(substream, &data->stream_prepared[cpu_dai->id]);
}

static const struct snd_soc_ops sm8250_be_ops = {
	.startup = sm8250_snd_startup,
	.hw_params = sm8250_snd_hw_params,
	.shutdown = sm8250_snd_shutdown,
	.hw_free = sm8250_snd_hw_free,
	.prepare = sm8250_snd_prepare,
};

static void sm8250_add_be_ops(struct snd_soc_card *card)
{
	struct snd_soc_dai_link *link;
	int i;

	for_each_card_prelinks(card, i, link) {
		if (link->no_pcm == 1) {
			link->init = sm8250_snd_init;
			link->exit = sm8250_snd_exit;
			link->be_hw_params_fixup = sm8250_be_hw_params_fixup;
			link->ops = &sm8250_be_ops;
		}
	}
}

static int sm8250_platform_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card;
	struct sm8250_snd_data *data;
	struct device *dev = &pdev->dev;
	int ret;

	card = devm_kzalloc(dev, sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;

	card->owner = THIS_MODULE;
	/* Allocate the private data */
	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	card->dev = dev;
	dev_set_drvdata(dev, card);
	snd_soc_card_set_drvdata(card, data);
	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;

	card->driver_name = of_device_get_match_data(dev);
	sm8250_add_be_ops(card);
	data->card = card;

	/* Optional "sleep" pin state: TDM pins idle until a stream starts */
	data->pinctrl = devm_pinctrl_get(dev);
	if (!IS_ERR(data->pinctrl)) {
		data->pins_default = pinctrl_lookup_state(data->pinctrl,
							  PINCTRL_STATE_DEFAULT);
		data->pins_sleep = pinctrl_lookup_state(data->pinctrl,
							PINCTRL_STATE_SLEEP);
		if (IS_ERR(data->pins_default) || IS_ERR(data->pins_sleep))
			data->pins_sleep = NULL;
	}

	ret = devm_snd_soc_register_card(dev, card);
	if (!ret)
		sm8250_tdm_pins(data, false);
	return ret;
}

static const struct of_device_id snd_sm8250_dt_match[] = {
	{ .compatible = "fairphone,fp4-sndcard", .data = "sm7225" },
	{ .compatible = "google,redfin-sndcard", .data = "sm7250" },
	{ .compatible = "fairphone,fp5-sndcard", .data = "qcm6490" },
	{ .compatible = "motorola,dubai-sndcard", .data = "sm7325" },
	{ .compatible = "qcom,qrb2210-sndcard", .data = "qcm2290" },
	{ .compatible = "qcom,qrb4210-rb2-sndcard", .data = "sm4250" },
	{ .compatible = "qcom,qrb5165-rb5-sndcard", .data = "sm8250" },
	{ .compatible = "qcom,sdm660-sndcard", .data = "sdm660" },
	{ .compatible = "qcom,sm8250-sndcard", .data = "sm8250" },
	{}
};

MODULE_DEVICE_TABLE(of, snd_sm8250_dt_match);

static struct platform_driver snd_sm8250_driver = {
	.probe  = sm8250_platform_probe,
	.driver = {
		.name = "snd-sm8250",
		.of_match_table = snd_sm8250_dt_match,
	},
};
module_platform_driver(snd_sm8250_driver);
MODULE_AUTHOR("Srinivas Kandagatla <srinivas.kandagatla@linaro.org");
MODULE_DESCRIPTION("SM8250 ASoC Machine Driver");
MODULE_LICENSE("GPL");
