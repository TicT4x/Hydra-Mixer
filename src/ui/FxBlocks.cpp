#include "FxUnits.h"

// The blocks of EQ, gate, denoiser, compressor, limiter, utility, speaker / headphone correction and Studio Voice,
// with their windows.

namespace hydra::fxui
{
//==============================================================================
/** Import / export / clear of one EQ (instance k) of a channel. Copy / paste: right-click the block. */
void showEqMenu (UiContext& ctx, int channel, int k, juce::Component& target)
{
    auto* e = &ctx.engine;
    juce::Component::SafePointer<juce::Component> near (&target);
    juce::PopupMenu m;
    m.addSectionHeader ("EQ" + (k > 0 ? " " + juce::String (k + 1) : juce::String()) + " of " + channelCode (channel));
    static std::unique_ptr<juce::FileChooser> chooser;
    const auto dir = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory);
    m.addItem ("Export EQ...", [e, channel, k, dir]
    {
        const auto name = e->channelName (channel);
        chooser = std::make_unique<juce::FileChooser> ("Export EQ", dir.getChildFile (juce::File::createLegalFileName (name + " EQ") + clip::kEqExtension),
                                                       juce::String ("*") + clip::kEqExtension);
        chooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting, [e, channel, k] (const juce::FileChooser& fc)
        {
            auto f = fc.getResult();
            if (f == juce::File()) return;
            if (auto xml = clip::copyBuiltin (*e, channel, Fx::eq, k)) xml->writeTo (f.withFileExtension (clip::kEqExtension));
        });
    });
    m.addItem ("Import EQ...", [e, channel, k, dir, near]
    {
        chooser = std::make_unique<juce::FileChooser> ("Import EQ", dir, juce::String ("*") + clip::kEqExtension);
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles, [e, channel, k, near] (const juce::FileChooser& fc)
        {
            const auto f = fc.getResult();
            if (f == juce::File()) return;
            auto xml = clip::parse (f.loadFileAsString());
            if (xml == nullptr || ! clip::pasteBuiltinSettings (*e, channel, Fx::eq, k, *xml))
                dialog::message (near.getComponent(), dialog::Kind::warning, "EQ could not be imported",
                                 f.getFileName() + " is not an EQ exported from Hydra Mixer.");
        });
    });
    m.addSeparator();
    m.addItem ("Remove all bands", [&ctx, channel, k]
    {
        auto* eq = &ctx.engine.fxOf (channel).eqs[(size_t) k];
        for (int b = 0; b < ParamEq::kBands; ++b)
            for (auto* p : { eq->bandOn[(size_t) b], eq->enabled[(size_t) b], eq->type[(size_t) b], eq->gain[(size_t) b], eq->freq[(size_t) b], eq->q[(size_t) b] })
                p->reset();
    });
    m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&target));
}

//==============================================================================
/** EQ block: type picker | curve | selected band controls. Shared by inputs and buses. */

namespace
{
class EqSection final : public juce::Component, private ParamPoller::Client
{
public:
    EqSection (UiContext& c, ParamEq& e, juce::Colour col, int selectIndex, int instance, const juce::String& title)
        : ctx (c), eq (e), colour (col), section (title, theme::fxEq), onToggle (c, *e.on, "ON", theme::fxEq), graph (c, e, col)
    {
        addAndMakeVisible (section);
        section.addAndMakeVisible (onToggle);
        section.addAndMakeVisible (graph);
        section.addAndMakeVisible (expand);
        section.addAndMakeVisible (menu);
        section.headerExtra = 62;   // expand + menu in front of the ON toggle
        onToggle.setTooltip ("Switch the whole EQ on or off");
        expand.setTooltip ("Open the EQ in a large window");
        expand.onClick = [this, selectIndex, instance] { if (ctx.openEqWindow) ctx.openEqWindow (selectIndex, instance); };
        menu.showArrow = false;
        menu.centred = true;
        menu.setTooltip ("Import or export this EQ, remove all bands");
        menu.onClick = [this, selectIndex, instance] { showEqMenu (ctx, selectIndex, instance, menu); };
        graph.onBandSelected = [this] (int b) { bindBand (b); };
        smoothKnob.setTooltip ("Match: how much the difference is smoothed (0 = every detail)");
        amountKnob.setTooltip ("Match: how far this channel is moved toward the reference");
        matchToggle.setTooltip ("Switch the match on / off. Open the large window to capture or to turn it into bands");
        for (juce::Component* c : std::initializer_list<juce::Component*> { &smoothKnob, &amountKnob, &matchToggle })
            section.addChildComponent (c);
        bindBand (0);
        for (int k = 0; k < ParamEq::kBands; ++k) // show the first band in use
            if (eq.bandOn[(size_t) k]->isOn()) { graph.setSelectedBand (k); break; }
        ParamPoller::attach (this);
    }

    ~EqSection() override { ParamPoller::detach (this); }

    Section& getSection() noexcept { return section; }

    void resized() override
    {
        section.setBounds (getLocalBounds());
        onToggle.setBounds (section.headerSlot());
        const auto header = section.headerSlot();
        expand.setBounds (header.withRight (section.beforeSwitch()).withLeft (section.beforeSwitch() - 26));
        menu.setBounds (header.withRight (expand.getX() - 4).withLeft (expand.getX() - 30));
        auto r = section.content();
        typeBar->setBounds (r.removeFromLeft (34));
        r.removeFromLeft (6);
        const auto card = r.removeFromRight (172);
        r.removeFromRight (8);
        graph.setBounds (r);

        // The selected band has its own framed card, so its switch is not mistaken for the EQ's.
        // Knobs and switch sit together in the middle of it.
        section.subCard = card;
        auto col = card.reduced (8, 6);
        constexpr int knobsH = 70, gap = 8, footH = 22;
        auto group = col.withSizeKeepingCentre (col.getWidth(), juce::jmin (col.getHeight(), knobsH + gap + footH));
        auto foot = group.removeFromBottom (footH).withSizeKeepingCentre (juce::jmin (col.getWidth(), 138), footH);
        group.removeFromBottom (gap);
        // Match mode: SMOOTH / AMOUNT and the match's switch in the card instead of the band.
        matchToggle.setBounds (foot);
        rowLayout (group.withSizeKeepingCentre (juce::jmin (group.getWidth(), 120), group.getHeight()), { &smoothKnob, &amountKnob }, 4);
        bandRemove.setBounds (foot.removeFromRight (26));
        foot.removeFromRight (4);
        bandToggle->setBounds (foot);
        rowLayout (group, { gainKnob.get(), freqKnob.get(), qKnob.get() }, 2);
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        if (shownMatch || eq.bandOn[(size_t) graph.getSelectedBand()]->isOn()) return;
        g.setColour (theme::textFaint);
        g.setFont (theme::font (11.5f));
        g.drawFittedText ("No band", section.subCard, juce::Justification::centred, 1);
    }

private:
    void bindBand (int b)
    {
        const auto k = (size_t) b;
        const auto bc = theme::bandColour (b);
        section.subCardColour = bc.withAlpha (0.35f);
        typeBar = std::make_unique<EqTypeBar> (ctx, *eq.type[k], bc);
        bandToggle = std::make_unique<Toggle> (ctx, *eq.enabled[k], "BAND " + juce::String (b + 1) + " ON", bc);
        bandToggle->setTooltip ("Switch this band on or off (off keeps its settings). Click an empty spot in the curve to add a band.");
        bandRemove.setTooltip ("Remove this band");
        bandRemove.onClick = [this, b]
        {
            juce::Component::SafePointer<EqSection> safe (this);
            juce::MessageManager::callAsync ([safe, b] { if (safe != nullptr) safe->graph.removeBand (b); });
        };
        section.addAndMakeVisible (bandRemove);
        gainKnob = std::make_unique<Knob> (ctx, *eq.gain[k], "GAIN", bc);
        freqKnob = std::make_unique<Knob> (ctx, *eq.freq[k], "FREQ", bc);
        qKnob = std::make_unique<Knob> (ctx, *eq.q[k], "Q", bc);
        for (juce::Component* c : std::initializer_list<juce::Component*> { typeBar.get(), (juce::Component*) bandToggle.get(),
                                    (juce::Component*) gainKnob.get(), (juce::Component*) freqKnob.get(), (juce::Component*) qKnob.get() })
            section.addAndMakeVisible (c);
        typeVersion = 0;
        shownUsed = -1;
        pollParams();
        resized();
        section.repaint();
        repaint();
    }

    void pollParams() override
    {
        const auto* t = eq.type[(size_t) graph.getSelectedBand()];
        if (t->getVersion() != typeVersion)
        {
            typeVersion = t->getVersion();
            gainKnob->setAlpha (ParamEq::typeUsesGain (juce::roundToInt (t->get())) ? 1.0f : 0.35f);
        }
        const bool matching = eq.matchMode();
        {
            // Tag after the title: the channel mode (if not stereo), MATCH, DELTA.
            juce::StringArray tags;
            if (eq.modeIndex() == ParamEq::leftRight) tags.add ("L/R");
            if (eq.modeIndex() == ParamEq::midSide) tags.add ("M/S");
            if (matching) tags.add ("MATCH");
            if (eq.delta->isOn()) tags.add ("DELTA");
            const auto tag = tags.joinIntoString ("  ");
            if (tag != section.tag)
            {
                section.tag = tag;
                section.tagColour = eq.delta->isOn() ? theme::warn : juce::Colour();
                section.repaint();
            }
        }
        const bool used = eq.bandOn[(size_t) graph.getSelectedBand()]->isOn() && ! matching;
        if ((used ? 1 : 0) == shownUsed && matching == shownMatch) return;
        shownUsed = used ? 1 : 0;
        shownMatch = matching;
        for (juce::Component* c : std::initializer_list<juce::Component*> { typeBar.get(), (juce::Component*) bandToggle.get(), &bandRemove,
                                    (juce::Component*) gainKnob.get(), (juce::Component*) freqKnob.get(), (juce::Component*) qKnob.get() })
            c->setVisible (used);
        for (juce::Component* c : std::initializer_list<juce::Component*> { &smoothKnob, &amountKnob, &matchToggle }) c->setVisible (matching);
        section.subCardColour = matching ? theme::fxMatch.withAlpha (0.35f) : theme::bandColour (graph.getSelectedBand()).withAlpha (0.35f);
        section.repaint();
        repaint();
    }

    UiContext& ctx;
    ParamEq& eq;
    juce::Colour colour;
    Section section;
    Toggle onToggle;
    EqGraph graph;
    ExpandButton expand;
    Chip menu { "...", theme::text };
    std::unique_ptr<EqTypeBar> typeBar;
    std::unique_ptr<Toggle> bandToggle;
    TrashButton bandRemove;
    std::unique_ptr<Knob> gainKnob, freqKnob, qKnob;
    Knob smoothKnob { ctx, *eq.matchSmooth, "SMOOTH", theme::fxMatch }, amountKnob { ctx, *eq.matchAmount, "AMOUNT", theme::fxMatch };
    Toggle matchToggle { ctx, *eq.matchOn, "MATCH ON", theme::fxMatch };
    uint32_t typeVersion = 0;
    int shownUsed = -1;
    bool shownMatch = false;
};

//==============================================================================
class GatePanel final : public AdvancedPanel
{
public:
    GatePanel (UiContext& c, ChannelFx& s, GateFx& g)
        : strip (s), fx (g),
          thr (c, *g.thr, "THRESHOLD", theme::fxGate), range (c, *g.range, "RANGE", theme::fxGate),
          attack (c, *g.attack, "ATTACK", theme::fxGate), hold (c, *g.hold, "HOLD", theme::fxGate),
          release (c, *g.release, "RELEASE", theme::fxGate),
          sc (c, *g.scOn, "ON", theme::fxGate), scFreq (c, *g.scFreq, "FREQUENCY", theme::fxGate),
          on (c, *g.on, "ON", theme::fxGate),
          voice (c, *g.voice, "ON", theme::fxGate), voiceThr (c, *g.voiceThr, "VOICE THR", theme::fxGate),
          state ([&g] { return g.on->isOn() ? juce::jmap (gainToDb (g.dsp.shownGain.load()), -80.0f, 0.0f, 0.0f, 1.0f) : 0.0f; }, theme::fxGate, "OPEN"),
          vad ([&s] { return juce::jmax (0.0f, s.voiceProbability()); }, theme::fxGate, "VOICE")
    {
        vad.setBallistics (kVoiceRise, kVoiceFall);
        showValues ({ &thr, &range, &attack, &hold, &release, &scFreq, &voiceThr });
        for (juce::Component* k : std::initializer_list<juce::Component*> { &thr, &range, &attack, &hold, &release, &sc, &scFreq,
                                                                           &on, &voice, &voiceThr, &state, &vad, &info })
            addAndMakeVisible (k);
        on.setTooltip ("Switch the gate on or off");
        sc.setTooltip ("The gate listens only to this frequency region (e.g. to ignore rumble)");
        voice.setTooltip ("Voice Key: the gate only opens while the denoiser detects speech (needs the denoiser on)");
        info.setText ("Gate\nSidechain filter: the gate listens only to this frequency region (e.g. ignore rumble).\n\n"
                      "Voice Key: it only opens while the denoiser detects speech, so keyboard and background noise stay out. "
                      "Needs the denoiser in the chain and switched on.");
        setSize (660, 2 * kPad + 2 * kCardHeight + kGap);
    }

    void resized() override
    {
        cards.clear();
        auto r = getLocalBounds().reduced (kPad);
        const auto top = r.removeFromTop (kCardHeight);
        rowLayout (card (top, "Gate"), { &thr, &range, &attack, &hold, &release });
        on.setBounds (captionSlot (top, 44));
        info.setBounds (captionSlot (top, 20, 52).withSizeKeepingCentre (InfoButton::kSize, InfoButton::kSize));
        r.removeFromTop (kGap);

        const auto filter = r.removeFromLeft (160);
        scFreq.setBounds (card (filter, "Sidechain filter").withSizeKeepingCentre (84, kKnobs));
        sc.setBounds (captionSlot (filter, 44));
        r.removeFromLeft (kGap);

        const auto key = r.removeFromLeft (160);
        voiceThr.setBounds (card (key, "Voice Key").withSizeKeepingCentre (84, kKnobs));
        voice.setBounds (captionSlot (key, 44));
        r.removeFromLeft (kGap);

        auto live = card (r, "Now");
        auto barsArea = live.removeFromTop (46).withTrimmedTop (4);
        state.setBounds (barsArea.removeFromTop (14));
        barsArea.removeFromTop (10);
        vad.setBounds (barsArea.removeFromTop (14));
        hint = live;
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        // Only a warning stays as text: everything else is behind the "i".
        if (! needsDenoiser()) return;
        g.setColour (theme::warn);
        g.setFont (theme::font (11.0f));
        g.drawFittedText ("Voice Key needs a denoiser", hint, juce::Justification::centredLeft, 2, 1.0f);
    }

private:
    bool needsDenoiser() const { return fx.voice->isOn() && ! strip.denoiserActive(); }

    void tick() override
    {
        vad.setMarker (fx.voice->isOn() ? fx.voiceThr->get() * 0.01f : -1.0f);
        if (needsDenoiser() != shownHint) { shownHint = ! shownHint; repaint (hint); }
    }

    ChannelFx& strip;
    GateFx& fx;
    Knob thr, range, attack, hold, release;
    Toggle sc;
    Knob scFreq;
    Toggle on, voice;
    Knob voiceThr;
    LiveBar state, vad;
    InfoButton info;
    juce::Rectangle<int> hint;
    bool shownHint = false;
};

//==============================================================================
class DenoiserPanel final : public AdvancedPanel
{
public:
    DenoiserPanel (UiContext& c, DenoiserFx& d)
        : fx (d),
          mode (c, *d.mode, theme::good), amount (c, *d.amount, "AMOUNT", theme::good),
          on (c, *d.on, "ON", theme::good),
          vad ([&d] { auto* x = d.live.load(); return x != nullptr && d.on->isOn() ? x->getVad() : 0.0f; }, theme::good, "VOICE")
    {
        vad.setBallistics (kVoiceRise, kVoiceFall);
        showValues ({ &amount });
        for (juce::Component* k : std::initializer_list<juce::Component*> { &mode, &amount, &on, &vad, &info })
            addAndMakeVisible (k);
        on.setTooltip ("Switch the denoiser on or off");
        info.setText ("Latency modes\nUltra Low / Low / Aligned apply RNNoise's band gains with a zero-latency filterbank: "
                      "less latency = the gains react a little later at word onsets. Native HQ = original RNNoise synthesis (30 ms).\n\n"
                      "RNNoise itself works at 48 kHz. At other sample rates it listens to a resampled copy: the first three modes "
                      "keep their latency, Native HQ takes a few ms more.\n\n"
                      "To mute between words, use the Gate with \"Voice Key\".");
        setSize (620, 2 * kPad + kModeCard + kGap + kCardHeight);
    }

    void resized() override
    {
        cards.clear();
        auto r = getLocalBounds().reduced (kPad);
        const auto top = r.removeFromTop (kModeCard);
        auto modeArea = card (top, "Latency mode");
        on.setBounds (captionSlot (top, 44));
        info.setBounds (captionSlot (top, 20, 52).withSizeKeepingCentre (InfoButton::kSize, InfoButton::kSize));
        mode.setBounds (modeArea.removeFromTop (30));
        latency = modeArea.withTrimmedTop (4);
        r.removeFromTop (kGap);

        const auto mix = r.removeFromLeft (160);
        amount.setBounds (card (mix, "Mix").withSizeKeepingCentre (84, kKnobs));
        r.removeFromLeft (kGap);
        auto live = card (r, "Voice detection");
        vad.setBounds (live.withSizeKeepingCentre (live.getWidth(), 14));
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        auto* d = fx.live.load();
        const int m = juce::roundToInt (fx.mode->get());
        const double ms = d != nullptr ? d->latencyMsForMode (m) : dsp::Denoiser::latencyForMode (m) / 48.0;
        g.setColour (theme::textDim);
        g.setFont (theme::font (11.5f));
        g.drawText ("Latency while on: " + juce::String (ms, ms == std::floor (ms) ? 0 : 1) + " ms", latency, juce::Justification::centredLeft);
    }

private:
    static constexpr int kModeCard = kCaption + 30 + 4 + 18 + 8;

    void tick() override
    {
        if (const auto v = fx.mode->getVersion(); v != modeVersion) { modeVersion = v; repaint (latency); }
    }

    DenoiserFx& fx;
    ChoiceSegments mode;
    Knob amount;
    Toggle on;
    LiveBar vad;
    InfoButton info;
    juce::Rectangle<int> latency;
    uint32_t modeVersion = 0;
};

//==============================================================================
/** Static compressor curve with the live gain reduction and a point where the signal is now (wish of the user
    11.11.): x = level entering the compressor, y = level leaving it (with the gain reduction it applies right
    now, so attack / release show as the point lagging below / above the curve). A short trail follows it. */
class CompCurve final : public juce::Component
{
public:
    explicit CompCurve (CompFx& c) : fx (c)
    {
        setInterceptsMouseClicks (false, false);
        fx.views.fetch_add (1);
    }
    ~CompCurve() override { fx.views.fetch_sub (1); }

    void update()
    {
        // Called at 30 Hz: the number follows smoothly and changes at most ~6 x per second, so it can be read.
        const float gr = fx.gr.load();
        smoothGr += (gr - smoothGr) * (gr > smoothGr ? 0.5f : 0.15f);
        uint64_t key = 0;
        for (auto* p : { fx.input, fx.thr, fx.ratio, fx.knee, fx.makeup, fx.autoGain })
            key += p->getVersion();
        ++ticks;
        bool dirty = key != shownKey;
        if (std::abs (smoothGr - shownGr) > 0.1f && ticks >= 5) dirty = true;

        // The live point: peaks rise at once, fall over ~0.3 s (like a meter), so it can be followed by eye.
        const bool on = fx.on->isOn() && gr >= 0.0f;
        const float inDb = juce::Decibels::gainToDecibels (fx.inPeak.load(), -100.0f);
        levelDb = inDb > levelDb ? inDb : juce::jmax (inDb, levelDb - 3.0f);
        const bool visible = on && levelDb > -60.0f;
        trail[(size_t) (trailAt++ % trail.size())] = visible ? juce::Point<float> (levelDb, gr) : juce::Point<float> (-200.0f, 0.0f);
        if (visible || pointShown) dirty = true;
        pointShown = visible;

        if (dirty)
        {
            if (std::abs (smoothGr - shownGr) > 0.1f && ticks >= 5) { shownGr = smoothGr; ticks = 0; }
            shownKey = key;
            repaint();
        }
    }

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        g.setColour (theme::bg);
        g.fillRoundedRectangle (r, 6.0f);
        auto map = [r] (float inDb, float outDb)
        {
            return juce::Point<float> (r.getX() + r.getWidth() * (inDb + 60.0f) / 60.0f,
                                       r.getBottom() - r.getHeight() * (juce::jlimit (-60.0f, 0.0f, outDb) + 60.0f) / 60.0f);
        };
        g.setColour (theme::outline);
        g.drawLine ({ map (-60, -60), map (0, 0) }, 1.0f);
        const auto s = fx.settings();
        juce::Path p;
        for (float in = -60.0f; in <= 0.0f; in += 0.5f)
        {
            const float x = in + s.inputDb;
            const auto pt = map (in, x + s.staticGainDb (x) + s.totalMakeupDb());
            if (in == -60.0f) p.startNewSubPath (pt); else p.lineTo (pt);
        }
        g.setColour (theme::fxComp);
        g.strokePath (p, juce::PathStrokeType (2.0f));
        const auto t = map (s.thresholdDb, s.thresholdDb);
        g.setColour (theme::textFaint);
        g.fillRect (t.x, r.getY(), 1.0f, r.getHeight());

        // Live point and its trail (oldest faintest). Output = input + input gain - live reduction + makeup.
        auto outOf = [&s] (juce::Point<float> v) { return v.x + s.inputDb - v.y + s.totalMakeupDb(); };
        const int count = (int) trail.size();
        for (int k = count - 1; k >= 0; --k)   // k = age in ticks
        {
            const auto v = trail[(size_t) ((trailAt - 1 - k + 4 * count) % count)];
            if (v.x < -60.0f) continue;
            const auto pt = map (juce::jmin (0.0f, v.x), outOf (v));
            const float fade = 1.0f - (float) k / (float) count;
            const float rad = k == 0 ? 4.5f : 1.5f + 2.0f * fade;
            if (k == 0)
            {
                g.setColour (theme::fxComp.withAlpha (0.25f));
                g.fillEllipse (pt.x - 9.0f, pt.y - 9.0f, 18.0f, 18.0f);
                g.setColour (juce::Colours::white);
            }
            else
                g.setColour (theme::fxComp.withAlpha (0.12f + 0.4f * fade));
            g.fillEllipse (pt.x - rad, pt.y - rad, 2.0f * rad, 2.0f * rad);
        }

        g.setColour (theme::text);
        g.setFont (theme::font (11.0f, true));
        g.drawText ("GR " + juce::String (juce::jmax (0.0f, shownGr), 1) + " dB", r.reduced (8.0f, 6.0f), juce::Justification::topLeft);
    }

private:
    CompFx& fx;
    float shownGr = -1.0f, smoothGr = 0.0f, levelDb = -100.0f;
    int ticks = 0;
    uint64_t shownKey = 0;
    std::array<juce::Point<float>, 8> trail { [] { std::array<juce::Point<float>, 8> a; a.fill ({ -200.0f, 0.0f }); return a; }() };
    int trailAt = 0;
    bool pointShown = false;
};

/** The compressor window's scrolling waveform (27.11., like the de-esser's): the signal after INPUT (grey), what the
    compressor takes away (in its colour, on top), the reduction hanging from the top and THRESHOLD (dashed, drag it).
    Vertical axis in dB (-60 dB at the centre line, 0 dBFS at the edges), so the coloured band is exactly the
    reduction in dB and starts where the signal crosses THRESHOLD. Reads CompScope, which the audio thread fills only
    while views > 0 (counted here too). */
class CompWave final : public juce::Component, public juce::SettableTooltipClient, public ShownTimer
{
public:
    explicit CompWave (CompFx& f) : fx (f)
    {
        fx.views.fetch_add (1);
        startTimerHz (30);
        setMouseCursor (juce::MouseCursor::UpDownResizeCursor);
        setTooltip ("Grey: the signal (after INPUT). Coloured: what the compressor takes away (before MAKEUP). "
                    "Dashed: THRESHOLD (drag it, double-click = default). Top: the reduction");
    }
    ~CompWave() override { fx.views.fetch_sub (1); }

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        const float corner = theme::deep() ? 3.0f : 6.0f;
        g.setColour (theme::bg.withAlpha (theme::light() ? 0.35f : 0.55f));
        g.fillRoundedRectangle (r, corner);
        plot = r.reduced (8.0f, 6.0f);
        const float mid = plot.getCentreY(), half = plot.getHeight() * 0.5f;
        auto h = [half] (float a) { return half * juce::jlimit (0.0f, 1.0f, (gainToDb (a) + kSpanDb) / kSpanDb); };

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
        const auto col = on ? theme::fxComp : theme::textFaint;
        auto xOf = [&] (int i) { return plot.getRight() - (float) (count - i) * dx; };   // newest at the right
        auto at = [&] (int i, dsp::CompScope::Field f) { return sc.get (written - (uint32_t) count + (uint32_t) i, f); };
        if (count > 1)
        {
            auto shape = [&] (dsp::CompScope::Field f)
            {
                juce::Path p;
                p.startNewSubPath (xOf (0), mid - h (at (0, f)));
                for (int i = 1; i < count; ++i) p.lineTo (xOf (i), mid - h (at (i, f)));
                for (int i = count - 1; i >= 0; --i) p.lineTo (xOf (i), mid + h (at (i, f)));
                p.closeSubPath();
                return p;
            };
            // What remains in grey, what is taken away as a coloured band from there to the input (both halves).
            auto band = [&] (float side)
            {
                juce::Path p;
                p.startNewSubPath (xOf (0), mid - side * h (at (0, dsp::CompScope::in)));
                for (int i = 1; i < count; ++i) p.lineTo (xOf (i), mid - side * h (at (i, dsp::CompScope::in)));
                for (int i = count - 1; i >= 0; --i) p.lineTo (xOf (i), mid - side * h (at (i, dsp::CompScope::out)));
                p.closeSubPath();
                return p;
            };
            g.setColour (theme::text.withAlpha (theme::light() ? 0.22f : 0.18f));
            g.fillPath (shape (dsp::CompScope::out));
            g.setColour (col.withAlpha (0.85f));
            g.fillPath (band (1.0f));
            g.fillPath (band (-1.0f));

            // Reduction, hanging from the top (0 .. 24 dB over a third of the height).
            constexpr float grMax = 24.0f;
            juce::Path gr;
            gr.startNewSubPath (xOf (0), plot.getY());
            for (int i = 0; i < count; ++i)
                gr.lineTo (xOf (i), plot.getY() + plot.getHeight() * 0.33f * juce::jmin (1.0f, at (i, dsp::CompScope::gr) / grMax));
            gr.lineTo (xOf (count - 1), plot.getY());
            gr.closeSubPath();
            g.setColour (col.withAlpha (0.35f));
            g.fillPath (gr);
        }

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
        const float now = fx.gr.load();
        g.setColour (now > 0.05f ? col : theme::textDim);
        g.drawText (now > 0.05f ? "GR -" + juce::String (now, 1) + " dB" : juce::String ("GR 0 dB"), juce::Rectangle<float> (plot.getRight() - 84.0f, plot.getY() + 2.0f, 80.0f, 13.0f),
                    juce::Justification::centredRight);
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
        const auto v = fx.thr->getVersion() * 31u + fx.on->getVersion() * 13u;
        if (w != shownCols || v != shownVersion) { shownCols = w; shownVersion = v; repaint(); }
    }

    CompFx& fx;
    juce::Rectangle<float> plot { 0, 0, 1, 1 };
    uint32_t shownCols = 0, shownVersion = 0;
    bool hover = false, dragging = false;
};

class CompPanel final : public AdvancedPanel
{
public:
    CompPanel (UiContext& c, CompFx& s)
        : input (c, *s.input, "INPUT", theme::fxComp), thr (c, *s.thr, "THRESHOLD", theme::fxComp),
          ratio (c, *s.ratio, "RATIO", theme::fxComp), knee (c, *s.knee, "KNEE", theme::fxComp),
          attack (c, *s.attack, "ATTACK", theme::fxComp), release (c, *s.release, "RELEASE", theme::fxComp),
          makeup (c, *s.makeup, "MAKEUP", theme::fxComp), autoMakeup (c, *s.autoGain, "AUTO GAIN", theme::fxComp),
          on (c, *s.on, "ON", theme::fxComp), curve (s),
          gr ([&s] { return s.gr.load() / 24.0f; }, theme::fxComp, "GR"),
          fx (s), character (c, *s.character, theme::fxComp, { "CLEAN", "OPTO" }),
          valve (c, *s.valve, theme::fxComp, { "OFF", "WARM", "FOCUS", "BODY", "EDGE" }),
          color (c, *s.color, "COLOR", theme::fxComp), mix (c, *s.mix, "MIX", theme::fxComp),
          scOn (c, *s.scOn, "HP", theme::fxComp), scFreq (c, *s.scFreq, "FREQ", theme::fxComp), wave (s)
    {
        showValues ({ &input, &thr, &ratio, &knee, &attack, &release, &makeup, &mix, &color, &scFreq });
        for (juce::Component* k : std::initializer_list<juce::Component*> { &input, &thr, &ratio, &knee, &attack, &release, &makeup, &autoMakeup, &on, &curve, &gr,
                                                                            &character, &valve, &color, &mix, &scOn, &scFreq, &wave, &valveInfo })
            addAndMakeVisible (k);
        valveInfo.setFont (theme::font (11.0f));
        valveInfo.setJustificationType (juce::Justification::centredLeft);
        valveInfo.setInterceptsMouseClicks (false, false);
        on.setTooltip ("Switch the compressor on or off");
        autoMakeup.setTooltip ("Makes up for the reduction at 0 dBFS automatically");
        character.setTooltip ("CLEAN: exact attack and release. OPTO: like an optical compressor (Tube-Tech CL 1B, LA-2A): the first half "
                              "of the reduction comes back with RELEASE, the rest slowly, and longer compression recovers more slowly");
        valve.setTooltip ("Tube colour after the compressor: adds harmonics and a little tone, not distortion (the level stays the same).\n"
                          "WARM: even harmonics from lows and mids, slightly softer highs.\n"
                          "FOCUS: harmonics from the upper mids, a little presence: brings a voice forward.\n"
                          "BODY: the low end saturates and gets fuller.\n"
                          "EDGE: odd harmonics from the mids: bite and density.\n"
                          "Zero latency, little CPU");
        color.setTooltip ("How much valve colour: 0 % = clean, 100 % = as designed, 200 % = twice as much. "
                          "Only the amount changes, not the character (it is not a drive)");
        mix.setTooltip ("Parallel compression: blends the uncompressed signal back in (100 % = only compressed)");
        scOn.setTooltip ("High pass in the detector only: bass no longer pumps the compressor, the sound keeps its low end");
        setSize (660, 2 * kPad + kWaveHeight + 3 * kCardHeight + 3 * kGap);
    }

    void resized() override
    {
        cards.clear();
        auto r = getLocalBounds().reduced (kPad);
        wave.setBounds (card (r.removeFromTop (kWaveHeight), "Waveform").reduced (0, 2));
        r.removeFromTop (kGap);
        {
            auto c = card (r.removeFromRight (210), "Curve");
            gr.setBounds (c.removeFromBottom (12));
            c.removeFromBottom (6);
            curve.setBounds (c);
        }
        r.removeFromRight (kGap);

        const auto top = r.removeFromTop (kCardHeight);
        rowLayout (card (top, "Compressor"), { &input, &thr, &ratio, &knee });
        on.setBounds (captionSlot (top, 44));
        character.setBounds (captionSlot (top, 104, 52));
        r.removeFromTop (kGap);

        const auto middle = r.removeFromTop (kCardHeight);
        rowLayout (card (middle, "Timing and output"), { &attack, &release, &makeup, &mix });
        autoMakeup.setBounds (captionSlot (middle, 84));
        r.removeFromTop (kGap);

        auto bottom = r.removeFromTop (kCardHeight);
        const auto side = bottom.removeFromRight (120);
        bottom.removeFromRight (kGap);
        {
            auto v = card (bottom, "Valve");
            valve.setBounds (v.removeFromTop (24));
            v.removeFromTop (2);
            color.setBounds (v.removeFromRight (84));
            v.removeFromRight (8);
            valveInfo.setBounds (v.reduced (0, 4));
        }
        scFreq.setBounds (card (side, "Sidechain").withSizeKeepingCentre (84, kKnobs));
        scOn.setBounds (captionSlot (side, 36));
    }

private:
    void tick() override
    {
        curve.update();
        if (const int v = juce::roundToInt (fx.valve->get()); v != shownValve)
        {
            shownValve = v;
            static const char* const what[] = {
                "No colour: the compressor stays clean",
                "Even harmonics from lows and mids, slightly softer highs",
                "Harmonics from the upper mids, a little presence: brings a voice forward",
                "The low end saturates and gets fuller",
                "Odd harmonics from the mids: bite and density",
            };
            valveInfo.setText (what[juce::jlimit (0, dsp::CompSettings::numValves - 1, v)], juce::dontSendNotification);
            valveInfo.setColour (juce::Label::textColourId, v > 0 ? theme::textDim : theme::textFaint);
        }
        color.setAlpha (fx.valve->get() >= 0.5f ? 1.0f : 0.4f);   // only acts with a colour chosen
        // The sidechain frequency only acts when its switch is on: shown faint otherwise.
        scFreq.setAlpha (fx.scOn->isOn() ? 1.0f : 0.4f);
    }

    Knob input, thr, ratio, knee, attack, release, makeup;
    Toggle autoMakeup, on;
    CompCurve curve;
    LiveBar gr;
    CompFx& fx;
    ChoiceSegments character, valve;
    Knob color, mix;
    Toggle scOn;
    Knob scFreq;
    CompWave wave;
    juce::Label valveInfo;
    int shownValve = -1;
    static constexpr int kWaveHeight = 190;
};

//==============================================================================
/** Correction stage of a hardware output (room + speakers): ON, the profile's curve, name and size.
    The expand button (or a click on the curve) opens the Correction window with everything else. */
class CorrectionSection final : public juce::Component, public juce::SettableTooltipClient, public ShownTimer
{
public:
    CorrectionSection (UiContext& c, int channel, int instance, const juce::String& title, juce::Colour col)
        : ctx (c), index (channel), k (instance), corr (*c.engine.correctionFor (channel, instance)), colour (col),
          section (title, theme::fxCorrection), onToggle (c, *corr.on, "ON", theme::fxCorrection)
    {
        addAndMakeVisible (section);
        section.addAndMakeVisible (onToggle);
        section.addAndMakeVisible (expand);
        section.headerExtra = 32;
        expand.setTooltip ("Open the correction in a large window (measure, import, level, bands)");
        expand.onClick = [this] { open(); };
        onToggle.setTooltip ("Speaker correction on or off (zero latency, before the EQ)");
        section.setInterceptsMouseClicks (false, true);
        setTooltip ("Speaker Correction: corrects the speakers in your room. Click to open it: calibrate the speakers step by step "
                    "or import an Equalizer APO file.");
        startTimerHz (5);
    }

    Section& getSection() noexcept { return section; }

    void resized() override
    {
        section.setBounds (getLocalBounds());
        onToggle.setBounds (section.headerSlot());
        expand.setBounds (section.headerSlot().withRight (section.beforeSwitch()).withLeft (section.beforeSwitch() - 26));
    }

    void mouseDown (const juce::MouseEvent& e) override { if (e.mods.isPopupMenu() && section.onMenu) section.onMenu(); }
    void mouseUp (const juce::MouseEvent& e) override
    {
        if (e.mouseWasClicked() && ! e.mods.isPopupMenu() && section.content().contains (e.getPosition())) open();
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        auto r = section.content();
        const auto& p = corr.getProfile();
        auto text = r.removeFromBottom (30);
        g.setFont (theme::font (11.5f, true));
        g.setColour (p.isEmpty() ? theme::textFaint : theme::text);
        g.drawText (p.isEmpty() ? juce::String ("No profile") : p.name, text.removeFromTop (15), juce::Justification::centredLeft, true);
        g.setFont (theme::font (10.5f));
        g.setColour (theme::textDim);
        g.drawText (p.isEmpty() ? juce::String (measurable() ? "Click to measure or import" : "Click to use a saved correction") : p.describe(),
                    text, juce::Justification::centredLeft, true);

        auto plot = r.reduced (0, 2).toFloat();
        g.setColour (theme::bg.withAlpha (0.6f));
        g.fillRoundedRectangle (plot, 5.0f);
        if (p.isEmpty()) return;
        double range = 12.0;
        const int channels = p.separate ? 2 : 1;   // left / right corrected separately: both curves
        std::vector<double> db[2];
        for (int ch = 0; ch < channels; ++ch)
            for (int i = 0; i <= 120; ++i)
            {
                db[ch].push_back (p.magnitudeDb (20.0 * std::pow (1000.0, i / 120.0), 48000.0, ch));
                range = juce::jmax (range, std::abs (db[ch].back()) * 1.1);
            }
        range = juce::jmin (range, 30.0);
        auto fy = [&] (double v) { return plot.getCentreY() - (float) (juce::jlimit (-range, range, v) / range) * plot.getHeight() * 0.45f; };
        g.setColour (theme::outline);
        g.drawHorizontalLine (juce::roundToInt (plot.getCentreY()), plot.getX() + 4.0f, plot.getRight() - 4.0f);
        for (int ch = 0; ch < channels; ++ch)
        {
            juce::Path path;
            for (int i = 0; i <= 120; ++i)
            {
                const float x = plot.getX() + 4.0f + (plot.getWidth() - 8.0f) * (float) i / 120.0f;
                if (i == 0) path.startNewSubPath (x, fy (db[ch][0]));
                else        path.lineTo (x, fy (db[ch][(size_t) i]));
            }
            g.setColour ((ch == 1 ? theme::accentVirt : colour).withAlpha (corr.on->isOn() ? 1.0f : 0.35f));
            g.strokePath (path, juce::PathStrokeType (1.6f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }
        g.setColour (theme::textFaint);
        g.setFont (theme::font (9.5f));
        g.drawText ("+-" + juce::String (juce::roundToInt (range)) + " dB", plot.reduced (5.0f, 2.0f), juce::Justification::topRight);
    }

private:
    void open()
    {
        if (measurable()) { if (ctx.openCorrectionWindow) ctx.openCorrectionWindow (index); return; }
        // Not a hardware output (or a further correction of one): no measuring here, but any saved correction (pool) can be used.
        juce::PopupMenu m;
        m.addSectionHeader ("Saved corrections");
        const auto entries = pool::list();
        for (auto& en : entries)
            m.addItem (en.profile.name + "   (" + en.profile.describe() + ")", true, en.id == corr.getProfile().poolId, [this, p = en.profile]
            {
                ctx.engine.setCorrection (index, p, k);
                corr.on->set (1.0f);
            });
        if (entries.empty()) m.addItem ("(none yet: calibrate a hardware output first)", false, false, nullptr);
        m.addSeparator();
        m.addItem ("No correction", ! corr.getProfile().isEmpty(), false, [this] { ctx.engine.setCorrection (index, {}, k); });
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (this));
    }

    void timerCallback() override
    {
        const auto v = corr.getVersion() * 2u + (corr.on->isOn() ? 1u : 0u);
        if (v != shown) { shown = v; repaint(); }
    }

    /** The first correction of a hardware output is the measured one (Correction window); others use saved ones. */
    bool measurable() const { return k == 0 && Engine::isHwOutput (index); }

    UiContext& ctx;
    int index, k;
    Correction& corr;
    juce::Colour colour;
    Section section;
    Toggle onToggle;
    ExpandButton expand;
    uint32_t shown = ~0u;
};

//==============================================================================
/** Headphone Correction block: which headphones, what they should sound like (menus), the correction curve and
    AMOUNT. The expand button (or a click on the curve) opens the window with searchable lists and the full graph. */
class HeadphoneSection final : public juce::Component, public ShownTimer
{
public:
    HeadphoneSection (UiContext& c, int channel, int instance, const juce::String& title)
        : ctx (c), index (channel), k (instance), h (c.engine.fxOf (channel).headphones[(size_t) instance]), section (title, theme::fxHeadphone),
          onToggle (c, *h.on, "ON", theme::fxHeadphone), amount (c, *h.amount, "AMOUNT", theme::fxHeadphone),
          gain (c, *h.gain, "GAIN", theme::fxHeadphone), autoGain (c, *h.autoGain, "AUTO", theme::fxHeadphone)
    {
        addAndMakeVisible (section);
        for (juce::Component* x : std::initializer_list<juce::Component*> { &onToggle, &fromChip, &toChip, &amount, &gain, &autoGain })
            section.addAndMakeVisible (x);
        section.enableGear ([this] { open(); });
        onToggle.setTooltip ("Headphone correction on or off (zero latency)");
        fromChip.setTooltip ("Your headphones (click to choose; missing ones can be added from a measurement file)");
        toChip.setTooltip ("What they should sound like: neutral (Harman target), another sound or other headphones");
        amount.setTooltip ("How much of the correction is applied");
        gain.setTooltip ("Output level: the correction turns everything down so its boosts cannot clip, this brings it back up");
        autoGain.setTooltip ("Auto makeup: gives back the loudness the correction takes away (loud peaks can then clip)");
        fromChip.onClick = [this] { hpui::showMenu (ctx, index, k, false, &fromChip, [this] { refresh(); }); };
        toChip.onClick = [this] { hpui::showMenu (ctx, index, k, true, &toChip, [this] { refresh(); }); };
        section.setInterceptsMouseClicks (false, true);
        refresh();
        startTimerHz (5);
    }

    Section& getSection() noexcept { return section; }

    void resized() override
    {
        section.setBounds (getLocalBounds());
        onToggle.setBounds (section.headerSlot());
        auto r = section.content();
        fromChip.setBounds (r.removeFromTop (22));
        r.removeFromTop (4);
        toChip.setBounds (r.removeFromTop (22));
        r.removeFromTop (6);
        auto knobs = r.removeFromRight (116);
        autoGain.setBounds (knobs.removeFromBottom (20).removeFromRight (58).reduced (4, 0));
        knobs.removeFromBottom (2);
        const int kh = juce::jmin (knobs.getHeight(), 66);
        gain.setBounds (knobs.removeFromRight (58).withSizeKeepingCentre (58, kh));
        amount.setBounds (knobs.withSizeKeepingCentre (58, kh));
        r.removeFromRight (4);
        plot = r;
    }

    void mouseDown (const juce::MouseEvent& e) override { if (e.mods.isPopupMenu() && section.onMenu) section.onMenu(); }
    void mouseUp (const juce::MouseEvent& e) override
    {
        if (e.mouseWasClicked() && ! e.mods.isPopupMenu() && plot.contains (e.getPosition())) open();
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        if (plot.getHeight() < 16) return;
        hpui::drawCurves (g, plot.toFloat(), ctx.engine, index, k, true);
        if (h.from.isEmpty())
        {
            g.setColour (theme::textDim);
            g.setFont (theme::font (10.5f));
            g.drawFittedText ("No headphones", plot.reduced (6), juce::Justification::centred, 1);
        }
    }

private:
    void open() { ctx.openPanel (hpui::makePanel (ctx, index, k), section.title + "  -  " + nameOf (ctx.engine, ctx.engine.fxOf (index))); }

    void refresh()
    {
        const auto from = hpui::nameOf (h.from, false);
        fromChip.text = from.isEmpty() ? juce::String ("Choose headphones") : from;
        fromChip.colour = from.isEmpty() ? theme::textDim : theme::text;
        toChip.text = "Like: " + hpui::nameOf (h.to, true);
        fromChip.repaint();
        toChip.repaint();
        repaint();
    }

    void timerCallback() override
    {
        const auto v = h.version * 512u + (uint32_t) juce::roundToInt (h.amount->get()) * 2u + (h.on->isOn() ? 1u : 0u);
        if (v != shown) { shown = v; refresh(); }
    }

    UiContext& ctx;
    int index, k;
    HeadphoneFx& h;
    Section section;
    Toggle onToggle;
    Knob amount, gain;
    Toggle autoGain;
    Chip fromChip, toChip;
    juce::Rectangle<int> plot;
    uint32_t shown = ~0u;
};

//==============================================================================
/** Small built-in effects of the chain: a section with the main controls, the rest in the "..." panel. */
class GateUnit final : public juce::Component
{
public:
    GateUnit (UiContext& c, ChannelFx& s, int k, const juce::String& title)
        : ctx (c), strip (s), fx (s.gates[(size_t) k]), section (title, theme::fxGate),
          on (c, *fx.on, "ON", theme::fxGate), thr (c, *fx.thr, "THRESH", theme::fxGate),
          state ([this] { return fx.on->isOn() ? juce::jmap (gainToDb (fx.dsp.shownGain.load()), -80.0f, 0.0f, 0.0f, 1.0f) : 0.0f; }, theme::fxGate, "OPEN")
    {
        addAndMakeVisible (section);
        for (juce::Component* k2 : std::initializer_list<juce::Component*> { &on, &thr, &state }) section.addAndMakeVisible (k2);
        section.enableGear ([this, title] { ctx.openPanel (std::make_unique<GatePanel> (ctx, strip, fx), title + "  -  " + nameOf (ctx.engine, strip)); });
    }
    void resized() override
    {
        section.setBounds (getLocalBounds());
        on.setBounds (section.headerSlot());
        auto gc = section.content();
        state.setBounds (gc.removeFromRight (26));
        thr.setBounds (gc.withSizeKeepingCentre (gc.getWidth(), 70));
    }

    UiContext& ctx;
    ChannelFx& strip;
    GateFx& fx;
    Section section;
    Toggle on;
    Knob thr;
    LiveBar state;
};

class DenoiserUnit final : public juce::Component
{
public:
    DenoiserUnit (UiContext& c, ChannelFx& s, int k, const juce::String& title)
        : ctx (c), strip (s), fx (s.denoisers[(size_t) k]), section (title, theme::good),
          on (c, *fx.on, "ON", theme::good), amount (c, *fx.amount, "AMOUNT", theme::good)
    {
        addAndMakeVisible (section);
        section.addAndMakeVisible (on);
        section.addAndMakeVisible (amount);
        section.enableGear ([this, title] { ctx.openPanel (std::make_unique<DenoiserPanel> (ctx, fx), title + " (RNNoise)  -  " + nameOf (ctx.engine, strip)); });
    }
    void resized() override
    {
        section.setBounds (getLocalBounds());
        on.setBounds (section.headerSlot());
        auto dc = section.content();
        modeArea = dc.removeFromBottom (16);
        amount.setBounds (dc.withSizeKeepingCentre (dc.getWidth(), 70));
    }
    void paintOverChildren (juce::Graphics& g) override
    {
        g.setColour (theme::textFaint);
        g.setFont (theme::font (10.0f));
        g.drawText (fx.mode->toText(), modeArea, juce::Justification::centred);
    }
    void tick() { if (const auto v = fx.mode->getVersion(); v != modeVersion) { modeVersion = v; repaint (modeArea); } }

    UiContext& ctx;
    ChannelFx& strip;
    DenoiserFx& fx;
    Section section;
    Toggle on;
    Knob amount;
    juce::Rectangle<int> modeArea;
    uint32_t modeVersion = 0;
};

class CompUnit final : public juce::Component
{
public:
    /** channelName: the input's or output's name (it can be renamed), for the settings window's title. */
    CompUnit (UiContext& c, CompFx& f, std::function<juce::String()> channelName, const juce::String& title)
        : ctx (c), fx (f), section (title, theme::fxComp),
          on (c, *fx.on, "ON", theme::fxComp), thr (c, *fx.thr, "THRESH", theme::fxComp),
          ratio (c, *fx.ratio, "RATIO", theme::fxComp),
          gr ([this] { return fx.gr.load() / 24.0f; }, theme::fxComp, "GR")
    {
        addAndMakeVisible (section);
        for (juce::Component* k2 : std::initializer_list<juce::Component*> { &on, &thr, &ratio, &gr }) section.addAndMakeVisible (k2);
        section.enableGear ([this, title, channelName] { ctx.openPanel (std::make_unique<CompPanel> (ctx, fx), title + "  -  " + channelName()); });
    }
    void resized() override
    {
        section.setBounds (getLocalBounds());
        on.setBounds (section.headerSlot());
        auto cc = section.content();
        gr.setBounds (cc.removeFromBottom (12));
        rowLayout (cc.withSizeKeepingCentre (cc.getWidth(), 70), { &thr, &ratio });
    }

    UiContext& ctx;
    CompFx& fx;
    Section section;
    Toggle on;
    Knob thr, ratio;
    LiveBar gr;
};

class LimiterUnit final : public juce::Component
{
public:
    LimiterUnit (UiContext& c, LimiterFx& l, const juce::String& title)
        : section (title, theme::fxLimiter), on (c, *l.on, "ON", theme::fxLimiter), ceiling (c, *l.ceiling, "CEILING", theme::fxLimiter)
    {
        addAndMakeVisible (section);
        section.addAndMakeVisible (on);
        section.addAndMakeVisible (ceiling);
    }
    void resized() override
    {
        section.setBounds (getLocalBounds());
        on.setBounds (section.headerSlot());
        ceiling.setBounds (section.content().withSizeKeepingCentre (76, 70));
    }

    Section section;
    Toggle on;
    Knob ceiling;
};

constexpr const char* kPhaseTip = "Phase: flips the polarity of the channel (both sides together)";

/** All Utility settings (like Ableton's Utility). The on switch (top right) is for the whole effect. */
class UtilityPanel final : public AdvancedPanel
{
public:
    UtilityPanel (UiContext& c, UtilityFx& u)
        : phase (c, *u.phase, {}, theme::fxUtility, Toggle::Icon::phase),
          channel (c, *u.channel, theme::fxUtility),
          width (c, *u.width, "WIDTH", theme::fxUtility), mono (c, *u.mono, "MONO", theme::fxUtility),
          bassFreq (c, *u.bassFreq, "FREQUENCY", theme::fxUtility), bass (c, *u.bass, "ON", theme::fxUtility),
          balance (c, *u.balance, "BALANCE", theme::fxUtility), gain (c, *u.gain, "GAIN", theme::fxUtility),
          dc (c, *u.dc, "DC", theme::fxUtility), on (c, *u.on, "ON", theme::fxUtility)
    {
        showValues ({ &width, &bassFreq, &balance, &gain });
        for (juce::Component* k : std::initializer_list<juce::Component*> { &phase, &channel, &width, &mono, &bassFreq, &bass,
                                                                           &balance, &gain, &dc, &on, &info })
            addAndMakeVisible (k);
        phase.setTooltip (kPhaseTip);
        channel.setTooltip ("Left / Right: only that channel, on both sides. Swap: left and right change places");
        mono.setTooltip ("Both channels summed to mono (width 0 %)");
        bass.setTooltip ("Bass Mono: everything below the frequency is mono, the highs keep their width");
        dc.setTooltip ("Removes DC offset (a high pass at 5 Hz)");
        on.setTooltip ("Switch the whole Utility on or off");
        info.setText ("Utility\nPhase, channel, width and level of the channel, like Ableton's Utility. No latency, "
                      "and every change is smoothed (no clicks).\n\n"
                      "Width works on mid (what both sides share) and side (the difference): 0 % = mono, 100 % = unchanged, "
                      "up to 400 % = wider. Bass Mono keeps the low end in the middle (e.g. for vinyl or club playback).");
        setSize (700, 2 * kPad + 2 * kCardHeight + kGap);
    }

    void resized() override
    {
        cards.clear();
        auto r = getLocalBounds().reduced (kPad);
        auto top = r.removeFromTop (kCardHeight);
        const auto pc = top.removeFromLeft (390);
        {
            auto a = card (pc, "Phase and channel").withSizeKeepingCentre (pc.getWidth() - 20, 30);
            phase.setBounds (a.removeFromLeft (56));
            a.removeFromLeft (10);
            channel.setBounds (a);
        }
        top.removeFromLeft (kGap);
        width.setBounds (card (top, "Width").withSizeKeepingCentre (84, kKnobs));
        // Top right corner: the switch of the whole effect, the info left of it.
        on.setBounds (captionSlot (top, 44));
        info.setBounds (captionSlot (top, 20, 52).withSizeKeepingCentre (InfoButton::kSize, InfoButton::kSize));
        mono.setBounds (captionSlot (top, 52, 80));
        r.removeFromTop (kGap);

        const auto bm = r.removeFromLeft (200);
        bassFreq.setBounds (card (bm, "Bass Mono").withSizeKeepingCentre (84, kKnobs));
        bass.setBounds (captionSlot (bm, 44));
        r.removeFromLeft (kGap);
        const auto out = r;
        rowLayout (card (out, "Output").withSizeKeepingCentre (200, kKnobs), { &balance, &gain });
        dc.setBounds (captionSlot (out, 44));
    }

private:
    Toggle phase;
    ChoiceSegments channel;
    Knob width;
    Toggle mono;
    Knob bassFreq;
    Toggle bass;
    Knob balance, gain;
    Toggle dc, on;
    InfoButton info;
};

/** Utility block: phase, mono, channel mode, width and gain; everything else in its window. */
class UtilityUnit final : public juce::Component
{
public:
    UtilityUnit (UiContext& c, UtilityFx& u, std::function<juce::String()> channelName, const juce::String& title)
        : ctx (c), fx (u), section (title, theme::fxUtility), on (c, *u.on, "ON", theme::fxUtility),
          phase (c, *u.phase, {}, theme::fxUtility, Toggle::Icon::phase), mono (c, *u.mono, "MONO", theme::fxUtility),
          channel (c, *u.channel, theme::fxUtility, { "L", "ST", "R", "SWAP" }),
          width (c, *u.width, "WIDTH", theme::fxUtility), gain (c, *u.gain, "GAIN", theme::fxUtility)
    {
        addAndMakeVisible (section);
        for (juce::Component* k : std::initializer_list<juce::Component*> { &on, &phase, &mono, &channel, &width, &gain })
            section.addAndMakeVisible (k);
        phase.setTooltip (kPhaseTip);
        mono.setTooltip ("Sum to mono");
        channel.setTooltip ("Left only / stereo / right only / left and right swapped (L and R: that channel on both sides)");
        section.enableGear ([this, title, channelName] { ctx.openPanel (std::make_unique<UtilityPanel> (ctx, fx), title + "  -  " + channelName()); });
    }
    Section& getSection() noexcept { return section; }

    void resized() override
    {
        section.setBounds (getLocalBounds());
        on.setBounds (section.headerSlot());
        auto cc = section.content();
        auto row = cc.removeFromTop (20);
        phase.setBounds (row.removeFromLeft (row.getWidth() / 2 - 2));
        row.removeFromLeft (4);
        mono.setBounds (row);
        cc.removeFromTop (5);
        channel.setBounds (cc.removeFromTop (20));
        cc.removeFromTop (2);
        rowLayout (cc.withSizeKeepingCentre (cc.getWidth(), juce::jmin (cc.getHeight(), 70)), { &width, &gain });
    }

private:
    UiContext& ctx;
    UtilityFx& fx;
    Section section;
    Toggle on, phase, mono;
    ChoiceSegments channel;
    Knob width, gain;
};

//==============================================================================
/** Small text button inside a block (e.g. Studio Voice: split into effects). */
class BlockButton final : public juce::Component, public juce::SettableTooltipClient
{
public:
    BlockButton (juce::String t, juce::Colour c) : text (std::move (t)), colour (c) { setMouseCursor (juce::MouseCursor::PointingHandCursor); }
    std::function<void()> onClick, onMenu;
    void setText (const juce::String& t) { if (t != text) { text = t; repaint(); } }
    /** >= 0: a bar in the colour fills the button that far (progress); lit: tinted like a switched-on toggle. */
    void setProgress (float p) { if (std::abs (p - progress) > 0.004f) { progress = p; repaint(); } }
    void setLit (bool l) { if (l != lit) { lit = l; repaint(); } }
    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat().reduced (0.5f);
        g.setColour (hover ? colour.withAlpha (0.22f) : lit ? colour.withAlpha (0.14f) : theme::raised);
        g.fillRoundedRectangle (r, 5.0f);
        if (progress >= 0.0f)
        {
            g.setColour (colour.withAlpha (0.35f));
            g.fillRoundedRectangle (r.withWidth (r.getWidth() * juce::jlimit (0.0f, 1.0f, progress)), 5.0f);
        }
        g.setColour (hover || lit || progress >= 0.0f ? colour : theme::outline);
        g.drawRoundedRectangle (r, 5.0f, 1.0f);
        g.setColour (hover || progress >= 0.0f ? theme::text : lit ? colour : theme::textDim);
        g.setFont (theme::font (10.0f, true));
        g.drawFittedText (text, getLocalBounds().reduced (4, 0), juce::Justification::centred, 1, 0.8f);
    }
    void mouseUp (const juce::MouseEvent& e) override
    {
        if (! e.mouseWasClicked()) return;
        if (e.mods.isPopupMenu()) { if (onMenu) onMenu(); return; }
        if (onClick) onClick();
    }
    void mouseEnter (const juce::MouseEvent&) override { hover = true; repaint(); }
    void mouseExit (const juce::MouseEvent&) override  { hover = false; repaint(); }

private:
    juce::String text;
    juce::Colour colour;
    float progress = -1.0f;
    bool hover = false, lit = false;
};

/** Microphone symbol button in a block's header (Studio Voice: learn the mic again). */
class MicButton final : public juce::Component, public juce::SettableTooltipClient
{
public:
    std::function<void()> onClick, onMenu;
    bool lit = false;
    MicButton() { setMouseCursor (juce::MouseCursor::PointingHandCursor); }
    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat().reduced (1.0f);
        if (hover || lit) { g.setColour (lit ? theme::fxVoice.withAlpha (0.25f) : theme::raised); g.fillRoundedRectangle (r, 4.0f); }
        const auto c = r.getCentre();
        const auto col = lit ? theme::fxVoice : hover ? theme::text : theme::textDim;
        g.setColour (col);
        g.drawRoundedRectangle (juce::Rectangle<float> (6.0f, 10.0f).withCentre (c.translated (0.0f, -2.5f)), 3.0f, 1.5f);
        juce::Path arc;
        arc.addCentredArc (c.x, c.y - 1.5f, 5.5f, 5.0f, 0.0f, juce::MathConstants<float>::halfPi, juce::MathConstants<float>::halfPi * 3.0f, true);
        g.strokePath (arc, juce::PathStrokeType (1.4f));
        g.drawLine (c.x, c.y + 3.5f, c.x, c.y + 6.5f, 1.4f);
    }
    void mouseUp (const juce::MouseEvent& e) override
    {
        if (! e.mouseWasClicked()) return;
        if (e.mods.isPopupMenu()) { if (onMenu) onMenu(); return; }
        if (onClick) onClick();
    }
    void mouseEnter (const juce::MouseEvent&) override { hover = true; repaint(); }
    void mouseExit (const juce::MouseEvent&) override  { hover = false; repaint(); }
private:
    bool hover = false;
};

/** Over Studio Voice's controls until the mic was learned (30.11., wishes of the user: "Learn my mic is needed the first
    time, blur the options"; then "two buttons, noise floor and the voice itself, so it is obvious"): the controls
    blurred behind, two steps with a button each, what each measured. */
class LearnGate final : public juce::Component
{
public:
    LearnGate() : noiseButton ("1  NOISE FLOOR", theme::fxVoice), voiceButton ("2  VOICE", theme::fxVoice)
    {
        addAndMakeVisible (noiseButton);
        addAndMakeVisible (voiceButton);
    }
    BlockButton noiseButton, voiceButton;
    juce::Image backdrop;          // the blurred controls
    juce::String noiseText, voiceText;   // under each step: what to do / what it measured
    bool noiseDone = false, warnVoice = false;
    void paint (juce::Graphics& g) override
    {
        if (backdrop.isValid()) g.drawImage (backdrop, getLocalBounds().toFloat());
        g.setColour (theme::panel2.withAlpha (0.78f));
        g.fillRoundedRectangle (getLocalBounds().toFloat(), 6.0f);
        g.setColour (theme::text);
        g.setFont (theme::font (12.5f, true));
        g.drawFittedText ("Set it up for your mic", title, juce::Justification::centred, 1, 0.8f);
        g.setFont (theme::font (11.5f));
        g.setColour (noiseDone ? theme::fxVoice : theme::textDim);
        g.drawFittedText (noiseText, noiseInfo, juce::Justification::centredLeft, 3, 0.85f);
        g.setColour (warnVoice ? theme::warn : theme::textDim);
        g.drawFittedText (voiceText, voiceInfo, juce::Justification::centredLeft, 3, 0.85f);
    }
    void resized() override
    {
        auto r = getLocalBounds().reduced (10, 6);
        title = r.removeFromTop (20);
        r.removeFromTop (4);
        const int rowH = juce::jmax (30, (r.getHeight() - 6) / 2);
        auto row1 = r.removeFromTop (rowH);
        r.removeFromTop (6);
        auto row2 = r.removeFromTop (rowH);
        noiseButton.setBounds (row1.removeFromLeft (112).withSizeKeepingCentre (112, 24));
        voiceButton.setBounds (row2.removeFromLeft (112).withSizeKeepingCentre (112, 24));
        noiseInfo = row1.withTrimmedLeft (8);
        voiceInfo = row2.withTrimmedLeft (8);
    }
private:
    juce::Rectangle<int> title, noiseInfo, voiceInfo;
};

/** Studio Voice: a profile, one AMOUNT knob, what it does right now (leveling, compression). Heads the rack of its
    effects: EFFECTS shows them; shown, RESET TWEAKS takes the user's changes on them back and SPLIT keeps them without
    Studio Voice. Before anything runs it must have heard the mic once (LearnGate); the mic in the header learns again. */
class VoiceUnit final : public juce::Component, public ShownTimer
{
public:
    VoiceUnit (UiContext& c, int channel, int instance, const juce::String& title)
        : ctx (c), engine (c.engine), ch (channel), fx (c.engine.fxOf (channel).voices[(size_t) instance]), section (title, theme::fxVoice),
          on (c, *fx.on, "ON", theme::fxVoice), amount (c, *fx.amount, "AMOUNT", theme::fxVoice),
          profile (c, *fx.profile, theme::fxVoice, { "PODCAST", "RADIO", "STREAM", "SINGING" }),
          reset ("RESET TWEAKS", theme::fxVoice), split ("SPLIT", theme::fxVoice),
          showFx (c, *fx.showFx, "EFFECTS", theme::fxVoice)
    {
        addAndMakeVisible (section);
        for (juce::Component* x : std::initializer_list<juce::Component*> { &on, &amount, &profile, &reset, &split, &showFx, &mic })
            section.addAndMakeVisible (x);
        section.addChildComponent (gate);
        section.headerExtra = 30;
        showFx.setTooltip ("Show the effects Studio Voice runs (EQ, gate, compressor, saturation, limiter) as the blocks of its "
                           "rack: they move live with AMOUNT. What you change on them stays on top of what Studio Voice chooses "
                           "(double-click a knob: back to Studio Voice's value). Click again to fold the rack (your changes stay)");
        reset.setTooltip ("Take back everything you changed on its effects: every knob goes where Studio Voice puts it for this AMOUNT");
        reset.onClick = [this] { engine.resetVoiceOffsets (ch); timerCallback(); };
        mic.setTooltip (kMicTip);
        mic.onClick = [this] { learnMenu(); };
        mic.onMenu = [this] { learnMenu(); };
        gate.noiseButton.setTooltip ("Say nothing for 3 seconds: the noise of your room and mic, the gate is set above it");
        gate.voiceButton.setTooltip ("Talk normally for about 10 seconds: how your mic and voice sound, every effect is set for them");
        gate.noiseButton.onClick = [this] { learn (true); };
        gate.voiceButton.onClick = [this] { learn (false); };
        amount.alwaysShowValue = true;
        amount.setTooltip (kAmountTip);
        juce::String tip = "The kind of sound:";
        for (int p = 0; p < dsp::StudioVoice::numProfiles; ++p)
            tip << "\n" << dsp::StudioVoice::profileNames()[p] << ": " << dsp::StudioVoice::profileHint (p);
        profile.setTooltip (tip);
        split.setTooltip ("Keep its effects as they are now, without Studio Voice (they stop following AMOUNT and the leveling is "
                          "frozen at its current value)");
        split.onClick = [&e = c.engine, ch = channel, k = instance, safe = juce::Component::SafePointer<VoiceUnit> (this)]
        {
            juce::MessageManager::callAsync ([&e, ch, k, safe]
            {
                const auto err = e.convertVoice (ch, k);
                if (err.isNotEmpty())
                    dialog::message (safe != nullptr ? safe->getTopLevelComponent() : nullptr, dialog::Kind::info, "Studio Voice not split", err);
            });
        };
        startTimerHz (12);
    }
    Section& getSection() noexcept { return section; }

    static constexpr int kBaseWidth = 270;

    void resized() override
    {
        section.setBounds (getLocalBounds());
        on.setBounds (section.headerSlot());
        mic.setBounds (section.headerSlot().withRight (section.beforeSwitch()).withLeft (section.beforeSwitch() - 26));
        auto cc = section.content();
        gateArea = cc;
        profile.setBounds (cc.removeFromTop (20));
        {
            // Folded: only EFFECTS. Shown: also take the tweaks back, split.
            auto row = cc.removeFromBottom (20);
            const bool shown = fx.showFx->isOn() && fx.learned->isOn();
            reset.setVisible (shown);
            split.setVisible (shown);
            if (shown)
            {
                const int w = (row.getWidth() - 8) / 3;
                showFx.setBounds (row.removeFromLeft (w - 10));
                row.removeFromLeft (4);
                split.setBounds (row.removeFromRight (w - 10));
                row.removeFromRight (4);
                reset.setBounds (row);
            }
            else showFx.setBounds (row);
        }
        cc.removeFromBottom (4);
        infoArea = cc.removeFromBottom (14);
        cc.removeFromTop (2);
        amount.setBounds (cc.withSizeKeepingCentre (90, juce::jmin (cc.getHeight(), 80)));
        gate.setBounds (gateArea);
        if (gate.isVisible()) blurBehindGate();
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        if (infoArea.isEmpty() || gate.isVisible()) return;
        auto r = infoArea + section.getPosition();
        if (fx.learnState == VoiceFx::Learn::listening)   // re-learning: a bar while it listens to speech
        {
            g.setColour (theme::raised);
            g.fillRoundedRectangle (r.toFloat().reduced (20.0f, 4.0f), 3.0f);
            g.setColour (theme::fxVoice);
            g.fillRoundedRectangle (r.toFloat().reduced (20.0f, 4.0f).withWidth ((r.getWidth() - 40.0f) * fx.learnProgress), 3.0f);
            return;
        }
        if (info.isEmpty()) return;
        g.setFont (theme::font (10.0f));
        g.setColour (theme::warn);
        g.drawFittedText (info, r, juce::Justification::centred, 1, 0.75f);
    }

private:
    bool busy() const { return fx.learnState == VoiceFx::Learn::quiet || fx.learnState == VoiceFx::Learn::listening; }

    /** Starts a step (noise floor or voice); clicking the running one stops it. */
    void learn (bool noise)
    {
        const bool runningThis = noise ? fx.learnState == VoiceFx::Learn::quiet : fx.learnState == VoiceFx::Learn::listening;
        if (busy()) engine.cancelVoiceLearn (ch);
        if (! runningThis)
        {
            if (noise) engine.startNoiseLearn (ch);
            else engine.startVoiceLearn (ch);
        }
        timerCallback();
    }

    void learnMenu()
    {
        juce::PopupMenu m;
        if (busy()) m.addItem ("Stop", [this] { engine.cancelVoiceLearn (ch); timerCallback(); });
        m.addItem ("1  Measure the noise floor again (3 s of silence)", ! busy(), false, [this] { learn (true); });
        m.addItem ("2  Learn the voice again (about 10 s of speech)", ! busy(), false, [this] { learn (false); });
        m.addSeparator();
        m.addItem ("Forget the learned mic", fx.learned->isOn() || fx.noisePeak->get() > -120.0f, false,
                   [this] { engine.forgetVoiceLearn (ch); timerCallback(); });
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&mic));
    }

    /** The controls under the gate, blurred (a snapshot: they do not move while nothing runs). */
    void blurBehindGate()
    {
        if (gateArea.isEmpty()) return;
        gate.setVisible (false);
        auto img = section.createComponentSnapshot (gateArea, true, 1.0f);
        gate.setVisible (true);
        juce::ImageConvolutionKernel k (13);
        k.createGaussianBlur (5.0f);
        k.applyToImage (img, img, img.getBounds());
        gate.backdrop = img;
        gate.repaint();
    }

    void timerCallback() override
    {
        // Not learned yet: the gate over everything (and its button shows the progress).
        const bool quiet = fx.learnState == VoiceFx::Learn::quiet;
        const bool listening = quiet || fx.learnState == VoiceFx::Learn::listening;
        const float progress = quiet ? fx.quietProgress : fx.learnProgress;
        const bool needGate = ! fx.learned->isOn();
        if (needGate != gate.isVisible())
        {
            gate.setVisible (needGate);
            resized();
        }
        if (needGate)
        {
            // Step 1: the noise floor; step 2 (lit once step 1 is done): the voice.
            const bool noiseDone = fx.noisePeak->get() > -120.0f;
            const bool talking = fx.learnState == VoiceFx::Learn::listening;
            auto pct = [] (float p) { return juce::String (juce::roundToInt (p * 100.0f)) + " %"; };
            gate.noiseButton.setText (quiet ? "QUIET ... " + pct (progress) : noiseDone ? "1  AGAIN" : "1  NOISE FLOOR");
            gate.noiseButton.setProgress (quiet ? progress : -1.0f);
            gate.noiseButton.setLit (! noiseDone && ! quiet);
            gate.voiceButton.setText (talking ? "TALK ... " + pct (progress) : "2  VOICE");
            gate.voiceButton.setProgress (talking ? progress : -1.0f);
            gate.voiceButton.setLit (noiseDone && ! talking);
            gate.voiceButton.setAlpha (noiseDone || talking ? 1.0f : 0.45f);
            // Short: what to do is in the buttons' tooltips (wish of the user 30.11.: tooltips instead of small texts).
            const auto noiseText = quiet ? juce::String ("Stay quiet ...")
                                 : noiseDone ? "Noise " + juce::String (juce::roundToInt (fx.noise->get())) + " dB"
                                 : juce::String ("3 s silence");
            if (noiseDone)
                gate.noiseButton.setTooltip ("Noise floor " + juce::String (juce::roundToInt (fx.noise->get())) + " dB, peaks "
                                             + juce::String (juce::roundToInt (fx.noisePeak->get())) + " dB: the gate opens above them. Click: measure again");
            const bool failed = fx.learnState == VoiceFx::Learn::failed;
            const auto voiceText = talking ? juce::String ("Talk normally ...")
                                 : failed ? fx.learnMessage
                                 : juce::String ("10 s speech");
            if (noiseText != gate.noiseText || voiceText != gate.voiceText || noiseDone != gate.noiseDone || failed != gate.warnVoice)
            {
                gate.noiseText = noiseText; gate.voiceText = voiceText; gate.noiseDone = noiseDone; gate.warnVoice = failed;
                gate.repaint();
            }
        }
        mic.lit = listening;
        mic.repaint();
        // Learning heard noise and there is no denoiser: ask once whether to put one in front.
        if (fx.suggestDenoiser)
        {
            fx.suggestDenoiser = false;
            const float noise = fx.noise->get(), gap = fx.speech->get() - noise;
            juce::Component::SafePointer<VoiceUnit> safe (this);
            dialog::show (getTopLevelComponent(), dialog::Kind::question, "Noise on this mic",
                          "There is steady noise at " + juce::String (juce::roundToInt (noise)) + " dB"
                              + (fx.learned->isOn() ? ", only " + juce::String (juce::roundToInt (gap)) + " dB below your voice" : juce::String())
                              + " (fan, hum, hiss or the room).\n\n"
                              "Add a Denoiser in front of Studio Voice? It takes the noise out between and under the words, so the gate "
                              "can stay gentle. Costs about 1.5 % of a CPU core and 10 ms latency (Low mode).",
                          { { "Add Denoiser", dialog::Button::Role::primary }, { "No thanks", dialog::Button::Role::cancel } },
                          [safe, ch = ch, &e = engine] (int r)
                          {
                              if (r != 0) return;
                              if (! e.addVoiceDenoiser (ch) && safe != nullptr)
                                  dialog::message (safe->getTopLevelComponent(), dialog::Kind::info, "No denoiser added",
                                                   "This channel has no free denoiser (it can have " + juce::String (e.maxInstances (Fx::denoiser)) + ").");
                          });
        }
        // Shown / folded or learned: the buttons change.
        const bool shown = fx.showFx->isOn() && fx.learned->isOn();
        if (shown != reset.isVisible()) resized();
        const bool tweaked = engine.hasVoiceOffsets (ch);
        reset.setAlpha (tweaked ? 1.0f : 0.4f);
        reset.setEnabled (tweaked);

        // No text line in operation (wish of the user 30.11.: tidier): while re-learning a progress bar, a failed learn
        // briefly in warning colour; the measured leveling/compression and the last learn result live in tooltips.
        if (fx.learnState != shownState) { shownState = fx.learnState; messageUntil = juce::Time::getMillisecondCounter() + 4000; }
        juce::String t;
        if (fx.learnState == VoiceFx::Learn::failed && juce::Time::getMillisecondCounter() < messageUntil) t = fx.learnMessage;
        if (t != info) { info = t; repaint (infoArea + section.getPosition()); }
        if (fx.learnMessage.isNotEmpty() && fx.learnMessage != micTipMessage)
        {
            micTipMessage = fx.learnMessage;
            mic.setTooltip (kMicTip + juce::String ("\n\nLast: ") + micTipMessage);
        }
        if (! listening && fx.on->isOn() && fx.amount->get() > 0.0f)
        {
            // Measured values, not settings: the mean of the last second, renewed once per second.
            sumLevel += fx.dsp.levelGain.load();
            sumGr += fx.dsp.compGr.load();
            if (++ticks >= 12)
            {
                auto db = [] (float v) { return (v >= 0.05f ? "+" : v <= -0.05f ? "-" : "") + juce::String (std::abs (v), 1) + " dB"; };
                amount.setTooltip (kAmountTip + juce::String ("\n\nNow: leveling ") + db (sumLevel / (float) ticks)
                                   + ", compression " + db (-sumGr / (float) ticks));
                sumLevel = sumGr = 0.0f; ticks = 0;
            }
        }
    }

    static constexpr const char* kMicTip = "Learn the mic again: the noise floor (3 s of silence) or the voice (about 10 s of speech)";
    static constexpr const char* kAmountTip = "How much studio sound: 0 % = untouched. EQ, gate, compression, leveling and saturation "
                                              "all follow this one knob";
    juce::String micTipMessage;

    UiContext& ctx;
    Engine& engine;
    int ch;
    VoiceFx& fx;
    Section section;
    Toggle on;
    Knob amount;
    ChoiceSegments profile;
    BlockButton reset, split;
    Toggle showFx;
    MicButton mic;
    LearnGate gate;
    VoiceFx::Learn shownState = VoiceFx::Learn::idle;
    juce::uint32 messageUntil = 0;
    juce::Rectangle<int> infoArea, gateArea;
    juce::String info;
    juce::String shownLevel;           // "LEVEL ... COMP ...", renewed once per second
    float sumLevel = 0.0f, sumGr = 0.0f;
    int ticks = 0;
};
} // namespace

Section* buildEqUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title)
{
    const bool isInput = channel < kMaxInputs || isRecTrackChannel (channel);
    auto& eq = ctx.engine.fxOf (channel).eqs[(size_t) k];
    auto unit = std::make_unique<EqSection> (ctx, eq, colour, channel, k, title);
    auto* sec = &unit->getSection();
    u.width = isInput ? 520 : 560;
    u.comp = std::move (unit);
    return sec;
}

Section* buildGateUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour, const juce::String& title)
{
    auto g = std::make_unique<GateUnit> (ctx, ctx.engine.fxOf (channel), k, title);
    auto* sec = &g->section;
    u.width = 150;
    u.comp = std::move (g);
    return sec;
}

Section* buildDenoiserUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour, const juce::String& title)
{
    auto d = std::make_unique<DenoiserUnit> (ctx, ctx.engine.fxOf (channel), k, title);
    auto* sec = &d->section;
    u.tick = [p = d.get()] { p->tick(); };
    u.width = 140;
    u.comp = std::move (d);
    return sec;
}

Section* buildCompUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour, const juce::String& title)
{
    auto channelName = [&ctx, channel]
    {
        return ctx.engine.channelName (channel);
    };
    auto& comp = ctx.engine.fxOf (channel).comps[(size_t) k];
    auto c = std::make_unique<CompUnit> (ctx, comp, channelName, title);
    auto* sec = &c->section;
    u.width = 200;
    u.comp = std::move (c);
    return sec;
}

Section* buildLimiterUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour, const juce::String& title)
{
    auto& lim = ctx.engine.fxOf (channel).limiters[(size_t) k];
    auto l = std::make_unique<LimiterUnit> (ctx, lim, title);
    auto* sec = &l->section;
    u.width = 130;
    u.comp = std::move (l);
    return sec;
}

Section* buildUtilityUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour, const juce::String& title)
{
    auto channelName = [&ctx, channel]
    {
        return ctx.engine.channelName (channel);
    };
    auto& ut = ctx.engine.fxOf (channel).utilities[(size_t) k];
    auto p = std::make_unique<UtilityUnit> (ctx, ut, channelName, title);
    auto* sec = &p->getSection();
    u.width = 190;
    u.comp = std::move (p);
    return sec;
}

Section* buildCorrectionUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title)
{
    auto c = std::make_unique<CorrectionSection> (ctx, channel, k, title, colour);
    auto* sec = &c->getSection();
    u.width = 230;
    u.comp = std::move (c);
    return sec;
}

Section* buildHeadphoneUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour, const juce::String& title)
{
    auto c = std::make_unique<HeadphoneSection> (ctx, channel, k, title);
    auto* sec = &c->getSection();
    u.width = 290;
    u.comp = std::move (c);
    return sec;
}

Section* buildVoiceUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour, const juce::String& title)
{
    auto v = std::make_unique<VoiceUnit> (ctx, channel, k, title);
    auto* sec = &v->getSection();
    u.width = VoiceUnit::kBaseWidth;
    u.comp = std::move (v);
    return sec;
}

} // namespace hydra::fxui

namespace hydra
{
std::unique_ptr<juce::Component> makeUtilityPanel (UiContext& c, UtilityFx& u) { return std::make_unique<fxui::UtilityPanel> (c, u); }
std::unique_ptr<juce::Component> makeCompPanel (UiContext& c, CompFx& f) { return std::make_unique<fxui::CompPanel> (c, f); }
} // namespace hydra
