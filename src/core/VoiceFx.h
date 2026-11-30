#pragma once
#include "Dsp.h"
#include "ParamEq.h"
#include "MatchEq.h"
#include <atomic>
#include <complex>

/** Voice effects: Saturation and Studio Voice (one knob that runs a whole vocal chain).
    All zero latency and allocation-free. Studio Voice is built from exactly the blocks a user gets when the effect
    is turned into a real chain (EQ, Gate, Compressor, EQ, Saturation, Limiter), so converting it changes
    nothing audible: VoiceDesign is the set of settings both use. */
namespace hydra::dsp
{
//==============================================================================
struct SaturatorSettings
{
    enum Mode { clean, tape, tube, numModes };
    enum Speed { ips7, ips15, ips30, numSpeeds };
    float driveDb = 6.0f;    // how hard the signal hits the curve
    float warmth = 0.3f;     // 0..1: CLEAN asymmetry, TAPE low end (head bump) + darker top, TUBE bias (2nd harmonic)
    float mix = 0.5f;        // 0..1 dry / saturated
    float outputDb = 0.0f;
    int mode = clean;        // CLEAN (the soft curve of 26.11.), TAPE, TUBE (27.11.)
    int speed = ips15;       // TAPE only: 7.5 / 15 / 30 ips
};

/** Soft saturation, zero latency, level-matched for small signals (only peaks get denser).

    How (26.11., after looking at how studio saturators do it):
    - The clean signal passes untouched; only what the curve *adds* (the residual f(u) - g0 u: harmonics and the
      compression of peaks) is mixed in. So quiet parts are bit-exact, MIX blends without combing, and every
      filter below works on the distortion only.
    - First-order antiderivative anti-aliasing (ADAA, Parker / Zavalishin / Le Bivic, DAFx 2016) instead of
      oversampling: the curve is evaluated as (F(u[n]) - F(u[n-1])) / (u[n] - u[n-1]). Aliasing of a hard-driven
      4.5 kHz tone drops by ~10 dB (HydraTests saturation) without latency; its half-sample delay and gentle top roll-off
      only touch the residual (the harmonics get smoother, the dry path is not shifted). Side effect: very high
      frequencies saturate less (at 10 kHz the residual is half a sample late and ~2 dB softer), like the shelf below.
    - Highs are driven a little less (a first-order shelf, -4 dB above ~5 kHz, in front of the curve only): cymbals
      and "s" do not fizz and alias less. Their level is untouched (the dry path carries them).
    - WARMTH = bias into the curve (asymmetry, even harmonics like tape / tubes), with a DC blocker on the residual.
    - Every setting glides over the block (no zipper noise when a knob or MIDI fader moves).
    Curve: Padé tanh x (27 + x^2) / (27 + 9 x^2), C1 at +-3, antiderivative x^2 / 18 + 4/3 ln (x^2 + 3).
    This is the CLEAN mode of Saturator (below). */
struct CleanSaturator
{
    void prepare (double sr)
    {
        const double twoPi = juce::MathConstants<double>::twoPi;
        dcCoef = std::exp (-twoPi * 8.0 / sr);
        hpCoef = std::exp (-twoPi * juce::jmin (5000.0, 0.2 * sr) / sr);
        reset();
    }
    void reset() noexcept
    {
        for (auto& c : ch) c = {};
        primed = false;
        fadeIn = false;
    }
    /** Switched on: starts as the dry signal (mix 0, output 0 dB) and glides to the settings over the first block. */
    void startFromDry() noexcept { reset(); fadeIn = true; }

    /** Padé approximation of tanh, exact at 0, saturates to +-1 (cheap, smooth). */
    static double softClip (double x) noexcept
    {
        if (x > 3.0) return 1.0;
        if (x < -3.0) return -1.0;
        const double x2 = x * x;
        return x * (27.0 + x2) / (27.0 + 9.0 * x2);
    }
    /** Its slope: 9 (9 - x^2)^2 / (27 + 9 x^2)^2 (0 beyond +-3). */
    static double slope (double x) noexcept
    {
        if (std::abs (x) >= 3.0) return 0.0;
        const double a = 9.0 - x * x, b = 27.0 + 9.0 * x * x;
        return 9.0 * a * a / (b * b);
    }
    /** Its antiderivative (continuous at +-3). */
    static double antiderivative (double x) noexcept
    {
        const double ax = std::abs (x);
        if (ax >= 3.0) return ax + kTail;
        const double x2 = x * x;
        return x2 * (1.0 / 18.0) + (4.0 / 3.0) * std::log (x2 + 3.0);
    }

    void process (float* l, float* r, int n, const SaturatorSettings& s) noexcept
    {
        if (n <= 0) return;
        const Target to = targetOf (s);
        if (! primed)   // as if silence had been running: no step on the first sample
        {
            cur = to;
            if (fadeIn) { cur.mix = 0.0; cur.out = 1.0; }
            primed = true;
            fadeIn = false;
            for (auto& c : ch) { c = {}; c.u = to.bias; c.F = antiderivative (to.bias); }
        }
        const Target from = cur;
        cur = to;
        const bool ramp = from.drive != to.drive || from.bias != to.bias || from.mix != to.mix || from.out != to.out;
        const bool rampBias = from.bias != to.bias;
        const double inv = 1.0 / (double) n;
        const double shelf = 1.0 - kHighDrive;   // how much of the highs is taken out in front of the curve
        float* io[2] = { l, r };
        // In pieces of kChunk: the recursive parts (shelf, DC blocker) run sample by sample, the curve (log, division)
        // in plain loops the compiler vectorises.
        alignas (32) double u[kChunk], F[kChunk], y[kChunk], drive[kChunk], bias[kChunk], fb[kChunk], g0[kChunk],
                            invDg[kChunk], mix[kChunk], out[kChunk];
        for (int start = 0; start < n; start += kChunk)
        {
            const int m = juce::jmin (kChunk, n - start);
            for (int i = 0; i < m; ++i)   // settings of each sample (glide over the block)
            {
                const double t = ramp ? (double) (start + i + 1) * inv : 1.0;
                drive[i] = from.drive + (to.drive - from.drive) * t;
                bias[i] = from.bias + (to.bias - from.bias) * t;
                fb[i] = rampBias ? softClip (bias[i]) : to.fb;
                g0[i] = rampBias ? slope (bias[i]) : to.g0;
                invDg[i] = 1.0 / (drive[i] * g0[i]);
                mix[i] = from.mix + (to.mix - from.mix) * t;
                out[i] = from.out + (to.out - from.out) * t;
            }
            for (int c = 0; c < 2; ++c)
            {
                float* x = io[c] + start;
                auto& st = ch[c];
                double hp = st.hp, hpX = st.hpX;
                for (int i = 0; i < m; ++i)
                {
                    const double dry = x[i];
                    hp = hpCoef * (hp + dry - hpX);   // one-pole high pass: the part of the input above ~5 kHz
                    hpX = dry;
                    u[i] = drive[i] * (dry - shelf * hp) + bias[i];
                }
                st.hp = hp; st.hpX = hpX;
                for (int i = 0; i < m; ++i)   // antiderivative, branch-free (beyond +-3 the curve is flat: |u| + kTail)
                {
                    const double au = std::abs (u[i]);
                    const double x2 = juce::jmin (u[i] * u[i], 9.0);
                    const double inner = x2 * (1.0 / 18.0) + (4.0 / 3.0) * std::log (x2 + 3.0);
                    F[i] = au >= 3.0 ? au + kTail : inner;
                }
                const double u0 = st.u, F0 = st.F;
                for (int i = 0; i < m; ++i)
                {
                    const double up = i > 0 ? u[i - 1] : u0;
                    const double fp = i > 0 ? F[i - 1] : F0;
                    const double du = u[i] - up;
                    const double mid = 0.5 * (u[i] + up);
                    const double mc = juce::jlimit (-3.0, 3.0, mid), m2 = mc * mc;
                    const double atMid = mc * (27.0 + m2) / (27.0 + 9.0 * m2);   // two samples (nearly) equal: the curve itself
                    const bool steep = std::abs (du) > 1.0e-6;
                    const double fu = steep ? (F[i] - fp) / (steep ? du : 1.0) : atMid;
                    // Residual of the curve (what it adds to the straight line through the bias point), at the same
                    // half-sample position as the ADAA output, scaled back to the input level.
                    y[i] = (fu - fb[i] - g0[i] * (mid - bias[i])) * invDg[i];
                }
                st.u = u[m - 1]; st.F = F[m - 1];
                double dcX = st.dcX, dcY = st.dcY;
                for (int i = 0; i < m; ++i)
                {
                    const double d = y[i] - dcX + dcCoef * dcY;   // DC blocker (WARMTH shifts the average)
                    dcX = y[i]; dcY = d;
                    x[i] = (float) ((x[i] + mix[i] * d) * out[i]);
                }
                st.dcX = dcX; st.dcY = dcY;
            }
        }
    }

    /** For the window: what comes out for a steady input value x (-1..1) at these settings (filters left out). */
    static double transfer (const SaturatorSettings& s, double x) noexcept
    {
        const Target t = targetOf (s);
        const double u = t.drive * x + t.bias;
        const double res = (softClip (u) - t.fb - t.g0 * (u - t.bias)) / (t.drive * t.g0);
        return (x + t.mix * res) * t.out;
    }
    /** For the window: how hard frequency f reaches the curve (dB; the shelf in front of it). */
    static double driveAtDb (double f, double sr) noexcept
    {
        const double c = std::exp (-juce::MathConstants<double>::twoPi * juce::jmin (5000.0, 0.2 * sr) / sr);
        const auto zi = std::polar (1.0, -juce::MathConstants<double>::twoPi * f / sr);
        const auto hp = c * (1.0 - zi) / (1.0 - c * zi);
        return 20.0 * std::log10 (std::abs (1.0 - (1.0 - kHighDrive) * hp) + 1e-12);
    }

private:
    static constexpr double kTail = 0.5 + (4.0 / 3.0) * 2.4849066497880004 - 3.0;   // F(3) - 3; ln 12 = 2.48490...
    static constexpr double kHighDrive = 0.63;   // highs reach the curve at -4 dB
    static constexpr int kChunk = 64;

    struct Target { double drive = 1, bias = 0, fb = 0, g0 = 1, mix = 0, out = 1; };
    static Target targetOf (const SaturatorSettings& s) noexcept
    {
        Target t;
        t.drive = juce::jmax (1.0e-3, (double) dbToGain (s.driveDb, -200.0f));
        t.bias = juce::jlimit (0.0, 1.0, (double) s.warmth) * 0.35;
        t.fb = softClip (t.bias);
        t.g0 = slope (t.bias);   // small-signal gain at the bias: normalised away, quiet parts keep their level
        t.mix = juce::jlimit (0.0, 1.0, (double) s.mix);
        t.out = dbToGain (s.outputDb, -200.0f);
        return t;
    }

    struct Channel { double hp = 0, hpX = 0, u = 0, F = 0, dcX = 0, dcY = 0; };
    Channel ch[2];
    Target cur;
    bool primed = false, fadeIn = false;
    double dcCoef = 0.9989, hpCoef = 0.52;
};

//==============================================================================
namespace satcore
{
/** Biquad (transposed direct form II, double). Coefficients can change without touching the state. */
struct Bq
{
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    double p[5] { 1, 0, 0, 0, 0 };   // coefficients before the last change (tick with t glides from them)
    double tick (double x) noexcept
    {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
    /** t = 0..1 over a block after a change: the coefficients move linearly from the old set (no zipper / click). */
    double tick (double x, double t) noexcept
    {
        const double c0 = p[0] + (b0 - p[0]) * t, c1 = p[1] + (b1 - p[1]) * t, c2 = p[2] + (b2 - p[2]) * t;
        const double d1 = p[3] + (a1 - p[3]) * t, d2 = p[4] + (a2 - p[4]) * t;
        const double y = c0 * x + z1;
        z1 = c1 * x - d1 * y + z2;
        z2 = c2 * x - d2 * y;
        return y;
    }
    void keep() noexcept { p[0] = b0; p[1] = b1; p[2] = b2; p[3] = a1; p[4] = a2; }
    /** |H| at f (for the window). */
    double mag (double f, double sr) const noexcept
    {
        const auto zi = std::polar (1.0, -juce::MathConstants<double>::twoPi * f / sr);
        return std::abs ((b0 + zi * (b1 + zi * b2)) / (1.0 + zi * (a1 + zi * a2)));
    }
    void identity() noexcept { b0 = 1; b1 = b2 = a1 = a2 = 0; }
    void set (double nb0, double nb1, double nb2, double a0, double na1, double na2) noexcept
    {
        b0 = nb0 / a0; b1 = nb1 / a0; b2 = nb2 / a0; a1 = na1 / a0; a2 = na2 / a0;
    }
    // RBJ cookbook
    void peak (double f, double q, double db, double sr) noexcept
    {
        const double A = std::pow (10.0, db / 40.0), w = juce::MathConstants<double>::twoPi * f / sr;
        const double al = std::sin (w) / (2.0 * q), c = std::cos (w);
        set (1 + al * A, -2 * c, 1 - al * A, 1 + al / A, -2 * c, 1 - al / A);
    }
    void lowPass (double f, double q, double sr) noexcept
    {
        const double w = juce::MathConstants<double>::twoPi * f / sr, al = std::sin (w) / (2.0 * q), c = std::cos (w);
        set ((1 - c) * 0.5, 1 - c, (1 - c) * 0.5, 1 + al, -2 * c, 1 - al);
    }
    void highPass (double f, double q, double sr) noexcept
    {
        const double w = juce::MathConstants<double>::twoPi * f / sr, al = std::sin (w) / (2.0 * q), c = std::cos (w);
        set ((1 + c) * 0.5, -(1 + c), (1 + c) * 0.5, 1 + al, -2 * c, 1 - al);
    }
};

/** First-order section y = b0 x + b1 x[n-1] - a1 y[n-1]. */
struct Fo
{
    double b0 = 1, b1 = 0, a1 = 0, x1 = 0, y1 = 0;
    double tick (double x) noexcept
    {
        const double y = b0 * x + b1 * x1 - a1 * y1;
        x1 = x; y1 = y;
        return y;
    }
    /** Analog (1 + s t1) / (1 + s t2), bilinear. t1 > t2: high-frequency boost by t1 / t2 above 1 / (2 pi t1). */
    void shelf (double t1, double t2, double sr) noexcept
    {
        const double K = 2.0 * sr, a0 = 1.0 + t2 * K;
        b0 = (1.0 + t1 * K) / a0; b1 = (1.0 - t1 * K) / a0; a1 = (1.0 - t2 * K) / a0;
    }
    double mag (double f, double sr) const noexcept
    {
        const auto zi = std::polar (1.0, -juce::MathConstants<double>::twoPi * f / sr);
        return std::abs ((b0 + b1 * zi) / (1.0 + a1 * zi));
    }
    void lowPass (double f, double sr) noexcept   // one pole, matched at DC (impulse invariant)
    {
        const double p = std::exp (-juce::MathConstants<double>::twoPi * f / sr);
        b0 = 1.0 - p; b1 = 0.0; a1 = -p;
    }
    void highPass (double f, double sr) noexcept
    {
        const double p = std::exp (-juce::MathConstants<double>::twoPi * f / sr);
        b0 = 0.5 * (1.0 + p); b1 = -b0; a1 = -p;
    }
};

/** Glide state shared by the modes: drive / mix / output move linearly over the block. */
struct Glide
{
    double drive = 1, mix = 0, out = 1;
};
} // namespace satcore

//==============================================================================
/** TAPE mode (27.11.): a biased tape recorder, record -> tape -> playback, zero latency.
    What tape does to the sound, and how it is modelled here (sources: Chowdhury DAFx 2019 "Real-time physical
    modelling for analog tape machines"; BASF / EMTEC SM 468 datasheet; iZotope Vintage Tape and SPL Machine Head
    manuals; SOS / Mix "Analog tape 101"; Endino's measured machine responses):
    - The magnetic curve. With AC bias (every studio machine) the hysteresis loop is "shaken" away and the recorded
      flux follows the anhysteretic magnetisation, the Langevin function L(z) = coth z - 1/z of Jiles-Atherton. It is
      symmetric and very soft: mostly the 3rd harmonic, rising slowly with level (MOL = 3 % h3 at 1 kHz). Calibrated:
      at DRIVE 0 dB a 1 kHz tone at -6 dBFS reaches about MOL (hot tape at 15 ips); 7.5 ips distorts more, 30 ips
      less (468: h3 0.34 / 0.12 / 0.06 % at 320 nWb/m -> curve gain x1.6 / 1 / 0.75).
    - Highs saturate first. The record EQ boosts the highs before the tape (time constant 70 us IEC 7.5 ips, 50 us
      NAB 15 ips, 17.5 us AES 30 ips), the playback EQ takes them back: the level stays flat, but cymbals, "s" and
      transients hit the curve up to 6 dB harder (SOL 10 kHz is about that far under MOL) and get softened and
      compressed - the typical "tape glue". Modelled as exactly that: emphasis -> curve -> de-emphasis.
    - Playback head: head bump (a bass resonance from the head's contact length, moves up with speed), the dip
      above it, the low cut below it, and gap / spacing loss at the top (7.5 ips dull, 30 ips open). WARMTH scales the
      bump and darkens the top (like an older machine / thicker tape), plus a touch of asymmetry (DC magnetised heads:
      a little 2nd harmonic).
    - Not modelled on purpose: wow & flutter (needs a delay line = latency) and hiss (nobody wants it on a live
      mixer). The real hysteresis loop with an ODE solver (CHOW Tape) needs oversampling = latency or aliasing.
    The curve uses first-order ADAA like CLEAN; only the residual of the curve is computed, so quiet signals pass
    the curve bit-exactly (the playback EQ still colours them, as on a real machine). */
struct TapeSaturator
{
    struct SpeedModel { double tau, bumpHz, bumpDb, bumpQ, dipHz, dipDb, hpHz, lpHz, gain; };
    static const SpeedModel& speedModel (int i) noexcept
    {
        static const SpeedModel m[SaturatorSettings::numSpeeds] = {
            { 70.0e-6, 32.0, 2.0, 1.2,  72.0, -0.8, 12.0, 15000.0, 1.6 },   // 7.5 ips: low bump, dull top, most distortion
            { 50.0e-6, 50.0, 2.0, 1.0, 110.0, -1.0, 15.0, 19000.0, 1.0 },   // 15 ips: the classic
            { 17.5e-6, 90.0, 1.5, 0.9, 200.0, -1.0, 28.0,     0.0, 0.75 },  // 30 ips: tight, bump higher, open top
        };
        return m[juce::jlimit (0, SaturatorSettings::numSpeeds - 1, i)];
    }

    void prepare (double rate) { sr = rate; dcCoef = std::exp (-juce::MathConstants<double>::twoPi * 8.0 / sr); reset(); }
    void reset() noexcept { for (auto& c : ch) c = {}; primed = false; fadeIn = false; designedSpeed = -1; }
    void startFromDry() noexcept { reset(); fadeIn = true; }

    /** L(3u): slope 1 at 0, saturates to +-1. */
    static double curve (double u) noexcept
    {
        const double z = 3.0 * u, az = std::abs (z);
        if (az < 0.3) { const double z2 = z * z; return z * (1.0 / 3.0 - z2 * (1.0 / 45.0 - z2 * (2.0 / 945.0 - z2 / 4725.0))); }
        return 1.0 / std::tanh (z) - 1.0 / z;
    }
    static double slope (double u) noexcept
    {
        const double z = 3.0 * u, az = std::abs (z);
        if (az < 0.3) { const double z2 = z * z; return 3.0 * (1.0 / 3.0 - z2 / 15.0 + z2 * z2 * (2.0 / 189.0)); }
        const double s = std::sinh (z);
        return 3.0 * (1.0 / (z * z) - 1.0 / (s * s));
    }
    /** Antiderivative of curve: ln (sinh z / z) / 3 with z = 3u (series near 0, exact and stable elsewhere). */
    static double antiderivative (double u) noexcept
    {
        const double az = std::abs (3.0 * u);
        if (az < 0.5)
        {
            const double z2 = az * az;
            return z2 * (1.0 / 6.0 - z2 * (1.0 / 180.0 - z2 * (1.0 / 2835.0 - z2 * (1.0 / 37800.0 - z2 / 467775.0)))) * (1.0 / 3.0);
        }
        // ln (sinh z / z) = z - ln 2 + ln ((1 - e^-2z) / z); one log and one exp (z >= 0.5: no cancellation)
        return (az - 0.69314718055994531 + std::log ((1.0 - std::exp (-2.0 * az)) / az)) * (1.0 / 3.0);
    }

    void process (float* l, float* r, int n, const SaturatorSettings& s) noexcept
    {
        if (n <= 0) return;
        const auto& m = speedModel (s.speed);
        const double w = juce::jlimit (0.0, 1.0, (double) s.warmth);
        design (s.speed, w);
        satcore::Glide to;
        to.drive = juce::jmax (1.0e-3, (double) dbToGain (s.driveDb, -200.0f) * kIn * m.gain);
        to.mix = juce::jlimit (0.0, 1.0, (double) s.mix);
        to.out = dbToGain (s.outputDb, -200.0f);
        const double bias = 0.06 * w;   // DC magnetisation: a little even
        if (! primed)
        {
            cur = to;
            if (fadeIn) { cur.mix = 0.0; cur.out = 1.0; }
            primed = true; fadeIn = false;
            for (auto& c : ch) { c.u = bias; c.F = antiderivative (bias); }
            lastBias = bias;
        }
        const satcore::Glide from = cur;
        cur = to;
        const double b0 = lastBias, db = bias - lastBias;
        lastBias = bias;
        const double fb0 = curve (b0), g00 = slope (b0), fb1 = curve (bias), g01 = slope (bias);
        const double inv = 1.0 / (double) n;
        float* io[2] = { l, r };
        for (int c = 0; c < 2; ++c)
        {
            auto& st = ch[c];
            float* x = io[c];
            for (int i = 0; i < n; ++i)
            {
                const double t = (double) (i + 1) * inv;
                const double drive = from.drive + (to.drive - from.drive) * t;
                const double b = b0 + db * t;
                const double fb = fb0 + (fb1 - fb0) * t, g0 = g00 + (g01 - g00) * t;
                const double dry = x[i];
                const double u = drive * st.pre.tick (dry) + b;   // record EQ in front of the tape
                const double F = antiderivative (u);
                const double du = u - st.u, mid = 0.5 * (u + st.u);
                const double fu = std::abs (du) > 1.0e-5 ? (F - st.F) / du : curve (mid);
                st.u = u; st.F = F;
                double res = (fu - fb - g0 * (mid - b)) / (drive * g0);
                res = st.post.tick (res);                         // playback EQ: the highs come back down
                const double d = res - st.dcX + dcCoef * st.dcY;
                st.dcX = res; st.dcY = d;
                // Playback head: low cut, bump, dip, gap loss - on everything that comes off the tape.
                double wet;
                if (glideEq)
                {
                    wet = st.hp.tick (dry + d, t);
                    wet = st.dip.tick (st.bump.tick (wet, t), t);
                    wet = st.lp.tick (wet, t);
                }
                else
                {
                    wet = st.hp.tick (dry + d);
                    wet = st.dip.tick (st.bump.tick (wet));
                    wet = st.lp.tick (wet);
                }
                const double mix = from.mix + (to.mix - from.mix) * t, out = from.out + (to.out - from.out) * t;
                x[i] = (float) ((dry + mix * (wet - dry)) * out);
            }
        }
        glideEq = false;
    }

    /** The playback head of this speed / warmth: low cut, bump, dip, gap loss (identity when the top stays open). */
    struct HeadEq { satcore::Bq hp, bump, dip, lp; double bumpHz = 0, bumpDb = 0, lpHz = 0; };
    static HeadEq headEq (int speed, double w, double sr) noexcept
    {
        const auto& m = speedModel (speed);
        HeadEq h;
        h.bumpHz = m.bumpHz;
        h.bumpDb = m.bumpDb * (0.4 + 2.0 * w);                    // 30 % = the machine as specified
        const double lpHz = m.lpHz > 0.0 ? m.lpHz * std::exp2 (-1.3 * (w - 0.3)) : (w > 0.3 ? 30000.0 * std::exp2 (-2.0 * (w - 0.3)) : 0.0);
        const bool hasLp = lpHz > 0.0 && lpHz < 0.45 * sr;
        h.lpHz = hasLp ? lpHz : 0.0;
        h.hp.highPass (m.hpHz, 0.6, sr);
        h.bump.peak (m.bumpHz, m.bumpQ, h.bumpDb, sr);
        h.dip.peak (m.dipHz, 1.2, m.dipDb * (0.6 + 1.3 * w), sr);
        if (hasLp) h.lp.lowPass (lpHz, 0.6, sr); else h.lp.identity();
        return h;
    }
    /** For the window: steady input x -> output (record EQ, head and filters left out: a mid frequency). */
    static double transfer (const SaturatorSettings& s, double x) noexcept
    {
        const double w = juce::jlimit (0.0, 1.0, (double) s.warmth);
        const double drive = juce::jmax (1.0e-3, (double) dbToGain (s.driveDb, -200.0f) * kIn * speedModel (s.speed).gain);
        const double b = 0.06 * w, u = drive * x + b, g0 = slope (b);
        const double res = (curve (u) - curve (b) - g0 * (u - b)) / (drive * g0);
        return (x + juce::jlimit (0.0, 1.0, (double) s.mix) * res) * dbToGain (s.outputDb, -200.0f);
    }
    /** For the window: how hard f hits the tape (record EQ, dB) and what the machine does to the tone (dB, with MIX). */
    static double driveAtDb (const SaturatorSettings& s, double f, double sr) noexcept
    {
        const auto& m = speedModel (s.speed);
        satcore::Fo pre;
        pre.shelf (m.tau, m.tau * 0.5, sr);
        return 20.0 * std::log10 (pre.mag (f, sr));
    }
    static double toneDb (const SaturatorSettings& s, double f, double sr) noexcept
    {
        const auto h = headEq (s.speed, juce::jlimit (0.0, 1.0, (double) s.warmth), sr);
        const auto zi = std::polar (1.0, -juce::MathConstants<double>::twoPi * f / sr);
        auto H = [&zi] (const satcore::Bq& q) { return (q.b0 + zi * (q.b1 + zi * q.b2)) / (1.0 + zi * (q.a1 + zi * q.a2)); };
        const auto head = H (h.hp) * H (h.bump) * H (h.dip) * H (h.lp);
        const double mix = juce::jlimit (0.0, 1.0, (double) s.mix);
        return 20.0 * std::log10 (std::abs ((1.0 - mix) + mix * head) * dbToGain (s.outputDb, -200.0f) + 1e-12);
    }

private:
    static constexpr double kIn = 0.95;   // curve units per full scale at DRIVE 0 dB (h3 about 3 % at -6 dBFS, 15 ips)

    void design (int speed, double w) noexcept
    {
        if (speed == designedSpeed && w == designedWarmth) return;
        // A change while running glides over the block (the bump alone moves the bass by several dB). The record /
        // playback shelves are exact inverses, so they may switch at once (only the residual runs through them).
        glideEq = designedSpeed >= 0;
        designedSpeed = speed; designedWarmth = w;
        const auto& m = speedModel (speed);
        const auto h = headEq (speed, w, sr);
        for (auto& c : ch)
        {
            for (auto* f : { &c.hp, &c.bump, &c.dip, &c.lp }) f->keep();
            c.pre.shelf (m.tau, m.tau * 0.5, sr);    // up to +6 dB into the tape
            c.post.shelf (m.tau * 0.5, m.tau, sr);   // and back
            auto set = [] (satcore::Bq& to, const satcore::Bq& from) { to.b0 = from.b0; to.b1 = from.b1; to.b2 = from.b2; to.a1 = from.a1; to.a2 = from.a2; };
            set (c.hp, h.hp); set (c.bump, h.bump); set (c.dip, h.dip); set (c.lp, h.lp);
        }
    }

    struct Channel { satcore::Fo pre, post; satcore::Bq hp, bump, dip, lp; double u = 0, F = 0, dcX = 0, dcY = 0; };
    Channel ch[2];
    satcore::Glide cur;
    double sr = 48000.0, dcCoef = 0.999, lastBias = 0, designedWarmth = -1;
    int designedSpeed = -1;
    bool primed = false, fadeIn = false, glideEq = false;
};

//==============================================================================
/** TUBE mode (27.11.): a 12AX7-style common-cathode triode stage with its output transformer, zero latency.
    What makes a tube stage sound like one, and how it is modelled (sources: Koren / Cardarilli / Sarti triode models,
    DAFx 2007 / 2016 / 2023; AES "Emulating triodes at high input levels"; "Tube sound" literature, SPL TwinTube,
    Wave Arts Tube Saturator reviews):
    - Asymmetric transfer curve. Towards the grid (positive swing) the grid starts to conduct and the stage clips
      fairly early and firmly; towards cutoff (negative swing) it runs out much later and softer. Biased in between,
      the curve is bent from the first millivolt: a strong 2nd harmonic, then a falling series 3, 4, 5 ... - "warm".
      WARMTH moves the operating point towards the grid (more 2nd, earlier asymmetric clipping).
    - Blocking / bias shift. Grid current charges the coupling capacitor on loud peaks, the operating point slides
      towards cutoff (5 ms in, ~60 ms out, at most 0.5 of the grid knee): loud passages get softer and more asymmetric, the "bloom" and sag of a
      driven tube stage. Modelled as an envelope of the grid conduction that moves the bias.
    - Miller capacitance and coupling caps: the stage hears less top (and less deep bass) - so highs and sub bass
      saturate less than the mids (only in front of the curve, the dry signal keeps its range).
    - Output transformer: the core saturates with flux, and flux grows towards low frequencies (it is the integral of
      the voltage): loud bass gets a little denser and gains a 3rd harmonic, the "weight" of tube gear.
    Curve: Padé tanh scaled per side (grid side 0.55, cutoff side 1.5), antiderivative piecewise (first-order ADAA);
    residual only, normalised to unity gain at the bias, DC blocked. */
struct TubeSaturator
{
    void prepare (double rate)
    {
        sr = rate;
        const double twoPi = juce::MathConstants<double>::twoPi;
        dcCoef = std::exp (-twoPi * 10.0 / sr);
        attCoef = 1.0 - std::exp (-1.0 / (0.005 * sr));
        relCoef = 1.0 - std::exp (-1.0 / (0.060 * sr));
        for (auto& c : ch) { c.couple.highPass (30.0, sr); c.miller.lowPass (juce::jmin (9000.0, 0.4 * sr), sr); c.flux.lowPass (60.0, sr); }
        reset();
    }
    void reset() noexcept
    {
        for (auto& c : ch) { c.couple.x1 = c.couple.y1 = c.miller.x1 = c.miller.y1 = c.flux.x1 = c.flux.y1 = 0; c.u = c.F = c.dcX = c.dcY = c.env = 0; }
        primed = false; fadeIn = false;
    }
    void startFromDry() noexcept { reset(); fadeIn = true; }

    static constexpr double kGrid = 0.55, kCut = 1.5;
    static double pade (double x) noexcept { return CleanSaturator::softClip (x); }
    static double curve (double u) noexcept { return u >= 0.0 ? kGrid * pade (u / kGrid) : kCut * pade (u / kCut); }
    static double slope (double u) noexcept { return u >= 0.0 ? CleanSaturator::slope (u / kGrid) : CleanSaturator::slope (u / kCut); }
    static double antiderivative (double u) noexcept
    {
        constexpr double f0 = 1.4648163848908131;   // CleanSaturator::antiderivative (0) = 4/3 ln 3
        return u >= 0.0 ? kGrid * kGrid * (CleanSaturator::antiderivative (u / kGrid) - f0)
                        : kCut * kCut * (CleanSaturator::antiderivative (u / kCut) - f0);
    }

    void process (float* l, float* r, int n, const SaturatorSettings& s) noexcept
    {
        if (n <= 0) return;
        satcore::Glide to;
        const double driveLin = juce::jmax (1.0e-3, (double) dbToGain (s.driveDb, -200.0f));
        to.drive = driveLin * kIn;
        to.mix = juce::jlimit (0.0, 1.0, (double) s.mix);
        to.out = dbToGain (s.outputDb, -200.0f);
        const double bias = biasOf (s);
        const double flux = 0.2 * std::sqrt (driveLin);   // transformer: driven with the stage
        if (! primed)
        {
            cur = to;
            if (fadeIn) { cur.mix = 0.0; cur.out = 1.0; }
            primed = true; fadeIn = false;
            for (auto& c : ch) { c.u = bias; c.F = antiderivative (bias); }
            lastBias = bias; lastFlux = flux;
        }
        const satcore::Glide from = cur;
        cur = to;
        const double b0 = lastBias, db = bias - lastBias, k0 = lastFlux, dk = flux - lastFlux;
        lastBias = bias; lastFlux = flux;
        const double fb0 = curve (b0), g00 = slope (b0), fb1 = curve (bias), g01 = slope (bias);
        const double inv = 1.0 / (double) n;
        float* io[2] = { l, r };
        for (int c = 0; c < 2; ++c)
        {
            auto& st = ch[c];
            float* x = io[c];
            for (int i = 0; i < n; ++i)
            {
                const double t = (double) (i + 1) * inv;
                const double drive = from.drive + (to.drive - from.drive) * t;
                const double bs = b0 + db * t;                         // static operating point
                const double fb = fb0 + (fb1 - fb0) * t, g0 = g00 + (g01 - g00) * t;
                const double dry = x[i];
                const double heard = st.miller.tick (st.couple.tick (dry));
                // Bias shifted by grid current; the coupling cap charges only so far (soft limit at kShift).
                const double b = bs - kShift * st.env / (1.0 + st.env);
                const double u = drive * heard + b;
                const double grid = juce::jmax (0.0, u - kGrid);              // grid conducts above ~ its knee
                st.env += (grid > st.env ? attCoef : relCoef) * (grid - st.env);
                const double F = antiderivative (u);
                const double du = u - st.u, mid = 0.5 * (u + st.u);
                const double fu = std::abs (du) > 1.0e-6 ? (F - st.F) / du : curve (mid);
                st.u = u; st.F = F;
                const double res = (fu - fb - g0 * (mid - bs)) / (drive * g0);
                const double d = res - st.dcX + dcCoef * st.dcY;
                st.dcX = res; st.dcY = d;
                double wet = dry + d;
                // Output transformer: the flux (low passed = integrated) runs into a soft cubic, only bass is affected.
                const double k = k0 + dk * t;
                const double v = st.flux.tick (wet) * k;
                const double vc = juce::jlimit (-1.0, 1.0, v);
                wet += (vc - vc * vc * vc * (1.0 / 3.0) - v) / k;
                const double mix = from.mix + (to.mix - from.mix) * t, out = from.out + (to.out - from.out) * t;
                x[i] = (float) ((dry + mix * (wet - dry)) * out);
            }
        }
    }

    static double biasOf (const SaturatorSettings& s) noexcept { return 0.08 + 0.32 * juce::jlimit (0.0, 1.0, (double) s.warmth); }
    /** For the window: how far grid current has pushed the operating point right now (left channel, 0..kShift). */
    double shiftNow() const noexcept { return kShift * ch[0].env / (1.0 + ch[0].env); }
    static double maxShift() noexcept { return kShift; }
    /** For the window: steady input x -> output with the bias pushed by 'shift' (filters, transformer left out). */
    static double transfer (const SaturatorSettings& s, double x, double shift = 0.0) noexcept
    {
        const double drive = juce::jmax (1.0e-3, (double) dbToGain (s.driveDb, -200.0f)) * kIn;
        const double bs = biasOf (s), b = bs - shift, g0 = slope (bs);
        const double u = drive * x + b;
        const double res = (curve (u) - curve (bs) - g0 * (u - bs)) / (drive * g0);
        return (x + juce::jlimit (0.0, 1.0, (double) s.mix) * res) * dbToGain (s.outputDb, -200.0f);
    }
    /** For the window: how hard f reaches the tube (coupling cap, Miller), dB. */
    static double driveAtDb (double f, double sr) noexcept
    {
        satcore::Fo c, m;
        c.highPass (30.0, sr);
        m.lowPass (juce::jmin (9000.0, 0.4 * sr), sr);
        return 20.0 * std::log10 (c.mag (f, sr) * m.mag (f, sr) + 1e-12);
    }

private:
    static constexpr double kIn = 0.6;     // curve units per full scale at DRIVE 0 dB (-6 dBFS: h2 about 6 %)
    static constexpr double kShift = 0.5;  // how far grid current can push the bias (towards cutoff)

    struct Channel { satcore::Fo couple, miller, flux; double u = 0, F = 0, dcX = 0, dcY = 0, env = 0; };
    Channel ch[2];
    satcore::Glide cur;
    double sr = 48000.0, dcCoef = 0.999, attCoef = 0.01, relCoef = 0.001, lastBias = 0, lastFlux = 0;
    bool primed = false, fadeIn = false;
};

//==============================================================================
/** What the Saturation window shows live: the last kLen samples (mono) before and after the effect, and the tube's
    bias shift. Written by the audio thread only while a window is open (views > 0); allocated when the first window
    opens and kept until the engine goes (so the audio thread never sees it freed). */
struct SaturatorScope
{
    static constexpr int kLen = 4096;
    std::array<std::atomic<float>, kLen> in {}, out {};
    std::atomic<uint32_t> written { 0 };   // samples written so far (wraps)
    std::atomic<int> views { 0 };
    std::atomic<float> biasShift { 0.0f };
    std::atomic<int> mode { 0 };           // the mode that is running

    void pushIn (const float* l, const float* r, int n) noexcept
    {
        const uint32_t w = written.load (std::memory_order_relaxed);
        for (int i = 0; i < n; ++i) in[(w + (uint32_t) i) % kLen].store (0.5f * (l[i] + r[i]), std::memory_order_relaxed);
    }
    void pushOut (const float* l, const float* r, int n) noexcept
    {
        const uint32_t w = written.load (std::memory_order_relaxed);
        for (int i = 0; i < n; ++i) out[(w + (uint32_t) i) % kLen].store (0.5f * (l[i] + r[i]), std::memory_order_relaxed);
        written.store (w + (uint32_t) n, std::memory_order_release);
    }
};

//==============================================================================
/** The Saturation effect: CLEAN / TAPE / TUBE (SaturatorSettings::mode). Switching the mode glides the old one to
    the dry signal over one block, then the new one in from dry over the next (no click, no buffers). */
struct Saturator
{
    void prepare (double sr) { clean.prepare (sr); tape.prepare (sr); tube.prepare (sr); active = -1; fromDry = false; }
    void reset() noexcept { clean.reset(); tape.reset(); tube.reset(); active = -1; fromDry = false; }
    void startFromDry() noexcept { reset(); fromDry = true; }

    void process (float* l, float* r, int n, const SaturatorSettings& s) noexcept
    {
        const int want = juce::jlimit (0, (int) SaturatorSettings::numModes - 1, s.mode);
        if (active < 0) active = want;
        if (want != active)
        {
            auto st = s;
            st.mode = active; st.mix = 0.0f; st.outputDb = 0.0f;
            run (active, l, r, n, st);
            active = want;
            fromDry = true;
            return;
        }
        if (fromDry)
        {
            fromDry = false;
            if (active == SaturatorSettings::tape) tape.startFromDry();
            else if (active == SaturatorSettings::tube) tube.startFromDry();
            else clean.startFromDry();
        }
        run (active, l, r, n, s);
    }

    CleanSaturator clean;
    TapeSaturator tape;
    TubeSaturator tube;

    int activeMode() const noexcept { return active; }

    // ---- For the window (UI thread, static: computed from the settings, not from the running state) ----
    /** Steady input x (-1..1) -> output, as you hear it at a mid frequency. shift: TUBE bias shift. */
    static double transfer (const SaturatorSettings& s, double x, double shift = 0.0) noexcept
    {
        if (s.mode == SaturatorSettings::tape) return TapeSaturator::transfer (s, x);
        if (s.mode == SaturatorSettings::tube) return TubeSaturator::transfer (s, x, shift);
        return CleanSaturator::transfer (s, x);
    }
    /** How hard frequency f reaches the curve, relative (dB). */
    static double driveAtDb (const SaturatorSettings& s, double f, double sr) noexcept
    {
        if (s.mode == SaturatorSettings::tape) return TapeSaturator::driveAtDb (s, f, sr);
        if (s.mode == SaturatorSettings::tube) return TubeSaturator::driveAtDb (f, sr);
        return CleanSaturator::driveAtDb (f, sr);
    }
    /** What the effect does to the tone of quiet signals (dB, with MIX and OUTPUT): only TAPE colours it. */
    static double toneDb (const SaturatorSettings& s, double f, double sr) noexcept
    {
        if (s.mode == SaturatorSettings::tape) return TapeSaturator::toneDb (s, f, sr);
        return 20.0 * std::log10 ((double) dbToGain (s.outputDb, -200.0f) + 1e-12);
    }

private:
    void run (int m, float* l, float* r, int n, const SaturatorSettings& s) noexcept
    {
        if (m == SaturatorSettings::tape) tape.process (l, r, n, s);
        else if (m == SaturatorSettings::tube) tube.process (l, r, n, s);
        else clean.process (l, r, n, s);
    }
    int active = -1;
    bool fromDry = false;
};

//==============================================================================
/** One EQ band of a VoiceDesign (ParamEq band types). */
struct VoiceBand
{
    int type = ParamEq::Bell;
    float freq = 1000.0f, q = 1.0f, gainDb = 0.0f;
};

/** All settings of the Studio Voice chain at one moment: what it runs and what "Split into effects" writes.
    Order: EQ (high pass, then the profile's character or the learned match of the microphone) -> gate -> compressor
    -> second compressor (fast peak stage, Radio / Singing) -> saturation -> limiter. One EQ (user 13.11.). */
struct VoiceDesign
{
    static constexpr int kMaxMatch = 7;               // bands of a learned match
    static constexpr int kBands = 1 + kMaxMatch;      // high pass + character or match
    std::array<VoiceBand, kBands> bands {};
    int numBands = 0;
    GateSettings gate;
    CompSettings comp;
    bool comp2On = false;
    CompSettings comp2;
    SaturatorSettings sat;
    float ceilingDb = -1.0f;
};

/** Changes of the user on top of what Studio Voice chooses (its effects shown in the chain, 30.11., wish of the user:
    "an offset on top"): they stay while AMOUNT moves the chain. Frequencies, times and Q in octaves (x 2^offset), the
    rest added. bands: the EQ's bands after the high pass (the profile's character or the learned match), by place. At
    amount 0 Studio Voice still does nothing at all. */
struct VoiceOffsets
{
    static constexpr int kBands = 7;   // VoiceDesign::kMaxMatch
    float hpfOct = 0.0f;
    std::array<float, kBands> gainDb {}, freqOct {}, qOct {};
    float gateThrDb = 0.0f, gateRangeDb = 0.0f, gateReleaseOct = 0.0f;
    float compInputDb = 0.0f, compThrDb = 0.0f, compRatio = 0.0f, compAttackOct = 0.0f, compReleaseOct = 0.0f, compMakeupDb = 0.0f;
    float comp2ThrDb = 0.0f, comp2Ratio = 0.0f, comp2AttackOct = 0.0f, comp2ReleaseOct = 0.0f;
    float satDriveDb = 0.0f, satWarmth = 0.0f, satMix = 0.0f;   // warmth / mix in 0..1
    float ceilingDb = 0.0f;
};

/** A few biquads with cached coefficients (the same filters ParamEq runs for these bands). */
template <int N>
struct VoiceEq
{
    StereoBiquad filters[N], filters2[N];   // filters2: second section of a cut (24 dB/oct, like ParamEq)
    int numSections[N] {};
    float cache[N][4] {};
    void reset() noexcept { for (auto& f : filters) f.reset(); for (auto& f : filters2) f.reset(); for (auto& c : cache) c[0] = -1.0f; }
    void process (const std::array<VoiceBand, N>& bands, int num, double sr, float* l, float* r, int n) noexcept
    {
        BiquadLane lanes[2][2 * N];
        int count = 0;
        for (int k = 0; k < num; ++k)
        {
            const auto& b = bands[(size_t) k];
            if (ParamEq::typeUsesGain (b.type) && b.gainDb == 0.0f) continue;
            auto& c = cache[k];
            if (c[0] != (float) b.type || c[1] != b.gainDb || c[2] != b.freq || c[3] != b.q)
            {
                const int was = numSections[k];
                numSections[k] = ParamEq::sections (b.type, sr, b.freq, b.q, b.gainDb, filters[k].c, filters2[k].c);
                if (numSections[k] > 1 && was < 2) filters2[k].reset();
                c[0] = (float) b.type; c[1] = b.gainDb; c[2] = b.freq; c[3] = b.q;
            }
            for (int ch = 0; ch < 2; ++ch)
            {
                lanes[ch][count] = { &filters[k].c, &filters[k].z1[ch], &filters[k].z2[ch] };
                if (numSections[k] > 1) lanes[ch][count + 1] = { &filters2[k].c, &filters2[k].z1[ch], &filters2[k].z2[ch] };
            }
            count += numSections[k] > 1 ? 2 : 1;
        }
        runBiquads (l, r, n, lanes[0], count, lanes[1], count);
    }
};

/** Studio Voice: one knob (amount 0..1) and a profile run a whole vocal chain (VoiceDesign). The gate threshold
    follows the measured noise floor; the compressor's input gain levels the voice to the profile's target loudness
    (measured only while someone speaks), so its threshold can be fixed relative to that target. At amount 0 the
    signal passes untouched; EQ gains, gate range, ratios, leveling and drive all scale with the amount.

    Profiles (sources: mixing / podcast / broadcast guides, see CLAUDE.md): high pass 50-80 Hz, warmth shelf, mud cut 300-500 Hz,
    presence 2.5-4 kHz, air shelf 10-12 kHz; compression 2.5:1-4:1, radio with a second fast stage like a limiter. */
class StudioVoice
{
public:
    enum Profile { podcast = 0, radio, stream, singing, numProfiles };
    static juce::StringArray profileNames() { return { "Podcast", "Radio", "Stream", "Singing" }; }
    static juce::String profileHint (int p)
    {
        switch (p)
        {
            case radio:   return "Like a radio host: deep, full lows, dense and punchy, always up front";
            case stream:  return "Cuts through game audio: clear presence, no boom, strong gate against keyboard noise";
            case singing: return "Vocals over music: gentle compression that keeps the dynamics, air on top";
            default:      return "Clear and warm like a produced podcast: even level, a little presence";
        }
    }

    /** What the profile does at full amount. Compressor thresholds are relative to targetDb (the leveled voice).
        bands = the profile's character (used as it is without a learned microphone; with one it is part of the
        target the match aims for). */
    struct Recipe
    {
        float hpfHz;
        std::array<VoiceBand, 4> bands; int numBands;
        float gateRangeDb, gateReleaseMs;
        float compThrRel, compRatio, compKneeDb, compAttackMs, compReleaseMs;
        bool comp2On; float comp2ThrRel, comp2Ratio, comp2AttackMs, comp2ReleaseMs;
        float driveDb, warmth, satMix;
        float targetDb;        // speech level (RMS, dBFS) the leveling aims for
        float levelSeconds;    // how slowly the leveling follows
        float makeupAtDb;      // makeup = the reduction at targetDb + this (heavier compression needs a higher point)
    };
    static const Recipe& recipe (int profile) noexcept
    {
        using B = ParamEq::BandType;
        static const Recipe r[numProfiles] = {
            // More low end since 14.11. (user: "all a bit thin"): the high pass is 24 dB/oct since 13.11., so it sits
            // lower (it only removes rumble now, below the fundamentals of deep voices), the mud cuts are smaller and
            // narrower and higher up, and every profile has a warmth shelf.
            // podcast: HPF 60, +3 warmth shelf at 150, -2 dB mud at 300, +2.5 presence at 4k, +1.5 air at 10k; 3:1, 10 / 150 ms
            { 60.0f, {{ { B::LowShelf, 150.0f, 0.7f, 3.0f }, { B::Bell, 300.0f, 1.4f, -2.0f }, { B::Bell, 4000.0f, 1.0f, 2.5f },
                        { B::HighShelf, 10000.0f, 0.7f, 1.5f } }}, 4,
              -20.0f, 170.0f,  -4.0f, 3.0f, 6.0f, 10.0f, 150.0f,  false, 0.0f, 1.0f, 1.0f, 50.0f,
              3.0f, 0.3f, 0.2f,  -18.0f, 3.0f, 3.0f },
            // radio: HPF 50 + lift 100-300 Hz like a broadcast mic (RE20, +5), -2.5 dB boxiness at 500, broad +3 at 2.8k,
            // +2 air; 4:1 fast attack / slow release, then a fast 8:1 peak stage; denser saturation, louder target
            { 50.0f, {{ { B::LowShelf, 180.0f, 0.7f, 5.0f }, { B::Bell, 500.0f, 1.4f, -2.5f }, { B::Bell, 2800.0f, 0.7f, 3.0f },
                        { B::HighShelf, 9000.0f, 0.7f, 2.0f } }}, 4,
              -20.0f, 150.0f,  -8.0f, 4.0f, 4.0f, 5.0f, 250.0f,  true, 4.0f, 8.0f, 1.0f, 60.0f,
              6.0f, 0.5f, 0.35f,  -15.0f, 2.0f, 10.0f },
            // stream: HPF 80 (keyboard / desk thumps), +2 warmth at 150, -2 dB at 350, broad +3 presence at 3k, +1.5 at 8k;
            // 4:1, 5 / 120 ms
            { 80.0f, {{ { B::LowShelf, 150.0f, 0.7f, 2.0f }, { B::Bell, 350.0f, 1.2f, -2.0f }, { B::Bell, 3000.0f, 0.8f, 3.0f },
                        { B::HighShelf, 8000.0f, 0.7f, 1.5f } }}, 4,
              -26.0f, 150.0f,  -5.0f, 4.0f, 6.0f, 5.0f, 120.0f,  false, 0.0f, 1.0f, 1.0f, 50.0f,
              3.0f, 0.2f, 0.2f,  -18.0f, 2.0f, 3.0f },
            // singing: HPF 65, +2 warmth at 150, -1.5 dB at 350, +1.5 at 3.5k, +3 air shelf at 12k; 2.5:1 slow attack
            // (consonants pass), 200 ms release, a fast 4:1 stage only for peaks; light gate, slow leveling (keeps the dynamics)
            { 65.0f, {{ { B::LowShelf, 150.0f, 0.7f, 2.0f }, { B::Bell, 350.0f, 1.2f, -1.5f }, { B::Bell, 3500.0f, 1.0f, 1.5f },
                        { B::HighShelf, 12000.0f, 0.7f, 3.0f } }}, 4,
              -10.0f, 300.0f,  -3.0f, 2.5f, 10.0f, 20.0f, 200.0f,  true, 6.0f, 4.0f, 2.0f, 80.0f,
              4.0f, 0.4f, 0.3f,  -18.0f, 5.0f, 3.0f },
        };
        return r[juce::jlimit (0, numProfiles - 1, profile)];
    }

    /** The profile's character as a curve (its bands without the high pass), on the match grid. part: all bands, only
        the low shelf (warmth; with a learned mic it is part of the target, so it is only added where the mic lacks
        it), or all but the low shelf. */
    enum class Part { all, warmth, rest };
    static match::Curve character (int profile, double sr = 48000.0, Part part = Part::all)
    {
        const auto& rc = recipe (profile);
        match::Curve c {};
        for (int i = 0; i < match::kBands; ++i)
            for (int k = 0; k < rc.numBands; ++k)
            {
                const auto& b = rc.bands[(size_t) k];
                const bool warmth = b.type == ParamEq::LowShelf;
                if ((part == Part::warmth && ! warmth) || (part == Part::rest && warmth)) continue;
                c[(size_t) i] += (float) ParamEq::bandDb (b.type, sr, b.freq, b.q, b.gainDb, match::bandFreq (i));
            }
        return c;
    }

    /** Bands of a learned match (full strength); n = 0: none. */
    struct Match
    {
        std::array<VoiceBand, VoiceDesign::kMaxMatch> bands {};
        int n = 0;
        /** What "Learn my mic" heard besides the spectrum (30.11., wish of the user: "adapt the effects more to the
            microphone, like Ozone's Assistant from a piece of audio"): its pauses, speech level, spread of loud and quiet,
            peaks over RMS, rumble below the voice. learned = false: the profile's fixed choices. */
        bool learned = false;
        float noiseDb = -70.0f, speechDb = -24.0f, rangeDb = 10.0f, crestDb = 15.0f, rumbleDb = 0.0f;
        /** Peaks of the noise as the gate's detector sees them (instant attack, 5 ms release; 90th percentile of 20 ms
            pieces of the silence). -120 = not measured. RMS was 10 dB too low for the gate: noise opened it (user 30.11.). */
        float noisePeakDb = -120.0f;
    };

    /** The chain at amount t (0..1) for a measured noise floor and leveling gain (dB, at full amount). match: the
        learned EQ, which replaces the profile's fixed bands (nullptr / empty: the fixed bands). */
    static VoiceDesign design (int profile, float t, float noiseFloorDb, float levelGainDb, const Match* match = nullptr,
                               const VoiceOffsets* off = nullptr) noexcept
    {
        auto d = designRaw (profile, t, noiseFloorDb, levelGainDb, match);
        if (off != nullptr) applyOffsets (d, *off);
        return d;
    }

    /** The user's offsets onto a design, kept inside the ranges of the real effects (what Split writes). */
    static void applyOffsets (VoiceDesign& d, const VoiceOffsets& o) noexcept
    {
        auto oct = [] (float v, float octs, float lo, float hi) { return juce::jlimit (lo, hi, v * std::exp2 (octs)); };
        d.bands[0].freq = oct (d.bands[0].freq, o.hpfOct, 20.0f, 1000.0f);
        for (int k = 1; k < d.numBands; ++k)
        {
            auto& b = d.bands[(size_t) k];
            const auto i = (size_t) (k - 1);
            if (i >= (size_t) VoiceOffsets::kBands) break;
            b.gainDb = juce::jlimit (-24.0f, 24.0f, b.gainDb + o.gainDb[i]);
            b.freq = oct (b.freq, o.freqOct[i], 20.0f, 20000.0f);
            b.q = oct (b.q, o.qOct[i], 0.1f, 100.0f);
        }
        d.gate.thresholdDb = juce::jlimit (-80.0f, 0.0f, d.gate.thresholdDb + o.gateThrDb);
        d.gate.rangeDb = juce::jlimit (-80.0f, 0.0f, d.gate.rangeDb + o.gateRangeDb);
        d.gate.releaseMs = oct (d.gate.releaseMs, o.gateReleaseOct, 5.0f, 2000.0f);
        auto comp = [&] (CompSettings& c, float thr, float ratio, float att, float rel)
        {
            c.thresholdDb = juce::jlimit (-60.0f, 0.0f, c.thresholdDb + thr);
            c.ratio = juce::jlimit (1.0f, 20.0f, c.ratio + ratio);
            c.attackMs = oct (c.attackMs, att, 0.1f, 200.0f);
            c.releaseMs = oct (c.releaseMs, rel, 5.0f, 3000.0f);
        };
        comp (d.comp, o.compThrDb, o.compRatio, o.compAttackOct, o.compReleaseOct);
        d.comp.inputDb = juce::jlimit (-24.0f, 24.0f, d.comp.inputDb + o.compInputDb);
        d.comp.makeupDb = juce::jlimit (-12.0f, 24.0f, d.comp.makeupDb + o.compMakeupDb);
        comp (d.comp2, o.comp2ThrDb, o.comp2Ratio, o.comp2AttackOct, o.comp2ReleaseOct);
        d.sat.driveDb = juce::jlimit (0.0f, 24.0f, d.sat.driveDb + o.satDriveDb);
        d.sat.warmth = juce::jlimit (0.0f, 1.0f, d.sat.warmth + o.satWarmth);
        d.sat.mix = juce::jlimit (0.0f, 1.0f, d.sat.mix + o.satMix);
        d.ceilingDb = juce::jlimit (-30.0f, 0.0f, d.ceilingDb + o.ceilingDb);
    }

    static VoiceDesign designRaw (int profile, float t, float noiseFloorDb, float levelGainDb, const Match* match) noexcept
    {
        const auto& rc = recipe (profile);
        t = juce::jlimit (0.0f, 1.0f, t);
        VoiceDesign d;
        // Adapted to the learned microphone (30.11.; heuristics, see CLAUDE.md "Studio Voice passt sich an"):
        const bool learned = match != nullptr && match->learned;
        float hpfHz = rc.hpfHz, ratioScale = 1.0f, attackScale = 1.0f, driveScale = 1.0f, rangeScale = 1.0f;
        float gateAbove = 15.0f;   // gate threshold above the noise floor (RMS, measured live)
        float learnedGateDb = -120.0f, rangeCap = 0.0f;
        if (learned)
        {
            // Rumble below the voice (desk, wind, handling): the low cut goes up, at most to 1.5 x / 120 Hz.
            hpfHz = juce::jmin (120.0f, hpfHz * (1.0f + juce::jlimit (0.0f, 6.0f, match->rumbleDb) / 12.0f));
            // A voice that swings a lot between loud and quiet gets more compression, an even one less.
            ratioScale = juce::jlimit (0.75f, 1.5f, match->rangeDb / 10.0f);
            // Peaks far above the RMS (plosives, close mic): the compressor grabs faster, saturation drives less hard.
            attackScale = match->crestDb > 18.0f ? 0.6f : match->crestDb < 12.0f ? 1.3f : 1.0f;
            driveScale = match->crestDb < 12.0f ? 0.6f : match->crestDb > 18.0f ? 1.2f : 1.0f;
            // Gate: above the noise's peaks (what its detector sees), but below the voice; a quiet room needs little
            // range, a noisy one more: the pauses end up at least 45 dB under the leveled voice.
            const float snr = match->speechDb - match->noiseDb;
            rangeScale = snr > 45.0f ? 0.5f : snr < 25.0f ? 1.3f : 1.0f;
            rangeCap = snr - 45.0f;
            if (match->noisePeakDb > -120.0f)
                learnedGateDb = juce::jmin (match->noisePeakDb + 6.0f, match->speechDb - 3.0f);
            else
            {
                noiseFloorDb = juce::jmax (noiseFloorDb, match->noiseDb);
                gateAbove = juce::jlimit (12.0f, 18.0f, 0.35f * snr);
            }
        }
        d.bands[0] = { ParamEq::LowCut, 40.0f * std::pow (hpfHz / 40.0f, t), 0.707f, 0.0f };
        d.numBands = 1;
        if (match != nullptr && match->n > 0)
            for (int k = 0; k < match->n && d.numBands < VoiceDesign::kBands; ++k) { auto b = match->bands[(size_t) k]; b.gainDb *= t; d.bands[(size_t) d.numBands++] = b; }
        else
            for (int k = 0; k < rc.numBands; ++k) { auto b = rc.bands[(size_t) k]; b.gainDb *= t; d.bands[(size_t) d.numBands++] = b; }
        // The live floor (RMS of the pauses) still counts when the room gets noisier than when it was learned.
        d.gate.thresholdDb = juce::jlimit (-75.0f, learned ? -25.0f : -38.0f, juce::jmax (learnedGateDb, noiseFloorDb + gateAbove));
        d.gate.rangeDb = juce::jmax (-40.0f, juce::jmin (rc.gateRangeDb * rangeScale, learned ? rangeCap : 0.0f)) * t;
        d.gate.attackMs = 2.0f;
        d.gate.holdMs = 150.0f;
        d.gate.releaseMs = rc.gateReleaseMs;
        d.comp.inputDb = levelGainDb * t;
        d.comp.thresholdDb = rc.targetDb + rc.compThrRel;
        d.comp.ratio = 1.0f + (juce::jmax (1.2f, rc.compRatio * ratioScale) - 1.0f) * t;
        d.comp.kneeDb = rc.compKneeDb;
        d.comp.attackMs = rc.compAttackMs * attackScale;
        d.comp.releaseMs = rc.compReleaseMs;
        d.comp.makeupDb = -d.comp.staticGainDb (rc.targetDb + rc.makeupAtDb);   // speech comes out about as loud as the target
        d.comp.autoMakeup = false;
        d.comp2On = rc.comp2On;
        d.comp2.inputDb = 0.0f;
        d.comp2.thresholdDb = rc.targetDb + rc.comp2ThrRel;
        d.comp2.ratio = 1.0f + (rc.comp2Ratio - 1.0f) * t;
        d.comp2.kneeDb = 3.0f;
        d.comp2.attackMs = rc.comp2AttackMs * attackScale;
        d.comp2.releaseMs = rc.comp2ReleaseMs;
        d.comp2.makeupDb = 0.0f;
        d.comp2.autoMakeup = false;
        d.sat.driveDb = rc.driveDb * driveScale * t;
        d.sat.warmth = rc.warmth;
        d.sat.mix = rc.satMix;
        d.sat.outputDb = 0.0f;
        d.ceilingDb = -1.0f;
        return d;
    }

    /** Message thread: the learned EQ to run (n = 0: the profile's fixed bands). Double-buffered: the audio thread
        reads the side published last. */
    void setMatch (const Match& m) noexcept
    {
        const int next = 1 - activeMatch.load (std::memory_order_acquire);
        matches[(size_t) next] = m;
        activeMatch.store (next, std::memory_order_release);
    }
    Match getMatch() const noexcept { return matches[(size_t) activeMatch.load (std::memory_order_acquire)]; }

    void prepare (double sampleRate)
    {
        sr = sampleRate;
        reset();
    }

    /** Back to the start (also forgets the measured noise floor and level). */
    void reset() noexcept
    {
        eq.reset();
        gate.prepare (sr);
        comp.prepare (sr);
        comp2.prepare (sr);
        sat.prepare (sr);
        limiter.prepare (sr);
        noiseDb = -70.0f;
        noiseSeeded = false;
        levelPow = -1.0f;
        levelGain.store (0.0f, std::memory_order_relaxed);
        compGr.store (0.0f, std::memory_order_relaxed);
        gateOpen.store (1.0f, std::memory_order_relaxed);
    }

    /** Audio thread. amount 0..1; at 0 nothing happens (and the state restarts when it comes back). */
    void process (float* l, float* r, int n, int profile, float amount, const VoiceOffsets* off = nullptr) noexcept
    {
        if (amount <= 0.0005f) { if (! idle) { reset(); idle = true; } return; }
        idle = false;
        if (profile != lastProfile) { lastProfile = profile; levelPow = -1.0f; }

        const auto& m = matches[(size_t) activeMatch.load (std::memory_order_acquire)];
        const auto d0 = design (profile, amount, noiseDb, levelGainDb(), &m, off);
        eq.process (d0.bands, d0.numBands, sr, l, r, n);
        // Measure after the EQ: noise floor (pauses) and speech level, once per block.
        measure (l, r, n, profile);
        const auto d = design (profile, amount, noiseDb, levelGainDb(), &m, off);

        gate.process (l, r, n, d.gate);
        comp.process (l, r, n, d.comp);
        float gr = comp.lastGr;
        comp1Gr.store (comp.lastGr, std::memory_order_relaxed);
        if (d.comp2On) { comp2.process (l, r, n, d.comp2); gr += comp2.lastGr; comp2Gr.store (comp2.lastGr, std::memory_order_relaxed); }
        sat.process (l, r, n, d.sat);
        limiter.process (l, r, n, d.ceilingDb);

        compGr.store (gr, std::memory_order_relaxed);
        gateOpen.store (gate.shownGain.load (std::memory_order_relaxed), std::memory_order_relaxed);
        levelGain.store (d.comp.inputDb, std::memory_order_relaxed);
    }

    /** Audio thread: only measures noise floor and speech level (Studio Voice heading a rack of real blocks runs
        nothing itself: Engine::updateVoiceRacks turns the blocks with what it measures here, after its EQ). */
    void analyse (const float* l, const float* r, int n, int profile) noexcept
    {
        if (profile != lastProfile) { lastProfile = profile; levelPow = -1.0f; }
        measure (l, r, n, profile);
    }

    /** The settings right now (message thread: what "Split into effects" writes). */
    VoiceDesign current (int profile, float amount, const VoiceOffsets* off = nullptr) const noexcept
    {
        const auto m = getMatch();
        return design (profile, amount, noiseFloorDb.load (std::memory_order_relaxed), fullLevelGain.load (std::memory_order_relaxed), &m, off);
    }

    // For the UI (any thread)
    std::atomic<float> levelGain { 0.0f };     // dB the leveling adds now (at the current amount)
    std::atomic<float> compGr { 0.0f };        // compression of both stages, dB
    std::atomic<float> comp1Gr { 0.0f }, comp2Gr { 0.0f };   // of each stage (its effects shown in the chain)
    std::atomic<float> gateOpen { 1.0f };      // gate gain 0..1
    std::atomic<float> noiseFloorDb { -70.0f };
    std::atomic<float> fullLevelGain { 0.0f }; // leveling gain at full amount

private:
    float levelGainDb() const noexcept
    {
        const auto& rc = recipe (lastProfile);
        if (levelPow <= 0.0f)
        {
            // Nothing heard yet: start from the level "Learn my mic" heard (no slow climb at the start).
            const auto& m = matches[(size_t) activeMatch.load (std::memory_order_acquire)];
            return m.learned ? juce::jlimit (-12.0f, 18.0f, rc.targetDb - m.speechDb) : 0.0f;
        }
        return juce::jlimit (-12.0f, 18.0f, rc.targetDb - 10.0f * std::log10 (levelPow + 1.0e-12f));
    }

    void measure (const float* l, const float* r, int n, int profile) noexcept
    {
        if (n <= 0) return;
        if (! noiseSeeded)
        {
            const auto& m = matches[(size_t) activeMatch.load (std::memory_order_acquire)];
            if (m.learned) noiseDb = juce::jlimit (-90.0f, -30.0f, m.noiseDb);
            noiseSeeded = true;
        }
        double sum = 0.0;
        for (int i = 0; i < n; ++i) sum += (double) l[i] * l[i] + (double) r[i] * r[i];
        const float ms = (float) (sum / (2.0 * n));
        const float db = 10.0f * std::log10 (ms + 1.0e-12f);
        const float secs = (float) n / (float) sr;
        // Noise floor: falls quickly to quiet blocks, rises only slowly (someone talking for long keeps it down).
        if (db < noiseDb) noiseDb += (db - noiseDb) * (1.0f - std::exp (-secs / 0.3f));
        else              noiseDb += juce::jmin (db - noiseDb, 0.5f * secs);
        noiseDb = juce::jlimit (-90.0f, -30.0f, noiseDb);
        // Speech level: only blocks clearly above the noise.
        if (db > noiseDb + 10.0f && db > -65.0f)
        {
            if (levelPow <= 0.0f) levelPow = ms;
            else levelPow += (ms - levelPow) * (1.0f - std::exp (-secs / recipe (profile).levelSeconds));
        }
        noiseFloorDb.store (noiseDb, std::memory_order_relaxed);
        fullLevelGain.store (levelGainDb(), std::memory_order_relaxed);
    }

    double sr = 48000.0;
    VoiceEq<VoiceDesign::kBands> eq;
    std::array<Match, 2> matches {};
    std::atomic<int> activeMatch { 0 };
    Gate gate;
    Compressor comp, comp2;
    Saturator sat;
    Limiter limiter;
    float noiseDb = -70.0f;
    bool noiseSeeded = false;   // the first measurement starts from the learned noise floor
    float levelPow = -1.0f;   // mean power of speech (< 0: nothing heard yet)
    int lastProfile = 0;
    bool idle = true;
};
} // namespace hydra::dsp
