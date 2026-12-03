// SPDX-License-Identifier: GPL-2.0
/*
 * ASoC machine driver for the Amazon Echo Dot 3rd gen (donut, MT8516).
 *
 * Laid out as Fire OS runs it [verified 2026-12-02, live AFE registers]:
 * - Speaker (hw:0,0): DL1 memif -> I05/I06 -> O03/O04 -> I2S1 out, muxed onto
 *   the I2S_8CH pads (AFE_I2S_CON1 bit 18) -> TAS2770 ASI1. The SoC provides
 *   BCK/LRCK; the amp needs no MCLK.
 * - Mics (hw:0,1): two TLV320ADC3101 (2 mics each) share one TDM data line
 *   into TDM_RX; AFE TDM_IN memif delivers 4 channels.
 * - Echo reference (hw:0,2): AWB memif records O05/O06 <- I05/I06, the same
 *   DL1 samples the speaker gets, sample-aligned and on the same APLL as the
 *   mics (Fire OS's "DL1_AWB_Record", captured continuously at 48 kHz).
 * Structure follows MediaTek's mt8516-vesper.c (AIoT BSP mtk-v5.10).
 *
 * DT:
 *   sound {
 *       compatible = "amzn,donut-sound";
 *       mediatek,platform = <&afe>;
 *       mediatek,speaker-codec = <&tas2770>;
 *       mediatek,mic-codecs = <&mic_adc0>, <&mic_adc1>;
 *   };
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <sound/soc.h>

SND_SOC_DAILINK_DEFS(speaker_fe,
	DAILINK_COMP_ARRAY(COMP_CPU("DL1")),
	DAILINK_COMP_ARRAY(COMP_DUMMY()),
	DAILINK_COMP_ARRAY(COMP_EMPTY()));

SND_SOC_DAILINK_DEFS(speaker_be,
	DAILINK_COMP_ARRAY(COMP_CPU("I2S")),
	DAILINK_COMP_ARRAY(COMP_CODEC(NULL, "tas2770 ASI1")),
	DAILINK_COMP_ARRAY(COMP_EMPTY()));

SND_SOC_DAILINK_DEFS(echo_ref_fe,
	DAILINK_COMP_ARRAY(COMP_CPU("AWB")),
	DAILINK_COMP_ARRAY(COMP_DUMMY()),
	DAILINK_COMP_ARRAY(COMP_EMPTY()));

/* Internal loopback: "DL Input" BE taps DL1's data (I05L/I06L) for AWB */
SND_SOC_DAILINK_DEFS(echo_ref_be,
	DAILINK_COMP_ARRAY(COMP_CPU("DL Input")),
	DAILINK_COMP_ARRAY(COMP_DUMMY()),
	DAILINK_COMP_ARRAY(COMP_EMPTY()));

SND_SOC_DAILINK_DEFS(mic_fe,
	DAILINK_COMP_ARRAY(COMP_CPU("TDM_IN")),
	DAILINK_COMP_ARRAY(COMP_DUMMY()),
	DAILINK_COMP_ARRAY(COMP_EMPTY()));

/*
 * Mic ADCs on TDM_RX (pins 101-103): two TLV320ADC3101 at i2c0 0x18/0x1a,
 * 4 slots x 32 bit at 16 kHz, SoC is clock master, ADC PLLs run from BCLK
 * (no MCLK on this board). ADC 0x18 sends slots 0-1, 0x1a slots 2-3, as
 * Fire OS runs them [docs/hardware.md].
 */
#define DONUT_MIC_ADCS		2
#define DONUT_MIC_SLOTS		4
#define DONUT_MIC_SLOT_WIDTH	32

SND_SOC_DAILINK_DEFS(mic_be,
	DAILINK_COMP_ARRAY(COMP_CPU("TDM_IN_IO")),
	DAILINK_COMP_ARRAY(COMP_CODEC(NULL, "tlv320adc3xxx-hifi"),
			   COMP_CODEC(NULL, "tlv320adc3xxx-hifi")),
	DAILINK_COMP_ARRAY(COMP_EMPTY()));

/* Both ADCs register the same controls: prefix them ("ADC1 ...", "ADC2 ...") */
static struct snd_soc_codec_conf donut_codec_conf[DONUT_MIC_ADCS] = {
	{ .name_prefix = "ADC1" },
	{ .name_prefix = "ADC2" },
};

/* I2S1 out: S16 in 32-bit slots (64 fs), matching the amp's 32-bit RX slots */
static int donut_speaker_init(struct snd_soc_pcm_runtime *rtd)
{
	return snd_soc_dai_set_bclk_ratio(snd_soc_rtd_to_cpu(rtd, 0), 64);
}

/*
 * Formats differ per side, so they are set here instead of with .dai_fmt:
 * AFE TDM_IN non-I2S framing (it has no DSP_A; LEFT_J leaves its I2S bit
 * clear, as Fire OS runs it) with a 1-BCK frame pulse
 * (mediatek,tdm-in-lrck-cycle = 1); ADCs in DSP mode, each on two slots.
 */
static int donut_mic_init(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec;
	unsigned int mask;
	int i, ret;

	ret = snd_soc_dai_set_fmt(cpu, snd_soc_daifmt_clock_provider_flipped(
			SND_SOC_DAIFMT_LEFT_J | SND_SOC_DAIFMT_NB_NF |
			SND_SOC_DAIFMT_CBC_CFC));
	if (ret)
		return ret;

	for_each_rtd_codec_dais(rtd, i, codec) {
		ret = snd_soc_dai_set_fmt(codec, SND_SOC_DAIFMT_DSP_B |
					  SND_SOC_DAIFMT_IB_NF |
					  SND_SOC_DAIFMT_CBC_CFC);
		if (ret)
			return ret;

		/*
		 * The codec driver reads tx_mask (slots it drives); the core
		 * sizes a capture stream's codec channels from rx_mask.
		 */
		mask = 0x3 << (2 * i);
		ret = snd_soc_dai_set_tdm_slot(codec, mask, mask, DONUT_MIC_SLOTS,
					       DONUT_MIC_SLOT_WIDTH);
		if (ret)
			return ret;
	}

	return 0;
}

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
	/* Front end: speaker loopback for echo cancellation (hw:0,2) */
	{
		.name = "Echo Ref",
		.stream_name = "Echo Ref Capture",
		.trigger = { SND_SOC_DPCM_TRIGGER_POST, SND_SOC_DPCM_TRIGGER_POST },
		.dynamic = 1,
		.capture_only = 1,
		SND_SOC_DAILINK_REG(echo_ref_fe),
	},
	/* Back end: I2S1 out on the I2S_8CH pads to the TAS2770; SoC is clock provider */
	{
		.name = "I2S-TAS2770",
		.no_pcm = 1,
		.playback_only = 1,
		.init = donut_speaker_init,
		.dai_fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
			   SND_SOC_DAIFMT_CBC_CFC,
		SND_SOC_DAILINK_REG(speaker_be),
	},
	/* Back end: TDM_RX in from the mic ADCs; SoC is clock provider */
	{
		.name = "TDMIN-ADC",
		.no_pcm = 1,
		.capture_only = 1,
		.init = donut_mic_init,
		SND_SOC_DAILINK_REG(mic_be),
	},
	/* Back end: DL1 loopback into AWB */
	{
		.name = "DL-Loopback",
		.no_pcm = 1,
		.capture_only = 1,
		SND_SOC_DAILINK_REG(echo_ref_be),
	},
};

/*
 * Board defaults for controls, applied once the card's controls exist.
 *
 * AFE routing: DL1 (I05/I06) to I2S1 out via O03/O04 and to AWB via O05/O06,
 * as Fire OS sets AFE_CONN1/2 while playing.
 *
 * TAS2770: powers up with ASI1 Sel = "I2C offset" (RX slot from TDM_CFG3),
 * which on this board plays an empty slot: silence with the stream running
 * [verified]. Select the left I2S channel.
 *
 * ADC3101s: mics are differential on IN2/IN3 (left IN2L-IN3L, right
 * IN2R-IN3R), PGA 12 dB, unmuted: Fire OS's page 1 regs 52/55 = 0x3f,
 * 59/60 = 0x18, page 0 reg 82 = 0x00 [docs/hardware.md].
 */
static const struct {
	const char *name;
	long val;		/* enum item or integer, applied to every channel */
} donut_ctl_defaults[] = {
	{ "O03 I05 Switch", 1 },
	{ "O04 I06 Switch", 1 },
	{ "I2S O03_O04 Switch", 1 },
	{ "O05 I05 Switch", 1 },
	{ "O06 I06 Switch", 1 },
	{ "ASI1 Sel", 1 },	/* "Left" */
	/* Fire OS's amp level; loudness is then set in software (LVA's volume) */
	{ "Speaker Playback Volume", 161 },
	{ "Amp Gain Volume", 16 },
	{ "ADC1 Left Input DIF_2L_3L Capture Switch", 1 },
	{ "ADC1 Right Input DIF_2R_3R Capture Switch", 1 },
	{ "ADC1 Left Input DIF_2L_3L Capture Volume", 1 },	/* 0 dB, not -6 */
	{ "ADC1 Right Input DIF_2R_3R Capture Volume", 1 },
	{ "ADC1 PGA Capture Volume", 24 },	/* 0.5 dB steps */
	{ "ADC1 PGA Capture Switch", 1 },
	{ "ADC2 Left Input DIF_2L_3L Capture Switch", 1 },
	{ "ADC2 Right Input DIF_2R_3R Capture Switch", 1 },
	{ "ADC2 Left Input DIF_2L_3L Capture Volume", 1 },	/* 0 dB, not -6 */
	{ "ADC2 Right Input DIF_2R_3R Capture Volume", 1 },
	{ "ADC2 PGA Capture Volume", 24 },
	{ "ADC2 PGA Capture Switch", 1 },
};

static void donut_set_ctl(struct snd_soc_card *card, const char *name, long v)
{
	struct snd_kcontrol *kc = snd_soc_card_get_kcontrol(card, name);
	struct snd_ctl_elem_info *info;
	struct snd_ctl_elem_value *val;
	unsigned int i;

	if (!kc) {
		dev_warn(card->dev, "control '%s' not found\n", name);
		return;
	}
	info = kzalloc(sizeof(*info), GFP_KERNEL);
	val = kzalloc(sizeof(*val), GFP_KERNEL);
	if (!info || !val)
		goto out;
	if (kc->info(kc, info) < 0)
		goto out;
	for (i = 0; i < info->count && i < ARRAY_SIZE(val->value.integer.value); i++) {
		if (info->type == SNDRV_CTL_ELEM_TYPE_ENUMERATED)
			val->value.enumerated.item[i] = v;
		else
			val->value.integer.value[i] = v;
	}
	if (kc->put(kc, val) < 0)
		dev_warn(card->dev, "cannot set '%s'\n", name);
out:
	kfree(val);
	kfree(info);
}

static void donut_fixup_controls(struct snd_soc_card *card)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(donut_ctl_defaults); i++)
		donut_set_ctl(card, donut_ctl_defaults[i].name,
			      donut_ctl_defaults[i].val);
}

static struct snd_soc_card donut_card = {
	.name = "donut",
	.owner = THIS_MODULE,
	/* after snd_soc_dapm_new_widgets(): DAPM mux controls exist here */
	.fixup_controls = donut_fixup_controls,
	.dai_link = donut_dai_links,
	.num_links = ARRAY_SIZE(donut_dai_links),
	.codec_conf = donut_codec_conf,
	.num_configs = ARRAY_SIZE(donut_codec_conf),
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

	for (i = 0; i < DONUT_MIC_ADCS; i++) {
		struct device_node *adc =
			of_parse_phandle(dev->of_node, "mediatek,mic-codecs", i);

		if (!adc) {
			while (i--)
				of_node_put(mic_be_codecs[i].of_node);
			of_node_put(speaker);
			of_node_put(platform);
			return dev_err_probe(dev, -EINVAL,
					     "mediatek,mic-codecs needs %d ADCs\n",
					     DONUT_MIC_ADCS);
		}
		mic_be_codecs[i].of_node = adc;
		donut_codec_conf[i].dlc.of_node = adc;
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
