# Upstream candidates

Fixes and drivers from FreeDonut bring-up that belong in mainline Linux. Kernel
submissions go to the mailing lists as patch series (`git format-patch` +
`git send-email`, recipients from `scripts/get_maintainer.pl`), not as GitHub
PRs. Before sending: rebase onto the current maintainer tree (clk-next /
asoc for-next), run `scripts/checkpatch.pl --strict`, replace the placeholder
`From: FreeDonut` line with a real author and add `Signed-off-by` (DCO).

Status: **ready** = small, self-contained, verified on hardware; **needs work**
= verified but not in submittable shape; **idea** = not yet done.

## Clock (drivers/clk/mediatek, list: linux-clk + linux-mediatek, maintainers via get_maintainer.pl)

| Patch | What | Evidence | Status |
|---|---|---|---|
| kernel/patches/0001 | `mtk_clk_simple_probe()` sizes `clk_hw_onecell_data` by clock count instead of highest ID; on mt8516 topckgen the binding goes to 176 but 175 clocks are registered, so `CLK_TOP_MSDC2_INFRA` is unreachable (`of_clk_hw_onecell_get: invalid index 176`). Affects any MediaTek desc with ID gaps. | Error gone, msdc2 SDIO up at SDR104 [verified 2026-12-01] | ready; check other SoCs for regressions (size only grows), add `Fixes:` for the commit that introduced simple-probe sizing |
| kernel/patches/0002 | mt8516 apmixedsys: armpll and mainpll lack `PLL_AO`; with no cpufreq/bus consumer, `clk_disable_unused` powers them down and the board freezes after "clk: Disabling unused clocks". mt8365 marks its armpll `PLL_AO`. | Boots without `clk_ignore_unused` [verified 2026-12-01] | ready; mention boards without cpufreq in the commit message |
| kernel/patches/0003 | mt8516 topckgen: top5 (CLK_AUDDIV at 0x44, `apll12_div*` gates) is a plain register but uses `mtk_clk_gate_ops_setclr`, so each enable/disable overwrites the whole register; `apll12_div4b` reported enabled while gated in hardware. clk-mt8167.c (same die) uses `mtk_clk_gate_ops_no_setclr`. | I2S bit clock runs, speaker plays [verified 2026-12-02] | ready; add `Fixes:` for the original mt8516 clock driver commit |

## Sound (sound/soc/mediatek, list: alsa-devel + linux-mediatek)

| Item | What | Status |
|---|---|---|
| MT8167/MT8516 AFE driver | kernel/sound/mt8167, from MediaTek's AIoT BSP (mtk-v5.10), ported to 7.3. Mainline has none (BayLibre's 2019 MT8516 series was not merged). | needs work: rewrite onto the common `mtk-base-afe`/`mtk-afe-fe-dai` framework like mt8365, drop debugfs/SPDIF-in extras, DT binding YAML, coordinate authorship with MediaTek/BayLibre |
| donut machine driver | kernel/sound/mt8167/mt8516-donut.c | needs work: depends on the AFE; consider audio-graph-card2 instead of a board driver |
| kernel/patches/0004 | tlv320adc3xxx: reset-gpios optional (binding already says so; driver used devm_gpiod_get and failed without it), software reset fallback | Two ADC3101 on one shared, hogged reset line probe [verified 2026-12-02] | ready |
| kernel/patches/0005 | tlv320adc3xxx: PLL from BCLK when no MCLK clock (devm_clk_get_optional, CLKGEN_MUX BCLK->PLL, reject provider mode without MCLK), 2.048 MHz/16 kHz divider entry; binding: clocks no longer required | Registers match Fire OS, 4 mics hear a test tone [verified 2026-12-02] | ready; needs a dt-bindings ack (split the YAML hunk into its own patch) |
| kernel/patches/0006 | tlv320adc3xxx: set_tdm_slot (CH_OFFSET_1 from first TX slot, DOUT Hi-Z, TDM BCLK for the PLL) | Two ADCs share one TDM line, offsets 0/64 [verified 2026-12-02] | ready; mention that the core sizes capture codec channels from rx_mask, so callers pass the mask in both |
| tlv320adc3xxx reg_defaults | Table has regs 54/55 (GPIO2/DOUT pin control) = 0x00; the chip reads 0x02/0x02 after soft reset [verified 2026-12-02] | idea: small fix, check against the datasheet first |
| TAS2770 ASI1 Sel default | Machine driver forces "Left"; arguably fine as-is (board policy), not a codec bug | not upstream material |

## Devicetree (arch/arm64/boot/dts/mediatek, list: devicetree + linux-mediatek)

| Item | What | Status |
|---|---|---|
| mt8516-amazon-donut.dts | Board DT: UART, eMMC, SDIO (MT7668), keys, LED ring, TSL2572, TAS2770, SCPSYS MM domain | needs work: dt-bindings for `amzn,donut*` compatibles (vendor prefix `amzn` exists), drop bring-up comments, `make dtbs_check` clean; audio nodes wait for the AFE |
| mt8516.dtsi power domains | SCPSYS controller (mt8167 compatible, same die) for the MM domain | idea: decide mt8516 vs mt8167 compatible upstream; needs SMI_MM clock in the mt8516 clock driver |

## LEDs (drivers/leds, list: linux-leds)

| Patch | What | Evidence | Status |
|---|---|---|---|
| kernel/patches/0007 | leds-is31fl32xx: `issi,22khz-pwm` is written in `parse_dt()`, then `init_regs()` software-resets the chip and the PWM falls back to 3 kHz, so the property never takes effect (audible capacitor whine on donut). Move the write after the reset, as Amazon's firmware does. | PWM whine reported by the user; fixed build has no warnings | ready once confirmed by ear; add `Fixes:` for the commit that added `issi,22khz-pwm` |

## USB (drivers/usb/musb, list: linux-usb)

| Item | What | Status |
|---|---|---|
| MUSB gadget + FunctionFS bulk OUT stall | mt8516 MUSB peripheral: with adbd (one FunctionFS read outstanding at a time, no read queued between messages) a bulk OUT transfer the host completed is occasionally never delivered; adbd waits in ffs_epfile_io forever. Same with CONFIG_MUSB_PIO_ONLY and with no ZLPs in play. f_ecm (requests always queued) moved 120k packets with 0 errors. Suspect: packet arriving while no request is queued (musb_g_rx / rxstate). | idea: reproduce with a minimal FunctionFS reader, trace musb_g_rx, check RXCSR at the stall (do not read regs via debugfs while clock-gated: it hung the SoC) |

## Out-of-tree tooling (not kernel)

- tinyalsa 2.0.0: `pcm_state()` calls `pcm_sync_ptr(pcm, 0)`. Where the kernel refuses the status/control mmap (arm/arm64), tinyalsa falls back to the SYNC_PTR ioctl, and flags 0 make the kernel take tinyalsa's stale cached `appl_ptr`. `pcm_generic_transfer()` calls `pcm_state()` before every read/write, so RW playback xruns at once and RW capture rewinds and re-reads old ring data faster than real time. Fix in tools/patches/tinyalsa-2.0.0-pcm-state-no-appl-push.patch (sync with `SNDRV_PCM_SYNC_PTR_APPL | SNDRV_PCM_SYNC_PTR_AVAIL_MIN`) [verified 2026-12-02]. Check tinyalsa master for an existing fix before reporting (GitHub issue/PR, not a mailing list).
