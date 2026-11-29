#pragma once
#include "Dsp.h"

/** De-Esser (27.11., wish of the user: "like FabFilter Pro-DS, only what is needed, studio quality").

    How it works (research 26.11.: Pro-DS manual / product page, iZotope Nectar, Slate / Sound on Sound vocal chains,
    split- vs wide-band guides):
    - Detection listens to the sibilance band (LOW .. HIGH, default 5-12 kHz: high pass 24 dB/oct + low pass 12 dB/oct).
      Its peak level against THRESHOLD gives the reduction (soft knee, 4:1, at most RANGE dB).
    - SINGLE VOCAL (default, like Pro-DS's mode for one voice): the reduction only happens while the band is loud
      compared to the body of the voice below LOW. An "s" has most of its energy up there, a bright vowel or an "ee" has
      far more below: so open vowels are never dulled, whatever the level (the cause of the typical "lisp" of simple
      de-essers). ALLROUND: the band level alone decides (classic de-esser, also for instruments or mixes).
    - SPLIT (default): only the band is turned down. Regalia-Mitra structure y = ((1 + g) x + (1 - g) A x) / 2 with a
      second-order allpass A centred in the band: bit-exact x while nothing is reduced, an exact band cut with g at
      its centre otherwise, and never a boost anywhere (|y| <= |x| per frequency): no bump at the band edges like
      x - (1 - g) highpass(x) would have. WIDE: the whole signal is turned down (gentler, more "analogue").
    - Timing without knobs (like Pro-DS): peak detector, reduction attack 0.4 ms / release 35 ms (50 ms reached into the next
      vowel: its start was dulled, the typical lisp). LOOKAHEAD (0 = off,
      the default: zero latency) delays the audio by up to 3 ms so the reduction is in place when the "s" starts.
    - AUDITION: only what is removed is heard (x - y).
    - Stereo: linked (one reduction for both channels) or each channel on its own.
    No allocation after construction: the lookahead buffer (3 ms up to 192 kHz, 2.6 ms at 384 kHz) is made once on the heap,
    so an Engine (several in the tests live on the stack) does not grow by it. */
namespace hydra::dsp
{
struct DeEsserSettings
{
    enum Mode { singleVocal = 0, allround = 1 };
    float thresholdDb = -30.0f;   // level of the sibilance band (peak, dBFS) where the reduction starts
    float rangeDb = 6.0f;         // at most this much reduction
    int mode = singleVocal;
    bool split = true;            // false: wide band
    float lowHz = 5000.0f, highHz = 12000.0f;
    float lookaheadMs = 0.0f;     // 0..3
    bool link = true;
    bool audition = false;
};

/** What the window's waveform shows: one column per ~10 ms (written by the audio thread only while a view is open). */
struct DeEsserScope
{
    static constexpr int kCols = 512;   // ~5 s
    enum Field { in = 0, removed, gr, level, numFields };
    std::array<std::atomic<float>, (size_t) kCols * numFields> cols {};
    std::atomic<uint32_t> written { 0 };   // columns written so far (wraps)
    std::atomic<int> views { 0 };
    float get (uint32_t col, Field f) const noexcept { return cols[(size_t) (col % kCols) * numFields + f].load (std::memory_order_relaxed); }
};

class DeEsser
{
public:
    static constexpr float kMaxLookaheadMs = 3.0f;

    DeEsser() : delay (std::make_unique<Delay>()) {}

    void prepare (double sampleRate)
    {
        sr = sampleRate;
        grAttack = coef (0.4);
        grRelease = coef (35.0);
        sibRelease = coef (4.0);
        bodyRelease = coef (15.0);
        colLen = juce::jmax (1, (int) std::lround (0.01 * sr));
        cached = {};
        cachedValid = false;
        reset();
    }

    /** Back to silence (no old audio in the lookahead, no reduction). Clears only states: the filter coefficients stay
        (until 27.11. they were wiped too while the cache said "computed": after the first reset, i.e. switching on
        again, unmute or a paused chain, every filter passed everything and the de-esser did nothing). */
    void reset() noexcept
    {
        for (auto& c : ch)
        {
            for (auto* b : { &c.hp1, &c.hp2, &c.lp, &c.body, &c.allpass }) b->z1 = b->z2 = 0.0;
            c.sibEnv = c.bodyEnv = c.gr = 0.0f;
        }
        for (auto& b : *delay) b.fill (0.0f);
        write = 0;
        delayNow = delayOld = -1;
        fadeLeft = 0;
        acc = {};
        accPos = 0;
    }

    int latencySamples() const noexcept { return juce::jmax (0, delayNow); }
    static int latencyFor (float ms, double sr) noexcept
    {
        return juce::jlimit (0, kDelaySize - 1, (int) std::lround (juce::jlimit (0.0f, kMaxLookaheadMs, ms) * 0.001 * sr));
    }

    /** Largest reduction of the last block (dB, positive) and the band level (peak dBFS), for the meters. */
    float lastGr = 0.0f, lastLevelDb = -120.0f;

    void process (float* l, float* r, int n, const DeEsserSettings& s, DeEsserScope* scope = nullptr) noexcept
    {
        if (n <= 0) return;
        updateFilters (s);
        const int want = latencyFor (s.lookaheadMs, sr);
        if (delayNow < 0) { delayNow = want; delayOld = want; }
        else if (want != delayNow && fadeLeft == 0) { delayOld = delayNow; delayNow = want; fadeLeft = kFade; }
        // With lookahead the reduction may come in more smoothly: it has the time.
        const float attack = delayNow > 0 ? coef (juce::jmax (0.4, 1000.0 * delayNow / sr / 3.0)) : grAttack;

        const float thr = s.thresholdDb;
        const float range = juce::jlimit (0.0f, 40.0f, s.rangeDb);
        const float kneeStart = std::exp2 ((thr - 0.5f * kKnee) * kDbToLog2);
        const bool single = s.mode == DeEsserSettings::singleVocal;
        const bool watched = scope != nullptr && scope->views.load (std::memory_order_relaxed) > 0;
        float* io[2] = { l, r };
        float maxGr = 0.0f, maxLevel = 0.0f;

        for (int i = 0; i < n; ++i)
        {
            // Detection on the undelayed input.
            float sib[2], body[2], x[2] = { l[i], r[i] };
            for (int c = 0; c < 2; ++c)
            {
                auto& st = ch[c];
                const double b = st.lp.run (st.hp2.run (st.hp1.run (x[c])));
                const float ab = (float) std::abs (b);
                st.sibEnv = ab > st.sibEnv ? ab : st.sibEnv * sibRelease;
                const float av = (float) std::abs (st.body.run (x[c]));
                st.bodyEnv = av > st.bodyEnv ? av : st.bodyEnv * bodyRelease;
                sib[c] = st.sibEnv; body[c] = st.bodyEnv;
            }
            float target[2];
            if (s.link)
            {
                const float t = targetGr (juce::jmax (sib[0], sib[1]), juce::jmax (body[0], body[1]), thr, range, kneeStart, single);
                target[0] = target[1] = t;
            }
            else
                for (int c = 0; c < 2; ++c) target[c] = targetGr (sib[c], body[c], thr, range, kneeStart, single);
            maxLevel = juce::jmax (maxLevel, sib[0], sib[1]);

            // The audio, delayed by the lookahead (crossfading old -> new delay when it changed).
            auto& dl = *delay;
            for (int c = 0; c < 2; ++c) dl[(size_t) c][(size_t) write] = x[c];
            float xd[2];
            for (int c = 0; c < 2; ++c)
            {
                const auto& buf = dl[(size_t) c];
                const float now = buf[(size_t) ((write - delayNow) & kMask)];
                if (fadeLeft > 0)
                {
                    const float old = buf[(size_t) ((write - delayOld) & kMask)];
                    const float t = (float) fadeLeft / (float) kFade;
                    xd[c] = now + (old - now) * t;
                }
                else xd[c] = now;
            }
            if (fadeLeft > 0) --fadeLeft;
            write = (write + 1) & kMask;

            for (int c = 0; c < 2; ++c)
            {
                auto& st = ch[c];
                const float tg = target[c];
                st.gr = tg + (tg > st.gr ? attack : grRelease) * (st.gr - tg);
                if (st.gr < 1.0e-5f) st.gr = 0.0f;
                const double a = st.allpass.run (xd[c]);   // always runs: no step in its state when the reduction starts
                float y = xd[c];
                if (st.gr > 0.0f)
                {
                    const double g = (double) std::exp2 (-st.gr * kDbToLog2);
                    y = s.split ? (float) (0.5 * ((1.0 + g) * xd[c] + (1.0 - g) * a)) : (float) (g * xd[c]);
                }
                const float removed = xd[c] - y;
                io[c][i] = s.audition ? removed : y;
                maxGr = juce::jmax (maxGr, st.gr);
                if (watched)
                {
                    acc.in = juce::jmax (acc.in, std::abs (xd[c]));
                    acc.removed = juce::jmax (acc.removed, std::abs (removed));
                    acc.gr = juce::jmax (acc.gr, st.gr);
                }
            }
            if (watched)
            {
                acc.level = juce::jmax (acc.level, juce::jmax (sib[0], sib[1]));
                if (++accPos >= colLen) pushColumn (*scope);
            }
        }
        // A NaN / inf that got in (from a plugin or a driver) would stick in the envelopes and filters and silently stop
        // the de-esser for good (NaN compares false everywhere): start again from silence instead.
        double sum = 0.0;
        for (const auto& c : ch) sum += (double) c.sibEnv + c.bodyEnv + c.gr + c.hp1.z1 + c.hp2.z1 + c.lp.z1 + c.body.z1 + c.allpass.z1;
        if (! std::isfinite (sum)) { reset(); maxGr = 0.0f; maxLevel = 0.0f; }
        lastGr = maxGr;
        lastLevelDb = gainToDb (maxLevel);
    }

    /** The cut of the split band at its centre and elsewhere, for a reduction of grDb (drawing). */
    double splitDb (double freq, float grDb) const noexcept
    {
        const double g = std::exp2 (-grDb * kDbToLog2);
        const std::complex<double> z = std::polar (1.0, -juce::MathConstants<double>::twoPi * freq / sr);
        const auto& c = ch[0].allpass.c;
        const auto A = (c.b0 + c.b1 * z + c.b2 * z * z) / (1.0 + c.a1 * z + c.a2 * z * z);
        return 20.0 * std::log10 (std::abs (0.5 * ((1.0 + g) + (1.0 - g) * A)) + 1.0e-12);
    }

private:
    static constexpr float kDbToLog2 = 0.16609640474f;   // log2 (10) / 20
    static constexpr float kLog2ToDb = 6.0205999133f;
    static constexpr float kKnee = 6.0f, kSlope = 0.75f;  // 4:1
    // Single vocal: no reduction while the band is more than 12 dB below the body, full from 3 dB below.
    static constexpr float kRelLo = -12.0f, kRelHi = -3.0f;
    static constexpr int kDelaySize = 1024, kMask = kDelaySize - 1, kFade = 256;

    struct Bq
    {
        BiquadCoeffs c;
        double z1 = 0, z2 = 0;
        double run (double x) noexcept
        {
            const double y = c.b0 * x + z1;
            z1 = c.b1 * x - c.a1 * y + z2;
            z2 = c.b2 * x - c.a2 * y;
            return y;
        }
    };
    struct Channel
    {
        Bq hp1, hp2, lp, body, allpass;
        float sibEnv = 0, bodyEnv = 0, gr = 0;
    };

    float coef (double ms) const noexcept { return (float) std::exp (-1.0 / (juce::jmax (0.01, ms) * 0.001 * sr)); }

    float targetGr (float sib, float body, float thr, float range, float kneeStart, bool single) const noexcept
    {
        if (sib <= kneeStart || sib < 1.0e-7f) return 0.0f;
        const float sDb = std::log2 (sib) * kLog2ToDb;
        const float over = sDb - thr;
        float gr;
        if (over >= 0.5f * kKnee) gr = kSlope * over;
        else { const float t = over + 0.5f * kKnee; gr = kSlope * t * t / (2.0f * kKnee); }
        gr = juce::jmin (gr, range);
        if (single)
        {
            const float rel = sDb - std::log2 (juce::jmax (body, 1.0e-7f)) * kLog2ToDb;
            const float w = juce::jlimit (0.0f, 1.0f, (rel - kRelLo) / (kRelHi - kRelLo));
            gr *= w * w * (3.0f - 2.0f * w);   // smoothstep: no edge when an "s" grows out of a vowel
        }
        return gr;
    }

    void updateFilters (const DeEsserSettings& s) noexcept
    {
        const float lo = juce::jlimit (1000.0f, (float) (0.4 * sr), s.lowHz);
        const float hi = juce::jlimit (lo * 1.2f, (float) (0.45 * sr), s.highHz);
        if (cachedValid && cached.lowHz == lo && cached.highHz == hi) return;
        cached.lowHz = lo; cached.highHz = hi; cachedValid = true;
        using T = BiquadCoeffs::Type;
        const auto hp = BiquadCoeffs::make (T::LowCut, sr, lo, 0.7071, 0.0);
        const auto lp = BiquadCoeffs::make (T::HighCut, sr, hi, 0.7071, 0.0);
        const auto body = BiquadCoeffs::make (T::HighCut, sr, lo, 0.7071, 0.0);
        // Regalia-Mitra allpass: -3 dB edges of (1 - A) / 2 exactly at lo / hi (bilinear band pass identities).
        const double twoPi = juce::MathConstants<double>::twoPi;
        const double wl = twoPi * lo / sr, wh = twoPi * hi / sr;
        const double cw0 = std::cos (0.5 * (wh + wl)) / std::cos (0.5 * (wh - wl));
        const double t = std::tan (0.5 * (wh - wl));
        const double k2 = (1.0 - t) / (1.0 + t), k1 = -cw0;
        BiquadCoeffs ap;
        ap.b0 = k2; ap.b1 = k1 * (1.0 + k2); ap.b2 = 1.0; ap.a1 = k1 * (1.0 + k2); ap.a2 = k2;
        for (auto& c : ch) { c.hp1.c = hp; c.hp2.c = hp; c.lp.c = lp; c.body.c = body; c.allpass.c = ap; }
    }

    struct Acc { float in = 0, removed = 0, gr = 0, level = 0; };
    void pushColumn (DeEsserScope& sc) noexcept
    {
        const uint32_t w = sc.written.load (std::memory_order_relaxed);
        const size_t base = (size_t) (w % DeEsserScope::kCols) * DeEsserScope::numFields;
        sc.cols[base + DeEsserScope::in].store (acc.in, std::memory_order_relaxed);
        sc.cols[base + DeEsserScope::removed].store (acc.removed, std::memory_order_relaxed);
        sc.cols[base + DeEsserScope::gr].store (acc.gr, std::memory_order_relaxed);
        sc.cols[base + DeEsserScope::level].store (acc.level, std::memory_order_relaxed);
        sc.written.store (w + 1, std::memory_order_release);
        acc = {};
        accPos = 0;
    }

    double sr = 48000.0;
    float grAttack = 0, grRelease = 0, sibRelease = 0, bodyRelease = 0;
    Channel ch[2];
    using Delay = std::array<std::array<float, kDelaySize>, 2>;
    std::unique_ptr<Delay> delay;
    int write = 0, delayNow = -1, delayOld = -1, fadeLeft = 0;
    DeEsserSettings cached;
    bool cachedValid = false;
    Acc acc;
    int accPos = 0, colLen = 480;
};
} // namespace hydra::dsp
