// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from the OmniCore-SDR-OnAir native driver by Liren66.
// OmniCore SDR through OmniCore Host (C ABI 1), loaded at runtime like other native radios.
// One RX input and one TX output can operate together on a shared handle and sample clock.
// The Host requires both streams to be recreated when the active channel masks or USB IQ width change.
#include "native_common.h"
#include "dect2/engine/channelizer.h"
#include <cstdio>
#include <map>
#include <tuple>

namespace dect2 {
namespace native {

// ------------------------------------------------------------------ OCH ABI 1 (the parts OnAir uses)

namespace och {
enum { OK = 0, TIMEOUT = -1, INVALID = -2, NOT_FOUND = -3, BUSY = -4, IO = -5, UNSUPPORTED = -6, STOPPED = -7 };
enum { RX = 0, TX = 1 };
enum { FC32 = 2 };
enum { META_START = 1u, META_DISCONTINUITY = 2u, META_HOST_OVERFLOW = 4u, META_DEVICE_OVERFLOW = 8u };
enum { EVENT_HOST_OVERFLOW = 3, EVENT_TRANSPORT = 4, EVENT_TX_STARVED = 5 };
constexpr uint32_t kAbi = 1;
struct device;
struct stream;
struct device_info {
    uint32_t struct_size, abi_version;
    char serial[128], name[128], driver[32], firmware[128];
    uint32_t usb_speed_mbps;
    uint32_t rx_channels, tx_channels, hardware_timestamps;
    uint32_t max_sample_rate;
};
struct config {
    uint32_t struct_size, sample_rate, rx_mask, tx_mask;
    uint64_t rx_frequency, tx_frequency;
    uint32_t rx_bandwidth, tx_bandwidth;
    double rx_gain[2], tx_attenuation[2];
    uint32_t rx_agc;   // 0 manual, 1 fast attack, 2 slow attack, 3 hybrid
    uint32_t usb_iq_bits;
    uint32_t reserved[6];
};
struct stream_args {
    uint32_t struct_size, direction, format;
    uint32_t transfer_bytes, usb_queue_depth, host_buffer_bytes;
    uint32_t reserved[10];
};
struct metadata {
    uint32_t struct_size, flags;
    uint64_t epoch, sample_index, host_dropped_samples;
    int64_t device_dropped_samples;
    uint64_t host_monotonic_ns;
};
struct event {
    uint32_t struct_size, type;
    uint64_t sequence, host_monotonic_ns, epoch;
    char message[512];
};
static_assert(sizeof(config) == 104, "och_config is 104 bytes in OCH ABI 1");
} // namespace och

struct OchApi {
    const char* (DECT2_CALL* version)() = nullptr;
    const char* (DECT2_CALL* last_error)() = nullptr;
    void (DECT2_CALL* default_config)(och::config*) = nullptr;
    void (DECT2_CALL* default_stream_args)(och::stream_args*, int) = nullptr;
    int (DECT2_CALL* list)(och::device_info*, size_t, size_t*) = nullptr;
    int (DECT2_CALL* open)(const char*, och::device**) = nullptr;
    int (DECT2_CALL* close)(och::device*) = nullptr;
    int (DECT2_CALL* get_info)(och::device*, och::device_info*) = nullptr;
    int (DECT2_CALL* configure)(och::device*, const och::config*) = nullptr;
    int (DECT2_CALL* get_config)(och::device*, och::config*) = nullptr;
    int (DECT2_CALL* poll_event)(och::device*, och::event*, uint32_t) = nullptr;
    int (DECT2_CALL* create_stream)(och::device*, const och::stream_args*, och::stream**) = nullptr;
    int (DECT2_CALL* destroy_stream)(och::stream*) = nullptr;
    int (DECT2_CALL* start)(och::stream*) = nullptr;
    int (DECT2_CALL* stop)(och::stream*, uint32_t) = nullptr;
    int (DECT2_CALL* flush)(och::stream*, uint32_t) = nullptr;
    int (DECT2_CALL* recv)(och::stream*, void*, size_t, size_t*, och::metadata*, uint32_t) = nullptr;
    int (DECT2_CALL* send)(och::stream*, const void*, size_t, size_t*, uint32_t) = nullptr;
    bool ok = false;
    DynLib lib;
    OchApi() {
        std::vector<std::string> names = libNames("omnicore", {}, {"omnicore.dll"});
#if defined(_WIN32)
        // the OmniCore Host installer's folder (it also puts itself on the PATH, which the bare name above covers)
        if (const char* pf = getenv("ProgramFiles")) names.insert(names.end() - 1, std::string(pf) + "\\OmniCore Host\\bin\\omnicore.dll");
#elif !defined(__APPLE__) && !defined(__ANDROID__)
        // tools/build-linux.sh + cmake --install --prefix /opt/omnicore/<version>
        for (auto& p : versionedLibs("omnicore", {"/opt/omnicore/lib/"})) names.push_back(p);
        {
            glob_t g{};
            if (glob("/opt/omnicore/*/lib/libomnicore.so*", 0, nullptr, &g) == 0)
                for (size_t k = g.gl_pathc; k-- > 0;) names.push_back(g.gl_pathv[k]);   // newest version folder first
            globfree(&g);
        }
#endif
        if (nativeDisabled() || !lib.open(names)) return;
        ok = lib.get(version, "och_version") && lib.get(last_error, "och_last_error") && lib.get(default_config, "och_default_config") &&
             lib.get(default_stream_args, "och_default_stream_args") && lib.get(list, "och_list") && lib.get(open, "och_open") &&
             lib.get(close, "och_close") && lib.get(get_info, "och_get_info") && lib.get(configure, "och_configure") &&
             lib.get(get_config, "och_get_config") && lib.get(poll_event, "och_poll_event") && lib.get(create_stream, "och_create_stream") &&
             lib.get(destroy_stream, "och_destroy_stream") && lib.get(start, "och_start") && lib.get(stop, "och_stop") &&
             lib.get(flush, "och_flush") && lib.get(recv, "och_recv") && lib.get(send, "och_send");
        if (ok) {
            fprintf(stderr, "OmniCore Host: library %s\n", version());
            fflush(stderr);
        }
    }
    // the reason OCH gives for the last failure on this thread (copied at once: the next failure replaces it)
    std::string why(int code) const {
        const char* e = last_error ? last_error() : nullptr;
        std::string s = e && *e ? std::string(e) : std::string();
        return s.empty() ? "OCH error " + std::to_string(code) : s + " (" + std::to_string(code) + ")";
    }
};
OchApi& ochApi() { static OchApi a; return a; }

namespace {

// OCH kept ABI 1 when it added single-channel IQ8 / overclocking (1.1.0) and extended the internal LO (1.1.2).
bool hostAtLeast(unsigned majorMin, unsigned minorMin, unsigned patchMin) {
    unsigned major = 0, minor = 0, revision = 0;
    const char* version = ochApi().version();
    if (!version || std::sscanf(version, "%u.%u.%u", &major, &minor, &revision) != 3) return false;
    return std::tie(major, minor, revision) >= std::tie(majorMin, minorMin, patchMin);
}

double minFreqHz() { return hostAtLeast(1, 1, 2) ? 47e6 : 70e6; }
double maxFreqHz() { return hostAtLeast(1, 1, 2) ? 6.2e9 : 6e9; }
// Without the AD9361's FIR the converter clock chain needs 12 x the rate >= 25 MHz: 2.083 Msps and up; OnAir resamples narrower channels
constexpr double kMinRateHz = 2.084e6, kNormalRateHz = 61.44e6, kMaxRateHz = 122.88e6;
constexpr double kMinBwHz = 0.2e6, kMaxBwHz = 56e6;
constexpr double kMaxAttenDb = 89.75;
constexpr double kUsb2RateHz = 14e6;   // OmniCore Host docs/usb2.md: one channel of 12-bit samples on USB 2.0 High-Speed
constexpr uint32_t kRxTransfer = 196608, kFastRxTransfer = 589824;
constexpr size_t kChunk = kFastRxTransfer / 2;   // one full high-rate transfer even at 8 bits per I/Q component

double maxRateHz(const och::device_info& info, bool listing) {
    const double reported = info.max_sample_rate ? info.max_sample_rate : kNormalRateHz;
    if (!hostAtLeast(1, 1, 0) || info.usb_speed_mbps == 480) return std::min(reported, kNormalRateHz);
    // och_list reports 61.44 even for overclock-capable boards. Only och_get_info after open knows the firmware.
    if (listing && reported == kNormalRateHz) return kMaxRateHz;
    return std::min(reported, kMaxRateHz);
}

uint32_t iqBits(const TuneSettings& s) {
    // Zero selects the 12-bit default and keeps the reserved field zero on legacy Hosts.
    return hostAtLeast(1, 1, 0) && radioOption(s, "iqbits") == "8" ? 8 : 0;
}

std::string mhz(double hz) {
    char b[32];
    snprintf(b, sizeof b, "%.6g", hz / 1e6);
    return b;
}

// The highest manual RX gain of the AD9361's gain tables at f (as for the PlutoSDR); OCH refuses more, and a refused configuration stops
// both streams, so the gain is held within it
double maxRxGain(double f) { return f <= 1.3e9 ? 73 : f <= 4e9 ? 71 : 62; }

uint32_t filterHz(double requestedHz, double rate) {
    const double bandwidth = requestedHz > 0 ? requestedHz : rate * 0.95;
    return (uint32_t)std::llround(std::clamp(bandwidth, kMinBwHz, kMaxBwHz));
}

// ------------------------------------------------------------------ the radio both directions share

// One per serial number while a receiver or a transmitter uses it. Control and lifecycle calls go through ctl (OCH wants them from one
// thread at a time); och_recv and och_send run outside it, under rxIo / txIo, which rebuild() takes after stopping the streams so that no
// receive or send is inside a stream it destroys.
struct OmniRadio {
    och::device* dev = nullptr;
    och::device_info info{};
    std::mutex ctl;
    std::mutex rxIo, txIo;
    och::config cfg{};               // what is configured (the applied sample rate after each change)
    och::stream* rx = nullptr;       // (rxIo and ctl to change)
    och::stream* tx = nullptr;       // (txIo and ctl to change)
    std::atomic<bool> rebuilding{false};
    std::atomic<uint64_t> streamGen{0};   // counts the stream rebuilds: a receive or send that failed in an old stream tries the new one
    // A control command that timed out leaves OCH's handle unable to send any other (every later one fails with IO until the radio is
    // opened again; seen on the radio about once in ten opens with firmware at 3.125 MBd). Set by link(): the receiver then opens the
    // radio again (NativeSource's open retry, or its reconnect when the stream thread ends).
    std::atomic<bool> linkLost{false};
    std::string linkError;           // OCH's words for it (ctl)
    std::mutex evMu;
    std::chrono::steady_clock::time_point evNext{};

    ~OmniRadio() {
        auto& a = ochApi();
        if (rx) a.destroy_stream(rx);
        if (tx) a.destroy_stream(tx);
        if (dev) a.close(dev);
    }
    double rate() const { return cfg.sample_rate; }
    bool rateAllowed(double requested, std::string& err) const {
        const double limit = maxRateHz(info, false);
        if (std::isfinite(requested) && requested <= limit) return true;
        err = "OmniCoreSDR: requested " + mhz(requested) + " Msps exceeds the " + mhz(limit) + " Msps limit of this device and Host";
        return false;
    }
    // (ctl) the result of a control call; a timeout or an I/O failure marks the control link lost
    int link(int r) {
        if ((r == och::TIMEOUT || r == och::IO) && !linkLost) {
            linkError = ochApi().why(r);
            linkLost = true;
            fprintf(stderr, "OmniCoreSDR: the control link stopped answering (%s): the radio is opened again\n", linkError.c_str());
            fflush(stderr);
        }
        return r;
    }

    // The two directions share the USB format. Keep workers waiting through a failed change and its rollback:
    // even an ordinary LO change can stop both streams if older firmware refuses the extended range.
    bool apply(const och::config& next, std::string& err) {
        if (linkLost) { err = "OmniCoreSDR: " + linkError; return false; }
        const och::config before = cfg;
        const bool recreate = next.rx_mask != cfg.rx_mask || next.tx_mask != cfg.tx_mask ||
                              next.usb_iq_bits != cfg.usb_iq_bits ||
                              (next.sample_rate > kNormalRateHz) != (cfg.sample_rate > kNormalRateHz);
        rebuilding = true;
        cfg = next;
        const bool ok = recreate ? rebuild(err) : configure(err);
        if (!ok) {
            cfg = before;
            std::string restoreError;
            if (!linkLost && (cfg.rx_mask || cfg.tx_mask) && !rebuild(restoreError))
                err += " (could not restore previous streams: " + restoreError + ")";
        }
        rebuilding = false;
        return ok;
    }
    void release(int dir) {
        if (dir == och::RX) cfg.rx_mask = 0;
        else cfg.tx_mask = 0;
        rebuilding = true;
        std::string err;
        rebuild(err);
        rebuilding = false;
    }
    // (ctl) Stop and destroy both streams before changing their layout.
    bool rebuild(std::string& err) {
        auto& a = ochApi();
        if (rx) a.stop(rx, 500);
        if (tx) a.stop(tx, 500);
        {
            std::lock_guard<std::mutex> r(rxIo), t(txIo);
            if (rx) { a.destroy_stream(rx); rx = nullptr; }
            if (tx) { a.destroy_stream(tx); tx = nullptr; }
        }
        streamGen++;
        bool ok = true;
        if (cfg.rx_mask || cfg.tx_mask) {
            if (!cfg.tx_mask) cfg.tx_attenuation[0] = cfg.tx_attenuation[1] = kMaxAttenDb;
            ok = configure(err) && open(och::RX, cfg.rx_mask != 0, err) && open(och::TX, cfg.tx_mask != 0, err);
            if (!ok) {
                std::lock_guard<std::mutex> r(rxIo), t(txIo);
                if (rx) { a.destroy_stream(rx); rx = nullptr; }
                if (tx) { a.destroy_stream(tx); tx = nullptr; }
            }
        }
        return ok;
    }
    // (ctl) Apply the shared clock and both analogue filters before opening streams.
    bool configure(std::string& err) {
        auto& a = ochApi();
        // OCH programs both filters before entering overclock, even when only one direction is active.
        if (cfg.sample_rate > kNormalRateHz) cfg.rx_bandwidth = cfg.tx_bandwidth = (uint32_t)kMaxBwHz;
        if (const int r = link(a.configure(dev, &cfg)); r != och::OK) {
            err = "OmniCoreSDR: the configuration was refused: " + a.why(r);
            if (cfg.rx_frequency < 70e6 || cfg.rx_frequency > 6e9 || cfg.tx_frequency < 70e6 || cfg.tx_frequency > 6e9)
                err += " (extended internal LO requires compatible firmware)";
            return false;
        }
        och::config got{};
        got.struct_size = sizeof got;
        if (a.get_config(dev, &got) == och::OK && got.sample_rate > 0) cfg.sample_rate = got.sample_rate;   // OCH may take the nearest rate its clocks can make
        return true;
    }
    // Takes the OCH events off the radio's queue (it is bounded), the trouble ones to the log; at most twice a second, from the stream threads
    void drainEvents() {
        std::unique_lock<std::mutex> lk(evMu, std::try_to_lock);
        if (!lk.owns_lock()) return;
        const auto now = std::chrono::steady_clock::now();
        if (now < evNext) return;
        evNext = now + std::chrono::milliseconds(500);
        och::event e{};
        for (int k = 0; k < 64; k++) {
            e.struct_size = sizeof e;
            if (ochApi().poll_event(dev, &e, 0) != och::OK) break;
            if (e.type == och::EVENT_TRANSPORT || e.type == och::EVENT_HOST_OVERFLOW || e.type == och::EVENT_TX_STARVED) {
                fprintf(stderr, "OmniCoreSDR: %s\n", trimmed(e.message, sizeof e.message).c_str());
                fflush(stderr);
            }
        }
    }

private:
    // OCH's default buffers hold seconds of transmit samples (64 MiB on the host and 32 USB transfers: 6 s at 4 Msps), and write() is
    // paced only once they are full: what OnAir sends would go out seconds late, and go on after a stop. A transmit stream gets transfers
    // of about 5 ms, 16 of them in flight and 32 on the host: about 0.25 s from write() to the antenna. Measured on the radio (USB 3,
    // 4 to 61.44 Msps): fewer in flight (8) or a host ring of about 10 transfers runs the USB queue dry hundreds of times in 6 s; the host
    // ring is counted in transfers because OCH divides it into whole transfers.
    void streamArgs(och::stream_args& args, int dir) const {
        constexpr uint32_t kUnit = 49152;
        const uint32_t rxLimit = rate() > kNormalRateHz ? kFastRxTransfer : kRxTransfer;
        const uint32_t limit = dir == och::TX ? 1048576 : rxLimit;
        const double wireBytes = rate() * (cfg.usb_iq_bits == 8 ? 2 : 3);
        const long units = std::clamp(std::lround(wireBytes * 0.005 / kUnit), 1L, (long)(limit / kUnit));
        args.transfer_bytes = (uint32_t)units * kUnit;
        if (dir == och::TX) {
            args.usb_queue_depth = 16;
            args.host_buffer_bytes = 32 * args.transfer_bytes;
        }
    }
    bool open(int dir, bool on, std::string& err) {
        if (!on) return true;
        auto& a = ochApi();
        och::stream_args args{};
        a.default_stream_args(&args, dir);
        args.format = och::FC32;
        streamArgs(args, dir);
        och::stream* s = nullptr;
        if (const int r = a.create_stream(dev, &args, &s); r != och::OK || !s) {
            err = std::string("OmniCoreSDR: the ") + (dir == och::RX ? "receive" : "transmit") + " stream could not be created: " + a.why(r);
            return false;
        }
        if (dir == och::TX) {
            // och_start refuses a transmit stream with less than two USB transfers queued (2 x transfer_bytes of wire data): silence
            // first. One sample per transfer byte covers two transfers at 8 bits and three at 12 bits.
            std::vector<cf32> zeros(args.transfer_bytes);
            size_t sent = 0;
            for (int k = 0; sent < zeros.size() && k < 100; k++) {
                size_t done = 0;
                const int r = a.send(s, zeros.data() + sent, zeros.size() - sent, &done, 200);
                sent += done;
                if (r != och::OK && r != och::TIMEOUT) break;
            }
        }
        if (const int r = a.start(s); r != och::OK) {
            err = std::string("OmniCoreSDR: the ") + (dir == och::RX ? "receive" : "transmit") + " stream did not start: " + a.why(r);
            a.destroy_stream(s);
            return false;
        }
        std::lock_guard<std::mutex> lk(dir == och::RX ? rxIo : txIo);
        (dir == och::RX ? rx : tx) = s;
        return true;
    }
};

std::mutex gMu;
std::map<std::string, std::weak_ptr<OmniRadio>> gRadios;

// The radio with this serial, opened if no receiver or transmitter of this program has it open yet
std::shared_ptr<OmniRadio> openRadio(const std::string& serial, std::string& err, bool& final) {
    auto& a = ochApi();
    final = false;
    if (!a.ok) { err = "OmniCoreSDR: the OmniCore Host library (omnicore) is missing: install OmniCore Host 0.4.6 or later (0.6.0 or later for firmware v2026.11.07 and newer)"; final = true; return {}; }
    std::lock_guard<std::mutex> lk(gMu);
    if (auto r = gRadios[serial].lock()) return r;
    auto r = std::make_shared<OmniRadio>();
    const int rc = a.open(serial.empty() ? nullptr : serial.c_str(), &r->dev);
    if (rc != och::OK || !r->dev) {
        r->dev = nullptr;
        err = "OmniCoreSDR " + serial + ": cannot open the radio: " + a.why(rc) +
              (rc == och::BUSY ? " (another program, such as och.exe, has it open)" : "") +
              (kOnWindows && rc == och::NOT_FOUND ? " (check the libusbK driver with och-driver check)" : "");
        return {};
    }
    r->info.struct_size = sizeof r->info;
    if (a.get_info(r->dev, &r->info) == och::OK)
        fprintf(stderr, "OmniCoreSDR: opened %s, firmware %s, USB %u Mbit/s\n", trimmed(r->info.serial, sizeof r->info.serial).c_str(),
                trimmed(r->info.firmware, sizeof r->info.firmware).c_str(), r->info.usb_speed_mbps);
    else r->info = {};
    fflush(stderr);
    if (r->info.abi_version && r->info.abi_version != och::kAbi) {
        err = "OmniCoreSDR: this OmniCore Host library speaks ABI " + std::to_string(r->info.abi_version) + ", OnAir knows ABI 1";
        final = true;
        return {};
    }
    a.default_config(&r->cfg);
    r->cfg.rx_mask = r->cfg.tx_mask = 0;
    r->cfg.rx_agc = 0;
    r->cfg.tx_attenuation[0] = r->cfg.tx_attenuation[1] = kMaxAttenDb;
    for (auto it = gRadios.begin(); it != gRadios.end();) it = it->second.expired() ? gRadios.erase(it) : std::next(it);
    gRadios[serial] = r;
    return r;
}

// a note when the rate is more than a USB 2.0 link carries (the radio is still asked for it)
std::string usb2Note(const OmniRadio& r, double rate, int streams) {
    if (r.info.usb_speed_mbps != 480 || rate <= kUsb2RateHz / streams + 1) return "";
    return "this OmniCoreSDR is on USB 2.0, which carries about " + mhz(kUsb2RateHz / streams) + " Msps here without loss; samples may be lost at " +
           mhz(rate) + " Msps (a USB 3 port carries the full rate)";
}

} // namespace

// ------------------------------------------------------------------ receive

class OmniSource : public NativeSource {
public:
    explicit OmniSource(std::string serial) : serial_(std::move(serial)) {}
    ~OmniSource() override { stop(); }

    std::string statusNote() const override {
        const uint64_t h = hostOverflows_.load(), d = devOverflows_.load();
        if (!h && !d) return {};
        char b[160];
        snprintf(b, sizeof b, "OmniCoreSDR: %llu host / %llu radio overflows (samples lost)", (unsigned long long)h, (unsigned long long)d);
        return b;
    }

protected:
    bool openDevice(const TuneSettings& s, std::string& err) override {
        bool final = false;
        auto r = openRadio(serial_, err, final);
        if (!r) { if (final) openFailure_ = OpenFailure::Final; return false; }
        radio_ = r;
        hostOverflows_ = devOverflows_ = 0;
        return configure(s, err, false);
    }
    // OCH changes the rate of running streams itself (it pauses and resumes them): no restart of the stream thread for a new rate
    bool restartForRate() const override { return false; }
    bool configure(const TuneSettings& s, std::string& err, bool live) override {
        if (!radio_) return false;
        OmniRadio& r = *radio_;
        std::lock_guard<std::mutex> lk(r.ctl);
        if (!ownsRx_ && r.cfg.rx_mask) {
            err = "OmniCoreSDR: the receive stream is already open";
            openFailure_ = OpenFailure::Final;
            return false;
        }
        const double f = s.centerHz;
        const double tuneHz = ppmCorrectedHz(f, radioPpm(s));
        const double lo = minFreqHz();
        const bool low = tuneHz < lo;
        if (!std::isfinite(tuneHz) || tuneHz < 0 || (low && lo > 47e6) || tuneHz > maxFreqHz()) {
            err = "OmniCoreSDR: the AD9361 tunes " + mhz(lo) + " to " + mhz(maxFreqHz()) + " MHz; " + mhz(f) + " MHz cannot be set";
            if (!live) openFailure_ = OpenFailure::Final;
            return false;
        }
        const double offset = low ? tuneHz - lo : 0;
        double output = std::max(s.sampleRate > 0 ? s.sampleRate : 10e6, kMinRateHz);
        double want = output;
        if (!captureRate(r, offset, output, want, err)) {
            openFailure_ = OpenFailure::Final;
            return false;
        }
        och::config c = r.cfg;
        c.sample_rate = (uint32_t)std::llround(want);
        c.rx_frequency = (uint64_t)std::llround(low ? lo : tuneHz);
        c.rx_bandwidth = filterHz(low ? output - 2 * offset : s.basebandFilterHz, want);
        const double g = std::clamp(std::round(s.gainDb), 0.0, maxRxGain(tuneHz));
        c.rx_gain[0] = c.rx_gain[1] = g;
        c.rx_mask = radioOption(s, "rxport", "rx1") == "rx2" ? 2 : 1;
        const uint32_t bits = iqBits(s);
        // Joining a running TX inherits its layout. Only a later setting change switches both streams.
        if (!c.tx_mask || (ownsRx_ && bits != requestedBits_)) c.usb_iq_bits = bits;
        const bool ok = r.apply(c, err);
        if (!ok && !r.linkLost) return false;
        if (r.linkLost) {   // the handle can send no more commands: open the radio again (start(): its retry; a retune: the stream thread)
            err = "OmniCoreSDR: the radio's control link stopped answering (" + r.linkError + ")";
            if (!live) openFailure_ = OpenFailure::Retry;
            return false;
        }
        ownsRx_ = true;
        requestedBits_ = bits;
        rate_ = low ? output : r.rate();
        requested_ = s.sampleRate;
        // Publish the new mixer settings together after OCH accepted the change. The RX thread owns the filter.
        if (offset != shiftHz_ || r.rate() != inputHz_ || rate_ != outputHz_) {
            shiftHz_ = offset;
            inputHz_ = r.rate();
            outputHz_ = rate_;
            tuneGen_++;
        }
        checkRate(std::max(s.sampleRate, kMinRateHz), err);
        if (low) {
            addNote(err, "OmniCoreSDR: 47 MHz LO, " + mhz(r.rate()) + " Msps capture, digital tuning to " +
                         mhz(f) + " MHz at " + mhz(rate_) + " Msps");
            if (output - 2 * offset > kMaxBwHz)
                addNote(err, "experimental RX: part of the channel is outside the 56 MHz analogue bandwidth and may be strongly attenuated");
        }
        addNote(err, usb2Note(r, r.rate(), r.cfg.tx_mask ? 2 : 1));
        if (g < s.gainDb - 0.5) {
            char b[120];
            snprintf(b, sizeof b, "the AD9361 gives at most %.0f dB of gain at %s MHz", g, mhz(f).c_str());
            addNote(err, b);
        }
        return true;
    }
    void closeDevice() override {
        if (!radio_) return;
        {
            std::lock_guard<std::mutex> lk(radio_->ctl);
            if (ownsRx_) radio_->release(och::RX);
            ownsRx_ = false;
        }
        radio_.reset();
    }
    void streamLoop() override {
        std::shared_ptr<OmniRadio> r = radio_;
        if (!r) return;
        auto& a = ochApi();
        conv_.resize(kChunk);
        ChannelFilter filter;
        std::vector<cf32> channel;
        uint64_t activeTune = 0;
        bool mixing = false;
        while (run_) {
            const uint64_t tune = tuneGen_;
            if (tune != activeTune) {
                std::lock_guard<std::mutex> lk(r->ctl);
                activeTune = tuneGen_;
                mixing = shiftHz_ != 0;
                if (mixing && !filter.configure(inputHz_, shiftHz_, outputHz_)) return;
            }
            r->drainEvents();
            if (r->linkLost) return;   // NativeSource closes the radio and opens it again (OCH's handle sends no more commands)
            uint64_t gen;
            int rc;
            size_t got = 0;
            och::metadata m{};
            m.struct_size = sizeof m;
            {
                std::lock_guard<std::mutex> lk(r->rxIo);
                och::stream* st = r->rx;
                if (!st && !r->rebuilding) return;   // check while holding rxIo, before a new stream can replace it
                gen = r->streamGen;
                rc = st ? a.recv(st, conv_.data(), kChunk, &got, &m, 100) : och::TIMEOUT;
            }
            if (rc == och::OK) {
                if (m.flags & och::META_HOST_OVERFLOW) hostOverflows_++;
                if (m.flags & och::META_DEVICE_OVERFLOW) devOverflows_++;
                if (activeTune != tuneGen_ || r->rebuilding) continue;
                if (mixing) {
                    if (m.flags & (och::META_START | och::META_DISCONTINUITY)) filter.reset();
                    channel.clear();
                    filter.process(conv_.data(), got, channel);
                    if (activeTune == tuneGen_) push(channel.data(), channel.size());
                } else {
                    push(conv_.data(), got);
                }
                continue;
            }
            if (rc == och::TIMEOUT || r->rebuilding || gen != r->streamGen) {   // OCH reconfiguring (returns at once), or a new stream on its way
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            const std::string e = a.why(rc);
            if (run_) { fprintf(stderr, "OmniCoreSDR: the receive stream ended: %s\n", e.c_str()); fflush(stderr); }
            return;   // NativeSource opens the radio again
        }
    }

private:
    // The entire output spectrum must fit between the input Nyquist edges after mixing.
    // Keep the hardware clock steady across nearby tunes and allow for OCH rounding it by a few Hz.
    static bool captureRate(const OmniRadio& r, double offset, double& output, double& capture, std::string& err) {
        if (!r.rateAllowed(output, err)) return false;
        const double limit = maxRateHz(r.info, false);
        if (offset < 0) {
            const double available = limit + 2 * offset - 1000;
            if (available < kMinRateHz) {
                err = "OmniCoreSDR: this low frequency needs more than " + mhz(limit) + " Msps with a 47 MHz LO";
                return false;
            }
            output = std::min(output, available);
        }
        const double need = offset < 0 ? output - 2 * offset + 1000 : output;
        if (r.cfg.tx_mask) {
            if (need > r.rate() + 1) {
                err = "OmniCoreSDR: receive and transmit share one sample rate; the transmitter runs at " + mhz(r.rate()) +
                      " Msps, this needs " + mhz(need) + " Msps: stop the transmission first";
                return false;
            }
            capture = r.rate();
        } else if (offset < 0) {
            const double ceiling = need <= kNormalRateHz ? std::min(limit, kNormalRateHz) : limit;
            capture = std::min(ceiling, std::ceil(need / 0.95 / 5e6) * 5e6);
        }
        return true;
    }

    std::atomic<uint64_t> tuneGen_{0};
    double shiftHz_ = 0, inputHz_ = 0, outputHz_ = 0;   // protected by radio_->ctl

    std::string serial_;
    std::shared_ptr<OmniRadio> radio_;
    bool ownsRx_ = false;
    uint32_t requestedBits_ = 0;
    std::atomic<uint64_t> hostOverflows_{0}, devOverflows_{0};
};

// ------------------------------------------------------------------ transmit

// The transmit output through och_send (float I/Q, full scale 1.0, quantised to the AD9361's 12 bits by OCH). The gain OnAir shows is the
// AD9361's TX attenuation as a negative number: -89.75 dB (least power) to 0 dB (most), in 0.25 dB steps.
class OmniTx : public TxSink {
public:
    explicit OmniTx(std::string serial) : serial_(std::move(serial)) {}
    ~OmniTx() override { close(); }

    bool open(const TxTune& t, std::string& err) override {
        close();
        bool final = false;
        auto r = openRadio(serial_, err, final);
        if (!r) return false;
        std::lock_guard<std::mutex> lk(r->ctl);
        if (r->cfg.tx_mask) { err = "OmniCoreSDR: the transmit stream is already open"; return false; }
        if (t.channel < 0 || t.channel > 1) { err = "the OmniCoreSDR has two transmit outputs (TX1, TX2)"; return false; }
        double rate;
        if (!r->rateAllowed(t.sampleRate, err)) return false;
        if (r->cfg.rx_mask) {
            if (t.sampleRate > r->rate() + 1) {
                err = "OmniCoreSDR: receive and transmit share one sample rate; the receiver runs at " + mhz(r->rate()) + " Msps, the transmission needs " +
                      mhz(t.sampleRate) + " Msps: stop the receiver first, or use a lower rate";
                return false;
            }
            rate = r->rate();
        } else {
            if (t.sampleRate < kMinRateHz - 1) { err = "OmniCoreSDR: the AD9361 runs from 2.084 Msps up; " + mhz(t.sampleRate) + " Msps is below that"; return false; }
            rate = t.sampleRate;
        }
        och::config c = r->cfg;
        if (!apply(t, rate, c, err)) return false;
        if (!r->apply(c, err)) return false;
        owns_ = true;
        radio_ = r;
        rate_ = r->rate();
        rateAsked_ = t.sampleRate;
        addNote(err, usb2Note(*r, rate_, r->cfg.rx_mask ? 2 : 1));
        return true;
    }

    bool write(const cf32* x, size_t n, std::string& err) override {
        if (!radio_) { err = "the OmniCoreSDR is not open for transmitting"; return false; }
        OmniRadio& r = *radio_;
        auto& a = ochApi();
        // the handle sends no more commands: the transmission ends, so that the radio can be opened again
        if (r.linkLost) { err = "the OmniCoreSDR's control link stopped answering: start the transmission again"; return false; }
        size_t i = 0;
        auto progress = std::chrono::steady_clock::now();
        while (i < n) {
            r.drainEvents();
            uint64_t gen;
            int rc;
            size_t done = 0;
            {
                std::lock_guard<std::mutex> lk(r.txIo);
                gen = r.streamGen;
                rc = r.tx ? a.send(r.tx, x + i, n - i, &done, 500) : och::TIMEOUT;
            }
            i += done;
            if (done) progress = std::chrono::steady_clock::now();
            if (rc == och::OK && done) continue;
            if (rc == och::OK || rc == och::TIMEOUT || r.rebuilding || gen != r.streamGen) {   // a full queue, OCH reconfiguring (returns at once), or a new stream on its way
                if (std::chrono::steady_clock::now() - progress > std::chrono::seconds(20)) { err = "the OmniCoreSDR stopped taking samples"; return false; }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            err = "the OmniCoreSDR stopped taking samples: " + a.why(rc);
            return false;
        }
        return true;
    }

    bool retune(const TxTune& t, std::string& err) override {
        if (!radio_) { err = "the OmniCoreSDR is not open for transmitting"; return false; }
        OmniRadio& r = *radio_;
        std::lock_guard<std::mutex> lk(r.ctl);
        if (std::fabs(t.sampleRate - rateAsked_) > 1) { err = "OmniCoreSDR: the transmit sample rate changes only when the transmission starts again"; return false; }
        if (t.channel < 0 || t.channel > 1) { err = "the OmniCoreSDR has two transmit outputs (TX1, TX2)"; return false; }
        och::config c = r.cfg;
        if (!apply(t, r.rate(), c, err)) return false;
        return r.apply(c, err);
    }

    void close() override {
        if (!radio_) return;
        {
            std::lock_guard<std::mutex> lk(radio_->ctl);
            if (owns_) {
                {   // the samples already queued go out (OCH pads the last USB block with silence)
                    std::lock_guard<std::mutex> io(radio_->txIo);
                    if (radio_->tx) ochApi().flush(radio_->tx, 300);
                }
                radio_->release(och::TX);
            }
            owns_ = false;
        }
        radio_.reset();
    }
    double sampleRate() const override { return rate_; }
    bool fullDuplex() const override { return true; }
    std::string name() const override { return "OmniCoreSDR"; }

private:
    // the transmit part of the configuration
    static bool apply(const TxTune& t, double rate, och::config& c, std::string& err) {
        TuneSettings ts;
        ts.radio = t.radio;
        const double hz = ppmCorrectedHz(txRadioHz(t), radioPpm(ts));
        if (!std::isfinite(hz) || hz < minFreqHz() || hz > maxFreqHz()) {
            err = "OmniCoreSDR: the AD9361 transmits " + mhz(minFreqHz()) + " to " + mhz(maxFreqHz()) + " MHz; " + mhz(txRadioHz(t)) + " MHz cannot be set";
            return false;
        }
        c.sample_rate = (uint32_t)std::llround(rate);
        if (!c.rx_mask && (!c.tx_mask || ts.radio.count("iqbits"))) c.usb_iq_bits = iqBits(ts);
        c.tx_mask = t.channel == 1 ? 2 : 1;
        c.tx_frequency = (uint64_t)std::llround(hz);
        c.tx_bandwidth = filterHz(t.bandwidthHz, rate);
        const double atten = std::clamp(std::round(-t.gainDb * 4) / 4, 0.0, kMaxAttenDb);
        c.tx_attenuation[0] = c.tx_attenuation[1] = atten;
        return true;
    }

    std::string serial_;
    std::shared_ptr<OmniRadio> radio_;
    bool owns_ = false;
    double rate_ = 0, rateAsked_ = 0;
};

// ------------------------------------------------------------------ the list

void listOmnicore(std::vector<DeviceInfo>& out) {
    auto& a = ochApi();
    if (!a.ok) return;
    size_t count = 0;
    if (a.list(nullptr, 0, &count) != och::OK || count == 0) return;
    std::vector<och::device_info> v(count);
    for (auto& info : v) info.struct_size = sizeof info;
    if (a.list(v.data(), v.size(), &count) != och::OK) return;
    v.resize(std::min(count, v.size()));
    for (const auto& i : v) {
        DeviceInfo d;
        d.kind = DeviceInfo::Native;
        d.board = "omnicore";
        d.serial = trimmed(i.serial, sizeof i.serial);
        d.nativeArgs = d.serial;
        const std::string nm = trimmed(i.name, sizeof i.name);
        d.name = (nm.empty() ? std::string("OmniCoreSDR") : nm) + (d.serial.empty() ? "" : " " + d.serial) + " (native, experimental)";
        d.minRateHz = kMinRateHz; d.maxRateHz = maxRateHz(i, true);
        if (i.usb_speed_mbps == 480) d.steadyRateHz = kUsb2RateHz;
        d.gainMinDb = 0; d.gainMaxDb = 73;
        d.gainNote = "the AD9361's RX gain: at most 73 dB to 1.3 GHz, 71 dB to 4 GHz, 62 dB above";
        d.minFreqHz = minFreqHz(); d.maxFreqHz = maxFreqHz();
        d.canTransmit = true;
        d.txFullDuplex = true;
        d.txChannels = 2;
        d.txMinRateHz = kMinRateHz; d.txMaxRateHz = d.maxRateHz;
        d.txGainMinDb = -kMaxAttenDb; d.txGainMaxDb = 0;
        d.txGainNote = "the AD9361's TX attenuation shown as a gain: -89.75 dB (least power) to 0 dB (most), 0.25 dB steps";
        d.settings = {ppmSetting(0.01),
                      choiceSetting("rxport", "RX input", "Changing the input restarts the active streams.",
                                    {"rx1", "rx2"}, {"RX1", "RX2"}, "rx1")};
        if (hostAtLeast(1, 1, 0))
            d.settings.push_back(choiceSetting("iqbits", "USB IQ width", "Shared by RX and TX. 8 bit reduces USB traffic and requires compatible firmware. Changing width restarts both streams.",
                                               {"12", "8"}, {"12 bit", "8 bit"}, "12"));
        out.push_back(d);
    }
}

std::unique_ptr<IqSource> makeOmnicore(const DeviceInfo& d) { return std::make_unique<OmniSource>(d.nativeArgs); }
std::unique_ptr<TxSink> makeOmnicoreTx(const DeviceInfo& d) { return std::make_unique<OmniTx>(d.nativeArgs); }

} // namespace native

} // namespace dect2
