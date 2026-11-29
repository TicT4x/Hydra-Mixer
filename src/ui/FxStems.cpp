#include "FxUnits.h"

// The Stems block and its window.

namespace hydra::fxui
{
namespace
{
//==============================================================================
/** Channels (selection index scheme) whose chain has the Stems effect. */
std::vector<int> stemsChannels (const Engine& e)
{
    std::vector<int> v;
    for (int i = 0; i < kNumChannels; ++i)
        if (isFxChannel (i) && e.isChannelActive (i) && e.fxOf (i).plugins.hasBuiltin (Fx::stems)) v.push_back (i);
    return v;
}


/** Why the model of a mode does not run (empty while it runs). */
juce::String stemsProblem (const stems::Service::Status& st, stems::Model m)
{
    using S = stems::Service::State;
    switch (st.state)
    {
        case S::unavailable: return st.message.isNotEmpty() ? st.message : juce::String ("Not available in this build");
        case S::noModel:     return stems::Service::modelFile (m).existsAsFile() ? "Starting..." : "Model not downloaded yet: click here";
        case S::downloading: return "Downloading " + juce::String (juce::roundToInt (st.progress * 100.0f)) + " %";
        case S::preparing:   return "Preparing the model";
        case S::loading:     return "Loading onto the GPU";
        case S::failed:      return "Error: " + st.message;
        case S::ready:       break;
    }
    return {};
}

/** GPU load of the separation (like the DSP meter in the top bar): label, slim bar, percentage. */
class GpuBar final : public juce::Component, public juce::SettableTooltipClient
{
public:
    /** Target; the bar glides there (~0.25 s, VBlank, only while moving), the number changes once a second (mean of
        the last second), like the other live displays. */
    void setLoad (float l) { target = juce::jmax (0.0f, l); }
    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds();
        g.setColour (theme::textDim);
        g.setFont (theme::font (11.0f));
        g.drawText ("GPU", r.removeFromLeft (28), juce::Justification::centredLeft);
        auto text = r.removeFromRight (38);
        auto bar = r.withSizeKeepingCentre (r.getWidth(), 6).toFloat();
        g.setColour (theme::bg);
        g.fillRoundedRectangle (bar, 3.0f);
        g.setColour (load < 0.5f ? theme::good : load < 0.8f ? theme::solo : theme::mute);
        g.fillRoundedRectangle (bar.withWidth (bar.getWidth() * juce::jlimit (0.0f, 1.0f, load)), 3.0f);
        g.setColour (theme::text);
        g.drawText (juce::String (juce::roundToInt (number * 100.0f)) + " %", text, juce::Justification::centredRight);
    }

private:
    void frame (double t)
    {
        const float dt = last > 0.0 ? (float) juce::jlimit (0.0, 0.1, t - last) : 1.0f / 60.0f;
        if (last <= 0.0) { load = number = target; repaint(); }   // first frame: no glide from 0
        last = t;
        if (secondStart <= 0.0) secondStart = t;
        sum += target * dt;
        sumT += dt;
        bool changed = false;
        if (t - secondStart >= 1.0)
        {
            const float mean = sum / juce::jmax (1.0e-3f, sumT);
            sum = sumT = 0.0f;
            secondStart = t;
            if (std::abs (mean - number) >= 0.005f) { number = mean; changed = true; }
        }
        const float before = load;
        load += (target - load) * (1.0f - std::exp (-dt / 0.25f));
        if (std::abs (target - load) < 0.002f) load = target;
        if (changed || std::abs (load - before) > 0.0005f) repaint();
    }
    float load = 0.0f, target = 0.0f, number = 0.0f, sum = 0.0f, sumT = 0.0f;
    double last = 0.0, secondStart = 0.0;
    VBlank vblank { this, [this] (double t) { if (isShowing()) frame (t); } };
};

/** The latency of the separation, large, with a line below (mode, or a warning). */
class StemsLatency final : public juce::Component, public juce::SettableTooltipClient
{
public:
    void set (double seconds, const juce::String& line, juce::Colour lineColour)
    {
        if (seconds == shownSeconds && line == shownLine && lineColour == colour) return;
        shownSeconds = seconds; shownLine = line; colour = lineColour;
        repaint();
    }
    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds();
        const bool twoLines = r.getHeight() >= 30;
        auto big = twoLines ? r.removeFromTop (r.getHeight() * 3 / 5) : r.removeFromLeft (52);
        g.setColour (theme::text);
        g.setFont (theme::font (twoLines ? 17.0f : 15.0f, true));
        g.drawText (juce::String (shownSeconds, 1) + " s", big, juce::Justification::bottomLeft, false);
        g.setColour (colour);
        g.setFont (theme::font (10.5f));
        g.drawFittedText (shownLine, r, twoLines ? juce::Justification::topLeft : juce::Justification::centredLeft, 1, 0.85f);
    }

private:
    double shownSeconds = -1.0;
    juce::String shownLine;
    juce::Colour colour = theme::textDim;
};

/** How much of the last 30 s played unseparated (the GPU was late): differences of the instance's running count. */
struct MissWindow
{
    double seconds (const stems::Instance* inst)
    {
        if (inst == nullptr) { history.clear(); return 0.0; }
        const double now = juce::Time::getMillisecondCounterHiRes();
        const auto count = inst->getMissedSamples();
        if (! history.empty() && count < history.back().second) history.clear();   // a new instance
        history.emplace_back (now, count);
        while (history.size() > 1 && now - history.front().first > 30000.0) history.pop_front();
        return (double) (count - history.front().second) / juce::jmax (1.0, inst->getSampleRate());
    }
    std::deque<std::pair<double, uint64_t>> history;
};

/** Latency the channel has (or will have) in its mode with the GPU setting of the mode's model. */
double stemsLatencySeconds (const Engine& e, const ChannelFx& s)
{
    const int mode = juce::roundToInt (s.stems.mode->get());
    if (const auto* inst = s.stems.live.load(); inst != nullptr && inst->getMode() == mode && inst->getLatencySamples() > 0)
        return inst->getLatencySamples() / juce::jmax (1.0, inst->getSampleRate());
    const auto m = stems::modelFor (mode);
    return stems::timingFor (mode, e.stemsTuning (m), stems::Service::referenceMs (m)).latency();
}

/** Shared by block and window: latency line, GPU bar and their tooltips from the current state. */
void updateStemsInfo (const Engine& e, const ChannelFx& s, StemsLatency& latency, GpuBar& gpu, MissWindow& misses)
{
    auto& svc = stems::Service::get();
    const int mode = juce::roundToInt (s.stems.mode->get());
    const auto model = stems::modelFor (mode);
    const auto tuning = e.stemsTuning (model);
    const auto others = stemsChannels (e);
    juce::String line = s.stems.mode->choices[mode] + (stems::hasGuitar (mode) ? juce::String() : " (no guitar)")
                      + (tuning.automatic ? juce::String() : ", GPU " + juce::String (juce::roundToInt (tuning.share * 100.0f)) + " %");
    auto colour = theme::textDim;
    if (others.size() > 1)
    {
        juce::StringArray names;
        for (int i : others) if (i != channelOf (e, s)) names.add (channelCode (i));
        line = "Also on " + names.joinIntoString (", ") + ": shares the GPU";
        colour = theme::warn;
    }
    const auto* inst = s.stems.live.load();
    if (const double missed = misses.seconds (inst); missed >= 0.05)
    {
        line = juce::String (missed, 1) + " s unseparated in the last 30 s";
        colour = theme::warn;
    }
    latency.set (stemsLatencySeconds (e, s), line, colour);
    latency.setTooltip ("The channel plays this much later while Stems is on: the model listens a little ahead.\n"
                        "Auto: Live ~1.3 s (HT-Demucs, no guitar), Fast ~2.2 s, Balanced ~2.8 s, Best ~3.6 s (BS-RoFormer).\n"
                        "More GPU for a model (Stems window) = less latency.\n\n"
                        "\"Unseparated\": when the GPU is late (other programs, several channels), that part plays the\n"
                        "original instead of a dropout. Counted over the last 30 s.");
    const double total = svc.getLoad(), own = inst != nullptr ? svc.loadOf (*inst) : svc.loadOf (mode, tuning);
    gpu.setLoad ((float) total);
    gpu.setTooltip ("GPU time the separation needs, all channels with Stems together (this channel: about "
                    + juce::String (juce::roundToInt (own * 100.0)) + " %). Over 100 % the GPU cannot keep up and parts play unseparated.");
}

/** Mute + solo of one stem (small, side by side). */
struct StemSwitches
{
    StemSwitches (UiContext& c, StemsFx& fx, int k)
        : mute (c, *fx.mute[(size_t) k], "M", theme::mute), solo (c, *fx.solo[(size_t) k], "S", theme::solo)
    {
        mute.setTooltip ("Mute " + stems::stemName (k).toLowerCase());
        solo.setTooltip ("Solo " + stems::stemName (k).toLowerCase() + " (only soloed stems play; Shift + click: several at once)");
        solo.exclusiveGroup = [&fx] { return std::vector<Param*> (fx.solo.begin(), fx.solo.end()); };
    }
    void addTo (juce::Component& parent) { parent.addAndMakeVisible (mute); parent.addAndMakeVisible (solo); }
    void setBounds (juce::Rectangle<int> r)
    {
        mute.setBounds (r.removeFromLeft (r.getWidth() / 2).reduced (1, 0));
        solo.setBounds (r.reduced (1, 0));
    }
    void setAlpha (float a) { mute.setAlpha (a); solo.setAlpha (a); }
    Toggle mute, solo;
};

/** Advanced options of one stem (Stems window, shown while ADVANCED is on): pan, left / right side mute (above the
    fader, like the knobs of a channel strip) and mono (beside solo, like MONO SOLO in a strip). */
struct StemAdvanced
{
    StemAdvanced (UiContext& c, StemsFx& fx, int k)
        : left (c, *fx.muteL[(size_t) k], "L", theme::mute), right (c, *fx.muteR[(size_t) k], "R", theme::mute),
          mono (c, *fx.mono[(size_t) k], "MONO", theme::good), pan (c, *fx.pan[(size_t) k], "PAN", theme::stemColour (k)),
          width (c, *fx.width[(size_t) k], "WIDTH", theme::stemColour (k)), hasWidth (k != stems::vocals)
    {
        const auto name = stems::stemName (k).toLowerCase();
        left.setTooltip ("Mute the left side of the " + name + " (e.g. a part that is only on one side)");
        right.setTooltip ("Mute the right side of the " + name);
        mono.setTooltip ("The " + name + " in mono (both sides summed; with one side muted, the other one in the middle)");
        pan.setTooltip ("Pan of the " + name + " (double-click: centre)");
        width.setTooltip ("Stereo width of the " + name + ", after MONO: below 100 % narrower, above 100 % wider. Also makes a "
                          "mono " + name + " wide again (e.g. after muting a part on one side); in mono it sounds the same. "
                          "Double-click: 100 %");
    }
    /** Pan (and width) and L / R go into the box that opens above the faders, mono next to solo. */
    void addTo (juce::Component& box, juce::Component& switchParent)
    {
        box.addAndMakeVisible (pan);
        if (hasWidth) box.addAndMakeVisible (width);
        box.addAndMakeVisible (left);
        box.addAndMakeVisible (right);
        switchParent.addChildComponent (mono);
    }
    void setAlpha (float a)
    {
        for (juce::Component* c : { (juce::Component*) &left, (juce::Component*) &right, (juce::Component*) &mono, (juce::Component*) &pan,
                                    (juce::Component*) &width })
            c->setAlpha (a);
    }
    /** Pan (+ width) knob on top, L / R below (buttonWidth wide, centred). */
    void setBounds (juce::Rectangle<int> r, int buttonWidth)
    {
        if (hasWidth)
        {
            auto knobs = r.removeFromTop (kKnob).withSizeKeepingCentre (juce::jmin (r.getWidth(), 120), kKnob);
            pan.setBounds (knobs.removeFromLeft (knobs.getWidth() / 2));
            width.setBounds (knobs);
        }
        else
            pan.setBounds (r.removeFromTop (kKnob).withSizeKeepingCentre (juce::jmin (r.getWidth(), 64), kKnob));
        r.removeFromTop (4);
        auto lr = r.removeFromTop (22).withSizeKeepingCentre (buttonWidth, 22);
        left.setBounds (lr.removeFromLeft ((lr.getWidth() - 3) / 2));
        lr.removeFromLeft (3);
        right.setBounds (lr);
    }
    static constexpr int kKnob = 56, kHeight = kKnob + 4 + 22 + 10;
    Toggle left, right, mono;
    Knob pan, width;
    bool hasWidth;
};

constexpr const char* kStemLabels[] = { "VOCALS", "DRUMS", "BASS", "GUITAR", "REST" };
constexpr const char* kNoGuitarTip = "Live mode does not separate guitar: it is part of the rest";

/** Level of one stem after its gain, in the scale of its fader (grey while it does not play). */
class StemMeter final : public juce::Component
{
public:
    StemMeter (StemsFx& f, int k) : fx (f), stem (k) { setInterceptsMouseClicks (false, false); }
    void paint (juce::Graphics& g) override
    {
        auto bar = getLocalBounds().toFloat();
        g.setColour (theme::bg);
        g.fillRoundedRectangle (bar, 2.0f);
        if (shown <= 0.0f) return;
        float gains[stems::numStems];
        fx.gains (gains);
        g.setColour (gains[stem] > 0.0f ? theme::stemColour (stem) : theme::textFaint);
        g.fillRoundedRectangle (bar.withTop (bar.getBottom() - bar.getHeight() * shown), 2.0f);
    }

private:
    void frame (double t)
    {
        const float dt = last > 0.0 ? (float) juce::jlimit (0.0, 0.1, t - last) : 1.0f / 60.0f;
        last = t;
        const float pk = fx.takePeak (stem) * dbToGain (fx.gain[(size_t) stem]->get());
        const auto& range = fx.gain[(size_t) stem]->range;
        const float target = pk > 1.0e-4f ? range.convertTo0to1 (juce::jlimit (range.start, range.end, gainToDb (pk))) : 0.0f;
        level = target > level ? target : level + (target - level) * (1.0f - std::exp (-dt / 0.35f));
        if (std::abs (level - shown) > 0.004f || (level < 0.004f && shown != 0.0f))
        {
            shown = level < 0.004f ? 0.0f : level;
            repaint();
        }
    }
    StemsFx& fx;
    int stem;
    float level = 0.0f, shown = 0.0f;
    double last = 0.0;
    VBlank vblank { this, [this] (double t) { frame (t); } };
};

/** Horizontal slider for a GPU share (%): track, fill, thumb, value. Dragging it while Auto is on switches Auto off. */
class ShareSlider final : public ParamControl
{
public:
    ShareSlider (UiContext& c, Param& p, Param& autoParam) : ParamControl (c, p), autoMode (autoParam)
    {
        setTooltip ("GPU share per channel: more = the model runs more often = less latency (and more GPU load)");
    }
    void paint (juce::Graphics& g) override
    {
        const bool manual = ! autoMode.isOn();
        auto r = getLocalBounds().toFloat();
        auto text = r.removeFromRight (44.0f);
        auto t = r.reduced (8.0f, 0.0f).withSizeKeepingCentre (r.getWidth() - 16.0f, 6.0f);
        g.setColour (theme::bg);
        g.fillRoundedRectangle (t, 3.0f);
        const float x = t.getX() + param.getNormalised() * t.getWidth();
        const auto c = theme::fxStems.withAlpha (manual ? 1.0f : 0.35f);
        g.setColour (c);
        g.fillRoundedRectangle (t.withRight (x), 3.0f);
        g.setColour (manual ? theme::text : theme::textFaint);
        g.fillEllipse (juce::Rectangle<float> (12.0f, 12.0f).withCentre ({ x, t.getCentreY() }));
        g.setFont (theme::font (11.5f));
        g.drawText (manual ? param.toText().replace (".0 %", " %") : juce::String ("Auto"), text, juce::Justification::centredRight);
    }
    void pollParams() override
    {
        ParamControl::pollParams();
        if (const auto v = param.getVersion() + autoMode.getVersion(); v != shown) { shown = v; repaint(); }
    }

private:
    void press (const juce::MouseEvent& e) override { setFrom (e); }
    void drag (const juce::MouseEvent& e) override  { setFrom (e); }
    void setFrom (const juce::MouseEvent& e)
    {
        if (autoMode.isOn()) autoMode.set (0.0f);
        const float w = (float) getWidth() - 44.0f - 16.0f;
        param.setNormalised (juce::jlimit (0.0f, 1.0f, ((float) e.x - 8.0f) / juce::jmax (1.0f, w)));
    }
    Param& autoMode;
    uint32_t shown = 0;
};

/** Blurs an image (component effect): scaled down, box-blurred, scaled up. Cheap enough for a few repaints a second. */
class BlurEffect final : public juce::ImageEffectFilter
{
public:
    void applyEffect (juce::Image& src, juce::Graphics& dest, float scale, float alpha) override
    {
        const int w = src.getWidth(), h = src.getHeight();
        if (w <= 0 || h <= 0) return;
        constexpr int kDown = 4;
        const int sw = juce::jmax (1, w / kDown), sh = juce::jmax (1, h / kDown);
        juce::Image small (juce::Image::ARGB, sw, sh, true, juce::SoftwareImageType());
        {
            juce::Graphics sg (small);
            sg.setImageResamplingQuality (juce::Graphics::mediumResamplingQuality);
            sg.drawImage (src, 0, 0, sw, sh, 0, 0, w, h);
        }
        boxBlur (small, juce::jmax (1, juce::roundToInt (2.0f * scale)));
        dest.setOpacity (alpha);
        dest.setImageResamplingQuality (juce::Graphics::mediumResamplingQuality);
        dest.drawImage (small, 0, 0, w, h, 0, 0, sw, sh);
    }

private:
    /** Three passes of a horizontal + vertical box blur (~ Gaussian). Premultiplied ARGB. */
    static void boxBlur (juce::Image& img, int radius)
    {
        juce::Image::BitmapData d (img, juce::Image::BitmapData::readWrite);
        const int w = d.width, h = d.height;
        std::vector<uint32_t> line ((size_t) juce::jmax (w, h)), out (line.size());
        auto pass = [&] (int count, auto&& at)
        {
            const int div = 2 * radius + 1;
            for (int i = 0; i < count; ++i)
                line[(size_t) i] = *reinterpret_cast<const uint32_t*> (at (i));
            for (int i = 0; i < count; ++i)
            {
                uint32_t sum[4] {};
                for (int k = -radius; k <= radius; ++k)
                {
                    const uint32_t px = line[(size_t) juce::jlimit (0, count - 1, i + k)];
                    for (int c = 0; c < 4; ++c) sum[c] += (px >> (8 * c)) & 0xffu;
                }
                uint32_t v = 0;
                for (int c = 0; c < 4; ++c) v |= (sum[c] / (uint32_t) div) << (8 * c);
                out[(size_t) i] = v;
            }
            for (int i = 0; i < count; ++i) *reinterpret_cast<uint32_t*> (at (i)) = out[(size_t) i];
        };
        for (int it = 0; it < 3; ++it)
        {
            for (int y = 0; y < h; ++y) pass (w, [&] (int x) { return d.getPixelPointer (x, y); });
            for (int x = 0; x < w; ++x) pass (h, [&] (int y) { return d.getPixelPointer (x, y); });
        }
    }
};

/** A container whose content can be blurred (behind the loading overlay). */
class BlurBox final : public juce::Component
{
public:
    BlurBox() { setInterceptsMouseClicks (false, true); }
    void setBlurred (bool b)
    {
        if (b == (getComponentEffect() != nullptr)) return;
        setComponentEffect (b ? &effect : nullptr);
        repaint();
    }
    std::function<void (juce::Graphics&)> onPaint;
    void paint (juce::Graphics& g) override { if (onPaint) onPaint (g); }

private:
    BlurEffect effect;
};

/** Over the blurred stem controls while the model loads (or the stream starts): a veil, a spinner and a line. Takes
    the clicks so nothing behind it moves meanwhile. The spinner animates only while visible. */
class StemsLoading final : public juce::Component
{
public:
    void set (bool spin, const juce::String& line)
    {
        if (spin == spinning && line == text) return;
        spinning = spin;
        text = line;
        repaint();
    }
    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        g.setColour (theme::panel2.withAlpha (0.45f));
        g.fillRoundedRectangle (r, 4.0f);
        const bool compact = r.getHeight() < 110.0f;
        const float size = compact ? 18.0f : 30.0f;
        auto textArea = compact ? r.withTrimmedLeft (size + 10.0f) : r.withTop (r.getCentreY() + size * 0.5f + 6.0f).withHeight (18.0f);
        g.setFont (theme::font (compact ? 11.0f : 12.5f, true));
        const float tw = juce::GlyphArrangement::getStringWidth (g.getCurrentFont(), text);
        const auto c = compact ? juce::Point<float> (r.getCentreX() - (tw + size + 10.0f) * 0.5f + size * 0.5f, r.getCentreY())
                               : r.getCentre().translated (0.0f, -6.0f);
        if (compact) textArea = juce::Rectangle<float> (c.x + size * 0.5f + 10.0f, r.getY(), tw + 4.0f, r.getHeight());
        if (spinning)
        {
            const float rad = size * 0.5f - 2.0f;
            juce::Path track, arc;
            track.addCentredArc (c.x, c.y, rad, rad, 0.0f, 0.0f, juce::MathConstants<float>::twoPi, true);
            g.setColour (theme::fxStems.withAlpha (0.2f));
            g.strokePath (track, juce::PathStrokeType (3.0f));
            const float a = (float) phase * juce::MathConstants<float>::twoPi;
            arc.addCentredArc (c.x, c.y, rad, rad, 0.0f, a, a + 1.9f, true);
            g.setColour (theme::fxStems);
            g.strokePath (arc, juce::PathStrokeType (3.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }
        else if (compact) textArea = r;
        g.setColour (theme::text);
        g.drawText (text, textArea.toNearestInt(), compact && spinning ? juce::Justification::centredLeft : juce::Justification::centred, true);
    }

private:
    void frame (double t)
    {
        if (! spinning || ! isShowing()) { last = 0.0; return; }
        if (last > 0.0) phase = std::fmod (phase + (t - last) * 0.9, 1.0);
        last = t;
        repaint();
    }
    bool spinning = false;
    juce::String text;
    double phase = 0.0, last = 0.0;
    VBlank vblank { this, [this] (double t) { frame (t); } };
};

/** What the stem controls show over themselves: nothing while the separation runs (or the effect is off), else a
    line (spin: something is in progress: loading, downloading, the first window). */
struct StemsCover
{
    bool show = false, spin = false;
    juce::String line;
};
StemsCover stemsCover (const ChannelFx& s)
{
    StemsCover c;
    const auto& fx = s.stems;
    if (! fx.on->isOn() || s.fxBypass->isOn()) return c;
    const int mode = juce::roundToInt (fx.mode->get());
    const auto model = stems::modelFor (mode);
    const auto st = stems::Service::get().getStatus (model);
    const juce::String name = juce::String (stems::modelInfo (model).name).upToFirstOccurrenceOf (",", false, false);
    using S = stems::Service::State;
    c.show = true;
    c.spin = true;
    switch (st.state)
    {
        case S::unavailable: c.spin = false; c.line = st.message.isNotEmpty() ? st.message : juce::String ("Not available in this build"); break;
        case S::failed:      c.spin = false; c.line = "Error: see the model below"; break;
        case S::downloading: c.line = "Downloading " + name + "  " + juce::String (juce::roundToInt (st.progress * 100.0f)) + " %"; break;
        case S::preparing:   c.line = "Preparing " + name; break;
        case S::loading:     c.line = "Loading " + name + " onto the GPU"; break;
        case S::noModel:
            if (stems::Service::modelFile (model).existsAsFile()) c.line = "Loading " + name + " onto the GPU";
            else { c.spin = false; c.line = "Download " + name + " below to separate"; }
            break;
        case S::ready:
        {
            const auto* inst = fx.live.load();
            if (inst != nullptr && inst->getMode() == mode && inst->isStarting())
                c.line = "Separation starts in " + juce::String (inst->secondsUntilWet(), 1) + " s";
            else c.show = false;
            break;
        }
    }
    return c;
}

/** Folding caption of a card (the Models card of the Stems window): a click anywhere on it folds the card in / out.
    Arrow at the right; folded in, a short summary stands before it. */
class FoldCaption final : public juce::Component, public juce::SettableTooltipClient
{
public:
    FoldCaption() { setMouseCursor (juce::MouseCursor::PointingHandCursor); }
    std::function<void()> onClick;
    void setOpen (bool o) { if (o != open) { open = o; repaint(); } }
    void setSummary (const juce::String& s) { if (s != summary) { summary = s; repaint(); } }
    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        if (hover)
        {
            g.setColour (theme::text.withAlpha (0.04f));
            g.fillRoundedRectangle (r, 4.0f);
        }
        auto arrow = r.removeFromRight (28.0f).withSizeKeepingCentre (10.0f, 10.0f);
        juce::Path p;
        if (open) p.addTriangle (arrow.getX(), arrow.getY() + 2.5f, arrow.getRight(), arrow.getY() + 2.5f, arrow.getCentreX(), arrow.getBottom() - 1.5f);
        else      p.addTriangle (arrow.getX() + 2.5f, arrow.getY(), arrow.getX() + 2.5f, arrow.getBottom(), arrow.getRight() - 1.0f, arrow.getCentreY());
        g.setColour (hover ? theme::text : theme::textDim);
        g.fillPath (p);
        if (! open && summary.isNotEmpty())
        {
            g.setColour (theme::textFaint);
            g.setFont (theme::font (11.0f));
            g.drawText (summary, r.withTrimmedLeft (90.0f).toNearestInt(), juce::Justification::centredRight, true);
        }
    }
    void mouseEnter (const juce::MouseEvent&) override { hover = true; repaint(); }
    void mouseExit (const juce::MouseEvent&) override  { hover = false; repaint(); }
    void mouseUp (const juce::MouseEvent& e) override  { if (e.mouseWasClicked() && onClick) onClick(); }

private:
    bool open = false, hover = false;
    juce::String summary;
};

/** Models card of the Stems window folded out (kept while the app runs; folded in at first). */
bool gStemModelsOpen = false;

/** Window of the Stems effect: latency mode, a strip per stem (fader + level, SOLO / MUTE like a channel strip;
    ADVANCED adds pan, L / R side mutes and MONO), the models (folded in by default). Switching ADVANCED or
    folding the models makes the window grow / shrink smoothly. */
class StemsPanel final : public AdvancedPanel
{
public:
    StemsPanel (UiContext& c, ChannelFx& s)
        : ctx (c), strip (s), fx (s.stems), mode (c, *fx.mode, theme::fxStems, { "Live", "Fast", "Balanced", "Best" }, stems::modeOrder()),
          on (c, *fx.on, "ON", theme::fxStems), advanced (c, *fx.advanced, "ADVANCED", theme::fxStems)
    {
        for (juce::Component* k : std::initializer_list<juce::Component*> { &mode, &on, &info, &latency, &gpu, &mixBox, &advanced, &modelsBox, &fold })
            addAndMakeVisible (k);
        advanced.setTooltip ("Advanced options per stem: pan, width (instruments), mute its left or right side, mono. Off: they are kept but not used");
        addChildComponent (loading);
        mixBox.onPaint = [this] (juce::Graphics& g) { paintNames (g); };
        mixBox.addChildComponent (advBox);
        advBox.setInterceptsMouseClicks (false, true);
        modelsBox.onPaint = [this] (juce::Graphics& g) { paintModels (g); };
        fold.onClick = [this] { setModelsOpen (! modelsOpen); };
        fold.setTooltip ("Show or hide the models (download, delete, GPU share)");
        for (int k = 0; k < stems::numStems; ++k)
        {
            auto& f = faders.emplace_back (std::make_unique<Fader> (c, *fx.gain[(size_t) k], theme::stemColour (k)));
            auto& m = meters.emplace_back (std::make_unique<StemMeter> (fx, k));
            auto& sw = switches.emplace_back (std::make_unique<StemSwitches> (c, fx, k));
            sw->mute.text = "MUTE";   // full words like in a channel strip (the block keeps M / S)
            sw->solo.text = "SOLO";
            auto& ad = advancedRows.emplace_back (std::make_unique<StemAdvanced> (c, fx, k));
            mixBox.addAndMakeVisible (*f);
            mixBox.addAndMakeVisible (*m);
            sw->addTo (mixBox);
            ad->addTo (advBox, mixBox);
        }
        for (int m = 0; m < stems::kNumModels; ++m)
        {
            auto& b = modelButtons.emplace_back (std::make_unique<Chip> ("", theme::fxStems));
            b->showArrow = false;
            b->centred = true;
            auto& d = deleteButtons.emplace_back (std::make_unique<TrashButton>());
            const auto model = (stems::Model) m;
            b->onClick = [model]
            {
                auto& svc = stems::Service::get();
                const auto st = svc.getStatus (model).state;
                if (st == stems::Service::State::downloading || st == stems::Service::State::preparing) svc.cancelDownload (model);
                else svc.startDownload (model);
            };
            d->setTooltip ("Delete this model");
            d->onClick = [this, model]
            {
                dialog::confirm (this, dialog::Kind::danger, "Delete the model?",
                                 juce::String (stems::modelInfo (model).name) + " is deleted. Channels using it then play unseparated "
                                 "until it is downloaded again.", "Delete", [model] { stems::Service::get().removeModel (model); });
            };
            modelsBox.addAndMakeVisible (*b);
            modelsBox.addChildComponent (*d);
            auto& au = autoToggles.emplace_back (std::make_unique<Toggle> (c, *c.engine.stemsAuto[(size_t) m], "AUTO", theme::fxStems));
            au->setTooltip ("Auto: the usual latency of each mode (Live 1.3 s ... Best 3.6 s). Off: set the GPU share yourself");
            auto& sh = shareSliders.emplace_back (std::make_unique<ShareSlider> (c, *c.engine.stemsGpu[(size_t) m], *c.engine.stemsAuto[(size_t) m]));
            modelsBox.addAndMakeVisible (*au);
            modelsBox.addAndMakeVisible (*sh);
        }
        on.setTooltip ("Switch the separation on or off");
        info.setText ("The Stem Separator (beta) splits the channel into vocals, drums, bass, guitar and the rest. The rest is what remains "
                      "after the others, so nothing is lost: all at 0 dB = the original.\n\n"
                      "Live: HT-Demucs (4 stems, guitar stays in the rest), ~1.3 s late, much lighter on the GPU.\n"
                      "Fast / Balanced / Best: BS-RoFormer SW (6 stems, piano and other instruments are part of the rest), "
                      "2.2 / 2.8 / 3.6 s late; Best is the cleanest.\n\n"
                      "The channel plays late so the model can hear what comes next: meant for playback you play or sing along to. "
                      "If the GPU is late, that part plays unseparated instead of a dropout.");
        on.setTooltip ("Switch the separation on or off");
        info.setText ("The Stem Separator (beta) splits the channel into vocals, drums, bass, guitar and the rest. The rest is what remains "
                      "after the others, so nothing is lost: all at 0 dB = the original.\n\n"
                      "Live: HT-Demucs (4 stems, guitar stays in the rest), ~1.3 s late, much lighter on the GPU.\n"
                      "Fast / Balanced / Best: BS-RoFormer SW (6 stems, piano and other instruments are part of the rest), "
                      "2.2 / 2.8 / 3.6 s late; Best is the cleanest.\n\n"
                      "The channel plays late so the model can hear what comes next: meant for playback you play or sing along to. "
                      "If the GPU is late, that part plays unseparated instead of a dropout.");
        fx.meterUsers.fetch_add (1);
        modelsOpen = gStemModelsOpen;
        advPos = advTarget();
        modelsPos = modelsTarget();
        fold.setOpen (modelsOpen);
        setSize (kWidth, heightNow());
        tick();
    }
    ~StemsPanel() override { fx.meterUsers.fetch_sub (1); }

    void resized() override
    {
        cards.clear();
        auto r = getLocalBounds().reduced (kPad);
        const auto top = r.removeFromTop (kModeCard);
        auto modeArea = card (top, "Latency mode");
        on.setBounds (captionSlot (top, 44));
        info.setBounds (captionSlot (top, 20, 52).withSizeKeepingCentre (InfoButton::kSize, InfoButton::kSize));
        mode.setBounds (modeArea.removeFromTop (30));
        modeArea.removeFromTop (6);
        gpu.setBounds (modeArea.removeFromRight (240).withSizeKeepingCentre (240, 18));
        latency.setBounds (modeArea);
        r.removeFromTop (kGap);

        const float adv = eased (advPos);
        const int advH = juce::roundToInt (adv * StemAdvanced::kHeight);
        const auto stemsArea = r.removeFromTop (kStemsCard + advH);
        auto mix = card (stemsArea, "Stems");
        advanced.setBounds (captionSlot (stemsArea, 86));
        mixBox.setBounds (mix);
        loading.setBounds (mix);
        layoutStems (mixBox.getLocalBounds(), adv, advH);
        r.removeFromTop (kGap);

        // Models: the caption folds the card; its content sits in a box that is cut off while the card folds.
        const int bodyH = juce::roundToInt (eased (modelsPos) * (kModelsBody + 8));
        const auto modelsArea = r.removeFromTop (kCaption + 2 + bodyH);
        cards.push_back ({ modelsArea, "Models" });
        fold.setBounds (modelsArea.withHeight (kCaption + 2).reduced (4, 2));
        modelsBox.setBounds (modelsArea.reduced (10, 0).withTrimmedTop (kCaption).withHeight (juce::jmax (0, bodyH - 4)));
        modelsBox.setVisible (bodyH > 4);
        layoutModels (juce::Rectangle<int> (0, 0, modelsBox.getWidth(), kModelsBody));
    }

    /** One strip per stem, like a channel strip: (ADVANCED: pan, L / R) fader + level, SOLO (MONO SOLO), MUTE.
        Buttons centred under the fader cap + level, the advanced rows open from under the names. */
    void layoutStems (juce::Rectangle<int> mix, float adv, int advH)
    {
        names.clear();
        mix.removeFromTop (16);   // names (painted)
        advBox.setBounds (mix.removeFromTop (advH));
        advBox.setVisible (advH > 0);
        const int n = stems::numStems, colW = mix.getWidth() / n;
        for (int k = 0; k < n; ++k)
        {
            auto col = juce::Rectangle<int> (mix.getX() + k * colW, mix.getY(), colW, mix.getHeight()).reduced (8, 0);
            names.push_back ({ col.getX(), 0, col.getWidth(), 16 });
            // Fader cap (30, Fader::paint) + gap + level, as one group in the middle of the column.
            constexpr int meterW = 10, gapW = 4, group = 30 + gapW + meterW;
            const int bw = juce::jmin (col.getWidth(), kButtonWidth);
            const int centreX = col.getCentreX();

            auto& sw = *switches[(size_t) k];
            auto& ad = *advancedRows[(size_t) k];
            auto buttons = col.removeFromBottom (20 + 3 + 24).withSizeKeepingCentre (bw, 20 + 3 + 24);
            auto row = buttons.removeFromTop (20);
            buttons.removeFromTop (3);
            sw.mute.setBounds (buttons);
            const int monoW = juce::roundToInt (adv * (float) (bw - 3) * 0.5f);   // MONO slides in beside SOLO
            ad.mono.setVisible (monoW > 4);
            if (monoW > 4)
            {
                ad.mono.setBounds (row.removeFromLeft (monoW));
                row.removeFromLeft (3);
            }
            sw.solo.setBounds (row);
            col.removeFromBottom (8);

            auto meterArea = juce::Rectangle<int> (centreX - group / 2, col.getY(), group, col.getHeight()).removeFromRight (meterW);
            meters[(size_t) k]->setBounds (meterArea.reduced (0, 14));
            faders[(size_t) k]->setBounds (col.withRight (meterArea.getX() - gapW));

            // Advanced rows at their full size, anchored to the bottom of the opening box (they slide out from under the names).
            ad.setBounds (juce::Rectangle<int> (col.getX(), advH - StemAdvanced::kHeight, col.getWidth(), StemAdvanced::kHeight), bw);
        }
    }

    void layoutModels (juce::Rectangle<int> models)
    {
        modelRows.clear();
        gpuRows.clear();
        for (int m = 0; m < stems::kNumModels; ++m)
        {
            auto row = models.removeFromTop (kModelRow);
            auto gpuRow = row.removeFromBottom (26);
            auto buttons = row.removeFromRight (190);
            deleteButtons[(size_t) m]->setBounds (buttons.removeFromRight (28).withSizeKeepingCentre (28, 26));
            buttons.removeFromRight (6);
            modelButtons[(size_t) m]->setBounds (buttons.withSizeKeepingCentre (buttons.getWidth(), 26));
            modelRows.push_back (row);
            gpuRow.removeFromLeft (34);   // "GPU" (painted)
            autoToggles[(size_t) m]->setBounds (gpuRow.removeFromLeft (52).withSizeKeepingCentre (52, 22));
            gpuRow.removeFromLeft (8);
            shareSliders[(size_t) m]->setBounds (gpuRow.removeFromLeft (300));
            gpuRows.push_back (gpuRow.withTrimmedLeft (12));   // resulting latency (painted)
        }
    }

    void paintNames (juce::Graphics& g)
    {
        g.setFont (theme::font (11.0f, true));
        const bool guitar = stems::hasGuitar (juce::roundToInt (fx.mode->get()));
        for (int k = 0; k < (int) names.size(); ++k)
        {
            g.setColour (theme::stemColour (k).withAlpha (k == stems::guitar && ! guitar ? 0.35f : 1.0f));
            g.drawText (kStemLabels[k], names[(size_t) k], juce::Justification::centred);
        }
    }

    void paintModels (juce::Graphics& g)
    {
        for (int m = 0; m < (int) modelRows.size(); ++m)
        {
            const auto model = (stems::Model) m;
            const auto& inf = stems::modelInfo (model);
            const auto& st = status[(size_t) m];
            auto r = modelRows[(size_t) m].reduced (0, 4);
            g.setColour (theme::text);
            g.setFont (theme::font (12.0f, true));
            g.drawText (juce::String (inf.name) + (m == (int) stems::Model::demucs ? "  -  Live" : "  -  Fast, Balanced, Best")
                        + "   (" + juce::String (inf.bytes / 1000000) + " MB)", r.removeFromTop (17), juce::Justification::centredLeft);
            g.setFont (theme::font (11.0f));
            g.setColour (theme::textFaint);
            g.drawFittedText (inf.license, r.removeFromTop (15), juce::Justification::centredLeft, 1, 0.9f);
            auto problem = stemsProblem (st, model);
            if (st.state == stems::Service::State::noModel)
                problem = stems::Service::modelFile (model).existsAsFile() ? "Downloaded: loads onto the GPU when a channel uses this mode"
                                                                           : "Not downloaded yet";
            g.setColour (st.state == stems::Service::State::failed ? theme::warn : theme::textDim);
            g.drawFittedText (problem.isNotEmpty() ? problem.replace (": click here", "")
                                                   : (st.device.isNotEmpty() ? st.device : juce::String ("GPU")) + ": "
                                                     + juce::String (juce::roundToInt (st.inferenceMs)) + " ms per "
                                                     + juce::String (inf.samples / 44100.0, 1) + "-s piece",
                              r.removeFromTop (15), juce::Justification::centredLeft, 1, 0.9f);
            // GPU setting: what latency it gives in the model's modes.
            if (juce::isPositiveAndBelow (m, (int) gpuRows.size()))
            {
                const auto gr = gpuRows[(size_t) m];
                g.setColour (theme::textDim);
                g.drawText ("GPU", gr.withX (modelRows[(size_t) m].getX()).withWidth (34), juce::Justification::centredLeft);
                const auto tuning = ctx.engine.stemsTuning (model);
                const double ref = stems::Service::referenceMs (model);
                juce::StringArray lat;
                for (int mode : stems::modeOrder())
                    if (stems::modelFor (mode) == model)
                        lat.add (stems::modeNames()[mode] + " " + juce::String (stems::timingFor (mode, tuning, ref).latency(), 2) + " s");
                g.setColour (tuning.automatic ? theme::textFaint : theme::text);
                g.drawFittedText ("Latency: " + lat.joinIntoString (", "), gr, juce::Justification::centredLeft, 1, 0.85f);
            }
        }
    }

    /** For the screenshots: fold the models in / out at once. */

private:
    static constexpr int kWidth = 720, kButtonWidth = 92;
    static constexpr int kModeCard = kCaption + 30 + 6 + 40 + 8;
    static constexpr int kStemsCard = kCaption + 16 + 214 + 8 + 20 + 3 + 24 + 8;
    static constexpr int kModelRow = 54 + 30;
    static constexpr int kModelsBody = 2 * kModelRow;
    static constexpr double kGlideSeconds = 0.24;

    float advTarget() const { return fx.advanced->isOn() ? 1.0f : 0.0f; }
    float modelsTarget() const { return modelsOpen ? 1.0f : 0.0f; }
    static float eased (float p) { return p * p * (3.0f - 2.0f * p); }
    int heightNow() const
    {
        return 2 * kPad + kModeCard + kGap + kStemsCard + juce::roundToInt (eased (advPos) * StemAdvanced::kHeight)
             + kGap + kCaption + 2 + juce::roundToInt (eased (modelsPos) * (kModelsBody + 8));
    }
    void setModelsOpen (bool o)
    {
        modelsOpen = gStemModelsOpen = o;
        fold.setOpen (o);
    }
    /** Takes the height of the current glide position: the window grows / shrinks with it (top edge stays). */
    void applySize()
    {
        const int h = heightNow();
        if (h == getHeight()) { resized(); return; }
        if (auto* w = findParentComponentOfClass<juce::ResizableWindow>()) w->setContentComponentSize (getWidth(), h);
        else setSize (getWidth(), h);
    }
    void frame (double t)
    {
        const float at = advTarget(), mt = modelsTarget();
        if (advPos == at && modelsPos == mt) { lastFrame = 0.0; return; }
        const float step = lastFrame > 0.0 ? (float) (juce::jlimit (0.0, 0.05, t - lastFrame) / kGlideSeconds) : 1.0f / 15.0f;
        lastFrame = t;
        auto approach = [step] (float& p, float target) { p = p < target ? juce::jmin (target, p + step) : juce::jmax (target, p - step); };
        approach (advPos, at);
        approach (modelsPos, mt);
        applySize();
    }

    void tick() override
    {
        updateStemsInfo (ctx.engine, strip, latency, gpu, misses);
        auto& svc = stems::Service::get();
        using S = stems::Service::State;
        juce::String key;
        for (int m = 0; m < stems::kNumModels; ++m)
        {
            const auto model = (stems::Model) m;
            status[(size_t) m] = svc.getStatus (model);
            const auto& st = status[(size_t) m];
            const bool busy = st.state == S::downloading || st.state == S::preparing;
            const bool have = stems::Service::modelFile (model).existsAsFile();
            auto& b = *modelButtons[(size_t) m];
            const bool failed = st.state == S::failed;
            const juce::String text = busy ? "Cancel download" : have ? "Download again" : "Download";
            if (b.text != text) { b.text = text; b.repaint(); }
            b.setVisible (st.state != S::unavailable && (busy || ! have || failed));
            deleteButtons[(size_t) m]->setVisible (have && ! busy);
            key << stemsProblem (st, model) << st.device << juce::roundToInt (st.inferenceMs) << (int) have
                << ctx.engine.stemsGpu[(size_t) m]->getVersion() << ctx.engine.stemsAuto[(size_t) m]->getVersion();
        }
        const bool guitar = stems::hasGuitar (juce::roundToInt (fx.mode->get()));
        const float a = guitar ? 1.0f : 0.35f;
        faders[stems::guitar]->setAlpha (a);
        switches[stems::guitar]->setAlpha (a);
        advancedRows[stems::guitar]->setAlpha (a);
        faders[stems::guitar]->setTooltip (guitar ? juce::String() : kNoGuitarTip);
        key << (int) guitar;
        if (key != shownKey) { shownKey = key; repaint(); mixBox.repaint(); modelsBox.repaint(); }
        // Models folded in: open it by itself once when the current mode's model needs attention (not downloaded,
        // downloading, failed), so the "download it below" line points at something visible.
        {
            const auto model = stems::modelFor (juce::roundToInt (fx.mode->get()));
            const auto& st = status[(size_t) model];
            const bool attention = st.state == S::failed || st.state == S::downloading || st.state == S::preparing
                                || (st.state == S::noModel && ! stems::Service::modelFile (model).existsAsFile());
            if (attention && ! modelsOpen && ! openedForAttention) { openedForAttention = true; setModelsOpen (true); }
            juce::StringArray parts;
            for (int m = 0; m < stems::kNumModels; ++m)
            {
                const auto mdl = (stems::Model) m;
                const juce::String name = juce::String (stems::modelInfo (mdl).name).upToFirstOccurrenceOf (" ", false, false).upToFirstOccurrenceOf (",", false, false);
                const auto& ms = status[(size_t) m];
                parts.add (name + ": " + (ms.state == S::failed ? "error" : ms.state == S::downloading ? "downloading"
                                          : stems::Service::modelFile (mdl).existsAsFile() ? "downloaded" : "not downloaded"));
            }
            fold.setSummary (parts.joinIntoString ("   "));
        }
        // Not on screen (no frames come): no glide, take the new size at once.
        if (! isShowing() && (advTarget() != advPos || modelsTarget() != modelsPos)) { advPos = advTarget(); modelsPos = modelsTarget(); applySize(); }
        const auto cover = stemsCover (strip);
        loading.set (cover.spin, cover.line);
        loading.setVisible (cover.show);
        mixBox.setBlurred (cover.show);
    }

    UiContext& ctx;
    ChannelFx& strip;
    StemsFx& fx;
    ChoiceSegments mode;
    Toggle on;
    InfoButton info;
    StemsLatency latency;
    GpuBar gpu;
    BlurBox mixBox, modelsBox;
    juce::Component advBox;
    FoldCaption fold;
    StemsLoading loading;
    std::vector<std::unique_ptr<Fader>> faders;
    std::vector<std::unique_ptr<StemMeter>> meters;
    std::vector<std::unique_ptr<StemSwitches>> switches;
    std::vector<std::unique_ptr<StemAdvanced>> advancedRows;
    Toggle advanced;
    bool modelsOpen = false, openedForAttention = false;
    float advPos = 0.0f, modelsPos = 0.0f;   // glide 0..1 (linear; eased when used)
    double lastFrame = 0.0;
    std::vector<std::unique_ptr<Chip>> modelButtons;
    std::vector<std::unique_ptr<TrashButton>> deleteButtons;
    std::vector<std::unique_ptr<Toggle>> autoToggles;
    std::vector<std::unique_ptr<ShareSlider>> shareSliders;
    std::vector<juce::Rectangle<int>> names, modelRows, gpuRows;
    MissWindow misses;
    std::array<stems::Service::Status, stems::kNumModels> status;
    juce::String shownKey;
    VBlank vblank { this, [this] (double t) { frame (t); } };
};

/** Lights up the arc of each knob of the block in its stem's colour with the stem's level (after gain, mute and solo).
    Smooth: fast rise (~25 ms), slow fall (~0.3 s); a knob repaints only when its glow changed. No painting itself. */
class StemGlow final : public juce::Component
{
public:
    explicit StemGlow (StemsFx& f) : fx (f)
    {
        setInterceptsMouseClicks (false, false);
        fx.meterUsers.fetch_add (1);
    }
    ~StemGlow() override { fx.meterUsers.fetch_sub (1); }
    void setKnobs (std::vector<Knob*> k) { knobs = std::move (k); for (auto* kn : knobs) kn->setGlow (0.0f); }

private:
    void frame (double t)
    {
        const float dt = last > 0.0 ? (float) juce::jlimit (0.0, 0.1, t - last) : 1.0f / 60.0f;
        last = t;
        float gains[stems::numStems];
        fx.gains (gains);
        for (int k = 0; k < stems::numStems && k < (int) knobs.size(); ++k)
        {
            const float pk = fx.takePeak (k, StemsFx::block) * gains[k];
            // Brightness over -42 .. -6 dB (music sits there), a little curved so quiet parts still show.
            const float target = pk > 1.0e-5f ? std::sqrt (juce::jlimit (0.0f, 1.0f, (gainToDb (pk) + 42.0f) / 36.0f)) : 0.0f;
            float& v = level[(size_t) k];
            v += (target - v) * (1.0f - std::exp (-dt / (target > v ? 0.025f : 0.3f)));
            knobs[(size_t) k]->setGlow (v < 0.01f ? 0.0f : v);
        }
    }
    StemsFx& fx;
    std::vector<Knob*> knobs;
    std::array<float, stems::numStems> level {};
    double last = 0.0;
    VBlank vblank { this, [this] (double t) { frame (t); } };
};

/** The Stems block: a level and mute / solo per stem, the latency (large) and the GPU load. */
class StemsUnit final : public juce::Component
{
public:
    StemsUnit (UiContext& c, ChannelFx& s, const juce::String& title)
        : ctx (c), strip (s), fx (s.stems), section (title, theme::fxStems), on (c, *fx.on, "ON", theme::fxStems), glow (s.stems)
    {
        addAndMakeVisible (section);
        section.addAndMakeVisible (glow);
        section.addAndMakeVisible (on);
        section.addAndMakeVisible (knobBox);
        section.addChildComponent (loading);
        std::vector<Knob*> lit;
        for (int k = 0; k < stems::numStems; ++k)
        {
            auto& knob = knobs.emplace_back (std::make_unique<Knob> (c, *fx.gain[(size_t) k], kStemLabels[k], theme::stemColour (k)));
            auto& sw = switches.emplace_back (std::make_unique<StemSwitches> (c, fx, k));
            knobBox.addAndMakeVisible (*knob);
            sw->addTo (knobBox);
            lit.push_back (knob.get());
        }
        glow.setKnobs (std::move (lit));
        for (juce::Component* k : std::initializer_list<juce::Component*> { &latency, &gpu, &statusChip }) section.addChildComponent (k);
        latency.setInterceptsMouseClicks (true, false);
        statusChip.showArrow = false;
        statusChip.onClick = [this] { openPanel(); };
        statusChip.setTooltip ("Models and latency mode");
        section.enableGear ([this] { openPanel(); });
        tick (true);
    }
    Section& getSection() noexcept { return section; }

    void resized() override
    {
        section.setBounds (getLocalBounds());
        on.setBounds (section.headerSlot());
        auto cc = section.content();
        // Knobs + switches take what they need (~100 px); the rest goes to the latency / GPU line (up to two lines).
        auto info = cc.removeFromBottom (juce::jlimit (22, 40, cc.getHeight() - 100));
        statusChip.setBounds (info.withSizeKeepingCentre (info.getWidth(), juce::jmin (info.getHeight(), 26)));
        // Top: latency (large) on the left, the GPU bar fills the rest; below: the mode / warning line, full width.
        latency.setBounds (info);
        const int big = info.getHeight() >= 30 ? info.getHeight() * 3 / 5 : info.getHeight();
        gpu.setBounds (info.withHeight (big).withTrimmedLeft (70).withSizeKeepingCentre (info.getWidth() - 70, 18));
        cc.removeFromBottom (4);
        const int n = stems::numStems, gap = 4;
        const int w = (cc.getWidth() - gap * (n - 1)) / n;
        auto row = cc.removeFromBottom (18);
        cc.removeFromBottom (2);
        const int knobH = juce::jmin (cc.getHeight(), 76);
        const auto box = cc.withTop (cc.getBottom() - knobH).getUnion (row);
        knobBox.setBounds (box);
        loading.setBounds (box);
        for (int k = 0; k < n; ++k)
        {
            const int x = cc.getX() + k * (w + gap) - box.getX();
            knobs[(size_t) k]->setBounds ({ x, cc.getBottom() - knobH - box.getY(), w, knobH });
            switches[(size_t) k]->setBounds ({ x, row.getY() - box.getY(), w, row.getHeight() });
        }
        glow.setBounds ({});
    }

    /** Called with the rack's meters (~60 Hz); 6 Hz is enough here. */
    void tick (bool now = false)
    {
        if (! now && ++ticks % 10 != 0) return;
        const int mode = juce::roundToInt (fx.mode->get());
        const auto model = stems::modelFor (mode);
        const auto st = stems::Service::get().getStatus (model);
        const auto problem = stemsProblem (st, model);
        const bool running = problem.isEmpty();
        statusChip.setVisible (! running);
        latency.setVisible (running);
        gpu.setVisible (running);
        if (! running)
        {
            const auto colour = st.state == stems::Service::State::failed ? theme::warn : theme::fxStems;
            const auto text = (mode == stems::kLiveMode ? "Live: " : "") + problem;
            if (text != statusChip.text || colour != statusChip.colour)
            {
                statusChip.text = text;
                statusChip.colour = colour;
                statusChip.repaint();
            }
        }
        else updateStemsInfo (ctx.engine, strip, latency, gpu, misses);
        const auto cover = stemsCover (strip);
        loading.set (cover.spin, running ? cover.line : juce::String());
        loading.setVisible (cover.show);
        knobBox.setBlurred (cover.show);
        const bool guitar = stems::hasGuitar (mode);
        const float a = guitar ? 1.0f : 0.35f;
        if (knobs[stems::guitar]->getAlpha() != a)
        {
            knobs[stems::guitar]->setAlpha (a);
            switches[stems::guitar]->setAlpha (a);
            knobs[stems::guitar]->setTooltip (guitar ? juce::String() : kNoGuitarTip);
        }
    }

private:
    void openPanel() { ctx.openPanel (std::make_unique<StemsPanel> (ctx, strip), section.title + "  -  " + nameOf (ctx.engine, strip)); }

    UiContext& ctx;
    ChannelFx& strip;
    StemsFx& fx;
    Section section;
    Toggle on;
    StemGlow glow;
    BlurBox knobBox;
    StemsLoading loading;
    std::vector<std::unique_ptr<Knob>> knobs;
    std::vector<std::unique_ptr<StemSwitches>> switches;
    StemsLatency latency;
    GpuBar gpu;
    Chip statusChip { "", theme::fxStems };
    MissWindow misses;
    int ticks = 0;
};
} // namespace

Section* buildStemsUnit (BuiltUnit& u, UiContext& ctx, int channel, int, juce::Colour, const juce::String& title)
{
    auto st = std::make_unique<StemsUnit> (ctx, ctx.engine.fxOf (channel), title);
    auto* sec = &st->getSection();
    sec->tag = "BETA";
    u.tick = [p = st.get()] { p->tick(); };
    u.width = 300;
    u.comp = std::move (st);
    return sec;
}

} // namespace hydra::fxui

namespace hydra
{
std::unique_ptr<juce::Component> makeStemsPanel (UiContext& c, ChannelFx& s) { return std::make_unique<fxui::StemsPanel> (c, s); }
} // namespace hydra
