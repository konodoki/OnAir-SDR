// SPDX-License-Identifier: GPL-3.0-or-later
// Exercises both full-duplex startup orders and teardown against a simulated Host library.
#include "../../core/src/source/native_common.h"
#include "dect2/engine/rate_choice.h"
#include <cstdio>

using namespace dect2;

namespace dect2 { namespace native {
void listOmnicore(std::vector<DeviceInfo>& out);
std::unique_ptr<IqSource> makeOmnicore(const DeviceInfo& d);
std::unique_ptr<TxSink> makeOmnicoreTx(const DeviceInfo& d);
} }

static int failures = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

typedef double (*GetFn)(const char*);
typedef void (*SetFn)(const char*, double);
static GetFn fget;
static SetFn fset;

static bool loadFake(const std::string& path) {
#ifdef _WIN32
    HMODULE h = LoadLibraryExA(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!h) return false;
    fget = (GetFn)(void*)GetProcAddress(h, "fake_get");
    fset = (SetFn)(void*)GetProcAddress(h, "fake_set");
#else
    void* h = dlopen(path.c_str(), RTLD_NOW);
    if (!h) return false;
    fget = (GetFn)dlsym(h, "fake_get");
    fset = (SetFn)dlsym(h, "fake_set");
#endif
    return fget && fset;
}

struct Got { size_t n = 0; double dc = 0, rms = 0; };
// what arrives in the ring within ms (after dropping what was there)
static Got receive(IqRing& ring, int ms) {
    std::vector<cf32> b(65536);
    ring.clear();
    Got g;
    std::complex<double> sum = 0;
    double e = 0;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        const size_t n = ring.read(b.data(), b.size());
        for (size_t i = 0; i < n; i++) { sum += std::complex<double>(b[i]); e += std::norm(b[i]); }
        g.n += n;
        if (!n) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (g.n) { g.dc = std::abs(sum) / g.n; g.rms = std::sqrt(e / g.n); }
    return g;
}

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: test_omnicore <fake omnicore library>\n"); return 2; }
    std::string lib = argv[1];
    const size_t cut = lib.find_last_of("/\\");
    const std::string dir = cut == std::string::npos ? "." : lib.substr(0, cut);
#ifdef _WIN32
    _putenv_s("DECT2_NATIVE_LIBDIR", dir.c_str());
#else
    setenv("DECT2_NATIVE_LIBDIR", dir.c_str(), 1);
#endif
    if (!loadFake(lib)) { printf("cannot load the fake library %s\n", lib.c_str()); return 2; }

    // ---- the listing
    std::vector<DeviceInfo> list;
    native::listOmnicore(list);
    CHECK(list.size() == 1);
    if (list.size() != 1) return 1;
    const DeviceInfo d = list[0];
    CHECK(d.board == "omnicore" && d.kind == DeviceInfo::Native && d.serial == "FAKE0001" && d.nativeArgs == "FAKE0001");
    CHECK(d.canTransmit && d.txFullDuplex && d.txChannels == 2);
    CHECK(d.minFreqHz == 70e6 && d.maxFreqHz == 6e9 && d.maxRateHz == 61.44e6 && d.minRateHz > 2.08e6 && d.minRateHz < 2.09e6);
    CHECK(rxTuneMinHz(d) == 70e6);
    CHECK(d.txGainMinDb == -89.75 && d.txGainMaxDb == 0);
    auto has = [&](const char* k) { for (const auto& s : d.settings) if (s.key == k) return true; return false; };
    CHECK(has("rxport") && has("ppm") && !has("iqbits"));

    // ---- receive
    auto rx = native::makeOmnicore(d);
    IqRing ring(1 << 22);
    TuneSettings t;
    t.centerHz = 433.92e6; t.sampleRate = 4e6; t.gainDb = 40.4;
    std::string err;
    CHECK(rx->start(t, ring, err));
    CHECK(fget("open") == 1 && fget("rx_streams") == 1 && fget("tx_streams") == 0);
    CHECK(fget("rx_mask") == 1 && fget("tx_mask") == 0 && fget("rx_agc") == 0);
    CHECK(fget("rate") == 4e6 && fget("rx_freq") == 433.92e6 && fget("rx_gain") == 40);
    CHECK(fget("rx_bw") == 3.8e6);   // automatic: 95 % of the rate
    CHECK(fget("tx_atten") == 89.75);
    CHECK(rx->sampleRate() == 4e6);
    Got g = receive(ring, 300);
    CHECK(g.n > 4e6 * 0.3 * 0.7 && g.n < 4e6 * 0.3 * 1.3);
    CHECK(std::fabs(g.rms - 0.5) < 0.01 && g.dc < 0.02);

    // ---- frequency and gain change while streaming, without a new stream
    t.centerHz = 915e6; t.gainDb = 20;
    err.clear();
    CHECK(rx->retune(t, err));
    CHECK(fget("rx_freq") == 915e6 && fget("rx_gain") == 20 && fget("rx_streams") == 1);
    // above 4 GHz the AD9361 gives at most 62 dB: the gain is held to it (a refused gain would stop the streams) with a note
    t.centerHz = 5.8e9; t.gainDb = 73;
    err.clear();
    CHECK(rx->retune(t, err));
    CHECK(fget("rx_gain") == 62 && err.find("62 dB") != std::string::npos && fget("refused") == 0);
    t.centerHz = 915e6; t.gainDb = 30;
    rx->retune(t, err);
    // a frequency OCH cannot tune is refused before it is asked, and the stream goes on
    TuneSettings bad = t;
    bad.centerHz = 50e6;
    err.clear();
    CHECK(!rx->retune(bad, err));
    CHECK(err.find("70") != std::string::npos && fget("refused") == 0 && fget("rx_freq") == 915e6);
    CHECK(receive(ring, 100).n > 0);

    // ---- the sample rate changes in the running stream (OCH pauses it); OCH's nearest rate is what the receiver gets
    t.sampleRate = 11.2e6;
    err.clear();
    CHECK(rx->retune(t, err));
    CHECK(fget("rate") == 11200011 && rx->sampleRate() == 11200011 && fget("rx_streams") == 1);
    CHECK(fget("rx_bw") == std::llround(11.2e6 * 0.95));   // from the rate asked for (OCH's applied rate is known only afterwards)
    t.sampleRate = 1e6;   // below what the AD9361 runs without its FIR: the lowest rate it has (OnAir resamples)
    err.clear();
    CHECK(rx->retune(t, err));
    CHECK(fget("rate") == 2084000 && fget("rx_streams") == 1);
    t.sampleRate = 4e6;
    rx->retune(t, err);

    // ---- the other input: OCH needs the streams set up again for another channel mask
    t.radio["rxport"] = "rx2";
    err.clear();
    CHECK(rx->retune(t, err));
    CHECK(fget("rx_mask") == 2 && fget("rx_streams") == 2);
    CHECK(receive(ring, 150).n > 0);
    t.radio.erase("rxport");
    rx->retune(t, err);
    CHECK(fget("rx_mask") == 1 && fget("rx_streams") == 3);
    CHECK(receive(ring, 150).n > 0);

    // ---- transmit while receiving, on the same handle
    auto tx = native::makeOmnicoreTx(d);
    TxTune tt;
    tt.centerHz = 433.92e6; tt.sampleRate = 8e6; tt.gainDb = -30;
    err.clear();
    CHECK(!tx->open(tt, err));   // more than the receiver's shared clock runs at
    CHECK(err.find("share one sample rate") != std::string::npos && fget("tx_streams") == 0);
    CHECK(receive(ring, 100).n > 0);
    tt.sampleRate = 2.5e6;   // below the receiver's rate: TX runs at the shared 4 Msps
    tt.gainDb = -30.1;
    tt.bandwidthHz = 1.5e6;
    err.clear();
    CHECK(tx->open(tt, err));
    CHECK(tx->sampleRate() == 4e6 && tx->fullDuplex());
    CHECK(fget("rx_mask") == 1 && fget("tx_mask") == 1 && fget("tx_streams") == 1 && fget("rx_streams") == 4);
    CHECK(fget("tx_freq") == 433.92e6 && fget("tx_atten") == 30 && fget("tx_bw") == 1.5e6);
    {
        std::vector<cf32> tone(40000, cf32(0.25f, 0.f));
        const double before = fget("tx_samples");
        std::thread rxCheck([&] { CHECK(receive(ring, 200).n > 4e6 * 0.2 * 0.5); });
        std::string we;
        for (int k = 0; k < 10; k++) CHECK(tx->write(tone.data(), tone.size(), we));
        rxCheck.join();
        CHECK(fget("tx_samples") - before >= 400000 && std::fabs(fget("tx_peak") - 0.25) < 1e-6);
    }
    // the receiver cannot raise the shared rate while TX runs; it may follow it
    t.sampleRate = 8e6;
    err.clear();
    CHECK(!rx->retune(t, err));
    CHECK(fget("rate") == 4e6);
    t.sampleRate = 2e6;
    err.clear();
    CHECK(rx->retune(t, err));
    CHECK(fget("rate") == 4e6 && rx->sampleRate() == 4e6);
    // TX retune: frequency, gain, the other output
    TxTune t2 = tt;
    t2.centerHz = 434.92e6; t2.gainDb = -40;
    err.clear();
    CHECK(tx->retune(t2, err));
    CHECK(fget("tx_freq") == 434.92e6 && fget("tx_atten") == 40 && fget("tx_streams") == 1);
    t2.channel = 1;
    fset("refuse_tx2", 1);
    CHECK(!tx->retune(t2, err));
    CHECK(fget("tx_mask") == 1 && receive(ring, 100).n > 0);
    std::vector<cf32> silence(20000);
    CHECK(tx->write(silence.data(), silence.size(), err));
    fset("refuse_tx2", 0);
    CHECK(tx->retune(t2, err));
    CHECK(fget("tx_mask") == 2 && fget("tx_streams") == 3);
    t2.sampleRate = 5e6;
    err.clear();
    CHECK(!tx->retune(t2, err));
    TxTune tbad = tt;
    tbad.centerHz = 7e9;
    err.clear();
    CHECK(!tx->retune(tbad, err));
    CHECK(fget("refused") == 0);
    // TX gone: the receiver goes on alone, both outputs at the least power
    tx->close();
    CHECK(fget("tx_mask") == 0 && fget("tx_atten") == 89.75 && fget("flushes") >= 1);
    CHECK(receive(ring, 150).n > 0);
    rx->stop();
    CHECK(fget("open") == 0);

    // ---- transmit alone, then a receiver joins and leaves
    {
        TxTune a;
        a.centerHz = 1e9; a.sampleRate = 1e6; a.gainDb = -60;
        err.clear();
        CHECK(!tx->open(a, err));   // below 2.084 Msps with nothing else running
        a.sampleRate = 10e6;
        err.clear();
        CHECK(tx->open(a, err));
        CHECK(fget("open") == 1 && fget("rx_mask") == 0 && fget("tx_mask") == 1 && fget("rate") == 10e6);
        TuneSettings r;
        r.centerHz = 100e6; r.sampleRate = 2.048e6; r.gainDb = 30;
        err.clear();
        CHECK(rx->start(r, ring, err));
        CHECK(fget("rx_mask") == 1 && fget("tx_mask") == 1 && rx->sampleRate() == 10e6);
        CHECK(receive(ring, 150).n > 0);
        std::vector<cf32> z(20000);
        std::string we;
        CHECK(tx->write(z.data(), z.size(), we));
        rx->stop();
        CHECK(fget("rx_mask") == 0 && fget("tx_mask") == 1 && fget("open") == 1);
        CHECK(tx->write(z.data(), z.size(), we));
        tx->close();
        CHECK(fget("open") == 0);
    }

    // ---- USB 2.0: a note above what it carries
    fset("usb2", 1);
    {
        TuneSettings r;
        r.centerHz = 100e6; r.sampleRate = 20e6;
        err.clear();
        CHECK(rx->start(r, ring, err));
        CHECK(err.find("USB 2.0") != std::string::npos);
        rx->stop();
    }
    fset("usb2", 0);

    // ---- restarts release the radio each time
    for (int k = 0; k < 3; k++) {
        err.clear();
        CHECK(rx->start(t, ring, err));
        CHECK(receive(ring, 60).n > 0);
        rx->stop();
        CHECK(fget("open") == 0);
    }

    // ---- a saved IQ8 preference must not write a reserved field on a legacy Host
    TuneSettings wide;
    wide.centerHz = 915e6;
    wide.sampleRate = 10e6;
    wide.basebandFilterHz = 5e6;
    wide.radio["iqbits"] = "8";
    CHECK(rx->start(wide, ring, err));
    CHECK(fget("bits") == 12 && fget("rx_bytes") == 3 * 49152);
    rx->stop();

    // ---- the new Host cannot tell which firmware is attached until the radio is opened
    fset("host", 112);
    list.clear();
    native::listOmnicore(list);
    CHECK(list.size() == 1);
    if (list.empty()) return 1;
    CHECK(list[0].minFreqHz == 47e6 && list[0].maxFreqHz == 6.2e9);
    CHECK(rxTuneMinHz(list[0]) == 1e3 && rxTuneMinHz(list[0], 20e6) == 1e3);
    CHECK(rxTuneMinHz(list[0], 122.88e6) == 47e6);
    CHECK(list[0].maxRateHz == 122.88e6 && list[0].txMaxRateHz == 122.88e6);
    const auto rates = rateEntries(rateLimitsOf(list[0]), 0);
    CHECK(!rates.empty() && rates.back().getHz == 122.88e6);
    bool selectable = false;
    for (const auto& setting : list[0].settings)
        if (setting.key == "iqbits") selectable = setting.def == "12" && setting.values == std::vector<std::string>({"12", "8"});
    CHECK(selectable);
    wide.radio.clear();
    CHECK(rx->start(wide, ring, err));
    const double started = fget("rx_streams");
    wide.sampleRate = 122.88e6;
    CHECK(!rx->retune(wide, err));
    CHECK(err.find("61.44") != std::string::npos && fget("rx_streams") == started);
    wide.sampleRate = 10e6;
    wide.radio["iqbits"] = "8";
    CHECK(!rx->retune(wide, err));
    CHECK(err.find("iq8_all_modes") != std::string::npos && fget("bits") == 12);
    CHECK(receive(ring, 60).n > 0);
    wide.radio.clear();
    CHECK(tx->open(tt, err));
    TxTune unsupported = tt;
    unsupported.centerHz = 6.2e9;
    CHECK(!tx->retune(unsupported, err));
    CHECK(fget("tx_freq") == tt.centerHz && tx->write(silence.data(), silence.size(), err));
    CHECK(receive(ring, 60).n > 0);
    tx->close();
    wide.centerHz = 47e6;
    CHECK(!rx->retune(wide, err));
    CHECK(fget("rx_freq") == 915e6 && receive(ring, 60).n > 0);
    rx->stop();
    TxTune fast;
    fast.centerHz = 1e9;
    fast.sampleRate = 122.88e6;
    fast.bandwidthHz = 4e6;
    CHECK(!tx->open(fast, err));
    CHECK(err.find("61.44") != std::string::npos && fget("open") == 0);

    // ---- overclock and IQ8 are independent. Host 1.1.0 still checks the legacy LO limits.
    fset("host", 110);
    fset("overclock", 1);
    CHECK(!rx->start(wide, ring, err));
    CHECK(tx->open(fast, err));
    CHECK(fget("bits") == 12 && fget("tx_bw") == 56e6 && fget("tx_bytes") == 21 * 49152);
    fast.centerHz = 6.2e9;
    CHECK(!tx->retune(fast, err));
    tx->close();
    fset("host", 112);
    fset("usb2", 1);
    list.clear();
    native::listOmnicore(list);
    CHECK(list.size() == 1 && list[0].maxRateHz == 61.44e6 && list[0].steadyRateHz == 14e6);
    CHECK(!tx->open(fast, err));
    fset("usb2", 0);

    // ---- live transitions into and out of overclock, then switch the shared USB layout
    fset("extended", 1);
    fset("iq8", 1);
    wide.sampleRate = 61.44e6;
    CHECK(rx->start(wide, ring, err));
    CHECK(fget("rx_freq") == 47e6 && fget("rx_bw") == 5e6 && fget("rx_bytes") == 196608);
    wide.sampleRate = 122.88e6;
    CHECK(rx->retune(wide, err));
    CHECK(rx->sampleRate() == 122.88e6 && fget("rx_bw") == 56e6 && fget("rx_bytes") == 589824);
    CHECK(tx->open(fast, err));
    CHECK(fget("tx_freq") == 6.2e9 && fget("tx_bw") == 56e6 && fget("bits") == 12);
    wide.radio["iqbits"] = "8";
    CHECK(rx->retune(wide, err));
    CHECK(fget("bits") == 8 && fget("rx_bytes") == 589824 && fget("rx_capacity") >= 589824 / 2);
    CHECK(fget("tx_queue") == 16 && fget("tx_buffer") == 32 * fget("tx_bytes"));
    CHECK(receive(ring, 60).n > 0 && tx->write(silence.data(), silence.size(), err));
    wide.radio.clear();
    CHECK(rx->retune(wide, err));
    CHECK(fget("bits") == 12);
    tx->close();
    wide.sampleRate = 10e6;
    wide.radio["iqbits"] = "8";
    CHECK(rx->retune(wide, err));
    CHECK(fget("rx_bw") == 5e6 && fget("rx_bytes") == 2 * 49152);
    fast.sampleRate = 10e6;
    CHECK(tx->open(fast, err));
    CHECK(fget("bits") == 8 && fget("tx_bytes") == 2 * 49152);
    tx->close();
    rx->stop();

    // A tone below the 47 MHz LO must land at DC across many USB blocks, even after a live tune.
    TuneSettings hf;
    hf.centerHz = 27.125e6;
    hf.sampleRate = 4e6;
    hf.basebandFilterHz = 200e3;
    hf.radio["ppm"] = "-4.77";
    fset("tone_hz", ppmCorrectedHz(hf.centerHz, -4.77) - 47e6);
    CHECK(rx->start(hf, ring, err));
    CHECK(fget("rx_freq") == 47e6 && fget("rx_bw") > 43e6 && fget("rate") >= 44e6);
    CHECK(rx->sampleRate() == 4e6 && err.find("digital tuning") != std::string::npos);
    g = receive(ring, 250);
    CHECK(g.n > 4096 && std::fabs(g.dc - 0.5) < 0.015);

    hf.radio.clear();
    hf.centerHz = 7.1e6;
    fset("tone_hz", -39.9e6);
    err.clear();
    CHECK(rx->retune(hf, err));
    CHECK(fget("rx_freq") == 47e6 && fget("rx_bw") == 56e6 && fget("rate") > 84e6);
    CHECK(rx->sampleRate() == 4e6 && err.find("experimental") != std::string::npos);
    g = receive(ring, 250);
    CHECK(g.n > 4096 && std::fabs(g.dc - 0.5) < 0.015);
    hf.centerHz = 0;
    CHECK(rx->retune(hf, err));
    CHECK(fget("rate") > 98e6 && rx->sampleRate() == 4e6);
    hf.centerHz = -1;
    CHECK(!rx->retune(hf, err));
    hf.centerHz = 47e6;
    fset("tone_hz", 0);
    CHECK(rx->retune(hf, err));
    CHECK(fget("rate") == 4e6 && fget("rx_bw") == 200e3);
    CHECK(receive(ring, 100).rms > 0.45);
    rx->stop();

    // A low RX request cannot change an active TX's clock, and the TX LO range still applies.
    CHECK(tx->open(tt, err));
    hf.centerHz = 27.125e6;
    CHECK(!rx->start(hf, ring, err));
    CHECK(err.find("share one sample rate") != std::string::npos && fget("rate") == tt.sampleRate);
    tbad.centerHz = hf.centerHz;
    CHECK(!tx->retune(tbad, err) && fget("tx_freq") == tt.centerHz);
    tx->close();
    fset("overclock", 0);
    hf.centerHz = 7.1e6;
    CHECK(!rx->start(hf, ring, err));
    CHECK(err.find("61.44") != std::string::npos && fget("open") == 0);
    fset("overclock", 1);

    // ---- TX only, ordinary TX retunes and joining RX keep the selected wire format
    fast.radio["iqbits"] = "8";
    fast.sampleRate = 122.88e6 + 1;
    CHECK(!tx->open(fast, err));
    fast.sampleRate = 10e6;
    CHECK(tx->open(fast, err));
    fast.radio.clear();
    fast.centerHz = 47e6;
    CHECK(tx->retune(fast, err));
    CHECK(fget("bits") == 8 && fget("tx_freq") == 47e6);
    wide.radio.clear();
    wide.centerHz = 6.2e9;
    CHECK(rx->start(wide, ring, err));
    wide.gainDb = 30;
    CHECK(rx->retune(wide, err));
    CHECK(fget("bits") == 8 && fget("rx_bytes") == 2 * 49152);
    rx->stop();
    fast.radio["iqbits"] = "12";
    CHECK(tx->retune(fast, err));
    CHECK(fget("bits") == 12 && fget("tx_bytes") == 3 * 49152);
    tx->close();

    printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
