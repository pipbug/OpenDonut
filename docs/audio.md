# Audio

Kernel audio path, the microphone front end (donut-aec) and the speaker chain.
Register-level hardware facts are in [hardware.md](hardware.md).
Tags: **[verified]** on hardware, **[inferred]** not verified.

## Kernel

Mainline has no MT8516/MT8167 AFE. OpenDonut vendors MediaTek's AIoT BSP
(mtk-v5.10) AFE in `kernel/sound/mt8167/`, ported to 7.3, plus a machine driver
(`mt8516-donut.c`, card "donut").

| PCM | Route | Format |
|---|---|---|
| hw:0,0 | FE DL1 -> O03/O04 -> I2S1 out (muxed onto the I2S_8CH pads) -> TAS2770 ASI1 | S16 in 32-bit slots, 48 kHz |
| hw:0,1 | TDM_RX <- 2x TLV320ADC3101 | 4 x S32, 16 kHz, SoC clock master (BCK 2.048 MHz) |
| hw:0,2 | AWB <- DL1 loopback ("DL Input" BE): bit-exact copy of the speaker feed | S16 stereo, 48 kHz |

This is the route Fire OS uses. The speaker sits on DL1 rather than the HDMI memif,
so that AWB can tap it [verified].

Needed for it:
- `kernel/patches/0003`: the mt8516 audio-divider gates (`apll12_div*`) used set/clr gate ops on a plain register.
- `kernel/patches/0004..0006`: tlv320adc3xxx with an optional reset GPIO (both ADCs share one hogged line), the PLL running from BCLK when there is no MCLK, and TDM slot support. The kernel configures both ADCs exactly as Fire OS does: all page 0/1 registers that matter read back identical [verified].
- The machine driver sets TAS2770 ASI1 Sel = Left. The amp's default "I2C offset" plays an empty slot. The speaker only takes the left channel.
- The amp needs 32-bit slots (64 fs). With 16-bit slots the TAS2770 runs and still couples a tone into the mics, but the speaker is silent [verified].
- Mixer defaults: ADC inputs DIF_2L_3L / DIF_2R_3R at 0 dB, PGA 12 dB. TAS2770 "Speaker Playback Volume" 161 and "Amp Gain Volume" 16, Fire OS's levels. Mixer state persists on /data.

Mic and loopback captures share APLL2, so their offset is fixed for each stream start, with no drift [verified].

Quick tests (tinyalsa, patched, see below):

```sh
tinyplay /usr/share/tone-1k.wav -D 0 -d 0
tinycap /tmp/m.wav -D 0 -d 1 -c 4 -r 16000 -b 32
tinycap /tmp/r.wav -D 0 -d 2 -c 2 -r 48000 -b 16
```

tinyalsa 2.0.0 is patched (`tools/patches/tinyalsa-2.0.0-pcm-state-no-appl-push.patch`). Without the patch, `pcm_state()` pushes a stale `appl_ptr` through the SYNC_PTR fallback, because arm64 has no status/control mmap. RW playback then xruns at once, and RW capture returns old ring data faster than real time.

Known quirk: TAS2770 INT_LTCH0 bit 2 (TDM clock error) latches on every stream stop. It is harmless. A client that keeps the PCM open across a stop/start, as PulseAudio does without module-suspend-on-idle, can leave the amp in a fault state with no sound. aplay, tinyplay and PipeWire close the PCM when idle and are not affected.

## Userspace layout

PipeWire + WirePlumber run in the `lva` user's session.

- WirePlumber uses the pro-audio profile and disables the PipeWire mic and loopback nodes, so that donut-aec can own those PCMs.
- `89-opendonut-pcm.rules` sets `ACP_IGNORE=1` on `pcmC0D1c`/`pcmC0D2c`. Without it, PipeWire's ALSA monitor treats the card as unavailable while donut-aec holds those captures, and the speaker sink never appears.
- Microphone: donut-aec writes F32 mono 16 kHz into a FIFO. A module-pipe-tunnel turns it into the source "Donut microphones (echo cancelled)".
- Speaker: the default sink is "Donut speaker", a filter-chain hosting `opendonut-speaker.so` in front of the ALSA sink.

Do not force the PipeWire quantum on this device. Forced quanta stalled the whole graph when a second stream started.

## Microphone front end (donut-aec)

`aec/donut-aec.cc`, `aec/afe.h`; built by `tools/build-aec.sh`. It runs as
`donut-aec.service` (user lva, SCHED_FIFO 40) and uses about 22 % of one core.

donut-aec reads hw:0,1 and hw:0,2 directly from ALSA in one loop, with the
reference started first. PipeWire's own echo-cancel cannot be used here: the
16 kHz mic PCM follows the 48 kHz speaker driver and resyncs by whole periods,
so the canceller never converges. The reference is decimated 3:1 to 16 kHz.
The mics are delayed 10 ms, because the echo trails its loopback sample by only
about 0.8 ms and adaptive filters need it to lead.

Default chain (`--frontend afe`). It rebuilds the structure of Fire OS's ASR
front end (`AFE.cfg` "Donut"); none of Amazon's code or data is used.

1. +18 dB input gain (`--gain-db`; Fire OS applies +12 dB MicBoost). Without it, a talker reaches the speech-to-text VAD too quietly.
2. HPF at 80 Hz on the mics and the reference; STFT 256/128 (8 ms frames).
3. Per-mic subband NLMS echo canceller: 20 taps (160 ms), mono reference. The step size is variable: Valin's optimal-step estimate as in Speex MDF, with a foreground/background filter pair and a hold on the leak estimate during double talk. There is no adaptation when the reference is quiet.
4. 8 fixed superdirective beams (diffuse-noise MVDR) on the mic ring.
5. Adaptive reference canceller per beam, using beams b+2/b+4 as references. It adapts only on echo-only frames.
6. Beam-group selection: the best group of 3 adjacent beams, scored by each beam's share of power on active frames that are not echo-only (hold 12 frames).
7. Beam lock. donut-buttons sends SIGUSR1 on a wake word (or on speech after a button start) and SIGUSR2 when the satellite goes idle. While locked, the selected group stays fixed, for up to 60 s, so a TV between words cannot steal the beam.

Guards for the mute switch, which cuts the mics' power:
- A residual 10 dB above its mic passes the mic through unchanged.
- There is no learning below about -90 dBFS.

Muted output is silent, and the echo path is not unlearned while sounds play into dead mics.

Mic geometry: 4 mics beside the 4 buttons at 0/90/180/270°, radius 31 mm. Channel
order runs around the ring: 0 is opposite 2, and 1 is opposite 3. The figures were
measured, then checked against inter-mic delays [verified].

There is no noise suppressor and no residual-echo suppressor, as on Fire OS's ASR path.

`--frontend aec3` remains as a fallback: WebRTC AEC3 (built statically from
webrtc-audio-processing 1.3) on mic 0. `--output linear` selects its linear
output.

### Results

Wake-word hits over the device's own playback (speech and music at 50/75/100 %
volume), 78 trials, `okay_nabu`. These come from offline replays of on-device
recordings at full amp gain on a 5 V supply, with the unit standing normally:

| Output | Hits |
|---|---|
| raw mic | 1..2 |
| AEC3 full output (mic 0) | 6 |
| AEC3 linear output (mic 0) | 25 |
| OpenDonut front end | 29 (0 false accepts, quiet controls 6/6) |

What limits it:
- On 5 V the speaker is supply-limited at high volume. The echo then turns nonlinear, and loud speech playback defeats every variant.
- AEC3 loses 5..10 dB of the talker in double talk.

A 12 V unit should do better [inferred].

Things that did not help on this board:
- PipeWire's and PulseAudio's module-echo-cancel: both are unreliable because their stream alignment drifts.
- A cross-mic "spatial" Wiener canceller: it cancels the talker too when the unit stands upright.
- Per-mic AEC3 ahead of the beamformer: the per-mic double-talk damage breaks the beamformer's inter-mic relations.
- Holding AEC3's filters during double talk: echo rises 4..10 dB within 2 s.

### Replay harness

```sh
donut-aec --dump DIR --dump-seconds N    # record 4 mics + reference + schedule
donut-aec --replay DIR --tag NAME [opts] # rerun any dump with other settings
```

Dumps are large. Keep them off the device: userdata is 1.5 GiB.

## Speaker chain

`speaker/chain.h` (DSP) and `speaker/opendonut-speaker.cc` (LADSPA plugin) are
built by `tools/build-speaker.sh` and loaded by PipeWire's filter-chain
(`70-opendonut-speaker.conf`). The chain mirrors Fire OS's playback processing:

1. Stereo to mono (the TAS2770 plays the left slot only).
2. AVL (automatic volume leveling), music curve: 2:1 up below -10 dB, max +15 dB, gate below -55 dB, attack 0.5 s, release 10 s.
3. Volume-dependent FIR EQ (EQ_50..EQ_100, 2048 taps at 48 kHz). It follows LVA's volume from preferences.json and crossfades on a change. The EQ is speaker correction plus loudness compensation.
4. MBCL: +5 dB, a 4-band crossover at 70/500/7500 Hz, a compressor and limiter per band, and a full-band limiter at -2 dBFS.

Latency is 128 samples (2.7 ms). The EQ coefficients are Amazon's tuning:
`tools/extract-speaker-eq.sh` copies them from your own backup, and without them
the chain runs without EQ. The AWB loopback taps the feed after the chain, so the
canceller sees the limited signal. The PipeWire process uses about 19 % of one
core while playing.

## Sound effects

`sounds/` holds OpenDonut's own sound effects, installed to
`/usr/local/share/opendonut/sounds`. A file named `<name>.<ext>` in
`/data/opendonut/sounds/` overrides the default of the same name. Valid names:
`wakeup`, `start-listening`, `processing`, `pipeline-ended`, `timer-finished`,
`mute`, `unmute`, `volume-step`, `volume-limit`. Any format mpv plays works.
Restart `linux-voice-assistant` after changing files. `processing` plays only
when LVA's thinking sound is enabled.
