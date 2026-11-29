#include "FxUnits.h"

// The Saturation block and its window.

namespace hydra::fxui
{
namespace
{
//==============================================================================
// Saturation window (27.11., wish of the user: "understand what the saturator does, live"): the curve with the
// signal on it, the spectrum (what is added), the signal path with live values, tone / drive by frequency.
namespace satui
{
constexpr double kViewSr = 48000.0;   // the frequency pictures (the shapes hardly change with the rate)
using dsp::SaturatorScope;
using SS = dsp::SaturatorSettings;

/** What the panel reads from the audio thread 30 times a second; the views draw from it. */
struct Live
{
    static constexpr int kN = SaturatorScope::kLen;
    std::array<float, kN> in {}, out {};        // oldest first
    std::vector<float> specIn, specOut, specAdd; // dBFS per FFT bin, smoothed
    bool flowing = false;                        // audio arrived recently
    float peakIn = 0, rmsIn = 0, rmsAdd = 0, levelDb = 0, shift = 0, zoom = 0.5f;
    int mode = 0;
};

inline juce::String dbText (float lin, int dec = 1) { return lin > 1.0e-6f ? juce::String (gainToDb (lin), dec) : juce::String ("-inf"); }

/** Card background inside a card (darker plot area). */
inline void plotBackground (juce::Graphics& g, juce::Rectangle<float> r)
{
    g.setColour (theme::bg.withAlpha (theme::light() ? 0.35f : 0.55f));
    g.fillRoundedRectangle (r, theme::deep() ? 3.0f : 6.0f);
}

inline void dashedLine (juce::Graphics& g, juce::Line<float> l, float w = 1.0f)
{
    juce::Path p, d;
    p.startNewSubPath (l.getStart()); p.lineTo (l.getEnd());
    const float dashes[] = { 4.0f, 4.0f };
    juce::PathStrokeType (w).createDashedStroke (d, p, dashes, 2);
    g.fillPath (d);
}

//------------------------------------------------------------------------------
/** Input -> output: the curve of the current settings, the untouched diagonal, and the last samples of the signal
    as dots (where your audio sits on the curve right now). Zooms to the signal's peaks. */
class Transfer final : public juce::Component, public juce::SettableTooltipClient
{
public:
    Transfer (SaturationFx& f, const Live& l) : fx (f), live (l)
    {
        setTooltip ("Input (right) against output (up). Dashed: nothing changes. Coloured line: the curve at these settings. "
                    "Dots: your signal right now - the further they leave the dashed line, the more the saturator works. "
                    "When the dots draw a loop instead of a line, the stage has memory: TAPE's filters, TUBE's bias that "
                    "loud peaks push away. The view zooms to the loudest peaks");
    }
    void paint (juce::Graphics& g) override
    {
        auto area = getLocalBounds().toFloat();
        plotBackground (g, area);
        const float side = juce::jmin (area.getWidth(), area.getHeight()) - 28.0f;
        const auto plot = juce::Rectangle<float> (side, side).withCentre (area.getCentre().translated (6.0f, -4.0f));
        const float R = live.zoom;
        auto px = [&] (double x) { return plot.getCentreX() + (float) (x / R) * plot.getWidth() * 0.5f; };
        auto py = [&] (double y) { return plot.getCentreY() - (float) (y / R) * plot.getHeight() * 0.5f; };

        g.setColour (theme::outline.withAlpha (0.35f));
        g.drawRect (plot, 1.0f);
        g.drawHorizontalLine ((int) plot.getCentreY(), plot.getX(), plot.getRight());
        g.drawVerticalLine ((int) plot.getCentreX(), plot.getY(), plot.getBottom());
        g.setColour (theme::textFaint);
        dashedLine (g, { px (-R), py (-R), px (R), py (R) });

        g.saveState();
        g.reduceClipRegion (plot.toNearestInt());
        const auto s = fx.settings();
        const auto col = fx.on->isOn() ? theme::fxSaturation : theme::textFaint;
        const int shown = 1536;
        // An asymmetric curve also makes DC, which the effect removes (DC blocker): the curve is drawn shifted by what
        // this signal's DC is, so it sits where the dots are.
        double dc = 0.0;
        if (live.flowing && s.mode != SS::tape)
        {
            for (int i = Live::kN - shown; i < Live::kN; ++i)
                dc += live.out[(size_t) i] - dsp::Saturator::transfer (s, live.in[(size_t) i], live.shift);
            dc /= shown;
        }
        auto curvePath = [&] (double shift)
        {
            juce::Path p;
            const int steps = juce::jmax (32, (int) plot.getWidth());
            for (int i = 0; i <= steps; ++i)
            {
                const double x = -R + 2.0 * R * i / steps;
                const auto pt = juce::Point<float> (px (x), py (dsp::Saturator::transfer (s, x, shift) + dc));
                if (i == 0) p.startNewSubPath (pt); else p.lineTo (pt);
            }
            return p;
        };
        // Dots first, the curve on top.
        if (live.flowing)
        {
            g.setColour (theme::text.withAlpha (theme::light() ? 0.30f : 0.22f));
            for (int i = Live::kN - shown; i < Live::kN; ++i)
                g.fillRect (px (live.in[(size_t) i]) - 1.0f, py (live.out[(size_t) i]) - 1.0f, 2.0f, 2.0f);
        }
        if (s.mode == SS::tube && live.shift > 0.004f)
        {
            g.setColour (col.withAlpha (0.4f));
            g.strokePath (curvePath (live.shift), juce::PathStrokeType (1.2f));
        }
        g.setColour (col);
        g.strokePath (curvePath (0.0), juce::PathStrokeType (2.0f));
        g.restoreState();

        g.setFont (theme::font (9.5f, true));
        g.setColour (theme::textDim);
        g.drawText ("IN", juce::Rectangle<float> (plot.getRight() - 30.0f, plot.getBottom() + 2.0f, 30.0f, 12.0f), juce::Justification::centredRight);
        g.drawText ("OUT", juce::Rectangle<float> (plot.getX() - 26.0f, plot.getY(), 24.0f, 12.0f), juce::Justification::centredRight);
        g.setFont (theme::font (9.5f));
        g.drawText ("edges = " + juce::String (juce::roundToInt (gainToDb (R))) + " dBFS", juce::Rectangle<float> (plot.getX(), plot.getBottom() + 2.0f, 120.0f, 12.0f),
                    juce::Justification::centredLeft);
        if (s.mode == SS::tube && live.shift > 0.004f)
            g.drawText ("faint: pushed by grid current", plot.withTrimmedBottom (plot.getHeight() - 14.0f).reduced (4.0f, 0.0f), juce::Justification::centredRight);
        if (! live.flowing)
        {
            g.setColour (theme::textDim);
            g.setFont (theme::font (11.0f));
            g.drawText (fx.on->isOn() ? "waiting for audio" : "effect is off", plot.withTrimmedTop (plot.getHeight() * 0.62f), juce::Justification::centredTop);
        }
    }

private:
    SaturationFx& fx;
    const Live& live;
};

//------------------------------------------------------------------------------
/** Log frequency axis shared by the spectrum and the response. */
struct FreqAxis
{
    juce::Rectangle<float> r;
    float x (double f) const { return r.getX() + r.getWidth() * (float) (std::log (f / 20.0) / std::log (1000.0)); }
    double f (float px) const { return 20.0 * std::pow (1000.0, (double) ((px - r.getX()) / juce::jmax (1.0f, r.getWidth()))); }
    void grid (juce::Graphics& g) const
    {
        g.setFont (theme::font (9.0f));
        for (double f0 : { 50.0, 100.0, 200.0, 500.0, 1000.0, 2000.0, 5000.0, 10000.0 })
        {
            const bool major = f0 == 100.0 || f0 == 1000.0 || f0 == 10000.0;
            g.setColour (theme::outline.withAlpha (major ? 0.45f : 0.2f));
            g.drawVerticalLine ((int) x (f0), r.getY(), r.getBottom());
            g.setColour (theme::textFaint);
            g.drawText (f0 >= 1000.0 ? juce::String ((int) (f0 / 1000.0)) + "k" : juce::String ((int) f0),
                        juce::Rectangle<float> (x (f0) - 15.0f, r.getBottom() + 1.0f, 30.0f, 11.0f), juce::Justification::centred);
        }
    }
};

/** Spectrum: the input (grey area), the output (line) and what the saturator adds or changes (coloured area). With
    a tone you see its harmonics appear; with music the coloured area shows where the colour goes. */
class Spectrum final : public juce::Component, public juce::SettableTooltipClient
{
public:
    Spectrum (SaturationFx& f, const Live& l) : fx (f), live (l)
    {
        setTooltip ("Grey: the input. Line: the output. Coloured: the difference - the harmonics and changes the saturator "
                    "adds (TAPE also shows its bump and top here). Play a single note or tone to see the harmonics clearly");
    }
    void paint (juce::Graphics& g) override
    {
        auto area = getLocalBounds().toFloat();
        plotBackground (g, area);
        FreqAxis ax { area.reduced (28.0f, 8.0f).withTrimmedBottom (10.0f).withTrimmedLeft (-4.0f) };
        const auto& r = ax.r;
        ax.grid (g);
        auto yOf = [&] (float db) { return r.getY() + r.getHeight() * juce::jlimit (0.0f, 1.0f, -db / kRangeDb); };
        g.setFont (theme::font (9.0f));
        for (float db = -20.0f; db > -kRangeDb; db -= 20.0f)
        {
            g.setColour (theme::outline.withAlpha (0.2f));
            g.drawHorizontalLine ((int) yOf (db), r.getX(), r.getRight());
            g.setColour (theme::textFaint);
            g.drawText (juce::String ((int) db), juce::Rectangle<float> (area.getX() + 2.0f, yOf (db) - 6.0f, 22.0f, 12.0f), juce::Justification::centredRight);
        }
        if (live.specIn.empty() || ! live.flowing)
        {
            g.setColour (theme::textDim);
            g.setFont (theme::font (11.0f));
            g.drawText (fx.on->isOn() ? "waiting for audio" : "effect is off", r, juce::Justification::centred);
            return;
        }
        const int nb = (int) live.specIn.size();
        const double binHz = kViewSr / (2.0 * (nb - 1));
        auto column = [&] (const std::vector<float>& sp, float x0)
        {
            // Highest bin under this pixel column (or the nearest one below 1 bin per column).
            const double f0 = ax.f (x0), f1 = ax.f (x0 + 1.0f);
            if (f1 - f0 < binHz)   // less than a bin per pixel (the bass): interpolate, no stairs
            {
                const double fb = juce::jlimit (1.0, (double) (nb - 2), 0.5 * (f0 + f1) / binHz);
                const int b = (int) fb;
                const float t = (float) (fb - b);
                return sp[(size_t) b] + t * (sp[(size_t) b + 1] - sp[(size_t) b]);
            }
            int b0 = (int) std::floor (f0 / binHz), b1 = (int) std::ceil (f1 / binHz);
            b0 = juce::jlimit (1, nb - 1, b0); b1 = juce::jlimit (b0, nb - 1, b1);
            float m = -200.0f;
            for (int b = b0; b <= b1; ++b) m = juce::jmax (m, sp[(size_t) b]);
            return m;
        };
        auto path = [&] (const std::vector<float>& sp, bool closed)
        {
            juce::Path p;
            bool started = false;
            for (float x0 = r.getX(); x0 < r.getRight(); x0 += 1.0f)
            {
                const float y = yOf (column (sp, x0));
                if (! started) { p.startNewSubPath (x0, closed ? r.getBottom() : y); if (closed) p.lineTo (x0, y); started = true; }
                else p.lineTo (x0, y);
            }
            if (closed) { p.lineTo (r.getRight(), r.getBottom()); p.closeSubPath(); }
            return p;
        };
        const auto col = fx.on->isOn() ? theme::fxSaturation : theme::textFaint;
        g.saveState();
        g.reduceClipRegion (r.toNearestInt());
        g.setColour (theme::text.withAlpha (theme::light() ? 0.16f : 0.12f));
        g.fillPath (path (live.specIn, true));
        g.setColour (col.withAlpha (0.45f));
        g.fillPath (path (live.specAdd, true));
        g.setColour (col.withAlpha (0.95f));
        g.strokePath (path (live.specOut, false), juce::PathStrokeType (1.2f));
        g.restoreState();

        g.setFont (theme::font (9.5f, true));
        g.setColour (theme::textDim);
        g.drawText ("grey in   line out   colour = added", r.withHeight (14.0f).reduced (4.0f, 0.0f), juce::Justification::centredRight);
    }

private:
    static constexpr float kRangeDb = 110.0f;
    SaturationFx& fx;
    const Live& live;
};

//------------------------------------------------------------------------------
/** The signal path of the mode as boxes, each with what it does now (live values). */
class SignalPath final : public juce::Component
{
public:
    SignalPath (SaturationFx& f, const Live& l) : fx (f), live (l) {}
    void paint (juce::Graphics& g) override
    {
        struct Box { juce::String title, value; float bar = -1.0f; bool key = false; };
        const auto s = fx.settings();
        std::vector<Box> boxes;
        boxes.push_back ({ "IN", live.flowing ? "peak " + dbText (live.peakIn) + " dBFS" : juce::String ("no signal") });
        const juce::String drive = (s.driveDb >= 0 ? "+" : "") + juce::String (s.driveDb, 1) + " dB";
        const juce::String warm = juce::String (juce::roundToInt (s.warmth * 100.0f)) + " %";
        if (s.mode == SS::tape)
        {
            static const char* tau[] = { "70 us IEC", "50 us NAB", "17.5 us AES" };
            static const char* ips[] = { "7.5 ips", "15 ips", "30 ips" };
            const auto h = dsp::TapeSaturator::headEq (s.speed, s.warmth, kViewSr);
            boxes.push_back ({ "RECORD EQ", "highs up to +6 dB, " + juce::String (tau[juce::jlimit (0, 2, s.speed)]) });
            boxes.push_back ({ "MAGNETIC TAPE", juce::String (ips[juce::jlimit (0, 2, s.speed)]) + ", drive " + drive, -1.0f, true });
            boxes.push_back ({ "PLAYBACK EQ", "highs back down: level flat" });
            boxes.push_back ({ "HEAD", "bump " + juce::String (juce::roundToInt (h.bumpHz)) + " Hz +" + juce::String (h.bumpDb, 1) + " dB, top "
                                       + (h.lpHz > 0 ? juce::String (h.lpHz / 1000.0, 1) + " kHz" : juce::String ("open")) });
        }
        else if (s.mode == SS::tube)
        {
            const double b = dsp::TubeSaturator::biasOf (s);
            boxes.push_back ({ "GRID", "less sub bass and top drive it" });
            boxes.push_back ({ "TRIODE", "bias " + juce::String (b, 2) + (live.shift > 0.004f ? " -> " + juce::String (b - live.shift, 2) : juce::String()),
                               (float) (live.shift / dsp::TubeSaturator::maxShift()), true });
            boxes.push_back ({ "TRANSFORMER", "loud bass gets denser" });
        }
        else
        {
            boxes.push_back ({ "HIGHS -4 dB", "only into the curve" });
            boxes.push_back ({ "SOFT CURVE", "drive " + drive + ", warmth " + warm, -1.0f, true });
        }
        boxes.push_back ({ "ADDED", live.flowing && live.rmsIn > 1.0e-6f ? dbText (live.rmsAdd / live.rmsIn) + " dB vs signal" : juce::String ("-") });
        boxes.push_back ({ "MIX / OUT", juce::String (juce::roundToInt (s.mix * 100.0f)) + " %, " + (s.outputDb >= 0 ? "+" : "") + juce::String (s.outputDb, 1) + " dB" });

        const auto col = fx.on->isOn() ? theme::fxSaturation : theme::textFaint;
        auto r = getLocalBounds().toFloat();
        const float arrow = 14.0f;
        const int n = (int) boxes.size();
        const float w = (r.getWidth() - arrow * (float) (n - 1)) / (float) n;
        for (int i = 0; i < n; ++i)
        {
            const auto& b = boxes[(size_t) i];
            auto br = juce::Rectangle<float> (r.getX() + (float) i * (w + arrow), r.getY(), w, r.getHeight());
            plotBackground (g, br);
            g.setColour (b.key ? col : theme::outline.withAlpha (0.5f));
            g.drawRoundedRectangle (br.reduced (0.5f), theme::deep() ? 3.0f : 6.0f, b.key ? 1.5f : 1.0f);
            auto tr = br.reduced (7.0f, 5.0f);
            g.setColour (b.key ? col : theme::text);
            g.setFont (theme::font (10.0f, true));
            g.drawFittedText (b.title, tr.removeFromTop (14.0f).toNearestInt(), juce::Justification::centredLeft, 1, 0.8f);
            if (b.bar >= 0.0f)
            {
                auto bar = tr.removeFromBottom (4.0f);
                g.setColour (theme::outline.withAlpha (0.4f));
                g.fillRoundedRectangle (bar, 2.0f);
                g.setColour (col);
                g.fillRoundedRectangle (bar.withWidth (bar.getWidth() * juce::jlimit (0.0f, 1.0f, b.bar)), 2.0f);
                tr.removeFromBottom (2.0f);
            }
            g.setColour (theme::textDim);
            g.setFont (theme::font (9.5f));
            g.drawFittedText (b.value, tr.toNearestInt(), juce::Justification::topLeft, 2, 0.8f);
            if (i < n - 1)
            {
                g.setColour (theme::textFaint);
                const float ax = br.getRight() + arrow * 0.5f, ay = br.getCentreY();
                juce::Path p;
                p.addTriangle (ax - 3.0f, ay - 4.0f, ax - 3.0f, ay + 4.0f, ax + 3.0f, ay);
                g.fillPath (p);
            }
        }
    }

private:
    SaturationFx& fx;
    const Live& live;
};

//------------------------------------------------------------------------------
/** By frequency: how hard each frequency hits the curve (dashed) and what the effect does to the tone (solid). */
class Response final : public juce::Component, public juce::SettableTooltipClient
{
public:
    explicit Response (SaturationFx& f) : fx (f)
    {
        setTooltip ("Dashed: how hard each frequency is driven into the curve (higher = saturates earlier). TAPE drives the "
                    "highs harder (record EQ), TUBE and CLEAN the highs softer. Solid: what the effect does to the tone of "
                    "quiet signals - flat except TAPE (head bump, top)");
    }
    void paint (juce::Graphics& g) override
    {
        auto area = getLocalBounds().toFloat();
        plotBackground (g, area);
        FreqAxis ax { area.reduced (26.0f, 8.0f).withTrimmedBottom (10.0f).withTrimmedLeft (-4.0f) };
        const auto& r = ax.r;
        ax.grid (g);
        auto yOf = [&] (double db) { return r.getCentreY() - (float) (db / kSpan) * r.getHeight() * 0.5f; };
        g.setFont (theme::font (9.0f));
        for (double db : { -12.0, -6.0, 0.0, 6.0, 12.0 })
        {
            g.setColour (theme::outline.withAlpha (db == 0.0 ? 0.5f : 0.2f));
            g.drawHorizontalLine ((int) yOf (db), r.getX(), r.getRight());
            g.setColour (theme::textFaint);
            g.drawText ((db > 0 ? "+" : "") + juce::String ((int) db), juce::Rectangle<float> (area.getX() + 2.0f, yOf (db) - 6.0f, 22.0f, 12.0f),
                        juce::Justification::centredRight);
        }
        const auto s = fx.settings();
        auto curve = [&] (bool drive)
        {
            juce::Path p;
            for (float x0 = r.getX(); x0 <= r.getRight(); x0 += 2.0f)
            {
                const double f = ax.f (x0);
                const double db = drive ? dsp::Saturator::driveAtDb (s, f, kViewSr) : dsp::Saturator::toneDb (s, f, kViewSr);
                const auto pt = juce::Point<float> (x0, yOf (juce::jlimit (-kSpan, kSpan, db)));
                if (x0 == r.getX()) p.startNewSubPath (pt); else p.lineTo (pt);
            }
            return p;
        };
        const auto col = fx.on->isOn() ? theme::fxSaturation : theme::textFaint;
        juce::Path dashed;
        const float dashes[] = { 4.0f, 3.0f };
        juce::PathStrokeType (1.3f).createDashedStroke (dashed, curve (true), dashes, 2);
        g.setColour (theme::text.withAlpha (0.7f));
        g.fillPath (dashed);
        g.setColour (col);
        g.strokePath (curve (false), juce::PathStrokeType (2.0f));
        g.setFont (theme::font (9.5f, true));
        g.setColour (theme::textDim);
        g.drawText ("solid tone   dashed drive", r.withHeight (14.0f).reduced (4.0f, 0.0f), juce::Justification::centredRight);
    }

private:
    static constexpr double kSpan = 12.0;
    SaturationFx& fx;
};

//------------------------------------------------------------------------------
class Panel final : public AdvancedPanel
{
public:
    Panel (UiContext& c, SaturationFx& f)
        : fx (f), scope (f.openScope()), transfer (f, live), spectrum (f, live), path (f, live), response (f),
          on (c, *f.on, "ON", theme::fxSaturation),
          mode (c, *f.mode, theme::fxSaturation, { "CLEAN", "TAPE", "TUBE" }),
          speed (c, *f.speed, theme::fxSaturation, { "7.5 IPS", "15 IPS", "30 IPS" }),
          drive (c, *f.drive, "DRIVE", theme::fxSaturation), warmth (c, *f.warmth, "WARMTH", theme::fxSaturation),
          mix (c, *f.mix, "MIX", theme::fxSaturation), output (c, *f.output, "OUTPUT", theme::fxSaturation)
    {
        scope.views.fetch_add (1);
        showValues ({ &drive, &warmth, &mix, &output });
        for (juce::Component* k : std::initializer_list<juce::Component*> { &transfer, &spectrum, &path, &response, &on, &mode, &speed,
                                                                            &drive, &warmth, &mix, &output, &info })
            addAndMakeVisible (k);
        hann.resize ((size_t) Live::kN);
        for (int i = 0; i < Live::kN; ++i) hann[(size_t) i] = 0.5f - 0.5f * std::cos (juce::MathConstants<float>::twoPi * (float) i / (float) (Live::kN - 1));
        fftBuf.resize ((size_t) Live::kN * 2);
        info.setText ("Saturation\nA saturator bends loud parts of the signal a little (the curve on the left). That bending adds "
                      "harmonics - new tones at 2x, 3x, 4x ... the frequency - and makes peaks denser. Quiet parts stay as they are.\n\n"
                      "CLEAN: a neutral soft curve.\nTAPE: a tape machine. The highs are boosted into the tape and taken back on "
                      "playback, so they saturate first (softer cymbals and transients), mostly the 3rd harmonic, plus the "
                      "machine's head bump and top.\nTUBE: a triode stage. Warm 2nd harmonic, loud peaks push the tube's "
                      "operating point (the faint curve), the transformer thickens loud bass.\n\n"
                      "Play a single note to see the harmonics in the spectrum.");
        setSize (920, 2 * kPad + kTop + kGap + kPath + kGap + kBottom);
    }
    ~Panel() override { scope.views.fetch_sub (1); }

    void resized() override
    {
        cards.clear();
        auto r = getLocalBounds().reduced (kPad);
        {
            auto top = r.removeFromTop (kTop);
            const auto left = top.removeFromLeft (310);
            transfer.setBounds (card (left, "Curve: input -> output").withTrimmedTop (2));
            top.removeFromLeft (kGap);
            spectrum.setBounds (card (top, "Spectrum").withTrimmedTop (2));
            info.setBounds (captionSlot (top, 20).withSizeKeepingCentre (InfoButton::kSize, InfoButton::kSize));
        }
        r.removeFromTop (kGap);
        path.setBounds (card (r.removeFromTop (kPath), "Signal path (live)").withTrimmedTop (2));
        r.removeFromTop (kGap);
        auto bottom = r.removeFromTop (kBottom);
        const auto left = bottom.removeFromLeft (380);
        response.setBounds (card (left, "By frequency").withTrimmedTop (2));
        bottom.removeFromLeft (kGap);
        auto set = card (bottom, "Settings");
        on.setBounds (captionSlot (bottom, 44));
        auto bar = set.removeFromTop (22).withTrimmedTop (2);
        speed.setVisible (shownMode == SS::tape);
        if (speed.isVisible()) { speed.setBounds (bar.removeFromRight (bar.getWidth() / 2)); bar.removeFromRight (6); }
        mode.setBounds (bar);
        set.removeFromTop (4);
        rowLayout (set, { &drive, &warmth, &mix, &output });
    }

private:
    static constexpr int kTop = 300, kPath = 92, kBottom = kCardHeight + 28;

    void tick() override
    {
        const int m = juce::roundToInt (fx.mode->get());
        if (m != shownMode) { shownMode = m; resized(); repaint(); }

        const uint32_t w = scope.written.load (std::memory_order_acquire);
        if (w != lastWritten) { lastWritten = w; idleTicks = 0; }
        else if (idleTicks < 1000) ++idleTicks;
        const bool flowing = w > (uint32_t) Live::kN && idleTicks < 15;   // 0.5 s without audio = stopped
        const uint32_t version = fx.drive->getVersion() + fx.warmth->getVersion() * 3u + fx.mix->getVersion() * 5u + fx.output->getVersion() * 7u
                                 + fx.mode->getVersion() * 11u + fx.speed->getVersion() * 13u + fx.on->getVersion() * 17u;
        if (! flowing && ! live.flowing && version == shownVersion) return;
        shownVersion = version;
        live.flowing = flowing;
        if (flowing) read (w);
        for (juce::Component* v : std::initializer_list<juce::Component*> { &transfer, &spectrum, &path, &response }) v->repaint();
    }

    void read (uint32_t w)
    {
        const int N = Live::kN;
        for (int i = 0; i < N; ++i)
        {
            const uint32_t k = (w - (uint32_t) N + (uint32_t) i) % (uint32_t) N;
            live.in[(size_t) i] = scope.in[k].load (std::memory_order_relaxed);
            live.out[(size_t) i] = scope.out[k].load (std::memory_order_relaxed);
        }
        live.shift = scope.biasShift.load (std::memory_order_relaxed);
        live.mode = scope.mode.load (std::memory_order_relaxed);
        double si = 0, so = 0, sa = 0;
        float peak = 0;
        for (int i = 0; i < N; ++i)
        {
            const float a = live.in[(size_t) i], b = live.out[(size_t) i];
            si += (double) a * a; so += (double) b * b; sa += (double) (b - a) * (b - a);
            if (i >= N - 2400) peak = juce::jmax (peak, std::abs (a));
        }
        live.rmsIn = (float) std::sqrt (si / N);
        live.rmsAdd = (float) std::sqrt (sa / N);
        live.levelDb = (float) (10.0 * std::log10 ((so + 1e-20) / (si + 1e-20)));
        live.peakIn = juce::jmax (peak, live.peakIn * 0.9f);   // falls back slowly
        // Zoom: the loudest peaks fill ~80 % of the plot (fast out, slow in), not below -40 dBFS.
        const float target = juce::jlimit (0.01f, 1.0f, live.peakIn * 1.25f);
        live.zoom = target > live.zoom ? target : live.zoom + 0.08f * (target - live.zoom);

        spectrumOf (live.in, live.specIn, false);
        spectrumOf (live.out, live.specOut, false);
        spectrumOf (live.out, live.specAdd, true);
    }

    /** Hann-windowed FFT in dBFS (a sine of amplitude A reads 20 log A), smoothed: fast up, slow down. */
    void spectrumOf (const std::array<float, Live::kN>& x, std::vector<float>& dst, bool difference)
    {
        const int N = Live::kN;
        for (int i = 0; i < N; ++i)
        {
            const float v = difference ? x[(size_t) i] - live.in[(size_t) i] : x[(size_t) i];
            fftBuf[(size_t) i] = v * hann[(size_t) i];
        }
        std::fill (fftBuf.begin() + N, fftBuf.end(), 0.0f);
        fft.performFrequencyOnlyForwardTransform (fftBuf.data(), true);
        const int nb = N / 2 + 1;
        if ((int) dst.size() != nb) dst.assign ((size_t) nb, -200.0f);
        const float scale = 4.0f / (float) N;
        for (int b = 0; b < nb; ++b)
        {
            const float db = 20.0f * std::log10 (fftBuf[(size_t) b] * scale + 1.0e-10f);
            float& s = dst[(size_t) b];
            s = db > s ? 0.5f * (s + db) : s + 0.12f * (db - s);
        }
    }

    SaturationFx& fx;
    SaturatorScope& scope;
    Live live;
    Transfer transfer;
    Spectrum spectrum;
    SignalPath path;
    Response response;
    Toggle on;
    ChoiceSegments mode, speed;
    Knob drive, warmth, mix, output;
    InfoButton info;
    juce::dsp::FFT fft { 12 };   // 4096 = SaturatorScope::kLen
    std::vector<float> hann, fftBuf;
    uint32_t lastWritten = 0, shownVersion = ~0u;
    int idleTicks = 1000, shownMode = -1;
};
} // namespace satui

/** Saturation block: CLEAN / TAPE / TUBE, tape speed next to it in TAPE, DRIVE / WARMTH / MIX / OUTPUT. WARMTH means
    something different per mode, its tooltip follows the mode. The gear opens the window with the live pictures. */
class SaturationUnit final : public juce::Component, public ShownTimer
{
public:
    SaturationUnit (UiContext& c, ChannelFx& s, SaturationFx& f, const juce::String& title)
        : section (title, theme::fxSaturation), ctx (c), strip (s), fx (f),
          on (c, *f.on, "ON", theme::fxSaturation),
          mode (c, *f.mode, theme::fxSaturation, { "CLEAN", "TAPE", "TUBE" }),
          speed (c, *f.speed, theme::fxSaturation, { "7.5", "15", "30" }),
          drive (c, *f.drive, "DRIVE", theme::fxSaturation),
          warmth (c, *f.warmth, "WARMTH", theme::fxSaturation), mix (c, *f.mix, "MIX", theme::fxSaturation),
          output (c, *f.output, "OUTPUT", theme::fxSaturation)
    {
        addAndMakeVisible (section);
        for (juce::Component* x : std::initializer_list<juce::Component*> { &on, &mode, &speed, &drive, &warmth, &mix, &output }) section.addAndMakeVisible (x);
        mode.setTooltip ("CLEAN: a neutral soft curve. TAPE: a tape machine (highs and transients saturate first and get softer, "
                         "mostly 3rd harmonic, head bump in the bass). TUBE: a triode stage (warm 2nd harmonic, loud peaks bloom "
                         "and sag, the output transformer thickens the bass). All without latency");
        speed.setTooltip ("Tape speed in inches per second. 7.5: low head bump, dull top, saturates earliest. 15: the classic studio "
                          "sound. 30: tight bass, bump higher up, open top, the cleanest");
        mix.setTooltip ("Blend of the dry and the saturated signal");
        section.enableGear ([this, title] { ctx.openPanel (std::make_unique<satui::Panel> (ctx, fx), title + "  -  " + nameOf (ctx.engine, strip)); });
        update();
        startTimerHz (5);
    }
    void resized() override
    {
        section.setBounds (getLocalBounds());
        on.setBounds (section.headerSlot());
        auto cc = section.content();
        auto bar = cc.removeFromTop (20);
        speed.setVisible (shownMode == dsp::SaturatorSettings::tape);
        if (speed.isVisible())
        {
            speed.setBounds (bar.removeFromRight (bar.getWidth() * 2 / 5));
            bar.removeFromRight (6);
        }
        mode.setBounds (bar);
        cc.removeFromTop (4);
        rowLayout (cc.withSizeKeepingCentre (cc.getWidth(), juce::jmin (70, cc.getHeight())), { &drive, &warmth, &mix, &output });
    }

    Section section;

private:
    void timerCallback() override { update(); }
    void update()
    {
        const int m = juce::roundToInt (fx.mode->get());
        if (m == shownMode) return;
        shownMode = m;
        if (m == dsp::SaturatorSettings::tape)
        {
            drive.setTooltip ("How hot the tape is hit: at 0 dB a -6 dBFS tone reaches the tape's limit (3 % distortion). Highs "
                              "saturate first. Quiet parts keep their level");
            warmth.setTooltip ("More head bump in the bass and a darker top (like an older machine). 30 % = the machine as specified");
        }
        else if (m == dsp::SaturatorSettings::tube)
        {
            drive.setTooltip ("How hard the tube is driven: more = denser, more harmonics, loud peaks bloom. Quiet parts keep their level");
            warmth.setTooltip ("Operating point of the tube: more = more 2nd harmonic and earlier, asymmetric clipping (warmer)");
        }
        else
        {
            drive.setTooltip ("How hard the signal is driven into the soft curve: more = denser and more harmonics. Quiet parts keep their level");
            warmth.setTooltip ("0 % = symmetric (odd harmonics, brighter), more = asymmetric (even harmonics, warmer)");
        }
        resized();
    }

    UiContext& ctx;
    ChannelFx& strip;
    SaturationFx& fx;
    Toggle on;
    ChoiceSegments mode, speed;
    Knob drive, warmth, mix, output;
    int shownMode = -1;
};
} // namespace

Section* buildSaturationUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour, const juce::String& title)
{
    auto& fx = ctx.engine.fxOf (channel);
    auto s = std::make_unique<SaturationUnit> (ctx, fx, fx.saturations[(size_t) k], title);
    auto* sec = &s->section;
    u.width = 250;
    u.comp = std::move (s);
    return sec;
}

} // namespace hydra::fxui

namespace hydra
{
std::unique_ptr<juce::Component> makeSaturationPanel (UiContext& c, SaturationFx& f) { return std::make_unique<fxui::satui::Panel> (c, f); }
} // namespace hydra
