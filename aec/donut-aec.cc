// donut-aec: acoustic echo cancellation for the Echo Dot 3 (donut) voice satellite.
//
// Reads the microphones (hw:0,1: 4 x S32_LE @ 16 kHz, TDM from the two
// TLV320ADC3101) and the AWB loopback of the speaker feed (hw:0,2: S16_LE
// stereo @ 48 kHz, a bit-exact copy of what goes to the TAS2770) straight from
// ALSA in one thread, runs WebRTC AEC3 on mic 0 with the loopback as reference,
// and writes the cancelled signal (F32LE mono @ 16 kHz) into a FIFO that
// PipeWire exposes as a source (module-pipe-tunnel, see
// rootfs/overlay/etc/pipewire/pipewire.conf.d/60-freedonut-aec.conf).
//
// Why not PipeWire's module-echo-cancel: here the 16 kHz mic PCM is a follower
// of the 48 kHz speaker driver and its fill moves in whole periods, so the
// reference/capture alignment inside the graph is not stable and AEC3 never
// converges (HANDOFF.md 8b). Both PCMs here run from the same audio PLL and
// are read back to back from one loop, so their offset is fixed from start to
// xrun; AEC3's delay estimator only has to find it once.
//
//   donut-aec [--fifo PATH] [--mic hw:0,1] [--ref hw:0,2] [--mic-channel 0]
//             [--gain-db 0] [--mic-delay-ms N] [--dump DIR --dump-seconds N]
//             [--replay DIR] [--no-aec]
//
// --dump writes DIR/{mic,ref,out}.wav (16 kHz mono S16, sample-aligned) for the
// first N seconds. --replay DIR runs the canceller over DIR/{mic,ref}.wav
// instead of the hardware and writes DIR/out-replay.wav, printing the ERLE per
// second: settings can be compared on one recording without replaying audio.
// --mic-delay-ms (default 10) delays the mic against the reference: the echo
// reaches the mic only ~0.8 ms after its loopback sample on this board, and with
// so little lead AEC3's linear filter gives up after a few seconds (transparent
// output); 10 ms or more keeps it converged [measured 2026-12-03, HANDOFF.md].

#include <alsa/asoundlib.h>
#include <modules/audio_processing/include/audio_processing.h>

#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

constexpr int kRate = 16000;          // mic rate, AEC rate, output rate
constexpr int kRefRate = 48000;       // AWB loopback rate (the speaker's)
constexpr int kFrame = kRate / 100;   // 10 ms: AEC3's block
constexpr int kRefFrame = kRefRate / 100;
constexpr int kMicChannels = 4;
constexpr int kRefChannels = 2;

volatile sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

void die(const char *what, int err) {
	fprintf(stderr, "donut-aec: %s: %s\n", what, snd_strerror(err));
	exit(1);
}

// Open a capture PCM with a 10 ms period and a deep buffer (the reads below are
// blocking and alternate between the two PCMs, so each must absorb the other's
// worst-case scheduling delay).
snd_pcm_t *open_capture(const char *dev, snd_pcm_format_t fmt, unsigned ch, unsigned rate,
			snd_pcm_uframes_t period) {
	snd_pcm_t *pcm;
	int err;
	if ((err = snd_pcm_open(&pcm, dev, SND_PCM_STREAM_CAPTURE, 0)) < 0)
		die(dev, err);
	snd_pcm_hw_params_t *hw;
	snd_pcm_hw_params_alloca(&hw);
	snd_pcm_hw_params_any(pcm, hw);
	if ((err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
	    (err = snd_pcm_hw_params_set_format(pcm, hw, fmt)) < 0 ||
	    (err = snd_pcm_hw_params_set_channels(pcm, hw, ch)) < 0 ||
	    (err = snd_pcm_hw_params_set_rate(pcm, hw, rate, 0)) < 0)
		die(dev, err);
	snd_pcm_uframes_t p = period, b = period * 32;
	snd_pcm_hw_params_set_period_size_near(pcm, hw, &p, nullptr);
	snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &b);
	if ((err = snd_pcm_hw_params(pcm, hw)) < 0)
		die(dev, err);
	fprintf(stderr, "donut-aec: %s: %u ch @ %u Hz, period %lu, buffer %lu frames\n", dev, ch,
		rate, (unsigned long)p, (unsigned long)b);
	return pcm;
}

// Read exactly n frames; false on xrun or error (the caller restarts both PCMs).
bool read_frames(snd_pcm_t *pcm, void *buf, snd_pcm_uframes_t n, size_t frame_bytes) {
	auto *p = static_cast<uint8_t *>(buf);
	while (n > 0) {
		snd_pcm_sframes_t r = snd_pcm_readi(pcm, p, n);
		if (r == -EINTR) {
			if (g_stop)
				return false;
			continue;
		}
		if (r < 0) {
			fprintf(stderr, "donut-aec: read: %s\n", snd_strerror((int)r));
			return false;
		}
		p += r * frame_bytes;
		n -= r;
	}
	return true;
}

// 48 kHz -> 16 kHz: windowed-sinc low-pass (cutoff 7.2 kHz, Blackman, 96 taps),
// evaluated at every third input sample. Group delay is constant (47.5 samples
// at 48 kHz, ~1 ms), so it is part of the fixed offset AEC3 estimates.
class Decimator3 {
      public:
	Decimator3() : hist_(kTaps - 1, 0.0f) {
		const double fc = 7200.0 / kRefRate;
		double sum = 0;
		for (int i = 0; i < kTaps; i++) {
			double m = i - (kTaps - 1) / 2.0;
			double s = m == 0 ? 2 * fc : std::sin(2 * M_PI * fc * m) / (M_PI * m);
			double w = 0.42 - 0.5 * std::cos(2 * M_PI * i / (kTaps - 1)) +
				   0.08 * std::cos(4 * M_PI * i / (kTaps - 1));
			h_[i] = s * w;
			sum += h_[i];
		}
		for (double &v : h_)
			v /= sum;
	}
	// in: kRefFrame mono samples; out: kFrame samples
	void run(const float *in, float *out) {
		std::vector<float> x(hist_);
		x.insert(x.end(), in, in + kRefFrame);
		for (int o = 0; o < kFrame; o++) {
			const float *s = &x[o * 3];
			double acc = 0;
			for (int i = 0; i < kTaps; i++)
				acc += h_[i] * s[kTaps - 1 - i];
			out[o] = (float)acc;
		}
		hist_.assign(x.end() - (kTaps - 1), x.end());
	}

      private:
	static constexpr int kTaps = 96;
	double h_[kTaps];
	std::vector<float> hist_;
};

// Minimal mono S16 WAV writer with a correct header on close.
class Wav {
      public:
	bool open(const std::string &path) {
		f_ = fopen(path.c_str(), "wb");
		if (!f_)
			return false;
		uint8_t hdr[44] = {};
		fwrite(hdr, 1, 44, f_);
		return true;
	}
	void write(const float *x, int n) {
		for (int i = 0; i < n; i++) {
			float v = std::fmax(-1.0f, std::fmin(1.0f, x[i]));
			int16_t s = (int16_t)std::lrint(v * 32767);
			fwrite(&s, 2, 1, f_);
		}
		n_ += n;
	}
	void close() {
		if (!f_)
			return;
		auto le32 = [](uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = v >> (8 * i); };
		uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
				 16, 0, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 16, 0,
				 'd', 'a', 't', 'a', 0, 0, 0, 0};
		le32(h + 4, 36 + n_ * 2);
		le32(h + 24, kRate);
		le32(h + 28, kRate * 2);
		le32(h + 40, n_ * 2);
		fseek(f_, 0, SEEK_SET);
		fwrite(h, 1, 44, f_);
		fclose(f_);
		f_ = nullptr;
	}

      private:
	FILE *f_ = nullptr;
	uint32_t n_ = 0;
};

// Non-blocking FIFO writer: frames are dropped while nobody reads (PipeWire not
// up yet, or the pipe is full); the open is retried about once a second.
class Fifo {
      public:
	explicit Fifo(std::string path) : path_(std::move(path)) {}
	void write(const float *x, int n) {
		if (fd_ < 0 && retry_-- <= 0) {
			fd_ = ::open(path_.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
			retry_ = 100;
			if (fd_ >= 0)
				fprintf(stderr, "donut-aec: writing to %s\n", path_.c_str());
		}
		if (fd_ < 0)
			return;
		ssize_t r = ::write(fd_, x, n * sizeof(float));
		if (r < 0 && errno == EPIPE) {  // reader went away
			::close(fd_);
			fd_ = -1;
			fprintf(stderr, "donut-aec: %s: reader gone\n", path_.c_str());
		} else if (r < 0 && errno == EAGAIN) {
			dropped_++;
		}
	}
	unsigned long dropped() const { return dropped_; }

      private:
	std::string path_;
	int fd_ = -1;
	int retry_ = 0;
	unsigned long dropped_ = 0;
};

// Reads a mono S16 WAV written by Wav (44-byte header).
std::vector<float> read_wav(const std::string &path) {
	std::vector<float> x;
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) {
		fprintf(stderr, "donut-aec: cannot read %s\n", path.c_str());
		exit(1);
	}
	fseek(f, 44, SEEK_SET);
	int16_t s;
	while (fread(&s, 2, 1, f) == 1)
		x.push_back(s / 32768.0f);
	fclose(f);
	return x;
}

// Fixed delay line for the mic (whole samples).
class Delay {
      public:
	explicit Delay(int n) : buf_(n, 0.0f) {}
	void run(float *x, int n) {
		if (buf_.empty())
			return;
		for (int i = 0; i < n; i++) {
			float y = buf_[pos_];
			buf_[pos_] = x[i];
			x[i] = y;
			pos_ = (pos_ + 1) % buf_.size();
		}
	}

      private:
	std::vector<float> buf_;
	size_t pos_ = 0;
};

double db(const float *x, int n) {
	double e = 0;
	for (int i = 0; i < n; i++)
		e += (double)x[i] * x[i];
	return 10 * std::log10(e / n + 1e-20);
}

}  // namespace

int main(int argc, char **argv) {
	std::string fifo_path = "/run/user/988/freedonut-aec.fifo";
	const char *mic_dev = "hw:0,1", *ref_dev = "hw:0,2";
	int mic_channel = 0;
	double gain_db = 0;
	std::string dump_dir;
	int dump_seconds = 0;
	bool aec_on = true;
	int mic_delay_ms = 10;
	std::string replay_dir;
	for (int i = 1; i < argc; i++) {
		std::string a = argv[i];
		auto next = [&]() -> const char * {
			if (i + 1 >= argc) {
				fprintf(stderr, "donut-aec: %s needs a value\n", a.c_str());
				exit(2);
			}
			return argv[++i];
		};
		if (a == "--fifo") fifo_path = next();
		else if (a == "--mic") mic_dev = next();
		else if (a == "--ref") ref_dev = next();
		else if (a == "--mic-channel") mic_channel = atoi(next());
		else if (a == "--gain-db") gain_db = atof(next());
		else if (a == "--dump") dump_dir = next();
		else if (a == "--dump-seconds") dump_seconds = atoi(next());
		else if (a == "--no-aec") aec_on = false;
		else if (a == "--mic-delay-ms") mic_delay_ms = atoi(next());
		else if (a == "--replay") replay_dir = next();
		else {
			fprintf(stderr, "usage: %s [--fifo PATH] [--mic DEV] [--ref DEV] [--mic-channel N] "
					"[--gain-db DB] [--mic-delay-ms N] [--dump DIR --dump-seconds N] "
					"[--replay DIR] [--no-aec]\n", argv[0]);
			return 2;
		}
	}
	if (mic_channel < 0 || mic_channel >= kMicChannels) {
		fprintf(stderr, "donut-aec: --mic-channel must be 0..%d\n", kMicChannels - 1);
		return 2;
	}
	const float gain = (float)std::pow(10.0, gain_db / 20);

	struct sigaction sa = {};
	sa.sa_handler = on_signal;  // no SA_RESTART: a blocking read returns EINTR
	sigaction(SIGTERM, &sa, nullptr);
	sigaction(SIGINT, &sa, nullptr);
	signal(SIGPIPE, SIG_IGN);

	// AEC3 with its high-pass; no noise suppression or gain control (the wake
	// word engine and Home Assistant's own pipeline get the plain signal).
	rtc::scoped_refptr<webrtc::AudioProcessing> apm = webrtc::AudioProcessingBuilder().Create();
	webrtc::AudioProcessing::Config cfg;
	cfg.echo_canceller.enabled = aec_on;
	cfg.echo_canceller.mobile_mode = false;
	cfg.high_pass_filter.enabled = true;
	cfg.noise_suppression.enabled = false;
	cfg.gain_controller1.enabled = false;
	cfg.gain_controller2.enabled = false;
	apm->ApplyConfig(cfg);
	const webrtc::StreamConfig sc(kRate, 1);
	Delay mic_delay(mic_delay_ms * kRate / 1000);

	if (!replay_dir.empty()) {
		std::vector<float> m = read_wav(replay_dir + "/mic.wav"), r = read_wav(replay_dir + "/ref.wav");
		size_t n = std::min(m.size(), r.size()) / kFrame * kFrame;
		std::vector<float> o(n);
		Wav w;
		w.open(replay_dir + "/out-replay.wav");
		printf("second: ERLE dB (mic level -> out level, dBFS)\n");
		for (size_t f = 0; f < n; f += kFrame) {
			float mf[kFrame];
			for (int i = 0; i < kFrame; i++)
				mf[i] = m[f + i] * gain;
			mic_delay.run(mf, kFrame);
			float *rp[] = {&r[f]};
			apm->ProcessReverseStream(rp, sc, sc, rp);
			apm->set_stream_delay_ms(0);
			const float *ip[] = {mf};
			float *op[] = {&o[f]};
			apm->ProcessStream(ip, sc, sc, op);
			w.write(&o[f], kFrame);
			if ((f / kFrame + 1) % 100 == 0) {
				size_t s0 = f + kFrame - kRate;
				double dm = db(&m[s0], kRate), dout = db(&o[s0], kRate);
				printf("%3zu: %5.1f (%.1f -> %.1f)\n", (f + kFrame) / kRate, dm - dout, dm, dout);
			}
		}
		w.close();
		webrtc::AudioProcessingStats st = apm->GetStatistics();
		printf("AEC3: delay %d ms, ERLE %.1f dB, ERL %.1f dB\n", st.delay_ms.value_or(-1),
		       st.echo_return_loss_enhancement.value_or(0), st.echo_return_loss.value_or(0));
		return 0;
	}

	snd_pcm_t *ref = open_capture(ref_dev, SND_PCM_FORMAT_S16_LE, kRefChannels, kRefRate, kRefFrame);
	snd_pcm_t *mic = open_capture(mic_dev, SND_PCM_FORMAT_S32_LE, kMicChannels, kRate, kFrame);

	std::vector<int16_t> ref_raw(kRefFrame * kRefChannels);
	std::vector<int32_t> mic_raw(kFrame * kMicChannels);
	float ref_mono[kRefFrame], ref16[kFrame], mic_f[kFrame], out[kFrame];
	Decimator3 dec;
	Fifo fifo(fifo_path);

	Wav dmic, dref, dout;
	long dump_left = 0;
	if (!dump_dir.empty() && dump_seconds > 0) {
		if (!dmic.open(dump_dir + "/mic.wav") || !dref.open(dump_dir + "/ref.wav") ||
		    !dout.open(dump_dir + "/out.wav")) {
			fprintf(stderr, "donut-aec: cannot write the dump in %s\n", dump_dir.c_str());
			return 1;
		}
		dump_left = (long)dump_seconds * 100;
	}

	unsigned long frames = 0, restarts = 0;
	double e_mic = 0, e_out = 0;  // running speech-band-ish energy for the status line
	while (!g_stop) {
		// (Re)start: reference first, so it is never behind the mic and the
		// echo always arrives after its reference sample (AEC3 is causal).
		snd_pcm_drop(ref);
		snd_pcm_drop(mic);
		snd_pcm_prepare(ref);
		snd_pcm_prepare(mic);
		snd_pcm_start(ref);
		snd_pcm_start(mic);

		while (!g_stop) {
			if (!read_frames(ref, ref_raw.data(), kRefFrame, kRefChannels * 2) ||
			    !read_frames(mic, mic_raw.data(), kFrame, kMicChannels * 4))
				break;
			for (int i = 0; i < kRefFrame; i++)
				ref_mono[i] = (ref_raw[2 * i] + ref_raw[2 * i + 1]) / 65536.0f;
			dec.run(ref_mono, ref16);
			for (int i = 0; i < kFrame; i++)
				mic_f[i] = mic_raw[i * kMicChannels + mic_channel] / 2147483648.0f * gain;
			mic_delay.run(mic_f, kFrame);

			float *rp[] = {ref16};
			apm->ProcessReverseStream(rp, sc, sc, rp);
			apm->set_stream_delay_ms(0);
			const float *ip[] = {mic_f};
			float *op[] = {out};
			apm->ProcessStream(ip, sc, sc, op);

			fifo.write(out, kFrame);
			if (dump_left > 0) {
				dmic.write(mic_f, kFrame);
				dref.write(ref16, kFrame);
				dout.write(out, kFrame);
				if (--dump_left == 0) {
					dmic.close();
					dref.close();
					dout.close();
					fprintf(stderr, "donut-aec: dump written to %s\n", dump_dir.c_str());
				}
			}

			e_mic += std::pow(10, db(mic_f, kFrame) / 10);
			e_out += std::pow(10, db(out, kFrame) / 10);
			if (++frames % 6000 == 0) {  // every minute
				webrtc::AudioProcessingStats st = apm->GetStatistics();
				fprintf(stderr, "donut-aec: last 60 s: mic %.1f dBFS, out %.1f dBFS, AEC3 delay %d ms, "
						"restarts %lu, fifo drops %lu (10 ms frames)\n",
					10 * std::log10(e_mic / 6000 + 1e-20), 10 * std::log10(e_out / 6000 + 1e-20),
					st.delay_ms.value_or(-1), restarts, fifo.dropped());
				e_mic = e_out = 0;
			}
		}
		if (!g_stop) {
			restarts++;
			fprintf(stderr, "donut-aec: xrun, restarting both PCMs (%lu)\n", restarts);
		}
	}
	if (dump_left > 0) {
		dmic.close();
		dref.close();
		dout.close();
	}
	snd_pcm_close(mic);
	snd_pcm_close(ref);
	return 0;
}
