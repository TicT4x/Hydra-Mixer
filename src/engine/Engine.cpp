#include "Engine.h"
#include "VacStream.h"
#include "core/HiResFir.h"
#include "state/VacControl.h"

#include <algorithm>
#include <map>
#include <numeric>

#ifndef NOMINMAX
 #define NOMINMAX
#endif
#include <windows.h>
#include <avrt.h>
#include <intrin.h>
#pragma comment (lib, "avrt.lib")

namespace hydra
{
namespace
{
juce::NormalisableRange<float> faderRange()
{
    juce::NormalisableRange<float> r (-60.0f, 12.0f, 0.1f);
    r.setSkewForCentre (-15.0f);
    return r;
}

/** Level of one stem: the range of a channel fader (-60 dB = off, up to +12 dB), so its fader has the same scale. */
juce::NormalisableRange<float> stemGainRange() { return faderRange(); }

juce::NormalisableRange<float> logRange (float lo, float hi)
{
    return { lo, hi,
             [] (float s, float e, float n) { return s * std::pow (e / s, n); },
             [] (float s, float e, float v) { return std::log (v / s) / std::log (e / s); },
             [] (float, float, float v) { return v; } };
}

juce::NormalisableRange<float> linRange (float lo, float hi, float step = 0.0f)
{
    return { lo, hi, step };
}
} // namespace

//==============================================================================
dsp::GateSettings GateFx::settings (float voiceProbability) const
{
    dsp::GateSettings g;
    g.thresholdDb = thr->get();
    g.rangeDb = range->get();
    g.attackMs = attack->get();
    g.holdMs = hold->get();
    g.releaseMs = release->get();
    g.sidechain = scOn->isOn();
    g.sidechainHz = scFreq->get();
    g.voiceKey = voice->isOn();
    g.voiceThreshold = voiceThr->get() * 0.01f;
    g.voice = voiceProbability;
    return g;
}

dsp::CompSettings CompFx::settings() const
{
    dsp::CompSettings c;
    c.inputDb = input->get();
    c.thresholdDb = thr->get();
    c.ratio = ratio->get();
    c.kneeDb = knee->get();
    c.attackMs = attack->get();
    c.releaseMs = release->get();
    c.makeupDb = makeup->get();
    c.autoMakeup = autoGain->isOn();
    c.character = juce::roundToInt (character->get());
    c.valve = juce::roundToInt (valve->get());
    c.colorPct = color->get();
    c.mixPct = mix->get();
    c.sidechainHp = scOn->isOn();
    c.sidechainHz = scFreq->get();
    return c;
}

void StemsFx::gains (float* out) const noexcept
{
    const bool guitar = stems::hasGuitar (juce::roundToInt (mode->get()));
    auto idx = [guitar] (int k) { return ! guitar && k == stems::guitar ? (int) stems::rest : k; };   // Live: guitar = rest
    bool anySolo = false;
    for (int k = 0; k < stems::numStems; ++k) anySolo = anySolo || (solo[(size_t) idx (k)]->isOn());
    for (int k = 0; k < stems::numStems; ++k)
    {
        const auto i = (size_t) idx (k);
        const bool audible = anySolo ? solo[i]->isOn() : ! mute[i]->isOn();   // a soloed stem plays even if muted
        out[k] = audible ? dbToGain (gain[i]->get()) : 0.0f;
    }
}

void StemsFx::mixes (stems::StemMix* out) const noexcept
{
    float g[stems::numStems];
    gains (g);
    const bool guitar = stems::hasGuitar (juce::roundToInt (mode->get()));
    const bool adv = advanced->isOn();
    for (int k = 0; k < stems::numStems; ++k)
    {
        if (! adv) { out[k] = stems::StemMix::gain (g[k]); continue; }
        const auto i = (size_t) (! guitar && k == stems::guitar ? (int) stems::rest : k);   // Live: guitar = rest
        // Side mutes, then mono (the sides still in, summed: one side alone keeps its level), then pan, then gain.
        const float sl = muteL[i]->isOn() ? 0.0f : 1.0f, sr = muteR[i]->isOn() ? 0.0f : 1.0f;
        float ll = sl, lr = 0.0f, rl = 0.0f, rr = sr;
        if (mono[i]->isOn())
        {
            const float h = sl > 0.0f && sr > 0.0f ? 0.5f : 1.0f;
            ll = rl = sl * h;
            lr = rr = sr * h;
        }
        const float p = pan[i]->get();
        const float pl = p > 0.0f ? 1.0f - p : 1.0f, pr = p < 0.0f ? 1.0f + p : 1.0f;
        out[k] = { g[k] * pl * ll, g[k] * pl * lr, g[k] * pr * rl, g[k] * pr * rr, width[i]->get() * 0.01f };
    }
}

dsp::DenoiserSettings DenoiserFx::settings() const
{
    dsp::DenoiserSettings d;
    d.mode = juce::roundToInt (mode->get());
    d.amount = amount->get() * 0.01f;
    return d;
}

//==============================================================================
Engine::Engine()
{
    ticksToSeconds = 1.0 / (double) juce::Time::getHighResolutionTicksPerSecond();
    silence.assign (kMaxBlock, 0.0f);

    createParams();

    types.add (juce::AudioIODeviceType::createAudioIODeviceType_ASIO());
    types.add (juce::AudioIODeviceType::createAudioIODeviceType_WASAPI (juce::WASAPIDeviceMode::exclusive));
    types.add (juce::AudioIODeviceType::createAudioIODeviceType_WASAPI (juce::WASAPIDeviceMode::sharedLowLatency));
    types.add (juce::AudioIODeviceType::createAudioIODeviceType_WASAPI (juce::WASAPIDeviceMode::shared));
    while (types.contains (nullptr)) types.removeObject (nullptr);
    rescanDevices();
    opener = std::make_unique<StreamOpener> (types);

    for (int i = 0; i < kMaxInputs; ++i)
    {
        inputs[(size_t) i].index = i;
        prepareDenoiser (inputs[(size_t) i].denoisers[0]);   // the first one always exists (UI shows its state)
        inputs[(size_t) i].name = "Input " + juce::String (i + 1);
        inputs[(size_t) i].spectrum.ring.allocate (2, 16384);
        inputs[(size_t) i].spectrum.preRing.allocate (2, 16384);
        inputs[(size_t) i].l.assign (kMaxBlock, 0.0f);
        inputs[(size_t) i].r.assign (kMaxBlock, 0.0f);
        inputs[(size_t) i].recL.assign (kMaxBlock, 0.0f);
        inputs[(size_t) i].recR.assign (kMaxBlock, 0.0f);
    }
    for (int b = 0; b < kMaxBuses; ++b)
    {
        buses[(size_t) b].index = b;
        buses[(size_t) b].name = busLabel (b);
        buses[(size_t) b].spectrum.ring.allocate (2, 16384);
        buses[(size_t) b].spectrum.preRing.allocate (2, 16384);
        buses[(size_t) b].l.assign (kMaxBlock, 0.0f);
        buses[(size_t) b].r.assign (kMaxBlock, 0.0f);
    }
    for (int t = 0; t < kMaxRecTracks; ++t)
    {
        auto& rt = recTracks[(size_t) t];
        rt.index = t;
        rt.name = "Track " + juce::String (t + 1);
        rt.spectrum.ring.allocate (2, 8192);      // EQ window of a track (FFT 4096)
        rt.spectrum.preRing.allocate (2, 8192);
        rt.l.assign (kMaxBlock, 0.0f);
        rt.r.assign (kMaxBlock, 0.0f);
        trackL[(size_t) t] = rt.l.data();
        trackR[(size_t) t] = rt.r.data();
    }
    for (int ch = 0; ch < kNumChannels; ++ch)
        if (isFxChannel (ch)) fxOf (ch).scKey.assign (kMaxBlock, 0.0f);
    // What the recorder needs from the mixer: names and kind of the recorded inputs, the tracks' processing.
    recorder.inputName = [this] (int i) { return inputs[(size_t) i].name; };
    recorder.inputIsMono = [this] (int i) { return inputs[(size_t) i].source.mono || inputs[(size_t) i].source.kind == IoTarget::Kind::None; };
    recorder.renderTracks = [this] (float* const* l, float* const* r, int T, int n, bool mixer) { renderTracksOffline (l, r, T, n, mixer); };
    recorder.resetTracks = [this] { for (auto& t : recTracks) resetTrackFx (t); };
    recorder.trackLatency = [this] (int t)
    {
        const auto& rt = recTracks[(size_t) t];
        return rt.plugins.getTotalLatency() + rt.dspLatency.load() + rt.stemsLatency.load() + rt.transposeLatency.load();
    };
    recorder.trackAudible = [this] (int t)
    {
        bool anySolo = false;
        for (int k = 0; k < recorder.getNumTracks(); ++k) anySolo |= recTracks[(size_t) k].solo->isOn();
        const auto& rt = recTracks[(size_t) t];
        return anySolo ? rt.solo->isOn() : ! rt.mute->isOn();
    };
    recorder.needsRealtime = [this]
    {
        for (int t = 0; t < recorder.getNumTracks(); ++t)
            if (recTracks[(size_t) t].plugins.hasBuiltin (Fx::stems) && recTracks[(size_t) t].stems.on->isOn()) return true;
        return false;
    };
    buses[0].output.kind = IoTarget::Kind::Master; // A1 = master device channels 1/2
    playL.assign (kMaxBlock, 0.0f);
    playR.assign (kMaxBlock, 0.0f);

    calibrateCycles();
    startTimerHz (10);
    macroTimer.tick = [this] { updateRackMacros(); updateVoiceRacks(); syncPluginSwitches(); };
    macroTimer.startTimerHz (50);
}

void Engine::calibrateCycles()
{
    // TSC cycles per high-resolution tick, refined every timer tick over the whole run (QueryThreadCycleTime counts
    // in TSC cycles). Message thread.
    const uint64_t c = __rdtsc();
    const auto t = juce::Time::getHighResolutionTicks();
    if (calibTicks == 0) { calibCycles = c; calibTicks = t; return; }
    if (t - calibTicks > (juce::int64) (0.2 / ticksToSeconds) && c > calibCycles)
        cyclesPerTick.store ((double) (c - calibCycles) / (double) (t - calibTicks), std::memory_order_relaxed);
}

Engine::~Engine()
{
    stopTimer();
    macroTimer.stopTimer();
    for (auto& s : inputs)
        if (s.midiDevice.isNotEmpty()) { midiHub->removeListener (s.midiDevice, &s.midiQueue); s.midiDevice.clear(); }
    closeMaster();
    opener.reset();   // finishes closing what it was given (it uses the device types)
    for (auto& s : inputs) { s.plugins.clear(); releaseStems (s); }
    stemsGraveyard.clear();
    for (auto& b : buses)  { b.plugins.clear(); releaseStems (b); }
    for (auto& t : recTracks) { t.plugins.clear(); releaseStems (t); }
}

juce::String Engine::channelPrefix (int ch)
{
    if (isRecTrackChannel (ch)) return "rt" + juce::String (ch - kRecTrackBase + 1) + ".";
    return ch < kMaxInputs ? "in" + juce::String (ch + 1) + "." : "bus." + busCode (ch - kMaxInputs) + ".";
}

juce::String Engine::channelName (int ch) const
{
    if (isRecTrackChannel (ch)) return recTracks[(size_t) (ch - kRecTrackBase)].name;
    if (juce::isPositiveAndBelow (ch, kMaxInputs)) return inputs[(size_t) ch].name;
    if (juce::isPositiveAndBelow (ch - kMaxInputs, kMaxBuses)) return buses[(size_t) (ch - kMaxInputs)].name;
    return {};
}

bool Engine::isChannelActive (int ch) const noexcept
{
    if (isRecTrackChannel (ch)) return ch - kRecTrackBase < recorder.getNumTracks();
    if (juce::isPositiveAndBelow (ch, kMaxInputs)) return isInputActive (ch);
    if (juce::isPositiveAndBelow (ch - kMaxInputs, kMaxBuses)) return isBusActive (ch - kMaxInputs);
    return false;
}

static void createCompParams (ParamRegistry& params, CompFx& c, const juce::String& idPrefix, const juce::String& namePrefix)
{
    c.on       = &params.addToggle (idPrefix + "on", namePrefix + "On");
    c.input    = &params.add (idPrefix + "input", namePrefix + "Input", ParamType::Continuous, linRange (-24, 24, 0.1f), 0.0f, " dB");
    c.thr      = &params.add (idPrefix + "thr", namePrefix + "Threshold", ParamType::Continuous, linRange (-60, 0, 0.1f), -20.0f, " dB");
    c.ratio    = &params.add (idPrefix + "ratio", namePrefix + "Ratio", ParamType::Continuous, logRange (1.0f, 20.0f), 3.0f, ":1");
    c.knee     = &params.add (idPrefix + "knee", namePrefix + "Knee", ParamType::Continuous, linRange (0, 24, 0.1f), 6.0f, " dB");
    c.attack   = &params.add (idPrefix + "attack", namePrefix + "Attack", ParamType::Continuous, logRange (0.1f, 200.0f), 5.0f, " ms");
    c.release  = &params.add (idPrefix + "release", namePrefix + "Release", ParamType::Continuous, logRange (5.0f, 3000.0f), 150.0f, " ms");
    c.makeup   = &params.add (idPrefix + "makeup", namePrefix + "Makeup", ParamType::Continuous, linRange (-12, 24, 0.1f), 0.0f, " dB");
    c.autoGain = &params.addToggle (idPrefix + "auto", namePrefix + "Auto Makeup");
    c.character = &params.addChoice (idPrefix + "char", namePrefix + "Character", { "Clean", "Opto" }, dsp::CompSettings::clean);
    juce::StringArray valves;
    for (int v = 0; v < dsp::CompSettings::numValves; ++v) valves.add (dsp::ValveStage::model (v).name);
    c.valve    = &params.addChoice (idPrefix + "valve", namePrefix + "Valve", valves, dsp::CompSettings::valveOff);
    c.color    = &params.add (idPrefix + "color", namePrefix + "Valve Color", ParamType::Continuous, linRange (0, 200, 1.0f), 100.0f, " %");
    c.mix      = &params.add (idPrefix + "mix", namePrefix + "Mix", ParamType::Continuous, linRange (0, 100, 1.0f), 100.0f, " %");
    c.scOn     = &params.addToggle (idPrefix + "sc", namePrefix + "Sidechain HP");
    c.scFreq   = &params.add (idPrefix + "sc.freq", namePrefix + "Sidechain HP Freq", ParamType::Continuous, logRange (20.0f, 500.0f), 100.0f, " Hz");
}

static void createUtilityParams (ParamRegistry& params, UtilityFx& u, const juce::String& idPrefix, const juce::String& namePrefix)
{
    u.on       = &params.addToggle (idPrefix + "on", namePrefix + "On");
    u.phase    = &params.addToggle (idPrefix + "phase", namePrefix + "Phase Invert");
    u.channel  = &params.addChoice (idPrefix + "channel", namePrefix + "Channel", { "Left", "Stereo", "Right", "Swap" }, dsp::UtilitySettings::stereo);
    u.width    = &params.add (idPrefix + "width", namePrefix + "Width", ParamType::Continuous, linRange (0, 400, 1.0f), 100.0f, " %");
    u.mono     = &params.addToggle (idPrefix + "mono", namePrefix + "Mono");
    u.bass     = &params.addToggle (idPrefix + "bass", namePrefix + "Bass Mono");
    u.bassFreq = &params.add (idPrefix + "bass.freq", namePrefix + "Bass Mono Freq", ParamType::Continuous, logRange (50.0f, 500.0f), 120.0f, " Hz");
    u.balance  = &params.add (idPrefix + "balance", namePrefix + "Balance", ParamType::Continuous, linRange (-100, 100, 1.0f), 0.0f, " %");
    u.gain     = &params.add (idPrefix + "gain", namePrefix + "Gain", ParamType::Continuous, linRange (-36, 36, 0.1f), 0.0f, " dB");
    u.dc       = &params.addToggle (idPrefix + "dc", namePrefix + "DC Filter");
}

void Engine::createFxParams (ChannelFx& c, const juce::String& p, const juce::String& n)
{
    // Every built-in effect with all its instances, the same ids on inputs and buses ("in1.gate2.thr", "bus.A1.gate2.thr").
    for (int k = 0; k < kFxInstances; ++k)
    {
        // Instance k: ids "in1.gate.*" (first), "in1.gate2.*" ...; names "In 1 Gate ...", "In 1 Gate 2 ...".
        const auto num = k == 0 ? juce::String() : juce::String (k + 1);
        const auto lbl = [&] (const char* what) { return n + what + (k == 0 ? juce::String() : " " + num) + " "; };
        createUtilityParams (params, c.utilities[(size_t) k], p + fxPart (Fx::utility, k) + ".", lbl ("Utility"));
        // The former phase block (old sessions / scenes / MIDI maps): becomes a Utility in ensureBuiltins.
        c.utilities[(size_t) k].legacyPhase = &params.addToggle (p + "phase" + num, lbl ("Phase").trimEnd() + " Invert (old)");
        c.eqs[(size_t) k].create (params, p, n, fxPart (Fx::eq, k), "EQ" + (k == 0 ? juce::String() : " " + num));
        auto& g = c.gates[(size_t) k];
        const auto gp = p + fxPart (Fx::gate, k) + ".";
        g.on       = &params.addToggle (gp + "on", lbl ("Gate") + "On");
        g.thr      = &params.add (gp + "thr", lbl ("Gate") + "Threshold", ParamType::Continuous, linRange (-80, 0, 0.1f), -50.0f, " dB");
        g.range    = &params.add (gp + "range", lbl ("Gate") + "Range", ParamType::Continuous, linRange (-80, 0, 0.1f), -80.0f, " dB");
        g.attack   = &params.add (gp + "attack", lbl ("Gate") + "Attack", ParamType::Continuous, logRange (0.1f, 100.0f), 1.0f, " ms");
        g.hold     = &params.add (gp + "hold", lbl ("Gate") + "Hold", ParamType::Continuous, linRange (0, 1000, 1.0f), 80.0f, " ms");
        g.release  = &params.add (gp + "release", lbl ("Gate") + "Release", ParamType::Continuous, logRange (5.0f, 2000.0f), 120.0f, " ms");
        g.scOn     = &params.addToggle (gp + "sc.on", lbl ("Gate") + "Sidechain Filter");
        g.scFreq   = &params.add (gp + "sc.freq", lbl ("Gate") + "Sidechain Freq", ParamType::Continuous, logRange (50.0f, 8000.0f), 1000.0f, " Hz");
        g.voice    = &params.addToggle (gp + "voice", lbl ("Gate") + "Voice Key");
        g.voiceThr = &params.add (gp + "voice.thr", lbl ("Gate") + "Voice Threshold", ParamType::Continuous, linRange (0, 100, 1.0f), 50.0f, " %");
        createCompParams (params, c.comps[(size_t) k], p + fxPart (Fx::comp, k) + ".", lbl ("Comp"));
        auto& d = c.denoisers[(size_t) k];
        const auto dp = p + fxPart (Fx::denoiser, k) + ".";
        d.on     = &params.addToggle (dp + "on", lbl ("Denoiser") + "On");
        d.amount = &params.add (dp + "amount", lbl ("Denoiser") + "Amount", ParamType::Continuous, linRange (0, 100, 1.0f), 100.0f, " %");
        d.mode   = &params.addChoice (dp + "mode", lbl ("Denoiser") + "Latency Mode", dsp::Denoiser::modeNames(), dsp::Denoiser::Low);
        auto& lim = c.limiters[(size_t) k];
        const auto lp = p + fxPart (Fx::limiter, k) + ".";
        lim.on      = &params.addToggle (lp + "on", lbl ("Limiter") + "On");
        lim.ceiling = &params.add (lp + "ceiling", lbl ("Limiter") + "Ceiling", ParamType::Continuous, linRange (-30, 0, 0.1f), 0.0f, " dB");
        auto& sa = c.saturations[(size_t) k];
        const auto saP = p + fxPart (Fx::saturation, k) + ".";
        sa.on     = &params.addToggle (saP + "on", lbl ("Saturation") + "On");
        sa.drive  = &params.add (saP + "drive", lbl ("Saturation") + "Drive", ParamType::Continuous, linRange (0, 24, 0.1f), 6.0f, " dB");
        sa.warmth = &params.add (saP + "warmth", lbl ("Saturation") + "Warmth", ParamType::Continuous, linRange (0, 100, 1.0f), 30.0f, " %");
        sa.mix    = &params.add (saP + "mix", lbl ("Saturation") + "Mix", ParamType::Continuous, linRange (0, 100, 1.0f), 50.0f, " %");
        sa.output = &params.add (saP + "output", lbl ("Saturation") + "Output", ParamType::Continuous, linRange (-12, 12, 0.1f), 0.0f, " dB");
        sa.mode   = &params.addChoice (saP + "mode", lbl ("Saturation") + "Mode", { "Clean", "Tape", "Tube" }, dsp::SaturatorSettings::clean);
        sa.speed  = &params.addChoice (saP + "speed", lbl ("Saturation") + "Tape Speed", { "7.5 ips", "15 ips", "30 ips" }, dsp::SaturatorSettings::ips15);
        {
            // Reverb: ids "in1.rev.*" / "in1.rev2.*" ...
            auto& rv = c.reverbs[(size_t) k];
            const auto rp = p + fxPart (Fx::reverb, k) + ".";
            const auto rn = lbl ("Reverb");
            rv.on       = &params.addToggle (rp + "on", rn + "On");
            rv.space    = &params.addChoice (rp + "space", rn + "Space", dsp::Reverb::spaceNames(), dsp::ReverbSettings::hall);
            rv.decay    = &params.add (rp + "decay", rn + "Decay", ParamType::Continuous, logRange (0.2f, 20.0f), 1.8f, " s");
            rv.tone     = &params.add (rp + "tone", rn + "Tone", ParamType::Continuous, linRange (-100, 100, 1.0f), 0.0f, " %");
            rv.mix      = &params.add (rp + "mix", rn + "Mix", ParamType::Continuous, linRange (0, 100, 1.0f), 20.0f, " %");
            rv.preDelay = &params.add (rp + "predelay", rn + "Pre-Delay", ParamType::Continuous, linRange (0, 250, 1.0f), 10.0f, " ms");
            rv.size     = &params.add (rp + "size", rn + "Size", ParamType::Continuous, linRange (0, 100, 1.0f), 50.0f, " %");
            rv.motion   = &params.add (rp + "motion", rn + "Motion", ParamType::Continuous, linRange (0, 100, 1.0f), 50.0f, " %");
            rv.lowCut   = &params.add (rp + "lowcut", rn + "Low Cut", ParamType::Continuous, logRange (20.0f, 1000.0f), 120.0f, " Hz");
            rv.highCut  = &params.add (rp + "highcut", rn + "High Cut", ParamType::Continuous, logRange (1000.0f, 20000.0f), 12000.0f, " Hz");
            rv.width    = &params.add (rp + "width", rn + "Width", ParamType::Continuous, linRange (0, 150, 1.0f), 100.0f, " %");
        }
        {
            // De-Esser: ids "in1.ds.*" / "in1.ds2.*" ...; split 0 = Split (band only), 1 = Wide.
            auto& ds = c.deessers[(size_t) k];
            const auto dsP = p + fxPart (Fx::deesser, k) + ".";
            const auto dn = lbl ("De-Esser");
            ds.on       = &params.addToggle (dsP + "on", dn + "On");
            ds.thr      = &params.add (dsP + "thr", dn + "Threshold", ParamType::Continuous, linRange (-60, 0, 0.1f), -30.0f, " dB");
            ds.range    = &params.add (dsP + "range", dn + "Range", ParamType::Continuous, linRange (0, 20, 0.1f), 6.0f, " dB");
            ds.mode     = &params.addChoice (dsP + "mode", dn + "Mode", { "Single Vocal", "Allround" }, dsp::DeEsserSettings::singleVocal);
            ds.split    = &params.addChoice (dsP + "band", dn + "Band", { "Split", "Wide" }, 0);
            ds.lo       = &params.add (dsP + "lo", dn + "Low", ParamType::Continuous, logRange (2000.0f, 12000.0f), 5000.0f, " Hz");
            ds.hi       = &params.add (dsP + "hi", dn + "High", ParamType::Continuous, logRange (4000.0f, 20000.0f), 12000.0f, " Hz");
            ds.look     = &params.addChoice (dsP + "look", dn + "Lookahead", { "Off", "1 ms", "2 ms", "3 ms" }, 0);
            ds.link     = &params.addToggle (dsP + "link", dn + "Stereo Link", true);
            ds.audition = &params.addToggle (dsP + "audition", dn + "Audition");
        }
        if (k < kScInstances)
        {
            // Sidechain EQ: ids "in1.sc.*" / "in1.sc2.*"; source = key channel + 1 (0 = none).
            auto& sc = c.sidechains[(size_t) k];
            const auto scP = p + fxPart (Fx::sidechain, k) + ".";
            const auto sn = lbl ("Sidechain EQ");
            juce::StringArray sources { "None" };
            for (int ch = 0; ch < kMaxInputs + kMaxBuses; ++ch) sources.add (channelCode (ch));
            sc.on      = &params.addToggle (scP + "on", sn + "On");
            sc.source  = &params.addChoice (scP + "source", sn + "Key", sources, 0);
            sc.mode    = &params.addChoice (scP + "mode", sn + "Mode", { "Auto", "Bands" }, dsp::SidechainEqSettings::autoMode);
            sc.amount  = &params.add (scP + "amount", sn + "Amount", ParamType::Continuous, linRange (0, 100, 1.0f), 100.0f, " %");
            sc.depth   = &params.add (scP + "depth", sn + "Depth", ParamType::Continuous, linRange (0, 24, 0.1f), 6.0f, " dB");
            sc.sens    = &params.add (scP + "sens", sn + "Sensitivity", ParamType::Continuous, linRange (-80, 0, 0.1f), -50.0f, " dB");
            sc.lo      = &params.add (scP + "lo", sn + "Low", ParamType::Continuous, logRange (20.0f, 20000.0f), 100.0f, " Hz");
            sc.hi      = &params.add (scP + "hi", sn + "High", ParamType::Continuous, logRange (20.0f, 20000.0f), 10000.0f, " Hz");
            sc.attack  = &params.add (scP + "attack", sn + "Attack", ParamType::Continuous, logRange (1.0f, 200.0f), 10.0f, " ms");
            sc.release = &params.add (scP + "release", sn + "Release", ParamType::Continuous, logRange (10.0f, 2000.0f), 150.0f, " ms");
            // Bands: band 1 on (presence of a voice), the others at the usual spots, off.
            static constexpr float kFreqs[] = { 2500.0f, 250.0f, 500.0f, 1000.0f, 5000.0f, 8000.0f };
            for (int b = 0; b < dsp::SidechainEqSettings::kBands; ++b)
            {
                auto& bp = sc.bands[(size_t) b];
                const auto bid = scP + "b" + juce::String (b + 1) + ".";
                const auto bn = sn + "Band " + juce::String (b + 1) + " ";
                bp.on    = &params.addToggle (bid + "on", bn + "On", b == 0);
                bp.type  = &params.addChoice (bid + "type", bn + "Type", { "Bell", "Low Shelf", "High Shelf" }, dsp::SidechainEqSettings::bell);
                bp.freq  = &params.add (bid + "freq", bn + "Freq", ParamType::Continuous, logRange (20.0f, 20000.0f), kFreqs[b], " Hz");
                bp.q     = &params.add (bid + "q", bn + "Q", ParamType::Continuous, logRange (0.1f, 10.0f), 1.0f);
                bp.range = &params.add (bid + "range", bn + "Range", ParamType::Continuous, linRange (-24, 12, 0.1f), -6.0f, " dB");
                bp.thr   = &params.add (bid + "thr", bn + "Threshold", ParamType::Continuous, linRange (-80, 0, 0.1f), -40.0f, " dB");
            }
        }
    }
    {
        // Stems: ids "in1.stems.on", "in1.stems.mode", "in1.stems.vocals" (gain), "in1.stems.vocals.mute" ...
        auto& st = c.stems;
        const auto sp = p + fxPart (Fx::stems, 0) + ".";
        st.on   = &params.addToggle (sp + "on", n + "Stem Separator On");
        st.mode = &params.addChoice (sp + "mode", n + "Stem Separator Latency Mode", stems::modeNames(), stems::kDefaultMode);
        st.advanced = &params.addToggle (sp + "advanced", n + "Stem Separator Advanced");
        for (int k = 0; k < stems::numStems; ++k)
        {
            const auto name = stems::stemName (k);
            st.gain[(size_t) k] = &params.add (sp + name.toLowerCase(), n + "Stem Separator " + name, ParamType::Continuous,
                                               stemGainRange(), 0.0f, " dB");
            st.mute[(size_t) k] = &params.addToggle (sp + name.toLowerCase() + ".mute", n + "Stem Separator " + name + " Mute");
            st.solo[(size_t) k] = &params.addToggle (sp + name.toLowerCase() + ".solo", n + "Stem Separator " + name + " Solo");
            st.muteL[(size_t) k] = &params.addToggle (sp + name.toLowerCase() + ".mutel", n + "Stem Separator " + name + " Left Mute");
            st.muteR[(size_t) k] = &params.addToggle (sp + name.toLowerCase() + ".muter", n + "Stem Separator " + name + " Right Mute");
            st.mono[(size_t) k]  = &params.addToggle (sp + name.toLowerCase() + ".mono", n + "Stem Separator " + name + " Mono");
            st.pan[(size_t) k]   = &params.add (sp + name.toLowerCase() + ".pan", n + "Stem Separator " + name + " Pan", ParamType::Continuous,
                                                linRange (-1, 1, 0.01f), 0.0f);
            st.width[(size_t) k] = &params.add (sp + name.toLowerCase() + ".width", n + "Stem Separator " + name + " Width", ParamType::Continuous,
                                                linRange (0, 200, 1.0f), 100.0f, " %");
        }
    }
    {
        auto& t = c.transpose;
        const auto tp = p + fxPart (Fx::transpose, 0) + ".";
        t.on       = &params.addToggle (tp + "on", n + "Transpose On");
        t.semi     = &params.add (tp + "semi", n + "Transpose Semitones", ParamType::Continuous, linRange (-24, 24, 1.0f), 0.0f, " st");
        t.fine     = &params.add (tp + "fine", n + "Transpose Fine", ParamType::Continuous, linRange (-50, 50, 0.1f), 0.0f, " ct");
        t.quality  = &params.addChoice (tp + "quality", n + "Transpose Quality", dsp::PitchShifter::qualityNames(), dsp::PitchShifter::normal);
        t.timbre   = &params.addToggle (tp + "timbre", n + "Transpose Keep Timbre");
        t.autoTune = &params.addToggle (tp + "auto", n + "Transpose Auto Tune");
        t.findKey  = &params.addToggle (tp + "findkey", n + "Transpose Find Key");
        t.addPart  = &params.addToggle (tp + "addpart", n + "Transpose Add Part");
        t.autoTune->persistent = false;
        t.findKey->persistent = false;
        t.addPart->persistent = false;
        juce::StringArray keys { "-" };
        for (int key = 0; key < 24; ++key) keys.add (dsp::keyName (key));
        t.key      = &params.addChoice (tp + "key", n + "Transpose Found Key", keys, 0);
        t.key2     = &params.addChoice (tp + "key2", n + "Transpose Second Key", keys, 0);
        t.prob     = &params.add (tp + "prob", n + "Transpose Key Probability", ParamType::Continuous, linRange (0, 1, 0.001f), 0.0f);
        t.prob2    = &params.add (tp + "prob2", n + "Transpose Second Key Probability", ParamType::Continuous, linRange (0, 1, 0.001f), 0.0f);
        t.parts    = &params.add (tp + "parts", n + "Transpose Parts Heard", ParamType::Continuous, linRange (0, 100, 1.0f), 0.0f);
        t.cents    = &params.add (tp + "cents", n + "Transpose Found Offset", ParamType::Continuous, linRange (-50, 50, 0.1f), 0.0f, " ct");
        for (int pc = 0; pc < 12; ++pc)
            t.heard[(size_t) pc] = &params.add (tp + "pc" + juce::String (pc), n + "Transpose Heard " + dsp::keyName (pc).upToFirstOccurrenceOf (" ", false, false),
                                                ParamType::Continuous, linRange (0, 1, 0.01f), 0.0f);
    }
    for (int k = 0; k < kFxInstances; ++k)
    {
        // Ids "corr.on" / "corr2.on" ..., "hp.*" / "hp2.*" ...; names "Speaker Correction 2 On" ...
        const auto num = k == 0 ? juce::String() : " " + juce::String (k + 1);
        c.correctionAt (k).on = &params.addToggle (p + fxPart (Fx::correction, k) + ".on", n + "Speaker Correction" + num + " On");
        auto& h = c.headphones[(size_t) k];
        const auto hp = p + fxPart (Fx::headphone, k) + ".", hn = n + "Headphone Correction" + num + " ";
        h.on       = &params.addToggle (hp + "on", hn + "On");
        h.amount   = &params.add (hp + "amount", hn + "Amount", ParamType::Continuous, linRange (0, 100, 1.0f), 100.0f, " %");
        h.gain     = &params.add (hp + "gain", hn + "Gain", ParamType::Continuous, linRange (-12, 12, 0.1f), 0.0f, " dB");
        h.autoGain = &params.addToggle (hp + "auto", hn + "Auto Makeup");
        h.dsp.on = h.on;
    }
    {
        // Studio Voice: once per channel ("in1.voice.*"); mic1..26 = the learned spectrum of the microphone.
        auto& v = c.voices[0];
        const auto vp = p + fxPart (Fx::voice, 0) + ".";
        v.on      = &params.addToggle (vp + "on", n + "Studio Voice On");
        v.amount  = &params.add (vp + "amount", n + "Studio Voice Amount", ParamType::Continuous, linRange (0, 100, 1.0f), 50.0f, " %");
        v.profile = &params.addChoice (vp + "profile", n + "Studio Voice Profile", dsp::StudioVoice::profileNames(), dsp::StudioVoice::podcast);
        v.learned = &params.addToggle (vp + "learned", n + "Studio Voice Mic Learned");
        v.pitch   = &params.add (vp + "pitch", n + "Studio Voice Pitch", ParamType::Continuous, linRange (0, 400, 0.1f), 0.0f, " Hz");
        for (int b = 0; b < match::kBands; ++b)
            v.mic[(size_t) b] = &params.add (vp + "mic" + juce::String (b + 1), n + "Studio Voice Mic " + juce::String (juce::roundToInt (match::bandFreq (b))) + " Hz",
                                             ParamType::Continuous, linRange (-60, 40, 0.01f), 0.0f, " dB");
        v.noise  = &params.add (vp + "noise", n + "Studio Voice Mic Noise", ParamType::Continuous, linRange (-120, 0, 0.01f), -70.0f, " dB");
        v.speech = &params.add (vp + "speech", n + "Studio Voice Mic Speech Level", ParamType::Continuous, linRange (-120, 0, 0.01f), -24.0f, " dB");
        v.range  = &params.add (vp + "range", n + "Studio Voice Mic Dynamics", ParamType::Continuous, linRange (0, 60, 0.01f), 10.0f, " dB");
        v.crest  = &params.add (vp + "crest", n + "Studio Voice Mic Peaks", ParamType::Continuous, linRange (0, 40, 0.01f), 15.0f, " dB");
        v.rumble = &params.add (vp + "rumble", n + "Studio Voice Mic Rumble", ParamType::Continuous, linRange (0, 40, 0.01f), 0.0f, " dB");
        v.noisePeak = &params.add (vp + "npeak", n + "Studio Voice Mic Noise Peaks", ParamType::Continuous, linRange (-120, 0, 0.01f), -120.0f, " dB");
        // Its effects shown in the chain and the user's offsets on them ("in1.voice.o.comp.thr" ...).
        v.showFx = &params.addToggle (vp + "show", n + "Studio Voice Show Effects");
        const auto op = vp + "o.", on = n + "Studio Voice Offset ";
        auto off = [&] (const juce::String& id, const juce::String& name, float range, const juce::String& unit)
        {
            return &params.add (op + id, on + name, ParamType::Continuous, linRange (-range, range, 0.01f), 0.0f, unit);
        };
        auto& o = v.off;
        o.hpf = off ("eq.hpf", "EQ High Pass (oct)", 4.0f, " oct");
        for (int b = 0; b < dsp::VoiceOffsets::kBands; ++b)
        {
            const auto bi = "eq.b" + juce::String (b + 1) + ".", bn = "EQ Band " + juce::String (b + 1) + " ";
            o.gain[(size_t) b] = off (bi + "gain", bn + "Gain", 24.0f, " dB");
            o.freq[(size_t) b] = off (bi + "freq", bn + "Freq (oct)", 4.0f, " oct");
            o.q[(size_t) b]    = off (bi + "q", bn + "Q (oct)", 4.0f, " oct");
        }
        o.gateThr      = off ("gate.thr", "Gate Threshold", 60.0f, " dB");
        o.gateRange    = off ("gate.range", "Gate Range", 60.0f, " dB");
        o.gateRelease  = off ("gate.release", "Gate Release (oct)", 6.0f, " oct");
        o.compInput    = off ("comp.input", "Comp Input", 36.0f, " dB");
        o.compThr      = off ("comp.thr", "Comp Threshold", 60.0f, " dB");
        o.compRatio    = off ("comp.ratio", "Comp Ratio", 19.0f, ":1");
        o.compAttack   = off ("comp.attack", "Comp Attack (oct)", 8.0f, " oct");
        o.compRelease  = off ("comp.release", "Comp Release (oct)", 8.0f, " oct");
        o.compMakeup   = off ("comp.makeup", "Comp Makeup", 36.0f, " dB");
        o.comp2Thr     = off ("comp2.thr", "Comp 2 Threshold", 60.0f, " dB");
        o.comp2Ratio   = off ("comp2.ratio", "Comp 2 Ratio", 19.0f, ":1");
        o.comp2Attack  = off ("comp2.attack", "Comp 2 Attack (oct)", 8.0f, " oct");
        o.comp2Release = off ("comp2.release", "Comp 2 Release (oct)", 8.0f, " oct");
        o.satDrive     = off ("sat.drive", "Saturation Drive", 24.0f, " dB");
        o.satWarmth    = off ("sat.warmth", "Saturation Warmth", 100.0f, " %");
        o.satMix       = off ("sat.mix", "Saturation Mix", 100.0f, " %");
        o.ceiling      = off ("lim.ceiling", "Limiter Ceiling", 30.0f, " dB");
    }
    for (int r = 0; r < kRacks; ++r)
    {
        // Effect racks: "in1.rack1.on", "in1.rack1.m1" .. "m8" (0..100 %).
        const auto rp = p + "rack" + juce::String (r + 1) + ".", rn = n + "Rack " + juce::String (r + 1) + " ";
        c.plugins.rackOn[(size_t) r] = &params.addToggle (rp + "on", rn + "On", true);
        for (int m = 0; m < kMacros; ++m)
            c.plugins.rackMacro[(size_t) r][(size_t) m] = &params.add (rp + "m" + juce::String (m + 1), rn + "Macro " + juce::String (m + 1),
                                                                    ParamType::Continuous, linRange (0, 100, 0.1f), 0.0f, " %");
    }
    for (int k = 0; k < kPluginSwitches; ++k)
    {
        // On switch of a plugin, as a parameter (MIDI learn, hotkeys): "in1.vst1.on". The plugin's bypass is the
        // state (saved with the chain); the parameter only mirrors it (syncPluginSwitches), so it is not saved.
        auto& sw = params.addToggle (p + "vst" + juce::String (k + 1) + ".on", n + "Plugin Switch " + juce::String (k + 1), true);
        sw.persistent = false;
        c.plugins.pluginOn[(size_t) k] = &sw;
    }
    c.fxBypass = &params.addToggle (p + "fx.bypass", n + "FX Bypass");
    c.fxPost   = &params.addToggle (p + "fx.post", n + "FX Post-Fader");
}

void Engine::createParams()
{
    for (int i = 0; i < kMaxInputs; ++i)
    {
        auto& s = inputs[(size_t) i];
        const auto p = "in" + juce::String (i + 1) + ".";
        const auto n = "In " + juce::String (i + 1) + " ";

        s.active     = &params.addToggle (p + "active", n + "In Use", i < kDefaultInputs);
        s.gain       = &params.add (p + "gain", n + "Fader", ParamType::Continuous, faderRange(), 0.0f, " dB");
        s.trim       = &params.add (p + "trim", n + "Gain", ParamType::Continuous, linRange (-24, 24, 0.1f), 0.0f, " dB");
        s.pan        = &params.add (p + "pan", n + "Pan", ParamType::Continuous, linRange (-1, 1, 0.01f), 0.0f);
        s.mute       = &params.addToggle (p + "mute", n + "Mute");
        s.solo       = &params.addToggle (p + "solo", n + "Solo");
        s.mono       = &params.addToggle (p + "mono", n + "Mono");
        createFxParams (s, p, n);
        s.syncOn     = &params.addToggle (p + "sync", n + "Sync Delay Auto");
        s.delayMs    = &params.add (p + "delay", n + "Sync Delay", ParamType::Continuous,
                                    linRange (0, (float) dsp::DelayLine::kMaxMs, 0.1f), 0.0f, " ms");
        for (int b = 0; b < kMaxBuses; ++b)
            s.route[(size_t) b] = &params.addToggle (p + "route." + busCode (b), n + "-> " + busLabel (b), b == 0);
        for (int b = 0; b < kMaxBuses; ++b)
            s.send[(size_t) b] = &params.add (p + "send." + busCode (b), n + "Level -> " + busLabel (b), ParamType::Continuous, faderRange(), 0.0f, " dB");
    }

    for (int b = 0; b < kMaxBuses; ++b)
    {
        auto& bus = buses[(size_t) b];
        const auto p = "bus." + busCode (b) + ".";
        const auto n = "Bus " + busLabel (b) + " ";

        bus.active   = &params.addToggle (p + "active", n + "In Use",
                                          isHwBus (b) ? b < hwBusIndex (kDefaultHwBuses) : b < virtBusIndex (kDefaultVirtBuses));
        bus.gain     = &params.add (p + "gain", n + "Fader", ParamType::Continuous, faderRange(), 0.0f, " dB");
        bus.mute     = &params.addToggle (p + "mute", n + "Mute");
        bus.mono     = &params.addToggle (p + "mono", n + "Mono");
        createFxParams (bus, p, n);
        bus.sel      = &params.addToggle (p + "sel", n + "Select (SEL)");
        bus.syncOn   = &params.addToggle (p + "sync", n + "Sync Delay Auto");
        bus.delayMs  = &params.add (p + "delay", n + "Sync Delay", ParamType::Continuous,
                                    linRange (0, (float) dsp::DelayLine::kMaxMs, 0.1f), 0.0f, " ms");
    }

    // Recorder tracks: like inputs without routing / Sync Delay. Project parameters (saved with the recording).
    for (int t = 0; t < kMaxRecTracks; ++t)
    {
        auto& rt = recTracks[(size_t) t];
        const auto p = channelPrefix (recTrackChannel (t));
        const auto n = "Rec Track " + juce::String (t + 1) + " ";
        const size_t first = params.all().size();
        rt.gain = &params.add (p + "gain", n + "Fader", ParamType::Continuous, faderRange(), 0.0f, " dB");
        rt.trim = &params.add (p + "trim", n + "Gain", ParamType::Continuous, linRange (-24, 24, 0.1f), 0.0f, " dB");
        rt.pan  = &params.add (p + "pan", n + "Pan", ParamType::Continuous, linRange (-1, 1, 0.01f), 0.0f);
        rt.mute = &params.addToggle (p + "mute", n + "Mute");
        rt.solo = &params.addToggle (p + "solo", n + "Solo");
        rt.mono = &params.addToggle (p + "mono", n + "Mono");
        createFxParams (rt, p, n);
        for (size_t i = first; i < params.all().size(); ++i) params.all()[i]->project = true;
    }

    for (int m = 0; m < stems::kNumModels; ++m)
    {
        const juce::String id = m == (int) stems::Model::roformer ? "roformer" : "demucs";
        const juce::String name = m == (int) stems::Model::roformer ? "Stem Separator BS-RoFormer GPU" : "Stem Separator HT-Demucs GPU";
        stemsAuto[(size_t) m] = &params.addToggle ("stems." + id + ".auto", name + " Auto", true);
        stemsGpu[(size_t) m]  = &params.add ("stems." + id + ".gpu", name + " Share", ParamType::Continuous, linRange (10, 100, 1.0f), 50.0f, " %");
    }

    monOn  = &params.addToggle ("mon.on", "Monitor Selected Bus");
    juce::StringArray hwCodes;
    for (int a = 0; a < kMaxHwBuses; ++a) hwCodes.add (busLabel (hwBusIndex (a)));
    monBus = &params.addChoice ("mon.bus", "Monitor Output", hwCodes, 0);
    recorder.createParams (params);
    soundboard.createParams (params);

    for (int k = 0; k < kMaxScenes; ++k)
    {
        sceneRecall[(size_t) k] = &params.addToggle ("scene." + juce::String (k + 1), "Recall Scene " + juce::String (k + 1));
        sceneRecall[(size_t) k]->persistent = false;
    }
    sceneNext = &params.addToggle ("scene.next", "Next Scene");
    scenePrev = &params.addToggle ("scene.prev", "Previous Scene");
    sceneNext->persistent = false;
    scenePrev->persistent = false;
}

//==============================================================================
int Engine::numActiveInputs() const noexcept
{
    int n = 0;
    for (auto& s : inputs) n += s.active->isOn() ? 1 : 0;
    return n;
}

int Engine::numActiveBuses (bool virtualBuses) const noexcept
{
    int n = 0;
    for (int b = 0; b < kMaxBuses; ++b)
        if (isHwBus (b) != virtualBuses && buses[(size_t) b].active->isOn()) ++n;
    return n;
}

uint32_t Engine::getLayoutVersion() const noexcept
{
    uint32_t v = 0;
    for (auto& s : inputs) v += s.active->getVersion();
    for (auto& b : buses)  v += b.active->getVersion();
    return v;
}

int Engine::addInput()
{
    for (int i = 0; i < kMaxInputs; ++i)
        if (! inputs[(size_t) i].active->isOn())
        {
            if (i == measureIn) releaseMeasureInput();   // a new channel starts without the measurement's device
            inputs[(size_t) i].source = {};
            inputs[(size_t) i].active->set (1.0f);
            sendChangeMessage();
            return i;
        }
    return -1;
}

int Engine::addBus (bool virtualBus)
{
    const int first = virtualBus ? virtBusIndex (0) : hwBusIndex (0);
    const int count = virtualBus ? kMaxVirtBuses : kMaxHwBuses;
    for (int b = first; b < first + count; ++b)
        if (! buses[(size_t) b].active->isOn())
        {
            if (b == measureBus) releaseMeasureBus();
            buses[(size_t) b].output = {};
            buses[(size_t) b].active->set (1.0f);
            sendChangeMessage();
            return b;
        }
    return -1;
}

namespace
{
/** Resets every parameter whose id starts with prefix (except the slot's "active" switch). */
void resetWithPrefix (ParamRegistry& reg, const juce::String& prefix, std::vector<Param*>& out)
{
    for (auto& p : reg.all())
        if (p->id.startsWith (prefix) && ! p->id.endsWith (".active"))
        {
            p->reset();
            out.push_back (p.get());
        }
}
} // namespace

std::vector<Param*> Engine::removeInput (int i)
{
    std::vector<Param*> reset;
    if (! juce::isPositiveAndBelow (i, kMaxInputs) || ! isInputActive (i) || numActiveInputs() <= 1)
        return reset;

    auto& s = inputs[(size_t) i];
    s.active->set (0.0f);   // the audio thread skips the strip from the next block on
    resetWithPrefix (params, "in" + juce::String (i + 1) + ".", reset);
    s.name = "Input " + juce::String (i + 1);
    s.source = {};
    s.plugins.clear();
    for (int k = 0; k < kFxInstances; ++k) { setCorrection (i, {}, k); setHeadphone (i, k, {}, {}); eqMatchFromXml (i, k, nullptr); }
    clearSidechainSource (i);
    rebuildGraph();
    sendChangeMessage();
    return reset;
}

std::vector<Param*> Engine::removeBus (int b)
{
    std::vector<Param*> reset;
    if (! juce::isPositiveAndBelow (b, kMaxBuses) || ! isBusActive (b)) return reset;
    if (isHwBus (b) && numActiveBuses (false) <= 1) return reset; // keep at least one A bus

    auto& bus = buses[(size_t) b];
    bus.active->set (0.0f);
    resetWithPrefix (params, "bus." + busCode (b) + ".", reset);
    for (auto& s : inputs)
        for (auto* p : { s.route[(size_t) b], s.send[(size_t) b] }) { p->reset(); reset.push_back (p); }
    if (auto* p = recorder.out[(size_t) b]) { p->set (0.0f); reset.push_back (p); }
    bus.name = busLabel (b);
    bus.icon = {};
    bus.output = {};
    bus.plugins.clear();
    for (int k = 0; k < kFxInstances; ++k) { setCorrection (kMaxInputs + b, {}, k); setHeadphone (kMaxInputs + b, k, {}, {}); eqMatchFromXml (kMaxInputs + b, k, nullptr); }
    clearSidechainSource (kMaxInputs + b);
    if (selOwner == b) selOwner = -1;
    rebuildGraph();
    sendChangeMessage();
    return reset;
}

//==============================================================================
namespace
{
/** Bus index of a code like "A3" / "B1", or -1. */
int busFromCode (const juce::String& code)
{
    if (code.length() < 2) return -1;
    const int n = code.substring (1).getIntValue() - 1;
    if (code[0] == 'A' && juce::isPositiveAndBelow (n, kMaxHwBuses))   return hwBusIndex (n);
    if (code[0] == 'B' && juce::isPositiveAndBelow (n, kMaxVirtBuses)) return virtBusIndex (n);
    return -1;
}

/** Id of the parameter that takes over p's value when the slots move as dest says (dest[slot] = new slot). */
juce::String movedId (const juce::String& id, bool buses, const std::vector<int>& dest)
{
    juce::StringArray t;
    t.addTokens (id, ".", {});
    if (! buses)
    {
        // inN.<anything>
        if (! t[0].startsWith ("in")) return id;
        const int i = t[0].substring (2).getIntValue() - 1;
        if (! juce::isPositiveAndBelow (i, (int) dest.size()) || dest[(size_t) i] == i) return id;
        return "in" + juce::String (dest[(size_t) i] + 1) + id.fromFirstOccurrenceOf (".", true, false);
    }
    // bus.X.<anything>, inN.route.X, inN.send.X, rec.out.X
    int part = -1;
    if (t[0] == "bus" && t.size() >= 3) part = 1;
    else if (t.size() == 3 && t[0].startsWith ("in") && (t[1] == "route" || t[1] == "send")) part = 2;
    else if (t.size() == 3 && t[0] == "rec" && t[1] == "out") part = 2;
    if (part < 0) return id;
    const int b = busFromCode (t[part]);
    if (b < 0 || dest[(size_t) b] == b) return id;
    t.set (part, busCode (dest[(size_t) b]));
    return t.joinIntoString (".");
}
} // namespace

std::vector<std::pair<Param*, Param*>> Engine::reorderPlan (Group group, const std::vector<int>& order) const
{
    std::vector<std::pair<Param*, Param*>> plan;
    const bool forBuses = group != Group::inputs;
    const int first = group == Group::virtBuses ? virtBusIndex (0) : 0;
    const int count = group == Group::inputs ? kMaxInputs : group == Group::hwBuses ? kMaxHwBuses : kMaxVirtBuses;

    // The slots in use keep being used: the k-th of them receives order[k].
    std::vector<int> used;
    for (int k = first; k < first + count; ++k)
        if (forBuses ? isBusActive (k) : isInputActive (k)) used.push_back (k);
    auto sorted = order;
    std::sort (sorted.begin(), sorted.end());
    if (sorted != used || order == used) return plan;

    std::vector<int> dest ((size_t) (forBuses ? kMaxBuses : kMaxInputs));
    std::iota (dest.begin(), dest.end(), 0);
    for (size_t k = 0; k < order.size(); ++k) dest[(size_t) order[k]] = used[k];

    for (auto& p : params.all())
    {
        const auto to = movedId (p->id, forBuses, dest);
        if (to == p->id) continue;
        if (auto* q = params.find (to)) plan.emplace_back (p.get(), q);
    }
    return plan;
}

bool Engine::reorderChannels (Group group, const std::vector<int>& order)
{
    const auto plan = reorderPlan (group, order);
    if (plan.empty()) return false;
    const bool forBuses = group != Group::inputs;
    const int first = group == Group::virtBuses ? virtBusIndex (0) : 0;
    std::vector<int> used (order);
    std::sort (used.begin(), used.end());
    std::vector<int> dest ((size_t) (forBuses ? kMaxBuses : kMaxInputs));
    std::iota (dest.begin(), dest.end(), 0);
    for (size_t k = 0; k < order.size(); ++k) dest[(size_t) order[k]] = used[k];

    // Parameter values: snapshot first, the moves form a permutation.
    std::vector<float> values;
    values.reserve (plan.size());
    for (auto& [from, to] : plan) values.push_back (from->get());
    for (size_t k = 0; k < plan.size(); ++k) plan[k].second->set (values[k]);

    if (! forBuses)
    {
        std::array<juce::String, kMaxInputs> names;
        std::array<IoTarget, kMaxInputs> sources;
        std::array<std::vector<std::unique_ptr<PluginSlot>>, kMaxInputs> chains;
        std::array<std::array<RackInfo, kRacks>, kMaxInputs> rackInfos;   // names and looks of the racks (the rest are parameters)
        std::array<std::array<CorrectionProfile, kFxInstances>, kMaxInputs> corrections;
        std::array<std::array<std::unique_ptr<juce::XmlElement>, kFxInstances>, kMaxInputs> headphones, eqMatches;
        for (int i : used)
        {
            for (int k = 0; k < kFxInstances; ++k)
            {
                headphones[(size_t) i][(size_t) k] = headphoneToXml (i, k);
                eqMatches[(size_t) i][(size_t) k] = eqMatchToXml (i, k);
                corrections[(size_t) i][(size_t) k] = inputs[(size_t) i].correctionAt (k).getProfile();
            }
            names[(size_t) i] = inputs[(size_t) i].name;
            sources[(size_t) i] = inputs[(size_t) i].source;
            chains[(size_t) i] = inputs[(size_t) i].plugins.takeAll();
            rackInfos[(size_t) i] = inputs[(size_t) i].plugins.racks;
        }
        for (int i : used)
        {
            auto& to = inputs[(size_t) dest[(size_t) i]];
            to.name = names[(size_t) i];
            to.source = sources[(size_t) i];
            to.plugins.putAll (std::move (chains[(size_t) i]));
            to.plugins.racks = rackInfos[(size_t) i];
            for (int k = 0; k < kFxInstances; ++k)
            {
                setCorrection (dest[(size_t) i], corrections[(size_t) i][(size_t) k], k);
                headphoneFromXml (dest[(size_t) i], k, headphones[(size_t) i][(size_t) k].get());
                eqMatchFromXml (dest[(size_t) i], k, eqMatches[(size_t) i][(size_t) k].get());
            }
        }
    }
    else
    {
        std::array<juce::String, kMaxBuses> names, icons;
        std::array<IoTarget, kMaxBuses> outputs;
        std::array<std::vector<std::unique_ptr<PluginSlot>>, kMaxBuses> chains;
        std::array<std::array<RackInfo, kRacks>, kMaxBuses> rackInfos;
        std::array<std::array<CorrectionProfile, kFxInstances>, kMaxBuses> corrections;
        std::array<std::array<std::unique_ptr<juce::XmlElement>, kFxInstances>, kMaxBuses> headphones, eqMatches;
        for (int b : used)
        {
            for (int k = 0; k < kFxInstances; ++k)
            {
                headphones[(size_t) b][(size_t) k] = headphoneToXml (kMaxInputs + b, k);
                eqMatches[(size_t) b][(size_t) k] = eqMatchToXml (kMaxInputs + b, k);
                corrections[(size_t) b][(size_t) k] = buses[(size_t) b].correctionAt (k).getProfile();
            }
            names[(size_t) b] = buses[(size_t) b].name;
            icons[(size_t) b] = buses[(size_t) b].icon;
            outputs[(size_t) b] = buses[(size_t) b].output;
            chains[(size_t) b] = buses[(size_t) b].plugins.takeAll();
            rackInfos[(size_t) b] = buses[(size_t) b].plugins.racks;
        }
        for (int b : used)
        {
            auto& to = buses[(size_t) dest[(size_t) b]];
            to.name = names[(size_t) b];
            to.icon = icons[(size_t) b];
            to.output = outputs[(size_t) b];
            to.plugins.putAll (std::move (chains[(size_t) b]));
            to.plugins.racks = rackInfos[(size_t) b];
            for (int k = 0; k < kFxInstances; ++k)
            {
                setCorrection (kMaxInputs + dest[(size_t) b], corrections[(size_t) b][(size_t) k], k);
                headphoneFromXml (kMaxInputs + dest[(size_t) b], k, headphones[(size_t) b][(size_t) k].get());
                eqMatchFromXml (kMaxInputs + dest[(size_t) b], k, eqMatches[(size_t) b][(size_t) k].get());
            }
        }
        // Choices that name a bus follow it.
        if (group == Group::virtBuses)
            recorder.source->set ((float) (dest[(size_t) recorder.getRecordSourceBus()] - first));
        else
            monBus->set ((float) dest[(size_t) juce::jlimit (0, kMaxHwBuses - 1, juce::roundToInt (monBus->get()))]);
        if (selOwner >= 0) selOwner = dest[(size_t) selOwner];
    }
    remapSidechainSources (forBuses, dest);

    rebuildGraph();
    sendChangeMessage();
    return true;
}

void Engine::remapSidechainSources (bool forBuses, const std::vector<int>& dest)
{
    for (int ch = 0; ch < kNumChannels; ++ch)
    {
        if (! isFxChannel (ch)) continue;
        for (auto& sc : fxOf (ch).sidechains)
        {
            const int src = sc.sourceChannel();
            if (! forBuses && juce::isPositiveAndBelow (src, kMaxInputs))
                sc.source->set ((float) (dest[(size_t) src] + 1));
            else if (forBuses && juce::isPositiveAndBelow (src - kMaxInputs, kMaxBuses))
                sc.source->set ((float) (kMaxInputs + dest[(size_t) (src - kMaxInputs)] + 1));
        }
    }
}

void Engine::clearSidechainSource (int channel)
{
    for (int ch = 0; ch < kNumChannels; ++ch)
        if (isFxChannel (ch))
            for (auto& sc : fxOf (ch).sidechains)
                if (sc.sourceChannel() == channel) sc.source->set (0.0f);
}

void Engine::updateSidechains()
{
    std::array<int, kMaxInputs + kMaxBuses> users {};
    for (int ch = 0; ch < kNumChannels; ++ch)
    {
        if (! isFxChannel (ch) || ! isChannelActive (ch)) continue;
        const auto& c = fxOf (ch);
        if (c.fxBypass->isOn()) continue;
        for (int k = 0; k < kScInstances; ++k)
        {
            const auto& sc = c.sidechains[(size_t) k];
            const int src = sc.sourceChannel();
            if (sc.on->isOn() && src != ch && isSidechainSource (src) && c.plugins.hasBuiltin (Fx::sidechain, k)) ++users[(size_t) src];
        }
    }
    for (int ch = 0; ch < kMaxInputs + kMaxBuses; ++ch) fxOf (ch).scUsers.store (users[(size_t) ch], std::memory_order_relaxed);
}

//==============================================================================
juce::AudioIODeviceType* Engine::findType (const juce::String& name) const
{
    for (auto* t : types)
        if (t->getTypeName() == name)
            return t;
    return nullptr;
}

void Engine::rescanDevices()
{
    for (auto* t : types)
        t->scanForDevices();
}

juce::StringArray Engine::getMasterInputNames() const
{
    return masterDevice != nullptr ? masterDevice->getInputChannelNames() : juce::StringArray();
}

juce::StringArray Engine::getMasterOutputNames() const
{
    return masterDevice != nullptr ? masterDevice->getOutputChannelNames() : juce::StringArray();
}

bool Engine::isMasterAsio (const IoTarget& t) const
{
    return t.kind == IoTarget::Kind::Device && t.typeName == kAsioTypeName && masterDevice != nullptr
        && masterDevice->getTypeName() == kAsioTypeName && masterDevice->getName() == t.deviceName;
}

juce::StringArray Engine::getSecondaryAsioDrivers() const
{
    juce::StringArray names;
    if (auto* type = findType (kAsioTypeName))
        names = type->getDeviceNames (false);
    if (masterDevice != nullptr && masterDevice->getTypeName() == kAsioTypeName)
        names.removeString (masterDevice->getName());
    return names;
}

juce::StringArray Engine::getAsioChannelNames (const juce::String& driver, bool inputs) const
{
    auto* type = findType (kAsioTypeName);
    return type != nullptr ? asioChannelNames (*type, driver, inputs) : juce::StringArray();
}

double Engine::getMasterLatencyMs() const
{
    if (masterDevice == nullptr || sampleRate <= 0) return 0.0;
    const int frames = masterDevice->getCurrentBufferSizeSamples() * 2
                     + masterDevice->getInputLatencyInSamples() + masterDevice->getOutputLatencyInSamples();
    return 1000.0 * frames / sampleRate;
}

Engine::IoLatency Engine::getIoLatency (const IoTarget& t, bool input) const
{
    IoLatency l;
    if (t.kind == IoTarget::Kind::Master || isMasterAsio (t))
    {
        if (masterDevice == nullptr || sampleRate <= 0) return l;
        l.online = l.masterClock = true;
        l.bufferFrames = masterDevice->getCurrentBufferSizeSamples();
        l.deviceRate = sampleRate;
        l.bufferMs = 1000.0 * l.bufferFrames / sampleRate;
        l.driverMs = 1000.0 * (input ? masterDevice->getInputLatencyInSamples() : masterDevice->getOutputLatencyInSamples()) / sampleRate;
        return l;
    }
    if (current == nullptr) return l;
    auto fill = [&l] (const AsyncStream& s)
    {
        if (s.failed.load()) return;
        const double rate = juce::jmax (1.0, s.getDeviceRate());
        l.online = true;
        l.bufferFrames = s.getDeviceBlock();
        l.deviceRate = rate;
        l.driverMs = 1000.0 * s.deviceLatencyFrames / rate;
        l.clockSyncMs = 1000.0 * s.latencyFrames.load() / rate;
        l.transport = s.transport;
        l.steeredClock = s.isDirect();
    };
    if (input) { for (auto& s : current->ins)  if (s->target.sameStream (t)) { fill (*s); return l; } }
    else       { for (auto& s : current->outs) if (s->target.sameStream (t)) { fill (*s); return l; } }
    return l;
}

double Engine::getIoLatencyMs (const IoTarget& t, bool input) const
{
    const auto l = getIoLatency (t, input);
    return l.online ? l.total() : -1.0;
}

double Engine::pluginLatencyMs (const PluginChain& chain, const Param& bypassAll) const
{
    if (bypassAll.isOn() || sampleRate <= 0) return 0.0;
    int samples = 0;
    for (int i = 0; i < chain.size(); ++i)
        if (auto* s = chain.getSlot (i); s != nullptr && ! s->bypassed && s->instance != nullptr)
            samples += s->instance->getLatencySamples();
    return 1000.0 * samples / sampleRate;
}

std::vector<std::pair<juce::String, uint64_t>> Engine::getStreamDspTicks() const
{
    std::vector<std::pair<juce::String, uint64_t>> out;
    if (current == nullptr) return out;
    auto label = [] (const AsyncStream& s, bool input)
    {
        auto t = s.target;
        t.channel = 0;
        t.mono = false;
        auto name = t.kind == IoTarget::Kind::Device ? t.deviceName : t.describe();
        return juce::String (input ? "From  " : "To  ") + name;
    };
    for (auto& s : current->ins)  out.emplace_back (label (*s, true), s->dspTicks.load (std::memory_order_relaxed));
    for (auto& s : current->outs) out.emplace_back (label (*s, false), s->dspTicks.load (std::memory_order_relaxed));
    return out;
}

Engine::StreamHealth Engine::getStreamHealth (const IoTarget& t, bool input) const
{
    StreamHealth h;
    if (t.kind == IoTarget::Kind::None) return h;
    if (t.kind == IoTarget::Kind::Virtual) { h.state = StreamHealth::State::noDriver; return h; }
    if (t.kind == IoTarget::Kind::Soundboard) { h.state = StreamHealth::State::ok; return h; }
    if (t.kind == IoTarget::Kind::Midi)
    {
        h.state = midiHub->isOpen (t.deviceName) ? StreamHealth::State::ok : StreamHealth::State::offline;
        return h;
    }

    const auto nowMs = juce::Time::currentTimeMillis();
    auto collect = [&h, nowMs] (const DropoutLog& log)
    {
        for (auto it = log.events.rbegin(); it != log.events.rend(); ++it)
            h.recent.push_back ({ it->second, (double) (nowMs - it->first) / 1000.0 });
    };
    auto errorFor = [this, &t]
    {
        juce::StringArray lines;
        lines.addLines (lastError);
        for (auto& line : lines)
            if (line.startsWith (t.describe() + ":")) return line.fromFirstOccurrenceOf (":", false, false).trim();
        return juce::String();
    };

    if (t.kind == IoTarget::Kind::Master || isMasterAsio (t))
    {
        if (masterDevice == nullptr) { h.state = StreamHealth::State::offline; h.error = lastError; return h; }
        h.state = StreamHealth::State::ok;
        collect (masterDropouts);
        return h;
    }

    const AsyncStream* found = nullptr;
    if (current != nullptr)
    {
        if (input) { for (auto& s : current->ins)  if (s->target.sameStream (t)) found = s.get(); }
        else       { for (auto& s : current->outs) if (s->target.sameStream (t)) found = s.get(); }
    }
    if (found == nullptr && opener->isPending (t, input) && openErrors.count ((input ? "in " : "out ") + t.typeName + "|" + t.deviceName) == 0)
        return h;   // being opened right now
    if (found == nullptr || found->failed.load())
    {
        h.state = StreamHealth::State::offline;
        h.error = found != nullptr && found->error.isNotEmpty() ? found->error : errorFor();
        return h;
    }
    h.state = found->idle.load() ? StreamHealth::State::waiting : StreamHealth::State::ok;
    if (auto it = dropoutLogs.find (found); it != dropoutLogs.end()) collect (it->second);
    return h;
}

void Engine::updateDropoutLogs()
{
    // Dropout counters only grow; remember when they grew, forget what is older than the window.
    const auto nowMs = juce::Time::currentTimeMillis();
    const auto oldest = nowMs - (juce::int64) (kDropoutWindowSeconds * 1000.0);
    auto track = [nowMs, oldest] (DropoutLog& log, int count)
    {
        if (count < log.seen) log.seen = count;   // counter restarted (device reopened)
        if (count > log.seen) log.events.emplace_back (nowMs, count - log.seen);
        log.seen = count;
        while (! log.events.empty() && log.events.front().first < oldest) log.events.erase (log.events.begin());
    };

    if (masterDevice != nullptr)
        if (const int x = masterDevice->getXRunCount(); x >= 0) track (masterDropouts, x);

    std::map<const AsyncStream*, DropoutLog> next;
    if (current != nullptr)
    {
        auto keep = [&] (const AsyncStream& s, bool input)
        {
            auto& log = next[&s];
            if (auto it = dropoutLogs.find (&s); it != dropoutLogs.end()) log = std::move (it->second);
            else log.seen = s.underruns.load();   // a new stream: count only what happens from now on
            const int before = log.seen;
            track (log, s.underruns.load());
            // hydra.log: one line per stream at most every 5 s (the rest is summed up in the next line).
            const int grew = juce::jmax (0, log.seen - before);
            log.unlogged += grew;
            glitchCur.drops += grew;   // glitch guard
            if (grew > glitchCur.worstDrops) { glitchCur.worstDrops = grew; glitchCur.worst = s.target.describe(); }
            if (log.unlogged > 0 && nowMs - log.lastLogged >= 5000)
            {
                const double ms = s.latencyFrames.load() * 1000.0 / juce::jmax (1.0, s.getDeviceRate());
                logLine ("dropout: " + juce::String (input ? "input " : "output ") + s.target.describe()
                         + (s.transport.isNotEmpty() ? " [" + s.transport + "]" : juce::String())
                         + ": " + juce::String (log.unlogged) + " (total " + juce::String (log.seen) + "), buffered "
                         + juce::String (ms, 1) + " ms");
                log.unlogged = 0;
                log.lastLogged = nowMs;
            }
        };
        for (auto& s : current->ins)  keep (*s, true);
        for (auto& s : current->outs) keep (*s, false);
    }
    dropoutLogs = std::move (next);
}

//==============================================================================
void Engine::resetGlitchHistory (double quietMs)
{
    glitchHistory.fill ({});
    glitchCur = {};
    glitchPos = glitchTicks = glitchFilled = 0;
    glitchSeenOver = overloads.load (std::memory_order_relaxed);
    glitchSeenHeld = heldUp.load (std::memory_order_relaxed);
    glitchSeenLate = lateCallbacks.load (std::memory_order_relaxed);
    glitchSeenXruns = masterDevice != nullptr ? juce::jmax (0, masterDevice->getXRunCount()) : 0;
    glitchQuietUntilMs = juce::Time::getMillisecondCounterHiRes() + quietMs;
}

juce::String Engine::describeGlitches (int seconds) const
{
    // Sums of the last 'seconds' entries (newest first).
    GlitchSecond sum;
    int bad = 0, counted = 0;
    std::map<juce::String, int> perStream;
    for (int k = 0; k < juce::jmin (seconds, glitchFilled); ++k)
    {
        const auto& e = glitchHistory[(size_t) ((glitchPos - k + (int) glitchHistory.size()) % (int) glitchHistory.size())];
        ++counted;
        bad += e.bad() ? 1 : 0;
        sum.overloads += e.overloads; sum.heldUp += e.heldUp; sum.late += e.late;
        sum.xruns += e.xruns; sum.drops += e.drops;
        if (e.worst.isNotEmpty()) perStream[e.worst] += e.worstDrops;
    }
    juce::String worst;
    int most = 0;
    for (auto& [name, d] : perStream) if (d > most) { most = d; worst = name; }

    juce::String t;
    t << bad << " of the last " << counted << " s with glitches (blocks not ready in time " << (juce::int64) sum.overloads
      << ", " << (juce::int64) sum.heldUp << " of them held up by Windows / a driver; overloads reported by the driver "
      << sum.xruns << "; stream dropouts " << sum.drops;
    if (worst.isNotEmpty()) t << ", most on " << worst;
    t << "; late callbacks " << (juce::int64) sum.late << ")";
    return t;
}

void Engine::updateGlitchGuard()
{
    // Called 10x per second; one history entry per second (see autoRestartOnGlitch).
    const double nowMs = juce::Time::getMillisecondCounterHiRes();
    const auto starts = masterStarts.load();
    if (masterDevice == nullptr || ! running || starts != glitchStarts)
    {
        glitchStarts = starts;
        resetGlitchHistory (15000.0);   // a new / restarted master: its first seconds often glitch, that is no trouble yet
        return;
    }
    if (++glitchTicks < 10) return;
    glitchTicks = 0;

    auto& cur = glitchCur;
    const auto over = overloads.load (std::memory_order_relaxed), held = heldUp.load (std::memory_order_relaxed);
    const auto late = lateCallbacks.load (std::memory_order_relaxed);
    cur.overloads = over - glitchSeenOver;
    cur.heldUp = held - glitchSeenHeld;
    cur.late = late - glitchSeenLate;
    glitchSeenOver = over; glitchSeenHeld = held; glitchSeenLate = late;
    if (const int x = masterDevice->getXRunCount(); x >= 0)
    {
        cur.xruns = juce::jmax (0, x - glitchSeenXruns);
        glitchSeenXruns = x;
    }
    const bool quiet = nowMs < glitchQuietUntilMs;
    if (quiet) cur = {};   // the settling time after a start does not count
    glitchPos = (glitchPos + 1) % (int) glitchHistory.size();
    glitchHistory[(size_t) glitchPos] = cur;
    glitchFilled = juce::jmin (glitchFilled + 1, (int) glitchHistory.size());
    glitchCur = {};
    if (quiet || glitchFilled < kGlitchWindow) return;

    int bad = 0;
    for (int k = 0; k < kGlitchWindow; ++k)
        bad += glitchHistory[(size_t) ((glitchPos - k + (int) glitchHistory.size()) % (int) glitchHistory.size())].bad() ? 1 : 0;
    if (bad < kGlitchSeconds) return;

    // Lasting trouble.
    glitchRestarts.erase (std::remove_if (glitchRestarts.begin(), glitchRestarts.end(), [nowMs] (double t) { return nowMs - t > 15.0 * 60000.0; }),
                          glitchRestarts.end());
    const bool mayRestart = autoRestartOnGlitch && master.deviceName.isNotEmpty() && glitchRestarts.size() < 3
                            && (glitchRestarts.empty() || nowMs - glitchRestarts.back() >= 60000.0);
    if (mayRestart)
    {
        const auto what = describeGlitches (kGlitchWindow);
        glitchRestarts.push_back (nowMs);
        logLine ("audio keeps glitching: " + what + " - restarting the audio engine (automatic restart "
                 + juce::String ((int) glitchRestarts.size()) + " of at most 3 in 15 min)");
        glitchLoggedMs = nowMs;
        restartMaster ("glitch guard");   // reopens the master; the new graph reopens every stream
        resetGlitchHistory (15000.0);     // starts over with the new device (and its settling time)
        return;
    }
    if (nowMs - glitchLoggedMs >= 60000.0)
    {
        glitchLoggedMs = nowMs;
        logLine ("audio keeps glitching: " + describeGlitches (kGlitchWindow)
                 + (! autoRestartOnGlitch ? juce::String (" (automatic restart is off: Settings > Audio)")
                    : glitchRestarts.size() >= 3 ? juce::String (" (3 automatic restarts in 15 min did not help: waiting)")
                                                 : juce::String (" (next automatic restart in under a minute)")));
    }
}

void Engine::logGlitchSnapshot (const juce::String& why)
{
    if (glitchFilled == 0) { logLine (why + " (the glitch guard has no data yet)"); return; }
    juce::String t = why + "; glitch guard, last minute: " + describeGlitches (60);
    bool any = false;
    for (auto& e : glitchHistory) any |= e.bad();   // entries not filled yet are empty
    if (! any) t << ". Hydra saw no glitch: if it crackled, the crackle came from a driver or Windows, where Hydra cannot measure it";
    logLine (t);
}

//==============================================================================
double Engine::getChannelDelayMs (int ch) const noexcept
{
    const Param* manual = ch < kMaxInputs ? inputs[(size_t) ch].delayMs : buses[(size_t) (ch - kMaxInputs)].delayMs;
    return juce::jlimit (0.0, dsp::DelayLine::kMaxMs, (double) autoDelayMs[(size_t) ch].load (std::memory_order_relaxed) + manual->get());
}

int Engine::delaySamples (int ch) const noexcept
{
    return juce::roundToInt (getChannelDelayMs (ch) * sampleRate / 1000.0);
}

void Engine::updateOverloadLog()
{
    // Blocks over 100 % in hydra.log: at most one line per 10 s with how many and the worst. They explain clicks /
    // dropouts that happen on all devices at the same moment (the master callback was late, not one device).
    const auto n = overloads.load (std::memory_order_relaxed);
    if (n == overloadsLogged) return;
    const double now = juce::Time::getMillisecondCounterHiRes();
    if (now - overloadLogTime < 10000.0) return;
    const float worst = overloadPeak.exchange (0.0f, std::memory_order_relaxed);
    const float work = overloadWork.load (std::memory_order_relaxed);
    const auto held = heldUp.load (std::memory_order_relaxed);
    // How much of the slowest one Hydra computed: far under 100 % = the audio thread was held up (Windows, a
    // driver, an interrupt), not busy; a bigger buffer helps then, saving DSP does not.
    logLine ("dsp: " + juce::String ((juce::int64) (n - overloadsLogged)) + " block(s) over 100 % (slowest "
             + juce::String (juce::roundToInt (worst * 100.0f)) + " % of " + juce::String (blockSize) + " samples, Hydra computing "
             + juce::String (juce::roundToInt (work * 100.0f)) + " % of it; " + juce::String ((juce::int64) (held - heldUpLogged))
             + " held up by Windows / a driver), total " + juce::String ((juce::int64) n));
    overloadsLogged = n;
    heldUpLogged = held;
    overloadLogTime = now;
}

void Engine::updateSyncDelays()
{
    // 1. Latency of every channel without its own delay, smoothed (~1 s): the fill level of the drift buffers
    //    moves a little all the time. A big jump (other device, plugin added) is taken at once.
    for (int ch = 0; ch < kMaxInputs + kMaxBuses; ++ch)
    {
        auto& st = syncStates[(size_t) ch];
        double ms = -1.0;
        bool on = false;
        if (ch < kMaxInputs)
        {
            const auto& s = inputs[(size_t) ch];
            st.group = (int) Group::inputs;
            on = s.syncOn->isOn();
            if (s.active->isOn() && s.source.kind != IoTarget::Kind::None)
                if (const double dev = getIoLatencyMs (s.source, true); dev >= 0.0)
                    ms = dev + (s.denoiserActive() ? 1000.0 * s.dspLatency.load() / juce::jmax (1.0, sampleRate) : 0.0)
                       + 1000.0 * (s.stemsLatency.load() + s.transposeLatency.load()) / juce::jmax (1.0, sampleRate)
                       + pluginLatencyMs (s.plugins, *s.fxBypass);
        }
        else
        {
            const int b = ch - kMaxInputs;
            const auto& bus = buses[(size_t) b];
            st.group = (int) (isHwBus (b) ? Group::hwBuses : Group::virtBuses);
            on = bus.syncOn->isOn();
            if (bus.active->isOn() && bus.output.kind != IoTarget::Kind::None)
                if (const double dev = getIoLatencyMs (bus.output, false); dev >= 0.0)
                    ms = dev + pluginLatencyMs (bus.plugins, *bus.fxBypass);
        }
        if (ms < 0.0 || st.measuredMs < 0.0 || std::abs (ms - st.measuredMs) > 5.0) st.measuredMs = ms;
        else st.measuredMs += 0.1 * (ms - st.measuredMs);
        st.member = on && st.measuredMs >= 0.0;
        st.reference = false;
    }

    // 2. Per group: every member is delayed up to the slowest member. Changes below 0.5 ms are ignored,
    //    so the delay does not follow the jitter of the drift buffers.
    for (int group = 0; group < 3; ++group)
    {
        double slowest = -1.0;
        int ref = -1, members = 0;
        for (int ch = 0; ch < kMaxInputs + kMaxBuses; ++ch)
            if (const auto& st = syncStates[(size_t) ch]; st.group == group && st.member)
            {
                ++members;
                if (st.measuredMs > slowest) { slowest = st.measuredMs; ref = ch; }
            }
        for (int ch = 0; ch < kMaxInputs + kMaxBuses; ++ch)
        {
            auto& st = syncStates[(size_t) ch];
            if (st.group != group) continue;
            double wanted = 0.0;
            if (st.member && members > 1)
            {
                wanted = juce::jlimit (0.0, dsp::DelayLine::kMaxMs, slowest - st.measuredMs);
                st.reference = ch == ref;
            }
            if (std::abs (wanted - st.autoMs) >= 0.5 || (wanted == 0.0 && st.autoMs != 0.0))
                st.autoMs = wanted;
            autoDelayMs[(size_t) ch].store ((float) st.autoMs, std::memory_order_relaxed);
        }
    }
}

//==============================================================================
void Engine::closeMaster()
{
    if (masterDevice != nullptr)
    {
        masterDevice->stop();
        masterDevice->close();
        masterDevice.reset();
    }
    running = false;
    live.store (nullptr);
    graveyard.clear();
    dropoutLogs.clear();
    masterDropouts = {};
    if (current != nullptr)
    {
        for (auto& s : current->ins)  s->stop();
        for (auto& s : current->outs) s->stop();
        current.reset();
    }
}

juce::String Engine::setMasterConfig (const MasterConfig& cfg)
{
    closeMaster();
    master = cfg;
    lastError.clear();

    auto* type = findType (cfg.typeName);
    if (type == nullptr)
        return lastError = "Driver type not available: " + cfg.typeName;

    type->scanForDevices();
    const bool isAsio = type->getTypeName() == "ASIO";
    auto names = type->getDeviceNames (false);
    juce::String name = cfg.deviceName;
    if (name.isEmpty() || ! names.contains (name))
    {
        const int def = type->getDefaultDeviceIndex (false);
        name = juce::isPositiveAndBelow (def, names.size()) ? names[def] : names[0];
        master.deviceName = name;
    }
    if (name.isEmpty())
        return lastError = "No output device found for " + cfg.typeName;

    masterDevice.reset (type->createDevice (name, isAsio ? name : juce::String()));
    if (masterDevice == nullptr)
        return lastError = "Cannot create " + name;

    juce::BigInteger ins, outs;
    outs.setRange (0, juce::jmin (kMaxDeviceChannels, masterDevice->getOutputChannelNames().size()), true);
    if (isAsio)
        ins.setRange (0, juce::jmin (kMaxDeviceChannels, masterDevice->getInputChannelNames().size()), true);

    auto rates = masterDevice->getAvailableSampleRates();
    double rate = rates.contains (cfg.sampleRate) ? cfg.sampleRate : masterDevice->getCurrentSampleRate();
    if (rate <= 0 && ! rates.isEmpty()) rate = rates.contains (48000.0) ? 48000.0 : rates.getFirst();

    int bs = cfg.bufferSize;
    auto sizes = masterDevice->getAvailableBufferSizes();
    if (bs <= 0 || ! sizes.contains (bs))
        bs = masterDevice->getDefaultBufferSize();

    lastError = masterDevice->open (ins, outs, rate, bs);
    if (lastError.isNotEmpty())
    {
        masterDevice.reset();
        sendChangeMessage();
        return lastError;
    }

    master.sampleRate = masterDevice->getCurrentSampleRate();
    master.bufferSize = masterDevice->getCurrentBufferSizeSamples();
    sampleRate = master.sampleRate;
    blockSize = juce::jmin (kMaxBlock, master.bufferSize);

    masterDevice->start (this); // calls audioDeviceAboutToStart -> prepares DSP and plugins
    running = true;
    rebuildGraph();
    sendChangeMessage();
    return {};
}

void Engine::prepareChains()
{
    for (auto& s : inputs) s.plugins.prepare (sampleRate, blockSize);
    for (auto& b : buses)  b.plugins.prepare (sampleRate, blockSize);
    for (auto& t : recTracks) t.plugins.prepare (sampleRate, blockSize);
}

//==============================================================================
std::vector<Fx> Engine::allowedFx (int ch) const
{
    // Every effect everywhere, in the usual order of the channel's kind (where ensureBuiltins inserts them).
    if (ch < kMaxInputs || isRecTrackChannel (ch))
        return { Fx::stems, Fx::transpose, Fx::utility, Fx::denoiser, Fx::voice, Fx::eq, Fx::gate, Fx::comp, Fx::deesser, Fx::saturation,
                 Fx::sidechain, Fx::reverb, Fx::correction, Fx::headphone, Fx::limiter };
    return { Fx::correction, Fx::headphone, Fx::stems, Fx::transpose, Fx::denoiser, Fx::gate, Fx::utility, Fx::voice, Fx::eq,
             Fx::sidechain, Fx::comp, Fx::deesser, Fx::saturation, Fx::reverb, Fx::limiter };
}

std::vector<Fx> Engine::typicalFx (int ch) const
{
    if (ch < kMaxInputs || isRecTrackChannel (ch))
        return { Fx::voice, Fx::stems, Fx::transpose, Fx::utility, Fx::denoiser, Fx::eq, Fx::gate, Fx::comp, Fx::deesser, Fx::saturation,
                 Fx::sidechain, Fx::reverb, Fx::limiter };
    if (isHwBus (ch - kMaxInputs))
        return { Fx::correction, Fx::headphone, Fx::utility, Fx::eq, Fx::sidechain, Fx::comp, Fx::saturation, Fx::limiter };
    // Virtual outputs: a bus can be a reverb return (MIX 100 %).
    return { Fx::utility, Fx::eq, Fx::sidechain, Fx::comp, Fx::saturation, Fx::reverb, Fx::limiter };
}

juce::String Engine::fxPart (Fx f, int k)
{
    const juce::String base = f == Fx::denoiser ? "dn" : f == Fx::eq ? "eq" : f == Fx::gate ? "gate" : f == Fx::comp ? "comp"
                            : f == Fx::limiter ? "lim" : f == Fx::utility ? "util" : f == Fx::stems ? "stems"
                            : f == Fx::transpose ? "tp" : f == Fx::headphone ? "hp" : f == Fx::voice ? "voice"
                            : f == Fx::saturation ? "sat" : f == Fx::sidechain ? "sc" : f == Fx::reverb ? "rev"
                            : f == Fx::deesser ? "ds" : "corr";
    return k == 0 ? base : base + juce::String (k + 1);
}

Param* Engine::fxOnParam (int ch, Fx f, int k) const
{
    if (! juce::isPositiveAndBelow (k, maxInstances (f)) || ! isFxChannel (ch)) return nullptr;
    const auto i = (size_t) k;
    const auto& c = fxOf (ch);
    switch (f)
    {
        case Fx::denoiser:   return c.denoisers[i].on;
        case Fx::eq:         return c.eqs[i].on;
        case Fx::gate:       return c.gates[i].on;
        case Fx::comp:       return c.comps[i].on;
        case Fx::utility:    return c.utilities[i].on;
        case Fx::limiter:    return c.limiters[i].on;
        case Fx::stems:      return c.stems.on;
        case Fx::transpose:  return c.transpose.on;
        case Fx::correction: return c.correctionAt (k).on;
        case Fx::headphone:  return c.headphones[i].on;
        case Fx::voice:      return c.voices[i].on;
        case Fx::saturation: return c.saturations[i].on;
        case Fx::sidechain:  return c.sidechains[i].on;
        case Fx::reverb:     return c.reverbs[i].on;
        case Fx::deesser:    return c.deessers[i].on;
        default:             return nullptr;
    }
}

std::vector<Param*> Engine::fxParams (int ch, Fx f, int k) const
{
    std::vector<Param*> out;
    auto* on = fxOnParam (ch, f, k);
    if (on == nullptr) return out;
    const auto prefix = channelPrefix (ch) + fxPart (f, k) + ".";
    for (auto& p : params.all())
        if (p->id.startsWith (prefix)) out.push_back (p.get());
    return out;
}

namespace
{
/** Where a built-in effect goes when it is added without a position: right after the last one of the same kind,
    else after the last built-in effect that usually comes before it, otherwise at the start (a limiter: the end). */
int usualIndex (const PluginChain& chain, Fx f, const std::vector<Fx>& order)
{
    int same = -1;
    for (int i = 0; i < chain.size(); ++i)
        if (auto* s = chain.getSlot (i); s != nullptr && s->builtin == f) same = i;
    if (same >= 0) return same + 1;
    if (f == Fx::limiter) return -1;
    const auto rank = [&order] (Fx x) { return (int) (std::find (order.begin(), order.end(), x) - order.begin()); };
    int index = 0;
    for (int i = 0; i < chain.size(); ++i)
        if (auto* s = chain.getSlot (i); s != nullptr && ! s->isPlugin() && s->builtin != Fx::limiter && rank (s->builtin) < rank (f))
            index = i + 1;
    return index;
}
} // namespace

int Engine::addBuiltin (int ch, Fx f, int index)
{
    auto& chain = chainFor (ch);
    for (int k = 0; k < maxInstances (f); ++k)
    {
        auto* on = fxOnParam (ch, f, k);
        if (on == nullptr) return -1;
        if (chain.hasBuiltin (f, k)) continue;
        if (f == Fx::denoiser) prepareDenoiser (fxOf (ch).denoisers[(size_t) k]);
        for (auto* p : fxParams (ch, f, k)) p->reset();   // a fresh instance
        if (f == Fx::stems) prepareStems (fxOf (ch));
        if (f == Fx::transpose) prepareTranspose (fxOf (ch));
        if (f == Fx::reverb) prepareReverb (fxOf (ch).reverbs[(size_t) k]);
        chain.addBuiltin (f, k, index >= 0 ? index : usualIndex (chain, f, allowedFx (ch)));
        on->set (1.0f);
        return k;
    }
    return -1;
}

void Engine::removeBuiltin (int ch, Fx f, int k)
{
    auto& chain = chainFor (ch);
    if (const int i = chain.indexOf (f, k); i >= 0) chain.remove (i);
    for (auto* p : fxParams (ch, f, k)) p->reset();
    if (auto* on = fxOnParam (ch, f, k)) on->set (0.0f);   // e.g. the first limiter is on by default
    if (f == Fx::correction) setCorrection (ch, {}, k);
    if (f == Fx::headphone) setHeadphone (ch, k, {}, {});
    if (f == Fx::eq) eqMatchFromXml (ch, k, nullptr);
    if (f == Fx::stems) releaseStems (fxOf (ch));
}

std::vector<Param*> VoiceFx::Offsets::all() const
{
    std::vector<Param*> v { hpf };
    for (size_t b = 0; b < gain.size(); ++b) { v.push_back (gain[b]); v.push_back (freq[b]); v.push_back (q[b]); }
    for (auto* p : { gateThr, gateRange, gateRelease, compInput, compThr, compRatio, compAttack, compRelease, compMakeup,
                     comp2Thr, comp2Ratio, comp2Attack, comp2Release, satDrive, satWarmth, satMix, ceiling })
        v.push_back (p);
    return v;
}

dsp::VoiceOffsets VoiceFx::offsets() const noexcept
{
    dsp::VoiceOffsets o;
    if (off.hpf == nullptr) return o;
    o.hpfOct = off.hpf->get();
    for (size_t b = 0; b < off.gain.size(); ++b)
    {
        o.gainDb[b] = off.gain[b]->get();
        o.freqOct[b] = off.freq[b]->get();
        o.qOct[b] = off.q[b]->get();
    }
    o.gateThrDb = off.gateThr->get();
    o.gateRangeDb = off.gateRange->get();
    o.gateReleaseOct = off.gateRelease->get();
    o.compInputDb = off.compInput->get();
    o.compThrDb = off.compThr->get();
    o.compRatio = off.compRatio->get();
    o.compAttackOct = off.compAttack->get();
    o.compReleaseOct = off.compRelease->get();
    o.compMakeupDb = off.compMakeup->get();
    o.comp2ThrDb = off.comp2Thr->get();
    o.comp2Ratio = off.comp2Ratio->get();
    o.comp2AttackOct = off.comp2Attack->get();
    o.comp2ReleaseOct = off.comp2Release->get();
    o.satDriveDb = off.satDrive->get();
    o.satWarmth = off.satWarmth->get() * 0.01f;
    o.satMix = off.satMix->get() * 0.01f;
    o.ceilingDb = off.ceiling->get();
    return o;
}

juce::String Engine::convertVoice (int ch, int k)
{
    if (! isFxChannel (ch) || ! juce::isPositiveAndBelow (k, kFxInstances)) return "No Studio Voice here";
    auto& c = fxOf (ch);
    auto& chain = chainFor (ch);
    const int at = chain.indexOf (Fx::voice, k);
    if (at < 0) return "Studio Voice is not in the chain";
    auto& v = c.voices[(size_t) k];
    if (v.live.load() && v.rack >= 0)
    {
        // Its blocks are real already: they stay with what they run now, without Studio Voice and its rack.
        const int r = v.rack;
        releaseVoiceRack (ch, v);
        removeBuiltin (ch, Fx::voice, k);
        chain.ungroup (r);
        return {};
    }
    const bool wasOn = v.on->isOn();
    const float t = v.amountNorm();
    const auto d = v.currentDesign();   // with the user's offsets

    // The stages that change something at this amount, in the order Studio Voice runs them
    // (which: 0 = the first compressor, 1 = the second).
    struct Stage { Fx f; int which; };
    std::vector<Stage> stages;
    if (t > 0.0f)
    {
        stages.push_back ({ Fx::eq, 0 });
        if (d.gate.rangeDb < -0.05f) stages.push_back ({ Fx::gate, 0 });
        stages.push_back ({ Fx::comp, 0 });
        if (d.comp2On) stages.push_back ({ Fx::comp, 1 });
        if (d.sat.driveDb > 0.05f) stages.push_back ({ Fx::saturation, 0 });
        stages.push_back ({ Fx::limiter, 0 });
    }
    for (const auto& st : stages)
    {
        int freeCount = 0, need = 0;
        for (int i = 0; i < maxInstances (st.f); ++i) if (! chain.hasBuiltin (st.f, i)) ++freeCount;
        for (const auto& g : stages) if (g.f == st.f) ++need;
        if (freeCount < need)
            return "Not enough free " + fxName (st.f) + " blocks (a chain can have " + juce::String (maxInstances (st.f))
                 + ", Studio Voice needs " + juce::String (need) + "): remove one first";
    }

    removeBuiltin (ch, Fx::voice, k);
    int index = at;
    for (const auto& st : stages)
    {
        const auto f = st.f;
        const int i = addBuiltin (ch, f, index++);
        if (i < 0) continue;
        const auto u = (size_t) i;
        switch (f)
        {
            case Fx::eq:
            {
                auto& eq = c.eqs[u];
                for (int b = 0; b < d.numBands && b < ParamEq::kBands; ++b)
                {
                    const auto& band = d.bands[(size_t) b];
                    if (ParamEq::typeUsesGain (band.type) && std::abs (band.gainDb) < 0.05f) continue;
                    eq.bandOn[(size_t) b]->set (1.0f);
                    eq.enabled[(size_t) b]->set (1.0f);
                    eq.type[(size_t) b]->set ((float) band.type);
                    eq.gain[(size_t) b]->set (band.gainDb);
                    eq.freq[(size_t) b]->set (band.freq);
                    eq.q[(size_t) b]->set (band.q);
                }
                break;
            }
            case Fx::gate:
            {
                auto& g = c.gates[u];
                g.thr->set (d.gate.thresholdDb);
                g.range->set (d.gate.rangeDb);
                g.attack->set (d.gate.attackMs);
                g.hold->set (d.gate.holdMs);
                g.release->set (d.gate.releaseMs);
                break;
            }
            case Fx::comp:
            {
                auto& cp = c.comps[u];
                const auto& cs = st.which == 0 ? d.comp : d.comp2;
                cp.input->set (cs.inputDb);
                cp.thr->set (cs.thresholdDb);
                cp.ratio->set (cs.ratio);
                cp.knee->set (cs.kneeDb);
                cp.attack->set (cs.attackMs);
                cp.release->set (cs.releaseMs);
                cp.makeup->set (cs.makeupDb);
                cp.autoGain->set (0.0f);
                break;
            }
            case Fx::saturation:
            {
                auto& sa = c.saturations[u];
                sa.drive->set (d.sat.driveDb);
                sa.warmth->set (d.sat.warmth * 100.0f);
                sa.mix->set (d.sat.mix * 100.0f);
                sa.output->set (d.sat.outputDb);
                sa.mode->set ((float) d.sat.mode);
                sa.speed->set ((float) d.sat.speed);
                break;
            }
            case Fx::limiter:
                c.limiters[u].ceiling->set (d.ceilingDb);
                break;
            default: break;
        }
        if (! wasOn)
            if (auto* on = fxOnParam (ch, f, i)) on->set (0.0f);
    }
    return {};
}


//==============================================================================
// Studio Voice as a rack of real blocks (30.11.)
namespace
{
/** Which blocks of a Studio Voice rack are its stages (instances, -1 = none): the first EQ, gate, compressor,
    saturation and limiter after it, the second compressor = the peak stage. */
struct VoiceRoles
{
    int eq = -1, gate = -1, comp = -1, comp2 = -1, sat = -1, lim = -1;
    uint64_t key() const noexcept
    {
        uint64_t k = 0;
        for (int v : { eq, gate, comp, comp2, sat, lim }) k = k * 8 + (uint64_t) (v + 1);
        return k + 1;
    }
};

VoiceRoles voiceRoles (const PluginChain& chain, int rack)
{
    VoiceRoles ro;
    const auto range = chain.rackRange (rack);
    for (int i = range.getStart() + 1; range.getStart() >= 0 && i <= range.getEnd(); ++i)
    {
        auto* s = chain.getSlot (i);
        if (s->isPlugin()) continue;
        const int k = s->fxInstance;
        switch (s->builtin)
        {
            case Fx::eq:         if (ro.eq < 0) ro.eq = k; break;
            case Fx::gate:       if (ro.gate < 0) ro.gate = k; break;
            case Fx::comp:       if (ro.comp < 0) ro.comp = k; else if (ro.comp2 < 0) ro.comp2 = k; break;
            case Fx::saturation: if (ro.sat < 0) ro.sat = k; break;
            case Fx::limiter:    if (ro.lim < 0) ro.lim = k; break;
            default: break;
        }
    }
    return ro;
}

bool nearlyEqual (float a, float b) noexcept { return std::abs (a - b) <= 1.0e-5f * juce::jmax (1.0f, std::abs (a)); }
} // namespace

bool Engine::makeVoiceRack (int ch)
{
    auto& chain = chainFor (ch);
    auto& v = fxOf (ch).voices[0];
    const int at = chain.indexOf (Fx::voice, 0);
    if (at < 0 || chain.freeRack() < 0) return false;
    const auto d = v.currentDesign();
    std::vector<Fx> stages { Fx::eq, Fx::gate, Fx::comp };
    if (d.comp2On) stages.push_back (Fx::comp);
    stages.push_back (Fx::saturation);
    stages.push_back (Fx::limiter);
    for (auto f : stages)
    {
        int freeCount = 0, need = 0;
        for (int i = 0; i < maxInstances (f); ++i) if (! chain.hasBuiltin (f, i)) ++freeCount;
        for (auto g : stages) if (g == f) ++need;
        if (freeCount < need) return false;
    }
    std::vector<int> slots { at };
    int index = at + 1;
    for (auto f : stages)
        if (addBuiltin (ch, f, index) >= 0) slots.push_back (index++);
    const int r = chain.groupIntoRack (slots, "Studio Voice");
    if (r < 0) return false;
    chain.racks[(size_t) r].showMacros = false;
    chain.racks[(size_t) r].folded = ! v.showFx->isOn();
    v.structProfile = v.profileIndex();
    return true;
}

void Engine::releaseVoiceRack (int ch, VoiceFx& v)
{
    for (auto& d : v.driven) d.p->driven = false;
    v.driven.clear();
    if (v.rack >= 0) chainFor (ch).rackHold[(size_t) v.rack].store (false, std::memory_order_relaxed);
    v.rack = -1;
    v.rolesKey = v.structKey = 0;
    v.measureEq.store (-1, std::memory_order_relaxed);
    v.live.store (false, std::memory_order_release);
}

void Engine::bindVoiceStages (int ch, VoiceFx& v)
{
    for (auto& d : v.driven) d.p->driven = false;
    v.driven.clear();
    const auto ro = voiceRoles (chainFor (ch), v.rack);
    auto& c = fxOf (ch);
    using VD = dsp::VoiceDesign;
    auto add = [&v] (Param* p, Param* off, bool octaves, std::function<float (const VD&)> value)
    {
        p->driven = true;
        v.driven.push_back ({ p, off, octaves, std::move (value) });
    };
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    if (ro.eq >= 0)
    {
        auto& eq = c.eqs[(size_t) ro.eq];
        add (eq.freq[0], v.off.hpf, true, [] (const VD& d) { return d.bands[0].freq; });
        for (int b = 1; b < VD::kBands; ++b)
        {
            const auto i = (size_t) (b - 1);
            add (eq.gain[(size_t) b], v.off.gain[i], false, [b, nan] (const VD& d) { return b < d.numBands ? d.bands[(size_t) b].gainDb : nan; });
            add (eq.freq[(size_t) b], v.off.freq[i], true, [b, nan] (const VD& d) { return b < d.numBands ? d.bands[(size_t) b].freq : nan; });
            add (eq.q[(size_t) b], v.off.q[i], true, [b, nan] (const VD& d) { return b < d.numBands ? d.bands[(size_t) b].q : nan; });
        }
    }
    if (ro.gate >= 0)
    {
        auto& g = c.gates[(size_t) ro.gate];
        add (g.thr, v.off.gateThr, false, [] (const VD& d) { return d.gate.thresholdDb; });
        add (g.range, v.off.gateRange, false, [] (const VD& d) { return d.gate.rangeDb; });
        add (g.release, v.off.gateRelease, true, [] (const VD& d) { return d.gate.releaseMs; });
    }
    if (ro.comp >= 0)
    {
        auto& cp = c.comps[(size_t) ro.comp];
        add (cp.input, v.off.compInput, false, [] (const VD& d) { return d.comp.inputDb; });
        add (cp.thr, v.off.compThr, false, [] (const VD& d) { return d.comp.thresholdDb; });
        add (cp.ratio, v.off.compRatio, false, [] (const VD& d) { return d.comp.ratio; });
        add (cp.attack, v.off.compAttack, true, [] (const VD& d) { return d.comp.attackMs; });
        add (cp.release, v.off.compRelease, true, [] (const VD& d) { return d.comp.releaseMs; });
        add (cp.makeup, v.off.compMakeup, false, [] (const VD& d) { return d.comp.makeupDb; });
    }
    if (ro.comp2 >= 0)
    {
        auto& cp = c.comps[(size_t) ro.comp2];
        add (cp.thr, v.off.comp2Thr, false, [] (const VD& d) { return d.comp2.thresholdDb; });
        add (cp.ratio, v.off.comp2Ratio, false, [] (const VD& d) { return d.comp2.ratio; });
        add (cp.attack, v.off.comp2Attack, true, [] (const VD& d) { return d.comp2.attackMs; });
        add (cp.release, v.off.comp2Release, true, [] (const VD& d) { return d.comp2.releaseMs; });
    }
    if (ro.sat >= 0)
    {
        auto& sa = c.saturations[(size_t) ro.sat];
        add (sa.drive, v.off.satDrive, false, [] (const VD& d) { return d.sat.driveDb; });
        add (sa.warmth, v.off.satWarmth, false, [] (const VD& d) { return d.sat.warmth * 100.0f; });
        add (sa.mix, v.off.satMix, false, [] (const VD& d) { return d.sat.mix * 100.0f; });
    }
    if (ro.lim >= 0)
        add (c.limiters[(size_t) ro.lim].ceiling, v.off.ceiling, false, [] (const VD& d) { return d.ceilingDb; });
    v.measureEq.store (ro.eq, std::memory_order_relaxed);
    v.rolesKey = ro.key();
    v.structKey = 0;   // fixed settings written anew
}

void Engine::updateVoiceRacks()
{
    for (int ch = 0; ch < kNumChannels; ++ch)
    {
        if (! isFxChannel (ch)) continue;
        auto& v = fxOf (ch).voices[0];
        if (v.on == nullptr) continue;
        auto& chain = chainFor (ch);
        const int at = isChannelActive (ch) ? chain.indexOf (Fx::voice, 0) : -1;
        auto* head = chain.getSlot (at);
        if (head == nullptr) { if (v.live.load() || ! v.driven.empty()) releaseVoiceRack (ch, v); v.buildFailed = false; continue; }
        // A new Studio Voice (added, old session, pasted alone): its blocks are made once. Not again while the chain
        // stays as it was when that failed (no free rack / instances: it then runs everything itself).
        if (head->rack < 0 && ! (v.buildFailed && v.buildFailedAt == chain.getVersion()))
        {
            if (v.live.load()) releaseVoiceRack (ch, v);
            v.buildFailed = ! makeVoiceRack (ch);
            v.buildFailedAt = chain.getVersion();
        }
        const int r = head->rack;
        if (r < 0 || ! chain.isVoiceRack (r)) { if (v.live.load() || ! v.driven.empty()) releaseVoiceRack (ch, v); continue; }
        if (r != v.rack)
        {
            releaseVoiceRack (ch, v);
            v.rack = r;
        }
        auto& info = chain.racks[(size_t) r];
        const auto profile = v.profileIndex();
        const bool comp2On = dsp::StudioVoice::recipe (profile).comp2On;

        // Another profile: the peak compressor comes and goes with it (it is part of Radio and Singing).
        if (v.structProfile != profile)
        {
            v.structProfile = profile;
            auto ro = voiceRoles (chain, r);
            if (comp2On && ro.comp2 < 0 && ro.comp >= 0)
            {
                const int after = chain.indexOf (Fx::comp, ro.comp) + 1;
                if (addBuiltin (ch, Fx::comp, after) >= 0) chain.setRack (after, r);
            }
            else if (! comp2On && ro.comp2 >= 0)
                removeBuiltin (ch, Fx::comp, ro.comp2);
        }
        if (const auto key = voiceRoles (chain, r).key(); key != v.rolesKey) bindVoiceStages (ch, v);

        // Off or at amount 0: its blocks rest (it did nothing at all there before either).
        // Not learned yet (30.11.: "Learn my mic" is needed first): nothing runs, the rack stays folded.
        const bool learned = v.learned->isOn();
        chain.rackHold[(size_t) r].store (! (learned && v.on->isOn() && v.amount->get() > 0.0f), std::memory_order_relaxed);
        if (const bool folded = ! (learned && v.showFx->isOn()); info.folded != folded || info.showMacros || info.name != "Studio Voice")
        {
            info.folded = folded;
            info.showMacros = false;
            info.name = "Studio Voice";
            chain.touch();
        }
        v.live.store (true, std::memory_order_release);

        // What it runs now: without the user's offsets (to turn a change on a block into an offset) and with them.
        const auto m = v.dsp.getMatch();
        const auto o = v.offsets();
        const float t = v.amountNorm();
        const float noise = v.dsp.noiseFloorDb.load (std::memory_order_relaxed), level = v.dsp.fullLevelGain.load (std::memory_order_relaxed);
        const auto base = dsp::StudioVoice::design (profile, t, noise, level, &m, nullptr);
        const auto full = dsp::StudioVoice::design (profile, t, noise, level, &m, &o);

        // Fixed settings of its blocks (filter types, knee, times it has no knob for): written when they are made, for
        // another profile or another learned mic. Not turned all the time: the user may change them.
        uint64_t sk = (uint64_t) profile * 131 + (uint64_t) full.numBands;
        for (int b = 0; b < full.numBands; ++b) sk = sk * 31 + (uint64_t) full.bands[(size_t) b].type;
        sk = sk * 1000003ull + v.fittedKey + v.rolesKey;
        if (sk != v.structKey)
        {
            v.structKey = sk;
            const auto ro = voiceRoles (chain, r);
            auto& c = fxOf (ch);
            if (ro.eq >= 0)
            {
                auto& eq = c.eqs[(size_t) ro.eq];
                for (int b = 0; b < dsp::VoiceDesign::kBands; ++b)
                {
                    const auto u = (size_t) b;
                    if (b < full.numBands)
                    {
                        eq.bandOn[u]->set (1.0f);
                        eq.enabled[u]->set (1.0f);
                        eq.type[u]->set ((float) full.bands[u].type);
                        if (b == 0) { eq.q[u]->set (full.bands[u].q); eq.gain[u]->set (0.0f); }
                    }
                    else eq.bandOn[u]->set (0.0f);
                }
            }
            if (ro.gate >= 0)
            {
                c.gates[(size_t) ro.gate].attack->set (full.gate.attackMs);
                c.gates[(size_t) ro.gate].hold->set (full.gate.holdMs);
            }
            auto fixedComp = [&c] (int k, const dsp::CompSettings& cs, bool second)
            {
                if (k < 0) return;
                auto& cp = c.comps[(size_t) k];
                cp.knee->set (cs.kneeDb);
                cp.autoGain->set (0.0f);
                if (second) { cp.input->set (cs.inputDb); cp.makeup->set (cs.makeupDb); }
            };
            fixedComp (ro.comp, full.comp, false);
            fixedComp (ro.comp2, full.comp2, true);
            if (ro.sat >= 0)
            {
                auto& sa = c.saturations[(size_t) ro.sat];
                sa.output->set (full.sat.outputDb);
                sa.mode->set ((float) full.sat.mode);
            }
        }

        // The knobs it turns. A value that is not what it set last was changed by the user (or MIDI): that becomes
        // the offset, and the block keeps it while AMOUNT moves the rest.
        for (auto& d : v.driven)
        {
            const float target = d.value (full);
            if (! std::isfinite (target)) { d.last = std::numeric_limits<float>::quiet_NaN(); continue; }
            const float cur = d.p->get();
            if (std::isfinite (d.last) && ! nearlyEqual (cur, d.last))
            {
                const float b = d.value (base);
                if (d.offset != nullptr && std::isfinite (b))
                {
                    const float off = d.octaves ? std::log2 (juce::jmax (1.0e-6f, cur) / juce::jmax (1.0e-6f, b)) : cur - b;
                    d.offset->set (off, d.p->isExternalChange());
                }
                d.last = cur;
                continue;
            }
            if (! nearlyEqual (cur, target)) d.p->setDriven (target);
            d.last = d.p->get();
        }

        // The block's live line (LEVEL / COMP): its compressors' reduction now.
        v.dsp.levelGain.store (full.comp.inputDb, std::memory_order_relaxed);
        const auto ro = voiceRoles (chain, r);
        float gr = 0.0f;
        if (ro.comp >= 0)  { const float g = fxOf (ch).comps[(size_t) ro.comp].gr.load (std::memory_order_relaxed);  v.dsp.comp1Gr.store (g); gr += juce::jmax (0.0f, g); }
        if (ro.comp2 >= 0) { const float g = fxOf (ch).comps[(size_t) ro.comp2].gr.load (std::memory_order_relaxed); v.dsp.comp2Gr.store (g); gr += juce::jmax (0.0f, g); }
        v.dsp.compGr.store (gr, std::memory_order_relaxed);
    }
}

void Engine::resetVoiceOffsets (int ch)
{
    if (! isFxChannel (ch)) return;
    auto& v = fxOf (ch).voices[0];
    for (auto* p : v.off.all()) p->reset();
    for (auto& d : v.driven) d.last = std::numeric_limits<float>::quiet_NaN();
}

bool Engine::hasVoiceOffsets (int ch) const
{
    if (! isFxChannel (ch)) return false;
    for (auto* p : fxOf (ch).voices[0].off.all()) if (p->get() != p->defaultValue) return true;
    return false;
}

bool Engine::resetDrivenOffset (Param& p)
{
    if (! p.driven) return false;
    for (int ch = 0; ch < kNumChannels; ++ch)
    {
        if (! isFxChannel (ch)) continue;
        for (auto& d : fxOf (ch).voices[0].driven)
            if (d.p == &p)
            {
                if (d.offset != nullptr) d.offset->reset();
                d.last = std::numeric_limits<float>::quiet_NaN();
                return true;
            }
    }
    return false;
}

//==============================================================================
Param* Engine::linkTarget (int ch, int slotIndex, const juce::String& key) const
{
    if (! isFxChannel (ch)) return nullptr;
    auto* s = chainFor (ch).getSlot (slotIndex);
    if (s == nullptr || s->isPlugin() || key.startsWithChar ('@')) return nullptr;
    return params.find (channelPrefix (ch) + fxPart (s->builtin, s->fxInstance) + key);
}

int Engine::slotOfParam (int ch, const Param& p, juce::String* key) const
{
    if (! isFxChannel (ch)) return -1;
    const auto& chain = chainFor (ch);
    const auto prefix = channelPrefix (ch);
    for (int i = 0; i < chain.size(); ++i)
    {
        auto* s = chain.getSlot (i);
        if (s->isPlugin()) continue;
        const auto base = prefix + fxPart (s->builtin, s->fxInstance);
        if (p.id.startsWith (base + "."))
        {
            if (key != nullptr) *key = p.id.substring (base.length());
            return i;
        }
    }
    return -1;
}

bool Engine::linkToMacro (int ch, const Param& p, int macro)
{
    juce::String key;
    const int i = slotOfParam (ch, p, &key);
    auto& chain = chainFor (ch);
    auto* s = chain.getSlot (i);
    if (s == nullptr || s->rack < 0 || ! juce::isPositiveAndBelow (macro, kMacros) || key == ".on") return false;
    bool first = true;
    for (int j = 0; j < chain.size(); ++j)
        for (auto& l : chain.getSlot (j)->links)
            if (chain.getSlot (j)->rack == s->rack && l.macro == macro) first = false;
    s->links.erase (std::remove_if (s->links.begin(), s->links.end(), [&] (const MacroLink& l) { return l.key == key; }), s->links.end());
    s->links.push_back ({ macro, key, 0.0f, 1.0f });
    // The first link: the macro takes the parameter's place, so nothing jumps. Later ones follow the macro.
    if (first)
        if (auto* m = chain.rackMacro[(size_t) s->rack][(size_t) macro]) m->setNormalised (p.getNormalised());
    chain.touch();   // saved with the session
    updateRackMacros (true);
    return true;
}

bool Engine::linkPluginToMacro (int ch, int slotIndex, int paramIndex, int macro)
{
    auto& chain = chainFor (ch);
    auto* s = chain.getSlot (slotIndex);
    if (s == nullptr || ! s->isPlugin() || s->rack < 0 || ! juce::isPositiveAndBelow (macro, kMacros)) return false;
    auto& ps = s->instance->getParameters();
    if (! juce::isPositiveAndBelow (paramIndex, ps.size())) return false;
    const auto key = "@" + juce::String (paramIndex);
    bool first = true;
    for (int j = 0; j < chain.size(); ++j)
        for (auto& l : chain.getSlot (j)->links)
            if (chain.getSlot (j)->rack == s->rack && l.macro == macro) first = false;
    s->links.erase (std::remove_if (s->links.begin(), s->links.end(), [&] (const MacroLink& l) { return l.key == key; }), s->links.end());
    s->links.push_back ({ macro, key, 0.0f, 1.0f });
    if (first)
        if (auto* m = chain.rackMacro[(size_t) s->rack][(size_t) macro]) m->setNormalised (ps[paramIndex]->getValue());
    chain.touch();
    updateRackMacros (true);
    return true;
}

juce::String Engine::linkName (int ch, int slotIndex, const MacroLink& l) const
{
    auto* s = chainFor (ch).getSlot (slotIndex);
    if (s == nullptr) return l.key;
    if (s->isPlugin())
    {
        auto& ps = s->instance->getParameters();
        const int idx = l.key.substring (1).getIntValue();
        return s->instance->getName() + ": " + (juce::isPositiveAndBelow (idx, ps.size()) ? ps[idx]->getName (40) : l.key);
    }
    if (auto* p = linkTarget (ch, slotIndex, l.key))
    {
        // The parameter's name without the channel ("In 1 Comp 2 Threshold" -> "Comp 2 Threshold").
        auto words = juce::StringArray::fromTokens (p->name, " ", {});
        const int skip = words[0] == "Rec" ? 3 : (words[0] == "In" || words[0] == "Bus") ? 2 : 0;
        words.removeRange (0, juce::jmin (skip, words.size() - 1));
        return words.joinIntoString (" ");
    }
    return fxName (s->builtin) + ": " + l.key;
}

void Engine::syncPluginSwitches()
{
    // A moved switch parameter (MIDI, hotkey, scene of a mapping) switches its plugin; a plugin switched any other
    // way (its ON button, remote, undo) moves the parameter, so LEDs / motor faders follow.
    for (int ch = 0; ch < kNumChannels; ++ch)
    {
        if (! isFxChannel (ch)) continue;
        auto& chain = chainFor (ch);
        for (int i = 0; i < chain.size(); ++i)
        {
            auto* s = chain.getSlot (i);
            if (! s->isPlugin() || ! juce::isPositiveAndBelow (s->onSwitch, kPluginSwitches)) continue;
            auto* p = chain.pluginOn[(size_t) s->onSwitch];
            if (p == nullptr) continue;
            if (p->getVersion() != s->onSeen)
            {
                if (s->bypassed.load() == p->isOn()) s->bypassed = ! p->isOn();
            }
            else if (p->isOn() == s->bypassed.load())
                p->set (s->bypassed.load() ? 0.0f : 1.0f, true);
            s->onSeen = p->getVersion();
        }
    }
}

void Engine::updateRackMacros (bool force)
{
    const auto count = Param::changeCount();
    if (! force && count == macroChangeSeen) return;
    macroChangeSeen = count;
    for (int ch = 0; ch < kNumChannels; ++ch)
    {
        if (! isFxChannel (ch)) continue;
        auto& chain = chainFor (ch);
        if (chain.size() == 0) continue;
        for (int r = 0; r < kRacks; ++r)
        {
            auto& info = chain.racks[(size_t) r];
            uint32_t moved = 0;   // bit m: macro m changed
            for (int m = 0; m < kMacros; ++m)
                if (auto* p = chain.rackMacro[(size_t) r][(size_t) m]; p != nullptr && (force || p->getVersion() != info.seen[(size_t) m]))
                {
                    info.seen[(size_t) m] = p->getVersion();
                    moved |= 1u << m;
                }
            if (moved == 0) continue;
            for (int i = 0; i < chain.size(); ++i)
            {
                auto* s = chain.getSlot (i);
                if (s->rack != r) continue;
                for (auto& l : s->links)
                {
                    if ((moved & (1u << l.macro)) == 0) continue;
                    const float t = chain.rackMacro[(size_t) r][(size_t) l.macro]->getNormalised();
                    const float v = juce::jlimit (0.0f, 1.0f, l.lo + (l.hi - l.lo) * t);
                    if (s->isPlugin())
                    {
                        auto& ps = s->instance->getParameters();
                        const int idx = l.key.substring (1).getIntValue();
                        if (juce::isPositiveAndBelow (idx, ps.size()) && std::abs (ps[idx]->getValue() - v) > 1.0e-6f)
                            ps[idx]->setValueNotifyingHost (v);
                    }
                    else if (auto* p = linkTarget (ch, i, l.key))
                        p->setNormalised (v, true);   // like MIDI: the macro is the undo step, not every target
                }
            }
        }
    }
}

void Engine::startVoiceLearn (int ch)
{
    if (! isFxChannel (ch)) return;
    auto& v = fxOf (ch).voices[0];
    // The ring is allocated once (the audio thread never writes to it before that); later it is only drained.
    const int need = (int) (sampleRate * 2.0);   // drained 10x per second
    if (! v.listening.load() && v.ring.getCapacity() < need) v.ring.allocate (2, need);
    else if (const int n = v.ring.available(); n > 0)
    {
        std::vector<float> tmp ((size_t) n * 2);
        float* dst[2] = { tmp.data(), tmp.data() + n };
        v.ring.read (dst, 2, n);
    }
    v.analyzer.reset (sampleRate, 85.0, true);
    v.learnState = VoiceFx::Learn::listening;
    v.suggestDenoiser = false;
    v.learnProgress = 0.0f;
    v.learnMessage = "Speak normally ...";
    v.listening.store (true, std::memory_order_release);
}

void Engine::startNoiseLearn (int ch)
{
    if (! isFxChannel (ch)) return;
    startVoiceLearn (ch);   // the same ring
    auto& v = fxOf (ch).voices[0];
    v.learnState = VoiceFx::Learn::quiet;
    v.quietLevels.clear();
    v.quietPeaks.clear();
    v.quietEnv = 0.0f;
    v.quietSeconds = 0.0;
    v.quietProgress = 0.0f;
    v.quietNoiseDb = -120.0f;
    v.denoiserAsked = false;
    v.learnMessage = "Stay quiet ...";
}

void Engine::cancelVoiceLearn (int ch)
{
    if (! isFxChannel (ch)) return;
    auto& v = fxOf (ch).voices[0];
    v.listening.store (false, std::memory_order_release);
    v.learnState = VoiceFx::Learn::idle;
    v.learnMessage = {};
}

void Engine::forgetVoiceLearn (int ch)
{
    if (! isFxChannel (ch)) return;
    cancelVoiceLearn (ch);
    auto& v = fxOf (ch).voices[0];
    v.learned->set (0.0f);
    v.pitch->reset();
    for (auto* p : { v.noise, v.speech, v.range, v.crest, v.rumble, v.noisePeak }) p->reset();
    for (auto* m : v.mic) m->reset();
}

bool Engine::addVoiceDenoiser (int ch)
{
    if (! isFxChannel (ch)) return false;
    auto& chain = chainFor (ch);
    const int at = chain.indexOf (Fx::voice, 0);
    if (addBuiltin (ch, Fx::denoiser, at >= 0 ? at : -1) < 0) return false;
    // What Studio Voice hears gets quieter in the pauses: its learned floor follows (the denoiser takes about 20 dB
    // off steady noise with room to spare; the live measurement then finds the rest).
    auto& v = fxOf (ch).voices[0];
    v.noise->set (juce::jmax (-90.0f, v.noise->get() - 20.0f));
    if (v.noisePeak->get() > -120.0f) v.noisePeak->set (juce::jmax (-100.0f, v.noisePeak->get() - 20.0f));
    v.suggestDenoiser = false;
    return true;
}

void Engine::updateVoices()
{
    constexpr double kNeedSeconds = 8.0, kGiveUpSeconds = 40.0;
    for (int ch = 0; ch < kNumChannels; ++ch)
    {
        if (! isFxChannel (ch)) continue;
        auto& v = fxOf (ch).voices[0];
        if (v.learned == nullptr) continue;
        if (v.learnState == VoiceFx::Learn::quiet)
        {
            // Silence first (wish of the user 30.11.: the gate is set from it): levels of short pieces; the noise floor
            // is their 30th percentile (a cough or a word in between does not count).
            constexpr double kQuietSeconds = 3.0;
            if (const int n = v.ring.available(); n > 0)
            {
                std::vector<float> l ((size_t) n), r ((size_t) n);
                float* dst[2] = { l.data(), r.data() };
                v.ring.read (dst, 2, n);
                const int piece = juce::jmax (1, (int) (sampleRate * 0.02));
                const float envCoef = (float) std::exp (-1.0 / (0.005 * sampleRate));   // the gate's detector (dsp::Gate)
                for (int at = 0; at + piece <= n; at += piece)
                {
                    double ms = 0.0;
                    float top = 0.0f;
                    for (int i = at; i < at + piece; ++i)
                    {
                        const double x = 0.5 * (l[(size_t) i] + r[(size_t) i]);
                        ms += x * x;
                        const float a = juce::jmax (std::abs (l[(size_t) i]), std::abs (r[(size_t) i]));
                        v.quietEnv = a > v.quietEnv ? a : v.quietEnv * envCoef + a * (1.0f - envCoef);
                        top = juce::jmax (top, v.quietEnv);
                    }
                    v.quietLevels.push_back ((float) (10.0 * std::log10 (ms / piece + 1.0e-20)));
                    v.quietPeaks.push_back (20.0f * std::log10 (top + 1.0e-10f));
                }
                v.quietSeconds += n / sampleRate;
            }
            v.quietProgress = (float) juce::jlimit (0.0, 1.0, v.quietSeconds / kQuietSeconds);
            if (v.quietSeconds >= kQuietSeconds && ! v.quietLevels.empty())
            {
                auto lv = v.quietLevels;
                const auto k = (long) (0.3 * (double) lv.size());
                std::nth_element (lv.begin(), lv.begin() + k, lv.end());
                v.quietNoiseDb = lv[(size_t) k];
                // The noise's peaks: 90th percentile of the pieces' highest detector value (a click in between does not count).
                auto pk = v.quietPeaks;
                const auto kp = (long) (0.9 * (double) (pk.size() - 1));
                std::nth_element (pk.begin(), pk.begin() + kp, pk.end());
                v.listening.store (false, std::memory_order_release);
                v.noise->set (v.quietNoiseDb);
                v.noisePeak->set (pk[(size_t) kp]);
                v.learnState = VoiceFx::Learn::done;
                v.learnMessage = "Noise floor " + juce::String (juce::roundToInt (v.quietNoiseDb)) + " dB (peaks "
                               + juce::String (juce::roundToInt (pk[(size_t) kp])) + " dB)";
                // Loud noise and no denoiser: offer one (the voice is not known yet: by the level alone).
                if (v.quietNoiseDb > -60.0f && ! chainFor (ch).hasBuiltin (Fx::denoiser))
                {
                    v.suggestDenoiser = true;
                    v.denoiserAsked = true;
                }
            }
            continue;
        }
        if (v.learnState == VoiceFx::Learn::listening)
        {
            std::vector<float> l, r;
            if (const int n = v.ring.available(); n > 0)
            {
                l.resize ((size_t) n); r.resize ((size_t) n);
                float* dst[2] = { l.data(), r.data() };
                v.ring.read (dst, 2, n);
                for (int i = 0; i < n; ++i) l[(size_t) i] = 0.5f * (l[(size_t) i] + r[(size_t) i]);
                v.analyzer.feed (l.data(), n);
            }
            const double speech = v.analyzer.activeSeconds();
            v.learnProgress = (float) juce::jlimit (0.0, 1.0, speech / kNeedSeconds);
            match::Curve c;
            if (speech >= kNeedSeconds && v.analyzer.result (c, kNeedSeconds))
            {
                v.listening.store (false, std::memory_order_release);
                for (int b = 0; b < match::kBands; ++b) v.mic[(size_t) b]->set (c[(size_t) b]);
                // How it behaves over time, and rumble below the voice (55 Hz against 200 Hz in the spectrum).
                if (const auto dyn = v.analyzer.dynamics(); dyn.valid)
                {
                    if (v.noisePeak->get() <= -120.0f) v.noise->set (dyn.noiseDb);   // no silence measured: from the speech's pauses
                    v.speech->set (dyn.speechDb);
                    v.range->set (dyn.rangeDb);
                    v.crest->set (dyn.crestDb);
                }
                v.rumble->set (juce::jmax (0.0f, (float) (match::curveAt (c, 55.0) - match::curveAt (c, 200.0)) + 3.0f));
                const double f0 = v.analyzer.pitchHz (0.5);
                v.pitch->set ((float) v.analyzer.pitchHz (0.1));
                v.learned->set (1.0f);
                // Noise heard (loud pauses or little room between them and the voice) and no denoiser yet: offer one.
                const bool noisy = v.noise->get() > -60.0f || v.speech->get() - v.noise->get() < 30.0f;
                if (noisy && ! v.denoiserAsked && ! chainFor (ch).hasBuiltin (Fx::denoiser))
                {
                    v.suggestDenoiser = true;
                    v.denoiserAsked = true;
                }
                v.learnState = VoiceFx::Learn::done;
                v.learnMessage = f0 > 0.0 ? "Learned: EQ matched to this mic (voice around " + juce::String (juce::roundToInt (f0)) + " Hz)"
                                          : juce::String ("Learned: EQ matched to this mic");
            }
            else if (v.analyzer.totalSeconds() >= kGiveUpSeconds)
            {
                v.listening.store (false, std::memory_order_release);
                v.learnState = VoiceFx::Learn::failed;
                v.learnMessage = speech < 0.5 ? "No voice heard: is the channel muted or the mic off?" : "Not enough speech heard: try again and keep talking";
            }
        }
        // Fit the EQ again when the learned spectrum or the profile changed.
        uint64_t key = 0;
        if (v.learned->isOn())
        {
            key = (uint64_t) v.profileIndex() + 1;
            for (auto* m : v.mic) key = key * 1000003ull + m->getVersion();
            key = key * 1000003ull + v.pitch->getVersion();
            for (auto* p : { v.noise, v.speech, v.range, v.crest, v.rumble, v.noisePeak }) key = key * 1000003ull + p->getVersion();
        }
        if (key == v.fittedKey) continue;
        v.fittedKey = key;
        dsp::StudioVoice::Match m;
        if (key != 0)
        {
            match::Curve from;
            for (int b = 0; b < match::kBands; ++b) from[(size_t) b] = v.mic[(size_t) b]->get();
            // The mic is matched to the reference voice (limited, 75 %), the profile's character comes on top in full.
            // With the pitch (learned since 26.11., user: "the mic has little low end, it should be boosted when it is
            // needed, not across the board"): the reference's low end follows this voice (match::voiceReference), the
            // profile's warmth is part of the target instead of on top (a mic that has the bass gets none added), lacks
            // of up to 1.5 dB are left alone, up to +6 dB below 250 Hz, nothing below the voice (0.8 x its low end).
            using SV = dsp::StudioVoice;
            const double f0 = v.pitch->get();   // the low end of the voice's pitch range
            std::vector<CorrectionProfile::Band> bands;
            if (f0 <= 0.0)
            {
                const auto character = SV::character (v.profileIndex(), sampleRate);
                bands = match::fit (from, match::speechReference(), dsp::VoiceDesign::kMaxMatch, 0.75f, sampleRate, &character);
            }
            else
            {
                auto target = match::voiceReference (f0);
                const auto warmth = SV::character (v.profileIndex(), sampleRate, SV::Part::warmth);
                for (int b = 0; b < match::kBands; ++b) target[(size_t) b] += warmth[(size_t) b];
                const auto rest = SV::character (v.profileIndex(), sampleRate, SV::Part::rest);
                match::FitLimits lim;
                lim.lowHz = juce::jmax (70.0, 0.8 * f0);
                lim.taperOct = 1.0 / 3.0;
                lim.bassBoostDb = 6.0;
                lim.bassNeedDb = 1.5;
                lim.bassBoostStrength = 1.0;   // the voice's own low end is known now: a lack of it is the mic
                bands = match::fit (from, target, dsp::VoiceDesign::kMaxMatch, 0.75f, sampleRate, &rest, lim);
            }
            for (const auto& b : bands)
                if (m.n < dsp::VoiceDesign::kMaxMatch) m.bands[(size_t) m.n++] = { b.type, b.freq, b.q, b.gainDb };
            m.learned = true;
            m.noiseDb = v.noise->get();
            m.speechDb = v.speech->get();
            m.rangeDb = v.range->get();
            m.crestDb = v.crest->get();
            m.rumbleDb = v.rumble->get();
            m.noisePeakDb = v.noisePeak->get();
        }
        v.dsp.setMatch (m);
    }
}

//==============================================================================
void Engine::updateEqMatches()
{
    for (int ch = 0; ch < kNumChannels; ++ch)
    {
        if (! isFxChannel (ch)) continue;
        for (auto& eq : fxOf (ch).eqs)
        {
            if (eq.on == nullptr) continue;
            auto* fir = eq.fir.load (std::memory_order_acquire);
            if (fir != nullptr) fir->collect();
            const bool want = eq.matchActive();
            if (! want && fir == nullptr) continue;
            const uint64_t key = want ? eq.matchKey() * 31ull + (uint64_t) sampleRate : 1;
            if (key == eq.firKey) continue;
            eq.firKey = key;
            if (! want) { fir->setFilter (nullptr); continue; }
            if (fir == nullptr)
            {
                fir = new dsp::HiResFir();
                eq.fir.store (fir, std::memory_order_release);
            }
            const auto* c0 = eq.matchCurve (0);
            const auto* c1 = eq.matchCurve (1);
            const int md = eq.matchModeIndex();   // linked (default): one design, the same on both channels
            std::function<double (double)> second;
            if (md != ParamEq::stereo) second = [c1] (double f) { return match::fineAt (*c1, f); };
            fir->setFilter (dsp::HiResFir::design ([c0] (double f) { return match::fineAt (*c0, f); }, sampleRate, second, md == ParamEq::midSide));
        }
    }
}

namespace
{
juce::String curveToText (const std::vector<float>& c)
{
    juce::String t;
    t.preallocateBytes (c.size() * 6);
    for (size_t i = 0; i < c.size(); ++i) t << (i > 0 ? " " : "") << juce::String (c[i], 2);
    return t;
}

std::vector<float> curveFromText (const juce::String& text)
{
    auto parts = juce::StringArray::fromTokens (text, " ", {});
    std::vector<float> c;
    if (parts.size() != match::kFinePoints) return c;
    c.reserve ((size_t) parts.size());
    for (auto& s : parts) c.push_back (s.getFloatValue());
    return c;
}
} // namespace

std::unique_ptr<juce::XmlElement> Engine::eqMatchToXml (int ch, int k) const
{
    if (! isFxChannel (ch) || ! juce::isPositiveAndBelow (k, kFxInstances)) return nullptr;
    const auto& m = fxOf (ch).eqs[(size_t) k].matchData;
    if (m.empty()) return nullptr;
    auto x = std::make_unique<juce::XmlElement> ("EQMATCH");
    if (m.converted) x->setAttribute ("converted", true);
    if (! m.source.empty())    { x->setAttribute ("source", curveToText (m.source));       x->setAttribute ("sourceName", m.sourceName); }
    if (! m.reference.empty()) { x->setAttribute ("reference", curveToText (m.reference)); x->setAttribute ("referenceName", m.referenceName); }
    const std::pair<const char*, const std::vector<float>*> sides[] = { { "sourceL", &m.sourceL }, { "sourceR", &m.sourceR }, { "sourceS", &m.sourceS },
                                                                        { "referenceL", &m.referenceL }, { "referenceR", &m.referenceR }, { "referenceS", &m.referenceS } };
    for (auto& [name, curve] : sides)
        if (! curve->empty()) x->setAttribute (name, curveToText (*curve));
    return x;
}

void Engine::eqMatchFromXml (int ch, int k, const juce::XmlElement* x)
{
    if (! isFxChannel (ch) || ! juce::isPositiveAndBelow (k, kFxInstances)) return;
    auto& m = fxOf (ch).eqs[(size_t) k].matchData;
    const auto version = m.version;
    m = {};
    m.version = version + 1;
    if (x == nullptr) return;
    m.source = curveFromText (x->getStringAttribute ("source"));
    m.reference = curveFromText (x->getStringAttribute ("reference"));
    m.sourceL = curveFromText (x->getStringAttribute ("sourceL"));
    m.sourceR = curveFromText (x->getStringAttribute ("sourceR"));
    m.sourceS = curveFromText (x->getStringAttribute ("sourceS"));
    m.referenceL = curveFromText (x->getStringAttribute ("referenceL"));
    m.referenceR = curveFromText (x->getStringAttribute ("referenceR"));
    m.referenceS = curveFromText (x->getStringAttribute ("referenceS"));
    m.sourceName = x->getStringAttribute ("sourceName");
    m.referenceName = x->getStringAttribute ("referenceName");
    m.converted = x->getBoolAttribute ("converted");
}

void Engine::prepareStems (ChannelFx& s)
{
    auto& st = s.stems;
    if (st.inst != nullptr) return;
    auto inst = std::make_unique<stems::Instance>();
    inst->prepare (sampleRate);
    stems::Service::get().add (*inst);
    st.inst = std::move (inst);
    st.live.store (st.inst.get(), std::memory_order_release);
}

void Engine::releaseStems (ChannelFx& s)
{
    auto& st = s.stems;
    if (st.inst == nullptr) return;
    st.live.store (nullptr, std::memory_order_release);
    stems::Service::get().remove (*st.inst);
    s.stemsLatency.store (0);
    // ~20 MB of buffers: freed once the audio thread cannot be reading them any more (timerCallback).
    stemsGraveyard.emplace_back (std::move (st.inst), callbackCount.load() + 2);
}

void Engine::prepareTranspose (ChannelFx& s)
{
    auto& t = s.transpose;
    if (t.dsp != nullptr) return;
    auto ps = std::make_unique<dsp::PitchShifter>();
    ps->prepare (sampleRate);
    t.dsp = std::move (ps);
    t.live.store (t.dsp.get(), std::memory_order_release);
}

void Engine::prepareReverb (ReverbFx& rv)
{
    if (rv.dsp != nullptr) return;
    auto r = std::make_unique<dsp::Reverb>();
    r->prepare (sampleRate);
    rv.dsp = std::move (r);
    rv.live.store (rv.dsp.get(), std::memory_order_release);
}

void Engine::prepareDenoiser (DenoiserFx& d)
{
    // Further denoisers are created when they are first used (RNNoise state is large); never on the audio thread.
    if (d.dsp != nullptr) return;
    auto dn = std::make_unique<dsp::Denoiser>();
    dn->prepare (sampleRate, blockSize);   // the block: the time its RNNoise frames have on the worker thread
    d.dsp = std::move (dn);
    d.live.store (d.dsp.get(), std::memory_order_release);
}

void Engine::ensureBuiltins()
{
    for (int ch = 0; ch < kNumChannels; ++ch)
    {
        if (! isFxChannel (ch) || ! isChannelActive (ch)) continue;
        auto& chain = chainFor (ch);
        const auto allowed = allowedFx (ch);
        // The former phase block (old session, scene, MIDI): Utility k with its phase inverted.
        for (int k = 0; k < kFxInstances; ++k)
        {
            auto& u = fxOf (ch).utilities[(size_t) k];
            if (! u.legacyPhase->isOn()) continue;
            u.legacyPhase->set (0.0f);
            u.phase->set (1.0f);
            u.on->set (1.0f);
        }
        for (int i = chain.size(); --i >= 0;)   // e.g. a gate pasted onto a bus
            if (auto* s = chain.getSlot (i); s != nullptr && ! s->isPlugin()
                && (std::find (allowed.begin(), allowed.end(), s->builtin) == allowed.end() || s->fxInstance >= maxInstances (s->builtin)))
                chain.remove (i);
        for (auto f : allowed)
            for (int k = 0; k < maxInstances (f); ++k)
                if (auto* on = fxOnParam (ch, f, k); on != nullptr && on->isOn() && ! chain.hasBuiltin (f, k))
                {
                    if (f == Fx::denoiser) prepareDenoiser (fxOf (ch).denoisers[(size_t) k]);
                    if (f == Fx::transpose) prepareTranspose (fxOf (ch));
                    if (f == Fx::reverb) prepareReverb (fxOf (ch).reverbs[(size_t) k]);
                    chain.addBuiltin (f, k, usualIndex (chain, f, allowed));
                }
        {   // denoisers / stems loaded from a session (or a chain pasted / removed)
            auto& s = fxOf (ch);
            for (int k = 0; k < kFxInstances; ++k)
                if (chain.hasBuiltin (Fx::denoiser, k)) prepareDenoiser (s.denoisers[(size_t) k]);
            if (chain.hasBuiltin (Fx::stems)) prepareStems (s);
            else                              releaseStems (s);
            if (chain.hasBuiltin (Fx::transpose)) prepareTranspose (s);
            for (int k = 0; k < kFxInstances; ++k)
                if (chain.hasBuiltin (Fx::reverb, k)) prepareReverb (s.reverbs[(size_t) k]);
        }
    }
    for (int i = 0; i < kMaxInputs; ++i)   // a removed slot keeps no stems state
        if (! isInputActive (i)) releaseStems (inputs[(size_t) i]);
    for (int b = 0; b < kMaxBuses; ++b)
        if (! isBusActive (b)) releaseStems (buses[(size_t) b]);
    for (int t = recorder.getNumTracks(); t < kMaxRecTracks; ++t)
        releaseStems (recTracks[(size_t) t]);
}

//==============================================================================
void Engine::setInputSource (int strip, const IoTarget& t)
{
    inputs[(size_t) strip].source = t;
    if (t.kind == IoTarget::Kind::Soundboard) soundboard.target->set (1.0f);   // the soundboard now plays on this input
    if (t.typeName == kAsioTypeName) asioRetryFailed();
    rebuildGraph();
}

void Engine::setBusOutput (int bus, const IoTarget& t)
{
    buses[(size_t) bus].output = t;
    if (t.typeName == kAsioTypeName) asioRetryFailed();
    rebuildGraph();
}

void Engine::updateMidiSources()
{
    for (auto& s : inputs)
    {
        const bool wants = s.active->isOn() && s.source.kind == IoTarget::Kind::Midi;
        const auto device = wants ? s.source.deviceName : juce::String();
        s.midiQueue.channel.store (wants ? juce::jlimit (0, 16, s.source.channel) : 0, std::memory_order_relaxed);
        if (device == s.midiDevice) continue;
        if (s.midiDevice.isNotEmpty()) midiHub->removeListener (s.midiDevice, &s.midiQueue);
        s.midiDevice = device;
        if (device.isNotEmpty()) midiHub->addListener (device, &s.midiQueue);
    }
}

juce::StringArray Engine::midiInputNames()
{
    juce::StringArray names;
    for (auto& info : juce::MidiInput::getAvailableDevices()) names.addIfNotAlreadyThere (info.name);
    return names;
}

bool Engine::isInstrumentChannel (int i) const noexcept
{
    if (! juce::isPositiveAndBelow (i, kMaxInputs)) return false;
    const auto& s = inputs[(size_t) i];
    return s.source.kind == IoTarget::Kind::Midi || s.plugins.hasInstrument();
}

void Engine::feedMidi (InputStrip& s, int n, bool play) noexcept
{
    // The notes of the last block period are spread over this block by their arrival time: every note is
    // exactly one block late, the timing between notes stays (a drum roll does not clump at block starts).
    const double now = juce::Time::getMillisecondCounterHiRes();
    const double from = s.midiLastMs > 0.0 && now - s.midiLastMs < 250.0 ? s.midiLastMs : now - 1000.0 * n / juce::jmax (1.0, sampleRate);
    const double span = juce::jmax (1.0e-3, now - from);
    s.midiLastMs = now;
    s.midiQueue.drain ([&] (const midi::NoteQueue::Event& e)
    {
        if (! play) return;
        const int offset = juce::jlimit (0, n - 1, (int) ((e.ms - from) / span * n));
        s.plugins.addMidi (e.data, e.size, offset);
    });
}

void Engine::rebuildGraph()
{
    updateMidiSources();
    if (masterDevice == nullptr)
        return;

    auto g = std::make_unique<Graph>();
    juce::StringArray errors;
    std::vector<IoTarget> wantedIn, wantedOut;   // streams that are not open yet
    auto openError = [this, &errors] (const IoTarget& t, bool input)
    {
        if (auto it = openErrors.find ((input ? "in " : "out ") + t.typeName + "|" + t.deviceName); it != openErrors.end())
            errors.add (t.describe() + ": " + it->second);
    };

    // A secondary ASIO driver gets one stream per direction carrying every routed channel of it,
    // so all channels of that interface stay sample-aligned to each other.
    std::map<juce::String, std::vector<int>> asioIns, asioOuts;
    auto isSecondaryAsio = [this] (const IoTarget& t)
    {
        return t.kind == IoTarget::Kind::Device && t.typeName == kAsioTypeName && ! isMasterAsio (t);
    };
    auto addChannels = [] (std::vector<int>& v, const IoTarget& t)
    {
        v.push_back (t.channel);
        if (! t.mono) v.push_back (t.channel + 1);
    };
    for (int i = 0; i < kMaxInputs; ++i)
        if (const auto& s = inputs[(size_t) i]; (s.active->isOn() || i == measureIn) && isSecondaryAsio (s.source)) addChannels (asioIns[s.source.deviceName], s.source);
    for (int b = 0; b < kMaxBuses; ++b)
        if (const auto& bus = buses[(size_t) b]; (bus.active->isOn() || b == measureBus) && isSecondaryAsio (bus.output)) addChannels (asioOuts[bus.output.deviceName], bus.output);
    auto channelsFor = [&] (const IoTarget& t, std::map<juce::String, std::vector<int>>& m)
    {
        return isSecondaryAsio (t) ? m[t.deviceName] : std::vector<int>();
    };

    auto findIn = [&] (const IoTarget& t) -> AsyncInput*
    {
        if (holdDevice && holdDevice (t)) return nullptr;   // released for a moment (driver restart)
        const auto chans = channelsFor (t, asioIns);
        for (auto& s : g->ins) if (s->target.sameStream (t) && s->carries (chans)) return s.get();
        if (current != nullptr)
            for (auto& s : current->ins)
                if (s->target.sameStream (t) && s->carries (chans) && ! s->failed.load()) { g->ins.push_back (s); return s.get(); }
        juce::String err;
        if (isSecondaryAsio (t))
        {
            if (auto s = openAsyncInput (t, types, sampleRate, blockSize, err, chans)) { s->start(); g->ins.push_back (s); return s.get(); }
            errors.add (t.describe() + ": " + err);
            return nullptr;
        }
        // Windows streams open in the background: the graph is built again when this one is ready.
        wantedIn.push_back (t);
        std::shared_ptr<AsyncInput> s;
        const juce::String key = "in " + t.typeName + "|" + t.deviceName;
        if (! opener->takeInput (t, sampleRate, blockSize, s, err)) requestOpen (t, true);
        else if (s != nullptr) { openErrors.erase (key); s->start(); g->ins.push_back (s); return s.get(); }
        else openErrors[key] = err;
        openError (t, true);
        return nullptr;
    };

    auto findOut = [&] (const IoTarget& t) -> AsyncOutput*
    {
        if (holdDevice && holdDevice (t)) return nullptr;
        const auto chans = channelsFor (t, asioOuts);
        for (auto& s : g->outs) if (s->target.sameStream (t) && s->carries (chans)) return s.get();
        if (current != nullptr)
            for (auto& s : current->outs)
                if (s->target.sameStream (t) && s->carries (chans) && ! s->failed.load()) { g->outs.push_back (s); return s.get(); }
        juce::String err;
        if (isSecondaryAsio (t))
        {
            if (auto s = openAsyncOutput (t, types, sampleRate, blockSize, err, chans)) { s->start(); g->outs.push_back (s); return s.get(); }
            errors.add (t.describe() + ": " + err);
            return nullptr;
        }
        wantedOut.push_back (t);
        std::shared_ptr<AsyncOutput> s;
        const juce::String key = "out " + t.typeName + "|" + t.deviceName;
        if (! opener->takeOutput (t, sampleRate, blockSize, s, err)) requestOpen (t, false);
        else if (s != nullptr) { openErrors.erase (key); s->start(); g->outs.push_back (s); return s.get(); }
        else openErrors[key] = err;
        openError (t, false);
        return nullptr;
    };

    anyMissing = false;
    for (int i = 0; i < kMaxInputs; ++i)
    {
        const auto& t = inputs[(size_t) i].source;
        auto& m = g->in[(size_t) i];
        m.ch = t.channel; m.chR = t.channel + 1; m.mono = t.mono; m.kind = t.kind;
        if (! inputs[(size_t) i].active->isOn() && i != measureIn)
            m.kind = IoTarget::Kind::None; // removed channel: never opens its device (unless borrowed for a measurement)
        else if (isMasterAsio (t))
            m.kind = IoTarget::Kind::Master; // the master's own driver: use its channels directly
        else if (t.kind == IoTarget::Kind::Device || t.kind == IoTarget::Kind::Loopback || t.kind == IoTarget::Kind::App || t.kind == IoTarget::Kind::Network)
        {
            m.stream = true;
            m.s = findIn (t);
            if (m.s == nullptr) { m.kind = IoTarget::Kind::None; anyMissing = true; }
            else if (! m.s->deviceChannels.empty())
            {
                m.ch = m.s->localChannel (t.channel);
                m.chR = t.mono ? m.ch : m.s->localChannel (t.channel + 1);
                if (m.ch < 0) m.kind = IoTarget::Kind::None;
                else if (m.chR < 0) m.chR = m.ch;
            }
        }
        else if (t.kind == IoTarget::Kind::Virtual)
        {
            m.kind = IoTarget::Kind::None; // virtual driver: not installed yet
            m.stream = true;               // counts as a device that is not connected
        }
    }

    for (int b = 0; b < kMaxBuses; ++b)
    {
        const auto& t = buses[(size_t) b].output;
        auto& m = g->out[(size_t) b];
        m.ch = t.channel; m.chR = t.channel + 1; m.mono = t.mono; m.kind = t.kind;
        if (! buses[(size_t) b].active->isOn() && b != measureBus)
            m.kind = IoTarget::Kind::None;
        else if (isMasterAsio (t))
            m.kind = IoTarget::Kind::Master;
        else if (t.kind == IoTarget::Kind::Device || t.kind == IoTarget::Kind::Network)
        {
            m.stream = true;
            m.s = findOut (t);
            if (m.s == nullptr) { m.kind = IoTarget::Kind::None; anyMissing = true; }
            else if (! m.s->deviceChannels.empty())
            {
                m.ch = m.s->localChannel (t.channel);
                m.chR = m.s->localChannel (t.channel + 1);
                if (m.ch < 0) m.kind = IoTarget::Kind::None;
            }
        }
        else if (t.kind == IoTarget::Kind::Virtual || t.kind == IoTarget::Kind::Loopback)
        {
            m.kind = IoTarget::Kind::None;
            m.stream = t.kind == IoTarget::Kind::Virtual;   // virtual driver not installed: not connected
        }
    }

    publishGraph (std::move (g));
    opener->discardFinishedExcept (wantedIn, wantedOut, sampleRate, blockSize);
    lastError = errors.joinIntoString ("\n");
    sendChangeMessage();
}

void Engine::requestOpen (const IoTarget& t, bool input)
{
    if (t.kind == IoTarget::Kind::Device)
    {
        const juce::String key = (input ? "in " : "out ") + t.typeName + "|" + t.deviceName;
        auto* type = findType (t.typeName);
        if (type == nullptr) { openErrors[key] = "Unknown driver type " + t.typeName; return; }
        // A Virtual Audio Cable side hidden in Windows is not in the device lists, but opens over Kernel Streaming.
        const bool directCable = isVacDirectEnabled() && vac::isCableEndpoint (t.deviceName);
        if (! directCable && ! type->getDeviceNames (input).contains (t.deviceName))
        {
            type->scanForDevices();   // plugged in after the last scan? (only reads the names, no device is opened)
            if (! type->getDeviceNames (input).contains (t.deviceName)) { openErrors[key] = "Cannot find device " + t.deviceName; return; }
        }
    }
    opener->request (t, input, sampleRate, blockSize);
}

void Engine::publishGraph (std::unique_ptr<Graph> g)
{
    live.store (g.get(), std::memory_order_release);
    if (current != nullptr)
    {
        // Streams that are no longer referenced stop when the old graph dies.
        graveyard.emplace_back (std::move (current), callbackCount.load() + 2);
    }
    current = std::move (g);
    if (! running) graveyard.clear();
}

//==============================================================================
void Engine::setCorrection (int selectIndex, CorrectionProfile profile, int k)
{
    if (auto* c = correctionFor (selectIndex, k)) c->setProfile (std::move (profile), sampleRate, callbackCount.load());
}

void Engine::setHeadphone (int ch, int k, const juce::String& from, const juce::String& to)
{
    if (! isFxChannel (ch) || ! juce::isPositiveAndBelow (k, kFxInstances)) return;
    auto& h = fxOf (ch).headphones[(size_t) k];
    auto& lib = hp::Library::get();
    h.from = from;
    h.to = to == "target:neutral" ? juce::String() : to;
    h.full = {};
    h.rmsBeforeDb = h.rmsAfterDb = 0.0;
    const auto* a = lib.find (from);
    const auto* b = h.to.isEmpty() ? lib.find ("target:neutral") : lib.find (h.to);
    if (a != nullptr && b != nullptr && a != b)
    {
        auto d = hp::design (a->db, b->db, {}, sampleRate);
        h.full = std::move (d.profile);
        h.full.name = a->name + " -> " + b->name;
        h.rmsBeforeDb = d.rmsBeforeDb;
        h.rmsAfterDb = d.rmsAfterDb;
    }
    h.applied = h.settings();   // built at once here, so it plays within this call
    h.dsp.setProfile (h.output(), sampleRate, callbackCount.load());
    ++h.version;
}

double HeadphoneFx::makeupDb() const
{
    if (full.isEmpty()) return 0.0;
    return juce::jmax (0.0, -hp::loudnessDb (hp::scaled (full, amount->get() / 100.0f)));
}

CorrectionProfile HeadphoneFx::output() const
{
    auto p = hp::scaled (full, amount->get() / 100.0f);
    if (p.bands.empty()) return p;   // nothing chosen: no correction, also no gain (the block does nothing)
    p.preampDb += (float) ((autoGain->isOn() ? makeupDb() : 0.0) + gain->get());
    return p;
}

void Engine::updateHeadphones()
{
    const auto now = callbackCount.load();
    for (int ch = 0; ch < kNumChannels; ++ch)
        if (isFxChannel (ch))
        for (auto& h : fxOf (ch).headphones)
    {
        // AMOUNT scales the fitted profile, GAIN / AUTO set its level.
        if (const auto s = h.settings(); s != h.applied)
        {
            h.applied = s;
            h.dsp.setProfile (h.output(), sampleRate, now);
        }
        h.dsp.update (sampleRate, now, running);
    }
}

std::unique_ptr<juce::XmlElement> Engine::headphoneToXml (int ch, int k) const
{
    if (! isFxChannel (ch) || ! juce::isPositiveAndBelow (k, kFxInstances)) return nullptr;
    const auto& h = fxOf (ch).headphones[(size_t) k];
    if (h.from.isEmpty() && h.full.isEmpty()) return nullptr;
    auto x = std::make_unique<juce::XmlElement> ("HPCORR");
    x->setAttribute ("from", h.from);
    if (h.to.isNotEmpty()) x->setAttribute ("to", h.to);
    x->setAttribute ("rmsBefore", h.rmsBeforeDb);
    x->setAttribute ("rmsAfter", h.rmsAfterDb);
    if (! h.full.isEmpty()) x->addChildElement (h.full.toXml().release());
    return x;
}

void Engine::headphoneFromXml (int ch, int k, const juce::XmlElement* x)
{
    if (! isFxChannel (ch) || ! juce::isPositiveAndBelow (k, kFxInstances)) return;
    if (x == nullptr) { setHeadphone (ch, k, {}, {}); return; }
    auto& h = fxOf (ch).headphones[(size_t) k];
    auto* c = x->getChildByName ("CORRECTION");
    if (c == nullptr)   // no fitted profile stored: fit it again
    {
        setHeadphone (ch, k, x->getStringAttribute ("from"), x->getStringAttribute ("to"));
        return;
    }
    h.from = x->getStringAttribute ("from");
    h.to = x->getStringAttribute ("to");
    h.full = CorrectionProfile::fromXml (c);
    h.rmsBeforeDb = x->getDoubleAttribute ("rmsBefore");
    h.rmsAfterDb = x->getDoubleAttribute ("rmsAfter");
    h.applied = h.settings();
    h.dsp.setProfile (h.output(), sampleRate, callbackCount.load());
    ++h.version;
}

//==============================================================================
void Engine::startMeasurement (std::unique_ptr<MeasureRun> run)
{
    finishMeasurement();
    run->length = (int) juce::jmin (run->stimulus.size(), run->capture.size());
    measureOwned = std::move (run);
    measureLive.store (measureOwned.get(), std::memory_order_release);
}

void Engine::stopMeasurement()
{
    if (measureOwned != nullptr) measureOwned->stop.store (true);
}

std::vector<float> Engine::finishMeasurement()
{
    std::vector<float> rec;
    if (measureOwned == nullptr) return rec;
    measureLive.store (nullptr, std::memory_order_release);
    // A finished run is no longer touched by the audio thread (it only reads pos / length).
    if (measureOwned->finished() && ! measureOwned->stop.load())
        rec = std::move (measureOwned->capture);
    measureGraveyard.emplace_back (std::move (measureOwned), callbackCount.load() + 2);
    if (! running) measureGraveyard.clear();
    return rec;
}

int Engine::borrowMeasureInput()
{
    if (measureIn >= 0) return measureIn;
    for (int i = kMaxInputs - 1; i >= 0; --i)   // from the top: addInput takes the lowest free slot
        if (! inputs[(size_t) i].active->isOn())
        {
            measureIn = i;
            inputs[(size_t) i].source = {};
            return i;
        }
    return -1;
}

int Engine::borrowMeasureBus()
{
    if (measureBus >= 0) return measureBus;
    for (int b = kMaxBuses - 1; b >= 0; --b)
        if (! buses[(size_t) b].active->isOn())
        {
            measureBus = b;
            buses[(size_t) b].output = {};
            return b;
        }
    return -1;
}

void Engine::releaseMeasureInput()
{
    if (measureIn < 0) return;
    const int i = std::exchange (measureIn, -1);
    if (! inputs[(size_t) i].active->isOn()) inputs[(size_t) i].source = {};
    rebuildGraph();
}

void Engine::releaseMeasureBus()
{
    if (measureBus < 0) return;
    const int b = std::exchange (measureBus, -1);
    if (! buses[(size_t) b].active->isOn()) buses[(size_t) b].output = {};
    rebuildGraph();
}

void Engine::renderMeasurement (Bus& b, MeasureRun& run, int start, int count, int n) noexcept
{
    float* l = b.l.data();
    float* r = b.r.data();
    std::memset (l, 0, (size_t) n * sizeof (float));
    std::memset (r, 0, (size_t) n * sizeof (float));
    const float* src = run.stimulus.data() + start;
    if (run.outChannels & 1) std::memcpy (l, src, (size_t) count * sizeof (float));
    if (run.outChannels & 2) std::memcpy (r, src, (size_t) count * sizeof (float));
    if (run.stop.load (std::memory_order_relaxed))   // stopped: fade out within this chunk
    {
        dsp::applyRamp (l, count, 1.0f, 0.0f);
        dsp::applyRamp (r, count, 1.0f, 0.0f);
    }
    if (run.busEq || run.busCorrection)   // check a correction: the bus's Correction (and EQ) stay in
        b.correction.process (l, r, n, sampleRate);
    if (run.busEq)
        b.eq.process (l, r, n, sampleRate);
    b.lastGain = 0.0f;   // afterwards the bus fades back in
    b.meter.muted.store (false, std::memory_order_relaxed);
    b.meter.push (dsp::peak (l, n), dsp::peak (r, n));
}

int Engine::getSelectedBus() const noexcept
{
    for (int b = 0; b < kMaxBuses; ++b)
        if (buses[(size_t) b].sel->isOn() && buses[(size_t) b].active->isOn()) return b;
    return -1;
}

int Engine::getMonitorBus() const noexcept
{
    const int sel = getSelectedBus();
    if (sel < 0 || ! monOn->isOn()) return -1;
    const int mon = juce::jlimit (0, kMaxHwBuses - 1, juce::roundToInt (monBus->get()));
    return mon == sel || ! buses[(size_t) mon].active->isOn() ? -1 : mon;
}

Param* Engine::faderTarget (Param* p) const noexcept
{
    const int sel = getSelectedBus();
    if (sel < 0) return p;
    for (auto& s : inputs)
        if (s.gain == p) return s.send[(size_t) sel];
    return p;
}

void Engine::enforceExclusiveSelect()
{
    // Only one bus can be selected: the most recently switched on one wins.
    int newest = -1, count = 0;
    for (int b = 0; b < kMaxBuses; ++b)
        if (buses[(size_t) b].sel->isOn()) { ++count; if (b != selOwner || newest < 0) newest = b; }
    if (count > 1)
    {
        // Switched by MIDI: the buttons turned off here are part of that MIDI action (no undo step).
        const bool external = buses[(size_t) newest].sel->isExternalChange();
        for (int b = 0; b < kMaxBuses; ++b)
            if (b != newest) buses[(size_t) b].sel->set (0.0f, external);
    }
    selOwner = count > 0 ? newest : -1;
}

void Engine::timerCallback()
{
    enforceExclusiveSelect();
    ensureBuiltins();
    for (auto& s : inputs) s.transpose.tick (callbackCount.load(), running, sampleRate);
    for (auto& b : buses)  b.transpose.tick (callbackCount.load(), running, sampleRate);
    for (auto& t : recTracks) t.transpose.tick (callbackCount.load(), running, sampleRate);
    updateDropoutLogs();
    updateGlitchGuard();
    soundboard.tick();
    for (auto& s : inputs)   // instrument channels: is their MIDI keyboard there? (processChunk skips them if not)
        s.midiOnline.store (s.midiDevice.isEmpty() || midiHub->isOpen (s.midiDevice), std::memory_order_relaxed);
    calibrateCycles();
    if (audioThreadNews.exchange (false, std::memory_order_acquire))
        logLine (juce::String ("audio thread: ") + (audioThreadRaised.load() ? "MMCSS Pro Audio, critical" : "could not join MMCSS Pro Audio")
                 + " (priority before " + juce::String (audioThreadWas.load())
                 + (audioThreadRaised.load() ? juce::String() : ", error " + juce::String ((juce::int64) audioThreadError.load()))
                 + ", thread " + juce::String ((juce::int64) raisedThread) + ")");
    updateTraceLog();
    updateOverloadLog();
    updateSyncDelays();

    const auto now = callbackCount.load();
    for (int ch = 0; ch < kNumChannels; ++ch)
        if (isFxChannel (ch))
            for (int k = 0; k < kFxInstances; ++k) fxOf (ch).correctionAt (k).update (sampleRate, now, running);
    updateHeadphones();
    updateVoices();
    updateEqMatches();
    updateSidechains();
    measureGraveyard.erase (std::remove_if (measureGraveyard.begin(), measureGraveyard.end(),
                                            [&] (const auto& r) { return now >= r.second || ! running; }),
                            measureGraveyard.end());
    stemsGraveyard.erase (std::remove_if (stemsGraveyard.begin(), stemsGraveyard.end(),
                                          [&] (const auto& r) { return now >= r.second || ! running; }),
                          stemsGraveyard.end());
    for (auto it = graveyard.begin(); it != graveyard.end();)
    {
        if (now >= it->second || ! running)
        {
            // Streams that did not survive into the current graph: closed in the background. Secondary ASIO
            // streams stop here (the driver stays on the message thread, it closes with its last stream).
            auto retire = [this] (auto& s)
            {
                if (s.use_count() != 1) return;
                if (s->target.typeName == kAsioTypeName) s->stop();
                else                                     opener->dispose (std::move (s));
            };
            for (auto& s : it->first->ins)  retire (s);
            for (auto& s : it->first->outs) retire (s);
            it = graveyard.erase (it);
        }
        else ++it;
    }

    if (current != nullptr)
    {
        for (auto& s : current->ins)  s->poll();
        for (auto& s : current->outs) s->poll();
    }
    if (opener->hasFinished()) rebuildGraph();   // a stream opened in the background is ready

    // Master: a device that stops calling back (unplugged) is noticed after ~2 s.
    const auto calls = callbackCount.load();
    if (masterDevice != nullptr && running && calls == masterSeenCallbacks) ++masterQuietTicks;
    else masterQuietTicks = 0;
    masterSeenCallbacks = calls;

    // Driver error of the master: restart it after a short pause (longer when it keeps failing).
    if (masterErrorPending.exchange (false) && autoReconnect && master.deviceName.isNotEmpty() && masterRestartIn < 0)
    {
        const bool recent = juce::Time::getMillisecondCounterHiRes() - lastMasterRestartMs < 60000.0;
        masterRestartIn = recent ? juce::jmin (600, 5 << juce::jmin (masterRestartStreak, 7)) : 5;
    }
    if (masterRestartIn >= 0 && --masterRestartIn < 0)
    {
        if (autoReconnect) restartMaster ("driver error \"" + lastError + "\"");
        return;
    }

    // Reconnect every ~3 s: failed streams, devices that could not be opened, a missing / stalled master.
    if (! autoReconnect || ++recoverTicks < 30) return;
    recoverTicks = 0;
    const bool masterGone = (masterDevice == nullptr || masterQuietTicks >= 20) && master.deviceName.isNotEmpty();
    if (masterGone)
    {
        // Only the device the user chose: never fall back to another one behind their back. A stalled master
        // that is still listed is restarted like after an error (with the same growing pauses).
        if (auto* type = findType (master.typeName))
        {
            type->scanForDevices();
            const bool listed = type->getDeviceNames (false).contains (master.deviceName);
            const bool waitMore = masterDevice != nullptr && masterRestartStreak > 0
                               && juce::Time::getMillisecondCounterHiRes() - lastMasterRestartMs
                                      < 500.0 * (double) (1 << juce::jmin (masterRestartStreak, 7));
            if (listed && ! waitMore)
            {
                if (masterDevice != nullptr) restartMaster ("no audio callbacks for 2 s");
                else                         setMasterConfig (master);
            }
        }
        return;
    }
    bool anyFailed = anyMissing;
    if (current != nullptr)
    {
        for (auto& s : current->ins)  anyFailed |= s->failed.load();
        for (auto& s : current->outs) anyFailed |= s->failed.load();
    }
    if (anyFailed) rebuildGraph();   // tries again in the background; looks for a missing device itself
}

//==============================================================================
void Engine::audioDeviceAboutToStart (juce::AudioIODevice* d)
{
    sampleRate = d->getCurrentSampleRate();
    blockSize = juce::jmin (kMaxBlock, d->getCurrentBufferSizeSamples());
    // The first second after a start (cold caches, the driver settling) is not counted as overloads: the first
    // block alone often took 30-40x its time (hydra.log).
    settleBlocks = (int) (sampleRate / juce::jmax (1, d->getCurrentBufferSizeSamples()));
    masterStarts.fetch_add (1);   // the glitch guard starts over

    auto prepareFx = [this] (ChannelFx& s)
    {
        for (int k = 0; k < kFxInstances; ++k)
        {
            s.eqs[(size_t) k].prepare();
            s.gates[(size_t) k].dsp.prepare (sampleRate);
            s.comps[(size_t) k].dsp.prepare (sampleRate);
            s.limiters[(size_t) k].dsp.prepare (sampleRate);
            auto& d = s.denoisers[(size_t) k];
            if (d.dsp != nullptr) d.dsp->prepare (sampleRate, blockSize);
            d.wasOn = false;
            s.utilities[(size_t) k].dsp.prepare (sampleRate);
            s.voices[(size_t) k].dsp.prepare (sampleRate);
            s.saturations[(size_t) k].dsp.prepare (sampleRate);
            s.deessers[(size_t) k].dsp.prepare (sampleRate);
            s.deessers[(size_t) k].wasOn = false;
            if (auto& rv = s.reverbs[(size_t) k].dsp; rv != nullptr && rv->getSampleRate() != sampleRate) rv->prepare (sampleRate);
            else if (rv != nullptr) rv->restart();
        }
        for (auto& sc : s.sidechains) sc.dsp.prepare (sampleRate);
        if (s.transpose.dsp != nullptr) s.transpose.dsp->prepare (sampleRate);
        s.transpose.wasOn = false;
        if (s.stems.inst != nullptr) s.stems.inst->prepare (sampleRate);
        s.stems.wasOn = false;
        for (int k = 0; k < kFxInstances; ++k)
        {
            s.correctionAt (k).reset();
            s.headphones[(size_t) k].dsp.reset();
        }
    };
    for (auto& s : inputs)
    {
        prepareFx (s);
        s.delay.prepare (sampleRate);
        s.lastTrim = 1; s.lastL = s.lastR = 0;
        s.lastRoute.fill (0.0f);
    }
    lastPlayRoute.fill (0.0f);
    recorder.setSampleRate (sampleRate);
    soundboard.setSampleRate (sampleRate);
    soundboard.lastRoute.fill (0.0f);
    for (auto& b : buses)
    {
        prepareFx (b);
        b.delay.prepare (sampleRate);
        b.lastGain = 0;
    }
    for (auto& t : recTracks)
    {
        prepareFx (t);
        t.lastTrim = 1; t.lastL = t.lastR = 0;
    }
    prepareChains();
}

bool Engine::onAudioThread() const noexcept { return GetCurrentThreadId() == raisedThread; }

void Engine::finishTrace (uint64_t work, uint64_t wall, int n, unsigned cpu0, unsigned cpu1, const void* graph) noexcept
{
    auto& b = trCur;
    b.work = work; b.wall = wall; b.n = n; b.cpu0 = cpu0; b.cpu1 = cpu1; b.graph = graph;
    // Seqlock: odd while writing; the message thread copies the window and retries if it changed meanwhile.
    const uint32_t s = trSeq.load (std::memory_order_relaxed);
    trSeq.store (s + 1, std::memory_order_relaxed);
    std::atomic_thread_fence (std::memory_order_release);
    if (trReset.exchange (false, std::memory_order_acquire)) trWin = {};
    auto& w = trWin;
    for (int k = 0; k < kTrSlots; ++k) w.sumSlot[k] += b.slot[k];
    for (int k = 0; k < DspTimes::numStages; ++k) w.sumStage[k] += b.stage[k];
    w.sumWork += work;
    ++w.blocks;
    // Compared per sample (blocks of the driver can differ in length).
    if (work * (uint64_t) juce::jmax (1, w.worstWork.n) >= w.worstWork.work * (uint64_t) n) w.worstWork = b;
    if (wall * (uint64_t) juce::jmax (1, w.worstWall.n) >= w.worstWall.wall * (uint64_t) n) w.worstWall = b;
    std::atomic_thread_fence (std::memory_order_release);
    trSeq.store (s + 2, std::memory_order_release);
    b = {};
}

void Engine::updateTraceLog()
{
    // One line per 10 s, only for a real peak: Hydra computed >= 20 % of a block, or the block took >= 60 % by the
    // clock. Says which channel, which kind of effect and which stream took the time (user 18.11.: "why 40 %?").
    const double now = juce::Time::getMillisecondCounterHiRes();
    if (now < trNextLog) return;
    const double cpt = cyclesPerTick.load (std::memory_order_relaxed);
    if (cpt <= 0.0 || sampleRate <= 0.0) return;
    TraceWindow w;
    const uint32_t s0 = trSeq.load (std::memory_order_acquire);
    if ((s0 & 1) != 0) return;
    std::memcpy ((void*) &w, (const void*) &trWin, sizeof (TraceWindow));
    std::atomic_thread_fence (std::memory_order_acquire);
    if (trSeq.load (std::memory_order_relaxed) != s0) return;   // written meanwhile: next tick
    trReset.store (true, std::memory_order_release);
    trNextLog = now + 10000.0;
    if (w.blocks == 0 || w.worstWork.n <= 0) return;

    const double cyclesPerSec = cpt / ticksToSeconds;
    auto ms = [&] (uint64_t c) { return 1000.0 * (double) c / cyclesPerSec; };
    auto pct = [&] (uint64_t c, int n) { return 100.0 * ms (c) / (1000.0 * juce::jmax (1, n) / sampleRate); };
    const auto& ww = w.worstWork;
    const auto& wc = w.worstWall;
    const double workPct = pct (ww.work, ww.n), wallPct = pct (wc.wall, wc.n);
    if (workPct < 20.0 && wallPct < 60.0) return;

    auto f2 = [] (double v) { return juce::String (v, 2); };
    auto slotName = [this] (int k) -> juce::String
    {
        if (k < kMaxInputs) return channelCode (k) + " " + inputs[(size_t) k].name;
        if (k < kTrRec) return busLabel (k - kMaxInputs) + " " + buses[(size_t) (k - kMaxInputs)].name;
        return k == kTrRec ? "recorder" : k == kTrPull ? "streams in" : "streams out";
    };
    auto streamName = [this] (const TraceBlock& b, bool in) -> juce::String
    {
        const int idx = in ? b.pullMax : b.pushMax;
        if (current == nullptr || b.graph != current.get() || idx < 0) return {};
        if (in)  return juce::isPositiveAndBelow (idx, (int) current->ins.size())  ? current->ins[(size_t) idx]->target.describe() : juce::String();
        return juce::isPositiveAndBelow (idx, (int) current->outs.size()) ? current->outs[(size_t) idx]->target.describe() : juce::String();
    };
    static const char* stageNames[] = { "denoiser", "eq", "gate", "comp", "plugins", "limiter", "utility", "transpose",
                                        "stems", "correction", "studio voice", "saturation", "reverb", "de-esser", "other" };
    static_assert (std::size (stageNames) == DspTimes::numStages);

    // The slowest block by Hydra's work, its biggest parts.
    std::vector<std::pair<uint64_t, int>> parts;
    for (int k = 0; k < kTrSlots; ++k) if (ww.slot[k] > 0) parts.push_back ({ ww.slot[k], k });
    std::sort (parts.rbegin(), parts.rend());
    juce::StringArray top;
    for (size_t i = 0; i < parts.size() && i < 4; ++i)
    {
        const int k = parts[i].second;
        if (ms (parts[i].first) < 0.01) break;
        auto t = slotName (k) + " " + f2 (ms (parts[i].first)) + " ms";
        if (k == kTrPull || k == kTrPush)
            if (const auto nm = streamName (ww, k == kTrPull); nm.isNotEmpty())
                t << " (most: " << nm << " " << f2 (ms (k == kTrPull ? ww.pullMaxCyc : ww.pushMaxCyc)) << " ms)";
        top.add (t);
    }
    std::vector<std::pair<uint64_t, int>> stages;
    for (int k = 0; k < DspTimes::numStages; ++k) if (ww.stage[k] > 0) stages.push_back ({ ww.stage[k], k });
    std::sort (stages.rbegin(), stages.rend());
    juce::StringArray fx;
    for (size_t i = 0; i < stages.size() && i < 4; ++i)
        if (ms (stages[i].first) >= 0.01) fx.add (juce::String (stageNames[stages[i].second]) + " " + f2 (ms (stages[i].first)));

    // The usual block: average per block over the window (what the channels cost apart from the peak).
    std::vector<std::pair<uint64_t, int>> avg;
    for (int k = 0; k < kTrSlots; ++k) if (w.sumSlot[k] > 0) avg.push_back ({ w.sumSlot[k], k });
    std::sort (avg.rbegin(), avg.rend());
    juce::StringArray usual;
    for (size_t i = 0; i < avg.size() && i < 3; ++i)
        usual.add (slotName (avg[i].second) + " " + juce::String (ms (avg[i].first / w.blocks), 3));

    juce::String line;
    line << "dsp peak (10 s): slowest block Hydra computed " << juce::roundToInt (workPct) << " % of " << ww.n << " samples ("
         << f2 (ms (ww.work)) << " ms, by the clock " << juce::roundToInt (pct (ww.wall, ww.n)) << " %): " << top.joinIntoString (", ");
    if (! fx.isEmpty()) line << " | effects: " << fx.joinIntoString (", ") << " ms";
    line << " | usual block " << f2 (pct (w.sumWork / w.blocks, ww.n)) << " %: " << usual.joinIntoString (", ") << " ms";
    if (wallPct >= 60.0)
        line << " | slowest by the clock " << juce::roundToInt (wallPct) << " %, Hydra computing " << juce::roundToInt (pct (wc.work, wc.n))
             << " % of it: held up " << f2 (juce::jmax (0.0, ms (wc.wall) - ms (wc.work))) << " ms"
             << (wc.cpu0 != wc.cpu1 ? ", moved from CPU " + juce::String (wc.cpu0) + " to " + juce::String (wc.cpu1) : ", CPU " + juce::String (wc.cpu0));
    logLine (line);
}

void Engine::raiseAudioThread() noexcept
{
    // Once per driver thread (the first callback, which does not count as an overload anyway): system calls,
    // no allocation. The registration ends with the thread; a new device / restart brings a new one.
    const HANDLE self = GetCurrentThread();
    audioThreadWas.store (GetThreadPriority (self), std::memory_order_relaxed);
    DWORD task = 0;
    const HANDLE mmcss = AvSetMmThreadCharacteristicsW (L"Pro Audio", &task);
    const bool ok = mmcss != nullptr && AvSetMmThreadPriority (mmcss, AVRT_PRIORITY_CRITICAL);
    audioThreadError.store (ok ? 0 : GetLastError(), std::memory_order_relaxed);
    audioThreadRaised.store (ok, std::memory_order_relaxed);
    audioThreadNews.store (true, std::memory_order_release);
}

void Engine::audioDeviceStopped() { recorder.setSampleRate (0.0); }

void Engine::audioDeviceError (const juce::String& e)
{
    // May come from the driver's thread: only noted here, the timer restarts the master on the message thread.
    masterErrorPending.store (true);
    juce::MessageManager::callAsync ([this, e] { lastError = e; sendChangeMessage(); });
}

void Engine::restartMaster (const juce::String& reason)
{
    const double now = juce::Time::getMillisecondCounterHiRes();
    masterRestartStreak = now - lastMasterRestartMs < 60000.0 ? masterRestartStreak + 1 : 1;
    lastMasterRestartMs = now;
    logLine ("master " + master.deviceName + ": " + reason + " - restarting (attempt " + juce::String (masterRestartStreak) + ")");
    const auto err = setMasterConfig (master);
    masterErrorPending.store (false);   // errors while closing the old device belong to this restart
    if (err.isNotEmpty()) logLine ("master restart failed: " + err);   // the 3-s check retries once the device is back
    masterQuietTicks = 0;
    sendChangeMessage();
}

void Engine::audioDeviceIOCallbackWithContext (const float* const* in, int numIn, float* const* out, int numOut,
                                               int n, const juce::AudioIODeviceCallbackContext&)
{
    const juce::ScopedNoDenormals noDenormals;
    if (const unsigned long tid = GetCurrentThreadId(); tid != raisedThread) { raisedThread = tid; raiseAudioThread(); }
    const auto t0 = juce::Time::getHighResolutionTicks();
    // Glitch guard (diagnostics): this callback came more than two block periods after the previous one.
    if (lastCallbackTicks != 0 && settleBlocks == 0 && (double) (t0 - lastCallbackTicks) * ticksToSeconds * sampleRate > 2.0 * n)
        lateCallbacks.store (lateCallbacks.load (std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    lastCallbackTicks = t0;
    unsigned cpu0 = 0, cpu1 = 0;
    const uint64_t w0 = __rdtscp (&cpu0);
    // CPU cycles this thread used (not blocking; ~0.1-0.5 us per call): tells computing apart from being held up.
    ULONG64 c0 = 0, c1 = 0;
    const HANDLE self = GetCurrentThread();
    QueryThreadCycleTime (self, &c0);

    const Graph* g = live.load (std::memory_order_acquire);
    if (g == nullptr)
    {
        for (int c = 0; c < numOut; ++c) if (out[c]) std::memset (out[c], 0, (size_t) n * sizeof (float));
    }
    else
    {
        for (int offset = 0; offset < n; offset += kMaxBlock)
            processChunk (*g, in, numIn, out, numOut, offset, juce::jmin (kMaxBlock, n - offset));
    }

    const auto elapsed = juce::Time::getHighResolutionTicks() - t0;
    QueryThreadCycleTime (self, &c1);
    finishTrace (c1 - c0, __rdtscp (&cpu1) - w0, n, cpu0, cpu1, g);
    const double secs = (double) elapsed * ticksToSeconds;
    const float load = (float) (secs * sampleRate / juce::jmax (1, n));
    const double cpt = cyclesPerTick.load (std::memory_order_relaxed);
    const float work = cpt > 0.0 ? juce::jmin (load, (float) ((double) (c1 - c0) / cpt * ticksToSeconds * sampleRate / juce::jmax (1, n)))
                                 : load;
    if (work > workPeakWindow.load (std::memory_order_relaxed)) workPeakWindow.store (work, std::memory_order_relaxed);
    const float prev = cpuLoad.load (std::memory_order_relaxed);
    cpuLoad.store (load > prev ? load : prev + 0.05f * (load - prev), std::memory_order_relaxed);
    // Peak of the last 0.5-1 s (two windows of 0.5 s) and blocks that took longer than real time (an overload:
    // the device's next block was not ready, usually an audible click on every device at once).
    if (load > peakWindow.load (std::memory_order_relaxed)) peakWindow.store (load, std::memory_order_relaxed);
    if ((peakFrames += n) >= (int) (0.5 * sampleRate))
    {
        peakLast.store (peakWindow.load (std::memory_order_relaxed), std::memory_order_relaxed);
        peakWindow.store (0.0f, std::memory_order_relaxed);
        workPeakLast.store (workPeakWindow.load (std::memory_order_relaxed), std::memory_order_relaxed);
        workPeakWindow.store (0.0f, std::memory_order_relaxed);
        peakFrames = 0;
    }
    if (settleBlocks > 0) --settleBlocks;
    else if (load >= 1.0f)
    {
        overloads.store (overloads.load (std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        if (work < 0.5f) heldUp.store (heldUp.load (std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        if (load > overloadPeak.load (std::memory_order_relaxed))
        {
            overloadPeak.store (load, std::memory_order_relaxed);
            overloadWork.store (work, std::memory_order_relaxed);
        }
    }
    busyTicks.store (busyTicks.load (std::memory_order_relaxed) + (uint64_t) juce::jmax ((juce::int64) 0, elapsed), std::memory_order_relaxed);
    busyFrames.store (busyFrames.load (std::memory_order_relaxed) + (uint64_t) n, std::memory_order_relaxed);
    if (profile.users.load (std::memory_order_relaxed) > 0)
    {
        auto add = [] (std::atomic<uint64_t>& a, uint64_t v) { a.store (a.load (std::memory_order_relaxed) + v, std::memory_order_relaxed); };
        add (profile.total, (uint64_t) juce::jmax ((juce::int64) 0, elapsed));
        add (profile.frames, (uint64_t) n);
        if (load > profile.peak.load (std::memory_order_relaxed)) profile.peak.store (load, std::memory_order_relaxed);
    }
    callbackCount.fetch_add (1, std::memory_order_release);
}

void Engine::processChunk (const Graph& g, const float* const* in, int numIn, float* const* out, int numOut,
                           int offset, int n) noexcept
{
    const bool timed = profile.users.load (std::memory_order_relaxed) > 0;
    ++chunkStamp;
    auto now = [] { return juce::Time::getHighResolutionTicks(); };
    auto addTicks = [] (std::atomic<uint64_t>& a, juce::int64 t)
    {
        a.store (a.load (std::memory_order_relaxed) + (uint64_t) juce::jmax ((juce::int64) 0, t), std::memory_order_relaxed);
    };

    // Room measurement: the part of the sweep / recording that falls into this chunk.
    MeasureRun* run = measureLive.load (std::memory_order_acquire);
    int runStart = 0, runCount = 0;
    if (run != nullptr)
    {
        runStart = run->pos.load (std::memory_order_relaxed);
        runCount = juce::jlimit (0, n, run->length - runStart);
        if (runCount == 0) run = nullptr;
    }

    // 1. Pull asynchronous inputs (resampled + drift corrected to the master clock).
    for (auto& s : g.ins)
    {
        const auto t0 = timed ? now() : 0;
        const uint64_t tc = __rdtsc();
        s->pullBlock (n);
        const uint64_t dc = __rdtsc() - tc;
        trCur.slot[kTrPull] += dc;
        if (dc > trCur.pullMaxCyc) { trCur.pullMaxCyc = dc; trCur.pullMax = (int) (&s - g.ins.data()); }
        if (timed) addTicks (s->dspTicks, now() - t0);
    }

    for (auto& b : buses)
    {
        std::memset (b.l.data(), 0, (size_t) n * sizeof (float));
        std::memset (b.r.data(), 0, (size_t) n * sizeof (float));
    }

    bool anySolo = false;
    for (auto& s : inputs) anySolo |= s.solo->isOn() && s.active->isOn();

    // Monitoring: the selected bus is processed first and replaces the monitor bus's own mix (step 4).
    const int selBus = getSelectedBus();
    int monBusIndex = -1; // derived from the same SEL snapshot (SEL may change concurrently)
    if (selBus >= 0 && monOn->isOn())
        if (const int m = juce::jlimit (0, kMaxHwBuses - 1, juce::roundToInt (monBus->get()));
            m != selBus && buses[(size_t) m].active->isOn())
            monBusIndex = m;

    // Which buses can be heard at all: something takes their signal (an output, the recorder, monitoring,
    // a measurement) and they are not muted (after their fade-out). Channels whose signal reaches no such bus
    // skip their effects (processStrip; wish of the user 11.11.: free DSP for what is not used).
    const int recBus = recorder.wantsRecord() ? recorder.getRecordSourceBus() : -1;
    // An output device that is not connected (not there, or its stream failed: unplugged, driver gone) takes
    // nothing either (wish of the user 26.11.: no effects for devices that are not connected).
    std::array<bool, kMaxBuses> busUsed {}, busOpen {};
    for (int b = 0; b < kMaxBuses; ++b)
    {
        auto& bus = buses[(size_t) b];
        const auto& m = g.out[(size_t) b];
        const bool outLive = m.s != nullptr && ! m.s->failed.load (std::memory_order_relaxed);
        bus.fxOffline.store (bus.active->isOn() && m.stream && ! outLive, std::memory_order_relaxed);
        busUsed[(size_t) b] = bus.active->isOn()
                              && (m.kind == IoTarget::Kind::Master || outLive || b == recBus
                                  || (monBusIndex >= 0 && b == selBus) || (run != nullptr && b == run->bus));
        busOpen[(size_t) b] = busUsed[(size_t) b] && ! (bus.mute->isOn() && bus.lastGain == 0.0f);
    }

    // 1b. Soundboard: its mix goes to its outputs, or to the inputs that have it as their source (2.); pads with
    //     outputs of their own add straight into those buses.
    const bool sbToInput = soundboard.target->get() >= 0.5f;
    {
        float* sbL[kMaxBuses];
        float* sbR[kMaxBuses];
        for (int b = 0; b < kMaxBuses; ++b)
        {
            const bool on = buses[(size_t) b].active->isOn();
            sbL[b] = on ? buses[(size_t) b].l.data() : nullptr;
            sbR[b] = on ? buses[(size_t) b].r.data() : nullptr;
        }
        if (soundboard.render (n, sbL, sbR) && ! sbToInput)
        {
            for (int b = 0; b < kMaxBuses; ++b)
            {
                const float target = soundboard.out[(size_t) b]->isOn() && sbL[b] != nullptr ? 1.0f : 0.0f;
                const float prev = soundboard.lastRoute[(size_t) b];
                if (target == 0.0f && prev == 0.0f) continue;
                dsp::addRamp (buses[(size_t) b].l.data(), soundboard.getMixL(), n, prev, target);
                dsp::addRamp (buses[(size_t) b].r.data(), soundboard.getMixR(), n, prev, target);
                soundboard.lastRoute[(size_t) b] = target;
            }
        }
        else
            soundboard.lastRoute.fill (0.0f);
    }

    // 2. Input strips -> bus sums.
    const int micTap = micTapInput.load (std::memory_order_relaxed);
    const bool recInputs = recorder.wantsInputs();
    for (int i = 0; i < kMaxInputs; ++i)
    {
        auto& s = inputs[(size_t) i];
        const auto& m = g.in[(size_t) i];
        const float* L = nullptr;
        const float* R = nullptr;

        if (m.kind == IoTarget::Kind::Master)
        {
            if (m.ch < numIn && in[m.ch] != nullptr) L = in[m.ch] + offset;
            const int rc = m.mono ? m.ch : m.ch + 1;
            if (rc < numIn && in[rc] != nullptr) R = in[rc] + offset;
            if (R == nullptr) R = L;
        }
        else if (m.s != nullptr)
        {
            L = m.s->channel (m.ch);
            R = m.mono ? L : m.s->channel (m.chR);
        }
        else if (m.kind == IoTarget::Kind::Soundboard)
        {
            L = sbToInput ? soundboard.getMixL() : silence.data();
            R = sbToInput ? soundboard.getMixR() : silence.data();
        }
        // The channel's device is not connected: its stream is missing or failed (unplugged, not there, driver gone),
        // idle (captured app not running, no Hydra Link sender), or its MIDI keyboard is gone. Then nothing is
        // processed for it, not even an instrument plugin (wish of the user 26.11.: it only costs resources).
        const bool offline = s.active->isOn()
                             && (m.kind == IoTarget::Kind::Midi
                                     ? ! s.midiOnline.load (std::memory_order_relaxed)
                                     : m.stream && (m.s == nullptr || m.s->failed.load (std::memory_order_relaxed)
                                                    || m.s->idle.load (std::memory_order_relaxed)));
        if (offline) L = R = nullptr;
        const bool instrument = m.kind == IoTarget::Kind::Midi || (s.active->isOn() && s.plugins.hasInstrument());
        if (instrument && L == nullptr && ! offline)
            L = R = silence.data();   // an instrument channel without audio: the instrument plugin makes the sound

        if (run != nullptr && i == run->input)   // the raw source, before any processing of the strip
        {
            if (const float* src = run->inputChannel == 0 ? L : R)
            {
                std::memcpy (run->capture.data() + runStart, src, (size_t) runCount * sizeof (float));
                const float pk = dsp::peak (src, runCount);
                if (pk > run->inputPeak.load (std::memory_order_relaxed)) run->inputPeak.store (pk, std::memory_order_relaxed);
            }
            else
                run->noInput.store (true, std::memory_order_relaxed);
        }
        if (i == micTap)
            if (const float* src = micTapChannel.load (std::memory_order_relaxed) == 0 ? L : R)
                if (const float pk = dsp::peak (src, n); pk > micTapPeak.load (std::memory_order_relaxed))
                    micTapPeak.store (pk, std::memory_order_relaxed);

        if (L == nullptr || ! s.active->isOn())
        {
            // Effects paused like for a channel that is not heard (processStrip): resuming starts from silence.
            const bool paused = s.active->isOn();
            if (paused)
            {
                if (! s.fxOffline.load (std::memory_order_relaxed)) pauseFx (s);
                if (instrument) feedMidi (s, n, false);   // notes that came before the keyboard went: dropped
                // The delay line keeps running on silence, so a reconnect does not play what it held from before.
                std::memset (s.l.data(), 0, (size_t) n * sizeof (float));
                std::memset (s.r.data(), 0, (size_t) n * sizeof (float));
                s.delay.process (s.l.data(), s.r.data(), n, delaySamples (i));
            }
            s.fxIdle.store (paused, std::memory_order_relaxed);
            s.fxOffline.store (paused, std::memory_order_relaxed);
            s.lastL = s.lastR = 0.0f;
            s.lastRoute.fill (0.0f);
            if (recInputs && recorder.tapsInput (i))   // armed but nothing comes in: silence keeps the tracks aligned
            {
                std::memset (s.recL.data(), 0, (size_t) n * sizeof (float));
                std::memset (s.recR.data(), 0, (size_t) n * sizeof (float));
            }
            continue;
        }
        if (s.fxOffline.exchange (false, std::memory_order_relaxed) && instrument)
            for (juce::uint8 ch = 0; ch < 16; ++ch)   // back after the keyboard was gone: no note keeps hanging
            {
                const juce::uint8 allNotesOff[3] = { (juce::uint8) (0xB0 | ch), 123, 0 };
                s.plugins.addMidi (allNotesOff, 3, 0);
            }
        const uint64_t tc = __rdtsc();
        processStrip (s, L, R, n, anySolo, L == R && ! instrument, timed, busOpen, instrument);
        trCur.slot[i] += __rdtsc() - tc;
    }

    // Recording inputs (multitrack recorder): the taps processStrip filled.
    if (recInputs)
    {
        const auto t0 = timed ? now() : 0;
        const float* tl[kMaxInputs];
        const float* tr[kMaxInputs];
        for (int i = 0; i < kMaxInputs; ++i) { tl[i] = inputs[(size_t) i].recL.data(); tr[i] = inputs[(size_t) i].recR.data(); }
        recorder.pushInputs (tl, tr, n);
        if (timed) addTicks (profile.recorder, now() - t0);
    }

    // 3. Recorder playback into the chosen buses: a single file, or the tracks of the loaded project, each through
    //    its own strip (gain, effects, mono, pan, fader, mute / solo) and mixed.
    const auto recStart = timed ? now() : 0;
    const uint64_t recCyc = __rdtsc();
    bool havePlayback = recorder.pullPlayback (playL.data(), playR.data(), n);
    if (! havePlayback && recorder.getNumTracks() > 0)
    {
        tracksBusy.store (true, std::memory_order_seq_cst);
        if (const int T = recorder.isExporting() ? 0 : recorder.pullTracks (trackL.data(), trackR.data(), n); T > 0)
        {
            bool anyTrackSolo = false;
            for (int t = 0; t < T; ++t) anyTrackSolo |= recTracks[(size_t) t].solo->isOn();
            std::memset (playL.data(), 0, (size_t) n * sizeof (float));
            std::memset (playR.data(), 0, (size_t) n * sizeof (float));
            for (int t = 0; t < T; ++t)
            {
                auto& rt = recTracks[(size_t) t];
                processRecTrack (rt, n, anyTrackSolo, timed);
                juce::FloatVectorOperations::add (playL.data(), rt.l.data(), n);
                juce::FloatVectorOperations::add (playR.data(), rt.r.data(), n);
            }
            havePlayback = true;
        }
        tracksBusy.store (false, std::memory_order_release);
    }
    if (havePlayback)
    {
        const float lvl = dbToGain (recorder.level->get());
        for (int b = 0; b < kMaxBuses; ++b)
        {
            const float target = recorder.out[(size_t) b]->isOn() ? lvl : 0.0f;
            const float prev = lastPlayRoute[(size_t) b];
            if (target == 0.0f && prev == 0.0f) continue;
            dsp::addRamp (buses[(size_t) b].l.data(), playL.data(), n, prev, target);
            dsp::addRamp (buses[(size_t) b].r.data(), playR.data(), n, prev, target);
            lastPlayRoute[(size_t) b] = target;
        }
    }
    else
        lastPlayRoute.fill (0.0f);
    if (timed) addTicks (profile.recorder, now() - recStart);
    trCur.slot[kTrRec] += __rdtsc() - recCyc;

    // 4. Bus processing. Monitoring: the selected bus is processed first and replaces the
    //    monitor bus's own mix, so only the monitored signal is heard there (through its EQ / fader).
    if (monBusIndex >= 0)
    {
        const uint64_t tc = __rdtsc();
        processBus (buses[(size_t) selBus], n, timed, true);
        trCur.slot[kTrBus + selBus] += __rdtsc() - tc;
    }
    for (int b = 0; b < kMaxBuses; ++b)
    {
        auto& bus = buses[(size_t) b];
        if (run != nullptr && b == run->bus)
        {
            renderMeasurement (bus, *run, runStart, runCount, n);   // the sweep replaces the bus's signal
            continue;
        }
        if (! bus.active->isOn()) continue; // removed bus: nothing is routed to it
        if (monBusIndex >= 0 && b == selBus) continue;
        if (b == monBusIndex)
        {
            std::memcpy (bus.l.data(), buses[(size_t) selBus].l.data(), (size_t) n * sizeof (float));
            std::memcpy (bus.r.data(), buses[(size_t) selBus].r.data(), (size_t) n * sizeof (float));
        }
        const uint64_t tc = __rdtsc();
        processBus (bus, n, timed, busUsed[(size_t) b]);
        trCur.slot[kTrBus + b] += __rdtsc() - tc;
        if (run != nullptr && run->muteOthers)
        {
            // Silent while measuring: fades out in the first chunk, the fader fades back in afterwards.
            if (runStart == 0)
            {
                dsp::applyRamp (bus.l.data(), n, 1.0f, 0.0f);
                dsp::applyRamp (bus.r.data(), n, 1.0f, 0.0f);
            }
            else
            {
                std::memset (bus.l.data(), 0, (size_t) n * sizeof (float));
                std::memset (bus.r.data(), 0, (size_t) n * sizeof (float));
            }
            bus.lastGain = 0.0f;
        }
    }

    if (recorder.wantsRecord())
    {
        const auto t0 = timed ? now() : 0;
        const auto& rb = buses[(size_t) recorder.getRecordSourceBus()];
        recorder.pushRecord (rb.l.data(), rb.r.data(), n);
        if (timed) addTicks (profile.recorder, now() - t0);
    }

    // 5. Buses -> outputs.
    for (int c = 0; c < numOut; ++c)
        if (out[c] != nullptr) std::memset (out[c] + offset, 0, (size_t) n * sizeof (float));
    for (auto& s : g.outs) s->clearMix (n);

    for (int b = 0; b < kMaxBuses; ++b)
    {
        auto& bus = buses[(size_t) b];
        const auto& m = g.out[(size_t) b];
        float* oL = nullptr;
        float* oR = nullptr;
        if (m.kind == IoTarget::Kind::Master)
        {
            if (m.ch < numOut && out[m.ch] != nullptr) oL = out[m.ch] + offset;
            if (! m.mono && m.ch + 1 < numOut && out[m.ch + 1] != nullptr) oR = out[m.ch + 1] + offset;
        }
        else if (m.s != nullptr)
        {
            oL = m.s->mixChannel (m.ch);
            if (! m.mono && m.chR >= 0 && m.chR < m.s->getNumChannels()) oR = m.s->mixChannel (m.chR);
        }

        if (oL == nullptr) continue;
        if (m.mono || oR == nullptr)
        {
            juce::FloatVectorOperations::addWithMultiply (oL, bus.l.data(), 0.5f, n);
            juce::FloatVectorOperations::addWithMultiply (oL, bus.r.data(), 0.5f, n);
        }
        else
        {
            juce::FloatVectorOperations::add (oL, bus.l.data(), n);
            juce::FloatVectorOperations::add (oR, bus.r.data(), n);
        }
    }

    // 6. Push asynchronous outputs.
    for (auto& s : g.outs)
    {
        const auto t0 = timed ? now() : 0;
        const uint64_t tc = __rdtsc();
        s->pushBlock (n);
        const uint64_t dc = __rdtsc() - tc;
        trCur.slot[kTrPush] += dc;
        if (dc > trCur.pushMaxCyc) { trCur.pushMaxCyc = dc; trCur.pushMax = (int) (&s - g.outs.data()); }
        if (timed) addTicks (s->dspTicks, now() - t0);
    }

    if (run != nullptr)
        run->pos.store (run->stop.load (std::memory_order_relaxed) ? run->length : runStart + runCount, std::memory_order_release);
}

bool Engine::fxWatched (const ChannelFx& c) const noexcept
{
    // Open views that show the effects' output (EQ spectrum, Stems levels, compressor window) and Find Key keep
    // a channel's effects running while it is not heard.
    bool watched = c.spectrum.users.load (std::memory_order_relaxed) > 0
                || c.stems.meterUsers.load (std::memory_order_relaxed) > 0
                || c.transpose.isListening()
                || c.voices[0].listening.load (std::memory_order_relaxed)
                || c.refTap.load (std::memory_order_relaxed) != nullptr
                || c.scUsers.load (std::memory_order_relaxed) > 0;   // the key of a Sidechain EQ (after these effects)
    for (const auto& comp : c.comps) watched |= comp.views.load (std::memory_order_relaxed) > 0;
    for (const auto& ds : c.deessers) watched |= ds.scope->views.load (std::memory_order_relaxed) > 0;
    for (const auto& sa : c.saturations)   // the window's curve and spectrum (29.11.: was missing, froze when not heard)
        if (const auto* sc = sa.scope.load (std::memory_order_relaxed)) watched |= sc->views.load (std::memory_order_relaxed) > 0;
    return watched;
}

void Engine::pausedMeter (ChannelFx& c, Meter& m, float* l, float* r, int n, bool mono, bool post, float gL, float gR) noexcept
{
    // The gates keep running while the channel is not heard (27.11., wish of the user: a muted mic with a gate
    // showed its noise floor on the meter; a gate costs next to nothing). The rest of the chain stays paused.
    if (mono)
    {
        juce::FloatVectorOperations::add (l, r, n);
        juce::FloatVectorOperations::multiply (l, 0.5f, n);
        std::memcpy (r, l, (size_t) n * sizeof (float));
    }
    if (post)
    {
        juce::FloatVectorOperations::multiply (l, gL, n);
        juce::FloatVectorOperations::multiply (r, gR, n);
    }
    if (! c.fxBypass->isOn() && c.plugins.hasBuiltin (Fx::gate))
        c.plugins.forEachBuiltin ([&] (Fx f, int k)
        {
            auto& g = c.gates[(size_t) k];
            if (f != Fx::gate || ! g.on->isOn()) return;
            g.dsp.process (l, r, n, g.settings (-1.0f));   // Voice Key: the denoiser is paused, a plain gate
        });
    const float pl = dsp::peak (l, n), pr = dsp::peak (r, n);
    if (post) m.push (pl, pr);
    else      m.push (pl * gL, pr * gR);
}

void Engine::pauseFx (ChannelFx& c, bool keepGates) noexcept
{
    // The chain is skipped: resuming starts like switching the effects on (denoiser, Stems, Transpose restart).
    c.stems.wasOn = false;
    c.transpose.wasOn = false;
    for (int k = 0; k < kFxInstances; ++k)
    {
        c.denoisers[(size_t) k].wasOn = false;
        if (! keepGates) c.gates[(size_t) k].dsp.shownGain.store (1.0f, std::memory_order_relaxed);
        c.comps[(size_t) k].gr.store (0.0f, std::memory_order_relaxed);
        c.comps[(size_t) k].inPeak.store (0.0f, std::memory_order_relaxed);
        c.voices[(size_t) k].dsp.compGr.store (0.0f, std::memory_order_relaxed);
        if (auto* rv = c.reverbs[(size_t) k].live.load (std::memory_order_relaxed)) rv->restart();   // no old tail on resume
        c.deessers[(size_t) k].wasOn = false;   // no old lookahead audio on resume
        c.deessers[(size_t) k].gr.store (0.0f, std::memory_order_relaxed);
    }
}

void Engine::runFxChain (ChannelFx& s, float* l, float* r, int n, bool timed, bool stereo) noexcept
{
    // Plugins and built-in effects in chain order. Profiling (DSP view open): each lap adds the time since the
    // previous lap to a stage.
    auto mark = timed ? juce::Time::getHighResolutionTicks() : 0;
    // Peak trace (always, audio thread only: the export thread runs chains too): cycles per kind of effect.
    const bool trace = onAudioThread();
    uint64_t trMark = trace ? __rdtsc() : 0;
    auto lap = [&] (DspTimes::Stage stage)
    {
        if (trace)
        {
            const uint64_t c = __rdtsc();
            trCur.stage[(size_t) stage] += c - trMark;
            trMark = c;
        }
        if (! timed) return;
        const auto t = juce::Time::getHighResolutionTicks();
        s.dspTimes.add (stage, t - mark);
        mark = t;
    };
    uint32_t ran = 0;   // bit k: denoiser k / gate k / compressor k / de-esser k ran (shifted by 0 / 8 / 16 / 24)
    int latency = 0;
    bool tapped = false;
    const int tapEq = s.spectrum.eqInstance.load (std::memory_order_relaxed);
    bool chainRan = false, stemsRan = false, transposeRan = false;
    int stemsLatency = 0, transposeLatency = 0;
    if (! s.fxBypass->isOn())
        chainRan = s.plugins.process (l, r, n, timed, [&] (Fx f, int k)
        {
            lap (DspTimes::plugins);   // time since the previous stage: plugins (and the chain itself)
            const auto i = (size_t) k;
            switch (f)
            {
                case Fx::denoiser:
                {
                    auto& d = s.denoisers[i];
                    auto* dn = d.live.load (std::memory_order_acquire);
                    if (! d.on->isOn() || dn == nullptr) break;
                    if (! d.wasOn) dn->reset();
                    auto ds = d.settings();
                    ds.realtime = trace;   // on the audio thread: RNNoise's frames on the worker (export: in place)
                    dn->process (l, r, n, ds, stereo);
                    latency += dn->getLatencySamples();
                    ran |= 1u << k;
                    lap (DspTimes::denoiser);
                    break;
                }
                case Fx::eq:
                    if (k == tapEq) s.spectrum.pushPre (l, r, n);
                    s.eqs[i].process (l, r, n, sampleRate);
                    if (k == tapEq) { s.spectrum.push (l, r, n); tapped = true; }
                    if (auto& v = s.voices[0]; k == v.measureEq.load (std::memory_order_relaxed) && v.live.load (std::memory_order_acquire))
                        v.dsp.analyse (l, r, n, v.profileIndex());   // Studio Voice measures after its EQ
                    lap (DspTimes::eq);
                    break;
                case Fx::gate:
                    if (! s.gates[i].on->isOn()) break;
                    s.gates[i].dsp.process (l, r, n, s.gates[i].settings (s.voiceProbability()));
                    ran |= 1u << (8 + k);
                    lap (DspTimes::gate);
                    break;
                case Fx::comp:
                    if (! s.comps[i].on->isOn()) break;
                    s.comps[i].tapInput (l, r, n);
                    s.comps[i].dsp.process (l, r, n, s.comps[i].settings(),
                                            s.comps[i].views.load (std::memory_order_relaxed) > 0 ? s.comps[i].scope.get() : nullptr);
                    s.comps[i].gr.store (s.comps[i].dsp.lastGr, std::memory_order_relaxed);
                    ran |= 1u << (16 + k);
                    lap (DspTimes::comp);
                    break;
                case Fx::limiter:
                    if (s.limiters[i].on->isOn()) s.limiters[i].dsp.process (l, r, n, s.limiters[i].ceiling->get());
                    lap (DspTimes::limiter);
                    break;
                case Fx::utility:
                {
                    auto& u = s.utilities[i];
                    u.dsp.process (l, r, n, u.settings(), u.on->isOn());
                    lap (DspTimes::utility);
                    break;
                }
                case Fx::correction:
                    s.correctionAt (k).process (l, r, n, sampleRate);
                    lap (DspTimes::correction);
                    break;
                case Fx::headphone:
                    s.headphones[i].dsp.process (l, r, n, sampleRate);
                    lap (DspTimes::correction);
                    break;
                case Fx::voice:
                {
                    auto& v = s.voices[i];
                    if (v.listening.load (std::memory_order_acquire))   // "Learn my mic": the raw input, mono
                    {
                        const float* src[2] = { l, r };
                        v.ring.write (src, 2, n);
                    }
                    if (v.live.load (std::memory_order_acquire))
                    {
                        // Its blocks run the chain; it only measures (after its EQ, else here).
                        if (v.measureEq.load (std::memory_order_relaxed) < 0 && v.on->isOn() && v.amount->get() > 0.0f)
                            v.dsp.analyse (l, r, n, v.profileIndex());
                    }
                    else
                    {
                        const auto off = v.offsets();
                        v.dsp.process (l, r, n, v.profileIndex(), v.on->isOn() && v.learned->isOn() ? v.amountNorm() : 0.0f, &off);
                    }
                    lap (DspTimes::voice);
                    break;
                }
                case Fx::saturation:
                {
                    auto& sa = s.saturations[i];
                    const bool on = sa.on->isOn();
                    if (! on && ! sa.wasOn) break;
                    auto st = sa.settings();
                    if (! on) { st.mix = 0.0f; st.outputDb = 0.0f; }   // last block: glide back to dry
                    if (on && ! sa.wasOn) sa.dsp.startFromDry();
                    sa.wasOn = on;
                    auto* sc = sa.scope.load (std::memory_order_acquire);
                    const bool tap = sc != nullptr && sc->views.load (std::memory_order_relaxed) > 0;   // window open
                    if (tap) sc->pushIn (l, r, n);
                    sa.dsp.process (l, r, n, st);
                    if (tap)
                    {
                        sc->pushOut (l, r, n);
                        sc->mode.store (sa.dsp.activeMode(), std::memory_order_relaxed);
                        sc->biasShift.store ((float) sa.dsp.tube.shiftNow(), std::memory_order_relaxed);
                    }
                    lap (DspTimes::saturation);
                    break;
                }
                case Fx::reverb:
                {
                    // Called while off too: it fades its wet signal out, then returns at once.
                    auto& rv = s.reverbs[i];
                    if (auto* d = rv.live.load (std::memory_order_acquire))
                    {
                        d->process (l, r, n, rv.settings(), rv.on->isOn());
                        lap (DspTimes::reverb);
                    }
                    break;
                }
                case Fx::deesser:
                {
                    auto& ds = s.deessers[i];
                    if (! ds.on->isOn()) break;
                    if (! ds.wasOn) { ds.dsp.reset(); ds.wasOn = true; }   // no old lookahead audio
                    // The waveform of the window: only on the audio thread (the export thread runs chains too).
                    ds.dsp.process (l, r, n, ds.settings(), trace ? ds.scope.get() : nullptr);
                    ds.gr.store (ds.dsp.lastGr, std::memory_order_relaxed);
                    ds.level.store (ds.dsp.lastLevelDb, std::memory_order_relaxed);
                    latency += ds.dsp.latencySamples();
                    ran |= 1u << (24 + k);
                    lap (DspTimes::deesser);
                    break;
                }
                case Fx::sidechain:
                {
                    if (k >= kScInstances) break;
                    auto& sc = s.sidechains[i];
                    if (! sc.on->isOn()) break;
                    const auto st = sc.settings();
                    // The key: the source channel's signal of this chunk, or of the previous one if it comes later in
                    // the mix (written by the audio thread only; the export thread gets none).
                    const float* key = nullptr;
                    int keyN = 0;
                    const int src = sc.sourceChannel();
                    if (trace && isSidechainSource (src) && &fxOf (src) != &s)
                    {
                        const auto& kc = fxOf (src);
                        if (kc.scKeyStamp > sc.keySeen && kc.scKeyStamp + 1 >= chunkStamp)
                        {
                            key = kc.scKey.data();
                            keyN = kc.scKeyN;
                            sc.keySeen = kc.scKeyStamp;
                        }
                    }
                    sc.dsp.feedKey (key, keyN, n, st);
                    sc.dsp.process (l, r, n, st);
                    lap (DspTimes::eq);
                    break;
                }
                case Fx::transpose:
                {
                    auto& t = s.transpose;
                    t.feed (l, r, n);   // Auto Tune / Find Key listen here (before the shift), only while they run
                    auto* ps = t.live.load (std::memory_order_acquire);
                    if (! t.on->isOn() || ps == nullptr) break;
                    if (! t.wasOn) ps->reset();
                    ps->process (l, r, n, t.ratio(), juce::roundToInt (t.quality->get()), t.timbre->isOn());
                    transposeLatency = ps->getLatencySamples();
                    transposeRan = true;
                    lap (DspTimes::transpose);
                    break;
                }
                case Fx::stems:
                {
                    auto& st = s.stems;
                    auto* inst = st.live.load (std::memory_order_acquire);
                    if (! st.on->isOn() || inst == nullptr) break;
                    stems::StemMix mix[stems::numStems];
                    st.mixes (mix);
                    const int mode = juce::roundToInt (st.mode->get());
                    inst->process (l, r, n, mix, mode, ! st.wasOn, stemsTuning (stems::modelFor (mode)),
                                   st.meterUsers.load (std::memory_order_relaxed) > 0 ? st.peaks.data() : nullptr, StemsFx::numReaders);
                    stemsLatency = inst->getLatencySamples();
                    stemsRan = true;
                    lap (DspTimes::stems);
                    break;
                }
                default: break;
            }
        });
    if (auto* tap = s.refTap.load (std::memory_order_acquire))   // the Match of an EQ captures this channel as its reference
    {
        const float* src[2] = { l, r };
        tap->write (src, 2, n);
    }
    if (trace && s.scUsers.load (std::memory_order_relaxed) > 0)   // key of Sidechain EQs on other channels (mono)
    {
        const int m = juce::jmin (n, (int) s.scKey.size());
        float* key = s.scKey.data();
        for (int i = 0; i < m; ++i) key[i] = 0.5f * (l[i] + r[i]);
        s.scKeyN = m;
        s.scKeyStamp = chunkStamp;
    }
    // Only when the chain really ran (or is bypassed): in the one block the message thread edits it, nothing ran,
    // which must not count as "switched off" (29.11.: that restarted denoisers and de-essers on every edit and
    // showed 0 latency for a block).
    if (s.fxBypass->isOn() || chainRan)
    {
        s.stems.wasOn = stemsRan;
        s.stemsLatency.store (stemsRan ? stemsLatency : 0, std::memory_order_relaxed);
        s.transpose.wasOn = transposeRan;
        s.transposeLatency.store (transposeRan ? transposeLatency : 0, std::memory_order_relaxed);
        for (int k = 0; k < kFxInstances; ++k)
        {
            const auto i = (size_t) k;
            s.denoisers[i].wasOn = (ran >> k) & 1u;
            if (! ((ran >> (8 + k)) & 1u)) s.gates[i].dsp.shownGain.store (1.0f, std::memory_order_relaxed);
            if (! ((ran >> (16 + k)) & 1u)) { s.comps[i].gr.store (0.0f, std::memory_order_relaxed); s.comps[i].inPeak.store (0.0f, std::memory_order_relaxed); }
            if (! ((ran >> (24 + k)) & 1u)) { s.deessers[i].wasOn = false; s.deessers[i].gr.store (0.0f, std::memory_order_relaxed); }
        }
        s.dspLatency.store (latency, std::memory_order_relaxed);
    }
    lap (DspTimes::plugins);
    if (! tapped) s.spectrum.push (l, r, n);   // the shown EQ is not in the chain: the analyzer shows the chain's output
}

void Engine::processStrip (InputStrip& s, const float* srcL, const float* srcR, int n, bool anySolo, bool monoSource, bool timed,
                           const std::array<bool, kMaxBuses>& busOpen, bool instrument) noexcept
{
    // Profiling (DSP view open): each lap adds the time since the previous lap to a stage.
    auto mark = timed ? juce::Time::getHighResolutionTicks() : 0;
    auto lap = [&] (DspTimes::Stage stage)
    {
        if (! timed) return;
        const auto t = juce::Time::getHighResolutionTicks();
        s.dspTimes.add (stage, t - mark);
        mark = t;
    };
    float* l = s.l.data();
    float* r = s.r.data();
    std::memcpy (l, srcL, (size_t) n * sizeof (float));
    std::memcpy (r, srcR, (size_t) n * sizeof (float));

    const float trim = dbToGain (s.trim->get(), -100.0f);
    auto applyTrim = [&]
    {
        dsp::applyRamp (l, n, s.lastTrim, trim);
        dsp::applyRamp (r, n, s.lastTrim, trim);
        s.lastTrim = trim;
    };
    if (! instrument) applyTrim();   // an instrument channel: Gain acts on what the instrument plays (after the chain)
    s.preMeter.push (dsp::peak (l, n), dsp::peak (r, n));

    // Multitrack recorder: Pre effects = here (after the Gain knob, before MONO and the effects), Post effects = after the chain.
    const bool recTap = recorder.wantsInputs() && recorder.tapsInput (s.index);
    const bool recTapFx = recTap && recorder.tapsWithEffects();
    if (recTap && ! recTapFx)
    {
        std::memcpy (s.recL.data(), l, (size_t) n * sizeof (float));
        std::memcpy (s.recR.data(), r, (size_t) n * sizeof (float));
    }

    // Nothing of this channel can be heard (muted / another channel soloed, fader at -inf, not routed to a bus
    // that is heard) and it has faded out: skip its effects (except the gates: pausedMeter), Sync Delay and
    // routing. Its meter shows the level after the gates. Resuming starts from silence (fader and sends fade in, denoiser, Stems and Transpose
    // restart, the delay line holds silence), like switching the channel on. Open views that show the effects'
    // output (EQ spectrum, Stems levels, compressor window) and Find Key keep it running.
    {
        const bool silentNow = anySolo ? ! s.solo->isOn() : s.mute->isOn();
        // POST: a tail still rings after mute / fader down (notePostOutput), the chain keeps running for it.
        const bool ringing = s.fxPost->isOn() && ! instrument && s.postTail > 0;
        const bool faderOpen = (! silentNow && dbToGain (s.gain->get()) > 0.0f) || ringing;
        const bool fadingOut = s.lastL != 0.0f || s.lastR != 0.0f;
        bool heard = false;
        for (int b = 0; b < kMaxBuses && ! heard; ++b)
        {
            if (! busOpen[(size_t) b]) continue;
            if (fadingOut && s.lastRoute[(size_t) b] != 0.0f) heard = true;
            else if (faderOpen && s.route[(size_t) b]->isOn() && dbToGain (s.send[(size_t) b]->get()) > 0.0f) heard = true;
        }
        if (! heard && ! fxWatched (s) && ! recTapFx)   // recorded with effects: they keep running
        {
            s.fxIdle.store (true, std::memory_order_relaxed);
            if (instrument) feedMidi (s, n, false);   // nobody hears it: its notes are dropped
            const float fader = dbToGain (s.gain->get());
            const float pan = s.pan->get();
            const float panL = pan > 0.0f ? 1.0f - pan : 1.0f;
            const float panR = pan < 0.0f ? 1.0f + pan : 1.0f;
            if (instrument) s.meter.push (dsp::peak (l, n) * fader * panL, dsp::peak (r, n) * fader * panR);   // silence
            else pausedMeter (s, s.meter, l, r, n, s.mono->isOn(), s.fxPost->isOn(), fader * panL, fader * panR);
            s.meter.muted.store (silentNow, std::memory_order_relaxed);
            s.lastL = s.lastR = 0.0f;
            s.lastRoute.fill (0.0f);
            pauseFx (s, ! instrument);
            // The delay line keeps running on silence, so resuming does not play what it held from before.
            std::memset (l, 0, (size_t) n * sizeof (float));
            std::memset (r, 0, (size_t) n * sizeof (float));
            s.delay.process (l, r, n, delaySamples (s.index));
            lap (DspTimes::other);
            return;
        }
        s.fxIdle.store (false, std::memory_order_relaxed);
    }

    lap (DspTimes::other);

    // Effect chain (runFxChain) in the order the user set; before the fader and pan (PRE, default) or after them
    // (POST, fx.post), then the Sync Delay.
    auto runChain = [&]
    {
        lap (DspTimes::other);
        if (instrument) feedMidi (s, n, true);
        runFxChain (s, l, r, n, timed, ! monoSource);
        s.plugins.clearMidi();
        if (instrument)
        {
            applyTrim();
            if (s.mono->isOn())
            {
                juce::FloatVectorOperations::add (l, r, n);
                juce::FloatVectorOperations::multiply (l, 0.5f, n);
                std::memcpy (r, l, (size_t) n * sizeof (float));
            }
        }
        if (recTapFx)
        {
            std::memcpy (s.recL.data(), l, (size_t) n * sizeof (float));
            std::memcpy (s.recR.data(), r, (size_t) n * sizeof (float));
        }
        mark = timed ? juce::Time::getHighResolutionTicks() : 0;
        // Sync Delay (aligns this input with slower ones); nothing to do while it is 0.
        s.delay.process (l, r, n, delaySamples (s.index));
    };
    // MONO comes first (13.11., wish of the user): stereo effects after it work again (a reverb or Utility width
    // makes the mono channel wide). For a mono result at the end: Utility (Mono) as the last block, or the output.
    // An instrument channel: MONO after the instrument (runChain), the fader always after the chain.
    if (s.mono->isOn() && ! instrument)
    {
        juce::FloatVectorOperations::add (l, r, n);
        juce::FloatVectorOperations::multiply (l, 0.5f, n);
        std::memcpy (r, l, (size_t) n * sizeof (float));
    }
    const bool post = s.fxPost->isOn() && ! instrument;
    if (! post) runChain();

    const bool silent = anySolo ? ! s.solo->isOn() : s.mute->isOn();   // a soloed channel plays even if muted
    const float pan = s.pan->get();
    const float fader = dbToGain (s.gain->get());
    const float panL = pan > 0.0f ? 1.0f - pan : 1.0f;
    const float panR = pan < 0.0f ? 1.0f + pan : 1.0f;
    if (silent) // meter shows the level the strip would have (drawn grey)
        s.meter.push (dsp::peak (l, n) * fader * panL, dsp::peak (r, n) * fader * panR);
    s.meter.muted.store (silent, std::memory_order_relaxed);

    const float g = silent ? 0.0f : fader;
    const float gl = g * panL;
    const float gr = g * panR;
    dsp::applyRamp (l, n, s.lastL, gl);
    dsp::applyRamp (r, n, s.lastR, gr);
    const bool wasSilent = s.lastL == 0.0f && s.lastR == 0.0f && gl == 0.0f && gr == 0.0f;
    s.lastL = gl; s.lastR = gr;

    // POST: the chain gets the faded / panned signal; it keeps running while the fader is closed, so reverb
    // tails and the like still reach the buses.
    if (post)
    {
        runChain();
        s.notePostOutput (l, r, n, sampleRate);
    }

    if (! silent)
        s.meter.push (dsp::peak (l, n), dsp::peak (r, n));

    if (wasSilent && ! post)
    {
        s.lastRoute.fill (0.0f);
        lap (DspTimes::other);
        return;
    }

    for (int b = 0; b < kMaxBuses; ++b)
    {
        const float target = s.route[(size_t) b]->isOn() ? dbToGain (s.send[(size_t) b]->get()) : 0.0f;
        const float prev = s.lastRoute[(size_t) b];
        if (target == 0.0f && prev == 0.0f) continue;
        auto& bus = buses[(size_t) b];
        if (! bus.active->isOn()) { s.lastRoute[(size_t) b] = 0.0f; continue; }
        dsp::addRamp (bus.l.data(), l, n, prev, target);
        dsp::addRamp (bus.r.data(), r, n, prev, target);
        s.lastRoute[(size_t) b] = target;
    }
    lap (DspTimes::other);
}

void Engine::processRecTrack (RecTrack& t, int n, bool anySolo, bool timed) noexcept
{
    float* l = t.l.data();
    float* r = t.r.data();
    const float trim = dbToGain (t.trim->get(), -100.0f);
    dsp::applyRamp (l, n, t.lastTrim, trim);
    dsp::applyRamp (r, n, t.lastTrim, trim);
    t.lastTrim = trim;

    const bool silent = anySolo ? ! t.solo->isOn() : t.mute->isOn();   // a soloed track plays even if muted
    const float pan = t.pan->get();
    const float fader = dbToGain (t.gain->get());
    const float panL = pan > 0.0f ? 1.0f - pan : 1.0f;
    const float panR = pan < 0.0f ? 1.0f + pan : 1.0f;

    // Not heard and faded out: the effects pause (like an input that is not heard).
    const bool ringing = t.fxPost->isOn() && t.postTail > 0;   // POST: a tail rings out (see processStrip)
    if ((silent || fader <= 0.0f) && t.lastL == 0.0f && t.lastR == 0.0f && ! ringing && ! fxWatched (t))
    {
        t.fxIdle.store (true, std::memory_order_relaxed);
        pausedMeter (t, t.meter, l, r, n, t.mono->isOn(), t.fxPost->isOn(), fader * panL, fader * panR);
        t.meter.muted.store (silent, std::memory_order_relaxed);
        pauseFx (t, true);
        std::memset (l, 0, (size_t) n * sizeof (float));
        std::memset (r, 0, (size_t) n * sizeof (float));
        return;
    }
    t.fxIdle.store (false, std::memory_order_relaxed);

    if (t.mono->isOn())   // before the effects, like the inputs
    {
        juce::FloatVectorOperations::add (l, r, n);
        juce::FloatVectorOperations::multiply (l, 0.5f, n);
        std::memcpy (r, l, (size_t) n * sizeof (float));
    }
    const bool post = t.fxPost->isOn();
    if (! post) runFxChain (t, l, r, n, timed, true);
    if (silent) t.meter.push (dsp::peak (l, n) * fader * panL, dsp::peak (r, n) * fader * panR);
    t.meter.muted.store (silent, std::memory_order_relaxed);
    const float g = silent ? 0.0f : fader;
    dsp::applyRamp (l, n, t.lastL, g * panL);
    dsp::applyRamp (r, n, t.lastR, g * panR);
    t.lastL = g * panL;
    t.lastR = g * panR;
    if (post)
    {
        runFxChain (t, l, r, n, timed, true);
        t.notePostOutput (l, r, n, sampleRate);
    }
    if (! silent) t.meter.push (dsp::peak (l, n), dsp::peak (r, n));
}

void Engine::renderTracksOffline (float* const* l, float* const* r, int T, int n, bool withMixer) noexcept
{
    if (! withMixer) return;
    while (tracksBusy.load (std::memory_order_seq_cst)) juce::Thread::yield();   // the audio thread let go of them
    bool anySolo = false;
    for (int t = 0; t < T; ++t) anySolo |= recTracks[(size_t) t].solo->isOn();
    for (int t = 0; t < T; ++t)
    {
        auto& rt = recTracks[(size_t) t];
        for (int done = 0; done < n;)
        {
            const int m = juce::jmin (kMaxBlock, n - done);
            std::memcpy (rt.l.data(), l[t] + done, (size_t) m * sizeof (float));
            std::memcpy (rt.r.data(), r[t] + done, (size_t) m * sizeof (float));
            processRecTrack (rt, m, anySolo, false);
            std::memcpy (l[t] + done, rt.l.data(), (size_t) m * sizeof (float));
            std::memcpy (r[t] + done, rt.r.data(), (size_t) m * sizeof (float));
            done += m;
        }
    }
}

void Engine::resetTrackFx (RecTrack& t) noexcept
{
    // Before / after an export: the effects start like switched on (no tails of the playback before).
    pauseFx (t);
    for (int k = 0; k < kFxInstances; ++k)
    {
        t.eqs[(size_t) k].prepare();
        t.gates[(size_t) k].dsp.prepare (sampleRate);
        t.comps[(size_t) k].dsp.prepare (sampleRate);
        t.limiters[(size_t) k].dsp.prepare (sampleRate);
        t.utilities[(size_t) k].dsp.prepare (sampleRate);
    }
    t.lastTrim = 1; t.lastL = t.lastR = 0;
}

void Engine::processBus (Bus& b, int n, bool timed, bool used) noexcept
{
    auto mark = timed ? juce::Time::getHighResolutionTicks() : 0;
    auto lap = [&] (DspTimes::Stage stage)
    {
        if (! timed) return;
        const auto t = juce::Time::getHighResolutionTicks();
        b.dspTimes.add (stage, t - mark);
        mark = t;
    };
    float* l = b.l.data();
    float* r = b.r.data();

    // Not heard (nothing takes its signal, or muted and faded out) and no view open: skip its effects.
    // The meter shows the level after the gates (they keep running); resuming fades in from silence (see processStrip).
    if ((! used || (b.mute->isOn() && b.lastGain == 0.0f)) && ! fxWatched (b))
    {
        b.fxIdle.store (true, std::memory_order_relaxed);
        const float fader = dbToGain (b.gain->get());
        pausedMeter (b, b.meter, l, r, n, b.mono->isOn(), b.fxPost->isOn(), fader, fader);
        b.meter.muted.store (b.mute->isOn(), std::memory_order_relaxed);
        std::memset (l, 0, (size_t) n * sizeof (float));
        std::memset (r, 0, (size_t) n * sizeof (float));
        b.lastGain = 0.0f;
        pauseFx (b, true);
        b.delay.process (l, r, n, delaySamples (busChannel (b.index)));
        lap (DspTimes::other);
        return;
    }
    b.fxIdle.store (false, std::memory_order_relaxed);

    // MONO first, then the effect chain (runFxChain) in the order the user set: before the fader (PRE, default) or
    // after it (POST, fx.post: e.g. a limiter that also catches the fader).
    if (b.mono->isOn())
    {
        juce::FloatVectorOperations::add (l, r, n);
        juce::FloatVectorOperations::multiply (l, 0.5f, n);
        std::memcpy (r, l, (size_t) n * sizeof (float));
    }
    auto runChain = [&]
    {
        lap (DspTimes::other);
        runFxChain (b, l, r, n, timed, true);
        mark = timed ? juce::Time::getHighResolutionTicks() : 0;
    };
    const bool post = b.fxPost->isOn();
    if (! post) runChain();

    const bool muted = b.mute->isOn();
    const float fader = dbToGain (b.gain->get());
    if (muted) // meter shows the level the bus would have (drawn grey)
        b.meter.push (dsp::peak (l, n) * fader, dsp::peak (r, n) * fader);
    b.meter.muted.store (muted, std::memory_order_relaxed);

    const float g = muted ? 0.0f : fader;
    dsp::applyRamp (l, n, b.lastGain, g);
    dsp::applyRamp (r, n, b.lastGain, g);
    b.lastGain = g;

    if (post) runChain();

    b.delay.process (l, r, n, delaySamples (busChannel (b.index)));

    if (! muted)
        b.meter.push (dsp::peak (l, n), dsp::peak (r, n));
    lap (DspTimes::other);
}
} // namespace hydra
