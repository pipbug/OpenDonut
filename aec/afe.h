// Beamforming front end for the Echo Dot 3, after the structure of Fire OS's
// ASR path (its AFE.cfg, HANDOFF.md 8i): per-mic linear echo cancellation
// (done before this, AEC3 on all four mics), then in the subband domain
//
//   FBF  8 fixed beams around the mic ring (superdirective, designed here
//        from the geometry: 4 mics at 0/90/180/270 deg, radius 31 mm)
//   ARA  per target beam, an adaptive canceller whose references are the
//        beams at +90 and +180 deg (neighbours excluded, so a talker in the
//        target beam barely reaches them): removes what the AEC left of the
//        device's own sound, and noise, from the target beam
//   GBM  pick the group of 3 adjacent beams the active source is in (hold and
//        margin against flapping); output its centre beam
//
// No residual-echo suppressor: Fire OS's ASR path has none either, and on
// this board AEC3's suppressor costs wake words (HANDOFF.md 8c).
//
// STFT: 256-point, hop 128 (8 ms, as Fire OS), sqrt-Hann analysis and
// synthesis windows (periodic Hann at 50 % overlap sums to 1). Input and
// output in 10 ms blocks; a FIFO in each direction makes the latency fixed.

#pragma once

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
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
		double loading = 0.03;  // superdirective diagonal loading (white-noise-gain floor)
		int taps = 6;           // ARA taps per reference beam (8 ms each)
		float mu = 0.3f;        // ARA NLMS step
		float leak = 1e-4f;     // ARA leakage per frame
		bool ara = true;
		bool merge = false;     // output the mean of the group's 3 beams instead of its centre
		int fixed_beam = -1;    // >= 0: always output this beam (no selection)
	};

	explicit Afe(Params p) : p_(p) {
		build_fft();
		for (int i = 0; i < N; i++)
			win_[i] = (float)std::sqrt(0.5 - 0.5 * std::cos(2 * M_PI * i / N));
		design_beams();
		for (auto &h : hist_)
			h.assign(N, 0.0f);
		ola_.assign(N, 0.0f);
		for (int b = 0; b < kBeams; b++) {
			ybuf_[b].assign(p_.taps, std::vector<cf>(K));
			for (int r = 0; r < 2; r++)
				g_[b][r].assign(p_.taps, std::vector<cf>(K));
		}
	}

	// m4: kFrame x 4 interleaved (the AEC'd mics); out: n samples. Latency is
	// constant (N samples plus up to one hop of buffering).
	// adapt: this block is the device's own sound only (ARA may learn: with a
	// 62 mm ring the beams overlap at low frequencies, so an ARA that adapts
	// while someone talks cancels them). select: someone may be talking (the
	// beam choice may move; during echo-only blocks it would chase the echo).
	void process(const float *m4, int n, float *out, bool adapt = true, bool select = true) {
		adapt_ = adapt;
		select_ = select;
		for (int i = 0; i < n; i++)
			for (int c = 0; c < kMics; c++)
				in_[c].push_back(m4[i * kMics + c]);
		while ((int)in_[0].size() >= HOP) {
			float frame[HOP];
			hop(frame);
			out_.insert(out_.end(), frame, frame + HOP);
		}
		for (int i = 0; i < n; i++) {
			if (prime_ < N) {  // start-up: emit silence until the pipeline is full
				out[i] = 0;
				prime_++;
				continue;
			}
			if (out_.empty()) {
				out[i] = 0;
				continue;
			}
			out[i] = out_.front();
			out_.pop_front();
		}
	}

	int group() const { return grp_; }
	// fraction of frames each group was selected, since the last call
	std::string status() {
		char b[200];
		int o = snprintf(b, sizeof b, "beam groups");
		long tot = 0;
		for (long v : grp_hist_)
			tot += v;
		for (int g = 0; g < kBeams; g++)
			o += snprintf(b + o, sizeof b - o, " %d:%.0f%%", g, 100.0 * grp_hist_[g] / std::max(1L, tot));
		std::fill(std::begin(grp_hist_), std::end(grp_hist_), 0);
		return b;
	}

      private:
	Params p_;
	float win_[N];
	std::vector<float> hist_[kMics], ola_;
	std::deque<float> in_[kMics], out_;
	int prime_ = 0;
	std::vector<cf> w_[kBeams];                    // [bin * kMics + mic], applied as sum conj(w) x
	std::vector<std::vector<cf>> ybuf_[kBeams];    // beam outputs, last `taps` frames (ring)
	std::vector<std::vector<cf>> g_[kBeams][2];    // ARA filters [ref][tap][bin]
	int pos_ = 0;
	double pf_[kBeams] = {}, pn_[kBeams], share_[kBeams] = {1, 1, 1, 1, 1, 1, 1, 1};
	bool init_ = false;
	int grp_ = 0, hold_ = 0;
	bool adapt_ = true, select_ = true;
	long grp_hist_[kBeams] = {};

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
				double G[kMics][kMics];
				for (int i = 0; i < kMics; i++)
					for (int j = 0; j < kMics; j++) {
						const double r = std::hypot(mx[i] - mx[j], my[i] - my[j]), x = om * r / kC;
						G[i][j] = (i == j ? 1.0 + p_.loading : (x < 1e-9 ? 1.0 : std::sin(x) / x));
					}
				// solve G v = d (Gauss-Jordan, complex rhs)
				std::complex<double> v[kMics];
				double A[kMics][kMics];
				std::copy(&G[0][0], &G[0][0] + kMics * kMics, &A[0][0]);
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

	void hop(float *frame) {
		// analysis
		static thread_local std::vector<cf> X[kMics];
		for (int c = 0; c < kMics; c++) {
			std::vector<float> &h = hist_[c];
			std::move(h.begin() + HOP, h.end(), h.begin());
			for (int i = 0; i < HOP; i++) {
				h[N - HOP + i] = in_[c].front();
				in_[c].pop_front();
			}
			std::vector<cf> a(N);
			for (int i = 0; i < N; i++)
				a[i] = cf(h[i] * win_[i], 0);
			fft(a.data(), false);
			X[c].assign(a.begin(), a.begin() + K);
		}
		// fixed beams into the ring of the last `taps` frames
		pos_ = (pos_ + 1) % p_.taps;
		for (int b = 0; b < kBeams; b++) {
			std::vector<cf> &y = ybuf_[b][pos_];
			for (int k = 0; k < K; k++) {
				cf acc = 0;
				for (int m = 0; m < kMics; m++)
					acc += std::conj(w_[b][k * kMics + m]) * X[m][k];
				y[k] = acc;
			}
		}
		// ARA per target beam
		static thread_local std::vector<cf> E[kBeams];
		const int k0 = 4, k1 = 112;  // adapt 250 Hz .. 7 kHz
		for (int b = 0; b < kBeams; b++) {
			E[b] = ybuf_[b][pos_];
			if (!p_.ara)
				continue;
			const int ref[2] = {(b + 2) % kBeams, (b + 4) % kBeams};
			for (int k = k0; k < k1; k++) {
				cf est = 0;
				float pw = 0;
				for (int r = 0; r < 2; r++)
					for (int l = 0; l < p_.taps; l++) {
						const cf x = ybuf_[ref[r]][(pos_ - l + p_.taps) % p_.taps][k];
						est += std::conj(g_[b][r][l][k]) * x;
						pw += std::norm(x);
					}
				const cf e = E[b][k] - est;
				E[b][k] = e;
				if (!adapt_)
					continue;
				const float step = p_.mu / (pw + 1e-9f);
				for (int r = 0; r < 2; r++)
					for (int l = 0; l < p_.taps; l++) {
						const cf x = ybuf_[ref[r]][(pos_ - l + p_.taps) % p_.taps][k];
						cf &g = g_[b][r][l][k];
						g = g * (1 - p_.leak) + step * x * std::conj(e);
					}
			}
		}
		// beam-group selection. Per beam, 500..4500 Hz power of the fixed beam
		// (before ARA) and a slow floor (follows drops, rises ~1 dB/s). On
		// frames where some beam is >= 6 dB over its floor and the block may
		// hold a talker (select_), each beam scores its share of the power
		// across all beams (loudness cancels: this is the direction of the
		// active source), smoothed over ~0.3 s; the group of 3 adjacent beams
		// with the highest score wins, with hold and margin against flapping.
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
		if (active && select_ && tot > 0)
			for (int b = 0; b < kBeams; b++)
				share_[b] = 0.97 * share_[b] + 0.03 * pw[b] / tot;
		auto score = [&](int g) {
			double s = 0;
			for (int j = 0; j < 3; j++)
				s += share_[(g + j) % kBeams];
			return s;
		};
		int best = grp_;
		for (int g = 0; g < kBeams; g++)
			if (score(g) > score(best))
				best = g;
		if (++hold_ >= 12 && best != grp_ && score(best) > 1.05 * score(grp_)) {
			grp_ = best;
			hold_ = 0;
		}
		grp_hist_[grp_]++;
		// output: synthesis of the chosen beam (or the group mean)
		std::vector<cf> a(N);
		const int c = p_.fixed_beam >= 0 ? p_.fixed_beam : (grp_ + 1) % kBeams;
		for (int k = 0; k < K; k++) {
			cf v = E[c][k];
			if (p_.merge && p_.fixed_beam < 0)
				v = (E[grp_][k] + E[(grp_ + 1) % kBeams][k] + E[(grp_ + 2) % kBeams][k]) / 3.0f;
			a[k] = v;
			if (k > 0 && k < N / 2)
				a[N - k] = std::conj(v);
		}
		fft(a.data(), true);
		for (int i = 0; i < N; i++)
			ola_[i] += a[i].real() / N * win_[i];
		std::copy(ola_.begin(), ola_.begin() + HOP, frame);
		std::move(ola_.begin() + HOP, ola_.end(), ola_.begin());
		std::fill(ola_.end() - HOP, ola_.end(), 0.0f);
	}
};
