// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Kristijonas Adomaitis and OnAir contributors

// The radio for a mode: with two or more radios connected, choosing a mode moves to a free radio that can receive it when the selected one cannot, and the
// mode list judges all of them. The rules are in core/src/station/station.cpp (docs/STATION-3.8.md); this file maps them to the device list.
#include "../app.h"
#include "dect2/engine/device_claims.h"
#include "dect2/engine/mode_tuning.h"
#include "dect2/engine/rate_choice.h"
#include "dect2/station/station.h"

using namespace dect2;
namespace st = dect2::station;

namespace {

struct Set {
    std::vector<st::Radio> radios;
    std::vector<int> dev;       // radios[i] is a.devices[dev[i]]
    std::vector<bool> busy;     // held by another receiver
    int current = -1;           // the selected one, -1: the test signal, a file, a sound card
};

Set radiosOf(const App& a) {
    Set s;
    for (int i = 0; i < (int)a.devices.size(); i++) {
        const DeviceInfo& d = a.devices[(size_t)i];
        if (!d.isRadio() || !d.canReceive) continue;
        st::Radio r;
        r.id = deviceClaimKey(d); if (r.id.empty()) r.id = d.name;
        r.name = d.name; r.minHz = rxTuneMinHz(d); r.maxHz = d.maxFreqHz; r.maxRateHz = rateLimitsOf(d).maxHz;
        r.autoPick = !d.tunesAtDial();   // #798: an IQ stream says 0 to 281e12 MHz, so it would win every mode
        if (i == a.devIdx) s.current = (int)s.radios.size();
        const int h = deviceHolder(d);
        s.radios.push_back(r); s.dev.push_back(i); s.busy.push_back(h != 0 && h != a.rxId);
    }
    return s;
}

// the mode list asks for every visible row of a frame: one look at the devices per frame and receiver
const Set& radiosThisFrame(const App& a) {
    static Set s; static int frame = -1, rx = -1;
    if (frame != ImGui::GetFrameCount() || rx != a.rxId) { s = radiosOf(a); frame = ImGui::GetFrameCount(); rx = a.rxId; }
    return s;
}

st::ModeNeed needOf(const ModeDef& m) { st::ModeNeed n; n.freqHz = m.bandMinMhz * 1e6; n.minRateHz = m.minRateMsps * 1e6; return n; }

const char* missingText(st::Missing m) {
    switch (m) {
    case st::Missing::RadioRange: return tr("no radio here reaches this frequency");
    case st::Missing::RadioRate: return tr("needs a radio with a higher sample rate");
    case st::Missing::NoRadioFree: return tr("no free radio connected");
    }
    return "";
}

}  // namespace

bool radiosFit(const App& a, const ModeDef& m, bool& ok, std::string& reason) {
    const Set& s = radiosThisFrame(a);
    if (s.radios.size() < 2 || s.current < 0) return false;
    const st::Verdict v = st::assess(s.radios, needOf(m), s.busy);
    ok = v.ok;
    reason.clear();
    for (st::Missing x : v.missing) { if (!reason.empty()) reason += ", "; reason += missingText(x); }
    return true;
}

std::string radioUseLine(const App& a, const ModeDef& m) {
    const Set& s = radiosThisFrame(a);
    if (s.radios.size() < 2 || s.current < 0) return std::string();
    const st::Verdict v = st::assess(s.radios, needOf(m), s.busy);
    return v.ok ? s.radios[(size_t)v.radio].name : std::string();
}

void radioAutoPick(App& a, bool onlyIfBusy) {
    {   // 5.3: the old window had its own switch for this
        auto& p = plat::prefs();
        if (!p.getB("myStationAuto", true)) { p.setB("modeKeepRadio", true); p.setB("myStationAuto", true); }
        if (p.getB("modeKeepRadio", false)) return;   // #868: the radio is kept
    }
    const Set s = radiosOf(a);
    if (s.radios.size() < 2 || s.current < 0) return;   // the test signal or a file stay what they are
    // a Hamlib rig (IC-7300 ...) is chosen by the user and hears audio at 48 kHz: judged by the IQ rate a mode asks for it would always lose to an SDR (#707)
    if (a.devices[(size_t)a.devIdx].kind == DeviceInfo::Hamlib) return;
    if (onlyIfBusy && !s.busy[(size_t)s.current]) return;   // Start never overrules a radio that is free
    modeInfoFill();
    const ModeDef* cur = nullptr;
    for (const auto& m : allModes()) if (modeSelected(a, m)) { cur = &m; break; }
    if (!cur) return;
    st::ModeNeed n = needOf(*cur);
    if (a.freqMhz > 0) n.freqHz = a.freqMhz * 1e6;   // where the mode opens now (#707), not its band's lowest edge: a radio that reaches it stays
    const int want = st::pickRadio(s.radios, n, s.current, s.busy);
    if (want == s.current) return;
    a.devIdx = s.dev[(size_t)want];
    a.tune.biasTee = false;   // antenna power set for another radio is never carried over
    a.engine.log("using " + s.radios[(size_t)want].name + " for this mode");
}
