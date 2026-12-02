#include "SoundboardView.h"
#include "Dialog.h"

namespace hydra
{
namespace
{
bool gAdvancedOpen = false;   // ADVANCED of the pad settings (until Hydra quits)

juce::String formatSeconds (double s)
{
    if (s < 10.0) return juce::String (s, 1) + " s";
    const int t = juce::roundToInt (s);
    return juce::String (t / 60) + ":" + juce::String (t % 60).paddedLeft ('0', 2);
}

/** Small label in caps (section names of the inspector). */
void drawCaption (juce::Graphics& g, const juce::String& text, juce::Rectangle<int> r)
{
    g.setColour (theme::textFaint);
    g.setFont (theme::font (10.5f, true));
    g.drawText (text.toUpperCase(), r, juce::Justification::centredLeft, true);
}

std::unique_ptr<dialog::ActionButton> makeButton (const juce::String& text, std::function<void()> click,
                                                  dialog::Button::Role role = dialog::Button::Role::normal)
{
    auto b = std::make_unique<dialog::ActionButton> (dialog::Button { text, role }, theme::accentIn);
    b->onClick = std::move (click);
    return b;
}

/** A rounded label like a key cap / tag. */
void drawChip (juce::Graphics& g, juce::Rectangle<float> r, const juce::String& text, juce::Colour fill, juce::Colour line, juce::Colour ink, float size)
{
    g.setColour (fill);
    g.fillRoundedRectangle (r, 4.0f);
    if (! line.isTransparent())
    {
        g.setColour (line);
        g.drawRoundedRectangle (r.reduced (0.5f), 4.0f, 1.0f);
    }
    g.setColour (ink);
    g.setFont (theme::font (size, true));
    g.drawText (text, r, juce::Justification::centred, false);
}

float chipWidth (const juce::String& text, float size)
{
    return (float) juce::GlyphArrangement::getStringWidthInt (theme::font (size, true), text) + 12.0f;
}

void drawKeyboardIcon (juce::Graphics& g, juce::Rectangle<float> r, juce::Colour c)
{
    r = r.withSizeKeepingCentre (r.getWidth(), r.getWidth() * 0.62f);
    g.setColour (c);
    g.drawRoundedRectangle (r, 2.5f, 1.4f);
    const float u = r.getWidth() / 8.0f;
    for (int row = 0; row < 2; ++row)
        for (int k = 0; k < 5; ++k)
            g.fillRect (r.getX() + u * (1.2f + k * 1.25f), r.getY() + r.getHeight() * (0.27f + row * 0.25f), u * 0.6f, u * 0.6f);
    g.fillRect (r.getX() + u * 2.2f, r.getY() + r.getHeight() * 0.74f, u * 3.6f, u * 0.6f);
}

void drawMidiIcon (juce::Graphics& g, juce::Rectangle<float> r, juce::Colour c)
{
    r = r.withSizeKeepingCentre (juce::jmin (r.getWidth(), r.getHeight()), juce::jmin (r.getWidth(), r.getHeight()));
    g.setColour (c);
    g.drawEllipse (r.reduced (0.7f), 1.4f);
    const auto ctr = r.getCentre();
    const float rad = r.getWidth() * 0.27f, d = r.getWidth() * 0.13f;
    for (float a : { -2.36f, -1.57f, -0.79f, -3.14f, 0.0f })
        g.fillEllipse (ctr.x + rad * std::cos (a) - d * 0.5f, ctr.y + rad * std::sin (a) - d * 0.5f, d, d);
}
} // namespace

juce::String SoundboardView::keyText (const juce::KeyPress& k)
{
    juce::StringArray parts;
    parts.addTokens (Hotkeys::describe (k), "+", {});
    for (auto& t : parts)
    {
        t = t.trim();
        if (t.isNotEmpty()) t = t.substring (0, 1).toUpperCase() + t.substring (1);
    }
    parts.removeEmptyStrings();
    return parts.joinIntoString (" + ");
}

juce::String SoundboardView::midiText (const MidiMapping& m, bool shortForm)
{
    juce::String s;
    switch (m.source)
    {
        case MidiMapping::Source::Note:      s = shortForm ? juce::MidiMessage::getMidiNoteName (m.number, true, true, 4)
                                                           : "Note " + juce::MidiMessage::getMidiNoteName (m.number, true, true, 4); break;
        case MidiMapping::Source::CC:        s = "CC " + juce::String (m.number); break;
        case MidiMapping::Source::PitchBend: s = shortForm ? "PB" : "Pitch bend"; break;
    }
    if (! shortForm && m.channel > 0) s << juce::String::fromUTF8 (" \xc2\xb7 Ch ") << m.channel;
    return s;
}

//==============================================================================
const std::vector<SoundboardView::Symbol>& SoundboardView::symbols()
{
    static const std::vector<Symbol> s {
        { "horn",     "Horn",      "M3 10v4h3l9 5V5L6 10H3z M18 8.5a5 5 0 0 1 0 7" },
        { "applause", "Applause",  "M8 13l-2-5a1.4 1.4 0 0 1 2.5-1.2L11 12 M11 12l-3-7a1.4 1.4 0 0 1 2.6-1l3.4 7.5 M14 11.5l-1.6-4a1.4 1.4 0 0 1 2.6-1l2.5 6a6 6 0 0 1-10 5.5L5 15" },
        { "laugh",    "Laugh",     "M3 12a9 9 0 1 0 18 0a9 9 0 1 0-18 0z M8 14a4 4 0 0 0 8 0z M8.5 9.5h.01 M15.5 9.5h.01" },
        { "drum",     "Drum",      "M4 8a8 3 0 1 0 16 0a8 3 0 1 0-16 0z M4 8v8c0 1.7 3.6 3 8 3s8-1.3 8-3V8 M15 3l4-1 M9 3L5 2" },
        { "bell",     "Bell",      "M6 16V11a6 6 0 0 1 12 0v5l2 2H4z M10 20a2 2 0 0 0 4 0" },
        { "siren",    "Siren",     "M6 18v-6a6 6 0 0 1 12 0v6 M4 18h16v3H4z M12 3V1 M4.5 6L3 4.5 M19.5 6L21 4.5" },
        { "note",     "Music",     "M9 18V5l11-2v13 M3 18a3 3 0 1 0 6 0a3 3 0 1 0-6 0z M14 16a3 3 0 1 0 6 0a3 3 0 1 0-6 0z" },
        { "mic",      "Voice",     "M9 6a3 3 0 0 1 6 0v5a3 3 0 0 1-6 0z M5 11a7 7 0 0 0 14 0 M12 18v3" },
        { "ghost",    "Spooky",    "M5 21V10a7 7 0 0 1 14 0v11l-2.5-2-2.5 2-2-2-2 2-2.5-2z M9.5 10h.01 M14.5 10h.01" },
        { "star",     "Star",      "M12 3l2.7 5.6 6.1.8-4.5 4.2 1.1 6L12 16.8 6.6 19.6l1.1-6L3.2 9.4l6.1-.8z" },
        { "fire",     "Fire",      "M12 21a6 6 0 0 0 6-6c0-4-3-6-4-10-1 3-3 4-3 7-1-1-2-2-2-4-2 2-3 4-3 7a6 6 0 0 0 6 6z" },
        { "boom",     "Boom",      "M12 2l2 6 6-2-3 5 5 3-6 1 1 6-5-4-4 5v-6l-6-1 5-3-3-5 6 2z" },
        { "thumb",    "Thumbs up", "M7 11v9H4v-9z M7 11l4-8a2 2 0 0 1 2 2v4h6a2 2 0 0 1 2 2.3l-1.4 7A2 2 0 0 1 17.6 20H7" },
        { "trombone", "Fail",      "M3 15h10l6 4V7l-6 4H3 M6 11V8h9" },
        { "heart",    "Heart",     "M12 20s-8-4.6-8-10.2A4.3 4.3 0 0 1 12 7.4a4.3 4.3 0 0 1 8 2.4C20 15.4 12 20 12 20z" },
        { "check",    "Yes",       "M5 12.5l4.5 4.5L19 7" },
        { "cross",    "No",        "M6 6l12 12 M18 6L6 18" },
        { "question", "Question",  "M9 9a3 3 0 1 1 4.5 2.6c-1 .6-1.5 1.2-1.5 2.4 M12 18h.01" },
        { "trophy",   "Win",       "M8 4h8v5a4 4 0 0 1-8 0z M8 6H5a3 3 0 0 0 3 4 M16 6h3a3 3 0 0 1-3 4 M12 13v4 M9 20h6" },
        { "game",     "Game",      "M7 9h10a4 4 0 0 1 4 4v1a3 3 0 0 1-5 2l-1-1H9l-1 1a3 3 0 0 1-5-2v-1a4 4 0 0 1 4-4z M8 11v4 M6 13h4 M15 12h.01 M17.5 14h.01" },
        { "clock",    "Timer",     "M3 13a9 9 0 1 0 18 0a9 9 0 1 0-18 0z M12 9v4l3 2 M10 2h4" },
    };
    return s;
}

void SoundboardView::drawSymbol (juce::Graphics& g, const juce::String& id, juce::Rectangle<float> r, juce::Colour c, float stroke)
{
    static std::map<juce::String, juce::Path> cache;
    auto it = cache.find (id);
    if (it == cache.end())
    {
        juce::Path p;
        for (auto& s : symbols())
            if (id == s.id) p = juce::Drawable::parseSVGPath (s.path);
        it = cache.emplace (id, p).first;
    }
    if (it->second.isEmpty()) return;
    auto p = it->second;
    const float scale = juce::jmin (r.getWidth(), r.getHeight()) / 24.0f;
    p.applyTransform (juce::AffineTransform::scale (scale).translated (r.getCentreX() - 12.0f * scale, r.getCentreY() - 12.0f * scale));
    g.setColour (c);
    g.strokePath (p, juce::PathStrokeType (stroke * scale, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
}

const std::vector<juce::Colour>& SoundboardView::palette()
{
    static const std::vector<juce::Colour> p {
        juce::Colour (0xff35d0f4), juce::Colour (0xffa288ff), juce::Colour (0xffff6aa6), juce::Colour (0xffffc23f),
        juce::Colour (0xff3ee08f), juce::Colour (0xffff8f4d), juce::Colour (0xffff4d5e), juce::Colour (0xff7c9cff),
        juce::Colour (0xffb8f060), juce::Colour (0xffe8ebf1),
    };
    return p;
}

juce::Colour SoundboardView::padColour (const SbPad& p)
{
    return p.colour != 0 ? juce::Colour (p.colour) : palette()[0];
}

//==============================================================================
/** One pad: plays on press (a ParamControl of the pad's trigger), shows picture / symbol, name, length, progress,
    its shortcut / MIDI note as small tags. */
class SoundboardView::Pad final : public ParamControl
{
public:
    Pad (SoundboardView& v, int index) : ParamControl (v.ctx, *v.ctx.engine.soundboard.play[(size_t) index]), view (v), pad (index)
    {
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
        tooltipText = [this]
        {
            const auto& p = view.ctx.engine.soundboard.pads[(size_t) pad];
            if (p.isEmpty()) return juce::String ("Empty pad: click to choose a sound, or drop audio files here.");
            return p.name.isNotEmpty() ? p.name : p.file.getFileName();
        };
        extraMenu = [this] (juce::PopupMenu& m) { view.padMenu (pad, m); };
    }

    const int pad;
    float shownProgress = -1.0f;
    bool dropTarget = false;

    void paint (juce::Graphics& g) override
    {
        auto& sb = view.ctx.engine.soundboard;
        const auto& p = sb.pads[(size_t) pad];
        auto r = getLocalBounds().toFloat().reduced (1.0f);
        const float radius = 10.0f;
        const auto col = padColour (p);
        const bool sel = view.getSelected() == pad;
        const bool playing = shownProgress >= 0.0f;

        if (p.isEmpty() && p.name.isEmpty())
        {
            g.setColour (dropTarget ? col.withAlpha (0.15f) : hover ? theme::panel : juce::Colours::transparentBlack);
            g.fillRoundedRectangle (r, radius);
            juce::Path frame, dashed;
            frame.addRoundedRectangle (r.reduced (0.5f), radius);
            const float dash[] = { 4.0f, 4.0f };
            juce::PathStrokeType (1.0f).createDashedStroke (dashed, frame, dash, 2);
            g.setColour (sel || dropTarget ? col : theme::outline);
            g.fillPath (dashed);
            g.setColour (hover || dropTarget ? theme::textDim : theme::textFaint);
            g.setFont (theme::font (juce::jmin (26.0f, r.getHeight() * 0.25f)));
            g.drawText ("+", r, juce::Justification::centred);
            return;
        }

        g.setColour (playing ? theme::panel.interpolatedWith (col, 0.16f) : hover ? theme::panel2 : theme::panel);
        g.fillRoundedRectangle (r, radius);

        juce::Image img;
        if (p.image != juce::File()) img = juce::ImageCache::getFromFile (p.image);
        juce::Path clip;
        clip.addRoundedRectangle (r, radius);
        if (img.isValid())
        {
            g.saveState();
            g.reduceClipRegion (clip);
            g.drawImageWithin (img, (int) r.getX(), (int) r.getY(), (int) r.getWidth(), (int) r.getHeight(), juce::RectanglePlacement::fillDestination);
            g.setGradientFill (juce::ColourGradient (juce::Colours::black.withAlpha (0.0f), 0.0f, r.getY() + r.getHeight() * 0.35f,
                                                     juce::Colours::black.withAlpha (0.7f), 0.0f, r.getBottom(), false));
            g.fillRect (r);
            g.restoreState();
        }

        // Colour along the top, the progress along the bottom.
        g.saveState();
        g.reduceClipRegion (clip);
        g.setColour (col);
        g.fillRect (r.withHeight (3.0f));
        if (playing) g.fillRect (r.withTop (r.getBottom() - 3.0f).withWidth (r.getWidth() * juce::jlimit (0.0f, 1.0f, shownProgress)));
        g.restoreState();

        auto body = r.reduced (8.0f, 9.0f);
        auto foot = body.removeFromBottom (16.0f);
        const float nameH = 18.0f;
        if (! img.isValid())
        {
            const float s = juce::jmin (body.getWidth() * 0.42f, body.getHeight() - nameH - 6.0f, 52.0f);
            if (s > 12.0f)
            {
                auto box = juce::Rectangle<float> (s, s).withCentre ({ body.getCentreX(), body.getCentreY() - nameH * 0.5f });
                g.setColour (col.withAlpha (0.18f));
                g.fillRoundedRectangle (box, s * 0.27f);
                if (p.icon.isNotEmpty()) drawSymbol (g, p.icon, box.reduced (s * 0.2f), col, 1.9f);
                else
                {
                    g.setColour (col);
                    g.setFont (theme::font (s * 0.42f, true));
                    g.drawText (sb.defaultName (pad).substring (0, 1).toUpperCase(), box, juce::Justification::centred);
                }
            }
            g.setColour (theme::text);
            g.setFont (theme::font (13.0f, true));
            g.drawFittedText (sb.defaultName (pad), body.removeFromBottom (nameH).toNearestInt(), juce::Justification::centred, 1, 0.8f);
        }
        else
        {
            g.setColour (juce::Colours::white);
            g.setFont (theme::font (13.0f, true));
            g.drawFittedText (sb.defaultName (pad), body.removeFromBottom (nameH).toNearestInt(), juce::Justification::centred, 1, 0.8f);
        }

        // Footer: length (or loading / error) at the left, shortcut and MIDI as tags at the right.
        float right = foot.getRight();
        auto tag = [&] (const juce::String& text, bool midi)
        {
            const float w = chipWidth (text, 10.0f);
            if (right - w < foot.getX() + 34.0f) return;
            auto c = juce::Rectangle<float> (right - w, foot.getCentreY() - 8.0f, w, 16.0f);
            if (midi) drawChip (g, c, text, theme::learn.withAlpha (0.14f), theme::learn.withAlpha (0.35f), theme::learn, 10.0f);
            else      drawChip (g, c, text, juce::Colours::black.withAlpha (0.3f), theme::outline, theme::textDim, 10.0f);
            right -= w + 4.0f;
        };
        const auto mappings = view.ctx.midi.getMappingsFor (&param);
        if (! mappings.empty()) tag (midiText (mappings.front(), true), true);
        if (const auto key = view.ctx.hotkeys.getKeyFor (&param); key.isValid()) tag (keyText (key), false);
        juce::String left;
        if (p.loading) left = "loading...";
        else if (p.error.isNotEmpty()) left = p.error;
        else if (! p.isEmpty()) left = formatSeconds (sb.trimEnd (pad) - sb.trimStart (pad));
        g.setFont (theme::font (11.0f));
        g.setColour (p.error.isNotEmpty() ? theme::warn : img.isValid() ? juce::Colours::white.withAlpha (0.7f) : theme::textFaint);
        g.drawText (left, foot.withRight (right), juce::Justification::centredLeft, true);

        if (sel)
        {
            g.setColour (col.withAlpha (0.9f));
            g.drawRoundedRectangle (r.reduced (0.5f), radius, 1.5f);
        }
    }

    void mouseEnter (const juce::MouseEvent&) override { hover = true; repaint(); }
    void mouseExit (const juce::MouseEvent&) override  { hover = false; repaint(); }
    void mouseDoubleClick (const juce::MouseEvent&) override {}

private:
    void press (const juce::MouseEvent&) override
    {
        dragging = false;
        view.select (pad);
        if (view.ctx.engine.soundboard.pads[(size_t) pad].isEmpty()) { view.chooseFile (pad); return; }
        param.set (1.0f);   // the audio thread plays it and puts the trigger back
    }
    void drag (const juce::MouseEvent& e) override
    {
        const auto& p = view.ctx.engine.soundboard.pads[(size_t) pad];
        if (p.isEmpty() && p.name.isEmpty()) return;
        const auto at = view.getLocalPoint (this, e.getPosition());
        if (! dragging)
        {
            if (e.getDistanceFromDragStart() < 6) return;
            dragging = true;
            view.ctx.engine.soundboard.stopNow (pad);   // the press played it; moving it should not
            view.startPadDrag (*this, at);
        }
        view.movePadDrag (at);
    }
    void release (const juce::MouseEvent&) override
    {
        if (! dragging) return;
        dragging = false;
        view.endPadDrag (true);
    }

    SoundboardView& view;
    bool hover = false, dragging = false;
};

//==============================================================================
/** Pages above the grid: click = show, double-click / right-click = rename. */
class SoundboardView::PageTabs final : public juce::Component
{
public:
    explicit PageTabs (SoundboardView& v) : view (v) {}
    void paint (juce::Graphics& g) override
    {
        auto& sb = view.ctx.engine.soundboard;
        for (int k = 0; k < kSbPages; ++k)
        {
            auto r = tab (k).toFloat();
            const bool on = sb.page == k;
            if (on || hoverTab == k)
            {
                g.setColour (on ? theme::panel2 : theme::panel);
                g.fillRoundedRectangle (r, 6.0f);
            }
            int used = 0;
            for (int i = 0; i < kSbPagePads; ++i) used += sb.pads[(size_t) (k * kSbPagePads + i)].isEmpty() ? 0 : 1;
            g.setColour (on ? theme::text : used > 0 ? theme::textDim : theme::textFaint);
            g.setFont (theme::font (13.0f, on));
            g.drawText (sb.pageNames[(size_t) k], r.toNearestInt().reduced (4, 0), juce::Justification::centred, true);
        }
    }
    juce::Rectangle<int> tab (int k) const
    {
        const int w = getWidth() / kSbPages;
        return { k * w, 0, w - 4, getHeight() };
    }
    int tabAt (juce::Point<int> p) const
    {
        for (int k = 0; k < kSbPages; ++k) if (tab (k).contains (p)) return k;
        return -1;
    }
    void mouseMove (const juce::MouseEvent& e) override { const int t = tabAt (e.getPosition()); if (t != hoverTab) { hoverTab = t; repaint(); } }
    void mouseExit (const juce::MouseEvent&) override   { hoverTab = -1; repaint(); }
    void mouseDown (const juce::MouseEvent& e) override
    {
        const int k = tabAt (e.getPosition());
        if (k < 0) return;
        if (e.mods.isPopupMenu()) { rename (k); return; }
        auto& sb = view.ctx.engine.soundboard;
        if (sb.page != k)
        {
            sb.page = k;
            view.rebuildPads();
            view.select (k * kSbPagePads);
            repaint();
        }
    }
    void mouseDoubleClick (const juce::MouseEvent& e) override { if (const int k = tabAt (e.getPosition()); k >= 0) rename (k); }

private:
    void rename (int k)
    {
        editor = std::make_unique<juce::TextEditor>();
        editor->setFont (theme::font (13.0f));
        editor->setText (view.ctx.engine.soundboard.pageNames[(size_t) k], false);
        editor->setJustification (juce::Justification::centred);
        editor->setColour (juce::TextEditor::backgroundColourId, theme::panel2);
        editor->setColour (juce::TextEditor::outlineColourId, theme::accentIn);
        editor->setColour (juce::TextEditor::textColourId, theme::text);
        addAndMakeVisible (*editor);
        editor->setBounds (tab (k));
        editor->selectAll();
        editor->grabKeyboardFocus();
        auto done = [this, k] (bool apply)
        {
            if (editor == nullptr) return;
            const auto text = editor->getText().trim();
            auto& sb = view.ctx.engine.soundboard;
            if (apply && text.isNotEmpty() && text != sb.pageNames[(size_t) k]) { sb.pageNames[(size_t) k] = text; sb.touched(); }
            juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<PageTabs> (this)] { if (safe != nullptr) { safe->editor.reset(); safe->repaint(); } });
        };
        editor->onReturnKey = [done] { done (true); };
        editor->onFocusLost = [done] { done (true); };
        editor->onEscapeKey = [done] { done (false); };
    }
    SoundboardView& view;
    int hoverTab = -1;
    std::unique_ptr<juce::TextEditor> editor;
};

//==============================================================================
/** The pad's sound with its trim: drag the handles (or the dimmed ends) to cut the start / end, double-click a
    handle = automatic again (the silence before / after the sound cut away). Shows where it plays. */
class SoundboardView::TrimWave final : public juce::Component, public juce::SettableTooltipClient
{
public:
    TrimWave (SoundboardView& v, int index) : view (v), pad (index)
    {
        setTooltip ("Drag the handles to cut the start or the end. Silence before and after the sound is cut "
                    "automatically; double-click a handle to go back to that.");
        update();
    }

    void update()
    {
        auto& sb = view.ctx.engine.soundboard;
        const auto* s = sb.sampleOf (pad);
        peaks.clear();
        seconds = sb.pads[(size_t) pad].info.seconds;
        if (s == nullptr || s->length == 0) { repaint(); return; }
        const int n = 240;
        peaks.assign ((size_t) n, 0.0f);
        for (int i = 0; i < n; ++i)
        {
            const int a = (int) ((int64_t) s->length * i / n), b = (int) ((int64_t) s->length * (i + 1) / n);
            float m = 0.0f;
            for (int k = a; k < b; ++k) m = juce::jmax (m, std::abs (s->l[(size_t) k]), std::abs (s->r[(size_t) k]));
            peaks[(size_t) i] = m;
        }
        float top = 0.0f;
        for (auto p : peaks) top = juce::jmax (top, p);
        norm = top > 0.0f ? 1.0f / top : 1.0f;   // drawn full height: the level is AUTO's job, the trim needs the shape
        repaint();
    }

    void paint (juce::Graphics& g) override
    {
        auto& sb = view.ctx.engine.soundboard;
        const auto& p = sb.pads[(size_t) pad];
        auto r = getLocalBounds().toFloat();
        g.setColour (theme::panel2);
        g.fillRoundedRectangle (r, 6.0f);
        if (peaks.empty())
        {
            g.setColour (p.error.isNotEmpty() ? theme::warn : theme::textFaint);
            g.setFont (theme::font (12.0f));
            g.drawText (p.loading ? juce::String ("Loading...") : p.error.isNotEmpty() ? p.error : juce::String ("No sound"),
                        getLocalBounds(), juce::Justification::centred);
            return;
        }
        const auto col = padColour (p);
        auto w = wave();
        const float mid = w.getCentreY(), half = w.getHeight() * 0.5f;
        const float x0 = xOf (sb.trimStart (pad)), x1 = xOf (sb.trimEnd (pad));
        const float bw = w.getWidth() / (float) peaks.size();
        for (int i = 0; i < (int) peaks.size(); ++i)
        {
            const float x = w.getX() + bw * (float) i;
            const bool inside = x + bw > x0 && x < x1;
            const float a = juce::jmin (1.0f, peaks[(size_t) i] * norm) * half;
            g.setColour (inside ? col.withAlpha (0.85f) : theme::textFaint.withAlpha (0.5f));
            g.fillRect (x, mid - a, juce::jmax (1.0f, bw - 0.6f), juce::jmax (1.0f, a * 2.0f));
        }
        // Cut-away parts dimmed, handles at the cuts.
        g.setColour (theme::bg.withAlpha (0.45f));
        g.fillRect (juce::Rectangle<float> (w.getX(), r.getY(), x0 - w.getX(), r.getHeight()));
        g.fillRect (juce::Rectangle<float> (x1, r.getY(), w.getRight() - x1, r.getHeight()));
        for (int h = 0; h < 2; ++h)
        {
            const float x = h == 0 ? x0 : x1;
            const bool hot = hoverHandle == h || dragHandle == h;
            const bool manual = h == 0 ? p.trimIn >= 0.0 : p.trimOut >= 0.0;
            g.setColour (hot ? theme::text : manual ? col : theme::textDim);
            g.fillRect (x - 1.0f, r.getY() + 2.0f, 2.0f, r.getHeight() - 4.0f);
            auto grip = juce::Rectangle<float> (h == 0 ? x : x - 8.0f, r.getY() + 2.0f, 8.0f, 12.0f);
            g.fillRoundedRectangle (grip, 2.0f);
        }
        if (const float pr = sb.progress (pad); pr >= 0.0f)
        {
            g.setColour (theme::text);
            g.fillRect (x0 + (x1 - x0) * pr, r.getY() + 3.0f, 1.5f, r.getHeight() - 6.0f);
        }
    }

    void mouseMove (const juce::MouseEvent& e) override
    {
        const int h = handleAt (e.position.x);
        if (h != hoverHandle) { hoverHandle = h; repaint(); }
        setMouseCursor (h >= 0 ? juce::MouseCursor::LeftRightResizeCursor : juce::MouseCursor::NormalCursor);
    }
    void mouseExit (const juce::MouseEvent&) override { hoverHandle = -1; repaint(); }
    void mouseDown (const juce::MouseEvent& e) override
    {
        if (peaks.empty()) return;
        if (e.mods.isPopupMenu())
        {
            juce::PopupMenu m;
            auto& sb = view.ctx.engine.soundboard;
            m.addItem ("Cut silence automatically", [this, &sb] { sb.setTrim (pad, -1.0, -1.0); view.select (pad); });
            m.addItem ("Whole file", [this, &sb] { sb.setTrim (pad, 0.0, sb.pads[(size_t) pad].info.seconds); view.select (pad); });
            m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (this));
            return;
        }
        // The nearest cut follows the mouse (a click anywhere moves it there).
        auto& sb = view.ctx.engine.soundboard;
        const float x0 = xOf (sb.trimStart (pad)), x1 = xOf (sb.trimEnd (pad));
        dragHandle = std::abs (e.position.x - x0) <= std::abs (e.position.x - x1) ? 0 : 1;
        mouseDrag (e);
    }
    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (dragHandle < 0) return;
        auto& sb = view.ctx.engine.soundboard;
        const double t = juce::jlimit (0.0, seconds, timeOf (e.position.x));
        const double in = sb.trimStart (pad), out = sb.trimEnd (pad);
        const double minLen = juce::jmin (0.05, seconds);
        const auto& p = sb.pads[(size_t) pad];
        if (dragHandle == 0) sb.setTrim (pad, juce::jmax (0.0, juce::jmin (t, out - minLen)), p.trimOut);   // the other cut stays (auto or not)
        else                 sb.setTrim (pad, p.trimIn, juce::jmin (seconds, juce::jmax (t, in + minLen)));
        changed();
    }
    void mouseUp (const juce::MouseEvent&) override { dragHandle = -1; repaint(); }
    void mouseDoubleClick (const juce::MouseEvent& e) override
    {
        auto& sb = view.ctx.engine.soundboard;
        const auto& p = sb.pads[(size_t) pad];
        const int h = handleAt (e.position.x);
        if (h == 0)      sb.setTrim (pad, -1.0, p.trimOut);
        else if (h == 1) sb.setTrim (pad, p.trimIn, -1.0);
        else             sb.setTrim (pad, -1.0, -1.0);
        changed();
    }

    std::function<void()> onChanged;

private:
    juce::Rectangle<float> wave() const { return getLocalBounds().toFloat().reduced (4.0f, 4.0f); }
    float xOf (double t) const { const auto w = wave(); return w.getX() + (float) (seconds > 0.0 ? t / seconds : 0.0) * w.getWidth(); }
    double timeOf (float x) const { const auto w = wave(); return (double) ((x - w.getX()) / w.getWidth()) * seconds; }
    int handleAt (float x) const
    {
        if (peaks.empty()) return -1;
        auto& sb = view.ctx.engine.soundboard;
        if (std::abs (x - xOf (sb.trimStart (pad))) < 7.0f) return 0;
        if (std::abs (x - xOf (sb.trimEnd (pad))) < 7.0f) return 1;
        return -1;
    }
    void changed() { repaint(); if (onChanged) onChanged(); }

    SoundboardView& view;
    const int pad;
    std::vector<float> peaks;
    float norm = 1.0f;
    double seconds = 0.0;
    int hoverHandle = -1, dragHandle = -1;
};

//==============================================================================
/** "Shortcut [Ctrl + 1] x" / "MIDI [Note C1 · Ch 10] x": what triggers the pad. Click = set again (waits for the
    key / the MIDI note), x = remove. */
class SoundboardView::TriggerRow final : public juce::Component, public juce::SettableTooltipClient
{
public:
    TriggerRow (SoundboardView& v, int index, bool isMidi) : view (v), pad (index), midi (isMidi)
    {
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
        setTooltip (midi ? "Click, then press a pad / key / button on your MIDI controller."
                         : "Click, then press the key. With Ctrl, Alt or an F key it also works while another app (a game) has the focus.");
    }

    Param& param() const { return *view.ctx.engine.soundboard.play[(size_t) pad]; }
    bool waiting() const
    {
        return midi ? view.ctx.midi.getArmedParam() == &param() : view.capturingPad() == pad;
    }
    juce::String value() const
    {
        if (midi)
        {
            const auto m = view.ctx.midi.getMappingsFor (&param());
            return m.empty() ? juce::String() : midiText (m.front(), false);
        }
        const auto k = view.ctx.hotkeys.getKeyFor (&param());
        return k.isValid() ? keyText (k) : juce::String();
    }

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        const auto icon = r.removeFromLeft (22.0f).withSizeKeepingCentre (18.0f, 18.0f);
        if (midi) drawMidiIcon (g, icon, theme::textDim);
        else      drawKeyboardIcon (g, icon, theme::textDim);
        r.removeFromLeft (8.0f);
        g.setColour (theme::textDim);
        g.setFont (theme::font (12.5f));
        g.drawText (midi ? "MIDI" : "Shortcut", r.removeFromLeft (64.0f), juce::Justification::centredLeft);

        chip = r.reduced (0.0f, 3.0f);
        const auto v = value();
        if (waiting())
        {
            const float pulse = 0.55f + 0.45f * std::sin ((float) juce::Time::getMillisecondCounter() * 0.008f);
            drawChip (g, chip, midi ? "Waiting for MIDI..." : "Press a key...", theme::learn.withAlpha (0.12f * pulse + 0.05f),
                      theme::learn.withAlpha (pulse), theme::learn, 12.0f);
            return;
        }
        if (v.isEmpty())
        {
            drawChip (g, chip, midi ? "Learn" : "Set", hover ? theme::raised : juce::Colours::transparentBlack,
                      theme::outline, theme::textDim, 12.0f);
            return;
        }
        const bool ink = midi;
        drawChip (g, chip, v, ink ? theme::learn.withAlpha (0.12f) : theme::raised, ink ? theme::learn.withAlpha (0.4f) : theme::outline,
                  ink ? theme::learn : theme::text, 12.5f);
        if (hover)
        {
            cross = chip.removeFromRight (chip.getHeight()).reduced (6.0f);
            g.setColour (hoverCross ? theme::mute : theme::textDim);
            g.drawLine (cross.getX(), cross.getY(), cross.getRight(), cross.getBottom(), 1.5f);
            g.drawLine (cross.getRight(), cross.getY(), cross.getX(), cross.getBottom(), 1.5f);
            cross = cross.expanded (5.0f);
        }
        else
            cross = {};
    }
    void mouseEnter (const juce::MouseEvent&) override { hover = true; repaint(); }
    void mouseExit (const juce::MouseEvent&) override  { hover = hoverCross = false; repaint(); }
    void mouseMove (const juce::MouseEvent& e) override
    {
        const bool c = cross.contains (e.position);
        if (c != hoverCross) { hoverCross = c; repaint(); }
    }
    void mouseDown (const juce::MouseEvent& e) override
    {
        auto& ctx = view.ctx;
        if (cross.contains (e.position) && value().isNotEmpty())
        {
            if (midi) ctx.midi.removeMappingsFor (&param());
            else      ctx.hotkeys.remove (&param());
            view.select (pad);
            return;
        }
        if (! chip.contains (e.position)) return;
        if (waiting())
        {
            if (midi) ctx.midi.cancelLearn();
            else      view.cancelCapture();
        }
        else if (midi) ctx.midi.armParam (&param());
        else           view.captureShortcut (pad);
        repaint();
    }

private:
    SoundboardView& view;
    const int pad;
    const bool midi;
    bool hover = false, hoverCross = false;
    mutable juce::Rectangle<float> chip, cross;
};

//==============================================================================
/** Settings of the selected pad (inside a viewport: Inspector). */
class SoundboardView::Body final : public juce::Component
{
public:
    explicit Body (SoundboardView& v) : view (v) {}

    void show (int index)
    {
        pad = index;
        removeAllChildren();
        auto& ctx = view.ctx;
        auto& sb = ctx.engine.soundboard;
        const auto& p = sb.pads[(size_t) pad];

        name = std::make_unique<juce::TextEditor>();
        name->setFont (theme::font (14.0f));
        name->setText (p.name, false);
        name->setColour (juce::TextEditor::backgroundColourId, theme::panel2);
        name->setColour (juce::TextEditor::outlineColourId, theme::outline);
        name->setColour (juce::TextEditor::focusedOutlineColourId, theme::accentIn);
        name->setColour (juce::TextEditor::textColourId, theme::text);
        name->setIndents (8, 6);
        name->onTextChange = [this]
        {
            auto& sbd = view.ctx.engine.soundboard;
            sbd.pads[(size_t) pad].name = name->getText();
            sbd.touched();
            repaintPad();
            repaint (titleArea);
        };
        name->onReturnKey = [this] { view.grabKeyboardFocus(); };
        addAndMakeVisible (*name);

        picture = makeButton ("Picture...", [this] { choosePicture(); });
        addAndMakeVisible (*picture);
        chooseSound = makeButton ("Choose sound...", [this] { view.chooseFile (pad); });
        addAndMakeVisible (*chooseSound);
        trim = std::make_unique<TrimWave> (view, pad);
        trim->onChanged = [this] { repaintPad(); };
        addAndMakeVisible (*trim);

        autoLvl = std::make_unique<Toggle> (ctx, *sb.autoLevel[(size_t) pad], "AUTO", theme::accentIn);
        autoLvl->tooltipText = [this]
        {
            auto& sbd = view.ctx.engine.soundboard;
            const auto& pd = sbd.pads[(size_t) pad];
            juce::String t = "Auto: every sound equally loud (" + juce::String ((int) sb::kTargetLufs) + " LUFS), its peaks no higher than "
                             + juce::String ((int) sb::kCeilingDb) + " dB. Off: the knob sets the level.";
            if (! pd.isEmpty() && pd.info.seconds > 0.0 && pd.info.lufs > -70.0f)
                t << "\n\nThis sound: " << juce::String (pd.info.lufs, 1) << " LUFS, peak " << juce::String (pd.info.peakDb, 1)
                  << " dB, auto " << (sbd.autoGainDb (pad) >= 0.0f ? "+" : "") << juce::String (sbd.autoGainDb (pad), 1) << " dB";
            return t;
        };
        addAndMakeVisible (*autoLvl);
        level = std::make_unique<Fader> (ctx, *sb.gain[(size_t) pad], theme::accentIn);
        level->horizontal = true;
        level->setTooltip ("Level of this sound when AUTO is off");
        addAndMakeVisible (*level);

        keyRow = std::make_unique<TriggerRow> (view, pad, false);
        addAndMakeVisible (*keyRow);
        midiRow = std::make_unique<TriggerRow> (view, pad, true);
        addAndMakeVisible (*midiRow);

        press = std::make_unique<ChoiceSegments> (ctx, *sb.press[(size_t) pad], theme::accentIn,
                                                  juce::StringArray { "DEFAULT", "PLAY/STOP", "RESTART", "OVERLAP" });
        press->setTooltip ("What pressing this pad does. Default: the setting at the bottom of the window.");
        addChildComponent (*press);
        outs.clear();
        for (int b = 0; b < kMaxBuses; ++b)
        {
            if (! ctx.engine.isBusActive (b)) continue;
            auto t = std::make_unique<OutChip> (*this, b);
            addChildComponent (*t);
            outs.push_back (std::move (t));
        }
        clear = makeButton ("Clear pad", [this] { view.askClear (pad); });
        addAndMakeVisible (*clear);

        refresh();
        resized();
        repaint();
    }

    /** Pad state changed elsewhere (loaded, renamed by undo): texts, waveform, enabled states. */
    void refresh()
    {
        if (pad < 0 || name == nullptr) return;
        auto& sb = view.ctx.engine.soundboard;
        const auto& p = sb.pads[(size_t) pad];
        if (! name->hasKeyboardFocus (true) && name->getText() != p.name) name->setText (p.name, false);
        name->setTextToShowWhenEmpty (p.file.getFileNameWithoutExtension().isNotEmpty() ? p.file.getFileNameWithoutExtension() : juce::String ("Name"), theme::textFaint);
        chooseSound->setText (p.isEmpty() ? "Choose sound..." : "Replace sound...");
        picture->setText (p.image == juce::File() ? "Picture..." : "Remove picture");
        level->setAlpha (sb.autoLevel[(size_t) pad]->isOn() ? 0.45f : 1.0f);
        clear->setEnabled (! p.isEmpty() || p.name.isNotEmpty());
        const bool loaded = sb.sampleOf (pad) != nullptr && ! p.loading;
        if (loaded != waveLoaded || p.file != waveFile) { waveLoaded = loaded; waveFile = p.file; trim->update(); }
        repaint();
    }

    void paint (juce::Graphics& g) override
    {
        if (pad < 0) return;
        auto& sb = view.ctx.engine.soundboard;
        const auto& p = sb.pads[(size_t) pad];
        const auto col = padColour (p);

        g.setColour (theme::text);
        g.setFont (theme::font (15.0f, true));
        g.drawText (p.isEmpty() && p.name.isEmpty() ? juce::String ("Empty pad") : sb.defaultName (pad), titleArea, juce::Justification::centredLeft, true);

        drawCaption (g, "Name", capName);
        drawCaption (g, "Look", capColour);
        for (int k = 0; k < (int) palette().size(); ++k)
        {
            auto r = swatch (k).toFloat();
            g.setColour (palette()[(size_t) k]);
            g.fillRoundedRectangle (r, 5.0f);
            if ((p.colour == 0 && k == 0) || p.colour == palette()[(size_t) k].getARGB())
            {
                g.setColour (theme::text);
                g.drawRoundedRectangle (r.expanded (2.5f), 6.5f, 1.5f);
            }
        }
        for (int k = 0; k <= (int) symbols().size(); ++k)
        {
            auto r = iconCell (k).toFloat();
            const juce::String id = k == 0 ? juce::String() : juce::String (symbols()[(size_t) (k - 1)].id);
            const bool on = p.icon == id;
            g.setColour (on ? col.withAlpha (0.2f) : hoverIcon == k ? theme::raised : theme::panel2);
            g.fillRoundedRectangle (r, 5.0f);
            if (k == 0)
            {
                g.setColour (on ? col : theme::textDim);
                g.setFont (theme::font (11.0f, true));
                g.drawText ("Aa", r, juce::Justification::centred);
            }
            else
                drawSymbol (g, id, r.reduced (r.getWidth() * 0.2f), on ? col : theme::textDim);
        }

        drawCaption (g, "Sound", capSound);
        if (! p.isEmpty() && p.info.seconds > 0.0)
        {
            g.setFont (theme::font (11.5f));
            g.setColour (theme::textFaint);
            g.drawText (formatSeconds (sb.trimStart (pad)) + juce::String::fromUTF8 (" \xe2\x80\x93 ") + formatSeconds (sb.trimEnd (pad)),
                        capSound, juce::Justification::centredRight);
        }
        drawCaption (g, "Level", capLevel);
        drawCaption (g, "Trigger", capTrigger);

        // ADVANCED: a fold-out header.
        g.setColour (theme::outline.withAlpha (0.6f));
        g.fillRect (advHeader.withHeight (1));
        g.setColour (hoverAdv ? theme::textDim : theme::textFaint);
        g.setFont (theme::font (10.5f, true));
        g.drawText ("ADVANCED", advHeader.withTrimmedLeft (16), juce::Justification::centredLeft);
        juce::Path tri;
        const auto c = juce::Point<float> ((float) advHeader.getX() + 5.0f, (float) advHeader.getCentreY() + 1.0f);
        if (gAdvancedOpen) tri.addTriangle (c.x - 4.0f, c.y - 2.5f, c.x + 4.0f, c.y - 2.5f, c.x, c.y + 2.5f);
        else               tri.addTriangle (c.x - 2.5f, c.y - 4.0f, c.x - 2.5f, c.y + 4.0f, c.x + 2.5f, c.y);
        g.fillPath (tri);
        if (gAdvancedOpen)
        {
            drawCaption (g, "On press", capPress);
            drawCaption (g, "Plays on (instead of the soundboard's output)", capOut);
        }
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced (14, 12);
        r.setHeight (4000);
        titleArea = r.removeFromTop (24);
        r.removeFromTop (10);
        capName = r.removeFromTop (16);
        if (name != nullptr) name->setBounds (r.removeFromTop (30));
        r.removeFromTop (14);
        capColour = r.removeFromTop (16);
        r.removeFromTop (2);
        swatchRow = r.removeFromTop (24);
        r.removeFromTop (8);
        const int cells = (int) symbols().size() + 1, perRow = 8;
        iconCellSize = (r.getWidth() - (perRow - 1) * 4) / perRow;
        iconGrid = r.removeFromTop (((cells + perRow - 1) / perRow) * (iconCellSize + 4));
        r.removeFromTop (4);
        if (picture != nullptr) picture->setBounds (r.removeFromTop (28));
        r.removeFromTop (14);
        capSound = r.removeFromTop (16);
        r.removeFromTop (2);
        if (trim != nullptr) trim->setBounds (r.removeFromTop (64));
        r.removeFromTop (6);
        if (chooseSound != nullptr) chooseSound->setBounds (r.removeFromTop (28));
        r.removeFromTop (14);
        capLevel = r.removeFromTop (16);
        {
            auto row = r.removeFromTop (46);
            if (autoLvl != nullptr) autoLvl->setBounds (row.removeFromLeft (64).withSizeKeepingCentre (64, 28).translated (0, -4));
            row.removeFromLeft (6);
            if (level != nullptr) level->setBounds (row);   // the rest of the row
        }
        r.removeFromTop (12);
        capTrigger = r.removeFromTop (16);
        r.removeFromTop (2);
        if (keyRow != nullptr) keyRow->setBounds (r.removeFromTop (32));
        r.removeFromTop (4);
        if (midiRow != nullptr) midiRow->setBounds (r.removeFromTop (32));
        r.removeFromTop (16);
        advHeader = r.removeFromTop (26);
        const bool adv = gAdvancedOpen;
        if (press != nullptr) press->setVisible (adv);
        for (auto& o : outs) o->setVisible (adv);
        if (adv)
        {
            r.removeFromTop (4);
            capPress = r.removeFromTop (16);
            r.removeFromTop (2);
            if (press != nullptr) press->setBounds (r.removeFromTop (28));
            r.removeFromTop (12);
            capOut = r.removeFromTop (16);
            r.removeFromTop (2);
            auto row = r.removeFromTop (26);
            int x = row.getX(), y = row.getY();
            for (auto& o : outs)
            {
                if (x + 40 > row.getRight()) { x = row.getX(); y += 30; r.removeFromTop (30); }
                o->setBounds (x, y, 40, 26);
                x += 44;
            }
        }
        r.removeFromTop (18);
        if (clear != nullptr) clear->setBounds (r.removeFromTop (28));
        contentBottom = r.getY() + 12;
    }

    void mouseMove (const juce::MouseEvent& e) override
    {
        int h = -1;
        for (int k = 0; k <= (int) symbols().size(); ++k) if (iconCell (k).contains (e.getPosition())) h = k;
        if (h != hoverIcon) { hoverIcon = h; repaint (iconGrid); }
        const bool a = advHeader.contains (e.getPosition());
        if (a != hoverAdv) { hoverAdv = a; repaint (advHeader); }
        setMouseCursor (h >= 0 || a ? juce::MouseCursor::PointingHandCursor : juce::MouseCursor::NormalCursor);
    }
    void mouseExit (const juce::MouseEvent&) override { hoverIcon = -1; hoverAdv = false; repaint(); }
    void mouseDown (const juce::MouseEvent& e) override
    {
        if (pad < 0) return;
        auto& sb = view.ctx.engine.soundboard;
        auto& p = sb.pads[(size_t) pad];
        if (advHeader.contains (e.getPosition()))
        {
            gAdvancedOpen = ! gAdvancedOpen;
            if (onHeightChanged) onHeightChanged();
            return;
        }
        for (int k = 0; k < (int) palette().size(); ++k)
            if (swatch (k).expanded (2).contains (e.getPosition()))
            {
                p.colour = k == 0 ? 0u : palette()[(size_t) k].getARGB();
                sb.touched();
                repaint();
                repaintPad();
                return;
            }
        for (int k = 0; k <= (int) symbols().size(); ++k)
            if (iconCell (k).contains (e.getPosition()))
            {
                p.icon = k == 0 ? juce::String() : juce::String (symbols()[(size_t) (k - 1)].id);
                sb.touched();
                repaint();
                repaintPad();
                return;
            }
    }

    void repaintTriggers() { if (keyRow != nullptr) keyRow->repaint(); if (midiRow != nullptr) midiRow->repaint(); }
    void repaintWave()     { if (trim != nullptr) trim->repaint(); }

    int pad = -1;
    int contentBottom = 600;
    std::function<void()> onHeightChanged;

private:
    /** Output of a pad of its own (not a parameter: a bit mask of the pad, saved with it). */
    class OutChip final : public juce::Component, public juce::SettableTooltipClient
    {
    public:
        OutChip (Body& o, int b) : owner (o), bus (b)
        {
            setMouseCursor (juce::MouseCursor::PointingHandCursor);
            setTooltip ("Play this pad on " + owner.view.ctx.engine.channelName (kMaxInputs + bus)
                        + " instead of the soundboard's output. None lit: the soundboard's output.");
        }
        void paint (juce::Graphics& g) override
        {
            const auto& p = owner.view.ctx.engine.soundboard.pads[(size_t) owner.pad];
            const bool on = (p.ownOut & (1u << bus)) != 0;
            const auto c = theme::busColour (bus);
            auto r = getLocalBounds().toFloat().reduced (0.5f);
            g.setColour (on ? c.withAlpha (0.18f) : hover ? theme::raised : theme::panel2);
            g.fillRoundedRectangle (r, 5.0f);
            if (on) { g.setColour (c.withAlpha (0.6f)); g.drawRoundedRectangle (r, 5.0f, 1.0f); }
            g.setColour (on ? c : theme::textDim);
            g.setFont (theme::font (12.0f, true));
            g.drawText (busLabel (bus), getLocalBounds(), juce::Justification::centred);
        }
        void mouseEnter (const juce::MouseEvent&) override { hover = true; repaint(); }
        void mouseExit (const juce::MouseEvent&) override  { hover = false; repaint(); }
        void mouseDown (const juce::MouseEvent&) override
        {
            auto& sb = owner.view.ctx.engine.soundboard;
            sb.setOwnOut (owner.pad, sb.pads[(size_t) owner.pad].ownOut ^ (1u << bus));
            for (auto& o : owner.outs) o->repaint();
        }
    private:
        Body& owner;
        const int bus;
        bool hover = false;
    };

    void repaintPad()
    {
        for (auto& p : view.pads) if (p->pad == pad) p->repaint();
    }

    void choosePicture()
    {
        auto& sb = view.ctx.engine.soundboard;
        if (sb.pads[(size_t) pad].image != juce::File())
        {
            sb.setImage (pad, juce::File());
            refresh();
            repaintPad();
            return;
        }
        chooser = std::make_unique<juce::FileChooser> ("Picture for the pad", juce::File(), "*.png;*.jpg;*.jpeg;*.gif;*.bmp");
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                              [this, safe = juce::Component::SafePointer<Body> (this)] (const juce::FileChooser& fc)
        {
            if (safe == nullptr || fc.getResult() == juce::File()) return;
            auto& sbd = view.ctx.engine.soundboard;
            sbd.setImage (pad, fc.getResult());   // copied into the library
            refresh();
            repaintPad();
        });
    }

    juce::Rectangle<int> swatch (int k) const
    {
        const int n = (int) palette().size();
        const int w = juce::jmin (22, (swatchRow.getWidth() - (n - 1) * 6) / n);
        return { swatchRow.getX() + k * (w + 6), swatchRow.getY() + 1, w, w };
    }
    juce::Rectangle<int> iconCell (int k) const
    {
        const int perRow = 8;
        return { iconGrid.getX() + (k % perRow) * (iconCellSize + 4), iconGrid.getY() + (k / perRow) * (iconCellSize + 4), iconCellSize, iconCellSize };
    }

    SoundboardView& view;
    std::unique_ptr<juce::TextEditor> name;
    std::unique_ptr<dialog::ActionButton> chooseSound, picture, clear;
    std::unique_ptr<TrimWave> trim;
    std::unique_ptr<Toggle> autoLvl;
    std::unique_ptr<Fader> level;
    std::unique_ptr<TriggerRow> keyRow, midiRow;
    std::unique_ptr<ChoiceSegments> press;
    std::vector<std::unique_ptr<OutChip>> outs;
    std::unique_ptr<juce::FileChooser> chooser;
    juce::File waveFile;
    bool waveLoaded = false, hoverAdv = false;
    int hoverIcon = -1, iconCellSize = 24;
    juce::Rectangle<int> titleArea, capName, capColour, swatchRow, iconGrid, capSound, capLevel, capTrigger, advHeader, capPress, capOut;
};

/** The pad settings in a viewport (they scroll when the window is low). */
class SoundboardView::Inspector final : public juce::Component
{
public:
    explicit Inspector (SoundboardView& v) : body (v)
    {
        viewport.setViewedComponent (&body, false);
        viewport.setScrollBarsShown (true, false);
        viewport.setScrollBarThickness (8);
        addAndMakeVisible (viewport);
        body.onHeightChanged = [this] { resized(); body.repaint(); };
    }
    void show (int pad) { body.show (pad); resized(); }
    void refresh() { body.refresh(); }
    void paint (juce::Graphics& g) override
    {
        g.fillAll (theme::panel);
        g.setColour (theme::bg.withAlpha (0.5f));
        g.fillRect (0, 0, 1, getHeight());
    }
    void resized() override
    {
        viewport.setBounds (getLocalBounds().withTrimmedLeft (1));
        const int w = viewport.getWidth() - (needsScroll ? viewport.getScrollBarThickness() : 0);
        body.setSize (w, 4000);              // lays out, then shrinks to what it uses
        body.setSize (w, body.contentBottom);
        const bool scroll = body.contentBottom > viewport.getHeight();
        if (scroll != needsScroll) { needsScroll = scroll; resized(); }
    }
    Body body;

private:
    juce::Viewport viewport;
    bool needsScroll = false;
};

//==============================================================================
/** "5 × 4": the grid of a page; click = columns / rows to set. */
class GridButton final : public juce::Component, public juce::SettableTooltipClient
{
public:
    explicit GridButton (Soundboard& s) : sb (s)
    {
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
        setTooltip ("Pads per page (columns x rows, up to 64)");
    }
    std::function<void()> onChanged;
    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat().reduced (0.5f);
        g.setColour (hover ? theme::raised : theme::panel2);
        g.fillRoundedRectangle (r, 6.0f);
        auto icon = r.removeFromLeft (r.getHeight()).reduced (9.0f);
        g.setColour (theme::textFaint);
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 3; ++x)
                g.fillRoundedRectangle (icon.getX() + x * icon.getWidth() / 3.0f, icon.getY() + y * icon.getHeight() / 3.0f,
                                        icon.getWidth() / 3.0f - 1.5f, icon.getHeight() / 3.0f - 1.5f, 1.0f);
        g.setColour (theme::textDim);
        g.setFont (theme::font (12.5f, true));
        g.drawText (juce::String (sb.cols) + juce::String::fromUTF8 (" \xc3\x97 ") + juce::String (sb.rows), r.toNearestInt(), juce::Justification::centredLeft);
    }
    void mouseEnter (const juce::MouseEvent&) override { hover = true; repaint(); }
    void mouseExit (const juce::MouseEvent&) override  { hover = false; repaint(); }
    void mouseDown (const juce::MouseEvent&) override
    {
        auto editor = std::make_unique<Editor> (*this);
        editor->setSize (200, 96);
        juce::CallOutBox::launchAsynchronously (std::move (editor), getScreenBounds(), nullptr);
    }
    void set (int c, int r)
    {
        c = juce::jlimit (1, 16, c);
        r = juce::jlimit (1, 16, r);
        if (c * r > kSbPagePads) return;
        if (c == sb.cols && r == sb.rows) return;
        sb.cols = c; sb.rows = r;
        sb.touched();
        repaint();
        if (onChanged) onChanged();
    }
    Soundboard& sb;

private:
    /** Two steppers: columns and rows. */
    class Editor final : public juce::Component
    {
    public:
        explicit Editor (GridButton& b) : owner (b) {}
        void paint (juce::Graphics& g) override
        {
            for (int k = 0; k < 2; ++k)
            {
                auto row = rowArea (k);
                g.setColour (theme::textDim);
                g.setFont (theme::font (13.0f));
                g.drawText (k == 0 ? "Columns" : "Rows", row.removeFromLeft (70), juce::Justification::centredLeft);
                const int v = k == 0 ? owner.sb.cols : owner.sb.rows;
                for (int s = 0; s < 2; ++s)
                {
                    auto btn = stepper (k, s).toFloat();
                    const bool ok = can (k, s);
                    g.setColour (theme::raised.withAlpha (ok ? 1.0f : 0.4f));
                    g.fillRoundedRectangle (btn, 5.0f);
                    g.setColour (ok ? theme::text : theme::textFaint);
                    g.setFont (theme::font (16.0f, true));
                    g.drawText (s == 0 ? "-" : "+", btn, juce::Justification::centred);
                }
                g.setColour (theme::text);
                g.setFont (theme::font (15.0f, true));
                g.drawText (juce::String (v), stepper (k, 0).withX (stepper (k, 0).getRight()).withRight (stepper (k, 1).getX()),
                            juce::Justification::centred);
            }
        }
        void mouseDown (const juce::MouseEvent& e) override
        {
            for (int k = 0; k < 2; ++k)
                for (int s = 0; s < 2; ++s)
                    if (stepper (k, s).contains (e.getPosition()) && can (k, s))
                    {
                        const int d = s == 0 ? -1 : 1;
                        owner.set (owner.sb.cols + (k == 0 ? d : 0), owner.sb.rows + (k == 1 ? d : 0));
                        repaint();
                    }
        }
    private:
        bool can (int k, int s) const
        {
            const int c = owner.sb.cols + (k == 0 ? (s == 0 ? -1 : 1) : 0), r = owner.sb.rows + (k == 1 ? (s == 0 ? -1 : 1) : 0);
            return c >= 1 && r >= 1 && c <= 16 && r <= 16 && c * r <= kSbPagePads;
        }
        juce::Rectangle<int> rowArea (int k) const { return getLocalBounds().reduced (12, 10).withHeight (34).translated (0, k * 40); }
        juce::Rectangle<int> stepper (int k, int s) const
        {
            auto row = rowArea (k);
            row.removeFromLeft (70);
            return s == 0 ? row.removeFromLeft (30).reduced (0, 2) : row.removeFromRight (30).reduced (0, 2);
        }
        GridButton& owner;
    };
    bool hover = false;
};

/** target = input channel: names the inputs that carry the soundboard, or offers to add one. */
class InputInfo final : public juce::Component
{
public:
    explicit InputInfo (UiContext& c) : ctx (c)
    {
        add = makeButton ("Add input channel", [this]
        {
            auto& e = ctx.engine;
            const int i = e.addInput();
            if (i < 0) { dialog::message (this, dialog::Kind::info, "No free input", "All 16 inputs are in use."); return; }
            e.inputs[(size_t) i].name = "Soundboard";
            IoTarget t;
            t.kind = IoTarget::Kind::Soundboard;
            e.setInputSource (i, t);
            update();
        });
        addChildComponent (*add);
        update();
    }
    void update()
    {
        juce::StringArray names;
        for (int i = 0; i < kMaxInputs; ++i)
            if (ctx.engine.isInputActive (i) && ctx.engine.inputs[(size_t) i].source.kind == IoTarget::Kind::Soundboard)
                names.add (channelCode (i) + " " + ctx.engine.channelName (i));
        text = names.joinIntoString (", ");
        add->setVisible (names.isEmpty());
        resized();
        repaint();
        if (auto* parent = getParentComponent()) parent->resized();   // its width follows the text
    }
    int idealWidth() const
    {
        return text.isEmpty() ? add->idealWidth() : juce::GlyphArrangement::getStringWidthInt (theme::font (12.5f, true), text) + 30;
    }
    void paint (juce::Graphics& g) override
    {
        if (text.isEmpty()) return;
        auto r = getLocalBounds().toFloat().reduced (0.5f, 2.0f);
        g.setColour (theme::accentIn.withAlpha (0.12f));
        g.fillRoundedRectangle (r, 6.0f);
        g.setColour (theme::accentIn.withAlpha (0.5f));
        g.drawRoundedRectangle (r, 6.0f, 1.0f);
        g.setColour (theme::accentIn);
        g.fillEllipse (r.getX() + 9.0f, r.getCentreY() - 3.0f, 6.0f, 6.0f);
        g.setFont (theme::font (12.5f, true));
        g.drawText (text, r.withTrimmedLeft (20.0f).toNearestInt(), juce::Justification::centredLeft, true);
    }
    void resized() override { add->setBounds (getLocalBounds()); }
private:
    UiContext& ctx;
    std::unique_ptr<dialog::ActionButton> add;
    juce::String text;
};

//==============================================================================
SoundboardView::SoundboardView (UiContext& c) : ctx (c), board (c.engine.soundboard)
{
    setWantsKeyboardFocus (true);
    selected = board.page * kSbPagePads;
    tabs = std::make_unique<PageTabs> (*this);
    addAndMakeVisible (*tabs);
    target = std::make_unique<ChoiceSegments> (ctx, *board.target, theme::accentIn, juce::StringArray { "OUTPUTS", "INPUT" });
    target->setTooltip ("Outputs: the soundboard plays straight on the outputs lit at the left.\n"
                        "Input: it plays on an input channel (source \"Soundboard\"), which routes it and can add effects.");
    addAndMakeVisible (*target);
    inspector = std::make_unique<Inspector> (*this);
    addAndMakeVisible (*inspector);
    stopAll = std::make_unique<Toggle> (ctx, *board.stop, "STOP ALL", theme::mute);
    stopAll->setTooltip ("Stops every sound (Esc in this window)");
    addAndMakeVisible (*stopAll);
    volume = std::make_unique<Fader> (ctx, *board.level, theme::accentIn);
    volume->horizontal = true;
    volume->setTooltip ("Volume of the whole soundboard");
    addAndMakeVisible (*volume);
    pressMode = std::make_unique<ChoiceSegments> (ctx, *board.pressMode, theme::accentIn, juce::StringArray { "PLAY / STOP", "RESTART", "OVERLAP" });
    pressMode->setTooltip ("What pressing a pad does (a pad can have its own setting under ADVANCED):\n"
                           "Play / stop: a second press stops it. Restart: every press plays from the start. "
                           "Overlap: every press plays another copy.");
    addAndMakeVisible (*pressMode);
    auto grid = std::make_unique<GridButton> (board);
    grid->onChanged = [this] { rebuildPads(); };
    gridButton = std::move (grid);
    addAndMakeVisible (*gridButton);
    inputInfo = std::make_unique<InputInfo> (ctx);
    addChildComponent (*inputInfo);

    board.onPadsChanged = [safe = juce::Component::SafePointer<SoundboardView> (this)]
    {
        if (safe == nullptr) return;
        for (auto& p : safe->pads) p->repaint();
        safe->inspector->refresh();
        safe->tabs->repaint();
    };
    rebuildPads();
    rebuildOutputs();
    select (selected);
    startTimerHz (30);
}

SoundboardView::~SoundboardView()
{
    cancelCapture();
    board.onPadsChanged = nullptr;
}

void SoundboardView::rebuildPads()
{
    if (drag.from >= 0) endPadDrag (false);
    pads.clear();
    const int n = numCells();
    for (int k = 0; k < kSbPagePads; ++k)
    {
        auto p = std::make_unique<Pad> (*this, board.page * kSbPagePads + k);
        if (k < n) addAndMakeVisible (*p);
        else       addChildComponent (*p);   // a pad component exists for every index (inspector repaints)
        pads.push_back (std::move (p));
    }
    resized();
    if (selected / kSbPagePads != board.page || selected % kSbPagePads >= n) select (board.page * kSbPagePads);
}

void SoundboardView::rebuildOutputs()
{
    outs.clear();
    for (int b = 0; b < kMaxBuses; ++b)
    {
        if (! ctx.engine.isBusActive (b)) continue;
        auto t = std::make_unique<Toggle> (ctx, *board.out[(size_t) b], busLabel (b), theme::busColour (b));
        t->soft = true;
        t->tooltipText = [this, b] { return "Soundboard plays on " + ctx.engine.channelName (kMaxInputs + b); };
        addAndMakeVisible (*t);
        outs.push_back (std::move (t));
    }
    seenLayout = ctx.engine.getLayoutVersion();
    seenTarget = board.target->get();
    const bool toInput = seenTarget >= 0.5f;
    for (auto& o : outs) o->setVisible (! toInput);
    inputInfo->setVisible (toInput);
    if (toInput) static_cast<InputInfo*> (inputInfo.get())->update();
    resized();
}

void SoundboardView::resized()
{
    auto r = getLocalBounds();
    inspector->setBounds (r.removeFromRight (320));
    auto top = r.removeFromTop (52).reduced (14, 12);
    target->setBounds (top.removeFromRight (170));
    top.removeFromRight (10);
    if (board.target->get() >= 0.5f)
        inputInfo->setBounds (top.removeFromRight (juce::jmin (top.getWidth() / 2, static_cast<InputInfo*> (inputInfo.get())->idealWidth())));
    else
        for (int k = (int) outs.size() - 1; k >= 0; --k)
        {
            outs[(size_t) k]->setBounds (top.removeFromRight (36).withSizeKeepingCentre (36, 26));
            top.removeFromRight (4);
        }
    outputLabel = top.removeFromRight (64);
    top.removeFromRight (12);
    tabs->setBounds (top.withWidth (juce::jmin (top.getWidth(), kSbPages * 92)));

    auto bottom = r.removeFromBottom (64).reduced (14, 0);
    stopAll->setBounds (bottom.removeFromLeft (100).withSizeKeepingCentre (100, 32));
    bottom.removeFromLeft (14);
    volume->setBounds (bottom.removeFromLeft (230).withSizeKeepingCentre (230, 46).translated (0, 4));
    gridButton->setBounds (bottom.removeFromRight (78).withSizeKeepingCentre (78, 32));
    bottom.removeFromRight (10);
    const int pw = juce::jmin (300, bottom.getWidth());
    pressMode->setBounds (bottom.removeFromRight (pw).withSizeKeepingCentre (pw, 32));

    // The grid: square cells as large as fit, centred.
    auto grid = r.reduced (14, 4);
    const int cols = board.cols, rows = board.rows;
    cellGap = 10;
    const int cw = (grid.getWidth() - (cols - 1) * cellGap) / juce::jmax (1, cols);
    const int ch = (grid.getHeight() - (rows - 1) * cellGap) / juce::jmax (1, rows);
    cellSize = juce::jmax (36, juce::jmin (cw, ch, 170));
    if (cellSize < 70) cellGap = 6;
    const int totalW = cols * cellSize + (cols - 1) * cellGap, totalH = rows * cellSize + (rows - 1) * cellGap;
    gridRect = { grid.getX() + (grid.getWidth() - totalW) / 2, grid.getY() + (grid.getHeight() - totalH) / 2, totalW, totalH };
    layoutPads (false);
}

juce::Rectangle<int> SoundboardView::cellBounds (int cell) const
{
    const int cols = juce::jmax (1, board.cols);
    return { gridRect.getX() + (cell % cols) * (cellSize + cellGap), gridRect.getY() + (cell / cols) * (cellSize + cellGap), cellSize, cellSize };
}

int SoundboardView::cellAt (juce::Point<int> p) const
{
    if (! gridRect.expanded (cellGap).contains (p)) return -1;
    const int cols = juce::jmax (1, board.cols);
    const int c = juce::jlimit (0, cols - 1, (p.x - gridRect.getX()) / (cellSize + cellGap));
    const int r = juce::jlimit (0, board.rows - 1, (p.y - gridRect.getY()) / (cellSize + cellGap));
    return juce::jmin (numCells() - 1, r * cols + c);
}

void SoundboardView::layoutPads (bool animate)
{
    auto& anim = juce::Desktop::getInstance().getAnimator();
    const int n = numCells();
    for (int k = 0; k < (int) pads.size() && k < n; ++k)
    {
        int cell = k;
        if (drag.from >= 0 && k != drag.from)
        {
            if (drag.from < drag.to && k > drag.from && k <= drag.to) cell = k - 1;
            if (drag.to < drag.from && k >= drag.to && k < drag.from) cell = k + 1;
        }
        if (drag.from >= 0 && k == drag.from) cell = drag.to;
        const auto b = cellBounds (cell);
        if (animate) anim.animateComponent (pads[(size_t) k].get(), b, pads[(size_t) k]->getAlpha(), 140, false, 1.0, 1.0);
        else
        {
            anim.cancelAnimation (pads[(size_t) k].get(), false);
            pads[(size_t) k]->setBounds (b);
        }
    }
}

void SoundboardView::startPadDrag (Pad& p, juce::Point<int> at)
{
    const int k = p.pad % kSbPagePads;
    drag = {};
    drag.from = drag.to = k;
    drag.picture = p.createComponentSnapshot (p.getLocalBounds(), true, 2.0f);
    drag.grab = at - p.getPosition();
    drag.at = at;
    p.setAlpha (0.0f);
    repaint();
}

void SoundboardView::movePadDrag (juce::Point<int> at)
{
    if (drag.from < 0) return;
    const auto old = juce::Rectangle<int> (drag.at - drag.grab, drag.at - drag.grab + juce::Point<int> (cellSize, cellSize));
    drag.at = at;
    const int cell = cellAt (at);
    if (cell >= 0 && cell != drag.to)
    {
        drag.to = cell;
        layoutPads (true);
    }
    repaint (old.expanded (12));
    repaint (juce::Rectangle<int> (at - drag.grab, at - drag.grab + juce::Point<int> (cellSize, cellSize)).expanded (12));
}

void SoundboardView::endPadDrag (bool commit)
{
    if (drag.from < 0) return;
    const int from = drag.from, to = drag.to;
    pads[(size_t) from]->setAlpha (1.0f);
    drag = {};
    const int base = board.page * kSbPagePads;
    if (commit && from != to)
    {
        board.movePad (base + from, base + to);   // the pads' contents move; the components stay at their places
        selected = base + to;
    }
    layoutPads (false);
    for (auto& p : pads) p->repaint();
    select (selected);
    repaint();
}

void SoundboardView::paint (juce::Graphics& g)
{
    g.fillAll (theme::bg);
    auto r = getLocalBounds().withTrimmedRight (320);
    g.setColour (theme::panel);
    g.fillRect (r.removeFromBottom (64));
    g.setColour (theme::bg.brighter (0.03f));
    g.fillRect (r.withHeight (52));
    g.setColour (theme::textFaint);
    g.setFont (theme::font (10.5f, true));
    g.drawText (board.target->get() >= 0.5f ? "ON INPUT" : "OUTPUT", outputLabel, juce::Justification::centredRight);
}

void SoundboardView::paintOverChildren (juce::Graphics& g)
{
    if (drag.from < 0 || ! drag.picture.isValid()) return;
    const auto pos = (drag.at - drag.grab).toFloat();
    const auto area = juce::Rectangle<float> (pos.x, pos.y, (float) cellSize, (float) cellSize);
    g.setColour (juce::Colours::black.withAlpha (0.35f));
    g.fillRoundedRectangle (area.translated (0.0f, 6.0f).expanded (2.0f), 12.0f);
    g.setOpacity (0.92f);
    g.drawImage (drag.picture, area);
}

void SoundboardView::select (int pad)
{
    const int old = selected;
    selected = juce::jlimit (0, kSbPads - 1, pad);
    for (auto& p : pads) if (p->pad == old || p->pad == selected) p->repaint();
    inspector->show (selected);
}

void SoundboardView::chooseFile (int pad)
{
    auto start = board.pads[(size_t) pad].file.getParentDirectory();
    if (! start.isDirectory())
        for (int k = 0; k < kSbPads && ! start.isDirectory(); ++k)
            if (! board.pads[(size_t) k].isEmpty()) start = board.pads[(size_t) k].file.getParentDirectory();
    chooser = std::make_unique<juce::FileChooser> ("Sound for the pad", start, sb::fileWildcard());
    chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles
                              | juce::FileBrowserComponent::canSelectMultipleItems,
                          [this, pad, safe = juce::Component::SafePointer<SoundboardView> (this)] (const juce::FileChooser& fc)
    {
        if (safe == nullptr) return;
        const auto files = fc.getResults();
        if (files.isEmpty()) return;
        // Several files: this pad and the next empty ones of the page.
        const int pageEnd = (pad / kSbPagePads) * kSbPagePads + numCells();
        int target = pad;
        for (int i = 0; i < files.size(); ++i)
        {
            while (i > 0 && target < pageEnd && ! board.pads[(size_t) target].isEmpty()) ++target;
            if (target >= pageEnd) break;
            board.setFile (target, files[i]);
            ++target;
        }
        select (pad);
    });
}

void SoundboardView::askClear (int pad)
{
    const auto& p = board.pads[(size_t) pad];
    if (p.isEmpty() && p.name.isEmpty()) return;
    dialog::confirm (this, dialog::Kind::danger, "Clear this pad?",
                     "\"" + board.defaultName (pad) + "\" is removed from the soundboard, with its look and settings. "
                     "The sound file itself stays where it is.",
                     "Clear", [this, pad, safe = juce::Component::SafePointer<SoundboardView> (this)]
    {
        if (safe == nullptr) return;
        board.clearPad (pad);
        select (pad);
    });
}

void SoundboardView::padMenu (int pad, juce::PopupMenu& m)
{
    m.addSeparator();
    m.addItem ("Choose sound...", [this, pad] { chooseFile (pad); });
    m.addItem ("Copy pad", ! board.pads[(size_t) pad].isEmpty(), false, [this, pad] { clipboard = pad; });
    m.addItem ("Paste pad", clipboard >= 0 && clipboard != pad, false, [this, pad]
    {
        board.copyPad (clipboard, pad);
        select (pad);
    });
    if (! board.pads[(size_t) pad].isEmpty())
    {
        m.addItem ("Export as WAV (trimmed)...", board.sampleOf (pad) != nullptr, false, [this, pad] { exportSound (pad, true); });
        m.addItem ("Save the original file...", [this, pad] { exportSound (pad, false); });
        m.addItem ("Show file in Explorer", [this, pad] { board.pads[(size_t) pad].file.revealToUser(); });
    }
    m.addItem ("Clear pad...", ! board.pads[(size_t) pad].isEmpty() || board.pads[(size_t) pad].name.isNotEmpty(), false,
               [this, pad] { askClear (pad); });
}

void SoundboardView::exportSound (int pad, bool trimmed)
{
    const auto& p = board.pads[(size_t) pad];
    const auto base = board.defaultName (pad).removeCharacters ("\/:*?\"<>|");
    const auto start = juce::File::getSpecialLocation (juce::File::userDesktopDirectory)
                           .getChildFile (trimmed ? base + ".wav" : base + p.file.getFileExtension());
    chooser = std::make_unique<juce::FileChooser> (trimmed ? "Export the sound (trimmed)" : "Save the original file", start,
                                                   trimmed ? juce::String ("*.wav") : "*" + p.file.getFileExtension());
    chooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles
                              | juce::FileBrowserComponent::warnAboutOverwriting,
                          [this, pad, trimmed, safe = juce::Component::SafePointer<SoundboardView> (this)] (const juce::FileChooser& fc)
    {
        if (safe == nullptr || fc.getResult() == juce::File()) return;
        auto dest = fc.getResult();
        if (trimmed && ! dest.hasFileExtension ("wav")) dest = dest.withFileExtension ("wav");
        juce::String err;
        if (! board.exportSound (pad, dest, trimmed, err))
            dialog::message (this, dialog::Kind::warning, "Export failed", err);
    });
}

SoundboardView::Pad* SoundboardView::padAt (juce::Point<int> p) const
{
    for (auto& pad : pads)
        if (pad->isVisible() && pad->getBounds().contains (p)) return pad.get();
    return nullptr;
}

//==============================================================================
// Shortcuts
void SoundboardView::captureShortcut (int pad)
{
    ctx.midi.cancelLearn();
    captureFor = pad;
    ctx.hotkeys.setSuspended (true);   // shortcuts in use elsewhere can be taken over too
    ctx.hotkeys.setMouseCapture ([safe = juce::Component::SafePointer<SoundboardView> (this)] (const juce::KeyPress& k)
    {
        if (safe != nullptr) safe->assignKey (k);
    });
    // From a popup menu or the main window: this window comes to the front and takes the keys.
    juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<SoundboardView> (this)]
    {
        if (safe == nullptr || safe->captureFor < 0) return;
        if (auto* top = safe->getTopLevelComponent()) top->toFront (true);
        safe->grabKeyboardFocus();
    });
    inspector->body.repaintTriggers();
}

void SoundboardView::cancelCapture()
{
    if (captureFor < 0) return;
    captureFor = -1;
    ctx.hotkeys.setMouseCapture (nullptr);
    ctx.hotkeys.setSuspended (false);
    if (inspector != nullptr) inspector->body.repaintTriggers();
}

void SoundboardView::assignKey (const juce::KeyPress& key)
{
    const int pad = captureFor;
    cancelCapture();
    if (pad < 0) return;
    if (key.isValid() && key != juce::KeyPress::escapeKey) ctx.hotkeys.assign (*board.play[(size_t) pad], key);
    for (auto& p : pads) if (p->pad == pad) p->repaint();
    inspector->body.repaintTriggers();
}

bool SoundboardView::captureShortcutFor (Param& p)
{
    for (int k = 0; k < kSbPads; ++k)
        if (board.play[(size_t) k] == &p)
        {
            if (k != selected) select (k);
            captureShortcut (k);
            return true;
        }
    return false;
}

bool SoundboardView::keyPressed (const juce::KeyPress& key)
{
    if (captureFor >= 0) { assignKey (key); return true; }
    if (ctx.handleUndoKey (key)) return true;
    if (key == juce::KeyPress::escapeKey) { board.stop->set (1.0f); return true; }
    if (key == juce::KeyPress::deleteKey) { askClear (selected); return true; }
    return false;
}

//==============================================================================
// Files dragged in
bool SoundboardView::isInterestedInFileDrag (const juce::StringArray& files)
{
    for (auto& f : files) if (sb::isAudioFile (juce::File (f))) return true;
    return false;
}

void SoundboardView::fileDragMove (const juce::StringArray&, int x, int y)
{
    auto* p = padAt ({ x, y });
    const int now = p != nullptr ? p->pad : -1;
    if (now == dropPad) return;
    for (auto& q : pads) if (q->dropTarget) { q->dropTarget = false; q->repaint(); }
    dropPad = now;
    if (p != nullptr) { p->dropTarget = true; p->repaint(); }
}

void SoundboardView::fileDragExit (const juce::StringArray&)
{
    for (auto& q : pads) if (q->dropTarget) { q->dropTarget = false; q->repaint(); }
    dropPad = -1;
}

void SoundboardView::filesDropped (const juce::StringArray& files, int x, int y)
{
    fileDragExit (files);
    auto* p = padAt ({ x, y });
    if (p == nullptr) return;
    int target = p->pad;
    const int pageEnd = (p->pad / kSbPagePads) * kSbPagePads + numCells();
    bool first = true;
    for (auto& path : files)
    {
        const juce::File f (path);
        if (! sb::isAudioFile (f)) continue;
        // The pad dropped on takes the first file (replacing it), the others go to the next empty pads.
        while (! first && target < pageEnd && ! board.pads[(size_t) target].isEmpty()) ++target;
        if (target >= pageEnd) break;
        board.setFile (target, f);
        first = false;
        ++target;
    }
    select (p->pad);
}

void SoundboardView::timerCallback()
{
    if (ctx.engine.getLayoutVersion() != seenLayout || board.target->get() != seenTarget) rebuildOutputs();
    if (board.version.load() != seenVersion)
    {
        seenVersion = board.version.load();
        int visible = 0;
        for (auto& p : pads) visible += p->isVisible() ? 1 : 0;
        if (numCells() != visible) rebuildPads();
        inspector->refresh();
        tabs->repaint();
        for (auto& p : pads) p->repaint();
    }
    // MIDI learn / shortcut capture: the waiting chip pulses; a learned note shows up.
    if (auto* armed = ctx.midi.getArmedParam(); armed != seenArmed || armed != nullptr || captureFor >= 0)
    {
        if (seenArmed != nullptr && armed == nullptr)
            for (auto& p : pads) p->repaint();   // a note was learned (or learning cancelled)
        seenArmed = armed;
        inspector->body.repaintTriggers();
    }
    for (auto& p : pads)
    {
        if (! p->isVisible()) continue;
        const float pr = board.progress (p->pad);
        // Repaint only what moves (about a pixel of the progress line).
        if ((pr < 0.0f) != (p->shownProgress < 0.0f) || std::abs (pr - p->shownProgress) * (float) p->getWidth() >= 1.0f)
        {
            p->shownProgress = pr;
            p->repaint();
            if (p->pad == selected) inspector->body.repaintWave();
        }
    }
}
} // namespace hydra
