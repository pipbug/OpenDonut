// Spatial echo canceller for the Echo Dot 3: removes the device's own sound
// from mic 0 using mics 1..3.
//
// The speaker sits in the middle of the mic ring, so its sound (including the
// part a linear echo canceller cannot model: speaker distortion, enclosure
// buzz, the amp's limiter) reaches all four mics through short, fixed,
// near-field paths, while a talker across the room is far-field. A
// multichannel Wiener filter that predicts mic 0 from mics 1..3 while only
// the device is playing therefore cancels its echo by 22..28 dB and a far
// talker by only ~8 dB [measured 2026-12-03, HANDOFF.md 8d]:
//
//     y(n) = m0(n - D) - sum_{c=1..3} sum_{k=0..L-1} h_c(k) m_c(n - k)
//
// Learning runs on the device: while the caller says the far end is playing
// and nobody talks (gate), cross-spectra of the four mics are accumulated with
// exponential forgetting (half-life kHalfLife); solve_async() turns a snapshot
// of them into correlations and solves the block-Toeplitz normal equations
// (autocorrelation method, Cholesky) on a worker thread - ~10^7 flops, too
// slow for the 10 ms audio loop - and process() swaps the new filter in. The
// filter is saved so a reboot starts converged.

#pragma once

#include <atomic>
#include <cmath>
#include <complex>
#include <cstdio>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <string>
#include <thread>
#include <vector>

class SpatialCanceller {
      public:
	static constexpr int kCh = 3;          // reference mics 1..3
	static constexpr int L = 128;          // taps per mic (8 ms)
	static constexpr int D = 64;           // look-ahead on mics 1..3 (output delay, 4 ms)
	static constexpr int N = 1024;         // learning window
	static constexpr int F = 2048;         // FFT size (zero-padded window: linear correlation)
	static constexpr int HOP = 640;        // learning hop (40 ms)
	static constexpr double kHalfLife = 300.0;  // s of gated audio (default)
	void set_half_life(double s) { half_life_ = s; }

	SpatialCanceller() : S_(kPairs, std::vector<std::complex<double>>(F / 2 + 1)) {
		for (auto &v : ch_)
			v.assign(2 * kHist, 0.0f);
		for (auto &v : h_)
			for (float &x : v)
				x = 0;
		build_fft();
	}

	~SpatialCanceller() {
		if (worker_.joinable())
			worker_.join();
	}

	// One block of interleaved 4-channel audio in, n samples of y out (delayed
	// by D). learn: this block is echo only (far end playing, nobody talking).
	void process(const float *m4, int n, float *y, bool learn) {
		if (ready_.load(std::memory_order_acquire)) {  // a solve finished: take its filter
			worker_.join();
			std::copy(&next_[0][0], &next_[0][0] + kCh * L, &h_[0][0]);
			have_ = true;
			ready_.store(false, std::memory_order_relaxed);
			busy_ = false;
			solved_++;
		}
		for (int i = 0; i < n; i++) {
			// each channel is a ring mirrored at +kHist, so the newest L samples
			// are contiguous behind cur(c)
			for (int c = 0; c < 4; c++)
				ch_[c][pos_] = ch_[c][pos_ + kHist] = m4[i * 4 + c];
			// y for sample (now - D): m0 delayed by D minus the filtered mics 1..3
			float acc = cur(0)[-D];
			if (have_) {
				for (int c = 0; c < kCh; c++) {
					const float *hc = h_[c], *x = cur(c + 1);
					float a = 0;
					for (int k = 0; k < L; k++)
						a += hc[k] * x[-k];
					acc -= a;
				}
			}
			y[i] = acc;
			pos_ = (pos_ + 1) % kHist;
			if (learn && ++since_ >= HOP) {
				since_ = 0;
				accumulate();
			}
		}
	}

	// Start a re-solve from what has been learned (false: too little learned,
	// or the previous solve still runs). The result is used from the next process().
	bool solve_async() {
		if (busy_ || frames_ < 200)  // ~8 s of gated audio
			return false;
		busy_ = true;
		auto snap = S_;
		worker_ = std::thread([this, snap = std::move(snap)]() {
			// the audio thread may run SCHED_FIFO: the solve must not compete with it
			sched_param sp{};
			pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
			if (compute(snap))
				ready_.store(true, std::memory_order_release);
			else
				failed_.store(true, std::memory_order_release);
		});
		return true;
	}
	// a failed solve (not positive definite) frees the worker for the next try
	void reap_failed() {
		if (failed_.load(std::memory_order_acquire)) {
			worker_.join();
			failed_.store(false, std::memory_order_relaxed);
			busy_ = false;
		}
	}
	// synchronous, for --replay tests and shutdown
	void wait() {
		if (worker_.joinable()) {
			worker_.join();
			if (ready_.load()) {
				std::copy(&next_[0][0], &next_[0][0] + kCh * L, &h_[0][0]);
				have_ = true;
				solved_++;
			}
			ready_.store(false);
			failed_.store(false);
			busy_ = false;
		}
	}
	long solved() const { return solved_; }

      private:
	bool compute(const std::vector<std::vector<std::complex<double>>> &S) {
		std::vector<std::vector<double>> cc(kPairs);
		for (int p = 0; p < kPairs; p++)
			cc[p] = inverse(S[p]);  // cc[p][tau mod F] = sum_t a(t + tau) b(t)
		const int K = kCh * L;
		std::vector<double> R((size_t)K * K), b(K);
		for (int c1 = 0; c1 < kCh; c1++)
			for (int c2 = 0; c2 < kCh; c2++) {
				const auto &x = cc[pair(c1 + 1, c2 + 1)];
				for (int k1 = 0; k1 < L; k1++)
					for (int k2 = 0; k2 < L; k2++)
						R[(size_t)(c1 * L + k1) * K + c2 * L + k2] = x[((k2 - k1) % F + F) % F];
			}
		for (int c = 0; c < kCh; c++) {
			const auto &x = cc[pair(0, c + 1)];
			for (int k = 0; k < L; k++)
				b[c * L + k] = x[((k - D) % F + F) % F];
		}
		double tr = 0;
		for (int i = 0; i < K; i++)
			tr += R[(size_t)i * K + i];
		for (int i = 0; i < K; i++)
			R[(size_t)i * K + i] += 1e-3 * tr / K;  // ridge: ~-30 dB below the mean power
		if (!cholesky_solve(R, b, K))
			return false;
		for (int c = 0; c < kCh; c++)
			for (int k = 0; k < L; k++)
				next_[c][k] = (float)b[c * L + k];
		return true;
	}

      public:
	bool save(const std::string &path) const {
		std::string tmp = path + ".tmp";
		FILE *f = fopen(tmp.c_str(), "wb");
		if (!f)
			return false;
		const uint32_t magic = 0x53444e44, ver = 1;  // "DNDS"
		bool ok = fwrite(&magic, 4, 1, f) == 1 && fwrite(&ver, 4, 1, f) == 1 &&
			  fwrite(h_, sizeof h_, 1, f) == 1;
		ok = fclose(f) == 0 && ok;
		return ok && rename(tmp.c_str(), path.c_str()) == 0;
	}
	bool load(const std::string &path) {
		FILE *f = fopen(path.c_str(), "rb");
		if (!f)
			return false;
		uint32_t magic = 0, ver = 0;
		float h[kCh][L];
		bool ok = fread(&magic, 4, 1, f) == 1 && fread(&ver, 4, 1, f) == 1 && magic == 0x53444e44 &&
			  ver == 1 && fread(h, sizeof h, 1, f) == 1;
		fclose(f);
		if (!ok)
			return false;
		for (int c = 0; c < kCh; c++)
			for (int k = 0; k < L; k++)
				h_[c][k] = std::isfinite(h[c][k]) ? h[c][k] : 0;
		have_ = true;
		return true;
	}
	bool converged() const { return have_; }
	long learned_frames() const { return frames_; }

      private:
	double half_life_ = kHalfLife;
	static constexpr int kHist = N + 8;    // ring length per channel (>= N, > L + D)
	// cross-spectra kept: (0,c) for c = 1..3 and (c1,c2) for c1,c2 = 1..3
	static constexpr int kPairs = 3 + 9;
	static int pair(int a, int b) { return a == 0 ? b - 1 : 3 + (a - 1) * 3 + (b - 1); }

	// the newest sample of channel c (valid back to index -(kHist - 1))
	const float *cur(int c) const { return &ch_[c][pos_ + kHist]; }

	void accumulate() {
		// called after pos_ advanced: the newest sample is at ch_[c][pos_ + kHist - 1]
		std::vector<std::complex<double>> X[4];
		for (int c = 0; c < 4; c++) {
			std::vector<std::complex<double>> x(F);
			const float *newest = &ch_[c][pos_ + kHist - 1];
			for (int t = 0; t < N; t++)
				x[t] = newest[t - (N - 1)];  // oldest first
			fft(x, false);
			X[c] = std::move(x);
		}
		// (0,b) and (a,b) for a,b = 1..3: S_ab += X_a conj(X_b)
		const double lam = std::pow(0.5, (double)HOP / 16000 / half_life_), w = (double)HOP / N;
		for (int a = 0; a < 4; a++)
			for (int b = 1; b < 4; b++) {
				auto &s = S_[pair(a, b)];
				for (int f = 0; f <= F / 2; f++)
					s[f] = lam * s[f] + w * X[a][f] * std::conj(X[b][f]);
			}
		frames_++;
	}

	std::vector<double> inverse(const std::vector<std::complex<double>> &s) const {
		std::vector<std::complex<double>> x(F);
		for (int f = 0; f <= F / 2; f++)
			x[f] = s[f];
		for (int f = 1; f < F / 2; f++)
			x[F - f] = std::conj(s[f]);
		fft(x, true);
		std::vector<double> r(F);
		for (int i = 0; i < F; i++)
			r[i] = x[i].real() / F;
		return r;
	}

	// iterative radix-2 FFT, twiddles precomputed
	void build_fft() {
		tw_.resize(F / 2);
		for (int i = 0; i < F / 2; i++)
			tw_[i] = std::polar(1.0, -2 * M_PI * i / F);
		rev_.resize(F);
		int bits = 0;
		while ((1 << bits) < F)
			bits++;
		for (int i = 0; i < F; i++) {
			int r = 0;
			for (int b = 0; b < bits; b++)
				r |= ((i >> b) & 1) << (bits - 1 - b);
			rev_[i] = r;
		}
	}
	void fft(std::vector<std::complex<double>> &x, bool inv) const {
		for (int i = 0; i < F; i++)
			if (i < rev_[i])
				std::swap(x[i], x[rev_[i]]);
		for (int len = 2; len <= F; len <<= 1) {
			int step = F / len;
			for (int i = 0; i < F; i += len)
				for (int j = 0; j < len / 2; j++) {
					std::complex<double> w = inv ? std::conj(tw_[j * step]) : tw_[j * step];
					std::complex<double> u = x[i + j], v = x[i + j + len / 2] * w;
					x[i + j] = u + v;
					x[i + j + len / 2] = u - v;
				}
		}
	}

	static bool cholesky_solve(std::vector<double> &A, std::vector<double> &b, int n) {
		for (int j = 0; j < n; j++) {
			double s = A[(size_t)j * n + j];
			for (int k = 0; k < j; k++)
				s -= A[(size_t)j * n + k] * A[(size_t)j * n + k];
			if (s <= 0)
				return false;
			double d = std::sqrt(s);
			A[(size_t)j * n + j] = d;
			for (int i = j + 1; i < n; i++) {
				double t = A[(size_t)i * n + j];
				for (int k = 0; k < j; k++)
					t -= A[(size_t)i * n + k] * A[(size_t)j * n + k];
				A[(size_t)i * n + j] = t / d;
			}
		}
		for (int i = 0; i < n; i++) {  // L z = b
			double t = b[i];
			for (int k = 0; k < i; k++)
				t -= A[(size_t)i * n + k] * b[k];
			b[i] = t / A[(size_t)i * n + i];
		}
		for (int i = n - 1; i >= 0; i--) {  // L^T x = z
			double t = b[i];
			for (int k = i + 1; k < n; k++)
				t -= A[(size_t)k * n + i] * b[k];
			b[i] = t / A[(size_t)i * n + i];
		}
		return true;
	}

	float h_[kCh][L], next_[kCh][L];
	bool have_ = false, busy_ = false;
	long solved_ = 0;
	std::thread worker_;
	std::atomic<bool> ready_{false}, failed_{false};
	std::vector<float> ch_[4];
	int pos_ = 0, since_ = 0;
	long frames_ = 0;
	std::vector<std::vector<std::complex<double>>> S_;
	std::vector<std::complex<double>> tw_;
	std::vector<int> rev_;
};
