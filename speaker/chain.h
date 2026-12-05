// Speaker chain for the Echo Dot 3, after Fire OS's playback path (libasp.so
// with /vendor/etc/audio-algorithms/{StandAloneAAModules,EQ_50..EQ_100,
// MBCL}.cfg, HANDOFF.md 8n). Mono in, mono out, 48 kHz. In order:
//
//   AVL   automatic volume leveling, Fire OS's music profile: a slow
//         leveller that lifts quiet passages (2:1 upward compression below
//         -10 dB, at most +15 dB) and gates noise below -55 dB; attack 0.5 s,
//         release 10 s
//   EQ    a 2048-tap FIR per volume step (EQ_50, EQ_60 ... EQ_100): speaker
//         correction (mids 0.8..3 kHz cut 6..14 dB, top end +8..13 dB) plus a
//         bass boost that shrinks with volume (+13 dB at 80..150 Hz at 50 %,
//         +1 dB at 100 %). The coefficients are Amazon's tuning, so they are
//         not in this repository: tools/extract-speaker-eq.sh copies them out
//         of your own Fire OS backup, and without them the EQ is skipped
//   MBCL  multiband compressor/limiter: +5 dB in, a 4-band Linkwitz-Riley
//         crossover at 70 / 500 / 7500 Hz, per band a compressor and a peak
//         limiter (below 70 Hz squashed: the speaker cannot play it), then a
//         full-band peak limiter at -2 dBFS
//
// The levels and time constants are Fire OS's (MBCL.cfg, the AVL music
// curve); its configs give no compressor attack/release, so those are
// ordinary values (10 ms / 150 ms). Fire OS's MBCL "throttling" profiles
// (thermal/power) only lower the full-band limiter's input; not used.

#pragma once

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <string>
#include <vector>

namespace spk {

constexpr double kRate = 48000;

// ---- biquads (RBJ, transposed direct form II, double precision) ----
struct Biquad {
	double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
	static Biquad make(int type, double fc, double q, double fs) {
		// type 0 low-pass, 1 high-pass, 2 all-pass
		const double w = 2 * M_PI * fc / fs, c = std::cos(w), al = std::sin(w) / (2 * q), a0 = 1 + al;
		Biquad f;
		if (type == 0)
			f.b0 = (1 - c) / 2, f.b1 = 1 - c, f.b2 = (1 - c) / 2;
		else if (type == 1)
			f.b0 = (1 + c) / 2, f.b1 = -(1 + c), f.b2 = (1 + c) / 2;
		else
			f.b0 = 1 - al, f.b1 = -2 * c, f.b2 = 1 + al;
		f.b0 /= a0, f.b1 /= a0, f.b2 /= a0;
		f.a1 = -2 * c / a0, f.a2 = (1 - al) / a0;
		return f;
	}
	inline double run(double x) {
		const double y = b0 * x + z1;
		z1 = b1 * x - a1 * y + z2;
		z2 = b2 * x - a2 * y;
		return y;
	}
};

// 4th-order Linkwitz-Riley low/high pair: two Butterworth sections each. The
// pair sums to a 2nd-order all-pass at fc (Q 1/sqrt 2), so the other branches
// of the crossover tree get that all-pass to stay in phase.
struct LR4 {
	Biquad l1, l2, h1, h2;
	LR4(double fc, double fs) {
		l1 = l2 = Biquad::make(0, fc, M_SQRT1_2, fs);
		h1 = h2 = Biquad::make(1, fc, M_SQRT1_2, fs);
	}
	inline void run(double x, double &lo, double &hi) {
		lo = l2.run(l1.run(x));
		hi = h2.run(h1.run(x));
	}
};

inline double db2lin(double d) { return std::pow(10.0, d / 20); }
inline double lin2db(double v) { return 20 * std::log10(v + 1e-30); }

// one-pole coefficient for a time constant in seconds
inline double tc(double s, double fs) { return s <= 0 ? 0 : std::exp(-1.0 / (s * fs)); }

// ---- per-band compressor (downward, peak detector) ----
struct Compressor {
	double thresh, ratio, gain_min, att, rel, env = 0;
	Compressor(double thresh_db, double ratio_, double gain_min_db, double fs)
	    : thresh(thresh_db), ratio(ratio_), gain_min(gain_min_db), att(tc(0.010, fs)), rel(tc(0.150, fs)) {}
	inline double gain(double x) {  // linear gain for this sample
		const double a = std::fabs(x);
		env = a > env ? att * env + (1 - att) * a : rel * env + (1 - rel) * a;
		const double l = lin2db(env);
		if (l <= thresh)
			return 1;
		return db2lin(std::max(gain_min, (thresh - l) * (1 - 1 / ratio)));
	}
};

// ---- peak limiter: instant attack (no overshoot), exponential release ----
struct Limiter {
	double in_gain, thr, rel, g = 1;
	Limiter(double in_db, double thresh_db, double release_ms, double fs)
	    : in_gain(db2lin(in_db)), thr(db2lin(thresh_db)), rel(tc(release_ms / 1000, fs)) {}
	inline double run(double x) {
		x *= in_gain;
		const double a = std::fabs(x), want = a > thr ? thr / a : 1;
		g = want < g ? want : rel * g + (1 - rel) * want;
		return x * g;
	}
};

// ---- AVL, music profile ----
struct Avl {
	double lvl = 1e-10, g_db = 0, det, att, rel;
	explicit Avl(double fs) : det(tc(0.050, fs)), att(tc(0.5, fs)), rel(tc(10.0, fs)) {}
	static double target(double l) {
		// curve: above 0 dB ratio 1 (nothing), up-compression 2:1 below -10 dB,
		// capped at +15 dB, and below the -55 dB gate an expander (0.55)
		const double up_thr = -10, up_ratio = 2, gate = -55, gate_ratio = 0.55, max_gain = 15;
		double g = l < up_thr ? (up_thr - l) * (1 - 1 / up_ratio) : 0;
		if (l < gate)
			g -= (gate - l) * (1 / gate_ratio - 1);
		return std::max(-20.0, std::min(max_gain, g));
	}
	inline double gain(double x) {
		lvl = det * lvl + (1 - det) * x * x;
		const double t = target(10 * std::log10(lvl + 1e-30));
		g_db = t < g_db ? att * g_db + (1 - att) * t : rel * g_db + (1 - rel) * t;
		return db2lin(g_db);
	}
};

// ---- uniformly partitioned FIR convolution (overlap-save), block B ----
class Fir {
      public:
	static constexpr int B = 128, M = 2 * B;
	using cf = std::complex<float>;

	Fir() {
		rev_.resize(M);
		for (int i = 0, j = 0; i < M; i++) {
			rev_[i] = j;
			int bit = M >> 1;
			for (; j & bit; bit >>= 1)
				j ^= bit;
			j |= bit;
		}
		tw_.resize(M / 2);
		for (int i = 0; i < M / 2; i++)
			tw_[i] = std::polar(1.0f, (float)(-2 * M_PI * i / M));
		prev_.assign(B, 0.0f);
	}
	// set the filter bank (one impulse response per entry; all the same length)
	void set_filters(const std::vector<std::vector<float>> &hs) {
		H_.clear();
		P_ = 0;
		for (const auto &h : hs) {
			const int P = (int)((h.size() + B - 1) / B);
			P_ = std::max(P_, P);
			std::vector<std::vector<cf>> parts(P, std::vector<cf>(M));
			for (int p = 0; p < P; p++) {
				cf a[M] = {};
				for (int i = 0; i < B && p * B + i < (int)h.size(); i++)
					a[i] = cf(h[p * B + i], 0);
				fft(a, false);
				std::copy(a, a + M, parts[p].begin());
			}
			H_.push_back(std::move(parts));
		}
		fdl_.assign(P_, std::vector<cf>(M));
	}
	bool empty() const { return H_.empty(); }
	// filter one block of B samples in place with filter `cur`; if `next`
	// differs, crossfade to it over the block
	void block(float *x, int cur, int next) {
		cf a[M];
		for (int i = 0; i < B; i++) {
			a[i] = cf(prev_[i], 0);
			a[B + i] = cf(x[i], 0);
		}
		std::copy(x, x + B, prev_.begin());
		fft(a, false);
		pos_ = (pos_ + 1) % P_;
		std::copy(a, a + M, fdl_[pos_].begin());
		float y0[B], y1[B];
		convolve(cur, y0);
		if (next == cur) {
			std::copy(y0, y0 + B, x);
			return;
		}
		convolve(next, y1);
		for (int i = 0; i < B; i++) {
			const float t = (i + 0.5f) / B;
			x[i] = (1 - t) * y0[i] + t * y1[i];
		}
	}

      private:
	std::vector<int> rev_;
	std::vector<cf> tw_;
	std::vector<std::vector<std::vector<cf>>> H_;  // [filter][partition][bin]
	std::vector<std::vector<cf>> fdl_;             // input spectra, ring of P_
	std::vector<float> prev_;
	int P_ = 0, pos_ = 0;

	void convolve(int f, float *y) {
		cf acc[M] = {};
		const auto &h = H_[f];
		for (int p = 0; p < (int)h.size(); p++) {
			const std::vector<cf> &x = fdl_[(pos_ - p + P_) % P_];
			const std::vector<cf> &hp = h[p];
			for (int k = 0; k < M; k++)
				acc[k] += hp[k] * x[k];
		}
		fft(acc, true);
		for (int i = 0; i < B; i++)
			y[i] = acc[B + i].real() / M;  // overlap-save: the second half is valid
	}
	void fft(cf *a, bool inv) const {
		for (int i = 0; i < M; i++)
			if (i < rev_[i])
				std::swap(a[i], a[rev_[i]]);
		for (int len = 2; len <= M; len <<= 1)
			for (int i = 0; i < M; i += len)
				for (int j = 0; j < len / 2; j++) {
					cf w = tw_[j * (M / len)];
					if (inv)
						w = std::conj(w);
					const cf u = a[i + j], v = a[i + j + len / 2] * w;
					a[i + j] = u + v;
					a[i + j + len / 2] = u - v;
				}
	}
};

// Fire OS EQ file: comma-separated coefficients (C-style comments allowed).
inline std::vector<float> load_eq(const std::string &path) {
	std::vector<float> h;
	FILE *f = fopen(path.c_str(), "r");
	if (!f)
		return h;
	std::string s;
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof buf, f)) > 0)
		s.append(buf, n);
	fclose(f);
	for (size_t i = 0; i < s.size();) {  // strip comments
		if (s.compare(i, 2, "/*") == 0) {
			size_t e = s.find("*/", i + 2);
			s.erase(i, e == std::string::npos ? std::string::npos : e + 2 - i);
		} else if (s.compare(i, 2, "//") == 0) {
			size_t e = s.find('\n', i);
			s.erase(i, e == std::string::npos ? std::string::npos : e - i);
		} else {
			i++;
		}
	}
	const char *p = s.c_str();
	char *end;
	while (*p) {
		const double v = strtod(p, &end);
		if (end == p) {
			p++;
			continue;
		}
		h.push_back((float)v);
		p = end;
	}
	return h;
}

// The whole chain. process() takes any number of samples; the output lags the
// input by Fir::B samples (2.7 ms) whether or not the EQ is loaded.
class Chain {
      public:
	static constexpr int kEqSteps = 6;  // EQ_50, EQ_60 ... EQ_100

	explicit Chain(double fs = kRate)
	    : avl_(fs), x500_(500, fs), x70_(70, fs), x7500_(7500, fs), ap70_(Biquad::make(2, 70, M_SQRT1_2, fs)),
	      ap7500_(Biquad::make(2, 7500, M_SQRT1_2, fs)),
	      comp_{Compressor(-50, 20, -40, fs), Compressor(-12, 4, -40, fs), Compressor(-10, 4, -40, fs),
		    Compressor(-10, 4, -40, fs)},
	      lim_{Limiter(0, -8, 200, fs), Limiter(2, 0, 1, fs), Limiter(1, 0, 1, fs), Limiter(2.5, 0, 1, fs)},
	      full_(0, -2, 50, fs), in_gain_(db2lin(5)) {
		buf_.assign(Fir::B, 0.0f);
		out_.assign(Fir::B, 0.0f);
	}

	// load EQ_50..EQ_100.cfg from dir; false (EQ skipped) if any is missing
	bool load_eq_dir(const std::string &dir) {
		std::vector<std::vector<float>> hs;
		for (int v = 50; v <= 100; v += 10) {
			std::vector<float> h = load_eq(dir + "/EQ_" + std::to_string(v) + ".cfg");
			if (h.empty())
				return false;
			hs.push_back(std::move(h));
		}
		fir_.set_filters(hs);
		return true;
	}
	bool has_eq() const { return !fir_.empty(); }
	// user volume 0..1 (LVA's): picks the EQ step (below 50 % EQ_50)
	void set_volume(float v) {
		eq_want_ = std::max(0, std::min(kEqSteps - 1, (int)std::lround((v * 100 - 50) / 10)));
	}
	int eq_step() const { return eq_cur_; }
	void set_avl(bool on) { avl_on_ = on; }

	void process(const float *in, float *out, int n) {
		for (int i = 0; i < n; i++) {
			double x = in[i];
			if (avl_on_)
				x *= avl_.gain(x);
			buf_[k_] = (float)x;
			out[i] = out_[k_];
			if (++k_ == Fir::B) {
				k_ = 0;
				if (!fir_.empty()) {
					const int next = eq_want_;
					fir_.block(buf_.data(), eq_cur_, next);
					eq_cur_ = next;
				}
				for (int j = 0; j < Fir::B; j++)
					out_[j] = (float)mbcl(buf_[j]);
			}
		}
	}

      private:
	Avl avl_;
	bool avl_on_ = true;
	Fir fir_;
	int eq_cur_ = kEqSteps - 1, eq_want_ = kEqSteps - 1;
	LR4 x500_, x70_, x7500_;
	Biquad ap70_, ap7500_;
	Compressor comp_[4];
	Limiter lim_[4], full_;
	double in_gain_;
	std::vector<float> buf_, out_;
	int k_ = 0;

	inline double mbcl(double x) {
		x = x * in_gain_ + 1e-18;  // (keeps the filter states out of denormals)
		double lo, hi, b[4];
		x500_.run(x, lo, hi);
		x70_.run(ap7500_.run(lo), b[0], b[1]);
		x7500_.run(ap70_.run(hi), b[2], b[3]);
		double y = 0;
		for (int i = 0; i < 4; i++)
			y += lim_[i].run(b[i] * comp_[i].gain(b[i]));
		y = full_.run(y);
		return std::max(-1.0, std::min(1.0, y));
	}
};

}  // namespace spk
