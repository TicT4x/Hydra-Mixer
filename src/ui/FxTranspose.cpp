#include "FxUnits.h"

// The Transpose block and its window.

namespace hydra::fxui
{
namespace
{
//==============================================================================
/** What Transpose's listener is doing / found, for the block and the window. */
struct TransposeStatus
{
    juce::String text;
    juce::Colour colour;
    bool busy = false;
};

TransposeStatus transposeStatus (const TransposeFx& t, bool longText)
{
    using S = TransposeFx::State;
    const auto st = t.getState();
    if (st == S::listening)
    {
        const int pct = juce::roundToInt (t.getProgress() * 100.0f);
        const juce::String what = t.autoTune->isOn() ? "Auto Tune: listening " : t.isAddingPart() ? "Adding a part: listening " : "Listening ";
        return { what + juce::String (pct) + " %", theme::fxTranspose, true };
    }
    if (st == S::analysing) return { "Analysing...", theme::fxTranspose, true };
    if (st == S::noSignal)
        return { longText ? "Heard too little music: play the song and try again" : "No music heard", theme::warn, false };
    const int key = juce::roundToInt (t.key->get()) - 1;
    if (key < 0) return { longText ? "Key not detected yet: press Find Key while the song plays" : "Key: -", theme::textFaint, false };
    const int semi = juce::roundToInt (t.semi->get());
    const float found = t.cents->get();
    auto text = "Key: " + dsp::keyName (key, semi) + "  " + juce::String (juce::roundToInt (t.prob->get() * 100.0f)) + " %";
    if (! longText) text << "  " << (found >= 0.0f ? "+" : "-") << juce::String (std::abs (found), 0) << " ct";
    return { text, theme::textDim, false };
}

/** The key found by Find Key / Add Part / Auto Tune: a box with the most likely key (after the semitone shift) and
    its probability, a box with how far the song is off A = 440 Hz, and the notes of the first and the second
    choice with their probabilities; notes heard while listening are filled, notes heard outside the first choice
    are listed below. Repaints only when something it shows changed. */
class KeyDisplay final : public juce::Component
{
public:
    explicit KeyDisplay (TransposeFx& t) : fx (t) {}

    /** Called ~30 Hz by the window. */
    void update()
    {
        juce::String sig;
        sig << fx.key->get() << "|" << fx.key2->get() << "|" << fx.prob->get() << "|" << fx.prob2->get() << "|" << fx.parts->get()
            << "|" << fx.semi->get() << "|" << fx.cents->get() << "|" << fx.fine->get() << "|" << (int) fx.on->isOn();
        for (auto* h : fx.heard) sig << "|" << h->get();
        if (sig != shownSig) { shownSig = sig; repaint(); }
    }

    void paint (juce::Graphics& g) override
    {
        const auto accent = theme::fxTranspose;
        const int key = juce::roundToInt (fx.key->get()) - 1;
        const int key2 = juce::roundToInt (fx.key2->get()) - 1;
        const int semi = juce::roundToInt (fx.semi->get());
        const bool known = key >= 0;
        auto r = getLocalBounds().toFloat();
        const float corner = theme::deep() ? 4.0f : 8.0f;
        auto box = [&] (juce::Rectangle<float> b, bool lit)
        {
            g.setColour (lit ? theme::bg.interpolatedWith (accent, 0.10f) : theme::bg.withAlpha (0.6f));
            g.fillRoundedRectangle (b, corner);
            g.setColour (lit ? accent.withAlpha (0.55f) : theme::cardLine);
            g.drawRoundedRectangle (b.reduced (0.5f), corner, 1.0f);
        };

        // Key box: the most likely key and how likely it is.
        auto keyBox = r.removeFromLeft (r.getHeight() * 0.95f);
        box (keyBox, known);
        {
            auto k = keyBox.reduced (6.0f, 8.0f);
            g.setColour (known ? theme::text : theme::textFaint);
            g.setFont (theme::font (k.getHeight() * 0.36f, true));
            g.drawText (known ? juce::String (noteName ((key % 12) + semi)) : juce::String ("?"), k.removeFromTop (k.getHeight() * 0.52f), juce::Justification::centredBottom);
            g.setColour (known ? accent : theme::textFaint);
            g.setFont (theme::font (12.0f, true));
            g.drawText (known ? (key >= 12 ? "MINOR" : "MAJOR") : "KEY", k.removeFromTop (17.0f), juce::Justification::centred);
            if (known)
            {
                g.setColour (theme::text);
                g.setFont (theme::font (13.0f, true));
                g.drawText (percent (fx.prob->get()), k.removeFromTop (18.0f), juce::Justification::centred);
                if (semi != 0)
                {
                    g.setColour (theme::textFaint);
                    g.setFont (theme::font (10.0f));
                    g.drawText ("song: " + dsp::keyName (key), k, juce::Justification::centred);
                }
            }
        }
        r.removeFromLeft (8.0f);

        // Offset box: how far the song is off A = 440 Hz, whether Fine corrects it; the Auto Finetune button at
        // its bottom belongs to the window (autoTuneArea).
        auto off = r.removeFromLeft (offsetWidth());
        box (off, false);
        {
            auto o = off.reduced (6.0f, 8.0f);
            o.removeFromBottom ((float) kButtonHeight + 4.0f);
            const float c = fx.cents->get();
            const bool tuned = known && fx.on->isOn() && std::abs (fx.fine->get() + c) < 0.5f && std::abs (c) >= 0.5f;
            g.setColour (known ? theme::text : theme::textFaint);
            g.setFont (theme::font (o.getHeight() * 0.36f, true));
            g.drawText (known ? (c >= 0.0f ? "+" : "-") + juce::String (std::abs (c), std::abs (c) < 10.0f ? 1 : 0) : juce::String ("-"),
                        o.removeFromTop (o.getHeight() * 0.55f), juce::Justification::centredBottom);
            g.setColour (tuned ? theme::good : theme::textFaint);
            g.setFont (theme::font (11.0f, tuned));
            g.drawText (tuned ? "ct, TUNED" : known ? (std::abs (c) < 0.5f ? "ct, in tune" : c > 0.0f ? "ct sharp" : "ct flat") : "ct",
                        o.removeFromTop (16.0f), juce::Justification::centred);
        }
        r.removeFromLeft (14.0f);

        if (! known)
        {
            g.setColour (theme::textFaint);
            g.setFont (theme::font (12.0f));
            g.drawFittedText ("Play the song and press Find Key: the key, how sure it is, a second choice and how far the song is off "
                              "A = 440 Hz show here.", r.toNearestInt(), juce::Justification::centredLeft, 3, 1.0f);
            return;
        }

        // First and second choice: name + probability, then their 7 notes (filled = heard).
        const float rowH = juce::jmin (36.0f, (r.getHeight() - 16.0f) / 2.0f - 4.0f);
        auto row1 = r.removeFromTop (rowH);
        r.removeFromTop (8.0f);
        auto row2 = r.removeFromTop (rowH);
        drawChoice (g, row1, key, fx.prob->get(), semi, true);
        if (key2 >= 0) drawChoice (g, row2, key2, fx.prob2->get(), semi, false);

        // Heard outside the first choice, and how many parts of the song were heard.
        bool inKey[12] {};
        for (int pc : dsp::scaleOf (key)) inKey[pc] = true;
        juce::StringArray outside;
        for (int pc = 0; pc < 12; ++pc)
            if (! inKey[pc] && fx.heard[(size_t) pc]->get() >= kHeardMin) outside.add (noteName (pc + semi));
        const int parts = juce::roundToInt (fx.parts->get());
        juce::String line = "Filled = heard";
        if (outside.size() > 0) line << "   Â·   also heard: " << outside.joinIntoString (", ");
        if (parts > 0) line << "   Â·   " << parts << (parts == 1 ? " part of the song" : " parts of the song");
        g.setColour (theme::textFaint);
        g.setFont (theme::font (11.0f));
        g.drawFittedText (line, r.toNearestInt(), juce::Justification::centredLeft, 1, 0.8f);
    }

    /** Where the window puts its Auto Finetune button: the bottom of the offset box. */
    juce::Rectangle<int> autoTuneArea() const
    {
        const auto r = getLocalBounds();
        const int x = (int) (r.getHeight() * 0.95f) + 8;
        return juce::Rectangle<int> (x, 0, (int) offsetWidth(), r.getHeight()).reduced (7, 8).removeFromBottom (kButtonHeight);
    }

private:
    static constexpr float kHeardMin = 0.25f;   // share of the loudest pitch class that counts as heard
    static constexpr int kButtonHeight = 26;
    float offsetWidth() const { return juce::jmax ((float) getHeight() * 0.8f, 128.0f); }

    static const char* noteName (int pc)
    {
        static const char* names[] = { "C", "C#", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B" };
        return names[(pc % 12 + 12) % 12];
    }
    static juce::String percent (float p) { return juce::String (juce::roundToInt (juce::jlimit (0.0f, 1.0f, p) * 100.0f)) + " %"; }

    void drawChoice (juce::Graphics& g, juce::Rectangle<float> row, int key, float p, int semi, bool first) const
    {
        const auto accent = theme::fxTranspose;
        auto label = row.removeFromLeft (118.0f);
        g.setColour (first ? theme::text : theme::textDim);
        g.setFont (theme::font (12.0f, true));
        g.drawText (dsp::keyName (key, semi), label.removeFromTop (label.getHeight() * 0.55f), juce::Justification::bottomLeft);
        g.setColour (first ? accent : theme::textFaint);
        g.setFont (theme::font (11.0f));
        g.drawText ((first ? "1st  " : "2nd  ") + percent (p), label, juce::Justification::topLeft);
        const float gap = 5.0f, w = juce::jmin (40.0f, (row.getWidth() - 6 * gap) / 7.0f);
        const auto scale = dsp::scaleOf (key);
        for (int i = 0; i < 7; ++i)
        {
            const int pc = scale[(size_t) i];
            const float h = fx.heard[(size_t) pc]->get();
            const bool found = h >= kHeardMin;
            auto chip = juce::Rectangle<float> (row.getX() + i * (w + gap), row.getY(), w, row.getHeight());
            const float strength = first ? 1.0f : 0.6f;
            g.setColour (found ? accent.withAlpha ((0.2f + 0.6f * juce::jlimit (0.0f, 1.0f, h)) * strength) : theme::bg.withAlpha (0.6f));
            g.fillRoundedRectangle (chip, 5.0f);
            g.setColour (found ? accent.withAlpha (strength) : theme::cardLine);
            g.drawRoundedRectangle (chip.reduced (0.5f), 5.0f, 1.0f);
            g.setColour (found ? theme::text : theme::textFaint);
            g.setFont (theme::font (12.0f, i == 0));
            g.drawText (noteName (pc + semi), chip, juce::Justification::centred);
        }
    }

    TransposeFx& fx;
    juce::String shownSig;
};

/** All Transpose settings: pitch, quality (with the on switch top right) and the key found. */
class TransposePanel final : public AdvancedPanel
{
public:
    TransposePanel (UiContext& c, TransposeFx& t)
        : fx (t), rate (c.engine.getSampleRate()), semi (c, *t.semi, "SEMITONES", theme::fxTranspose), fine (c, *t.fine, "FINE", theme::fxTranspose),
          on (c, *t.on, "ON", theme::fxTranspose),
          findKey (c, *t.findKey, "FIND KEY", theme::fxTranspose), addPart (c, *t.addPart, "ADD PART", theme::fxTranspose),
          autoTune (c, *t.autoTune, "AUTO FINETUNE", theme::fxTranspose),
          quality (c, *t.quality, theme::fxTranspose), timbre (c, *t.timbre, "KEEP TIMBRE", theme::fxTranspose), keys (t)
    {
        showValues ({ &semi, &fine });
        for (juce::Component* k : std::initializer_list<juce::Component*> { &semi, &fine, &on, &findKey, &addPart, &quality, &timbre, &keys, &autoTune, &info })
            addAndMakeVisible (k);   // the Auto Finetune button lies on the key display
        on.setTooltip ("Switch Transpose on or off");
        findKey.setTooltip ("Listens to the song for about 10 s: its key, a second choice, how sure it is and how far it is off A = 440 Hz. Fine stays as it is");
        addPart.setTooltip ("Listens to another part of the song (e.g. the chorus) and combines it with what was heard: a more reliable key");
        autoTune.setTooltip ("Sets Fine so the song is in tune with A = 440 Hz (uses what Find Key / Add Part heard)");
        updateButtons();
        quality.setTooltip ("Shorter = less latency, longer = cleaner for chords and full mixes (the latency of each is shown below). "
                            "Latency only while shifting");
        timbre.setTooltip ("Keeps the tone colour of the original (its spectral envelope) while the pitch moves: up no longer sounds thin, "
                           "down no longer muffled. Works best with Normal and High (Fast: only for small shifts). A little more CPU");
        info.setText ("Transpose\nShifts the pitch in semitones (+-24) and cents (+-50) without changing the tempo. "
                      "Voices sound a little brighter / darker, like on a sampler; Keep timbre keeps the tone colour of the original.\n\n"
                      "Pitch shifting by Signalsmith Stretch (MIT licence, Signalsmith Audio).\n\n"
                      "At 0 st and 0 ct the sound passes straight through: no latency. While it shifts, the latency of the quality applies.\n\n"
                      "Find Key listens once (about 10 s of music, pauses do not count) and then stops. Add Part listens to another part "
                      "and combines both. The percentages say how sure it is, based on the notes heard. Auto Tune uses the key found. "
                      "The keys shown already include the semitone shift.");
        setSize (720, 2 * kPad + kCardHeight + kGap + kKeyCard);
    }

    void resized() override
    {
        cards.clear();
        auto r = getLocalBounds().reduced (kPad);
        auto top = r.removeFromTop (kCardHeight);
        const auto pitch = top.removeFromLeft (230);
        rowLayout (card (pitch, "Pitch").withSizeKeepingCentre (200, kKnobs), { &semi, &fine });
        top.removeFromLeft (kGap);
        auto q = card (top, "Quality");
        on.setBounds (captionSlot (top, 44));   // top right corner: the whole effect
        info.setBounds (captionSlot (top, 20, 52).withSizeKeepingCentre (InfoButton::kSize, InfoButton::kSize));
        quality.setBounds (q.removeFromTop (30));
        q.removeFromTop (8);
        timbre.setBounds (q.removeFromTop (26).withWidth (130));
        latencyArea = q;
        r.removeFromTop (kGap);

        auto k = card (r, "Key");
        auto buttons = k.removeFromLeft (130);
        auto pair = buttons.withSizeKeepingCentre (buttons.getWidth(), 2 * 28 + 8);   // vertically centred
        statusArea = buttons.withTop (pair.getBottom() + 4);                          // "Listening 40 %" below them
        findKey.setBounds (pair.removeFromTop (28));
        pair.removeFromTop (8);
        addPart.setBounds (pair.removeFromTop (28));
        k.removeFromLeft (14);
        keys.setBounds (k);
        autoTune.setBounds (keys.autoTuneArea() + keys.getPosition());
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        g.setColour (theme::textDim);
        g.setFont (theme::font (11.5f));
        const int qn = juce::roundToInt (fx.quality->get());
        const auto* ps = fx.live.load();
        const int samples = ps != nullptr ? ps->latencyFor (qn) : dsp::PitchShifter::latencyAt (rate, qn);
        const bool shifting = fx.on->isOn() && fx.ratio() != 1.0;
        g.drawFittedText ("Latency while shifting: " + juce::String (juce::roundToInt (1000.0 * samples / rate)) + " ms"
                              + (shifting ? juce::String() : "\nNow: 0 ms (no shift)"),
                          latencyArea, juce::Justification::centredLeft, 2, 1.0f);
        const auto st = transposeStatus (fx, false);
        if (st.busy || fx.getState() == TransposeFx::State::noSignal)
        {
            g.setColour (st.colour);
            g.setFont (theme::font (11.0f));
            g.drawFittedText (st.text, statusArea, juce::Justification::topLeft, 3, 1.0f);
        }
    }

private:
    static constexpr int kKeyCard = kCaption + 134 + 8;

    /** Add Part and Auto Finetune need a key found; Find Key then finds a new one. */
    void updateButtons()
    {
        const bool known = juce::roundToInt (fx.key->get()) > 0;
        for (auto* b : { &addPart, &autoTune })
            if (b->isEnabled() != known) { b->setEnabled (known); b->setAlpha (known ? 1.0f : 0.35f); }
        const juce::String label = known ? "FIND NEW KEY" : "FIND KEY";
        if (findKey.text != label) { findKey.text = label; findKey.repaint(); }
    }

    void tick() override
    {
        keys.update();
        updateButtons();
        juce::String sig;
        sig << transposeStatus (fx, false).text << "|" << fx.quality->get() << "|" << (int) (fx.on->isOn() && fx.ratio() != 1.0);
        if (sig != shown) { shown = sig; repaint(); }
    }

    TransposeFx& fx;
    double rate;
    Knob semi, fine;
    Toggle on, findKey, addPart, autoTune;
    ChoiceSegments quality;
    Toggle timbre;
    KeyDisplay keys;
    InfoButton info;
    juce::Rectangle<int> statusArea, latencyArea;
    juce::String shown;
};

/** Transpose block: semitones, fine, Auto Tune / Find Key and the key found. */
class TransposeUnit final : public juce::Component
{
public:
    TransposeUnit (UiContext& c, ChannelFx& s, const juce::String& title)
        : ctx (c), strip (s), fx (s.transpose), section (title, theme::fxTranspose), on (c, *fx.on, "ON", theme::fxTranspose),
          semi (c, *fx.semi, "SEMI", theme::fxTranspose), fine (c, *fx.fine, "FINE", theme::fxTranspose),
          autoTune (c, *fx.autoTune, "AUTO TUNE", theme::fxTranspose), findKey (c, *fx.findKey, "FIND KEY", theme::fxTranspose)
    {
        addAndMakeVisible (section);
        for (juce::Component* k : std::initializer_list<juce::Component*> { &on, &semi, &fine, &autoTune, &findKey })
            section.addAndMakeVisible (k);
        semi.alwaysShowValue = fine.alwaysShowValue = true;
        autoTune.setTooltip ("Sets Fine so the song is in tune (needs a key found with Find Key)");
        findKey.setTooltip ("Listens once (~10 s) and shows the key and tuning (Fine stays)");
        section.enableGear ([this, title] { ctx.openPanel (std::make_unique<TransposePanel> (ctx, fx), title + "  -  " + nameOf (ctx.engine, strip)); });
    }
    Section& getSection() noexcept { return section; }

    void resized() override
    {
        section.setBounds (getLocalBounds());
        on.setBounds (section.headerSlot());
        auto cc = section.content();
        statusArea = cc.removeFromBottom (14);
        cc.removeFromBottom (4);
        auto row = cc.removeFromBottom (20);
        autoTune.setBounds (row.removeFromLeft (row.getWidth() / 2 - 2));
        row.removeFromLeft (4);
        findKey.setBounds (row);
        cc.removeFromBottom (2);
        rowLayout (cc.withSizeKeepingCentre (cc.getWidth(), juce::jmin (cc.getHeight(), 70)), { &semi, &fine });
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        const auto st = transposeStatus (fx, false);
        g.setColour (st.colour);
        g.setFont (theme::font (10.5f));
        g.drawFittedText (st.text, statusArea, juce::Justification::centred, 1, 0.8f);
    }

    /** With the rack's meters (~60 Hz); the line is checked at 10 Hz. */
    void tick()
    {
        if (++ticks % 6 != 0) return;
        const bool known = juce::roundToInt (fx.key->get()) > 0;
        if (autoTune.isEnabled() != known) { autoTune.setEnabled (known); autoTune.setAlpha (known ? 1.0f : 0.35f); }
        if (const juce::String label = known ? "NEW KEY" : "FIND KEY"; findKey.text != label) { findKey.text = label; findKey.repaint(); }
        const auto st = transposeStatus (fx, false);
        if (st.text != shown) { shown = st.text; repaint (statusArea); }
    }

private:
    UiContext& ctx;
    ChannelFx& strip;
    TransposeFx& fx;
    Section section;
    Toggle on;
    Knob semi, fine;
    Toggle autoTune, findKey;
    juce::Rectangle<int> statusArea;
    juce::String shown;
    int ticks = 0;
};
} // namespace

Section* buildTransposeUnit (BuiltUnit& u, UiContext& ctx, int channel, int, juce::Colour, const juce::String& title)
{
    auto t = std::make_unique<TransposeUnit> (ctx, ctx.engine.fxOf (channel), title);
    auto* sec = &t->getSection();
    u.tick = [p = t.get()] { p->tick(); };
    u.width = 190;
    u.comp = std::move (t);
    return sec;
}

} // namespace hydra::fxui

namespace hydra
{
std::unique_ptr<juce::Component> makeTransposePanel (UiContext& c, ChannelFx& s) { return std::make_unique<fxui::TransposePanel> (c, s.transpose); }
} // namespace hydra
