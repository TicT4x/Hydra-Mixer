#include "FxUnits.h"

// The Reverb block and its window.

namespace hydra::fxui
{
namespace
{
//==============================================================================
// Reverb (26.11.): four spaces, DECAY / TONE / MIX in the block, the rest in the window.
namespace rvui
{
/** Picture of the reverb's envelope (level over time): pre-delay gap, build-up (diffusion), the decay of the mids
    (filled) and of the highs (line, shorter with a darker TONE). Drawn from the parameters (no audio): repaints only
    when one of them changes (checked 10 Hz). */
class Envelope final : public juce::Component, public ShownTimer
{
public:
    Envelope (ReverbFx& f, bool large) : fx (f), big (large)
    {
        setInterceptsMouseClicks (false, false);
        startTimerHz (10);
    }

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        const float corner = theme::deep() ? 3.0f : 6.0f;
        g.setColour (theme::bg.withAlpha (theme::light() ? 0.35f : 0.55f));
        g.fillRoundedRectangle (r, corner);
        const auto plot = r.reduced (big ? 10.0f : 6.0f, big ? 8.0f : 5.0f);
        const auto s = fx.settings();
        const bool on = fx.on->isOn();
        const auto c = on ? theme::fxReverb : theme::textFaint;
        const double pre = s.preDelayMs * 0.001;
        const double build = dsp::Reverb::buildUpMs (s.space, s.size) * 0.001 * 0.6;
        const double rt = s.decayS;
        const double rtHigh = rt * dsp::Reverb::highDecayRatio (s.space, s.tone);
        // Time axis: the whole decay of the mids (to -60 dB) plus a little; at least 0.5 s.
        const double tMax = juce::jmax (0.5, (pre + build + rt) * 1.1);
        auto x = [&] (double t) { return plot.getX() + (float) (t / tMax) * plot.getWidth(); };
        auto y = [&] (double db) { return plot.getY() + (float) (juce::jlimit (0.0, 60.0, -db) / 60.0) * plot.getHeight(); };
        // Grid: -20 / -40 dB, seconds.
        g.setColour (theme::outline.withAlpha (0.5f));
        for (double db : { -20.0, -40.0 }) g.drawHorizontalLine ((int) y (db), plot.getX(), plot.getRight());
        if (big)
        {
            g.setFont (theme::font (9.5f));
            const double step = tMax > 12 ? 4.0 : tMax > 6 ? 2.0 : tMax > 2.5 ? 1.0 : tMax > 1.2 ? 0.5 : 0.2;
            for (double t = step; t < tMax; t += step)
            {
                g.setColour (theme::outline.withAlpha (0.35f));
                g.drawVerticalLine ((int) x (t), plot.getY(), plot.getBottom());
                g.setColour (theme::textFaint);
                g.drawText (juce::String (t, step < 1.0 ? 1 : 0) + " s", juce::Rectangle<float> (x (t) - 20.0f, plot.getBottom() - 12.0f, 40.0f, 12.0f), juce::Justification::centred);
            }
        }
        // Mids: silence until the pre-delay, build-up to full, then -60 dB per DECAY.
        auto curve = [&] (double decay)
        {
            juce::Path p;
            p.startNewSubPath (x (pre), y (-60.0));
            p.lineTo (x (pre + build), y (0.0));
            p.lineTo (x (juce::jmin (tMax, pre + build + decay)), y (-60.0 * juce::jmin (1.0, (tMax - pre - build) / decay)));
            return p;
        };
        auto mids = curve (rt);
        auto fill = mids;
        fill.lineTo (x (juce::jmin (tMax, pre + build + rt)), y (-60.0));
        fill.closeSubPath();
        g.setColour (c.withAlpha (on ? 0.22f : 0.12f));
        g.fillPath (fill);
        g.setColour (c);
        g.strokePath (mids, juce::PathStrokeType (big ? 2.0f : 1.6f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        // Highs: same build-up, faster decay.
        g.setColour (theme::text.withAlpha (on ? 0.55f : 0.3f));
        g.strokePath (curve (rtHigh), juce::PathStrokeType (1.0f));
        // Labels.
        g.setFont (theme::font (big ? 11.0f : 10.0f, true));
        g.setColour (on ? theme::text : theme::textDim);
        const auto label = plot.withTrimmedLeft (plot.getWidth() * 0.35f).removeFromTop (14.0f);
        g.drawText (juce::String (rt, rt < 10.0 ? 1 : 0) + " s", label, juce::Justification::centredRight);
        if (big)
        {
            g.setFont (theme::font (10.0f));
            g.setColour (theme::textDim);
            g.drawText ("highs " + juce::String (rtHigh, rtHigh < 10.0 ? 1 : 0) + " s", label.translated (0.0f, 15.0f), juce::Justification::centredRight);
            if (pre > 0.0005)
                g.drawText ("pre-delay " + juce::String (juce::roundToInt (pre * 1000.0)) + " ms", label.translated (0.0f, 29.0f), juce::Justification::centredRight);
        }
    }

private:
    void timerCallback() override
    {
        uint32_t v = 0;
        for (auto* p : { fx.on, fx.space, fx.decay, fx.tone, fx.preDelay, fx.size }) v = v * 31u + p->getVersion();
        if (v != shown) { shown = v; repaint(); }
    }

    ReverbFx& fx;
    bool big;
    uint32_t shown = 0;
};

juce::String spaceTip()
{
    juce::String tip = "The kind of space:";
    for (int s = 0; s < dsp::ReverbSettings::numSpaces; ++s)
        tip << "\n" << dsp::Reverb::spaceNames()[s] << ": " << dsp::Reverb::spaceHint (s);
    return tip;
}

const juce::StringArray kSpaceLabels { "AMBIENCE", "ROOM", "HALL", "PLATE" };

/** The window: every setting of one reverb. */
class Panel final : public AdvancedPanel
{
public:
    Panel (UiContext& c, ReverbFx& f)
        : fx (f), envelope (f, true),
          on (c, *f.on, "ON", theme::fxReverb),
          space (c, *f.space, theme::fxReverb, kSpaceLabels),
          size (c, *f.size, "SIZE", theme::fxReverb), preDelay (c, *f.preDelay, "PRE-DELAY", theme::fxReverb),
          decay (c, *f.decay, "DECAY", theme::fxReverb), tone (c, *f.tone, "TONE", theme::fxReverb),
          motion (c, *f.motion, "MOTION", theme::fxReverb),
          lowCut (c, *f.lowCut, "LOW CUT", theme::fxReverb), highCut (c, *f.highCut, "HIGH CUT", theme::fxReverb),
          width (c, *f.width, "WIDTH", theme::fxReverb), mix (c, *f.mix, "MIX", theme::fxReverb)
    {
        showValues ({ &size, &preDelay, &decay, &tone, &motion, &lowCut, &highCut, &width, &mix });
        for (juce::Component* k : std::initializer_list<juce::Component*> { &envelope, &on, &space, &size, &preDelay, &decay, &tone, &motion,
                                                                           &lowCut, &highCut, &width, &mix, &info })
            addAndMakeVisible (k);
        space.setTooltip (spaceTip());
        size.setTooltip ("How big the space is: longer distances between the reflections, a slower build-up. Independent of DECAY");
        preDelay.setTooltip ("Gap before the reverb starts: keeps a voice or an instrument clear in front of its reverb");
        decay.setTooltip ("How long the reverb rings (time to fade by 60 dB, for the mids)");
        tone.setTooltip ("Dark = the highs die away fast (warm, far away), bright = they ring nearly as long as the mids (airy, like a plate)");
        motion.setTooltip ("Slow movement inside the reverb: a smooth, lively tail instead of a metallic ring. 50 % = the usual for this space, 0 = still");
        lowCut.setTooltip ("Removes the lows before the reverb (only from the reverb, not from the dry signal): less mud");
        highCut.setTooltip ("Removes the highs before the reverb (only from the reverb): less hiss and sibilance in the tail");
        width.setTooltip ("Stereo width of the reverb: 0 % = mono, 100 % = natural, more = wider");
        mix.setTooltip ("How much reverb: up to 50 % the dry signal stays at full level and the reverb comes in, above 50 % the dry "
                        "signal goes down (100 % = only the reverb, e.g. on an output used as a reverb return)");
        info.setText ("Reverb\nA dense diffuser builds up the early sound, a feedback network of eight delay lines makes the tail. "
                      "Its highs and lows decay at their own speed, and slow movement keeps it from ringing.\n\n"
                      "Start with the space and DECAY, then MIX. TONE makes it warmer or brighter; LOW CUT keeps the bass clean.");
        setSize (780, 2 * kPad + 2 * kCardHeight + kGap + 110);
    }

    void resized() override
    {
        cards.clear();
        auto r = getLocalBounds().reduced (kPad);
        {
            auto top = r.removeFromTop (kCardHeight + 110);
            const auto left = top.removeFromLeft (300);
            auto sp = card (left, "Space");
            on.setBounds (captionSlot (left, 44));
            info.setBounds (captionSlot (left, 20, 52).withSizeKeepingCentre (InfoButton::kSize, InfoButton::kSize));
            space.setBounds (sp.removeFromTop (22).withTrimmedTop (2));
            sp.removeFromTop (6);
            hintArea = sp.removeFromTop (34);
            rowLayout (sp.withSizeKeepingCentre (sp.getWidth(), juce::jmin (sp.getHeight(), kKnobs)), { &size, &preDelay });
            top.removeFromLeft (kGap);
            envelope.setBounds (card (top, "Envelope").reduced (0, 2));
        }
        r.removeFromTop (kGap);
        const int w = (r.getWidth() - 2 * kGap) / 3;
        auto a = r.removeFromLeft (w);
        rowLayout (card (a, "Decay"), { &decay, &tone, &motion });
        r.removeFromLeft (kGap);
        auto b = r.removeFromLeft (w);
        rowLayout (card (b, "Filter (reverb only)"), { &lowCut, &highCut, &width });
        r.removeFromLeft (kGap);
        rowLayout (card (r, "Output").withSizeKeepingCentre (110, kKnobs), { &mix });
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        g.setColour (theme::textDim);
        g.setFont (theme::font (11.0f));
        g.drawFittedText (dsp::Reverb::spaceHint (juce::roundToInt (fx.space->get())), hintArea, juce::Justification::centredLeft, 2, 1.0f);
    }

private:
    void tick() override
    {
        if (const auto v = fx.space->getVersion(); v != spaceVersion) { spaceVersion = v; repaint (hintArea); }
    }

    ReverbFx& fx;
    Envelope envelope;
    Toggle on;
    ChoiceSegments space;
    Knob size, preDelay, decay, tone, motion, lowCut, highCut, width, mix;
    InfoButton info;
    juce::Rectangle<int> hintArea;
    uint32_t spaceVersion = 0;
};
} // namespace rvui

class ReverbUnit final : public juce::Component
{
public:
    ReverbUnit (UiContext& c, ChannelFx& s, ReverbFx& f, const juce::String& title)
        : ctx (c), strip (s), fx (f), section (title, theme::fxReverb), envelope (f, false),
          on (c, *f.on, "ON", theme::fxReverb),
          space (c, *f.space, theme::fxReverb, rvui::kSpaceLabels),
          decay (c, *f.decay, "DECAY", theme::fxReverb), tone (c, *f.tone, "TONE", theme::fxReverb),
          mix (c, *f.mix, "MIX", theme::fxReverb)
    {
        addAndMakeVisible (section);
        for (juce::Component* x : std::initializer_list<juce::Component*> { &on, &space, &envelope, &decay, &tone, &mix }) section.addAndMakeVisible (x);
        space.setTooltip (rvui::spaceTip());
        decay.setTooltip ("How long the reverb rings");
        tone.setTooltip ("Dark (highs fade fast) .. bright (highs ring long)");
        mix.setTooltip ("How much reverb (up to 50 % the dry signal stays at full level)");
        section.enableGear ([this, title] { open (title); });
        section.setInterceptsMouseClicks (false, true);   // clicks on the picture reach mouseUp below
    }

    Section& getSection() noexcept { return section; }

    void resized() override
    {
        section.setBounds (getLocalBounds());
        on.setBounds (section.headerSlot());
        auto cc = section.content();
        space.setBounds (cc.removeFromTop (20));
        cc.removeFromTop (6);
        const int kh = juce::jmin (cc.getHeight(), 70);
        auto knobs = cc.removeFromBottom (kh);
        cc.removeFromBottom (4);
        envelope.setBounds (cc);
        rowLayout (knobs, { &decay, &tone, &mix });
    }

    void mouseDown (const juce::MouseEvent& e) override { if (e.mods.isPopupMenu() && section.onMenu) section.onMenu(); }
    void mouseUp (const juce::MouseEvent& e) override
    {
        // A click on the picture opens the window (like the headphone curve).
        if (e.mouseWasClicked() && ! e.mods.isPopupMenu() && envelope.getBounds().contains (e.getEventRelativeTo (&section).getPosition()))
            open (section.title);
    }

private:
    void open (const juce::String& title)
    {
        ctx.openPanel (std::make_unique<rvui::Panel> (ctx, fx), title + "  -  " + nameOf (ctx.engine, strip));
    }

    UiContext& ctx;
    ChannelFx& strip;
    ReverbFx& fx;
    Section section;
    rvui::Envelope envelope;
    Toggle on;
    ChoiceSegments space;
    Knob decay, tone, mix;
};
} // namespace

Section* buildReverbUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour, const juce::String& title)
{
    auto& fx = ctx.engine.fxOf (channel);
    auto s = std::make_unique<ReverbUnit> (ctx, fx, fx.reverbs[(size_t) k], title);
    auto* sec = &s->getSection();
    u.width = 280;
    u.comp = std::move (s);
    return sec;
}

} // namespace hydra::fxui

namespace hydra
{
std::unique_ptr<juce::Component> makeReverbPanel (UiContext& c, ReverbFx& f) { return std::make_unique<fxui::rvui::Panel> (c, f); }
} // namespace hydra
