#pragma once
// Parts shared by the effect blocks (Fx*.cpp), the chain (FxRack.cpp), the EQ editor and the inspector: the block
// frame (Section), small controls and the builders of the built-in blocks. Internal to src/ui (29.11.: split out of
// Inspector.cpp, which had grown to 8400 lines).
#include "Inspector.h"
#include "VBlank.h"
#include "state/ChannelClipboard.h"
#include "state/UndoHistory.h"
#include "state/Presets.h"
#include "state/CorrectionPool.h"
#include "EffectBrowser.h"
#include "HeadphoneView.h"
#include "EqMatch.h"
#include "state/Session.h"
#include <juce_dsp/juce_dsp.h>
#include <deque>

namespace hydra::fxui
{
/** Selection index of a channel's effect side (-1 if none). */
inline int channelOf (const Engine& e, const ChannelFx& c)
{
    for (int ch = 0; ch < kNumChannels; ++ch)
        if (isFxChannel (ch) && &e.fxOf (ch) == &c) return ch;
    return -1;
}

inline juce::String nameOf (const Engine& e, const ChannelFx& c)
{
    const int ch = channelOf (e, c);
    if (ch < 0) return {};
    return e.channelName (ch);
}

/** Six dots: "drag here". */
inline void drawGrip (juce::Graphics& g, juce::Rectangle<float> r)
{
    g.setColour (theme::textFaint);
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 2; ++col)
            g.fillEllipse (r.getX() + (float) col * 5.0f, r.getY() + (float) row * 5.0f, 2.2f, 2.2f);
}

/** Transparent handle over a section's title: dragging it moves the effect within the chain. */
struct DragGrip final : juce::Component, juce::SettableTooltipClient
{
    DragGrip()
    {
        setMouseCursor (juce::MouseCursor::DraggingHandCursor);
        setTooltip ("Drag to move this effect in the chain");
    }
    std::function<void (const juce::MouseEvent&)> onDown, onDrag;
    std::function<void()> onDrop, onMenu;
    void mouseDown (const juce::MouseEvent& e) override
    {
        dragging = false;
        if (e.mods.isPopupMenu()) { if (onMenu) onMenu(); return; }
        if (onDown) onDown (e);
    }
    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (e.mods.isPopupMenu()) return;
        if (! dragging && e.getDistanceFromDragStart() < 6) return;
        if (! dragging)
            if (auto* unit = getParentComponent() != nullptr ? getParentComponent()->getParentComponent() : nullptr) unit->toFront (false);
        dragging = true;
        if (onDrag) onDrag (e);
    }
    void mouseUp (const juce::MouseEvent&) override { if (std::exchange (dragging, false) && onDrop) onDrop(); }
    bool dragging = false;
};

/** Opens a larger window: the expand symbol (EQ, Correction; the settings window of the other effects). */
class ExpandButton final : public juce::Component, public juce::SettableTooltipClient
{
public:
    std::function<void()> onClick;

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat().reduced (1.0f);
        g.setColour (hover ? theme::raised.brighter (0.1f) : theme::raised);
        g.fillRoundedRectangle (r, 5.0f);
        g.setColour (hover ? theme::text : theme::textDim);
        const auto c = r.getCentre();
        const float s = 4.5f;
        juce::Path p;
        p.startNewSubPath (c.x - s, c.y + s); p.lineTo (c.x + s, c.y - s);       // diagonal
        p.startNewSubPath (c.x + s - 3.5f, c.y - s); p.lineTo (c.x + s, c.y - s); p.lineTo (c.x + s, c.y - s + 3.5f);
        p.startNewSubPath (c.x - s, c.y + s - 3.5f); p.lineTo (c.x - s, c.y + s); p.lineTo (c.x - s + 3.5f, c.y + s);
        g.strokePath (p, juce::PathStrokeType (1.4f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
    }

    void mouseUp (const juce::MouseEvent& e) override { if (e.mouseWasClicked() && onClick) onClick(); }
    void mouseEnter (const juce::MouseEvent&) override { hover = true; repaint(); }
    void mouseExit (const juce::MouseEvent&) override  { hover = false; repaint(); }

private:
    bool hover = false;
};

/** Selected block in an effect chain: a soft glow in the block's colour around the card (drawn by the row
    behind the blocks), the card a touch lighter, its edge in the colour and the header washed with it. */
inline void drawSelectedCard (juce::Graphics& g, juce::Rectangle<float> r, juce::Colour c, float corner)
{
    if (theme::deep())
    {
        // Like the strips (user 13.11.): thicker line on top, glowing into the card; no frame.
        juce::Path shape;
        shape.addRoundedRectangle (r, corner);
        juce::Graphics::ScopedSaveState clip (g);
        g.reduceClipRegion (shape);
        theme::drawSelectedTop (g, r, c);
        return;
    }
    g.setColour (c.withAlpha (0.07f));
    g.fillRoundedRectangle (r, corner);
    juce::Path shape;
    shape.addRoundedRectangle (r, corner);
    {
        juce::Graphics::ScopedSaveState clip (g);
        g.reduceClipRegion (shape);
        g.setGradientFill (juce::ColourGradient (c.withAlpha (0.20f), 0.0f, r.getY(), c.withAlpha (0.0f), 0.0f, r.getY() + 34.0f, false));
        g.fillRect (r.withHeight (34.0f));
        g.setColour (c);
        g.fillRect (r.withHeight (2.0f));
    }
    g.setColour (c.withAlpha (0.75f));
    g.drawRoundedRectangle (r.reduced (0.5f), corner, 1.2f);
}

/** Rounded section with title, optional ON toggle (headerSlot) and optional settings gear. In an effect
    chain it also has a drag grip on its title and a remove button (enableChainControls). */
struct Section : juce::Component
{
    Section (juce::String t, juce::Colour c) : title (std::move (t)), colour (c)
    {
        gear.setTooltip ("All settings in a window");
    }

    void enableGear (std::function<void()> onClick)
    {
        gear.onClick = std::move (onClick);
        addAndMakeVisible (gear);
    }

    void enableChainControls (std::function<void()> onRemove)
    {
        chained = true;
        remove.onClick = std::move (onRemove);
        remove.setTooltip ("Remove " + title + " from the chain (Ctrl+Z brings it back with its settings)");
        addAndMakeVisible (remove);
        addAndMakeVisible (grip);
        grip.onMenu = [this] { if (onMenu) onMenu(); };
        resized();
        repaint();
    }

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat().reduced (3.0f);
        if (theme::deep())
            theme::drawCard (g, r, theme::panel2, theme::cardLine, colour);
        else
        {
            g.setColour (theme::panel2);
            g.fillRoundedRectangle (r, 8.0f);
            g.setColour (theme::cardLine);
            g.drawRoundedRectangle (r, 8.0f, 1.0f);
        }
        if (selected) drawSelectedCard (g, r, colour, theme::deep() ? 4.0f : 8.0f);
        if (! subCard.isEmpty() && ! theme::deep())
        {
            g.setColour (theme::bg.withAlpha (0.45f));
            g.fillRoundedRectangle (subCard.toFloat(), 6.0f);
            g.setColour (subCardColour);
            g.drawRoundedRectangle (subCard.toFloat().reduced (0.5f), 6.0f, 1.0f);
        }
        auto titleArea = r.reduced (10.0f, 6.0f).removeFromTop (16.0f);
        if (chained)
        {
            drawGrip (g, titleArea.removeFromLeft (12.0f).withSizeKeepingCentre (8.0f, 13.0f).translated (0.0f, 1.0f));
            titleArea.removeFromLeft (4.0f);
        }
        titleArea.setRight ((float) titleRight());
        g.setColour (colour);
        g.setFont (titleFont());
        if (tag.isNotEmpty())
        {
            const float tw = juce::GlyphArrangement::getStringWidth (titleFont(), title.toUpperCase());
            const float textW = juce::jmin (tw, titleArea.getWidth() - tagWidth() - 6.0f);
            g.drawFittedText (title.toUpperCase(), titleArea.withWidth (textW).toNearestInt(), juce::Justification::centredLeft, 1, 0.8f);
            drawTag (g, juce::Rectangle<float> (titleArea.getX() + textW + 6.0f, titleArea.getCentreY() - 7.0f, tagWidth(), 14.0f), tagColour.isTransparent() ? colour : tagColour, tag);
            return;
        }
        g.drawFittedText (title.toUpperCase(), titleArea.toNearestInt(), juce::Justification::centredLeft, 1, 1.0f);
    }

    float tagWidth() const { return juce::GlyphArrangement::getStringWidth (theme::font (9.0f, true), tag) + 12.0f; }
    static void drawTag (juce::Graphics& g, juce::Rectangle<float> r, juce::Colour c, const juce::String& text)
    {
        g.setColour (c.withAlpha (0.16f));
        g.fillRoundedRectangle (r, 4.0f);
        g.setColour (c.withAlpha (0.7f));
        g.drawRoundedRectangle (r.reduced (0.5f), 4.0f, 1.0f);
        g.setColour (c);
        g.setFont (theme::font (9.0f, true));
        g.drawText (text, r, juce::Justification::centred);
    }

    /** Narrowest width at which the title fits next to the header controls. */
    int minimumWidth() const
    {
        const int text = juce::GlyphArrangement::getStringWidthInt (titleFont(), title.toUpperCase());
        return 13 + (chained ? 16 : 0) + text + (tag.isNotEmpty() ? (int) tagWidth() + 6 : 0) + 4 + (gear.isVisible() ? 28 : 0) + headerExtra + 44 + (chained ? 26 : 0) + 10 + 4;
    }

    /** Right-click on the section (not on a control): the block menu. */
    void mouseDown (const juce::MouseEvent& e) override { if (e.mods.isPopupMenu() && onMenu) onMenu(); }

    void resized() override
    {
        gear.setBounds (headerSlot().withRight (beforeSwitch()).withLeft (beforeSwitch() - 26));
        if (chained)
        {
            remove.setBounds (getLocalBounds().reduced (8, 7).removeFromTop (20).removeFromRight (22));
            grip.setBounds (juce::Rectangle<int> (8, 4, juce::jmax (20, titleRight() - 8), 24));
        }
    }

    juce::Rectangle<int> content() const    { return getLocalBounds().reduced (12, 8).withTrimmedTop (24); }
    juce::Rectangle<int> headerSlot() const
    {
        return getLocalBounds().reduced (10, 7).removeFromTop (20).withTrimmedRight (chained ? 26 : 0).removeFromRight (44);
    }
    /** Right edge for the next control left of the ON switch: the same distance as between the switch and the
        remove button on its right. (Default theme: the switch only takes the right end of its slot.) */
    int beforeSwitch() const
    {
        const auto slot = headerSlot();
        return (theme::deep() ? slot.getRight() - 33 : slot.getX()) - 6;
    }
    /** Right end of the title text: left of the header controls. Sections place extra header buttons in
        front of the ON toggle and say how wide they are with headerExtra. */
    int titleRight() const { return beforeSwitch() - (gear.isVisible() ? 28 : 0) - headerExtra - 2; }

    static juce::Font titleFont() { return theme::font (12.0f, true); }

    juce::String title;
    juce::Colour colour;
    juce::String tag;          // a small tag after the title ("BETA" for Stems, "MATCH" for an EQ with a match)
    juce::Colour tagColour;    // transparent = the section's colour
    juce::Rectangle<int> subCard;   // optional framed area behind some controls
    juce::Colour subCardColour;
    ExpandButton gear;
    TrashButton remove;
    DragGrip grip;
    std::function<void()> onMenu;   // block menu (copy, cut, paste ...)
    bool chained = false;
    bool selected = false;   // selected in the chain (FxRack): drawSelectedCard
    int headerExtra = 0;
};

/** A menu entry that opens a submenu (its presets) and can still be clicked itself (adds the effect with its defaults). */
inline void addClickableSubMenu (juce::PopupMenu& m, const juce::String& name, juce::PopupMenu sub, std::function<void()> action)
{
    juce::PopupMenu::Item item (name);
    item.itemID = -1;   // non-zero: the item can be triggered although it has a submenu
    item.subMenu = std::make_unique<juce::PopupMenu> (std::move (sub));
    item.action = std::move (action);
    m.addItem (std::move (item));
}

inline void rowLayout (juce::Rectangle<int> r, const std::vector<juce::Component*>& comps, int gap = 4)
{
    const int n = (int) comps.size();
    if (n == 0) return;
    const int w = (r.getWidth() - gap * (n - 1)) / n;
    for (auto* c : comps) { c->setBounds (r.removeFromLeft (w)); r.removeFromLeft (gap); }
}

/** Small live bar (vertical or horizontal) fed by a lambda; repaints only on change. */
class LiveBar final : public juce::Component
{
public:
    LiveBar (std::function<float()> src, juce::Colour c, juce::String cap = {}, float markerValue = -1.0f)
        : source (std::move (src)), colour (c), caption (std::move (cap)), marker (markerValue)
    {
        setInterceptsMouseClicks (false, false);
    }

    /** How fast the bar follows its source (seconds, rising / falling). Noisy sources get longer times. */
    void setBallistics (float riseSeconds, float fallSeconds) { rise = riseSeconds; fall = fallSeconds; }

    void setMarker (float m) { if (m != marker) { marker = m; repaint(); } }

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        const bool vertical = r.getHeight() > r.getWidth();
        auto bar = r;
        if (caption.isNotEmpty())
        {
            g.setColour (theme::textFaint);
            g.setFont (theme::font (9.5f));
            if (vertical) g.drawText (caption, bar.removeFromBottom (12.0f), juce::Justification::centred);
            else          g.drawText (caption, bar.removeFromLeft (44.0f), juce::Justification::centredLeft);
        }
        if (vertical) bar = bar.withSizeKeepingCentre (juce::jmin (10.0f, bar.getWidth()), bar.getHeight());
        g.setColour (theme::bg);
        g.fillRoundedRectangle (bar, 3.0f);
        g.setColour (colour);
        const float v = juce::jmax (0.0f, shown);
        if (vertical) g.fillRoundedRectangle (bar.withTop (bar.getBottom() - bar.getHeight() * v), 3.0f);
        else          g.fillRoundedRectangle (bar.withWidth (bar.getWidth() * v), 3.0f);
        if (marker >= 0.0f)
        {
            g.setColour (theme::text);
            if (vertical) g.fillRect (bar.getX() - 2.0f, bar.getBottom() - bar.getHeight() * marker - 0.75f, bar.getWidth() + 4.0f, 1.5f);
            else          g.fillRect (bar.getX() + bar.getWidth() * marker - 0.75f, bar.getY() - 2.0f, 1.5f, bar.getHeight() + 4.0f);
        }
    }

private:
    void frame (double t)
    {
        const float dt = lastFrame > 0.0 ? (float) juce::jlimit (0.0, 0.1, t - lastFrame) : 1.0f / 60.0f;
        lastFrame = t;
        const float target = juce::jlimit (0.0f, 1.0f, source());
        smooth += (target - smooth) * (1.0f - std::exp (-dt / (target > smooth ? rise : fall)));
        // Repaint for a visible step only (about a pixel at the bar's length).
        const float step = 0.6f / (float) juce::jmax (20, juce::jmax (getWidth(), getHeight()));
        if (std::abs (smooth - shown) >= step || (target == 0.0f && shown != 0.0f && smooth < step))
        {
            shown = smooth < step ? 0.0f : smooth;
            repaint();
        }
    }

    std::function<float()> source;
    juce::Colour colour;
    juce::String caption;
    float marker = -1.0f, shown = 0.0f, smooth = 0.0f, rise = 0.03f, fall = 0.18f;
    double lastFrame = 0.0;
    VBlank vblank { this, [this] (double t) { frame (t); } };
};

// RNNoise's speech probability jumps from frame to frame: a bar showing it follows slowly.
constexpr float kVoiceRise = 0.12f, kVoiceFall = 0.4f;

/** Base for floating advanced panels: controls grouped on captioned cards (knobs with label and value,
    each group's switch in the caption). Polls its live displays at 30 Hz while open. */
class AdvancedPanel : public juce::Component, public ShownTimer
{
public:
    AdvancedPanel() { startTimerHz (30); }

    void paint (juce::Graphics& g) override
    {
        for (auto& c : cards)
        {
            const auto r = c.area.toFloat();
            const float corner = theme::deep() ? 4.0f : 8.0f;
            g.setColour (theme::panel2);
            g.fillRoundedRectangle (r, corner);
            g.setColour (theme::cardLine);
            g.drawRoundedRectangle (r.reduced (0.5f), corner, 1.0f);
            g.setColour (theme::textDim);
            g.setFont (theme::font (11.5f, true));
            g.drawText (c.title, c.area.withHeight (kCaption + 2).withTrimmedLeft (12).withTrimmedRight (8), juce::Justification::centredLeft);
        }
    }

protected:
    static constexpr int kCaption = 26, kKnobs = 96, kPad = 14, kGap = 8;
    static constexpr int kCardHeight = kCaption + kKnobs + 8;

    /** Adds a card (forget the old ones in resized first) and returns the area for its controls. */
    juce::Rectangle<int> card (juce::Rectangle<int> area, const juce::String& title)
    {
        cards.push_back ({ area, title });
        return area.reduced (10, 0).withTrimmedTop (kCaption).withTrimmedBottom (8);
    }

    /** A control in the caption of a card; offset counts from the right edge. */
    static juce::Rectangle<int> captionSlot (juce::Rectangle<int> cardArea, int width, int offset = 0)
    {
        return { cardArea.getRight() - 8 - offset - width, cardArea.getY() + 4, width, 20 };
    }

    static void showValues (std::initializer_list<Knob*> knobs) { for (auto* k : knobs) k->alwaysShowValue = true; }

    struct Card { juce::Rectangle<int> area; juce::String title; };
    std::vector<Card> cards;
    virtual void tick() {}

private:
    void timerCallback() override { tick(); }
};

//==============================================================================
/** Horizontal device rack (like Ableton's device view): all sections of a channel side by side at their
    own width in one row that scrolls sideways as a whole when it does not fit. The last section takes
    any room that is left. */
class EffectRack final : public juce::Component
{
public:
    struct Row final : juce::Component
    {
        std::function<void (juce::Graphics&)> over;   // drawn above the sections (row coordinates)
        void paintOverChildren (juce::Graphics& g) override { if (over) over (g); }
    };

    EffectRack()
    {
        view.setViewedComponent (&row, false);
        view.setScrollBarsShown (false, true);
        view.setScrollBarThickness (8);
        view.setSingleStepSizes (40, 40);
        addAndMakeVisible (view);
    }

    Row& content() noexcept { return row; }

    /** Lays the sections out left to right; widths[i] is the width of sections[i], the last one gets at
        least lastMin and otherwise everything that is left. */
    void layout (const std::vector<juce::Component*>& sections, std::vector<int> widths, int lastMin)
    {
        view.setBounds (getLocalBounds());
        int fixed = 0;
        for (size_t i = 0; i + 1 < widths.size(); ++i) fixed += widths[i];
        const bool scrolls = fixed + lastMin > getWidth();
        widths.back() = juce::jmax (lastMin, getWidth() - fixed);
        const int h = getHeight() - (scrolls ? view.getScrollBarThickness() + 2 : 0);
        row.setSize (fixed + widths.back(), juce::jmax (40, h));
        int x = 0;
        for (size_t i = 0; i < sections.size(); ++i)
        {
            sections[i]->setBounds (x, 0, widths[i], row.getHeight());
            x += widths[i];
        }
    }

private:
    juce::Viewport view;
    Row row;
};

//==============================================================================
/** A built-in effect's block in an effect chain (also rendered as the picture dragged out of the effect browser). */
struct BuiltUnit
{
    std::unique_ptr<juce::Component> comp;
    Section* section = nullptr;
    int width = 0;
    std::function<void()> tick;
};

/** The block of a built-in effect (instance k) for a channel's chain, nullptr if there is none. FxRack.cpp. */
std::unique_ptr<BuiltUnit> makeBuiltinUnit (UiContext&, int channel, Fx, int k, juce::Colour colour, const juce::String& title);

/** Builders of the single blocks (used by makeBuiltinUnit): fill u (component, width, tick) and return the block's
    Section. In the file of their effect. */
Section* buildEqUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);
Section* buildGateUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);
Section* buildDenoiserUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);
Section* buildCompUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);
Section* buildLimiterUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);
Section* buildUtilityUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);
Section* buildCorrectionUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);
Section* buildHeadphoneUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);
Section* buildVoiceUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);
Section* buildStemsUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);
Section* buildTransposeUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);
Section* buildSaturationUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);
Section* buildReverbUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);
Section* buildDeEsserUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);
Section* buildSidechainUnit (BuiltUnit& u, UiContext& ctx, int channel, int k, juce::Colour colour, const juce::String& title);


/** Import / export / clear of one EQ (instance k) of a channel. FxBlocks.cpp. */
void showEqMenu (UiContext& ctx, int channel, int k, juce::Component& target);

/** The recorder's view in the inspector. RecorderDetail.cpp. */
std::unique_ptr<juce::Component> makeRecorderDetail (UiContext&);
void updateRecorderDetailMeters (juce::Component*);
} // namespace hydra::fxui
