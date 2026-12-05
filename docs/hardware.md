# Echo Dot 3rd gen (donut) hardware

Unit: D9N29T, PVT board (DVT tree is identical apart from model/compatible).
Tags: **[stock-dt]** read from Amazon's DTB, **[techo5]** from TECHO5's hardware-donut.md, **[mainline]** checked in v7.3.7 source, **[inferred]** not verified.

## SoC and power

| Item | Detail | Source |
|---|---|---|
| SoC | MT8516 (vendor DT calls it MT8167B, cores listed as A53; mainline mt8516.dtsi uses A35) | stock-dt, mainline |
| RAM | 512 MiB at 0x40000000; LK trims to 0x1F9C0000 (TEE carve-out at top) | stock-dt |
| PMIC | none; `pwrap` disabled in stock DT. Discrete regulators only | stock-dt |
| Vproc | RT5738 @ i2c1 0x57 (HVT used TPS62361 @ 0x60). No mainline driver (only rt5733/rt5739/rt5759) | stock-dt, mainline |
| Rails | fixed: mmc 3.3 V, mmc_io 1.8 V, core 1.15 V; Wi-Fi 3.3 V gated by GPIO24 (500 ms settle) | stock-dt |
| Power domains | SCPSYS (mt8167 power controller). LK leaves only DISP/MM on (PWR_STATUS 0x0000BE4C); CONN/MFG/ISP/VDEC off. Board DTS declares MM only; genpd powers it off (PWR_STATUS 0x0000BE44, DIS_PWR_CON 0xFF12 incl. SRAM) with eMMC/SDIO unaffected [verified 2026-12-01]. Stock MM consumers are display/HDMI/SMI larb0 only; the AFE has no power-domain or IOMMU link [stock-dt] | verified, stock-dt |

## Buses and devices

| Bus | Addr | Device | Mainline driver | Notes |
|---|---|---|---|---|
| i2c0 | 0x18 | TLV320ADC3101 (DT says aic3101) | tlv320adc3xxx | reset GPIO2, shared with 0x1a [stock-dt, techo5]. NACK at 400 kHz, ACK at 100 kHz on mainline (both 0x18/0x1a) [verified 2026-12-02]; i2c0 runs at 100 kHz. Stock 4.4 logs `AIC Write ... (no i2c device)` at probe but ACKs later from TWRP. Stock keeps APLL2 -> I2S1 MCLK (apll12_div1, 12.288 MHz) running at idle with AFE_I2S_CON1 = 0x41a0b. TDM_RX BCK/LRCK pins do not toggle when the AFE TDM input runs alone (SoC not master on those pins) [verified] |
| i2c0 | 0x1a | TLV320ADC3101 | tlv320adc3xxx | driver claims reset GPIO exclusively: needs NONEXCLUSIVE patch |
| i2c0 | 0x3f | IS31FL3236(A) LED driver (write-only) | leds-is31fl32xx (`issi,is31fl3236a`) | Working on mainline [verified 2026-12-01]: 36 sysfs LEDs `<color>:indicator-<n>`. Segment n = channels 3n+4..3n+6 (R,G,B), segment 11 = channels 1..3; segment 0 between Vol-down and Mute, clockwise. SDB GPIO4 is high = run (found output-high before the kernel; hogged). Stock init traced under TWRP: reset, 0x00=1, ctrl=1 x36, update, 0x4b=1 (22 kHz). Stock frame white = R 0x0e G 0x26 B 0x18 after IDME calibration scaling |
| i2c0 | 0x44 | OPT3001 ALS | opt3001 | board variant; absent on this unit (no ACK) [verified] |
| i2c0 | 0x39 | TSL2572 ALS | tsl2772 (`amstaos,tsl2572`) | Working on mainline as iio:device0 [verified 2026-12-01]; ID 0x3d. Heavily attenuated by the top cover: driver default (2.73 ms, 1x) reads 0 indoors. At 0.699 s / 120x: room light ch0 ~31 ch1 3, phone flashlight on top ch0 ~865 ch1 ~217. `in_illuminance0_input` stays 0 (default lux coefficients assume a bare sensor); use raw ch0 or calibrate via `in_illuminance0_target_input` + `calibrate`. Stock's custom lux coefficients are a vendor format mainline cannot take. No IRQ in stock DT |
| i2c1 | 0x57 | RT5738 Vproc (NSEL0/1 = 0xaa, 1.15 V at boot) | none | bus enabled, no client: never write |
| i2c2 | 0x44 | TAS2770 amp | tas2770 | Probes on mainline as 1-0044 (i2c2 enumerates as bus 1) [verified 2026-12-01]: page 0 reg 0x7d (REV/GPID) = 0x40, reg 0x02 = 0x0e (reset default). Reset GPIO10 high = run (stock drives it high). IRQZ GPIO9: LK leaves it output-low, stock has input + pull-down; board DTS pinctrl now matches stock (driver never requests the IRQ). hwmon temp reads ENODATA until a card brings the amp up [inferred] |
| msdc0 | - | eMMC 4 GB, 8-bit, HS200 1.8 V in stock | mtk-sd | |
| msdc2 | - | MT7668 SDIO (Wi-Fi + BT); enumerates on mainline as mmc1, SDR104, functions 037a:7608 + 037a:7668 [verified] | BT: btmtksdio (lists 0x7668). Wi-Fi: none | EINT GPIO71 (DAT1) |
| usb0 | - | musb, D-/D+ on TM4/TM5, GND TM1/TM3 | musb mediatek glue | no VBUS drive. TM5 lifts easily: on this unit D+ is now wired at the removed D+ ESD diode pad; enumerates HS [verified] |
| uart0 | 0x11005000 | console, GPIO62 RX / GPIO63 TX, 921600 | 8250_mtk | TM59 TX, TM60 RX, 1.8 V I/O [verified: 200/200 TX and 50/50 RX test lines at 115200 and 921600 via /dev/ttyMT0 in TWRP, TXS0108E to FT232H]. LK silences kernel UART output on stock (`printk.disable_uart=1`). Preloader/LK baud unconfirmed |

## GPIOs

| GPIO | Function | Polarity | Source |
|---|---|---|---|
| 2 | ADC3101 reset/enable (both) | stock flag 0 | stock-dt |
| 4 | IS31FL3236 SDB | high = run; output-high before the kernel [verified]. Stock flag 1 is not GPIO_ACTIVE_LOW semantics | stock-dt, verified |
| 7 | volume up (KEY_VOLUMEUP) | active-low | stock-dt |
| 9 | TAS2770 IRQZ (input, pull-down on stock; LK leaves output-low) | | stock-dt, verified |
| 10 | TAS2770 reset | high = run | stock-dt, verified |
| 12 | volume down | active-low | stock-dt |
| 24 | MT7668 PMU_EN / Wi-Fi 3.3 V | active-high | stock-dt |
| 41 | USB IDDIG | | stock-dt |
| 42 | action button (stock code 138) | active-low | stock-dt, techo5 |
| 107 | mic mute request: software can force mute on, only the button clears it | active-low | stock-dt, techo5 |
| 108 | mic mute state (SW_MUTE_DEVICE) | active-low | stock-dt, techo5 |

## Audio

Decoded from stock `audiodefault` pinmux against mt8516-pinfunc.h:

| Pins | Function | Peer |
|---|---|---|
| 25, 55, 56, 57 | I2S_8CH MCK, DO1, LRCK, BCK | TAS2770 [inferred from techo5 "amp on I2S"] |
| 101, 102, 103 | TDM_RX BCK, LRCK, DI | 2x ADC3101, 4 mics [techo5: TDM, S32 w/ 24 bits] |
| 36, 37, 38 | I2S0 BCK, LRCK, DI | unknown |
| 20 | I2S3 DO | unknown |

- Echo reference: AFE internal loopback DL1 -> AWB (`DL1_AWB_Record`) [techo5; verified 2026-12-02 on Fire OS and mainline]. Not a pin: AWB records O05/O06 <- I05/I06 (AFE_CONN2 bits 19/24), the same DL1 samples the speaker gets. Fire OS's `mixer` captures it continuously, S16 2 ch 48 kHz, period 768, alongside the mic TDM capture.
- Speaker as Fire OS runs it [verified 2026-12-02, live AFE registers during a volume beep injected via gpio-keys]: DL1 memif (S16 2 ch 48 kHz, period 768, opened per sound) -> I05/I06 -> O03/O04 (AFE_CONN1 bit 21, AFE_CONN2 bit 6) -> I2S1 out, routed onto the I2S_8CH pads by AFE_I2S_CON1 bit 18 (0x41a0b: I2S, 32-bit slots, 48 kHz, low-jitter clock). ADDA DL (internal codec, headphone jack) is enabled alongside. HDMI memif (PCM 0 "HMDI_PLayback") stays closed. techo5's "DL1 96 kHz, 48 kHz gives HF static" does not match this unit's live state.
- Headphone jack: SoC internal codec (ADDA) + ACCDET; rejects 96 kHz [techo5].
- Mainline 7.3.7 has no MT8516/MT8167 AFE, machine or internal-codec driver [mainline]. BayLibre posted an MT8516 AFE series in 2019; not merged. OpenDonut vendors MediaTek's AIoT BSP (mtk-v5.10) AFE in kernel/sound/mt8167 [verified working].
- Speaker path on mainline [verified 2026-12-02, heard: speech and a chord at 48 kHz S16 sound clean, no HF static as techo5 reported]: DL1 -> I2S1 out on the I2S_8CH pads, S16 in 32-bit slots (64 fs, AFE_I2S_CON1 = 0x41a0b as on Fire OS; set by the machine driver through the I2S BE's set_bclk_ratio). With 16-bit slots (32 fs) the TAS2770 (RX slot length 32 bits, its default) runs and its output still couples a clean tone into the mics at the normal level, but the speaker is silent: a mic pickup is not proof of sound. Remaining TAS2770 differences from Fire OS while playing: TDM_CFG0 0x07 vs 0x17 (bit 4), TDM_CFG2 RX_SCFG Left vs stereo downmix (0x12 vs 0x32), CLK_CFG 0x3c 0x0d vs 0x11 [verified, register dumps]. Pins 25/55/56/57, SoC clock provider; TAS2770 ASI1 in I2S, ASI1 Sel must not be the default "I2C offset" (Left on mainline). The earlier HDMI memif -> HDMIO TDM-out route (tdm-out-mode 1) also reaches the amp, but AWB cannot tap it.
- Echo reference on mainline [verified 2026-12-02]: hw:0,2 (AWB via the "DL Input" loopback BE), 48 kHz S16 stereo. A -20 dBFS tone on hw:0,0 reads back at exactly -20 dBFS, digital silence otherwise. Mic vs reference onset offset is constant within each stream (both memifs on APLL2); separately started captures differ by ~37 +- 2 ms of process start skew.
- LED ring: 12 RGB, clockwise, segment 0 between vol-down and mute [techo5].

## Storage (GPT, 16 entries, no recovery partition)

kb, dkb, lk_a, tee1, lk_b, tee2, expdb, misc (p8), persist (p9), boot_a/boot_b (p10/p11), swdl (p12, 32 MB), system_a/system_b (p13/p14), cache (p15, 32 MB), userdata (p16, 1.5 GB).
Preloader in mmcblk0boot0; IDME in mmcblk0boot1 (MACs, Wi-Fi/BT RF cal, mic/LED cal, serial). GPT attribute bits are all zero on this unit.

## I2C notes

- MediaTek I2C does not do zero-length (SMBus quick) probes: plain `i2cdetect` shows nothing. Use `i2cdetect -r` (read probes); the IS31FL3236 is write-only, so check it with a write (`i2ctransfer -y 0 w1@0x3f 0x25`) [verified].
- busybox `i2cset` parses the register argument as hex: `i2cset -y 0 0x3f 10 0` writes register 0x10, not 10. Always pass `0x..` [verified the hard way: decimal loops wrote PWM values into the IS31 LED control registers and disabled channels].

## Mic capture as Fire OS runs it [verified 2026-12-02, Fire OS root adb, live capture by /system/bin/mixer]

- Stream: TDM_Capture (PCM 1), 4 ch S32_LE at 16 kHz, period 256, buffer 2560. Fire OS captures continuously from boot (pid "mixer").
- SoC is TDM clock master on TDM_RX: BCK (pin 101) = apll12_div5b 2.048 MHz (4 x 32 x 16k), LRCK (102), DI (103) all toggle. apll12_div5 = 4.096 MHz (256 fs) but pin 100 (TDM_RX_MCK) stays GPIO: the ADCs get no MCLK.
- AFE: TDM_IN_CON1 = 0x2701 (enable, 32-bit word, 32-BCK slots, 4 ch per SDATA, I2S bit clear), CONN_TDMIN_CON = 0x8, memif HDMI_IN_2CH.
- ADCs (both TLV320ADC3101, identical except slot offset) page 0: 0x04=0x07 (CODEC_CLKIN=PLL, PLL_CLKIN=BCLK), 0x05=0x91 (PLL on, P=1 R=1), 0x06=0x28 (J=40), 0x12=0x8a (NADC 10 on), 0x13=0x84 (MADC 4 on), 0x14=0x80 (AOSR 128), 0x15=0x80, 0x16=0x04, 0x1a=0x01, 0x1b=0x71 (DSP, 32-bit, BCLK/WCLK in, DOUT tri-state), 0x1c=0x00 / 0x40 (data offset: 0x18 slots 0-1, 0x1a slots 2-3), 0x1d=0x02, 0x1e=0x01, 0x21=0x10, 0x26=0x02, 0x35=0x12, 0x36=0x02, 0x37=0x02, 0x3b=0x44, 0x3d=0x02, 0x51=0xc2 (both ADCs on), 0x58=0x7f, 0x60=0x7f; flags 0x24=0xcc when running. Page 1: 0x33=0x50 (MICBIAS), 0x34=0x36=0x37=0x39=0x3f, 0x3b=0x3c=0x18 (PGA 12 dB), 0x3e=0x03.
- Stock kernel log: `dai_set_pll mux=0x7 in=2048000 out=16000`; "AIC Write dev 0x2/0x3 ... no i2c device" refers to ADCs 3/4 of other variants, not these.

## Bluetooth (MT7668 SDIO function 2) [verified 2026-12-02, mainline]

- SDIO func 1 = 037a:7608 (Wi-Fi), func 2 = 037a:7668 (BT, btmtksdio). Firmware mediatek/mt7668pr2h.bin (linux-firmware, Redistributable).
- Controller: HCI 8 rev 0x1818, LMP 9 subver 0x0517, manufacturer 70 (MediaTek). RX works: 81 LE advertisers in 10 s at -47..-100 dBm.
- BD address from the controller looks unprogrammed; stock's comes from IDME [inferred].
