// donut-aec: microphone front end for the Echo Dot 3 (donut) voice satellite.
//
// Reads the microphones (hw:0,1: 4 x S32_LE @ 16 kHz, TDM from the two
// TLV320ADC3101) and the AWB loopback of the speaker feed (hw:0,2: S16_LE
// stereo @ 48 kHz, a bit-exact copy of what goes to the TAS2770) straight from
// ALSA in one thread, and writes one cleaned channel (F32LE mono @ 16 kHz)
// into a FIFO that PipeWire exposes as a source (module-pipe-tunnel, see
// rootfs/overlay/etc/pipewire/pipewire.conf.d/60-opendonut-aec.conf).
//
// Front ends (--frontend):
//   afe   (default) all four mics, after Fire OS's ASR path (aec/afe.h):
//         per-mic subband NLMS echo cancellation, 8 fixed beams, adaptive
//         beam-referenced cancellation of what is left of the echo, and the
//         choice of the beam group the talker is in
//   aec3  WebRTC AEC3 on one mic (--mic-channel), its full output or, with
//         --output linear, its linear-filter output only (the front end
//         before the beamformer; docs/audio.md)
//
// Why not PipeWire's module-echo-cancel: here the 16 kHz mic PCM is a follower
// of the 48 kHz speaker driver and its fill moves in whole periods, so the
// reference/capture alignment inside the graph is not stable and an echo
// canceller never converges (docs/audio.md). Both PCMs here run from the same
// audio PLL and are read back to back from one loop, so their offset is fixed
// from start to xrun.
//
//   donut-aec [--frontend afe|aec3] [--fifo PATH] [--mic hw:0,1] [--ref hw:0,2]
//             [--gain-db 0] [--mic-delay-ms 10]
//             [--afe-... (see usage)]
//             [--mic-channel 0] [--output aec|linear] [--aec3 key=value]... [--no-aec]
//             [--dump DIR --dump-seconds N] [--replay DIR [--tag NAME]]
//
// --dump writes DIR/{mic4,ref,out}.wav (16 kHz S16, sample-aligned; mics
// before the mic delay, after the gain) for the first N seconds. --replay DIR
// runs the front end over DIR/{mic4,ref}.wav instead of the hardware and
// writes DIR/out-NAME.wav (what the FIFO would get) and, for afe, the per-mic
// AEC outputs DIR/aec4-NAME.wav: settings can be compared on one recording
// without replaying audio.
// --aec3 sets one EchoCanceller3Config field (the list: --aec3 help); AEC3 is
// built from source with this config (tools/build-aec.sh), Debian's library
// does not export it.
// --mic-delay-ms (default 10) delays the mics against the reference: the echo
// reaches the mics only ~0.8 ms after its loopback sample on this board, and
// with so little lead AEC3's linear filter gives up after a few seconds
// (transparent output); 10 ms or more keeps it converged [measured,
// docs/audio.md]. The subband canceller gets the same lead: an 8 ms frame filter
// is only causal with a few ms of margin, and the cost is one of its 20 taps.
// SIGUSR1 locks the AFE's beam group on the current talker, SIGUSR2 releases
// it (donut-buttons: wake word -> lock, LVA idle -> unlock; afe.h lock_beam).

#include <alsa/asoundlib.h>
#include <api/audio/echo_canceller3_config.h>
#include <api/audio/echo_control.h>
#include <modules/audio_processing/aec3/echo_canceller3.h>
#include <modules/audio_processing/include/audio_processing.h>

#include "afe.h"

#include <array>
#include <functional>
#include <map>
#include <memory>

#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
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
// beam lock requests from donut-buttons: SIGUSR1 lock, SIGUSR2 unlock;
// applied by the main loop between frames (0: none pending)
volatile sig_atomic_t g_lock_req = 0;
void on_lock_signal(int sig) { g_lock_req = sig == SIGUSR1 ? 1 : -1; }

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

// Minimal S16 WAV writer (interleaved channels) with a correct header on close.
class Wav {
      public:
	bool open(const std::string &path, int channels = 1) {
		ch_ = channels;
		f_ = fopen(path.c_str(), "wb");
		if (!f_)
			return false;
		uint8_t hdr[44] = {};
		fwrite(hdr, 1, 44, f_);
		return true;
	}
	void write(const float *x, int frames) {  // frames x channels, interleaved
		for (int i = 0; i < frames * ch_; i++) {
			float v = std::fmax(-1.0f, std::fmin(1.0f, x[i]));
			int16_t s = (int16_t)std::lrint(v * 32767);
			fwrite(&s, 2, 1, f_);
		}
		n_ += frames * ch_;
	}
	void close() {
		if (!f_)
			return;
		auto le32 = [](uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = v >> (8 * i); };
		uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
				 16, 0, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 16, 0,
				 'd', 'a', 't', 'a', 0, 0, 0, 0};
		h[22] = (uint8_t)ch_;
		h[32] = (uint8_t)(2 * ch_);
		le32(h + 4, 36 + n_ * 2);
		le32(h + 24, kRate);
		le32(h + 28, kRate * 2 * ch_);
		le32(h + 40, n_ * 2);
		fseek(f_, 0, SEEK_SET);
		fwrite(h, 1, 44, f_);
		fclose(f_);
		f_ = nullptr;
	}

      private:
	FILE *f_ = nullptr;
	uint32_t n_ = 0;
	int ch_ = 1;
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

// Reads an S16 WAV written by Wav (44-byte header); channels from the header.
std::vector<float> read_wav(const std::string &path, int *channels = nullptr) {
	std::vector<float> x;
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) {
		fprintf(stderr, "donut-aec: cannot read %s\n", path.c_str());
		exit(1);
	}
	uint8_t h[44];
	if (fread(h, 1, 44, f) != 44) {
		fprintf(stderr, "donut-aec: %s: short header\n", path.c_str());
		exit(1);
	}
	if (channels)
		*channels = h[22];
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

// --aec3 key=value: the EchoCanceller3Config fields worth tuning here.
using Setter = std::function<void(webrtc::EchoCanceller3Config &, const std::string &)>;
std::map<std::string, Setter> aec3_knobs() {
	std::map<std::string, Setter> k;
#define KF(name, field) k[name] = [](webrtc::EchoCanceller3Config &c, const std::string &v) { c.field = std::stof(v); }
#define KS(name, field) k[name] = [](webrtc::EchoCanceller3Config &c, const std::string &v) { c.field = std::stoul(v); }
#define KB(name, field) k[name] = [](webrtc::EchoCanceller3Config &c, const std::string &v) { c.field = v == "1" || v == "true"; }
	KS("delay.default_delay", delay.default_delay);
	KS("delay.delay_headroom_samples", delay.delay_headroom_samples);
	KS("delay.fixed_capture_delay_samples", delay.fixed_capture_delay_samples);
	KS("filter.refined.length_blocks", filter.refined.length_blocks);
	KS("filter.coarse.length_blocks", filter.coarse.length_blocks);
	KS("filter.refined_initial.length_blocks", filter.refined_initial.length_blocks);
	KS("filter.coarse_initial.length_blocks", filter.coarse_initial.length_blocks);
	KF("filter.refined.leakage_converged", filter.refined.leakage_converged);
	KF("filter.coarse.rate", filter.coarse.rate);
	KB("filter.conservative_initial_phase", filter.conservative_initial_phase);
	KF("filter.initial_state_seconds", filter.initial_state_seconds);
	KF("erle.max_l", erle.max_l);
	KF("erle.max_h", erle.max_h);
	KB("erle.onset_detection", erle.onset_detection);
	KF("ep_strength.default_gain", ep_strength.default_gain);
	KF("ep_strength.default_len", ep_strength.default_len);
	KB("ep_strength.echo_can_saturate", ep_strength.echo_can_saturate);
	KB("ep_strength.bounded_erl", ep_strength.bounded_erl);
	KB("echo_removal_control.linear_and_stable_echo_path", echo_removal_control.linear_and_stable_echo_path);
	KB("echo_removal_control.has_clock_drift", echo_removal_control.has_clock_drift);
	KF("echo_audibility.audibility_threshold_lf", echo_audibility.audibility_threshold_lf);
	KF("echo_audibility.audibility_threshold_mf", echo_audibility.audibility_threshold_mf);
	KF("echo_audibility.audibility_threshold_hf", echo_audibility.audibility_threshold_hf);
	KF("suppressor.normal_tuning.mask_lf.enr_transparent", suppressor.normal_tuning.mask_lf.enr_transparent);
	KF("suppressor.normal_tuning.mask_lf.enr_suppress", suppressor.normal_tuning.mask_lf.enr_suppress);
	KF("suppressor.normal_tuning.mask_hf.enr_transparent", suppressor.normal_tuning.mask_hf.enr_transparent);
	KF("suppressor.normal_tuning.mask_hf.enr_suppress", suppressor.normal_tuning.mask_hf.enr_suppress);
	KF("suppressor.nearend_tuning.mask_lf.enr_transparent", suppressor.nearend_tuning.mask_lf.enr_transparent);
	KF("suppressor.nearend_tuning.mask_lf.enr_suppress", suppressor.nearend_tuning.mask_lf.enr_suppress);
	KF("suppressor.nearend_tuning.mask_hf.enr_transparent", suppressor.nearend_tuning.mask_hf.enr_transparent);
	KF("suppressor.nearend_tuning.mask_hf.enr_suppress", suppressor.nearend_tuning.mask_hf.enr_suppress);
	KF("suppressor.dominant_nearend_detection.enr_threshold", suppressor.dominant_nearend_detection.enr_threshold);
	KF("suppressor.dominant_nearend_detection.enr_exit_threshold", suppressor.dominant_nearend_detection.enr_exit_threshold);
	KF("suppressor.dominant_nearend_detection.snr_threshold", suppressor.dominant_nearend_detection.snr_threshold);
	KS("suppressor.dominant_nearend_detection.hold_duration", suppressor.dominant_nearend_detection.hold_duration);
	KS("suppressor.dominant_nearend_detection.trigger_threshold", suppressor.dominant_nearend_detection.trigger_threshold);
	KB("suppressor.use_subband_nearend_detection", suppressor.use_subband_nearend_detection);
	KF("comfort_noise.noise_floor_dbfs", comfort_noise.noise_floor_dbfs);
#undef KF
#undef KS
#undef KB
	return k;
}

class Aec3Factory : public webrtc::EchoControlFactory {
      public:
	explicit Aec3Factory(const webrtc::EchoCanceller3Config &c) : c_(c) {}
	std::unique_ptr<webrtc::EchoControl> Create(int rate, int render_ch, int capture_ch) override {
		return std::make_unique<webrtc::EchoCanceller3>(c_, rate, render_ch, capture_ch);
	}

      private:
	webrtc::EchoCanceller3Config c_;
};

// AEC3 (via the APM, for its high-pass and band splitting) with the mic delay.
// process(): mic is the undelayed mic, ref the 16 kHz reference; fills out
// (full AEC3 output) and lin (linear filter output).
class Canceller {
      public:
	Canceller(webrtc::EchoCanceller3Config c, bool aec_on, int mic_delay_samples)
	    : delay_(mic_delay_samples), sc_(kRate, 1) {
		// the APM's linear-output request reaches AEC3 only through its own config
		c.filter.export_linear_aec_output = aec_on;
		// with a factory the APM runs it whatever echo_canceller.enabled says
		webrtc::AudioProcessingBuilder builder;
		if (aec_on)
			builder.SetEchoControlFactory(std::make_unique<Aec3Factory>(c));
		apm_ = builder.Create();
		webrtc::AudioProcessing::Config cfg;
		cfg.echo_canceller.enabled = aec_on;
		cfg.echo_canceller.mobile_mode = false;
		cfg.echo_canceller.export_linear_aec_output = aec_on;
		cfg.high_pass_filter.enabled = true;
		cfg.noise_suppression.enabled = false;
		cfg.gain_controller1.enabled = false;
		cfg.gain_controller2.enabled = false;
		apm_->ApplyConfig(cfg);
	}
	void process(const float *mic, float *ref, float *out, float *lin) {
		float m[kFrame];
		std::copy(mic, mic + kFrame, m);
		delay_.run(m, kFrame);
		float *rp[] = {ref};
		apm_->ProcessReverseStream(rp, sc_, sc_, rp);
		apm_->set_stream_delay_ms(0);
		const float *ip[] = {m};
		float *op[] = {out};
		apm_->ProcessStream(ip, sc_, sc_, op);
		e_mic_ = 0;
		for (float v : m)
			e_mic_ += (double)v * v;
		std::array<float, kFrame> l;
		if (apm_->GetLinearAecOutput(rtc::ArrayView<std::array<float, kFrame>>(&l, 1)))
			for (int i = 0; i < kFrame; i++)
				lin[i] = l[i] / 32768.0f;  // AEC3 works in the S16 range
		else
			std::copy(out, out + kFrame, lin);
		e_lin_ = 0;
		for (int i = 0; i < kFrame; i++)
			e_lin_ += (double)lin[i] * lin[i];
	}
	webrtc::AudioProcessingStats stats() { return apm_->GetStatistics(); }
	// linear-filter residual over the (delayed) mic for the last block, dB: about
	// -20 while only the device's own sound is there, near 0 when someone talks
	double lin_ratio_db() const { return 10 * std::log10((e_lin_ + 1e-20) / (e_mic_ + 1e-20)); }

      private:
	double e_mic_ = 0, e_lin_ = 0;
	Delay delay_;
	webrtc::StreamConfig sc_;
	rtc::scoped_refptr<webrtc::AudioProcessing> apm_;
};

double db(const float *x, int n) {
	double e = 0;
	for (int i = 0; i < n; i++)
		e += (double)x[i] * x[i];
	return 10 * std::log10(e / n + 1e-20);
}


// One front end, either kind: process() takes 10 ms of mics (kFrame x 4,
// interleaved, undelayed) and reference (16 kHz mono) and fills out.
class FrontEnd {
      public:
	virtual ~FrontEnd() = default;
	virtual void process(const float *m4, float *ref16, float *out) = 0;
	virtual std::string status() = 0;
	// beam lock (AFE only); returns the locked group, -1 if not supported
	virtual int lock_beam(bool) { return -1; }
};

class AfeFrontEnd : public FrontEnd {
      public:
	AfeFrontEnd(const Afe::Params &p, int mic_delay_samples, bool keep_aec) : afe_(p) {
		for (int c = 0; c < kMicChannels; c++)
			delay_.emplace_back(mic_delay_samples);
		afe_.keep_aec_out(keep_aec);
	}
	void process(const float *m4, float *ref16, float *out) override {
		float m[kMicChannels][kFrame], d[kFrame * kMicChannels];
		for (int c = 0; c < kMicChannels; c++) {
			for (int i = 0; i < kFrame; i++)
				m[c][i] = m4[i * kMicChannels + c];
			delay_[c].run(m[c], kFrame);
			for (int i = 0; i < kFrame; i++)
				d[i * kMicChannels + c] = m[c][i];
		}
		afe_.process(d, ref16, kFrame, out);
	}
	void aec_out(float *a4) { afe_.aec_out(a4, kFrame); }
	std::string status() override { return afe_.status(); }
	int lock_beam(bool on) override {
		afe_.lock_beam(on);
		return afe_.beam_group();
	}

      private:
	Afe afe_;
	std::vector<Delay> delay_;
};

class Aec3FrontEnd : public FrontEnd {
      public:
	Aec3FrontEnd(const webrtc::EchoCanceller3Config &c, bool aec_on, int mic_delay_samples, int channel,
		     bool linear)
	    : c_(c, aec_on, mic_delay_samples), ch_(channel), linear_(linear) {}
	void process(const float *m4, float *ref16, float *out) override {
		float m[kFrame], full[kFrame], lin[kFrame];
		for (int i = 0; i < kFrame; i++)
			m[i] = m4[i * kMicChannels + ch_];
		c_.process(m, ref16, full, lin);
		std::copy(linear_ ? lin : full, (linear_ ? lin : full) + kFrame, out);
	}
	std::string status() override {
		return "AEC3 delay " + std::to_string(c_.stats().delay_ms.value_or(-1)) + " ms";
	}

      private:
	Canceller c_;
	int ch_;
	bool linear_;
};

}  // namespace

int main(int argc, char **argv) {
	std::string fifo_path = "/run/user/988/opendonut-aec.fifo";
	const char *mic_dev = "hw:0,1", *ref_dev = "hw:0,2";
	std::string frontend = "afe";
	int mic_channel = 0;
	double gain_db = 0;
	std::string dump_dir;
	int dump_seconds = 0;
	bool aec_on = true;
	int mic_delay_ms = 10;
	std::string replay_dir, tag = "replay";
	bool output_linear = false;
	Afe::Params afe_p;
	webrtc::EchoCanceller3Config aec3;
	const auto knobs = aec3_knobs();
	auto usage = [&]() {
		fprintf(stderr,
			"usage: %s [--frontend afe|aec3] [--fifo PATH] [--mic DEV] [--ref DEV] [--gain-db DB] "
			"[--mic-delay-ms N]\n"
			"  afe:  [--afe-no-aec] [--afe-aec-taps N] [--afe-aec-mu X] [--afe-aec-mu-train X] "
			"[--afe-aec-train-s S]\n"
			"        [--afe-aec-reg X] [--afe-aec-fixed-mu X]\n"
			"        [--afe-loading X] [--afe-no-ara] [--afe-taps N] [--afe-mu X] [--afe-leak X] "
			"[--afe-merge] [--afe-beam B]\n"
			"  aec3: [--mic-channel N] [--output aec|linear] [--aec3 key=value]... [--no-aec]\n"
			"  [--dump DIR --dump-seconds N] [--replay DIR [--tag NAME]]\n",
			argv[0]);
		exit(2);
	};
	for (int i = 1; i < argc; i++) {
		std::string a = argv[i];
		auto next = [&]() -> const char * {
			if (i + 1 >= argc) {
				fprintf(stderr, "donut-aec: %s needs a value\n", a.c_str());
				exit(2);
			}
			return argv[++i];
		};
		if (a == "--frontend") {
			frontend = next();
			if (frontend != "afe" && frontend != "aec3")
				usage();
		}
		else if (a == "--fifo") fifo_path = next();
		else if (a == "--mic") mic_dev = next();
		else if (a == "--ref") ref_dev = next();
		else if (a == "--mic-channel") mic_channel = atoi(next());
		else if (a == "--gain-db") gain_db = atof(next());
		else if (a == "--dump") dump_dir = next();
		else if (a == "--dump-seconds") dump_seconds = atoi(next());
		else if (a == "--no-aec") aec_on = false;
		else if (a == "--mic-delay-ms") mic_delay_ms = std::max(0, atoi(next()));
		else if (a == "--replay") replay_dir = next();
		else if (a == "--tag") tag = next();
		else if (a == "--afe-no-aec") afe_p.aec = false;
		else if (a == "--afe-aec-taps") afe_p.aec_taps = std::max(1, atoi(next()));
		else if (a == "--afe-aec-mu") afe_p.aec_mu = atof(next());
		else if (a == "--afe-aec-mu-train") afe_p.aec_mu_train = atof(next());
		else if (a == "--afe-aec-train-s") afe_p.aec_train_s = atof(next());
		else if (a == "--afe-aec-reg") afe_p.aec_reg = atof(next());
		else if (a == "--afe-aec-fixed-mu") afe_p.aec_fixed_mu = atof(next());
		else if (a == "--afe-loading") afe_p.loading = atof(next());
		else if (a == "--afe-no-ara") afe_p.ara = false;
		else if (a == "--afe-taps") afe_p.taps = std::max(1, atoi(next()));
		else if (a == "--afe-mu") afe_p.mu = atof(next());
		else if (a == "--afe-leak") afe_p.leak = atof(next());
		else if (a == "--afe-merge") afe_p.merge = true;
		else if (a == "--afe-beam") afe_p.fixed_beam = atoi(next()) % Afe::kBeams;
		else if (a == "--output") {
			std::string o = next();
			if (o != "aec" && o != "linear")
				usage();
			output_linear = o == "linear";
		} else if (a == "--aec3") {
			std::string kv = next();
			size_t eq = kv.find('=');
			auto it = eq == std::string::npos ? knobs.end() : knobs.find(kv.substr(0, eq));
			if (it == knobs.end()) {
				fprintf(stderr, "donut-aec: --aec3 key=value, keys:\n");
				for (auto &e : knobs)
					fprintf(stderr, "  %s\n", e.first.c_str());
				return 2;
			}
			it->second(aec3, kv.substr(eq + 1));
		} else {
			usage();
		}
	}
	if (mic_channel < 0 || mic_channel >= kMicChannels) {
		fprintf(stderr, "donut-aec: --mic-channel must be 0..%d\n", kMicChannels - 1);
		return 2;
	}
	const float gain = (float)std::pow(10.0, gain_db / 20);
	const int mic_delay = mic_delay_ms * kRate / 1000;
	const bool afe = frontend == "afe";

	struct sigaction sa = {};
	sa.sa_handler = on_signal;  // no SA_RESTART: a blocking read returns EINTR
	sigaction(SIGTERM, &sa, nullptr);
	sigaction(SIGINT, &sa, nullptr);
	signal(SIGPIPE, SIG_IGN);
	struct sigaction sl = {};
	sl.sa_handler = on_lock_signal;
	sl.sa_flags = SA_RESTART;  // a lock must not cost an ALSA read
	sigaction(SIGUSR1, &sl, nullptr);
	sigaction(SIGUSR2, &sl, nullptr);

	if (!webrtc::EchoCanceller3Config::Validate(&aec3))
		fprintf(stderr, "donut-aec: --aec3 values were out of range and have been clamped\n");
	std::unique_ptr<FrontEnd> fe;
	AfeFrontEnd *afe_fe = nullptr;
	if (afe) {
		auto p = std::make_unique<AfeFrontEnd>(afe_p, mic_delay, !replay_dir.empty());
		afe_fe = p.get();
		fe = std::move(p);
	} else {
		fe = std::make_unique<Aec3FrontEnd>(aec3, aec_on, mic_delay, mic_channel, output_linear);
	}

	if (!replay_dir.empty()) {
		int ch = 0;
		std::vector<float> m = read_wav(replay_dir + "/mic4.wav", &ch), r = read_wav(replay_dir + "/ref.wav");
		if (ch != kMicChannels) {
			fprintf(stderr, "donut-aec: replay needs a 4-channel mic4.wav\n");
			return 1;
		}
		const size_t n = std::min(m.size() / ch, r.size()) / kFrame * kFrame;
		Wav wo, wa;
		wo.open(replay_dir + "/out-" + tag + ".wav");
		if (afe_fe)
			wa.open(replay_dir + "/aec4-" + tag + ".wav", kMicChannels);
		timespec t0, t1;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		for (size_t f = 0; f < n; f += kFrame) {
			float m4[kFrame * kMicChannels], o[kFrame];
			for (int i = 0; i < kFrame * kMicChannels; i++)
				m4[i] = m[f * kMicChannels + i] * gain;
			fe->process(m4, &r[f], o);
			wo.write(o, kFrame);
			if (afe_fe) {
				float a4[kFrame * kMicChannels];
				afe_fe->aec_out(a4);
				wa.write(a4, kFrame);
			}
		}
		clock_gettime(CLOCK_MONOTONIC, &t1);
		wo.close();
		wa.close();
		const double cpu = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
		printf("%s: %.1f s processed in %.2f s (%.1f %% of real time); %s\n", tag.c_str(), n / (double)kRate, cpu,
		       100 * cpu / (n / (double)kRate), fe->status().c_str());
		return 0;
	}

	snd_pcm_t *ref = open_capture(ref_dev, SND_PCM_FORMAT_S16_LE, kRefChannels, kRefRate, kRefFrame);
	snd_pcm_t *mic = open_capture(mic_dev, SND_PCM_FORMAT_S32_LE, kMicChannels, kRate, kFrame);

	std::vector<int16_t> ref_raw(kRefFrame * kRefChannels);
	std::vector<int32_t> mic_raw(kFrame * kMicChannels);
	float ref_mono[kRefFrame], ref16[kFrame], mic4[kFrame * kMicChannels], out[kFrame];
	Decimator3 dec;
	Fifo fifo(fifo_path);

	Wav dmic, dref, dout;
	long dump_left = 0;
	if (!dump_dir.empty() && dump_seconds > 0) {
		if (!dmic.open(dump_dir + "/mic4.wav", kMicChannels) || !dref.open(dump_dir + "/ref.wav") ||
		    !dout.open(dump_dir + "/out.wav")) {
			fprintf(stderr, "donut-aec: cannot write the dump in %s\n", dump_dir.c_str());
			return 1;
		}
		dump_left = (long)dump_seconds * 100;
	}
	auto close_dump = [&]() {
		dmic.close();
		dref.close();
		dout.close();
	};

	unsigned long frames = 0, restarts = 0;
	double e_mic = 0, e_out = 0;  // energies for the status line
	while (!g_stop) {
		// (Re)start: reference first, so it is never behind the mic and the
		// echo always arrives after its reference sample (the cancellers are
		// causal).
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
			for (int i = 0; i < kFrame * kMicChannels; i++)
				mic4[i] = mic_raw[i] / 2147483648.0f * gain;
			if (dump_left > 0) {
				dref.write(ref16, kFrame);  // before the front end may modify it
				dmic.write(mic4, kFrame);
			}
			if (const int req = g_lock_req) {
				g_lock_req = 0;
				const int g = fe->lock_beam(req > 0);
				fprintf(stderr, "donut-aec: beam %s (group %d)\n", req > 0 ? "locked" : "unlocked", g);
			}
			fe->process(mic4, ref16, out);
			fifo.write(out, kFrame);
			if (dump_left > 0) {
				dout.write(out, kFrame);
				if (--dump_left == 0) {
					close_dump();
					fprintf(stderr, "donut-aec: dump written to %s\n", dump_dir.c_str());
				}
			}

			float m0[kFrame];
			for (int i = 0; i < kFrame; i++)
				m0[i] = mic4[i * kMicChannels];
			e_mic += std::pow(10, db(m0, kFrame) / 10);
			e_out += std::pow(10, db(out, kFrame) / 10);
			if (++frames % 6000 == 0) {  // every minute
				fprintf(stderr, "donut-aec: last 60 s: mic 0 %.1f dBFS, out %.1f dBFS, restarts %lu, "
						"fifo drops %lu (10 ms frames); %s\n",
					10 * std::log10(e_mic / 6000 + 1e-20), 10 * std::log10(e_out / 6000 + 1e-20),
					restarts, fifo.dropped(), fe->status().c_str());
				e_mic = e_out = 0;
			}
		}
		if (!g_stop) {
			restarts++;
			fprintf(stderr, "donut-aec: xrun, restarting both PCMs (%lu)\n", restarts);
		}
	}
	if (dump_left > 0)
		close_dump();
	snd_pcm_close(mic);
	snd_pcm_close(ref);
	return 0;
}
