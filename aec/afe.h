// Audio front end for the Echo Dot 3: all four mics, echo cancellation and
// beamforming, after the structure of Fire OS's ASR path (libasp.so with
// AFE.cfg "Donut", docs/audio.md). Input: the four raw mics and the 16 kHz
// speaker reference (the AWB loopback); output: one channel for the wake word
// engine and Home Assistant. In order, as Fire OS:
//
//   PRE  high-pass 80 Hz on mics and reference (the mic gain, Fire OS's +12 dB
//        MicBoost, is applied by the caller: donut-aec --gain-db)
//   STFT 256-point, hop 128 (8 ms frames), sqrt-Hann analysis and synthesis
//   AEC  per mic, a subband NLMS echo canceller (Fire OS: AEC_V2): in every
//        bin a 20-tap filter over the reference's last 20 frames (160 ms
//        tail), with a variable step size that shrinks while the residual
//        holds more than echo (double talk), so the talker does not knock the
//        filter off. Step bound 0.75 for the first 20 s of playback
//        (training), then 0.5 (Fire OS's values); no adaptation without a
//        reference
//   FBF  8 fixed beams around the ring (superdirective MVDR against diffuse
//        noise, from the geometry: mics at 0/90/180/270 deg, radius 31 mm)
//   ARA  per target beam b, an adaptive canceller with beams b+2 and b+4 as
//        references (neighbours excluded): removes what the AEC left of the
//        device's own sound from the target beam. Adapts only on frames with
//        playback and no one talking (Fire OS: AECARAUtilsV2 energy gates):
//        with a 62 mm ring the beams overlap at low frequencies, and an ARA
//        that adapts on a talker cancels them (docs/audio.md)
//   GBM  the group of 3 adjacent beams the active source is in, hold 12
//        frames (Fire OS: GroupBeamMergerV2); output its centre beam.
//        lock_beam() pins the group from the wake word to the end of the
//        request (donut-aec: SIGUSR1 / SIGUSR2, sent by donut-buttons)
//
// No residual-echo suppressor: Fire OS's ASR path has none either, and a
// suppressor costs wake words on this board (docs/audio.md).
//
// The reference is mono: the AWB loopback is stereo, but the donut has one
// speaker and both channels carry the same signal, so Fire OS's second
// reference channel would only make the NLMS ill-conditioned.

#pragma once

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

class Afe {
      public:
	using cf = std::complex<float>;
	static constexpr int kMics = 4;
	static constexpr int kBeams = 8;
	static constexpr int N = 256, HOP = 128, K = N / 2 + 1;
	static constexpr double kRate = 16000, kRadius = 0.031, kC = 343.0;

	struct Params {
		// AEC (AEC_V2)
		bool aec = true;
		int aec_taps = 20;            // 8 ms each: 160 ms tail
		float aec_mu_train = 0.75f;   // step-size bound while training
		float aec_mu = 0.5f;          // ... afterwards
		double aec_train_s = 20;      // seconds of playback in training
		float aec_reg = 0.1f;         // NLMS regulariser, share of the mean bin power
		float aec_fixed_mu = 0;       // > 0: plain NLMS with this step, no step-size control (tests)
		// FBF
		double loading = 0.03;        // superdirective diagonal loading (white-noise-gain floor)
		// ARA
		bool ara = true;
		int taps = 6;                 // ARA taps per reference beam (8 ms each)
		float mu = 0.3f;              // ARA NLMS step
		float leak = 1e-4f;           // ARA leakage per frame
		// GBM
		bool merge = false;           // output the mean of the group's 3 beams instead of its centre
		int fixed_beam = -1;          // >= 0: always output this beam (no selection)
	};

	explicit Afe(Params p) : p_(p) {
		build_fft();
		for (int i = 0; i < N; i++)
			win_[i] = (float)std::sqrt(0.5 - 0.5 * std::cos(2 * M_PI * i / N));
		design_beams();
		for (int c = 0; c <= kMics; c++) {
			hist_[c].assign(N, 0.0f);
			hpf_[c] = Biquad::highpass(80, kRate);
		}
		ola_.assign(N, 0.0f);
		const int L = p_.aec_taps;
		xh_.assign(L, std::vector<cf>(K));
		xp_.assign(L, std::vector<float>(K));
		xsum_.assign(K, 0.0f);
		for (int c = 0; c < kMics; c++) {
			w_aec_[c].assign(L, std::vector<cf>(K));
			wf_aec_[c] = w_aec_[c];
			vss_[c].eh.assign(K, 0.0f);
			vss_[c].yh.assign(K, 0.0f);
			aola_[c].assign(N, 0.0f);
		}
		for (int b = 0; b < kBeams; b++) {
			ybuf_[b].assign(p_.taps, std::vector<cf>(K));
			for (int r = 0; r < 2; r++)
				g_[b][r].assign(p_.taps, std::vector<cf>(K));
		}
	}

	// m4: n x 4 interleaved raw mics; ref: n samples of reference (nullptr:
	// none); out: n samples. Latency is constant (N samples plus up to one hop).
	void process(const float *m4, const float *ref, int n, float *out) {
		for (int i = 0; i < n; i++) {
			for (int c = 0; c < kMics; c++)
				in_[c].push_back(hpf_[c].run(m4[i * kMics + c]));
			in_[kMics].push_back(hpf_[kMics].run(ref ? ref[i] : 0.0f));
		}
		while ((int)in_[0].size() >= HOP) {
			float frame[HOP];
			hop(frame);
			out_.insert(out_.end(), frame, frame + HOP);
		}
		for (int i = 0; i < n; i++) {
			if (prime_ < N || out_.empty()) {  // start-up: silence until the pipeline is full
				prime_ += prime_ < N;
				out[i] = 0;
				continue;
			}
			out[i] = out_.front();
			out_.pop_front();
		}
	}

	// Beam lock (Echo-style: the wake word picks the talker's direction). On
	// lock, the group with the best smoothed score right now (the share
	// averages ~0.3 s, i.e. the end of the wake word) is taken at once, without
	// the hold and margin, and kept until unlock or kLockMaxFrames (a missed
	// unlock never pins the beam for good). Unlocked, the GBM tracks the active
	// source as before, which follows a TV between the user's words.
	static constexpr long kLockMaxFrames = 60L * 16000 / HOP;  // 60 s
	void lock_beam(bool on) {
		if (on) {
			grp_ = best_group();
			hold_ = 0;
			lock_left_ = kLockMaxFrames;
			locks_++;
		} else {
			lock_left_ = 0;
		}
	}
	bool beam_locked() const { return lock_left_ > 0; }
	int beam_group() const { return grp_; }

	// Diagnostics: with keep_aec_out(true), the per-mic AEC outputs (time
	// domain), n x 4 interleaved, fetched after each process() call.
	void keep_aec_out(bool k) { keep_aec_ = k; }
	void aec_out(float *a4, int n) {
		for (int i = 0; i < n; i++)
			for (int c = 0; c < kMics; c++) {
				float v = 0;
				if (aprime_ >= N * kMics && !aout_[c].empty()) {
					v = aout_[c].front();
					aout_[c].pop_front();
				} else {
					aprime_++;
				}
				a4[i * kMics + c] = v;
			}
	}

	// since the last call: beam groups chosen, the AEC's echo reduction over
	// the frames with playback, share of frames each stage adapted on
	std::string status() {
		char b[600];
		int o = snprintf(b, sizeof b, "beam groups");
		long tot = 0;
		for (long v : grp_hist_)
			tot += v;
		for (int g = 0; g < kBeams; g++)
			o += snprintf(b + o, sizeof b - o, " %d:%.0f%%", g, 100.0 * grp_hist_[g] / std::max(1L, tot));
		snprintf(b + o, sizeof b - o,
			 "; AEC %s, mic/residual while playing %.1f dB, AEC adapting %.0f%%, ARA %.0f%% of %ld frames",
			 trained_s_ < p_.aec_train_s ? "training" : "steady",
			 10 * std::log10((st_mic_ + 1e-20) / (st_err_ + 1e-20)), 100.0 * st_aec_ / std::max(1L, tot),
			 100.0 * st_ara_ / std::max(1L, tot), tot);
		o = (int)strlen(b);
		o += snprintf(b + o, sizeof b - o, "; leak");
		for (int c = 0; c < kMics; c++)
			o += snprintf(b + o, sizeof b - o, " %.3f", vss_[c].leak);
		snprintf(b + o, sizeof b - o, "; beam locks %ld, locked %.0f%%", locks_,
			 100.0 * locked_frames_ / std::max(1L, tot));
		locks_ = locked_frames_ = 0;
		std::fill(std::begin(grp_hist_), std::end(grp_hist_), 0);
		st_mic_ = st_err_ = 0;
		st_aec_ = st_ara_ = 0;
		return b;
	}

      private:
	// second-order high-pass (RBJ biquad, Q = 1/sqrt 2)
	struct Biquad {
		double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, x1 = 0, x2 = 0, y1 = 0, y2 = 0;
		static Biquad highpass(double fc, double fs) {
			Biquad q;
			const double w = 2 * M_PI * fc / fs, c = std::cos(w), al = std::sin(w) * M_SQRT1_2, a0 = 1 + al;
			q.b0 = (1 + c) / 2 / a0, q.b1 = -(1 + c) / a0, q.b2 = q.b0, q.a1 = -2 * c / a0, q.a2 = (1 - al) / a0;
			return q;
		}
		float run(float x) {
			const double y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
			x2 = x1, x1 = x, y2 = y1, y1 = y;
			return (float)y;
		}
	};

	// Per-mic step-size control: Valin's estimate of the optimal NLMS step
	// ("On adjusting the learning rate in frequency domain echo cancellation
	// with double-talk", 2007; what Speex's MDF canceller uses). The best
	// step in bin k is the share of the residual that is still echo, about
	// leak * |Y_k|^2 / |E_k|^2, where leak (the fraction of the echo
	// estimate the filter still misses) is learned from how residual power
	// follows echo-estimate power. A talker raises |E|^2, so the step falls.
	struct Vss {
		std::vector<float> eh, yh;  // smoothed |E|^2 and |Y|^2 spectra
		double pey = 0, pyy = 1, leak = 0.5;
		double adapt_sum = 0;
		bool adapted = false;
		double davg1 = 0, davg2 = 0, dvar1 = 0, dvar2 = 0;  // fg-vs-bg error statistics
	};

	Params p_;
	float win_[N];
	Biquad hpf_[kMics + 1];
	std::vector<float> hist_[kMics + 1], ola_, aola_[kMics];
	std::deque<float> in_[kMics + 1], out_, aout_[kMics];
	bool keep_aec_ = false;
	int prime_ = 0, aprime_ = 0;
	// AEC: reference spectra ring [tap][bin] (newest at xpos_), their powers
	// and the per-bin power sum over the ring; filters [mic][tap][bin]
	std::vector<std::vector<cf>> xh_, w_aec_[kMics], wf_aec_[kMics];
	std::vector<std::vector<float>> xp_;
	std::vector<float> xsum_;
	float delta_ = 1;
	int xpos_ = 0;
	Vss vss_[kMics];
	double trained_s_ = 0;
	// beams
	std::vector<cf> w_[kBeams];                    // [bin * kMics + mic], applied as sum conj(w) x
	std::vector<std::vector<cf>> ybuf_[kBeams];    // beam outputs, last `taps` frames (ring)
	std::vector<std::vector<cf>> g_[kBeams][2];    // ARA filters [ref][tap][bin]
	cf E_[kBeams][K];                              // ARA outputs, this frame
	int pos_ = 0;
	double pf_[kBeams] = {}, pn_[kBeams], share_[kBeams] = {1, 1, 1, 1, 1, 1, 1, 1};
	bool init_ = false;
	int grp_ = 0, hold_ = 0;
	long lock_left_ = 0;                           // frames the beam lock still holds (0: unlocked)
	long locks_ = 0, locked_frames_ = 0;           // for status()
	// GBM score of the group of 3 adjacent beams starting at g
	double group_score(int g) const {
		double s = 0;
		for (int j = 0; j < 3; j++)
			s += share_[(g + j) % kBeams];
		return s;
	}
	int best_group() const {
		int best = grp_;
		for (int g = 0; g < kBeams; g++)
			if (group_score(g) > group_score(best))
				best = g;
		return best;
	}
	long grp_hist_[kBeams] = {};
	double st_mic_ = 0, st_err_ = 0;
	long st_aec_ = 0, st_ara_ = 0;

	// --- FFT (radix 2, N points) ---
	std::vector<int> rev_;
	std::vector<cf> tw_;
	void build_fft() {
		rev_.resize(N);
		for (int i = 0, j = 0; i < N; i++) {
			rev_[i] = j;
			int bit = N >> 1;
			for (; j & bit; bit >>= 1)
				j ^= bit;
			j |= bit;
		}
		tw_.resize(N / 2);
		for (int i = 0; i < N / 2; i++)
			tw_[i] = std::polar(1.0f, (float)(-2 * M_PI * i / N));
	}
	void fft(cf *a, bool inv) const {
		for (int i = 0; i < N; i++)
			if (i < rev_[i])
				std::swap(a[i], a[rev_[i]]);
		for (int len = 2; len <= N; len <<= 1)
			for (int i = 0; i < N; i += len)
				for (int j = 0; j < len / 2; j++) {
					cf w = tw_[j * (N / len)];
					if (inv)
						w = std::conj(w);
					cf u = a[i + j], v = a[i + j + len / 2] * w;
					a[i + j] = u + v;
					a[i + j + len / 2] = u - v;
				}
	}
	// windowed analysis of channel c's next hop into X (K bins)
	void analyse(int c, cf *X) {
		std::vector<float> &h = hist_[c];
		std::move(h.begin() + HOP, h.end(), h.begin());
		for (int i = 0; i < HOP; i++) {
			h[N - HOP + i] = in_[c].front();
			in_[c].pop_front();
		}
		cf a[N];
		for (int i = 0; i < N; i++)
			a[i] = cf(h[i] * win_[i], 0);
		fft(a, false);
		std::copy(a, a + K, X);
	}
	// windowed synthesis of K bins, overlap-added into ola; the finished hop
	// goes to frame
	void synthesise(const cf *Y, std::vector<float> &ola, float *frame) {
		cf a[N];
		for (int k = 0; k < K; k++) {
			a[k] = Y[k];
			if (k > 0 && k < N / 2)
				a[N - k] = std::conj(Y[k]);
		}
		fft(a, true);
		for (int i = 0; i < N; i++)
			ola[i] += a[i].real() / N * win_[i];
		std::copy(ola.begin(), ola.begin() + HOP, frame);
		std::move(ola.begin() + HOP, ola.end(), ola.begin());
		std::fill(ola.end() - HOP, ola.end(), 0.0f);
	}

	// Superdirective (MVDR against spherically diffuse noise, diagonally
	// loaded) beams towards azimuths b * 45 deg, in the plane of the ring.
	void design_beams() {
		double mx[kMics], my[kMics];
		for (int m = 0; m < kMics; m++) {
			mx[m] = kRadius * std::cos(m * M_PI / 2);
			my[m] = kRadius * std::sin(m * M_PI / 2);
		}
		for (int b = 0; b < kBeams; b++) {
			w_[b].assign(K * kMics, cf(0.25f, 0));
			const double th = b * M_PI / 4;
			for (int k = 1; k < K; k++) {
				const double om = 2 * M_PI * k * kRate / N;
				// steering: a mic nearer the source hears it earlier (phase lead)
				std::complex<double> d[kMics];
				for (int m = 0; m < kMics; m++)
					d[m] = std::polar(1.0, om * (mx[m] * std::cos(th) + my[m] * std::sin(th)) / kC);
				// Gamma + loading, 4x4 real symmetric
				double A[kMics][kMics];
				for (int i = 0; i < kMics; i++)
					for (int j = 0; j < kMics; j++) {
						const double r = std::hypot(mx[i] - mx[j], my[i] - my[j]), x = om * r / kC;
						A[i][j] = (i == j ? 1.0 + p_.loading : (x < 1e-9 ? 1.0 : std::sin(x) / x));
					}
				// solve Gamma v = d (Gauss-Jordan, complex rhs)
				std::complex<double> v[kMics];
				std::copy(d, d + kMics, v);
				for (int c = 0; c < kMics; c++) {
					int piv = c;
					for (int r = c + 1; r < kMics; r++)
						if (std::fabs(A[r][c]) > std::fabs(A[piv][c]))
							piv = r;
					for (int j = 0; j < kMics; j++)
						std::swap(A[c][j], A[piv][j]);
					std::swap(v[c], v[piv]);
					for (int r = 0; r < kMics; r++) {
						if (r == c)
							continue;
						const double f = A[r][c] / A[c][c];
						for (int j = 0; j < kMics; j++)
							A[r][j] -= f * A[c][j];
						v[r] -= f * v[c];
					}
				}
				std::complex<double> den = 0;
				for (int m = 0; m < kMics; m++) {
					v[m] /= A[m][m];
					den += std::conj(d[m]) * v[m];
				}
				for (int m = 0; m < kMics; m++)
					w_[b][k * kMics + m] = cf(v[m] / den);  // w^H d = 1
			}
		}
	}

	// AEC on mic c: X (the mic's spectrum) in, the residual out, in place.
	// far: the reference is playing (sxx: its power this frame). Returns
	// whether the filter adapted.
	bool aec_mic(int c, cf *X, bool far, double sxx) {
		const int L = p_.aec_taps;
		Vss &v = vss_[c];
		// two filters (as Speex's MDF): the background filter w adapts; the
		// foreground filter wf makes the output and feeds the step-size
		// statistics. bg is copied to fg when it has been clearly better, and
		// reset from fg when it has been clearly worse (a talker knocked it
		// off): without this, a disturbed filter echoes the talker into its
		// own estimate, residual and estimate correlate, the leak estimate
		// jumps towards 1 and the step grows instead of shrinking
		cf Yb[K] = {}, Yf[K] = {}, Eb[K];
		for (int l = 0; l < L; l++) {
			const std::vector<cf> &x = xh_[(xpos_ - l + L) % L];
			const std::vector<cf> &w = w_aec_[c][l], &wf = wf_aec_[c][l];
			for (int k = 0; k < K; k++) {
				Yb[k] += w[k] * x[k];
				Yf[k] += wf[k] * x[k];
			}
		}
		double sbb = 0, sff = 0, dbf = 0, smm = 0;
		for (int k = 0; k < K; k++) {
			smm += std::norm(X[k]);
			Eb[k] = X[k] - Yb[k];
			sbb += std::norm(Eb[k]);
			sff += std::norm(X[k] - Yf[k]);
			dbf += std::norm(Yf[k] - Yb[k]);
		}
		if (far) {
			dbf += 1e-9 * N;
			const double d = sff - sbb;
			v.davg1 = 0.6 * v.davg1 + 0.4 * d;
			v.davg2 = 0.85 * v.davg2 + 0.15 * d;
			v.dvar1 = 0.36 * v.dvar1 + 0.16 * sff * dbf;
			v.dvar2 = 0.7225 * v.dvar2 + 0.0225 * sff * dbf;
			if (d * std::fabs(d) > sff * dbf || v.davg1 * std::fabs(v.davg1) > 0.5 * v.dvar1 ||
			    v.davg2 * std::fabs(v.davg2) > 0.25 * v.dvar2) {
				wf_aec_[c] = w_aec_[c];
				std::copy(Yb, Yb + K, Yf);
				v.davg1 = v.davg2 = v.dvar1 = v.dvar2 = 0;
			} else if (-d * std::fabs(d) > 4 * sff * dbf || -v.davg1 * std::fabs(v.davg1) > 4 * v.dvar1 ||
				   -v.davg2 * std::fabs(v.davg2) > 4 * v.dvar2) {
				w_aec_[c] = wf_aec_[c];
				for (int k = 0; k < K; k++)
					Eb[k] = X[k] - Yf[k];
				v.davg1 = v.davg2 = v.dvar1 = v.dvar2 = 0;
			}
		}
		// output and statistics from the foreground filter
		cf Xm[K];
		std::copy(X, X + K, Xm);
		double see = 0, syy = 0, pey = 0, pyy = 0;
		const float ss = 0.35f / L;  // smoothing of the step-size spectra
		for (int k = 0; k < K; k++) {
			X[k] -= Yf[k];
			const float e2 = std::norm(X[k]), y2 = std::norm(Yf[k]);
			see += e2, syy += y2;
			const float de = e2 - v.eh[k], dy = y2 - v.yh[k];
			pey += de * dy, pyy += dy * dy;
			v.eh[k] = (1 - ss) * v.eh[k] + ss * e2;
			v.yh[k] = (1 - ss) * v.yh[k] + ss * y2;
		}
		// Guards. The canceller never makes a mic much louder: a residual
		// 10 dB above the mic means the estimate is wrong (the mute switch
		// cut the mics, something covers one, or the filter is off), so the
		// mic passes unchanged while the filter catches up. (At 0 dB the guard
		// fires on ordinary frames at low echo levels and passes their echo:
		// 19/78 wake words instead of 29; at 6 dB 28, at 10 dB 29.) And no learning from a mic
		// that is off: the mute switch cuts the mics' power, and the filter
		// would learn that the echo has gone (below about -90 dBFS here; the
		// floor of a live mic is about -52 dBFS after the +12 dB).
		const bool dead = smm < 1e-9 * 0.25 * N * N;
		if (dead || see > 10 * smm)
			std::copy(Xm, Xm + K, X);
		if (!far || dead)
			return false;
		st_mic_ += smm;
		st_err_ += std::min(see, smm);
		// leak, averaged faster while the echo estimate dominates the residual
		const double beta0 = 2.0 * HOP / kRate, beta_max = 0.5 * HOP / kRate;
		// and held while the residual is well above the echo estimate itself
		// (a talker dominates: residual and echo-estimate powers then co-vary
		// by chance, and the estimate runs off towards 1). An echo-path change
		// alone leaves the residual at most ~2x the estimate, so the leak
		// still rises then and the filter re-adapts.
		const double alpha =
			see > 10 * std::max(v.leak, 0.2) * syy ? 0 : std::min(beta_max, beta0 * syy / (see + 1e-20));
		v.pey = (1 - alpha) * v.pey + alpha * pey;
		v.pyy = std::max(1e-12, (1 - alpha) * v.pyy + alpha * pyy);
		v.pey = std::max(v.pey, 0.005 * v.pyy);  // never "fully converged"
		v.leak = std::min(1.0, v.pey / v.pyy);
		// broadband residual-to-error ratio: a floor under each bin's own estimate
		const double rer = std::min(0.5, (1e-4 * sxx + 3 * v.leak * syy) / (see + 1e-20));
		const float mu_max = trained_s_ < p_.aec_train_s ? p_.aec_mu_train : p_.aec_mu;
		float mu[K];
		if (p_.aec_fixed_mu > 0) {
			std::fill(mu, mu + K, p_.aec_fixed_mu);
		} else if (!v.adapted) {
			// until the filter holds a first echo estimate: a plain step, cut
			// while the residual outweighs the reference
			const float r = mu_max * 0.5f * (float)std::min(1.0, sxx / (see + 1e-20));
			std::fill(mu, mu + K, r);
			v.adapt_sum += r;
			v.adapted = v.adapt_sum > L && v.leak > 0.03;
		} else {
			for (int k = 0; k < K; k++) {
				const float e = v.eh[k] + 1e-12f;
				float r = std::min((float)v.leak * v.yh[k], 0.5f * e);
				r = 0.7f * r + 0.3f * (float)rer * e;
				mu[k] = std::min(mu_max, 2 * mu_max * r / e);  // r/e = 0.5: the full step
			}
		}
		// NLMS, normalised by the reference power over the filter's span, plus
		// a regulariser: 10 % of the mean bin power (bins the reference barely
		// feeds, like a speech reference's top octave, would otherwise take
		// steps of |E|/|x| and blow up on the next loud frame) and an absolute
		// floor near -80 dBFS
		for (int k = 0; k < K; k++)
			mu[k] /= xsum_[k] + delta_;
		for (int l = 0; l < L; l++) {
			const std::vector<cf> &x = xh_[(xpos_ - l + L) % L];
			std::vector<cf> &w = w_aec_[c][l];
			for (int k = 0; k < K; k++)
				w[k] += mu[k] * Eb[k] * std::conj(x[k]);
		}
		return true;
	}

	void hop(float *frame) {
		cf X[kMics][K], R[K];
		for (int c = 0; c < kMics; c++)
			analyse(c, X[c]);
		analyse(kMics, R);

		// --- AEC ---
		const int L = p_.aec_taps;
		xpos_ = (xpos_ + 1) % L;
		double sxx = 0;
		for (int k = 0; k < K; k++) {
			const float p = std::norm(R[k]);
			xp_[xpos_][k] = p;
			xh_[xpos_][k] = R[k];
			sxx += p;
		}
		// summed afresh each frame: a running sum (add new, subtract oldest)
		// drifts in float after loud passages, and an underestimate here
		// makes the NLMS step explode
		std::fill(xsum_.begin(), xsum_.end(), 0.0f);
		for (int l = 0; l < L; l++)
			for (int k = 0; k < K; k++)
				xsum_[k] += xp_[l][k];
		double xmean = 0;
		for (int k = 0; k < K; k++)
			xmean += xsum_[k];
		delta_ = (float)(p_.aec_reg * xmean / K + L * N * 1e-8);
		// "AEC only when a reference is present": above about -90 dBFS
		const bool far = sxx > 1e-7 * N;
		double smm = 0, see = 0;
		bool adapted = false;
		for (int c = 0; c < kMics; c++) {
			for (int k = 0; k < K; k++)
				smm += std::norm(X[c][k]);
			if (p_.aec)
				adapted |= aec_mic(c, X[c], far, sxx);
			for (int k = 0; k < K; k++)
				see += std::norm(X[c][k]);
			if (keep_aec_) {
				float a[HOP];
				synthesise(X[c], aola_[c], a);
				aout_[c].insert(aout_[c].end(), a, a + HOP);
			}
		}
		if (far)
			trained_s_ += HOP / kRate;
		st_aec_ += adapted;
		// the device's own sound only: playing, and the AEC took >= 10 dB off
		// the mics (a talker keeps the residual near the mic level)
		const bool echo_only = far && p_.aec && see < 0.1 * smm;

		// --- FBF: fixed beams into the ring of the last `taps` frames ---
		const int T = p_.taps;
		pos_ = (pos_ + 1) % T;
		for (int b = 0; b < kBeams; b++) {
			std::vector<cf> &y = ybuf_[b][pos_];
			for (int k = 0; k < K; k++) {
				cf acc = 0;
				for (int m = 0; m < kMics; m++)
					acc += std::conj(w_[b][k * kMics + m]) * X[m][k];
				y[k] = acc;
			}
		}

		// --- ARA per target beam ---
		const int k0 = 4, k1 = 112;  // 250 Hz .. 7 kHz
		st_ara_ += p_.ara && echo_only;
		for (int b = 0; b < kBeams; b++) {
			std::copy(ybuf_[b][pos_].begin(), ybuf_[b][pos_].end(), E_[b]);
			if (!p_.ara)
				continue;
			const int ref[2] = {(b + 2) % kBeams, (b + 4) % kBeams};
			cf est[K] = {};
			float pw[K] = {};
			for (int r = 0; r < 2; r++)
				for (int l = 0; l < T; l++) {
					const std::vector<cf> &x = ybuf_[ref[r]][(pos_ - l + T) % T];
					const std::vector<cf> &g = g_[b][r][l];
					for (int k = k0; k < k1; k++) {
						est[k] += std::conj(g[k]) * x[k];
						pw[k] += std::norm(x[k]);
					}
				}
			for (int k = k0; k < k1; k++)
				E_[b][k] -= est[k];
			if (!echo_only)
				continue;
			float step[K];
			for (int k = k0; k < k1; k++)
				step[k] = p_.mu / (pw[k] + 1e-9f);
			for (int r = 0; r < 2; r++)
				for (int l = 0; l < T; l++) {
					const std::vector<cf> &x = ybuf_[ref[r]][(pos_ - l + T) % T];
					std::vector<cf> &g = g_[b][r][l];
					for (int k = k0; k < k1; k++)
						g[k] = g[k] * (1 - p_.leak) + step[k] * x[k] * std::conj(E_[b][k]);
				}
		}

		// --- GBM: beam-group selection ---
		// Per beam, 500..4500 Hz power of the fixed beam (before ARA) and a
		// slow floor (follows drops, rises ~1 dB/s). On frames where some
		// beam is >= 6 dB over its floor and that are not echo-only (the
		// choice would chase the speaker), each beam scores its share of the
		// power across all beams (loudness cancels: this is the direction of
		// the active source), smoothed over ~0.3 s; the group of 3 adjacent
		// beams with the highest score wins, hold 12 frames as Fire OS. Margin
		// 5 %: shares differ little between neighbouring groups with beams
		// this wide (Fire OS's 1.26 is on SNR).
		double pw[kBeams], tot = 0;
		bool active = false;
		for (int b = 0; b < kBeams; b++) {
			const std::vector<cf> &y = ybuf_[b][pos_];
			pw[b] = 0;
			for (int k = 8; k <= 72; k++)
				pw[b] += std::norm(y[k]);
			tot += pw[b];
			pf_[b] = init_ ? 0.75 * pf_[b] + 0.25 * pw[b] : pw[b];
			if (!init_)
				pn_[b] = pw[b] + 1e-12;
			pn_[b] = pf_[b] < pn_[b] ? pf_[b] + 1e-12 : pn_[b] * 1.0018;
			active = active || pf_[b] > 4 * pn_[b];
		}
		init_ = true;
		if (active && !echo_only && tot > 0)
			for (int b = 0; b < kBeams; b++)
				share_[b] = 0.97 * share_[b] + 0.03 * pw[b] / tot;
		// the shares keep updating while locked, so an unlock resumes from the
		// current scene rather than from the moment of the lock
		if (lock_left_ > 0) {
			lock_left_--;
			locked_frames_++;
		} else {
			const int best = best_group();
			if (++hold_ >= 12 && best != grp_ && group_score(best) > 1.05 * group_score(grp_)) {
				grp_ = best;
				hold_ = 0;
			}
		}
		grp_hist_[grp_]++;

		// --- output: the chosen beam (or the group mean) ---
		cf O[K];
		const int c = p_.fixed_beam >= 0 ? p_.fixed_beam : (grp_ + 1) % kBeams;
		for (int k = 0; k < K; k++)
			O[k] = p_.merge && p_.fixed_beam < 0
				       ? (E_[grp_][k] + E_[(grp_ + 1) % kBeams][k] + E_[(grp_ + 2) % kBeams][k]) / 3.0f
				       : E_[c][k];
		synthesise(O, ola_, frame);
	}
};
