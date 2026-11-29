#pragma once
#include "Dsp.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

/** Reverb (26.11., wish of the user: "sounds good and is easy to use; research how to build it").

    Design (after the research of 26.11., see CLAUDE.md "Reverb"):
    - Input: low cut + high cut (2nd order each) and a pre-delay, all on the wet path only. The dry signal passes
      untouched (zero latency).
    - Diffuser (Geraint Luff / Signalsmith, "Let's write a reverb", 2021): 8 channels, 4 steps. Each step delays
      every channel by a different time (one random time inside each of 8 equal sub-ranges of the step's range),
      shuffles and flips the polarity of channels, then mixes them with an 8x8 Hadamard matrix. Each step multiplies
      the echo count by 8 (4096 echoes after 4 steps); step ranges double (1, 2, 4, 8 parts), which gives a smooth
      start and end of the build-up. The diffuser is energy preserving (a multichannel allpass): no metallic
      Schroeder-allpass colour.
    - Late tail: a feedback delay network (Jot / Chaigne 1991, Stautner / Puckette) of 8 lines (lengths spread
      exponentially over one octave), mixed with a Householder matrix (mixes less than Hadamard, which keeps long
      tails from clustering into eigentones; Luff). The decay per line is the classic g = 10^(-3 d / (RT60 fs)),
      frequency dependent (Jot's absorption filters) in three bands: bass (below ~250 Hz, the space's bass
      multiplier), mid (= DECAY) and highs (above a crossover set by TONE, a shorter decay).
    - Modulation (Valhalla DSP, Dattorro: every good reverb since the EMT 250 modulates): half of the loop delays
      move slowly (sine LFOs at unrelated rates, depth set by the space and MOTION), read with Hermite interpolation.
      Breaks up the resonances (modes) that make a long tail ring.
    - Output: early part = diffuser output (dense "early energy" like ValhallaRoom, not a few discrete taps),
      late part = two orthogonal sign combinations of the 8 lines (uncorrelated left / right: wide, mono
      compatible), WIDTH as M/S on the wet signal, MIX with the dry level kept up to 50 % (an insert, like
      FabFilter Pro-R / Valhalla).

    Spaces (character of the structure; DECAY is independent): Ambience (tiny, dense: depth without an audible tail),
    Room, Hall (slow build-up, longer bass), Plate (no early reflections, instant density, bright, chorused).
    Structural changes (space, size) blend every delay from its old to its new length (~20 ms, two reads mixed):
    no jump is written into the feedback lines, the tail goes on.
    Allocation only in prepare (about 1.2 MB at 48 kHz); process is allocation free and lock free. */
namespace hydra::dsp
{
struct ReverbSettings
{
    enum Space { ambience = 0, room, hall, plate, numSpaces };
    int space = hall;
    float decayS = 1.8f;         // RT60 of the mids
    float tone = 0.0f;           // -1 dark .. +1 bright (how fast the highs decay)
    float mix = 0.2f;            // 0..1: dry full up to 0.5, wet full from 0.5
    float preDelayMs = 10.0f;
    float size = 0.5f;           // 0..1, 0.5 = the space's usual size (x0.5 .. x2)
    float motion = 0.5f;         // 0..1 modulation, 0.5 = the space's usual
    float lowCutHz = 120.0f;     // wet only
    float highCutHz = 12000.0f;  // wet only
    float width = 1.0f;          // 0..1.5 of the wet signal
};

class Reverb
{
public:
    static constexpr int N = 8;          // channels of diffuser and feedback network
    static constexpr int kSteps = 4;     // diffusion steps
    static constexpr int kSub = 128;     // longest inner block (shorter if the shortest loop delay needs it)

    /** What a space is: delay ranges, levels, decay shape and modulation. */
    struct Recipe
    {
        float diffMs;      // total range of the diffuser (sum of the 4 steps: 1, 2, 4, 8 parts)
        float loopMs;      // shortest loop delay (the others up to 2x)
        float early;       // level of the diffuser output (early energy)
        float bassMult;    // RT60 below ~250 Hz relative to DECAY
        float hfRatio;     // RT60 above the crossover relative to DECAY at TONE 0
        float xoverHz;     // where the highs start at TONE 0
        float modMs;       // modulation depth at MOTION 0.5
        float modHz;       // modulation rate of the first modulated line
    };
    static const Recipe& recipe (int space) noexcept
    {
        static const Recipe r[ReverbSettings::numSpaces] = {
            // diff  loop  early bass  hf    xover  mod   rate
            { 16.0f, 12.0f, 0.85f, 1.00f, 0.55f, 5000.0f, 0.25f, 0.90f },   // Ambience
            { 32.0f, 22.0f, 0.55f, 1.10f, 0.50f, 4500.0f, 0.30f, 0.70f },   // Room
            { 85.0f, 58.0f, 0.30f, 1.30f, 0.45f, 4000.0f, 0.40f, 0.45f },   // Hall
            { 40.0f, 30.0f, 0.45f, 0.85f, 0.70f, 6500.0f, 0.65f, 0.85f },   // Plate
        };
        return r[juce::jlimit (0, (int) ReverbSettings::numSpaces - 1, space)];
    }
    static juce::StringArray spaceNames() { return { "Ambience", "Room", "Hall", "Plate" }; }
    static const char* spaceHint (int space) noexcept
    {
        static const char* h[] = { "a hint of space: depth without an audible tail (voice, close sounds)",
                                   "a small to medium room, natural and short",
                                   "a large concert hall: slow, smooth build-up and a long, warm tail",
                                   "the classic studio plate: dense at once, bright and shimmering (vocals, drums)" };
        return h[juce::jlimit (0, 3, space)];
    }

    /** RT60 of the highs relative to DECAY for a space and TONE (-1..1); the sound and the UI's picture use it. */
    static double highDecayRatio (int space, float tone) noexcept
    {
        return juce::jlimit (0.1, 1.0, recipe (space).hfRatio * std::pow (2.0, 1.4 * juce::jlimit (-1.0, 1.0, (double) tone)));
    }
    /** Size factor (x0.5 .. x2) for SIZE 0..1. */
    static double sizeFactor (float size) noexcept { return std::pow (2.0, (juce::jlimit (0.0f, 1.0f, size) - 0.5) * 2.0); }
    /** How long the diffuser spreads an impulse (ms): the build-up of the reverb. */
    static double buildUpMs (int space, float size) noexcept { return recipe (space).diffMs * sizeFactor (size); }

    /** Loudness calibration of the late tail (see process): wet RMS of steady noise at DECAY 2 s about -3 dB. */
    static constexpr float kLateCal = 0.64f;

    void prepare (double sampleRate)
    {
        sr = sampleRate;
        // Longest delays any setting can ask for (size x2, the octave spread of the loop, modulation at MOTION 1).
        float maxLoopMs = 0.0f, maxDiffMs = 0.0f;
        for (int s = 0; s < ReverbSettings::numSpaces; ++s)
        {
            maxLoopMs = juce::jmax (maxLoopMs, recipe (s).loopMs * 2.0f * 2.0f + recipe (s).modMs * 2.0f * 1.3f);
            maxDiffMs = juce::jmax (maxDiffMs, recipe (s).diffMs * 2.0f);
        }
        float maxModMs = 0.0f;
        for (int s = 0; s < ReverbSettings::numSpaces; ++s) maxModMs = juce::jmax (maxModMs, recipe (s).modMs * 2.0f * 1.3f);
        maxMod = (float) (maxModMs * 0.001 * sr);   // any space: the depth glides across a space change
        modGlide = (float) (1.0 / (0.05 * sr));
        auto pow2 = [] (int v) { int p = 64; while (p < v) p <<= 1; return p; };
        loopSize = pow2 (msToSamples (maxLoopMs) + kSub + 8);
        for (int s = 0; s < kSteps; ++s)
        {
            const float stepMs = maxDiffMs * (float) (1 << s) / 15.0f;
            diffSize[(size_t) s] = pow2 (msToSamples (stepMs) + kSub + 4);
            diffBuf[(size_t) s].assign ((size_t) (diffSize[(size_t) s] * N), 0.0f);
        }
        loopBuf.assign ((size_t) (loopSize * N), 0.0f);
        preSize = pow2 (msToSamples (kMaxPreDelayMs) + kSub + 8);
        preBuf.assign ((size_t) (preSize * 2), 0.0f);
        makeTables();
        configured = false;
        coefKey = filterKey = -1.0f;
        reset();
        dryG = 1.0f; wetG = 0.0f;
        xfLen = juce::jmax (64, (int) (0.02 * sr));
        xfLeft = 0;
        fresh = true;
    }

    /** The next process call starts from silence (cheap: the lines are cleared there, once). For a channel whose
        effects were paused: resuming must not play an old tail. */
    void restart() noexcept { fresh = true; dryG = 1.0f; wetG = 0.0f; }

    /** Clears every delay line and filter (the tail is gone). */
    void reset() noexcept
    {
        for (auto& b : diffBuf) std::fill (b.begin(), b.end(), 0.0f);
        std::fill (loopBuf.begin(), loopBuf.end(), 0.0f);
        std::fill (preBuf.begin(), preBuf.end(), 0.0f);
        for (auto& f : inFilter) f.reset();
        lpLo.fill (0.0f); lpHi.fill (0.0f); modCur.fill (0.0f);
        preCur = -1.0;
    }

    /** on = false fades the wet signal out (one short ramp) and then costs nothing; switching on again starts
        from silence (cleared lines). */
    void process (float* l, float* r, int n, const ReverbSettings& s, bool on) noexcept
    {
        if (sr <= 0.0 || loopBuf.empty()) return;
        const juce::ScopedNoDenormals noDenormals;   // the tail decays into denormals (also on the export thread)
        const float m = juce::jlimit (0.0f, 1.0f, s.mix);
        const float dryT = on ? juce::jmin (1.0f, 2.0f * (1.0f - m)) : 1.0f;
        const float wetT = on ? juce::jmin (1.0f, 2.0f * m) : 0.0f;
        if (! on && wetG <= 0.0f && dryG >= 1.0f)
        {
            fresh = true;   // next time on: start from silence
            return;
        }
        if (on && fresh)
        {
            reset();
            fresh = false;
            configure (s, false);   // directly: nothing to blend
        }
        if (! configured) configure (s, false);
        updateFilters (s);
        updateDecay (s);

        const float preT = (float) juce::jlimit (0.0, (double) (preSize - kSub - 4), s.preDelayMs * 0.001 * sr);
        if (preCur < 0.0) preCur = preT;
        const float width = juce::jlimit (0.0f, 1.5f, s.width);
        const float rampStep = 1.0f / (float) juce::jmax (1, n);
        const float dStep = (dryT - dryG) * rampStep, wStep = (wetT - wetG) * rampStep;

        for (int pos = 0; pos < n;)
        {
            // A new space / size: every delay blends from its old to its new length (no jump is written into the
            // feedback lines, the tail goes on). A further change waits until the blend is done (~20 ms).
            if (xfLeft <= 0 && structKey (s) != appliedKey)
            {
                configure (s, true);
                updateDecay (s);
            }
            const int len = juce::jmin (sub, n - pos);
            const float a0 = xfLeft > 0 ? 1.0f - (float) xfLeft / (float) xfLen : 1.0f;
            const float a1 = xfLeft > 0 ? 1.0f - (float) juce::jmax (0, xfLeft - len) / (float) xfLen : 1.0f;
            // Early and late levels glide per inner block (a space change changes the early level).
            const float earlyT = recipe (applied.space).early * 2.0f;   // x sqrt (N / 2): one diffuser channel at input level
            const float eStep = (earlyT - earlyCur) / (float) len, lStep = (lateGain - lateCur) / (float) len;
            float* L = l + pos;
            float* R = r + pos;

            // Wet input: filters (wet only), pre-delay.
            std::copy (L, L + len, inL.data());
            std::copy (R, R + len, inR.data());
            if (! on) { std::fill (inL.begin(), inL.begin() + len, 0.0f); std::fill (inR.begin(), inR.begin() + len, 0.0f); }
            {
                const BiquadLane lanesL[2] = { { &inFilter[0].c, &inFilter[0].z1[0], &inFilter[0].z2[0] },
                                               { &inFilter[1].c, &inFilter[1].z1[0], &inFilter[1].z2[0] } };
                const BiquadLane lanesR[2] = { { &inFilter[0].c, &inFilter[0].z1[1], &inFilter[0].z2[1] },
                                               { &inFilter[1].c, &inFilter[1].z1[1], &inFilter[1].z2[1] } };
                runBiquads (inL.data(), inR.data(), len, lanesL, 2, lanesR, 2);
            }
            preDelay (len, preT);

            // Diffuser: input on 8 channels (left on 0..3, right on 4..7, 1/2 each: energy kept).
            for (int c = 0; c < N; ++c)
            {
                const float* src = c < N / 2 ? inL.data() : inR.data();
                float* x = chan (xa, c);
                for (int i = 0; i < len; ++i) x[i] = 0.5f * src[i];
            }
            diffuse (len, a0, a1);

            // Feedback network: reads, absorption, Householder, writes (diffuser output added).
            runLoop (len, a0, a1);
            if (xfLeft > 0 && (xfLeft -= len) <= 0) sub = subNext;   // blend done: only the new lengths count

            // Output.
            const float* e0 = chan (xa, 0);
            const float* e1 = chan (xa, 1);
            for (int i = 0; i < len; ++i)
            {
                float yl = 0.0f, yr = 0.0f;
                for (int c = 0; c < N; ++c)
                {
                    const float v = chan (ya, c)[i];
                    yl += kSignL[c] * v;
                    yr += kSignR[c] * v;
                }
                earlyCur += eStep; lateCur += lStep;
                float wl = earlyCur * e0[i] + lateCur * yl;
                float wr = earlyCur * e1[i] + lateCur * yr;
                if (width != 1.0f)
                {
                    const float mid = 0.5f * (wl + wr), side = 0.5f * (wl - wr) * width;
                    wl = mid + side; wr = mid - side;
                }
                dryG += dStep; wetG += wStep;
                L[i] = dryG * L[i] + wetG * wl;
                R[i] = dryG * R[i] + wetG * wr;
            }
            earlyCur = earlyT; lateCur = lateGain;
            pos += len;
        }
        dryG = dryT; wetG = wetT;
    }

    /** Frequency response (dB, 0 = the mid gain) of a line's absorption filter: for tests. */
    double absorptionDb (int line, double hz) const
    {
        const double w = juce::MathConstants<double>::twoPi * hz / sr;
        const std::complex<double> z1 = std::polar (1.0, -w);
        auto onePole = [&] (double a) { return a / (1.0 - (1.0 - a) * z1); };
        const auto c = (size_t) line;
        const auto lo = onePole (aLo), hl = onePole (aHi);
        const auto h = (double) gMid[c] + (double) (gLow[c] - gMid[c]) * lo + (double) (gHigh[c] - gMid[c]) * (1.0 - hl);
        return 20.0 * std::log10 (std::abs (h) + 1e-30);
    }
    int loopDelay (int line) const noexcept { return loopD[(size_t) line]; }
    double getSampleRate() const noexcept { return sr; }

private:
    static constexpr float kMaxPreDelayMs = 250.0f;
    static constexpr float kSignL[N] = { 1, -1, 1, -1, 1, -1, 1, -1 };   // rows 1 and 2 of the 8x8 Hadamard matrix:
    static constexpr float kSignR[N] = { 1, 1, -1, -1, 1, 1, -1, -1 };   // orthogonal to each other and to the all-ones
    // (Householder) direction.
    static constexpr int kMods = N;   // every line moves (4 of 8 left the small spaces ringing more; tests)
    static constexpr int kModLines[kMods] = { 0, 1, 2, 3, 4, 5, 6, 7 };
    static constexpr float kModRate[kMods] = { 1.0f, 1.37f, 0.71f, 1.83f, 0.53f, 1.19f, 0.87f, 1.61f };   // unrelated LFO rates
    static constexpr float kModDepth[kMods] = { 1.0f, 0.8f, 1.2f, 0.9f, 1.1f, 0.7f, 1.0f, 0.85f };

    int msToSamples (float ms) const noexcept { return (int) std::ceil (ms * 0.001 * sr); }
    float* chan (std::array<float, N * kSub>& a, int c) noexcept { return a.data() + c * kSub; }

    static float structKey (const ReverbSettings& s) noexcept
    {
        return (float) juce::jlimit (0, 3, s.space) * 10.0f + juce::jlimit (0.0f, 1.0f, s.size);
    }

    /** Deterministic "random" numbers (fixed seed): delay positions, shuffles, polarity flips. */
    void makeTables()
    {
        uint32_t seed = 0x5eed1234u;
        auto next = [&seed] { seed = seed * 1664525u + 1013904223u; return (float) (seed >> 8) / 16777216.0f; };
        for (int s = 0; s < kSteps; ++s)
        {
            std::array<int, N> p {};
            for (int c = 0; c < N; ++c) p[(size_t) c] = c;
            for (int c = N - 1; c > 0; --c) std::swap (p[(size_t) c], p[(size_t) juce::jmin (c, (int) (next() * (float) (c + 1)))]);
            perm[(size_t) s] = p;
            int neg = 0;
            for (int c = 0; c < N; ++c)
            {
                const bool f = next() < 0.5f;
                flip[(size_t) s][(size_t) c] = f ? -1.0f : 1.0f;
                neg += f ? 1 : 0;
            }
            if (neg == 0 || neg == N) flip[(size_t) s][0] = -flip[(size_t) s][0];
            for (int c = 0; c < N; ++c) diffPos[(size_t) s][(size_t) c] = ((float) c + 0.1f + 0.8f * next()) / (float) N;
        }
        for (int c = 0; c < N; ++c) loopPos[(size_t) c] = ((float) c + 0.15f + 0.7f * next()) / (float) N;
    }

    /** Delay lengths for a space and size. The lines keep their content; blend: the reads glide from the old to the
        new lengths over xfLen samples (two reads mixed), so nothing jumps. */
    void configure (const ReverbSettings& s, bool blend)
    {
        oldDiffD = diffD;
        oldLoopD = loopD;
        const int oldMin = *std::min_element (loopD.begin(), loopD.end());
        const int oldSub = sub;
        applied = s;
        applied.space = juce::jlimit (0, 3, s.space);
        appliedKey = structKey (s);
        configured = true;
        const auto& rc = recipe (applied.space);
        const double sizeMul = sizeFactor (s.size);
        for (int st = 0; st < kSteps; ++st)
        {
            const double range = rc.diffMs * sizeMul * (double) (1 << st) / 15.0 * 0.001 * sr;
            for (int c = 0; c < N; ++c)
                diffD[(size_t) st][(size_t) c] = juce::jlimit (0, diffSize[(size_t) st] - kSub - 2, (int) std::round (range * diffPos[(size_t) st][(size_t) c]));
        }
        // Loop: lengths spread exponentially over one octave, all different.
        const double base = rc.loopMs * sizeMul * 0.001 * sr;
        int minD = 1 << 30;
        for (int c = 0; c < N; ++c)
        {
            int d = (int) std::round (base * std::pow (2.0, (double) loopPos[(size_t) c]));
            for (int o = 0; o < c; ++o) if (loopD[(size_t) o] == d) ++d;
            loopD[(size_t) c] = juce::jlimit (16, loopSize - kSub - 8, d);
            minD = juce::jmin (minD, loopD[(size_t) c]);
        }
        // Inner block: every read of a block must come from samples written before it (feedback), Hermite needs 2 more.
        subNext = juce::jlimit (8, kSub, minD - (int) std::ceil (maxMod) - 4);
        if (blend)
        {
            // While blending, the old lengths are read too (with the new modulation).
            sub = juce::jlimit (8, kSub, juce::jmin (oldSub, subNext, oldMin - (int) std::ceil (maxMod) - 4));
            xfLeft = xfLen;
        }
        else
        {
            sub = subNext;
            xfLeft = 0;
            earlyCur = recipe (applied.space).early * 2.0f;
        }
        coefKey = -1.0f;   // decay gains depend on the lengths
    }

    void updateFilters (const ReverbSettings& s) noexcept
    {
        const float key = s.lowCutHz * 100000.0f + s.highCutHz;
        if (key == filterKey) return;
        filterKey = key;
        inFilter[0].c = BiquadCoeffs::make (BiquadCoeffs::Type::LowCut, sr, juce::jlimit (10.0f, 2000.0f, s.lowCutHz), 0.7071, 0.0);
        inFilter[1].c = BiquadCoeffs::make (BiquadCoeffs::Type::HighCut, sr, juce::jlimit (1000.0f, 20000.0f, s.highCutHz), 0.7071, 0.0);
    }

    void updateDecay (const ReverbSettings& s) noexcept
    {
        const float key = juce::jlimit (0.1f, 30.0f, s.decayS) * 1000.0f + (s.tone + 2.0f) * 7.0f + s.motion * 0.37f;
        if (key == coefKey) return;
        coefKey = key;
        const auto& rc = recipe (applied.space);
        const double t = juce::jlimit (-1.0f, 1.0f, s.tone);
        const double rtMid = juce::jlimit (0.1f, 30.0f, s.decayS);
        const double rtLow = rtMid * rc.bassMult;
        const double rtHigh = rtMid * highDecayRatio (applied.space, (float) t);
        const double xover = juce::jlimit (1000.0, sr * 0.4, rc.xoverHz * std::pow (2.0, 0.7 * t));
        aLo = (float) (1.0 - std::exp (-juce::MathConstants<double>::twoPi * 250.0 / sr));
        aHi = (float) (1.0 - std::exp (-juce::MathConstants<double>::twoPi * xover / sr));
        double g2 = 0.0;
        for (int c = 0; c < N; ++c)
        {
            const double d = loopD[(size_t) c];
            auto g = [&] (double rt) { return std::pow (10.0, -3.0 * d / (rt * sr)); };
            gLow[(size_t) c] = (float) g (rtLow);
            gMid[(size_t) c] = (float) g (rtMid);
            gHigh[(size_t) c] = (float) g (rtHigh);
            g2 += (double) gMid[(size_t) c] * gMid[(size_t) c];
        }
        g2 /= N;
        // Total energy of the late tail is E_in / (1 - g^2) (orthogonal mixing): normalised to grow only with
        // DECAY^0.5 (longer = louder, but not 10x for 10x the time), so MIX means about the same at any decay.
        lateGain = kLateCal * (float) std::sqrt (1.0 - g2) * (float) std::pow (rtMid, 0.25);
        // Modulation: depth from the space and MOTION (0.5 = the space's usual).
        const double depth = rc.modMs * 2.0 * juce::jlimit (0.0f, 1.0f, s.motion) * 0.001 * sr;
        for (int k = 0; k < kMods; ++k)
        {
            modDepth[(size_t) k] = (float) juce::jmin ((double) maxMod, depth * kModDepth[k]);
            modInc[(size_t) k] = juce::MathConstants<double>::twoPi * rc.modHz * kModRate[k] / sr;
        }
    }

    void preDelay (int len, float target) noexcept
    {
        // Glides to a new time (~60 ms) instead of jumping (no click while turning the knob).
        const double glide = 1.0 - std::exp (-1.0 / (0.06 * sr));
        const int mask = preSize - 1;
        float* bl = preBuf.data();
        float* br = preBuf.data() + preSize;
        for (int i = 0; i < len; ++i)
        {
            const int w = (int) (preW & (uint32_t) mask);
            bl[w] = inL[(size_t) i];
            br[w] = inR[(size_t) i];
            preCur += (target - preCur) * glide;
            const double p = (double) preW - preCur;
            const double fl = std::floor (p);
            const float t = (float) (p - fl);
            const int i0 = (int) ((int64_t) fl & mask), i1 = (i0 + 1) & mask;
            inL[(size_t) i] = bl[i0] + t * (bl[i1] - bl[i0]);
            inR[(size_t) i] = br[i0] + t * (br[i1] - br[i0]);
            ++preW;
        }
    }

    /** 8x8 Hadamard (fast butterflies), scaled by 1 / sqrt (8): orthogonal, energy preserving. */
    static void hadamard (float* a, int len) noexcept
    {
        for (int h = 1; h < N; h <<= 1)
            for (int j = 0; j < N; j += 2 * h)
                for (int q = j; q < j + h; ++q)
                {
                    float* x = a + q * kSub;
                    float* y = a + (q + h) * kSub;
                    for (int i = 0; i < len; ++i)
                    {
                        const float u = x[i], v = y[i];
                        x[i] = u + v;
                        y[i] = u - v;
                    }
                }
        constexpr float scale = 0.35355339f;
        for (int c = 0; c < N; ++c)
        {
            float* x = a + c * kSub;
            for (int i = 0; i < len; ++i) x[i] *= scale;
        }
    }

    /** xa -> 4 steps (delay, shuffle + polarity, Hadamard) -> xa (an even number of steps: the result ends in xa). */
    void diffuse (int len, float a0, float a1) noexcept
    {
        static_assert (kSteps % 2 == 0, "the diffuser's result has to end in xa");
        const bool blend = a0 < 1.0f;
        const float da = (a1 - a0) / (float) len;
        float* cur = xa.data();
        float* nxt = tmp.data();
        for (int st = 0; st < kSteps; ++st)
        {
            const auto s = (size_t) st;
            const int size = diffSize[s];
            const auto mask = (uint32_t) (size - 1);
            float* buf = diffBuf[s].data();
            const uint32_t w0 = diffW[s];
            for (int c = 0; c < N; ++c)
            {
                float* line = buf + c * size;
                const float* x = cur + c * kSub;
                for (int i = 0; i < len; ++i) line[(w0 + (uint32_t) i) & mask] = x[i];
            }
            for (int c = 0; c < N; ++c)
            {
                const float* line = buf + c * size;
                float* dst = nxt + perm[s][(size_t) c] * kSub;
                const float sign = flip[s][(size_t) c];
                const uint32_t r0 = w0 - (uint32_t) diffD[s][(size_t) c];
                if (! blend)
                {
                    for (int i = 0; i < len; ++i) dst[i] = sign * line[(r0 + (uint32_t) i) & mask];
                }
                else
                {
                    const uint32_t q0 = w0 - (uint32_t) oldDiffD[s][(size_t) c];
                    for (int i = 0; i < len; ++i)
                    {
                        const float o = line[(q0 + (uint32_t) i) & mask];
                        dst[i] = sign * (o + (a0 + da * (float) i) * (line[(r0 + (uint32_t) i) & mask] - o));
                    }
                }
            }
            diffW[s] = w0 + (uint32_t) len;
            hadamard (nxt, len);
            std::swap (cur, nxt);
        }
    }

    /** Hermite (4-point, 3rd order) read at a fractional position: smooth enough for a moving delay. */
    static float hermite (const float* line, int mask, double p) noexcept
    {
        const double fl = std::floor (p);
        const float t = (float) (p - fl);
        const int i1 = (int) ((int64_t) fl & mask);
        const float x0 = line[(i1 - 1) & mask], x1 = line[i1], x2 = line[(i1 + 1) & mask], x3 = line[(i1 + 2) & mask];
        const float c1 = 0.5f * (x2 - x0);
        const float c2 = x0 - 2.5f * x1 + 2.0f * x2 - 0.5f * x3;
        const float c3 = 0.5f * (x3 - x0) + 1.5f * (x1 - x2);
        return ((c3 * t + c2) * t + c1) * t + x1;
    }

    void runLoop (int len, float a0, float a1) noexcept
    {
        const int mask = loopSize - 1;
        float* buf = loopBuf.data();
        const bool blend = a0 < 1.0f;
        const float da = (a1 - a0) / (float) len;
        // Reads (all from before this block: sub <= shortest delay).
        int mod = 0;
        for (int c = 0; c < N; ++c)
        {
            const auto cc = (size_t) c;
            const float* line = buf + c * loopSize;
            float* y = chan (ya, c);
            if (mod < kMods && kModLines[mod] == c && (modDepth[(size_t) mod] > 0.0f || modCur[(size_t) mod] > 0.0f))
            {
                // The depth glides (~50 ms) to a new value: a jump of the read position would be a click that stays
                // in the feedback lines.
                const auto k = (size_t) mod;
                const double m0 = modCur[k] * std::sin (modPhase[k]);
                modPhase[k] += modInc[k] * len;
                if (modPhase[k] > juce::MathConstants<double>::twoPi) modPhase[k] -= juce::MathConstants<double>::twoPi;
                modCur[k] += (modDepth[k] - modCur[k]) * juce::jmin (1.0f, (float) len * modGlide);
                if (std::abs (modCur[k] - modDepth[k]) < 1.0e-4f) modCur[k] = modDepth[k];
                const double m1 = modCur[k] * std::sin (modPhase[k]);
                const double dm = (m1 - m0) / len;
                for (int i = 0; i < len; ++i)
                {
                    const double p = (double) (loopW + (uint32_t) i) + (m0 + dm * i);
                    const float v = hermite (line, mask, p - loopD[cc]);
                    y[i] = blend ? hermite (line, mask, p - oldLoopD[cc]) * (1.0f - (a0 + da * (float) i)) + v * (a0 + da * (float) i) : v;
                }
            }
            else
            {
                const uint32_t r0 = loopW - (uint32_t) loopD[cc];
                if (! blend)
                {
                    for (int i = 0; i < len; ++i) y[i] = line[(r0 + (uint32_t) i) & (uint32_t) mask];
                }
                else
                {
                    const uint32_t q0 = loopW - (uint32_t) oldLoopD[cc];
                    for (int i = 0; i < len; ++i)
                    {
                        const float o = line[(q0 + (uint32_t) i) & (uint32_t) mask];
                        y[i] = o + (a0 + da * (float) i) * (line[(r0 + (uint32_t) i) & (uint32_t) mask] - o);
                    }
                }
            }
            if (mod < kMods && kModLines[mod] == c) ++mod;
        }
        // Absorption (3 bands: lo = one-pole low pass at 250 Hz, hi = above the crossover, mid = the rest).
        for (int c = 0; c < N; ++c)
        {
            const auto cc = (size_t) c;
            const float* y = chan (ya, c);
            float* z = chan (tmp, c);
            const float gm = gMid[cc], dl = gLow[cc] - gm, dh = gHigh[cc] - gm;
            float lo = lpLo[cc], hl = lpHi[cc];
            const float al = aLo, ah = aHi;
            for (int i = 0; i < len; ++i)
            {
                const float v = y[i];
                lo += al * (v - lo);
                hl += ah * (v - hl);
                z[i] = gm * v + dl * lo + dh * (v - hl);
            }
            lpLo[cc] = lo; lpHi[cc] = hl;
        }
        // Householder (I - 2/N 11^T) and write back with the diffuser output.
        std::array<float, kSub> sum {};
        for (int c = 0; c < N; ++c)
        {
            const float* z = chan (tmp, c);
            for (int i = 0; i < len; ++i) sum[(size_t) i] += z[i];
        }
        for (int c = 0; c < N; ++c)
        {
            float* line = buf + c * loopSize;
            const float* z = chan (tmp, c);
            const float* x = chan (xa, c);
            for (int i = 0; i < len; ++i) line[(loopW + (uint32_t) i) & (uint32_t) mask] = z[i] - 0.25f * sum[(size_t) i] + x[i];
        }
        loopW += (uint32_t) len;
    }

    double sr = 0.0;
    // Diffuser
    std::array<std::vector<float>, kSteps> diffBuf;
    std::array<int, kSteps> diffSize {};
    std::array<uint32_t, kSteps> diffW {};
    std::array<std::array<int, N>, kSteps> diffD {}, perm {};
    std::array<std::array<float, N>, kSteps> flip {}, diffPos {};
    // Loop
    std::vector<float> loopBuf;
    int loopSize = 0;
    uint32_t loopW = 0;
    std::array<int, N> loopD {};
    std::array<float, N> loopPos {}, gLow {}, gMid {}, gHigh {}, lpLo {}, lpHi {};
    float aLo = 0.0f, aHi = 0.0f, lateGain = 0.0f, maxMod = 0.0f;
    std::array<float, kMods> modDepth {}, modCur {};
    float modGlide = 0.0f;
    std::array<double, kMods> modInc {}, modPhase { 0.0, 1.7, 3.1, 4.6, 0.8, 2.4, 3.9, 5.5 };
    int sub = kSub;
    // Input
    std::array<StereoBiquad, 2> inFilter;
    std::vector<float> preBuf;
    int preSize = 0;
    uint32_t preW = 0;
    double preCur = -1.0;
    // Scratch
    std::array<float, kSub> inL {}, inR {};
    std::array<float, N * kSub> xa {}, tmp {}, ya {};
    // State
    ReverbSettings applied;
    float appliedKey = -1.0f, coefKey = -1.0f, filterKey = -1.0f;
    bool configured = false, fresh = true;
    float dryG = 1.0f, wetG = 0.0f, earlyCur = 0.0f, lateCur = 0.0f;
    // Blend of a space / size change
    std::array<std::array<int, N>, kSteps> oldDiffD {};
    std::array<int, N> oldLoopD {};
    int xfLen = 960, xfLeft = 0, subNext = kSub;
};
} // namespace hydra::dsp
