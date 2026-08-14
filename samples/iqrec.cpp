// iqrec: contiguous raw CS16 capture to RAM, then file — diagnostic recorder for
// spur/seam forensics. Runs ON the board (local transport); cross-compile with the
// samples Makefile. Captures with AGC off and host-side DC correction off so the
// file is the delivered lane, unprocessed. Detects stream gaps via the read
// timestamps and refuses to call a spliced file clean.
//
//   ./iqrec --rate HZ --freq HZ --secs S --out FILE [--gain DB] [--ch MASK]
//
// Writes FILE (interleaved int16 IQ; with --ch 3, FILE.ch0/FILE.ch1) and
// FILE.json (params + gap log).
// Exit 0 = capture complete and gap-free; 3 = complete but gaps seen.
#include <librfnm/device.h>
#include <librfnm/rx_stream.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>

int main(int argc, char **argv) {
	uint64_t rate = 122880000, freq = 100000000;
	double secs = 0.25;
	int gain = 0, chmask = 1;
	const char *out = nullptr;
	for (int i = 1; i < argc - 1; i++) {
		if (!strcmp(argv[i], "--rate")) { rate = strtoull(argv[++i], nullptr, 10); }
		else if (!strcmp(argv[i], "--freq")) { freq = strtoull(argv[++i], nullptr, 10); }
		else if (!strcmp(argv[i], "--secs")) { secs = strtod(argv[++i], nullptr); }
		else if (!strcmp(argv[i], "--gain")) { gain = atoi(argv[++i]); }
		else if (!strcmp(argv[i], "--ch")) { chmask = atoi(argv[++i]); }
		else if (!strcmp(argv[i], "--out")) { out = argv[++i]; }
	}
	if (!out || (chmask != 1 && chmask != 2 && chmask != 3)) { fprintf(stderr, "usage: iqrec --rate HZ --freq HZ --secs S --out FILE [--gain DB] [--ch 1|2|3]\n"); return 2; }
	int nch = chmask == 3 ? 2 : 1;
	int ch0 = chmask == 2 ? 1 : 0;

	uint64_t want = (uint64_t)(secs * (double)rate);
	std::vector<std::vector<int16_t>> buf(nch);
	try { for (auto &b : buf) { b.resize(2 * want); } } catch (...) { fprintf(stderr, "iqrec: %llu samples won't fit in RAM\n", (unsigned long long)want); return 2; }

	struct gap { uint64_t at_sample; int64_t jump_ns; };
	std::vector<gap> gaps;

	try {
		rfnm::device dev(rfnm::TRANSPORT_LOCAL);
		dev.set_stream_format(rfnm::STREAM_FORMAT_CS16);
		if (auto r = dev.set_samp_rate(rate)) { fprintf(stderr, "iqrec: samp_rate fail %d\n", r); return 2; }
		if (auto r = dev.rx_disable_stale_channels(20000000)) { fprintf(stderr, "iqrec: disable_stale fail %d\n", r); return 2; }
		for (int ci = ch0; ci < ch0 + nch; ci++) {
			auto ch = dev.rx_ch_helper(ci);
			dev.set_rx_channel_status(ch.id, RFNM_CH_RF_OFF, RFNM_CH_STREAM_OFF, false);
			dev.apply(ch.apply, true, 1000000);
			dev.set_rx_channel_freq(ch.id, (int64_t)freq);
			const struct rfnm_api_rx_ch *rx = dev.get_rx_channel(ci);
			int g = gain;
			if (g < rx->gain_range.min) { g = rx->gain_range.min; }
			if (g > rx->gain_range.max) { g = rx->gain_range.max; }
			dev.set_rx_channel_gain(ch.id, (int8_t)g);
			dev.set_rx_channel_agc(ch.id, RFNM_AGC_OFF);
		}

		rfnm::rx_stream s(dev, (uint8_t)chmask);
		s.set_auto_dc_offset(false);
		if (auto r = s.start()) { fprintf(stderr, "iqrec: stream start fail %d\n", r); return 2; }

		uint64_t got = 0, next_ts = 0;
		bool have_ts = false;
		int dry = 0;
		while (got < want) {
			void *ptrs[2] = { &buf[0][2 * got], nch > 1 ? &buf[1][2 * got] : nullptr };
			size_t chunk = want - got, n = 0;
			if (chunk > 1u << 20) { chunk = 1u << 20; }
			uint64_t ts = 0;
			auto r = s.read(ptrs, chunk, n, ts, 100000);
			if (r != RFNM_API_OK || !n) {
				if (++dry >= 100) { fprintf(stderr, "iqrec: no samples for 10 s (last err %d)\n", r); s.stop(); return 2; }
				continue;
			}
			dry = 0;
			if (have_ts && ts != next_ts) {
				gaps.push_back({got, (int64_t)ts - (int64_t)next_ts});
			}
			have_ts = true;
			next_ts = ts + (uint64_t)llround((double)n * 1e9 / (double)rate);
			got += n;
		}
		s.stop();
	} catch (const std::exception &e) { fprintf(stderr, "iqrec: EXC %s\n", e.what()); return 2; }

	for (int ci = 0; ci < nch; ci++) {
		std::string fn = nch == 1 ? std::string(out) : std::string(out) + ".ch" + std::to_string(ci);
		FILE *f = fopen(fn.c_str(), "wb");
		if (!f) { fprintf(stderr, "iqrec: cannot open %s\n", fn.c_str()); return 2; }
		size_t wr = fwrite(buf[ci].data(), 4, want, f);
		fclose(f);
		if (wr != want) { fprintf(stderr, "iqrec: short write %zu/%llu\n", wr, (unsigned long long)want); return 2; }
	}

	std::string metafn = std::string(out) + ".json";
	FILE *mf = fopen(metafn.c_str(), "wb");
	if (mf) {
		fprintf(mf, "{\"rate\":%llu,\"freq\":%llu,\"gain\":%d,\"samples\":%llu,\"gaps\":[",
			(unsigned long long)rate, (unsigned long long)freq, gain, (unsigned long long)want);
		for (size_t i = 0; i < gaps.size(); i++) {
			fprintf(mf, "%s{\"at\":%llu,\"jump_ns\":%lld}", i ? "," : "",
				(unsigned long long)gaps[i].at_sample, (long long)gaps[i].jump_ns);
		}
		fprintf(mf, "]}\n");
		fclose(mf);
	}
	fprintf(stderr, "iqrec: %llu samples @ %.2f MSPS -> %s, %zu gap(s)\n",
		(unsigned long long)want, rate / 1e6, out, gaps.size());
	return gaps.empty() ? 0 : 3;
}
