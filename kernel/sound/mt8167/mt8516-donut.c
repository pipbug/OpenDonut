// SPDX-License-Identifier: GPL-2.0
/*
 * ASoC machine driver for the Amazon Echo Dot 3rd gen (donut, MT8516).
 *
 * Playback: AFE HDMI memif (FE) -> HDMIO 8-channel I2S (BE, pins I2S_8CH) ->
 * TAS2770 ASI1. The SoC provides BCK/LRCK; the amp needs no MCLK.
 * Structure follows MediaTek's mt8516-vesper.c (AIoT BSP mtk-v5.10).
 *
 * DT:
 *   sound {
 *       compatible = "amzn,donut-sound";
 *       mediatek,platform = <&afe>;
 *       mediatek,speaker-codec = <&tas2770>;
 *   };
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <sound/soc.h>

SND_SOC_DAILINK_DEFS(speaker_fe,
	DAILINK_COMP_ARRAY(COMP_CPU("HDMI")),
	DAILINK_COMP_ARRAY(COMP_DUMMY()),
	DAILINK_COMP_ARRAY(COMP_EMPTY()));

SND_SOC_DAILINK_DEFS(speaker_be,
	DAILINK_COMP_ARRAY(COMP_CPU("HDMIO")),
	DAILINK_COMP_ARRAY(COMP_CODEC(NULL, "tas2770 ASI1")),
	DAILINK_COMP_ARRAY(COMP_EMPTY()));

SND_SOC_DAILINK_DEFS(mic_fe,
	DAILINK_COMP_ARRAY(COMP_CPU("TDM_IN")),
	DAILINK_COMP_ARRAY(COMP_DUMMY()),
	DAILINK_COMP_ARRAY(COMP_EMPTY()));

/*
 * Mic ADCs on TDM_RX (pins 101-103): two TLV320ADC3101 at i2c0 0x18/0x1a,
 * 4 slots x 32 bit at 16 kHz, SoC is clock master, ADC PLLs run from BCLK.
 * Dummy codec for now: the ADCs are configured from userspace (mic-init).
 */
SND_SOC_DAILINK_DEFS(mic_be,
	DAILINK_COMP_ARRAY(COMP_CPU("TDM_IN_IO")),
	DAILINK_COMP_ARRAY(COMP_DUMMY()),
	DAILINK_COMP_ARRAY(COMP_EMPTY()));

static struct snd_soc_dai_link donut_dai_links[] = {
	/* Front end: what userspace opens (hw:0,0) */
	{
		.name = "Speaker",
		.stream_name = "Speaker Playback",
		.trigger = { SND_SOC_DPCM_TRIGGER_POST, SND_SOC_DPCM_TRIGGER_POST },
		.dynamic = 1,
		.playback_only = 1,
		SND_SOC_DAILINK_REG(speaker_fe),
	},
	/* Front end: mics (hw:0,1) */
	{
		.name = "Mic",
		.stream_name = "Mic Capture",
		.trigger = { SND_SOC_DPCM_TRIGGER_POST, SND_SOC_DPCM_TRIGGER_POST },
		.dynamic = 1,
		.capture_only = 1,
		SND_SOC_DAILINK_REG(mic_fe),
	},
	/* Back end: HDMIO 8ch I2S out to the TAS2770; SoC is clock provider */
	{
		.name = "HDMIO-TAS2770",
		.no_pcm = 1,
		.playback_only = 1,
		.dai_fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
			   SND_SOC_DAIFMT_CBC_CFC,
		SND_SOC_DAILINK_REG(speaker_be),
	},
	/* Back end: TDM_RX in from the mic ADCs; SoC is clock provider */
	{
		.name = "TDMIN-ADC",
		.no_pcm = 1,
		.capture_only = 1,
		/*
		 * Non-I2S framing (the AFE has no DSP_A; LEFT_J leaves its I2S bit
		 * clear, as Fire OS runs it) with a 1-BCK frame pulse
		 * (mediatek,tdm-in-lrck-cycle = 1); ADCs in DSP mode.
		 */
		.dai_fmt = SND_SOC_DAIFMT_LEFT_J | SND_SOC_DAIFMT_NB_NF |
			   SND_SOC_DAIFMT_CBC_CFC,
		SND_SOC_DAILINK_REG(mic_be),
	},
};

/*
 * The TAS2770 powers up with ASI1 Sel = "I2C offset" (RX slot from TDM_CFG3),
 * which on this board plays an empty slot: silence with the stream running
 * [verified]. Select the left I2S channel.
 */
static void donut_fixup_controls(struct snd_soc_card *card)
{
	struct snd_kcontrol *kc = snd_soc_card_get_kcontrol(card, "ASI1 Sel");
	struct snd_ctl_elem_value *val;

	if (!kc) {
		dev_warn(card->dev, "ASI1 Sel control not found\n");
		return;
	}
	val = kzalloc(sizeof(*val), GFP_KERNEL);
	if (!val)
		return;
	val->value.enumerated.item[0] = 1;	/* "Left" */
	if (kc->put(kc, val) < 0)
		dev_warn(card->dev, "cannot set ASI1 Sel\n");
	kfree(val);
}

static struct snd_soc_card donut_card = {
	.name = "donut",
	.owner = THIS_MODULE,
	/* after snd_soc_dapm_new_widgets(): DAPM mux controls exist here */
	.fixup_controls = donut_fixup_controls,
	.dai_link = donut_dai_links,
	.num_links = ARRAY_SIZE(donut_dai_links),
};

static int donut_sound_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct snd_soc_card *card = &donut_card;
	struct device_node *platform, *speaker;
	struct snd_soc_dai_link *link;
	int i;

	platform = of_parse_phandle(dev->of_node, "mediatek,platform", 0);
	if (!platform)
		return dev_err_probe(dev, -EINVAL, "mediatek,platform missing\n");

	speaker = of_parse_phandle(dev->of_node, "mediatek,speaker-codec", 0);
	if (!speaker) {
		of_node_put(platform);
		return dev_err_probe(dev, -EINVAL, "mediatek,speaker-codec missing\n");
	}

	for_each_card_prelinks(card, i, link) {
		if (!link->platforms->name)
			link->platforms->of_node = platform;
	}
	speaker_be_codecs[0].of_node = speaker;

	card->dev = dev;
	return devm_snd_soc_register_card(dev, card);
}

static const struct of_device_id donut_sound_of_match[] = {
	{ .compatible = "amzn,donut-sound" },
	{ }
};
MODULE_DEVICE_TABLE(of, donut_sound_of_match);

static struct platform_driver donut_sound_driver = {
	.driver = {
		.name = "donut-sound",
		.of_match_table = donut_sound_of_match,
		.pm = &snd_soc_pm_ops,
	},
	.probe = donut_sound_probe,
};
module_platform_driver(donut_sound_driver);

MODULE_DESCRIPTION("Echo Dot 3rd gen (donut) ASoC machine driver");
MODULE_LICENSE("GPL");
