#include "FxUnits.h"

// The De-Esser block and its window.

namespace hydra::fxui
{
namespace
{
//==============================================================================
// De-Esser (27.11., like Pro-DS, only what is needed): THRESHOLD / RANGE / meter in the block, the rest in the window.
namespace dsui
{
/** The scrolling waveform of the window (like Pro-DS): the signal (grey), what the de-esser removes (in its colour),
    the reduction hanging from the top, the level of the sibilance band (thin line) and the threshold (dashed, drag
    it). Vertical axis in dB (-60 dB at the centre line, 0 dBFS at the edges). Reads DeEsserScope, which the audio
    thread fills only while this view exists. */
class Scope final : public juce::Component, public juce::SettableTooltipClient, public ShownTimer
{
public:
    explicit Scope (DeEsserFx& f) : fx (f)
    {
        fx.scope->views.fetch_add (1);
        startTimerHz (30);
        setMouseCursor (juce::MouseCursor::UpDownResizeCursor);
        setTooltip ("Grey: the signal. Coloured: what the de-esser removes. Thin line: level of the 's' band. "
                    "Dashed: THRESHOLD (drag it, double-click = default). Top: the reduction");
    }
    ~Scope() override { fx.scope->views.fetch_sub (1); }

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        const float corner = theme::deep() ? 3.0f : 6.0f;
        g.setColour (theme::bg.withAlpha (theme::light() ? 0.35f : 0.55f));
        g.fillRoundedRectangle (r, corner);
        plot = r.reduced (8.0f, 6.0f);
        const float mid = plot.getCentreY(), half = plot.getHeight() * 0.5f;
        auto h = [half] (float a) { return half * juce::jlimit (0.0f, 1.0f, (gainToDb (a) + kSpanDb) / kSpanDb); };

        // Grid: -12 / -24 / -36 / -48 dB.
        g.setColour (theme::outline.withAlpha (0.35f));
        for (float db = -12.0f; db > -kSpanDb; db -= 12.0f)
        {
            const float o = half * (db + kSpanDb) / kSpanDb;
            g.drawHorizontalLine ((int) (mid - o), plot.getX(), plot.getRight());
            g.drawHorizontalLine ((int) (mid + o), plot.getX(), plot.getRight());
        }
        g.setColour (theme::outline.withAlpha (0.6f));
        g.drawHorizontalLine ((int) mid, plot.getX(), plot.getRight());

        const auto& sc = *fx.scope;
        const uint32_t written = sc.written.load (std::memory_order_acquire);
        const int count = (int) juce::jmin<uint32_t> (written, (uint32_t) kShown);
        const float dx = plot.getWidth() / (float) kShown;
        const bool on = fx.on->isOn();
        const auto col = on ? theme::fxDeEsser : theme::textFaint;
        auto xOf = [&] (int i) { return plot.getRight() - (float) (count - i) * dx; };   // newest at the right
        auto at = [&] (int i, dsp::DeEsserScope::Field f) { return sc.get (written - (uint32_t) count + (uint32_t) i, f); };
        if (count > 1)
        {
            // Symmetric shapes: the signal, then what is removed on top. The removed part is drawn as its share of the
            // signal (removed / signal of the column x the signal's height): on the dB axis it would look almost as big
            // as the signal even at a few dB of reduction.
            auto shape = [&] (bool removedPart)
            {
                auto height = [&] (int i)
                {
                    const float in = at (i, dsp::DeEsserScope::in);
                    const float hh = h (in);
                    return removedPart ? hh * juce::jlimit (0.0f, 1.0f, at (i, dsp::DeEsserScope::removed) / juce::jmax (1.0e-9f, in)) : hh;
                };
                juce::Path p;
                p.startNewSubPath (xOf (0), mid - height (0));
                for (int i = 1; i < count; ++i) p.lineTo (xOf (i), mid - height (i));
                for (int i = count - 1; i >= 0; --i) p.lineTo (xOf (i), mid + height (i));
                p.closeSubPath();
                return p;
            };
            g.setColour (theme::text.withAlpha (theme::light() ? 0.22f : 0.18f));
            g.fillPath (shape (false));
            g.setColour (col.withAlpha (0.85f));
            g.fillPath (shape (true));

            // Level of the sibilance band (what THRESHOLD is compared with), upper half only.
            juce::Path lvl;
            lvl.startNewSubPath (xOf (0), mid - h (at (0, dsp::DeEsserScope::level)));
            for (int i = 1; i < count; ++i) lvl.lineTo (xOf (i), mid - h (at (i, dsp::DeEsserScope::level)));
            g.setColour (theme::text.withAlpha (0.5f));
            g.strokePath (lvl, juce::PathStrokeType (1.0f));

            // Reduction, hanging from the top (0 .. max (12, RANGE) dB over a third of the height).
            const float grMax = juce::jmax (12.0f, fx.range->get());
            juce::Path gr;
            gr.startNewSubPath (xOf (0), plot.getY());
            for (int i = 0; i < count; ++i)
                gr.lineTo (xOf (i), plot.getY() + plot.getHeight() * 0.33f * juce::jmin (1.0f, at (i, dsp::DeEsserScope::gr) / grMax));
            gr.lineTo (xOf (count - 1), plot.getY());
            gr.closeSubPath();
            g.setColour (col.withAlpha (0.35f));
            g.fillPath (gr);
        }

        // Threshold (dashed) with its value.
        const float ty = thresholdY();
        juce::Path line;
        line.startNewSubPath (plot.getX(), ty);
        line.lineTo (plot.getRight(), ty);
        juce::Path dashed;
        const float dashes[] = { 5.0f, 4.0f };
        juce::PathStrokeType (1.2f).createDashedStroke (dashed, line, dashes, 2);
        g.setColour (dragging || hover ? theme::text : theme::text.withAlpha (0.75f));
        g.fillPath (dashed);
        g.setFont (theme::font (10.0f, true));
        g.drawText ("THRESHOLD " + juce::String (fx.thr->get(), 1) + " dB", juce::Rectangle<float> (plot.getX() + 4.0f, ty - 15.0f, 160.0f, 13.0f),
                    juce::Justification::centredLeft);
        // Reduction now.
        const float now = fx.gr.load();
        g.setColour (now > 0.05f ? col : theme::textDim);
        g.drawText (now > 0.05f ? "GR -" + juce::String (now, 1) + " dB" : juce::String ("GR 0 dB"), juce::Rectangle<float> (plot.getRight() - 84.0f, plot.getY() + 2.0f, 80.0f, 13.0f),
                    juce::Justification::centredRight);
        if (fx.audition->isOn())
        {
            g.setColour (theme::warn);
            g.drawText ("AUDITION: you hear only what is removed", plot.withTrimmedTop (plot.getHeight() - 14.0f), juce::Justification::centred);
        }
    }

    void mouseMove (const juce::MouseEvent& e) override { setHover (std::abs ((float) e.y - thresholdY()) < 8.0f); }
    void mouseExit (const juce::MouseEvent&) override { setHover (false); }
    void mouseDown (const juce::MouseEvent& e) override { dragging = true; drag (e); }
    void mouseDrag (const juce::MouseEvent& e) override { drag (e); }
    void mouseUp (const juce::MouseEvent&) override { dragging = false; repaint(); }
    void mouseDoubleClick (const juce::MouseEvent&) override { fx.thr->reset(); }

private:
    static constexpr float kSpanDb = 60.0f;
    static constexpr int kShown = 400;   // columns of ~10 ms: the last 4 s

    void setHover (bool h) { if (h != hover) { hover = h; repaint(); } }
    float thresholdY() const
    {
        const float half = plot.getHeight() * 0.5f;
        return plot.getCentreY() - half * juce::jlimit (0.0f, 1.0f, (fx.thr->get() + kSpanDb) / kSpanDb);
    }
    void drag (const juce::MouseEvent& e)
    {
        const float half = juce::jmax (1.0f, plot.getHeight() * 0.5f);
        const float db = juce::jlimit (-kSpanDb, 0.0f, ((plot.getCentreY() - (float) e.y) / half) * kSpanDb - kSpanDb);
        fx.thr->set (std::round (db * 10.0f) / 10.0f);
        repaint();
    }
    void timerCallback() override
    {
        const auto w = fx.scope->written.load (std::memory_order_relaxed);
        const auto v = fx.thr->getVersion() * 31u + fx.range->getVersion() + fx.audition->getVersion() * 7u + fx.on->getVersion() * 13u;
        if (w != shownCols || v != shownVersion) { shownCols = w; shownVersion = v; repaint(); }
    }

    DeEsserFx& fx;
    juce::Rectangle<float> plot { 0, 0, 1, 1 };
    uint32_t shownCols = 0, shownVersion = 0;
    bool hover = false, dragging = false;
};

/** The window: waveform (+ AUDITION), detection, band, options. AUDITION switches off when the window closes
    (a listening aid; left on it would silence the channel's voice without anyone seeing why). */
class Panel final : public AdvancedPanel
{
public:
    Panel (UiContext& c, DeEsserFx& f)
        : fx (f), scope (f),
          on (c, *f.on, "ON", theme::fxDeEsser), audition (c, *f.audition, "AUDITION", theme::warn),
          mode (c, *f.mode, theme::fxDeEsser, { "SINGLE VOCAL", "ALLROUND" }),
          thr (c, *f.thr, "THRESHOLD", theme::fxDeEsser), range (c, *f.range, "RANGE", theme::fxDeEsser),
          band (c, *f.split, theme::fxDeEsser, { "SPLIT", "WIDE" }),
          lo (c, *f.lo, "LOW", theme::fxDeEsser), hi (c, *f.hi, "HIGH", theme::fxDeEsser),
          look (c, *f.look, theme::fxDeEsser, { "OFF", "1 MS", "2 MS", "3 MS" }),
          link (c, *f.link, "STEREO LINK", theme::fxDeEsser)
    {
        showValues ({ &thr, &range, &lo, &hi });
        for (juce::Component* k : std::initializer_list<juce::Component*> { &scope, &on, &audition, &mode, &thr, &range, &band, &lo, &hi, &look, &link, &info })
            addAndMakeVisible (k);
        audition.setTooltip ("Hear only what the de-esser removes (the 's' sounds): to find the right THRESHOLD and band");
        mode.setTooltip ("SINGLE VOCAL: reacts only when the band is loud compared with the rest of the voice, so bright vowels "
                         "stay bright, whatever the level (for one voice).\nALLROUND: the band level alone decides (instruments, mixes, "
                         "several voices)");
        thr.setTooltip ("Level of the 's' band where the reduction starts (the thin line in the waveform; drag the dashed line there too)");
        range.setTooltip ("At most this much reduction");
        band.setTooltip ("SPLIT: only the band from LOW to HIGH goes down, the rest of the voice stays (the most transparent).\n"
                         "WIDE: the whole signal goes down during an 's' (gentler, more like an analogue de-esser)");
        lo.setTooltip ("Where the 's' band starts (usually 4-8 kHz; deeper voices lower)");
        hi.setTooltip ("Where the 's' band ends");
        look.setTooltip ("Delays the audio a little so the reduction is in place when the 's' starts (cleaner, but this "
                         "channel gets that much more latency). OFF = no latency");
        link.setTooltip ("On: both channels are reduced together (the stereo image stays). Off: each channel on its own");
        info.setText ("De-Esser\nTurns down sharp 's', 'sh' and 'z' sounds. It listens to the 's' band (LOW to HIGH) and reduces "
                      "it while it is louder than THRESHOLD, by at most RANGE.\n\n"
                      "Start with AUDITION on and lower THRESHOLD until you hear only the 's' sounds, then switch AUDITION off. "
                      "The coloured part of the waveform is what is removed.");
        setSize (780, 2 * kPad + 230 + kGap + kCardHeight + 28);
    }
    ~Panel() override { if (fx.audition->isOn()) fx.audition->set (0.0f); }

    void resized() override
    {
        cards.clear();
        auto r = getLocalBounds().reduced (kPad);
        {
            auto top = r.removeFromTop (230);
            auto area = card (top, "Waveform");
            on.setBounds (captionSlot (top, 44));
            audition.setBounds (captionSlot (top, 84, 52));
            info.setBounds (captionSlot (top, 20, 144).withSizeKeepingCentre (InfoButton::kSize, InfoButton::kSize));
            scope.setBounds (area.reduced (0, 2));
        }
        r.removeFromTop (kGap);
        const int h = kCardHeight + 28;
        auto row = r.removeFromTop (h);
        const int w = (row.getWidth() - 2 * kGap) / 3;
        auto a = card (row.removeFromLeft (w), "Detection");
        mode.setBounds (a.removeFromTop (22).withTrimmedTop (2));
        a.removeFromTop (4);
        rowLayout (a, { &thr, &range });
        row.removeFromLeft (kGap);
        auto b = card (row.removeFromLeft (w), "Band");
        band.setBounds (b.removeFromTop (22).withTrimmedTop (2));
        b.removeFromTop (4);
        rowLayout (b, { &lo, &hi });
        row.removeFromLeft (kGap);
        auto c = card (row, "Options");
        c.removeFromTop (2);
        auto lookRow = c.removeFromTop (40);
        lookCaption = lookRow.removeFromTop (16);
        look.setBounds (lookRow.withSizeKeepingCentre (lookRow.getWidth(), 22));
        c.removeFromTop (10);
        link.setBounds (c.removeFromTop (22).withWidth (juce::jmin (c.getWidth(), 150)));
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        g.setColour (theme::textDim);
        g.setFont (theme::font (10.0f, true));
        g.drawText ("LOOKAHEAD", lookCaption, juce::Justification::centredLeft);
        if (fx.look->get() > 0.5f)
        {
            g.setFont (theme::font (10.0f));
            g.drawText ("+" + juce::String (juce::roundToInt (fx.look->get())) + " ms latency", lookCaption, juce::Justification::centredRight);
        }
    }

private:
    void tick() override
    {
        if (const auto v = fx.look->getVersion(); v != lookVersion) { lookVersion = v; repaint (lookCaption); }
    }

    DeEsserFx& fx;
    Scope scope;
    Toggle on, audition;
    ChoiceSegments mode;
    Knob thr, range;
    ChoiceSegments band;
    Knob lo, hi;
    ChoiceSegments look;
    Switch link;
    InfoButton info;
    juce::Rectangle<int> lookCaption;
    uint32_t lookVersion = 0;
};
} // namespace dsui

class DeEsserUnit final : public juce::Component
{
public:
    DeEsserUnit (UiContext& c, ChannelFx& s, DeEsserFx& f, const juce::String& title)
        : ctx (c), strip (s), fx (f), section (title, theme::fxDeEsser),
          on (c, *f.on, "ON", theme::fxDeEsser), thr (c, *f.thr, "THRESH", theme::fxDeEsser),
          range (c, *f.range, "RANGE", theme::fxDeEsser),
          gr ([this] { return fx.gr.load() / juce::jmax (6.0f, fx.range->get()); }, theme::fxDeEsser, "GR")
    {
        addAndMakeVisible (section);
        for (juce::Component* k : std::initializer_list<juce::Component*> { &on, &thr, &range, &gr }) section.addAndMakeVisible (k);
        thr.setTooltip ("Level of the 's' band where the reduction starts: lower = more 's' sounds are turned down");
        range.setTooltip ("At most this much reduction");
        gr.setBallistics (0.01f, 0.12f);
        section.enableGear ([this, title] { ctx.openPanel (std::make_unique<dsui::Panel> (ctx, fx), title + "  -  " + nameOf (ctx.engine, strip)); });
    }
    void resized() override
    {
        section.setBounds (getLocalBounds());
        on.setBounds (section.headerSlot());
        auto cc = section.content();
        gr.setBounds (cc.removeFromBottom (12));
        rowLayout (cc.withSizeKeepingCentre (cc.getWidth(), 70), { &thr, &range });
    }

    UiContext& ctx;
    ChannelFx& strip;
    DeEsserFx& fx;
    Section section;
    Toggle on;
    Knob thr, range;
    LiveBar gr;
};
} // namespace

Section* buildDeEsserUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour, const juce::String& title)
{
    auto& fx = ctx.engine.fxOf (channel);
    auto s = std::make_unique<DeEsserUnit> (ctx, fx, fx.deessers[(size_t) k], title);
    auto* sec = &s->section;
    u.width = 190;
    u.comp = std::move (s);
    return sec;
}

} // namespace hydra::fxui

namespace hydra
{
std::unique_ptr<juce::Component> makeDeEsserPanel (UiContext& c, DeEsserFx& f) { return std::make_unique<fxui::dsui::Panel> (c, f); }
} // namespace hydra
