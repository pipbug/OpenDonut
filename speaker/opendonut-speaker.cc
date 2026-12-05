// opendonut-speaker: LADSPA plugin running the Fire OS speaker chain
// (chain.h) for PipeWire's filter-chain (rootfs/overlay/etc/pipewire/
// pipewire.conf.d/70-opendonut-speaker.conf), which makes it the default sink
// "Donut speaker" in front of the ALSA speaker.
//
// Stereo in, stereo out: the donut has one speaker, fed from the left I2S slot
// (TAS2770 "ASI1 Sel" = Left), so the input is mixed to mono (stereo content
// otherwise lost its right channel) and the result goes out on both channels.
//
// The EQ step follows LVA's volume, read from its preferences.json about
// twice a second by a thread of its own (never in the audio callback); the
// "Volume" control port overrides it when >= 0. EQ files:
// /usr/local/share/opendonut/speaker/EQ_{50..100}.cfg (tools/
// extract-speaker-eq.sh); without them the chain runs without EQ.

#include "chain.h"

#include <ladspa.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <thread>

namespace {

enum Port { kInL, kInR, kOutL, kOutR, kBypass, kAvl, kVolume, kNumPorts };

const char *kEqDir = "/usr/local/share/opendonut/speaker";
const char *kPrefs[] = {"/data/opendonut/lva/preferences.json", "/data/freedonut/lva/preferences.json"};

// "volume": <number> from LVA's preferences.json; < 0 if not found
float read_lva_volume(time_t *mtime) {
	for (const char *p : kPrefs) {
		struct stat st;
		if (stat(p, &st) != 0)
			continue;
		if (st.st_mtime == *mtime)
			return -2;  // unchanged
		*mtime = st.st_mtime;
		FILE *f = fopen(p, "r");
		if (!f)
			return -1;
		char buf[8192];
		const size_t n = fread(buf, 1, sizeof buf - 1, f);
		fclose(f);
		buf[n] = 0;
		const char *v = strstr(buf, "\"volume\"");
		if (!v || !(v = strchr(v, ':')))
			return -1;
		return strtof(v + 1, nullptr);
	}
	return -1;
}

struct Plugin {
	spk::Chain chain;
	LADSPA_Data *port[kNumPorts] = {};
	std::atomic<float> lva_volume{1.0f};
	std::atomic<bool> stop{false};
	std::thread watcher;
	std::vector<float> mono, out;

	explicit Plugin(double rate) : chain(rate) {
		if (rate == spk::kRate && chain.load_eq_dir(kEqDir))
			fprintf(stderr, "opendonut-speaker: EQ loaded from %s\n", kEqDir);
		else
			fprintf(stderr, "opendonut-speaker: running without EQ (%s, %.0f Hz)\n", kEqDir, rate);
		watcher = std::thread([this] {
			time_t mtime = 0;
			while (!stop) {
				const float v = read_lva_volume(&mtime);
				if (v >= 0)
					lva_volume = std::min(1.0f, v);
				for (int i = 0; i < 5 && !stop; i++)
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
			}
		});
	}
	~Plugin() {
		stop = true;
		watcher.join();
	}
	void run(unsigned long n) {
		const LADSPA_Data *l = port[kInL], *r = port[kInR];
		LADSPA_Data *ol = port[kOutL], *orr = port[kOutR];
		if (port[kBypass] && *port[kBypass] > 0.5f) {
			if (ol != l)
				memmove(ol, l, n * sizeof *l);
			if (orr != r)
				memmove(orr, r, n * sizeof *r);
			return;
		}
		if (mono.size() < n) {
			mono.resize(n);
			out.resize(n);
		}
		for (unsigned long i = 0; i < n; i++)
			mono[i] = 0.5f * (l[i] + r[i]);
		const float vo = port[kVolume] ? *port[kVolume] : -1;
		chain.set_volume(vo >= 0 ? vo : lva_volume.load());
		chain.set_avl(!port[kAvl] || *port[kAvl] > 0.5f);
		chain.process(mono.data(), out.data(), (int)n);
		memcpy(ol, out.data(), n * sizeof *ol);
		memcpy(orr, out.data(), n * sizeof *orr);
	}
};

LADSPA_Handle instantiate(const LADSPA_Descriptor *, unsigned long rate) { return new Plugin((double)rate); }
void connect(LADSPA_Handle h, unsigned long p, LADSPA_Data *d) {
	if (p < kNumPorts)
		static_cast<Plugin *>(h)->port[p] = d;
}
void run(LADSPA_Handle h, unsigned long n) { static_cast<Plugin *>(h)->run(n); }
void cleanup(LADSPA_Handle h) { delete static_cast<Plugin *>(h); }

const char *const kNames[kNumPorts] = {"In L", "In R", "Out L", "Out R", "Bypass", "AVL", "Volume"};
const LADSPA_PortDescriptor kDesc[kNumPorts] = {
	LADSPA_PORT_INPUT | LADSPA_PORT_AUDIO,    LADSPA_PORT_INPUT | LADSPA_PORT_AUDIO,
	LADSPA_PORT_OUTPUT | LADSPA_PORT_AUDIO,   LADSPA_PORT_OUTPUT | LADSPA_PORT_AUDIO,
	LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,  LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
	LADSPA_PORT_INPUT | LADSPA_PORT_CONTROL,
};
const LADSPA_PortRangeHint kHints[kNumPorts] = {
	{0, 0, 0},
	{0, 0, 0},
	{0, 0, 0},
	{0, 0, 0},
	{LADSPA_HINT_TOGGLED | LADSPA_HINT_DEFAULT_0, 0, 1},
	{LADSPA_HINT_TOGGLED | LADSPA_HINT_DEFAULT_1, 0, 1},
	{LADSPA_HINT_BOUNDED_BELOW | LADSPA_HINT_BOUNDED_ABOVE | LADSPA_HINT_DEFAULT_MINIMUM, -1, 1},
};

const LADSPA_Descriptor kDescriptor = {
	/*UniqueID*/ 0x0D0E7,  // unregistered, local use
	/*Label*/ "opendonut_speaker",
	/*Properties*/ LADSPA_PROPERTY_HARD_RT_CAPABLE,
	/*Name*/ "OpenDonut speaker chain (Fire OS AVL + EQ + MBCL)",
	/*Maker*/ "OpenDonut",
	/*Copyright*/ "None",
	/*PortCount*/ kNumPorts,
	/*PortDescriptors*/ kDesc,
	/*PortNames*/ kNames,
	/*PortRangeHints*/ kHints,
	/*ImplementationData*/ nullptr,
	/*instantiate*/ instantiate,
	/*connect_port*/ connect,
	/*activate*/ nullptr,
	/*run*/ run,
	/*run_adding*/ nullptr,
	/*set_run_adding_gain*/ nullptr,
	/*deactivate*/ nullptr,
	/*cleanup*/ cleanup,
};

}  // namespace

extern "C" const LADSPA_Descriptor *ladspa_descriptor(unsigned long i) { return i == 0 ? &kDescriptor : nullptr; }
