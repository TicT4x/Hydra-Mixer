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

namespace hydra
{
//==============================================================================
namespace
{
/** Selection index of a channel's effect side (-1 if none). */
int channelOf (const Engine& e, const ChannelFx& c)
{
    for (int ch = 0; ch < kNumChannels; ++ch)
        if (isFxChannel (ch) && &e.fxOf (ch) == &c) return ch;
    return -1;
}

juce::String nameOf (const Engine& e, const ChannelFx& c)
{
    const int ch = channelOf (e, c);
    if (ch < 0) return {};
    return e.channelName (ch);
}

class PluginWindow final : public juce::DocumentWindow
{
public:
    explicit PluginWindow (PluginSlot& s)
        : juce::DocumentWindow (s.instance->getName(), theme::panel, juce::DocumentWindow::closeButton), slot (s)
    {
        setUsingNativeTitleBar (true);
        juce::AudioProcessorEditor* ed = s.instance->hasEditor() ? s.instance->createEditorAndMakeActive() : nullptr;
        if (ed == nullptr)
            ed = new juce::GenericAudioProcessorEditor (*s.instance);
        setContentOwned (ed, true);
        setResizable (ed->isResizable(), false);
        centreWithSize (getWidth(), getHeight());
        placeOnAppDisplay (*this, true);
        setVisible (true);
        toFront (true);
    }

    void closeButtonPressed() override
    {
        // Destroy the editor (not just hide it) so plugin GUIs stop consuming CPU.
        juce::Component::SafePointer<PluginWindow> self (this);
        auto* s = &slot;
        juce::MessageManager::callAsync ([self, s] { if (self != nullptr) s->editorWindow.reset(); });
    }

private:
    PluginSlot& slot;
};

/** Six dots: "drag here". */
void drawGrip (juce::Graphics& g, juce::Rectangle<float> r)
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
void drawSelectedCard (juce::Graphics& g, juce::Rectangle<float> r, juce::Colour c, float corner)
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
void addClickableSubMenu (juce::PopupMenu& m, const juce::String& name, juce::PopupMenu sub, std::function<void()> action)
{
    juce::PopupMenu::Item item (name);
    item.itemID = -1;   // non-zero: the item can be triggered although it has a submenu
    item.subMenu = std::make_unique<juce::PopupMenu> (std::move (sub));
    item.action = std::move (action);
    m.addItem (std::move (item));
}

void rowLayout (juce::Rectangle<int> r, const std::vector<juce::Component*>& comps, int gap = 4)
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
class AdvancedPanel : public juce::Component, private juce::Timer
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
/** Small icon button: two diagonal arrows ("open larger"). */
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
        g.setColour (theme::textDim);
        g.setFont (theme::font (11.5f));
        g.drawFittedText ("Click the curve\nto add a band", section.subCard, juce::Justification::centred, 2);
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
        g.drawFittedText ("Voice Key needs the denoiser on. Until then the gate works on level only.", hint, juce::Justification::centredLeft, 3, 1.0f);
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
class CompWave final : public juce::Component, public juce::SettableTooltipClient, private juce::Timer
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
class CorrectionSection final : public juce::Component, public juce::SettableTooltipClient, private juce::Timer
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
class HeadphoneSection final : public juce::Component, private juce::Timer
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
            g.drawFittedText ("Choose your headphones above", plot.reduced (6), juce::Justification::centred, 2);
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
    void showModels (bool o) { setModelsOpen (o); modelsPos = modelsTarget(); applySize(); }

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

/** Studio Voice: a profile, one AMOUNT knob, what it does right now (leveling, compression), "Learn my mic"
    (Engine::startVoiceLearn) and a button that turns it into the real effects (Engine::convertVoice). */
class VoiceUnit final : public juce::Component, private juce::Timer
{
public:
    VoiceUnit (UiContext& c, int channel, int instance, const juce::String& title)
        : engine (c.engine), ch (channel), fx (c.engine.fxOf (channel).voices[(size_t) instance]), section (title, theme::fxVoice),
          on (c, *fx.on, "ON", theme::fxVoice), amount (c, *fx.amount, "AMOUNT", theme::fxVoice),
          profile (c, *fx.profile, theme::fxVoice, { "PODCAST", "RADIO", "STREAM", "SINGING" }),
          learn ("LEARN MY MIC", theme::fxVoice), split ("SPLIT", theme::fxVoice)
    {
        addAndMakeVisible (section);
        for (juce::Component* x : std::initializer_list<juce::Component*> { &on, &amount, &profile, &learn, &split }) section.addAndMakeVisible (x);
        learn.setTooltip ("Talk normally for about 10 seconds: Studio Voice hears how your microphone sounds and sets the EQ so "
                          "your voice gets the sound of the profile (like a match EQ). Click again to learn anew, right-click to forget it");
        learn.onClick = [this]
        {
            if (fx.learnState == VoiceFx::Learn::listening) engine.cancelVoiceLearn (ch);
            else engine.startVoiceLearn (ch);
            timerCallback();
        };
        learn.onMenu = [this]
        {
            juce::PopupMenu m;
            m.addItem (fx.learnState == VoiceFx::Learn::listening ? "Stop listening" : "Learn my mic", [this] { learn.onClick(); });
            m.addItem ("Forget the learned mic (use the profile's fixed EQ)", fx.learned->isOn(), false, [this] { engine.forgetVoiceLearn (ch); timerCallback(); });
            m.showMenuAsync (juce::PopupMenu::Options().withMousePosition());
        };
        amount.alwaysShowValue = true;
        amount.setTooltip ("How much studio sound: 0 % = untouched. EQ, gate, compression, leveling and saturation "
                           "all follow this one knob");
        juce::String tip = "The kind of sound:";
        for (int p = 0; p < dsp::StudioVoice::numProfiles; ++p)
            tip << "\n" << dsp::StudioVoice::profileNames()[p] << ": " << dsp::StudioVoice::profileHint (p);
        profile.setTooltip (tip);
        split.setTooltip ("Replace Studio Voice with the effects it runs (EQ, Gate, Compressor, Saturation, Limiter) "
                          "at their current settings, to fine-tune them. Sounds the same; the automatic leveling is frozen at its current value");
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

    void resized() override
    {
        section.setBounds (getLocalBounds());
        on.setBounds (section.headerSlot());
        auto cc = section.content();
        profile.setBounds (cc.removeFromTop (20));
        {
            auto row = cc.removeFromBottom (20);
            split.setBounds (row.removeFromRight (juce::jmin (70, row.getWidth() / 3)));
            row.removeFromRight (6);
            learn.setBounds (row);
        }
        cc.removeFromBottom (4);
        infoArea = cc.removeFromBottom (14);
        cc.removeFromTop (2);
        amount.setBounds (cc.withSizeKeepingCentre (90, juce::jmin (cc.getHeight(), 80)));
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        if (infoArea.isEmpty()) return;
        g.setFont (theme::font (9.5f));
        g.setColour (theme::textFaint);
        g.drawFittedText (info, infoArea + section.getPosition(), juce::Justification::centred, 1, 0.75f);
    }

private:
    void timerCallback() override
    {
        // Live values, written only when they change visibly (one decimal for leveling, whole dB otherwise).
        // Learn button and its message (a result stays 4 s in the info line).
        const bool listening = fx.learnState == VoiceFx::Learn::listening;
        if (fx.learnState != shownState) { shownState = fx.learnState; messageUntil = juce::Time::getMillisecondCounter() + 4000; }
        learn.setText (listening ? "LISTENING ... " + juce::String (juce::roundToInt (fx.learnProgress * 100.0f)) + " %"
                                 : fx.learned->isOn() ? "MIC LEARNED" : "LEARN MY MIC");
        learn.setProgress (listening ? fx.learnProgress : -1.0f);
        learn.setLit (! listening && fx.learned->isOn());
        juce::String t;
        if (listening) t = "Talk normally until the bar is full";
        else if ((fx.learnState == VoiceFx::Learn::done || fx.learnState == VoiceFx::Learn::failed)
                 && juce::Time::getMillisecondCounter() < messageUntil) t = fx.learnMessage;
        else if (! fx.on->isOn() || fx.amount->get() <= 0.0f) t = "off";
        else
        {
            // Measured values, not settings: the leveling rides the voice slowly and the compression follows every
            // syllable. Shown as the mean of the last second, written once per second (like DSP Load), so it stays calm.
            sumLevel += fx.dsp.levelGain.load();
            sumGr += fx.dsp.compGr.load();
            if (++ticks >= 12 || shownLevel.isEmpty())
            {
                auto db = [] (float v) { return (v >= 0.05f ? "+" : v <= -0.05f ? "-" : "") + juce::String (std::abs (v), 1) + " dB"; };
                shownLevel = "LEVEL " + db (sumLevel / (float) ticks) + "    COMP " + db (-sumGr / (float) ticks);
                sumLevel = sumGr = 0.0f; ticks = 0;
            }
            t = shownLevel;
        }
        if (t != shownLevel) { shownLevel.clear(); sumLevel = sumGr = 0.0f; ticks = 0; }
        if (t != info) { info = t; repaint (infoArea + section.getPosition()); }
    }

    Engine& engine;
    int ch;
    VoiceFx& fx;
    Section section;
    Toggle on;
    Knob amount;
    ChoiceSegments profile;
    BlockButton learn, split;
    VoiceFx::Learn shownState = VoiceFx::Learn::idle;
    juce::uint32 messageUntil = 0;
    juce::Rectangle<int> infoArea;
    juce::String info;
    juce::String shownLevel;           // "LEVEL ... COMP ...", renewed once per second
    float sumLevel = 0.0f, sumGr = 0.0f;
    int ticks = 0;
};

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
class SaturationUnit final : public juce::Component, private juce::Timer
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

//==============================================================================
// De-Esser (27.11., like Pro-DS, only what is needed): THRESHOLD / RANGE / meter in the block, the rest in the window.
namespace dsui
{
/** The scrolling waveform of the window (like Pro-DS): the signal (grey), what the de-esser removes (in its colour),
    the reduction hanging from the top, the level of the sibilance band (thin line) and the threshold (dashed, drag
    it). Vertical axis in dB (-60 dB at the centre line, 0 dBFS at the edges). Reads DeEsserScope, which the audio
    thread fills only while this view exists. */
class Scope final : public juce::Component, public juce::SettableTooltipClient, private juce::Timer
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

//==============================================================================
// Reverb (26.11.): four spaces, DECAY / TONE / MIX in the block, the rest in the window.
namespace rvui
{
/** Picture of the reverb's envelope (level over time): pre-delay gap, build-up (diffusion), the decay of the mids
    (filled) and of the highs (line, shorter with a darker TONE). Drawn from the parameters (no audio): repaints only
    when one of them changes (checked 10 Hz). */
class Envelope final : public juce::Component, private juce::Timer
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

//==============================================================================
// Sidechain EQ (18.11.): another channel (the key) turns this one down where it is loud.
namespace scui
{
juce::String sourceLabel (const Engine& e, int src)
{
    if (! Engine::isSidechainSource (src)) return "Choose the key channel";
    const auto name = e.channelName (src);
    return "Key: " + channelCode (src) + (name.isNotEmpty() && name != channelCode (src) ? "  " + name : juce::String());
}

/** Menu of the channels that can be the key (active inputs, then outputs; not this channel). */
void showSourceMenu (UiContext& ctx, int channel, SidechainFx& sc, juce::Component& target)
{
    auto& e = ctx.engine;
    juce::PopupMenu m;
    m.addSectionHeader ("Make room for ...");
    const int cur = sc.sourceChannel();
    m.addItem ("None", true, cur < 0, [&sc] { sc.source->set (0.0f); });
    auto addRange = [&] (int from, int to, const juce::String& header)
    {
        bool any = false;
        for (int ch = from; ch < to; ++ch)
        {
            if (ch == channel || ! e.isChannelActive (ch)) continue;
            if (! any) { m.addSeparator(); m.addSectionHeader (header); any = true; }
            const auto name = e.channelName (ch);
            m.addItem (channelCode (ch) + "   " + name, true, cur == ch, [&sc, ch] { sc.source->set ((float) (ch + 1)); });
        }
    };
    addRange (0, kMaxInputs, "Inputs");
    addRange (kMaxInputs, kMaxInputs + kMaxBuses, "Outputs");
    m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&target));
}

/** Live curve of a Sidechain EQ: what it cuts right now (filled), in Auto mode the key's level per band (faint bars)
    and the LOW..HIGH region, in Bands mode each band's range at full key (dashed) and its dot. Repaints only when
    something it shows changed (checked 30 Hz). */
class Graph final : public juce::Component, private juce::Timer
{
public:
    explicit Graph (SidechainFx& f, bool large) : fx (f), big (large)
    {
        setInterceptsMouseClicks (false, false);
        // Frequencies and curves before the first paint: with freqs still 0, xOf gave -inf, the dashed stroke of
        // that path never ended (Path grew to ~6 GB and Hydra crashed, 19.11.).
        for (int i = 0; i < kPoints; ++i) freqs[(size_t) i] = (float) (20.0 * std::pow (1000.0, (double) i / (kPoints - 1)));
        timerCallback();
        startTimerHz (30);
    }

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        g.setColour (theme::bg);
        g.fillRoundedRectangle (r, 4.0f);
        r = r.reduced (3.0f, 3.0f);
        const auto st = fx.settings();
        const float bottom = shownBottom, top = shownTop;
        auto xOf = [&] (double f) { return r.getX() + r.getWidth() * (float) (std::log (f / 20.0) / std::log (1000.0)); };
        auto yOf = [&] (float db) { return juce::jmap (juce::jlimit (bottom, top, db), top, bottom, r.getY(), r.getBottom()); };
        const auto c = theme::fxSidechain;

        // Grid: 100 Hz, 1 kHz, 10 kHz; 0 dB.
        g.setColour (theme::textFaint.withAlpha (0.18f));
        for (double f : { 100.0, 1000.0, 10000.0 }) g.drawVerticalLine (juce::roundToInt (xOf (f)), r.getY(), r.getBottom());
        g.setColour (theme::textFaint.withAlpha (0.45f));
        g.drawHorizontalLine (juce::roundToInt (yOf (0.0f)), r.getX(), r.getRight());

        const bool autoMode = st.mode == dsp::SidechainEqSettings::autoMode;
        if (autoMode)
        {
            // Region that may be cut, and the key level per band (how loud the key is there).
            const float x0 = xOf (juce::jmin (st.loHz, st.hiHz)), x1 = xOf (juce::jmax (st.loHz, st.hiHz));
            g.setColour (c.withAlpha (0.06f));
            g.fillRect (juce::Rectangle<float>::leftTopRightBottom (x0, r.getY(), x1, r.getBottom()));
            const float bw = r.getWidth() / (float) dsp::SidechainEq::kAutoBands;
            for (int b = 0; b < dsp::SidechainEq::kAutoBands; ++b)
            {
                const float key = juce::jlimit (0.0f, 1.0f, (fx.dsp.shownAutoKey[(size_t) b].load() - st.sensDb) / dsp::SidechainEq::kKneeDb);
                if (key <= 0.0f) continue;
                const float x = xOf (dsp::SidechainEq::autoFreq (b));
                g.setColour (theme::textFaint.withAlpha (0.22f));
                g.fillRect (x - bw * 0.3f, r.getBottom() - r.getHeight() * 0.35f * key, bw * 0.6f, r.getHeight() * 0.35f * key);
            }
        }
        else
        {
            // What each band does at full key (dashed), its spot.
            juce::Path full;
            for (int i = 0; i < kPoints; ++i)
            {
                const float x = xOf (freqs[(size_t) i]), y = yOf (fullDb[(size_t) i]);
                if (i == 0) full.startNewSubPath (x, y); else full.lineTo (x, y);
            }
            juce::Path dashed;
            const float dash[] = { 3.0f, 3.0f };
            if (theme::dashable (full)) juce::PathStrokeType (1.0f).createDashedStroke (dashed, full, dash, 2);
            g.setColour (c.withAlpha (0.55f));
            g.fillPath (dashed);
            for (int b = 0; b < dsp::SidechainEqSettings::kBands; ++b)
            {
                const auto& band = st.bands[(size_t) b];
                if (! band.on) continue;
                const float x = xOf (band.freq), y = yOf (band.rangeDb * st.amount);
                g.setColour (theme::bandColour (b));
                g.fillEllipse (x - 3.0f, y - 3.0f, 6.0f, 6.0f);
            }
        }

        // The cut right now.
        juce::Path curve, area;
        for (int i = 0; i < kPoints; ++i)
        {
            const float x = xOf (freqs[(size_t) i]), y = yOf (liveDb[(size_t) i]);
            if (i == 0) { curve.startNewSubPath (x, y); area.startNewSubPath (x, yOf (0.0f)); }
            else curve.lineTo (x, y);
            area.lineTo (x, y);
        }
        area.lineTo (xOf (freqs.back()), yOf (0.0f));
        area.closeSubPath();
        g.setColour (c.withAlpha (fx.on->isOn() ? 0.28f : 0.10f));
        g.fillPath (area);
        g.setColour (fx.on->isOn() ? c : c.withAlpha (0.4f));
        g.strokePath (curve, juce::PathStrokeType (big ? 2.0f : 1.5f));

        if (big)
        {
            g.setFont (theme::font (10.0f));
            g.setColour (theme::textFaint);
            for (double f : { 100.0, 1000.0, 10000.0 })
                g.drawText (f >= 1000.0 ? juce::String ((int) (f / 1000.0)) + "k" : juce::String ((int) f),
                            juce::Rectangle<float> (xOf (f) + 3.0f, r.getBottom() - 13.0f, 30.0f, 12.0f), juce::Justification::centredLeft);
            for (float db : { 0.0f, bottom * 0.5f, bottom })
                g.drawText (juce::String (juce::roundToInt (db)) + " dB", juce::Rectangle<float> (r.getX() + 3.0f, yOf (db) - (db == bottom ? 13.0f : 1.0f), 50.0f, 12.0f),
                            juce::Justification::centredLeft);
        }
        if (fx.sourceChannel() < 0)
        {
            g.setColour (theme::textDim);
            g.setFont (theme::font (big ? 12.0f : 10.5f));
            g.drawFittedText ("Choose the channel to make room for", getLocalBounds().reduced (6), juce::Justification::centred, 2);
        }
    }

private:
    static constexpr int kPoints = 96;

    void timerCallback() override
    {
        const auto st = fx.settings();
        // Signature of what is shown: the live gains (0.1 dB steps), the settings, the key bars.
        uint64_t sig = 1469598103934665603ull;
        auto mix = [&sig] (int64_t v) { sig = (sig ^ (uint64_t) v) * 1099511628211ull; };
        for (auto& a : fx.dsp.shownAuto) mix (juce::roundToInt (a.load() * 10.0f));
        for (auto& a : fx.dsp.shownBand) mix (juce::roundToInt (a.load() * 10.0f));
        if (st.mode == dsp::SidechainEqSettings::autoMode)
            for (auto& a : fx.dsp.shownAutoKey) mix (juce::roundToInt (juce::jlimit (0.0f, 1.0f, (a.load() - st.sensDb) / dsp::SidechainEq::kKneeDb) * 20.0f));
        for (auto* p : { fx.on, fx.source, fx.mode, fx.amount, fx.depth, fx.sens, fx.lo, fx.hi }) mix ((int64_t) p->getVersion());
        for (auto& b : fx.bands) for (auto* p : { b.on, b.type, b.freq, b.q, b.range }) mix ((int64_t) p->getVersion());
        if (sig == shownSig) return;
        shownSig = sig;
        fx.dsp.response (freqs.data(), liveDb.data(), kPoints, st, true);
        fx.dsp.response (freqs.data(), fullDb.data(), kPoints, st, false);
        // Scale: down to the deepest cut that can happen (at least -6 dB), up to the highest boost (at least +2 dB).
        float lowest = st.mode == dsp::SidechainEqSettings::autoMode ? -st.depthDb * st.amount : 0.0f, highest = 0.0f;
        for (int i = 0; i < kPoints; ++i) { lowest = juce::jmin (lowest, fullDb[(size_t) i], liveDb[(size_t) i]); highest = juce::jmax (highest, fullDb[(size_t) i], liveDb[(size_t) i]); }
        shownBottom = juce::jmin (-6.0f, std::floor ((lowest - 1.0f) / 3.0f) * 3.0f);
        shownTop = juce::jmax (2.0f, std::ceil ((highest + 1.0f) / 3.0f) * 3.0f);
        repaint();
    }

    SidechainFx& fx;
    bool big;
    std::array<float, kPoints> freqs {}, liveDb {}, fullDb {};
    float shownBottom = -9.0f, shownTop = 2.0f;
    uint64_t shownSig = 0;
};

/** Settings window: key, mode, timing, the live curve; Auto: depth, sensitivity, region; Bands: six band columns. */
class Panel final : public AdvancedPanel
{
public:
    Panel (UiContext& c, int ch, SidechainFx& f)
        : ctx (c), channel (ch), fx (f), graph (f, true),
          on (c, *f.on, "ON", theme::fxSidechain),
          mode (c, *f.mode, theme::fxSidechain, { "AUTO", "BANDS" }),
          amount (c, *f.amount, "AMOUNT", theme::fxSidechain), attack (c, *f.attack, "ATTACK", theme::fxSidechain),
          release (c, *f.release, "RELEASE", theme::fxSidechain),
          depth (c, *f.depth, "DEPTH", theme::fxSidechain), sens (c, *f.sens, "SENSITIVITY", theme::fxSidechain),
          lo (c, *f.lo, "LOW", theme::fxSidechain), hi (c, *f.hi, "HIGH", theme::fxSidechain)
    {
        showValues ({ &amount, &attack, &release, &depth, &sens, &lo, &hi });
        for (juce::Component* x : std::initializer_list<juce::Component*> { &graph, &on, &mode, &source, &amount, &attack, &release,
                                                                           &depth, &sens, &lo, &hi, &info })
            addAndMakeVisible (x);
        source.onClick = [this] { showSourceMenu (ctx, channel, fx, source); };
        source.setTooltip ("The channel that should be heard better (e.g. your microphone): while it is loud, this channel is turned down where it has its energy");
        mode.setTooltip ("AUTO: cuts exactly where the key is loud right now (spectral). BANDS: up to six bands you set, each listens to the key in its own region");
        depth.setTooltip ("Deepest cut (Auto): reached when the key is 12 dB above the sensitivity in a band");
        sens.setTooltip ("Key level (per band) from which cutting starts. Lower = reacts to quieter keys");
        lo.setTooltip ("Lowest frequency that may be cut (Auto)");
        hi.setTooltip ("Highest frequency that may be cut (Auto)");
        amount.setTooltip ("How much of it is applied: 0 % = nothing");
        attack.setTooltip ("How fast it cuts when the key gets loud");
        release.setTooltip ("How fast it comes back when the key gets quiet");
        info.setText ("Sidechain EQ\nMakes room for another channel (the key): while the key is loud, this channel is turned down "
                      "where the key has its energy, so the key can be heard better. E.g. on the music: key = your microphone.\n\n"
                      "AUTO: 24 bands follow the key's spectrum (like Trackspacer).\nBANDS: up to six bands (bell / shelves) with their "
                      "own frequency, Q, range and threshold; a positive range boosts instead.\n\n"
                      "The key is taken after the key channel's effects (before its fader). Zero latency.");
        for (int b = 0; b < dsp::SidechainEqSettings::kBands; ++b)
        {
            auto& bp = f.bands[(size_t) b];
            const auto bc = theme::bandColour (b);
            auto col = std::make_unique<BandColumn>();
            col->on = std::make_unique<Toggle> (c, *bp.on, "ON", bc);
            col->type = std::make_unique<ChoiceSegments> (c, *bp.type, bc, juce::StringArray { "BELL", "LOW", "HIGH" });
            col->freq = std::make_unique<Knob> (c, *bp.freq, "FREQ", bc);
            col->q = std::make_unique<Knob> (c, *bp.q, "Q", bc);
            col->range = std::make_unique<Knob> (c, *bp.range, "RANGE", bc);
            col->thr = std::make_unique<Knob> (c, *bp.thr, "THRESH", bc);
            col->type->setTooltip ("Bell, low shelf or high shelf; it listens to the key in the same region");
            col->range->setTooltip ("Gain at full key: negative = cut (makes room), positive = boost");
            col->thr->setTooltip ("Key level in this band's region from which it starts (full range 12 dB above)");
            showValues ({ col->freq.get(), col->q.get(), col->range.get(), col->thr.get() });
            for (juce::Component* x : std::initializer_list<juce::Component*> { col->on.get(), col->type.get(), col->freq.get(), col->q.get(),
                                                                               col->range.get(), col->thr.get() })
                addChildComponent (x);
            columns.push_back (std::move (col));
        }
        shownMode = -1;
        tick();
        setSize (kWidth, heightFor (juce::roundToInt (f.mode->get())));
    }

    void resized() override
    {
        cards.clear();
        auto r = getLocalBounds().reduced (kPad);
        auto top = r.removeFromTop (kTop);
        auto keyCard = top.removeFromLeft (330);
        {
            auto k = card (keyCard, "Key");
            on.setBounds (captionSlot (keyCard, 44));
            info.setBounds (captionSlot (keyCard, 20, 52).withSizeKeepingCentre (InfoButton::kSize, InfoButton::kSize));
            source.setBounds (k.removeFromTop (24));
            k.removeFromTop (6);
            mode.setBounds (k.removeFromTop (22));
            k.removeFromTop (6);
            rowLayout (k.withSizeKeepingCentre (k.getWidth(), juce::jmin (k.getHeight(), kKnobs)), { &amount, &attack, &release });
        }
        top.removeFromLeft (kGap);
        graph.setBounds (card (top, "Now"));
        r.removeFromTop (kGap);

        const bool bands = shownMode == dsp::SidechainEqSettings::bandsMode;
        for (juce::Component* x : std::initializer_list<juce::Component*> { &depth, &sens, &lo, &hi }) x->setVisible (! bands);
        if (! bands)
        {
            rowLayout (card (r.removeFromTop (kCardHeight), "Auto"), { &depth, &sens, &lo, &hi });
            return;
        }
        const int n = (int) columns.size();
        const int w = (r.getWidth() - kGap * (n - 1)) / n;
        for (int b = 0; b < n; ++b)
        {
            auto& col = *columns[(size_t) b];
            auto area = r.removeFromLeft (w);
            r.removeFromLeft (kGap);
            auto k = card (area, "Band " + juce::String (b + 1));
            col.on->setBounds (captionSlot (area, 40));
            col.type->setBounds (k.removeFromTop (20));
            k.removeFromTop (4);
            auto row1 = k.removeFromTop (k.getHeight() / 2);
            rowLayout (row1, { col.freq.get(), col.q.get() }, 2);
            rowLayout (k, { col.range.get(), col.thr.get() }, 2);
        }
    }

    void tick() override
    {
        source.text = sourceLabel (ctx.engine, fx.sourceChannel());
        source.colour = fx.sourceChannel() < 0 ? theme::warn : theme::text;
        source.repaint();
        const int m = juce::roundToInt (fx.mode->get());
        if (m != shownMode)
        {
            shownMode = m;
            for (auto& col : columns)
                for (juce::Component* x : std::initializer_list<juce::Component*> { col->on.get(), col->type.get(), col->freq.get(), col->q.get(),
                                                                                   col->range.get(), col->thr.get() })
                    x->setVisible (m == dsp::SidechainEqSettings::bandsMode);
            if (auto* w = findParentComponentOfClass<juce::ResizableWindow>()) w->setContentComponentSize (kWidth, heightFor (m));
            else setSize (kWidth, heightFor (m));
            resized();
            repaint();
        }
        // Bands that are off are dimmed.
        for (size_t b = 0; b < columns.size(); ++b)
        {
            const float a = fx.bands[b].on->isOn() ? 1.0f : 0.4f;
            for (juce::Component* x : std::initializer_list<juce::Component*> { columns[b]->type.get(), columns[b]->freq.get(), columns[b]->q.get(),
                                                                               columns[b]->range.get(), columns[b]->thr.get() })
                if (x->getAlpha() != a) x->setAlpha (a);
        }
    }

private:
    static constexpr int kWidth = 900, kTop = 200, kBandsHeight = kCaption + 20 + 4 + 2 * 92 + 8;
    static int heightFor (int m)
    {
        return 2 * kPad + kTop + kGap + (m == dsp::SidechainEqSettings::bandsMode ? kBandsHeight : kCardHeight);
    }
    struct BandColumn
    {
        std::unique_ptr<Toggle> on;
        std::unique_ptr<ChoiceSegments> type;
        std::unique_ptr<Knob> freq, q, range, thr;
    };

    UiContext& ctx;
    int channel;
    SidechainFx& fx;
    Graph graph;
    Toggle on;
    ChoiceSegments mode;
    Chip source;
    Knob amount, attack, release, depth, sens, lo, hi;
    InfoButton info;
    std::vector<std::unique_ptr<BandColumn>> columns;
    int shownMode = -1;
};
} // namespace scui

/** Sidechain EQ block: key channel (chip), AUTO / BANDS, the live curve, AMOUNT (+ DEPTH in Auto). */
class SidechainUnit final : public juce::Component, private juce::Timer
{
public:
    SidechainUnit (UiContext& c, int ch, SidechainFx& f, const juce::String& title)
        : ctx (c), channel (ch), fx (f), section (title, theme::fxSidechain), graph (f, false),
          on (c, *f.on, "ON", theme::fxSidechain), mode (c, *f.mode, theme::fxSidechain, { "AUTO", "BANDS" }),
          amount (c, *f.amount, "AMOUNT", theme::fxSidechain), depth (c, *f.depth, "DEPTH", theme::fxSidechain)
    {
        addAndMakeVisible (section);
        for (juce::Component* x : std::initializer_list<juce::Component*> { &on, &source, &mode, &graph, &amount, &depth })
            section.addAndMakeVisible (x);
        section.enableGear ([this, title]
        {
            ctx.openPanel (std::make_unique<scui::Panel> (ctx, channel, fx), title + "  -  " + ctx.engine.channelName (channel));
        });
        source.onClick = [this] { scui::showSourceMenu (ctx, channel, fx, source); };
        source.setTooltip ("The channel that should be heard better (e.g. your microphone): while it is loud, this one is turned down where it has its energy");
        mode.setTooltip ("AUTO: cuts exactly where the key is loud (spectral). BANDS: your own dynamic bands (settings window)");
        amount.setTooltip ("How much room it makes: 0 % = nothing");
        depth.setTooltip ("Deepest cut (Auto)");
        tick();
        startTimerHz (5);
    }

    Section& getSection() noexcept { return section; }

    void resized() override
    {
        section.setBounds (getLocalBounds());
        on.setBounds (section.headerSlot());
        auto r = section.content();
        source.setBounds (r.removeFromTop (22));
        r.removeFromTop (4);
        mode.setBounds (r.removeFromTop (20));
        r.removeFromTop (6);
        const bool autoMode = shownMode == dsp::SidechainEqSettings::autoMode;
        auto knobs = r.removeFromRight (autoMode ? 112 : 56);
        const int kh = juce::jmin (knobs.getHeight(), 66);
        if (autoMode) depth.setBounds (knobs.removeFromRight (56).withSizeKeepingCentre (56, kh));
        amount.setBounds (knobs.withSizeKeepingCentre (56, kh));
        depth.setVisible (autoMode);
        r.removeFromRight (4);
        graph.setBounds (r);
        graph.setVisible (r.getHeight() >= 16);
    }

private:
    void timerCallback() override { tick(); }
    void tick()
    {
        const auto text = scui::sourceLabel (ctx.engine, fx.sourceChannel());
        if (text != source.text) { source.text = text; source.colour = fx.sourceChannel() < 0 ? theme::warn : theme::text; source.repaint(); }
        if (const int m = juce::roundToInt (fx.mode->get()); m != shownMode) { shownMode = m; resized(); }
    }

    UiContext& ctx;
    int channel;
    SidechainFx& fx;
    Section section;
    scui::Graph graph;
    Toggle on;
    Chip source;
    ChoiceSegments mode;
    Knob amount, depth;
    int shownMode = -1;
};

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

//==============================================================================
/** Height of the blocks in the inspector's chain the last time it was laid out (the effect browser renders the
    block it drags at this height). */
int gRackHeight = 186;

/** A built-in effect's block in an effect chain (also rendered as the picture dragged out of the effect browser). */
struct BuiltUnit
{
    std::unique_ptr<juce::Component> comp;
    Section* section = nullptr;
    int width = 0;
    std::function<void()> tick;
};

std::unique_ptr<BuiltUnit> makeBuiltinUnit (UiContext& ctx, int channel, Fx f, int k, juce::Colour colour, const juce::String& title)
{
    auto made = std::make_unique<BuiltUnit>();
    auto& u = *made;
    auto& e = ctx.engine;
    const bool isInput = channel < kMaxInputs || isRecTrackChannel (channel);
    Section* sec = nullptr;
        switch (f)
        {
            case Fx::eq:
            {
                auto& eq = e.fxOf (channel).eqs[(size_t) k];
                auto unit = std::make_unique<EqSection> (ctx, eq, colour, channel, k, title);
                sec = &unit->getSection();
                u.width = isInput ? 520 : 560;
                u.comp = std::move (unit);
                break;
            }
            case Fx::gate:
            {
                auto g = std::make_unique<GateUnit> (ctx, e.fxOf (channel), k, title);
                sec = &g->section;
                u.width = 150;
                u.comp = std::move (g);
                break;
            }
            case Fx::denoiser:
            {
                auto d = std::make_unique<DenoiserUnit> (ctx, e.fxOf (channel), k, title);
                sec = &d->section;
                u.tick = [p = d.get()] { p->tick(); };
                u.width = 140;
                u.comp = std::move (d);
                break;
            }
            case Fx::comp:
            {
                auto channelName = [&ctx, channel]
                {
                    return ctx.engine.channelName (channel);
                };
                auto& comp = e.fxOf (channel).comps[(size_t) k];
                auto c = std::make_unique<CompUnit> (ctx, comp, channelName, title);
                sec = &c->section;
                u.width = 200;
                u.comp = std::move (c);
                break;
            }
            case Fx::limiter:
            {
                auto& lim = e.fxOf (channel).limiters[(size_t) k];
                auto l = std::make_unique<LimiterUnit> (ctx, lim, title);
                sec = &l->section;
                u.width = 130;
                u.comp = std::move (l);
                break;
            }
            case Fx::utility:
            {
                auto channelName = [&ctx, channel]
                {
                    return ctx.engine.channelName (channel);
                };
                auto& ut = e.fxOf (channel).utilities[(size_t) k];
                auto p = std::make_unique<UtilityUnit> (ctx, ut, channelName, title);
                sec = &p->getSection();
                u.width = 190;
                u.comp = std::move (p);
                break;
            }
            case Fx::transpose:
            {
                auto t = std::make_unique<TransposeUnit> (ctx, e.fxOf (channel), title);
                sec = &t->getSection();
                u.tick = [p = t.get()] { p->tick(); };
                u.width = 190;
                u.comp = std::move (t);
                break;
            }
            case Fx::stems:
            {
                auto st = std::make_unique<StemsUnit> (ctx, e.fxOf (channel), title);
                sec = &st->getSection();
                sec->tag = "BETA";
                u.tick = [p = st.get()] { p->tick(); };
                u.width = 300;
                u.comp = std::move (st);
                break;
            }
            case Fx::correction:
            {
                auto c = std::make_unique<CorrectionSection> (ctx, channel, k, title, colour);
                sec = &c->getSection();
                u.width = 230;
                u.comp = std::move (c);
                break;
            }
            case Fx::headphone:
            {
                auto c = std::make_unique<HeadphoneSection> (ctx, channel, k, title);
                sec = &c->getSection();
                u.width = 290;
                u.comp = std::move (c);
                break;
            }
            case Fx::voice:
            {
                auto v = std::make_unique<VoiceUnit> (ctx, channel, k, title);
                sec = &v->getSection();
                u.width = 270;
                u.comp = std::move (v);
                break;
            }
            case Fx::saturation:
            {
                auto s = std::make_unique<SaturationUnit> (ctx, e.fxOf (channel), e.fxOf (channel).saturations[(size_t) k], title);
                sec = &s->section;
                u.width = 250;
                u.comp = std::move (s);
                break;
            }
            case Fx::reverb:
            {
                auto s = std::make_unique<ReverbUnit> (ctx, e.fxOf (channel), e.fxOf (channel).reverbs[(size_t) k], title);
                sec = &s->getSection();
                u.width = 280;
                u.comp = std::move (s);
                break;
            }
            case Fx::deesser:
            {
                auto s = std::make_unique<DeEsserUnit> (ctx, e.fxOf (channel), e.fxOf (channel).deessers[(size_t) k], title);
                sec = &s->section;
                u.width = 190;
                u.comp = std::move (s);
                break;
            }
            case Fx::sidechain:
            {
                if (k >= kScInstances) break;
                auto s = std::make_unique<SidechainUnit> (ctx, channel, e.fxOf (channel).sidechains[(size_t) k], title);
                sec = &s->getSection();
                u.width = 280;
                u.comp = std::move (s);
                break;
            }
            default: break;
        }
    if (u.comp == nullptr) return nullptr;
    u.section = sec;
    return made;
}

void drawPluginPlate (juce::Graphics&, juce::Rectangle<float>, juce::Colour, const juce::String& vendor, const juce::String& facts, bool hover);
juce::String pluginFacts (int ins, int outs, bool midi, double latencyMs);

/** A plugin in the effect chain, built like the built-in blocks (26.11., wish of the user: "the same style"): a Section
    with the plugin's name as title in the channel's colour, a VST3 / INSTRUMENT tag, the expand symbol (opens the
    plugin's editor), the ON switch (bypass) and the trash can, drag by the header like every block. Inside a plate
    with the maker and what the plugin has (channels, MIDI, latency); clicking the plate opens the editor too,
    dragging it moves the block. */
class PluginCard final : public juce::Component, public juce::SettableTooltipClient
{
public:
    PluginCard (PluginSlot& s, juce::Colour a);
    void refresh();
    void resized() override;
    void openEditor();
    /** Width the block wants: room for its title, between the narrowest and the widest plugin block. */
    int preferredWidth() const { return juce::jlimit (200, 260, section.minimumWidth()); }

    Section section;

private:
    /** ON / OFF of the plugin (its bypass flag; not a parameter, so not MIDI-learnable): drawn like a block's ON toggle. */
    struct Switch final : juce::Component, juce::SettableTooltipClient
    {
        std::function<bool()> isOn;
        std::function<void()> onClick;
        juce::Colour colour;
        bool hover = false;
        void paint (juce::Graphics& g) override
        {
            auto r = getLocalBounds().toFloat().reduced (1.0f);
            const bool on = isOn && isOn();
            if (theme::deep())
            {
                const float h = juce::jmin (18.0f, r.getHeight());
                auto line = r.withSizeKeepingCentre (r.getWidth(), h);
                theme::drawSwitch (g, line.withLeft (line.getRight() - h * 1.8f), on ? 1.0f : 0.0f, colour, hover, true);
                return;
            }
            g.setColour ((hover ? theme::raised.brighter (0.08f) : theme::raised).interpolatedWith (colour, on ? 1.0f : 0.0f));
            g.fillRoundedRectangle (r, 5.0f);
            if (! on) { g.setColour (theme::outline); g.drawRoundedRectangle (r, 5.0f, 1.0f); }
            g.setColour (on ? theme::bg : theme::textDim);
            g.setFont (theme::font (juce::jmin (11.5f, r.getHeight() * 0.6f), true));
            g.drawText ("ON", r, juce::Justification::centred);
        }
        void mouseUp (const juce::MouseEvent& e) override { if (e.mouseWasClicked() && ! e.mods.isPopupMenu() && onClick) onClick(); }
        void mouseEnter (const juce::MouseEvent&) override { hover = true; repaint(); }
        void mouseExit (const juce::MouseEvent&) override  { hover = false; repaint(); }
    };

    /** The plate inside the block: maker, what the plugin has, "click to open". */
    struct Plate final : juce::Component, juce::SettableTooltipClient
    {
        explicit Plate (PluginCard& c) : card (c) { setMouseCursor (juce::MouseCursor::PointingHandCursor); }
        void paint (juce::Graphics& g) override;
        void mouseDown (const juce::MouseEvent& e) override;
        void mouseDrag (const juce::MouseEvent& e) override;
        void mouseUp (const juce::MouseEvent& e) override;
        void mouseEnter (const juce::MouseEvent&) override { hover = true; repaint(); }
        void mouseExit (const juce::MouseEvent&) override  { hover = false; repaint(); }
        PluginCard& card;
        juce::String vendor, facts;
        bool hover = false;
    };

    PluginSlot& slot;
    juce::Colour accent;
    Switch bypass;
    Plate plate { *this };
};

/** The effect chain of a channel (inspector): plugins and built-in effects side by side in processing order.
    Every block can be moved (drag its header / card); right-click a block: copy, cut, paste, duplicate,
    delete; right-click the empty space: copy / paste the whole chain, add effects. The row scrolls sideways.
    While the chain is bypassed (inspector header) the blocks are drawn dimmed. */
class FxRack final : public juce::Component, public juce::DragAndDropTarget, private juce::Timer
{
public:
    FxRack (UiContext& c, int ch, std::function<void()> scan)
        : ctx (c), channel (ch), chain (c.engine.chainFor (ch)),
          colour (channelColour (ch)),
          bypass (*c.engine.fxOf (ch).fxBypass),
          onScan (std::move (scan))
    {
        view.setViewedComponent (&row, false);
        view.setScrollBarsShown (false, true);
        view.setScrollBarThickness (8);
        view.setSingleStepSizes (40, 40);
        addAndMakeVisible (view);
        row.onMenu = [this] { showChainMenu(); };
        plus.colour = colour;
        plus.card = true;
        plus.setTooltip ("Add an effect or a VST3 plugin at the end of the chain");
        plus.onClick = [this] { showAddMenu (plus); };
        plus.setComponentID ("fx.add");
        row.addAndMakeVisible (plus);
        addChip.showArrow = false;
        addChip.centred = true;
        addChip.onClick = [this] { showAddMenu (addChip); };
        row.addAndMakeVisible (addChip);
        row.addAndMakeVisible (emptyInfo);
        emptyInfo.setText ("Effect chain\nEverything here runs left to right, with no added buffering, before the fader (PRE) "
                           "or after it (POST, next to BYPASS). "
                           "Add built-in effects (EQ, gate, compressor, utility, ...) as often as you like and VST3 plugins in any order; "
                           "drag a header or a card to move it, or drag effects and presets in from the effect browser (right edge).\n\n"
                           "Click a block to select it, Ctrl+click / Shift+click for several: Ctrl+C, Ctrl+X, Ctrl+V, Ctrl+D, Delete. "
                           "Right-click a block: copy, cut, paste, duplicate, delete, presets. Right-click the empty space: the whole chain, chain presets.");
        row.paintOver = [this] (juce::Graphics& g) { paintSelection (g); };
        row.paintBehind = [this] (juce::Graphics& g) { paintGlow (g); };
        row.addMouseListener (this, true);
        setWantsKeyboardFocus (true);
        rebuild();
        startTimerHz (20);
    }

    ~FxRack() override { stopTimer(); row.removeMouseListener (this); }

    //--------------------------------------------------------------------------
    // Selection: click a block, Ctrl+click adds / removes one, Shift+click the range from the last clicked one.
    void mouseDown (const juce::MouseEvent& e) override
    {
        if (e.mods.isPopupMenu()) return;   // the block menu selects (showBlockMenu)
        const int i = unitAt (e);
        if (i < 0)
        {
            if (e.eventComponent == &row && ! selection.empty()) { selection.clear(); showSelection(); }
        }
        else if (e.mods.isCommandDown())
        {
            if (auto it = std::find (selection.begin(), selection.end(), i); it != selection.end()) selection.erase (it);
            else selection.push_back (i);
            anchor = i;
        }
        else if (e.mods.isShiftDown() && anchor >= 0)
        {
            selection.clear();
            for (int k = juce::jmin (anchor, i); k <= juce::jmax (anchor, i); ++k) selection.push_back (k);
        }
        else
        {
            selection = { i };
            anchor = i;
        }
        showSelection();
        // Keys (Ctrl+C ...) go to the chain, unless the click went to something that types (a value editor).
        if (e.eventComponent != nullptr && ! e.eventComponent->getWantsKeyboardFocus()) grabKeyboardFocus();
    }

    bool keyPressed (const juce::KeyPress& k) override
    {
        const bool cmd = k.getModifiers().isCommandDown() && ! k.getModifiers().isAltDown();
        const int code = k.getKeyCode();
        if (cmd && (code == 'A' || code == 'a'))
        {
            selection.clear();
            for (int i = 0; i < chain.size(); ++i) selection.push_back (i);
            anchor = 0;
            showSelection();
            return true;
        }
        if (cmd && (code == 'V' || code == 'v')) { pasteAfterSelection(); return true; }
        if (selection.empty())
            return false;
        if (cmd && (code == 'C' || code == 'c')) { copySelection(); return true; }
        if (cmd && (code == 'X' || code == 'x')) { copySelection(); deleteSelection(); return true; }
        if (cmd && (code == 'D' || code == 'd')) { duplicateSelection(); return true; }
        if (! cmd && (k == juce::KeyPress::deleteKey || k == juce::KeyPress::backspaceKey)) { deleteSelection(); return true; }
        if (k == juce::KeyPress::escapeKey) { selection.clear(); showSelection(); return true; }
        return false;
    }

    //--------------------------------------------------------------------------
    // Dropping effects / presets from the effect browser: a line shows where it lands.
    bool isInterestedInDragSource (const SourceDetails& d) override { return fxdrag::isFxDrag (d.description); }
    void itemDragEnter (const SourceDetails& d) override { itemDragMove (d); }
    void itemDragMove (const SourceDetails& d) override
    {
        // Like moving a block in the chain: the blocks make room (animated) where the dragged one's left edge is
        // nearest to a place. The picture hangs at the mouse by its header (fxdrag::kGrab).
        const int left = d.localPosition.x - view.getX() + view.getViewPositionX() - fxdrag::kGrabX;
        int target = 0, cx = 0, best = std::abs (left);
        for (int i = 0; i < (int) units.size(); ++i)
        {
            cx += units[(size_t) i].width + kGap;
            if (std::abs (left - cx) < best) { best = std::abs (left - cx); target = i + 1; }
        }
        dropAllowed = fxdrag::canAdd (ctx.engine, channel, d.description);
        const int w = juce::jmax (60, (int) d.description.getProperty ("width", 160));
        const int want = dropAllowed ? target : -2;   // -2: not allowed here, no room is made (grey line instead)
        if (want != externalDrop || w != externalWidth)
        {
            externalDrop = want;
            externalWidth = w;
            layoutUnits (true);
            row.repaint();
        }
        dropLeft = left;
        view.autoScroll (d.localPosition.x - view.getX(), d.localPosition.y - view.getY(), 40, 10);
    }
    void itemDragExit (const SourceDetails&) override
    {
        externalDrop = -1;
        layoutUnits (true);
        row.repaint();
    }
    void itemDropped (const SourceDetails& d) override
    {
        const int place = externalDrop;
        externalDrop = -1;
        if (place < 0) { layoutUnits (true); row.repaint(); return; }
        const int at = juce::isPositiveAndBelow (place, (int) units.size()) ? units[(size_t) place].slot : chain.size();
        const int from = juce::jmax (0, dropLeft);
        juce::Component::SafePointer<FxRack> safe (this);
        // Keeps the gap open until the new block is there; it then glides from where it was let go into it.
        externalDrop = place;
        fxdrag::add (ctx, channel, d.description, at, this, [safe, from] (int first, int n)
        {
            if (safe == nullptr) return;
            safe->externalDrop = -1;
            safe->selection.clear();
            for (int k = 0; k < n; ++k) safe->selection.push_back (first + k);
            safe->anchor = first;
            safe->landAt = first;
            safe->landFromX = from;
            safe->rebuild();
        });
        // Asked first (a note) or nothing was added: the timer closes the gap once nothing is open any more.
    }

    void resized() override
    {
        view.setBounds (getLocalBounds());
        layoutUnits();
    }

    void updateMeters() { for (auto& u : units) if (u.tick) u.tick(); }

    void unitDragged (int index, int x)
    {
        auto& u = units[(size_t) index];
        const int total = contentWidth (false);
        animator.forget (*u.comp);
        u.comp->setTopLeftPosition (juce::jlimit (0, juce::jmax (0, total - u.width), x), 0);
        // Drop slot: the place whose position is nearest to the dragged block's left edge. (Comparing centres
        // made the first place unreachable for a block wider than its neighbour: its centre can't get past it.)
        const int left = u.comp->getX();
        int target = 0, cx = 0, best = std::abs (left);
        int slot = 0;
        for (int i = 0; i < (int) units.size(); ++i)
        {
            if (i == index) continue;
            cx += units[(size_t) i].width + kGap;
            ++slot;
            if (std::abs (left - cx) < best) { best = std::abs (left - cx); target = slot; }
        }
        if (dragIndex != index || dropIndex != target)
        {
            dragIndex = index;
            dropIndex = target;
            layoutUnits (true);
        }
        view.autoScroll (u.comp->getX() - view.getViewPositionX() + u.width / 2, 10, 30, 8);
    }

    void unitDropped (int index)
    {
        const int to = dropIndex;
        const int droppedAt = juce::isPositiveAndBelow (index, (int) units.size()) ? units[(size_t) index].comp->getX() : 0;
        dragIndex = dropIndex = -1;
        if (to < 0 || to == index)
        {
            layoutUnits (true);
            return;
        }
        // Rebuilding destroys the unit whose mouse handler called us: do it afterwards. The moved block
        // then glides from where it was let go into its place.
        later ([index, to, droppedAt] (FxRack& r) { r.chain.move (index, to); r.landAt = to; r.landFromX = droppedAt; r.selection = { to }; r.anchor = to; });
    }

private:
    struct Unit
    {
        std::unique_ptr<juce::Component> comp;
        int width = 0;
        int slot = 0;           // index in the chain
        float alpha = 1.0f;     // dimmed while the block is off or the chain is bypassed
        std::function<void()> tick;
        Section* section = nullptr;     // built-in effect: its card (drawn selected); plugins: card below
    };

    /** The row behind the blocks: a right-click on empty space opens the chain menu. Draws the selection
        and the drop line over the blocks. */
    struct Row final : juce::Component
    {
        std::function<void()> onMenu;
        std::function<void (juce::Graphics&)> paintBehind, paintOver;
        void mouseDown (const juce::MouseEvent& e) override { if (e.mods.isPopupMenu() && onMenu) onMenu(); }
        void paint (juce::Graphics& g) override { if (paintBehind) paintBehind (g); }
        void paintOverChildren (juce::Graphics& g) override { if (paintOver) paintOver (g); }
    };

    int unitAt (const juce::MouseEvent& e)
    {
        const auto p = e.getEventRelativeTo (&row).getPosition();
        for (auto& u : units)
            if (u.comp->getBounds().contains (p)) return u.slot;
        return -1;
    }

    bool isSelected (int slot) const { return std::find (selection.begin(), selection.end(), slot) != selection.end(); }

    std::vector<int> sortedSelection() const
    {
        auto v = selection;
        std::sort (v.begin(), v.end());
        return v;
    }

    /** Soft glow behind the selected blocks (their cards draw the rest, drawSelectedCard). */
    void paintGlow (juce::Graphics& g)
    {
        for (auto& u : units)
            if (isSelected (u.slot) && u.comp->isVisible())
            {
                const auto c = u.section != nullptr ? u.section->colour : colour;
                const auto card = u.comp->getBounds().toFloat().reduced (3.0f);
                juce::Path p;
                if (theme::deep())
                {
                    // Only the top line glows (outward, above the card); without glow nothing here.
                    if (! theme::glow) continue;
                    p.addRectangle (card.withHeight (theme::kSelectedLine).reduced (4.0f, 0.0f));
                    juce::DropShadow (c.withAlpha (0.42f), 10, {}).drawForPath (g, p);
                    continue;
                }
                p.addRoundedRectangle (card, 6.0f);
                juce::DropShadow (c.withAlpha (0.45f), 16, {}).drawForPath (g, p);
            }
    }

    /** Pushes the selection into the cards and repaints. */
    void showSelection()
    {
        for (auto& u : units)
        {
            const bool sel = isSelected (u.slot);
            if (u.section != nullptr && u.section->selected != sel) { u.section->selected = sel; u.section->repaint(); }
        }
        row.repaint();
    }

    void paintSelection (juce::Graphics& g)
    {
        if (externalDrop == -2)   // the dragged effect cannot go into this chain (the most instances reached)
        {
            const auto r = juce::Rectangle<int> (juce::jmax (0, dropLeft), 6, juce::jmax (120, externalWidth), row.getHeight() - 12).toFloat();
            g.setColour (theme::bg.withAlpha (0.6f));
            g.fillRoundedRectangle (r, 8.0f);
            g.setColour (theme::textFaint);
            g.drawRoundedRectangle (r.reduced (1.0f), 8.0f, 1.5f);
            g.setFont (theme::font (11.5f, true));
            g.drawFittedText ("Already the most\nof this effect", r.reduced (8.0f).toNearestInt(), juce::Justification::centred, 2);
        }
    }

    /** One block: an fx clip; several: a chain clip of just them. */
    std::unique_ptr<juce::XmlElement> selectionClip() const
    {
        const auto v = sortedSelection();
        if (v.size() == 1) return clip::copyBlock (ctx.engine, channel, v[0]);
        return clip::copyBlocks (ctx.engine, channel, v);
    }

    void copySelection()
    {
        if (auto x = selectionClip()) clip::toClipboard (*x);
    }

    void deleteSelection()
    {
        auto v = sortedSelection();
        selection.clear();
        later ([v] (FxRack& r)
        {
            r.removeBlocks (v);
        });
    }

    /** Removes blocks (slot indices) so that Ctrl+Z brings them back where they were: plugins with their state,
        built-in effects as the same instance with their settings (26.11., wish of the user). */
    void removeBlocks (std::vector<int> slots)
    {
        auto& e = ctx.engine;
        juce::String what;
        if (slots.size() == 1) what = blockName (slots[0]);
        else what = juce::String ((int) slots.size()) + " effects";
        if (ctx.undo != nullptr) ctx.undo->beginEdit();
        auto removed = std::make_shared<clip::Removed> (clip::removeBlocks (e, channel, std::move (slots)));
        if (removed->clip == nullptr || ctx.undo == nullptr) return;
        const int ch = channel;
        ctx.undo->addEdit ({ "Remove " + what + " (" + channelCode (ch) + ")",
                             [&e, ch, removed] { clip::restoreBlocks (e, ch, *removed); },
                             [&e, ch, removed] { clip::removeAgain (e, ch, *removed); } });
    }

    /** Inserts a clip's blocks (one block, a chain, a channel's chain) at index and selects them. */
    void insertClip (const juce::XmlElement& x, int index)
    {
        auto copy = std::make_shared<juce::XmlElement> (x);
        later ([copy, index] (FxRack& r)
        {
            const int at = index < 0 || index > r.chain.size() ? r.chain.size() : index;
            const int n = clip::insertBlocks (r.ctx.engine, r.channel, *copy, at);
            r.selection.clear();
            for (int k = 0; k < n; ++k) r.selection.push_back (at + k);
            if (n < clip::numBlocks (copy.get()))
                dialog::message (&r, dialog::Kind::info, n == 0 ? "Nothing was added" : "Some effects were left out",
                                 "This channel cannot have all of them (an effect it cannot have, the most instances reached or a plugin that does not load).");
        });
    }

    void pasteAfterSelection()
    {
        auto x = clip::fromClipboard();
        if (x == nullptr || clip::numBlocks (x.get()) == 0) return;
        const auto v = sortedSelection();
        insertClip (*x, v.empty() ? -1 : v.back() + 1);
    }

    void duplicateSelection()
    {
        const auto v = sortedSelection();
        if (auto x = selectionClip()) insertClip (*x, v.back() + 1);
    }

    //--------------------------------------------------------------------------
    // Presets (state/Presets.h)
    juce::String channelName() const
    {
        return ctx.engine.channelName (channel);
    }

    /** Asks for a name, then saves the clip as a preset (asks before replacing one of the same name). */
    void savePreset (std::unique_ptr<juce::XmlElement> clipXml, const juce::String& suggested, const juce::String& what)
    {
        if (clipXml == nullptr) return;
        std::shared_ptr<juce::XmlElement> x (clipXml.release());
        juce::Component::SafePointer<FxRack> safe (this);
        dialog::askText (this, "Save " + what + " as preset", "The preset appears in the add menu and in the effect browser.",
                         suggested, "Save", [safe, x] (juce::String name)
        {
            auto write = [safe, x, name]
            {
                juce::String err;
                if (! presets::save (*x, name, err) && safe != nullptr)
                    dialog::message (safe.getComponent(), dialog::Kind::warning, "Preset not saved", err);
            };
            if (presets::fileFor (*x, name).existsAsFile())
                dialog::confirm (safe.getComponent(), dialog::Kind::question, "Replace the preset \"" + name + "\"?",
                                 "A preset with this name already exists.", "Replace", write);
            else
                write();
        });
    }

    /** Presets that can replace the settings of block i (same built-in effect / same plugin). */
    std::vector<presets::Preset> presetsForBlock (int i) const
    {
        auto* s = chain.getSlot (i);
        if (s == nullptr) return {};
        return s->isPlugin() ? presets::forPlugin (s->description) : presets::forFx (s->builtin);
    }

    static constexpr int kGap = 0, kCardWidth = 190, kPlusWidth = 40;

    /** Hooks a section header up to dragging / removing / the block menu of unit index i. */
    void chainControls (Section& s, int i)
    {
        s.enableChainControls ([this, i] { later ([i] (FxRack& r) { r.removeBlocks ({ i }); }); });
        s.onMenu = [this, i] { showBlockMenu (i); };
        s.grip.onDown = [this, &s] (const juce::MouseEvent& e) { grabX = e.getEventRelativeTo (s.getParentComponent()).getMouseDownX(); };
        s.grip.onDrag = [this, i] (const juce::MouseEvent& e) { unitDragged (i, e.getEventRelativeTo (&row).x - grabX); };
        s.grip.onDrop = [this, i] { unitDropped (i); };
    }

    /** Runs an edit of the chain after the current mouse / menu handler and rebuilds the blocks. */
    void later (std::function<void (FxRack&)> what)
    {
        juce::Component::SafePointer<FxRack> safe (this);
        juce::MessageManager::callAsync ([safe, what] { if (safe != nullptr) { what (*safe); safe->rebuild(); } });
    }

    juce::String blockName (int i) const
    {
        auto* s = chain.getSlot (i);
        if (s == nullptr) return {};
        if (s->isPlugin()) return s->instance->getName();
        return fxName (s->builtin) + (s->fxInstance > 0 ? " " + juce::String (s->fxInstance + 1) : juce::String());
    }

    void rebuild()
    {
        animator.clear();
        units.clear();
        dragIndex = dropIndex = -1;
        selection.erase (std::remove_if (selection.begin(), selection.end(), [this] (int i) { return i < 0 || i >= chain.size(); }), selection.end());
        seenVersion = chain.getVersion();
        auto& e = ctx.engine;
        const bool isInput = channel < kMaxInputs || isRecTrackChannel (channel);
        for (int i = 0; i < chain.size(); ++i)
        {
            auto* slot = chain.getSlot (i);
            Unit u;
            if (slot->isPlugin())
            {
                auto card = std::make_unique<PluginCard> (*slot, colour);
                chainControls (card->section, i);   // drag, remove, menu: like every block
                u.section = &card->section;
                u.width = card->preferredWidth();
                u.comp = std::move (card);
            }
            else
            {
                auto made = makeBuiltinUnit (ctx, channel, slot->builtin, slot->fxInstance, colour, blockName (i));
                if (made == nullptr) continue;
                u.comp = std::move (made->comp);
                u.width = made->width;
                u.tick = made->tick;
                Section* sec = made->section;
                u.section = sec;
                if (u.comp == nullptr) continue;
                chainControls (*sec, i);
                u.width = juce::jmax (u.width, sec->minimumWidth());
            }
            u.slot = i;
            row.addAndMakeVisible (*u.comp);
            units.push_back (std::move (u));
        }
        const bool empty = units.empty();
        plus.setVisible (! empty || theme::deep());   // Deep theme: the same button with and without blocks
        addChip.setVisible (empty && ! theme::deep());
        emptyInfo.setVisible (empty);
        for (auto& u : units)
        {
            u.alpha = targetAlpha (u);
            u.comp->setAlpha (u.alpha);
        }
        layoutUnits();
        const int land = std::exchange (landAt, -1);
        for (auto& u : units)
            if (u.slot == land)
            {
                const auto target = u.comp->getBounds();
                u.comp->setTopLeftPosition (landFromX, 0);
                u.comp->toFront (false);
                animator.moveTo (*u.comp, target);
            }
        showSelection();
    }

    int contentWidth (bool withPlus) const
    {
        int w = 0;
        for (auto& u : units) w += u.width + kGap;
        return w + (withPlus ? kPlusWidth + 6 : 0);
    }

    /** animated: blocks glide to their places (making room while one is dragged); otherwise they are simply there. */
    void layoutUnits (bool animated = false)
    {
        auto put = [this, animated] (juce::Component& c, juce::Rectangle<int> target)
        {
            if (animated) animator.moveTo (c, target);
            else          animator.place (c, target);
        };
        // At least as wide as the view, so the empty space right of the blocks takes right-clicks too.
        const int needed = (units.empty() && externalDrop < 0 ? 420 : contentWidth (true)) + (externalDrop >= 0 ? externalWidth + kGap : 0);
        const bool scrolls = needed > view.getWidth();
        row.setSize (juce::jmax (needed, view.getWidth()), juce::jmax (40, view.getHeight() - (scrolls ? view.getScrollBarThickness() + 2 : 0)));
        const int h = row.getHeight();
        gRackHeight = h;
        if (units.empty() && externalDrop < 0)
        {
            if (theme::deep())
            {
                plus.setBounds (3, 3, kPlusWidth, h - 6);
                emptyInfo.setBounds (kPlusWidth + 11, h / 2 - 8, 16, 16);
                return;
            }
            addChip.setBounds (6, h / 2 - 16, 150, 32);
            emptyInfo.setBounds (162, h / 2 - 8, 16, 16);
            return;
        }
        plus.setVisible (! units.empty() || theme::deep());
        addChip.setVisible (units.empty() && ! theme::deep() && externalDrop < 0);
        emptyInfo.setVisible (units.empty() && externalDrop < 0);
        int x = 0, k = 0;
        for (int i = 0; i < (int) units.size(); ++i)
        {
            if (i == dragIndex) continue;   // follows the mouse
            if (k == dropIndex) x += units[(size_t) dragIndex].width + kGap;   // gap where it would land
            if (i == externalDrop) x += externalWidth + kGap;                  // a block from the effect browser
            put (*units[(size_t) i].comp, { x, 0, units[(size_t) i].width, h });
            x += units[(size_t) i].width + kGap;
            ++k;
        }
        if (dragIndex >= 0 && dropIndex >= k) x += units[(size_t) dragIndex].width + kGap;
        if (externalDrop >= (int) units.size()) x += externalWidth + kGap;
        // Deep theme: as high as the blocks (their cards are inset by 3 px).
        if (theme::deep()) put (plus, { x + 3, 3, kPlusWidth, h - 6 });
        else               put (plus, { x + 6, 6, kPlusWidth, h - 12 });
    }

    /** A block that is off, or any block of a bypassed chain, is dimmed (it stays usable). */
    float targetAlpha (const Unit& u) const
    {
        bool off = bypass.isOn();
        if (const auto* s = chain.getSlot (u.slot); s != nullptr && ! off)
        {
            if (s->isPlugin()) off = s->bypassed.load();
            else if (auto* on = ctx.engine.fxOnParam (channel, s->builtin, s->fxInstance)) off = ! on->isOn();
        }
        return off ? 0.4f : 1.0f;
    }

    void updateDimming()
    {
        for (auto& u : units)
            if (targetAlpha (u) != u.alpha) { fading = true; return; }
    }

    void fadeFrame (double)
    {
        if (! fading) return;
        fading = false;
        for (auto& u : units)
        {
            const float target = targetAlpha (u);
            u.alpha += (target - u.alpha) * 0.25f;
            if (std::abs (target - u.alpha) < 0.01f) u.alpha = target;
            else fading = true;
            u.comp->setAlpha (u.alpha);
        }
    }

    //--------------------------------------------------------------------------
    /** Built-in effects and VST3 plugins (each with its presets in a submenu, if it has any) and chain presets;
        chosen ones are inserted at index (-1 = end). */
    juce::PopupMenu addMenu (int index)
    {
        juce::PopupMenu m;
        juce::Component::SafePointer<FxRack> safe (this);
        auto insertPreset = [safe, index] (const presets::Preset& p)
        {
            return [safe, index, p]
            {
                if (safe == nullptr) return;
                if (auto x = presets::load (p)) safe->insertClip (*x, index);
                else dialog::message (safe.getComponent(), dialog::Kind::warning, "Preset not found", "The preset file is gone or cannot be read.");
            };
        };
        if (const auto cs = presets::chains(); ! cs.empty())
        {
            juce::PopupMenu sub;
            for (auto& p : cs) sub.addItem (p.name + "   (" + juce::String (p.blocks) + ")", insertPreset (p));
            m.addSubMenu ("Chain presets", sub);
            m.addSeparator();
        }
        m.addSectionHeader ("Built-in effects");
        for (auto f : ctx.engine.typicalFx (channel))   // the effects made for this kind of channel (the browser has all)
        {
            int used = 0;
            for (int k = 0; k < Engine::maxInstances (f); ++k) used += chain.hasBuiltin (f, k) ? 1 : 0;
            const bool full = used >= Engine::maxInstances (f);
            const auto label = fxName (f) + (f == Fx::stems ? "  (beta)" : "") + (full ? "   (" + juce::String (used) + " in the chain, the most possible)" : juce::String());
            auto add = [safe, f, index]
            {
                if (safe == nullptr) return;
                fxdrag::add (safe->ctx, safe->channel, fxdrag::builtin (f), index, safe.getComponent(), [safe, index] (int at, int)
                {
                    if (safe == nullptr) return;
                    safe->selection = { at };
                    safe->anchor = at;
                    safe->rebuild();
                    if (index < 0) safe->view.setViewPosition (safe->row.getWidth(), 0);
                });
            };
            const auto ps = presets::forFx (f);
            if (ps.empty() || full)
            {
                m.addItem (label, ! full, false, add);
                continue;
            }
            juce::PopupMenu sub;
            sub.addSectionHeader ("Presets");
            for (auto& p : ps) sub.addItem (p.name, insertPreset (p));
            addClickableSubMenu (m, label, std::move (sub), add);
        }
        m.addSeparator();
        std::map<juce::String, juce::PopupMenu> byVendor, instruments;
        for (auto& d : ctx.engine.pluginHost.known.getTypes())
        {
            // Instruments (drum samplers, synths) only on inputs: they are played with the MIDI the input's source
            // brings (source: MIDI) and go first in the chain, the channel's effects come after them.
            if (d.isInstrument && ! (channel >= 0 && channel < kMaxInputs)) continue;
            const int at0 = d.isInstrument && index < 0 ? 0 : index;
            auto create = [safe, d, index = at0]
            {
                if (safe == nullptr) return;
                auto& eng = safe->ctx.engine;
                juce::String err;
                auto inst = eng.pluginHost.create (d, eng.getSampleRate(), eng.getBlockSize(), err);
                if (inst == nullptr)
                {
                    dialog::message (safe.getComponent(), dialog::Kind::warning, "Plugin could not be loaded", d.name + "\n" + err);
                    return;
                }
                const int at = index < 0 ? safe->chain.size() : index;
                safe->chain.add (std::move (inst), d, at);
                safe->selection = { at };
                safe->anchor = at;
                safe->rebuild();
                if (index < 0) safe->view.setViewPosition (safe->row.getWidth(), 0);
                if (juce::isPositiveAndBelow (at, (int) safe->units.size()))
                    if (auto* card = dynamic_cast<PluginCard*> (safe->units[(size_t) at].comp.get())) card->openEditor();
            };
            auto& vendorMenu = (d.isInstrument ? instruments : byVendor)[d.manufacturerName.isEmpty() ? juce::String ("Unknown") : d.manufacturerName];
            const auto ps = presets::forPlugin (d);
            if (ps.empty())
            {
                vendorMenu.addItem (d.name, create);
                continue;
            }
            juce::PopupMenu sub;
            sub.addSectionHeader ("Presets");
            for (auto& p : ps) sub.addItem (p.name, insertPreset (p));
            addClickableSubMenu (vendorMenu, d.name, std::move (sub), create);
        }
        if (! instruments.empty())
        {
            m.addSectionHeader ("Instruments (played by MIDI)");
            for (auto& [vendor, sub] : instruments)
                m.addSubMenu (vendor, sub);
        }
        m.addSectionHeader ("VST3 plugins");
        for (auto& [vendor, sub] : byVendor)
            m.addSubMenu (vendor, sub);
        if (byVendor.empty())
            m.addItem ("(no plugins found yet)", false, false, nullptr);
        m.addItem ("Scan for VST3 plugins...", [safe] { if (safe != nullptr && safe->onScan) safe->onScan(); });
        return m;
    }

    void showAddMenu (juce::Component& target)
    {
        addMenu (-1).showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&target));
    }

    /** Right-click on a block: copy, cut, paste after it, paste its settings, duplicate, delete, on / off, presets.
        With several blocks selected (the clicked one among them): copy / cut / duplicate / delete / save them all. */
    void showBlockMenu (int i)
    {
        auto* slot = chain.getSlot (i);
        if (slot == nullptr) return;
        if (! isSelected (i)) { selection = { i }; anchor = i; showSelection(); }
        grabKeyboardFocus();
        auto& e = ctx.engine;
        const auto held = clip::fromClipboard();
        const auto heldName = clip::describe (held.get());
        const int heldBlocks = clip::numBlocks (held.get());
        const auto sel = sortedSelection();
        juce::PopupMenu m;
        if (sel.size() > 1)
        {
            const auto n = juce::String ((int) sel.size()) + " effects";
            m.addSectionHeader (n + " selected");
            m.addItem ("Copy " + n + "   (Ctrl+C)", [this] { copySelection(); });
            m.addItem ("Cut " + n + "   (Ctrl+X)", [this] { copySelection(); deleteSelection(); });
            m.addItem ("Paste" + (heldBlocks > 0 ? "  " + (heldBlocks > 1 ? juce::String (heldBlocks) + " effects" : heldName) + "  (after them)" : juce::String()),
                       heldBlocks > 0, false, [this] { pasteAfterSelection(); });
            m.addItem ("Duplicate " + n + "   (Ctrl+D)", [this] { duplicateSelection(); });
            m.addItem ("Delete " + n + "   (Del)", [this] { deleteSelection(); });
            m.addSeparator();
            m.addItem ("Save " + n + " as chain preset...", [this]
            {
                savePreset (selectionClip(), channelName() + " effects", "the selected effects");
            });
            m.showMenuAsync (juce::PopupMenu::Options().withMousePosition());
            return;
        }
        const auto self = clip::copyBlock (e, channel, i);
        const bool canDuplicate = slot->isPlugin() || clip::canInsertBlock (e, self.get(), channel);
        const bool isOn = slot->isPlugin() ? ! slot->bypassed.load() : (e.fxOnParam (channel, slot->builtin, slot->fxInstance) != nullptr
                                                                         && e.fxOnParam (channel, slot->builtin, slot->fxInstance)->isOn());
        m.addSectionHeader (blockName (i));
        m.addItem ("Copy   (Ctrl+C)", [this, i] { if (auto x = clip::copyBlock (ctx.engine, channel, i)) clip::toClipboard (*x); });
        m.addItem ("Cut   (Ctrl+X)", [this, i]
        {
            if (auto x = clip::copyBlock (ctx.engine, channel, i)) clip::toClipboard (*x);
            later ([i] (FxRack& r) { r.removeBlocks ({ i }); });
        });
        m.addItem ("Paste" + (heldBlocks > 0 ? "  " + (heldBlocks > 1 ? juce::String (heldBlocks) + " effects" : heldName) + "  (after this)" : juce::String()),
                   heldBlocks > 0 && (clip::whatOf (held.get()) != clip::What::fx || clip::canInsertBlock (e, held.get(), channel)), false,
                   [this] { pasteAfterSelection(); });
        if (clip::canPasteSettings (e, held.get(), channel, i))
            m.addItem ("Paste settings from the copied " + heldName,
                       [this, i] { later ([i] (FxRack& r) { if (auto x = clip::fromClipboard()) clip::pasteSettings (r.ctx.engine, r.channel, i, *x); }); });
        m.addItem ("Duplicate   (Ctrl+D)", canDuplicate, false, [this, i] { later ([i] (FxRack& r) { clip::duplicateBlock (r.ctx.engine, r.channel, i); r.selection = { i + 1 }; }); });
        m.addItem ("Delete   (Del)", [this, i] { later ([i] (FxRack& r) { r.removeBlocks ({ i }); }); });
        m.addSeparator();
        m.addItem (isOn ? "Switch off (bypass)" : "Switch on", [this, i, isOn]
        {
            auto* s = chain.getSlot (i);
            if (s == nullptr) return;
            if (s->isPlugin()) { s->bypassed = isOn; rebuild(); }
            else if (auto* on = ctx.engine.fxOnParam (channel, s->builtin, s->fxInstance)) on->set (isOn ? 0.0f : 1.0f);
        });
        m.addSubMenu ("Insert after this", addMenu (i + 1));
        if (! slot->isPlugin() && slot->builtin == Fx::voice)
            m.addItem ("Split into effects (to fine-tune)", [this, k = slot->fxInstance]
            {
                later ([k] (FxRack& r)
                {
                    const auto err = r.ctx.engine.convertVoice (r.channel, k);
                    if (err.isNotEmpty()) dialog::message (&r, dialog::Kind::info, "Studio Voice not split", err);
                });
            });
        m.addSeparator();
        const auto name = blockName (i);
        m.addItem ("Save as preset...", [this, i, name]
        {
            const auto* s = chain.getSlot (i);
            savePreset (clip::copyBlock (ctx.engine, channel, i), s != nullptr && s->isPlugin() ? name + " " + channelName() : channelName() + " " + name, name);
        });
        const auto ps = presetsForBlock (i);
        juce::PopupMenu load;
        for (auto& p : ps)
            load.addItem (p.name, [this, i, p]
            {
                later ([i, p] (FxRack& r)
                {
                    if (auto x = presets::load (p)) clip::pasteSettings (r.ctx.engine, r.channel, i, *x);
                });
            });
        m.addSubMenu ("Load preset", load, ! ps.empty());
        m.showMenuAsync (juce::PopupMenu::Options().withMousePosition());
    }

    /** Right-click on the empty space: the whole chain. */
    void showChainMenu()
    {
        auto& e = ctx.engine;
        const auto held = clip::fromClipboard();
        const auto w = clip::whatOf (held.get());
        juce::ignoreUnused (e);
        juce::PopupMenu m;
        m.addSectionHeader ("Effect chain of " + channelCode (channel));
        m.addItem ("Copy effect chain", chain.size() > 0, false, [this] { clip::toClipboard (*clip::copyChain (ctx.engine, channel)); });
        m.addItem (w == clip::What::channel ? "Paste effect chain (from the copied channel)" : "Paste effect chain (replaces this one)",
                   w == clip::What::chain || w == clip::What::channel, false,
                   [this] { later ([] (FxRack& r) { if (auto x = clip::fromClipboard()) clip::pasteChain (r.ctx.engine, r.channel, *x); }); });
        if (clip::numBlocks (held.get()) > 0)
            m.addItem ("Paste  " + (w == clip::What::fx ? clip::describe (held.get()) : juce::String (clip::numBlocks (held.get())) + " effects") + "  (at the end)",
                       w != clip::What::fx || clip::canInsertBlock (ctx.engine, held.get(), channel), false,
                       [this] { if (auto x = clip::fromClipboard()) insertClip (*x, -1); });
        m.addSeparator();
        m.addSubMenu ("Add effect", addMenu (-1));
        m.addItem ("Select all effects   (Ctrl+A)", chain.size() > 0, false, [this]
        {
            selection.clear();
            for (int i = 0; i < chain.size(); ++i) selection.push_back (i);
            showSelection();
            grabKeyboardFocus();
        });
        m.addItem ("Delete all effects", chain.size() > 0, false, [this]
        {
            later ([] (FxRack& r)
            {
                std::vector<int> all;
                for (int k = 0; k < r.chain.size(); ++k) all.push_back (k);
                r.removeBlocks (all);
            });
        });
        m.addSeparator();
        m.addItem ("Save chain as preset...", chain.size() > 0, false, [this]
        {
            savePreset (clip::copyChain (ctx.engine, channel), channelName() + " chain", "the effect chain");
        });
        juce::PopupMenu load;
        for (auto& p : presets::chains())
            load.addItem (p.name + "   (" + juce::String (p.blocks) + ")", [this, p]
            {
                later ([p] (FxRack& r) { if (auto x = presets::load (p)) clip::pasteChain (r.ctx.engine, r.channel, *x); });
            });
        m.addSubMenu ("Replace with chain preset", load, load.getNumItems() > 0);
        m.addItem ("Export effect chain...", chain.size() > 0, false, [this] { exportChain(); });
        m.addItem ("Import effect chain...", [this] { importChain(); });
        m.showMenuAsync (juce::PopupMenu::Options().withMousePosition());
    }

    /** Chain as a preset file anywhere (to pass on); import replaces this chain with one from such a file. */
    void exportChain()
    {
        auto x = clip::copyChain (ctx.engine, channel);
        x->setAttribute ("preset", channelName() + " chain");
        std::shared_ptr<juce::XmlElement> xml (x.release());
        juce::Component::SafePointer<FxRack> safe (this);
        chooser = std::make_unique<juce::FileChooser> ("Export effect chain",
            juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile (juce::File::createLegalFileName (channelName() + " chain") + presets::kExtension),
            juce::String ("*") + presets::kExtension);
        chooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting, [safe, xml] (const juce::FileChooser& fc)
        {
            const auto f = fc.getResult();
            if (f == juce::File() || safe == nullptr) return;
            if (! xml->writeTo (f.withFileExtension (presets::kExtension)))
                dialog::message (safe.getComponent(), dialog::Kind::warning, "Export failed", "Could not write " + f.getFullPathName());
        });
    }

    void importChain()
    {
        juce::Component::SafePointer<FxRack> safe (this);
        chooser = std::make_unique<juce::FileChooser> ("Import effect chain", juce::File::getSpecialLocation (juce::File::userDocumentsDirectory),
                                                       juce::String ("*") + presets::kExtension);
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles, [safe] (const juce::FileChooser& fc)
        {
            const auto f = fc.getResult();
            if (f == juce::File() || safe == nullptr) return;
            auto x = clip::parse (f.loadFileAsString());
            if (x == nullptr || clip::numBlocks (x.get()) == 0)
            {
                dialog::message (safe.getComponent(), dialog::Kind::warning, "Not an effect chain", f.getFileName() + " is not a Hydra preset.");
                return;
            }
            std::shared_ptr<juce::XmlElement> xml (x.release());
            if (clip::whatOf (xml.get()) == clip::What::fx) { safe->insertClip (*xml, -1); return; }
            safe->later ([xml] (FxRack& r) { clip::pasteChain (r.ctx.engine, r.channel, *xml); });
        });
    }

    void timerCallback() override
    {
        if (chain.getVersion() != seenVersion && dragIndex < 0) rebuild();   // e.g. pasted, undone, added by a scene
        // A gap kept open for a dropped effect whose adding was cancelled (or failed): close it.
        if (externalDrop != -1 && juce::Component::getCurrentlyModalComponent() == nullptr)
            if (auto* c = juce::DragAndDropContainer::findParentDragContainerFor (this); c == nullptr || ! c->isDragAndDropActive())
            {
                externalDrop = -1;
                layoutUnits (true);
                row.repaint();
            }
        updateDimming();
    }

    UiContext& ctx;
    int channel;
    PluginChain& chain;
    juce::Colour colour;
    Param& bypass;
    std::function<void()> onScan;
    juce::Viewport view;
    Row row;
    std::vector<Unit> units;
    PlusButton plus;
    Chip addChip { "+  Add effect", theme::text };
    InfoButton emptyInfo;
    int dragIndex = -1, dropIndex = -1, grabX = 0;
    int landAt = -1, landFromX = 0;   // block that was just dropped: glides from there to its place after the rebuild
    std::vector<int> selection;        // selected blocks (chain indices)
    int anchor = -1;                   // last clicked block (Shift+click selects the range from it)
    int externalDrop = -1;             // drag from the effect browser: unit index it would land before (-2: cannot go here)
    int externalWidth = 160, dropLeft = 0;
    bool dropAllowed = true;
    std::unique_ptr<juce::FileChooser> chooser;
    bool fading = false;
    uint32_t seenVersion = ~0u;
    LayoutAnimator animator { *this };
    VBlank fadeVBlank { this, [this] (double t) { fadeFrame (t); } };
};

PluginCard::PluginCard (PluginSlot& s, juce::Colour a)
    : section (s.instance->getName(), a), slot (s), accent (a)
{
    addAndMakeVisible (section);
    section.tag = s.description.isInstrument || s.instance->getTotalNumInputChannels() == 0 ? "INSTRUMENT" : "VST3";
    section.enableGear ([this] { openEditor(); });
    section.gear.setTooltip ("Open the plugin's window (or double-click the block)");
    bypass.colour = a;
    bypass.isOn = [this] { return ! slot.bypassed.load(); };
    bypass.onClick = [this] { slot.bypassed = ! slot.bypassed.load(); refresh(); };
    bypass.setTooltip ("Switch the plugin on / off (bypass)");
    section.addAndMakeVisible (bypass);
    section.addAndMakeVisible (plate);
    plate.setTooltip ("Click: open the plugin's window. Drag: move it in the chain. Right-click: copy, cut, paste, duplicate, delete.");
    refresh();
}

void PluginCard::refresh()
{
    auto& p = *slot.instance;
    plate.vendor = slot.description.manufacturerName.isNotEmpty() ? slot.description.manufacturerName : juce::String ("Unknown maker");
    const double lat = p.getSampleRate() > 0 ? 1000.0 * p.getLatencySamples() / p.getSampleRate() : 0.0;
    plate.facts = pluginFacts (p.getTotalNumInputChannels(), p.getTotalNumOutputChannels(), p.acceptsMidi(), lat);
    bypass.repaint();
    plate.repaint();
}

void PluginCard::resized()
{
    section.setBounds (getLocalBounds());
    bypass.setBounds (section.headerSlot());
    plate.setBounds (section.content().withTrimmedTop (2));
}

/** The faceplate inside a plugin block (also the picture dragged from the effect browser). */
void drawPluginPlate (juce::Graphics& g, juce::Rectangle<float> r, juce::Colour c, const juce::String& vendor,
                      const juce::String& facts, bool hover)
{
    // An inset faceplate, like the graph areas of the built-in blocks.
    g.setColour (theme::bg.withAlpha (hover ? 0.32f : 0.45f));
    g.fillRoundedRectangle (r, 6.0f);
    g.setColour (hover ? c.withAlpha (0.55f) : theme::cardLine);
    g.drawRoundedRectangle (r.reduced (0.5f), 6.0f, 1.0f);

    auto t = r.reduced (10.0f, 8.0f);
    auto foot = t.removeFromBottom (18.0f);

    // Middle: a plugin-window symbol in the colour, the maker, what it has.
    const float textH = 16.0f + 15.0f, iconH = t.getHeight() > textH + 50.0f ? 26.0f : 0.0f;
    auto mid = t.withSizeKeepingCentre (t.getWidth(), textH + (iconH > 0.0f ? iconH + 10.0f : 0.0f));
    if (iconH > 0.0f)
    {
        auto ic = mid.removeFromTop (iconH).withSizeKeepingCentre (iconH * 1.3f, iconH);
        mid.removeFromTop (10.0f);
        g.setColour (c.withAlpha (hover ? 0.9f : 0.6f));
        g.drawRoundedRectangle (ic.reduced (0.75f), 4.0f, 1.5f);
        g.fillRect (ic.reduced (0.75f).removeFromTop (5.0f).reduced (2.0f, 0.0f).withTrimmedTop (1.0f));
        // two little sliders on the face
        for (int k = 0; k < 2; ++k)
        {
            const float x = ic.getX() + ic.getWidth() * (0.36f + 0.28f * (float) k);
            g.fillRect (x - 0.75f, ic.getY() + 9.0f, 1.5f, ic.getHeight() - 13.0f);
            g.fillRoundedRectangle (x - 3.0f, ic.getY() + (k == 0 ? 12.0f : 16.0f), 6.0f, 3.0f, 1.0f);
        }
    }
    g.setColour (theme::text.withAlpha (0.85f));
    g.setFont (theme::font (12.0f, true));
    g.drawFittedText (vendor, mid.removeFromTop (16.0f).toNearestInt(), juce::Justification::centred, 1);
    g.setColour (theme::textFaint);
    g.setFont (theme::font (10.5f));
    g.drawFittedText (facts, mid.removeFromTop (15.0f).toNearestInt(), juce::Justification::centred, 1);

    // Bottom: the expand symbol and "OPEN PLUGIN" (in the colour on hover).
    g.setColour (hover ? c : theme::textFaint);
    g.setFont (theme::font (10.5f, true));
    const float s = 4.0f;
    const float labelW = juce::GlyphArrangement::getStringWidth (g.getCurrentFont(), "OPEN PLUGIN");
    const float x0 = foot.getCentreX() - (2.0f * s + 8.0f + labelW) * 0.5f;
    const auto ic = juce::Point<float> (x0 + s, foot.getCentreY());
    juce::Path p;
    p.startNewSubPath (ic.x - s, ic.y + s); p.lineTo (ic.x + s, ic.y - s);
    p.startNewSubPath (ic.x + s - 3.0f, ic.y - s); p.lineTo (ic.x + s, ic.y - s); p.lineTo (ic.x + s, ic.y - s + 3.0f);
    p.startNewSubPath (ic.x - s, ic.y + s - 3.0f); p.lineTo (ic.x - s, ic.y + s); p.lineTo (ic.x - s + 3.0f, ic.y + s);
    g.strokePath (p, juce::PathStrokeType (1.3f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
    g.drawText ("OPEN PLUGIN", juce::Rectangle<float> (x0 + 2.0f * s + 8.0f, foot.getY(), labelW + 4.0f, foot.getHeight()), juce::Justification::centredLeft);
}

/** "stereo  ·  MIDI  ·  3.2 ms latency" */
juce::String pluginFacts (int ins, int outs, bool midi, double latencyMs)
{
    juce::StringArray f;
    if (ins == 0) f.add (juce::String (outs) + " out");
    else f.add (ins == outs ? (ins == 1 ? juce::String ("mono") : ins == 2 ? juce::String ("stereo") : juce::String (ins) + " ch")
                            : juce::String (ins) + " in / " + juce::String (outs) + " out");
    if (midi) f.add ("MIDI");
    if (latencyMs > 0.05) f.add (juce::String (latencyMs, 1) + " ms latency");
    return f.joinIntoString (juce::String (juce::CharPointer_UTF8 ("  \xc2\xb7  ")));   // middle dot
}

void PluginCard::Plate::paint (juce::Graphics& g)
{
    drawPluginPlate (g, getLocalBounds().toFloat(), card.accent, vendor, facts, hover);
}

void PluginCard::Plate::mouseDown (const juce::MouseEvent& e)
{
    if (e.mods.isPopupMenu()) { if (card.section.onMenu) card.section.onMenu(); return; }
    card.section.grip.mouseDown (e.getEventRelativeTo (&card.section.grip));
}

void PluginCard::Plate::mouseDrag (const juce::MouseEvent& e)
{
    card.section.grip.mouseDrag (e.getEventRelativeTo (&card.section.grip));
}

void PluginCard::Plate::mouseUp (const juce::MouseEvent& e)
{
    const bool moved = card.section.grip.dragging;
    card.section.grip.mouseUp (e.getEventRelativeTo (&card.section.grip));
    if (! moved && e.mouseWasClicked() && ! e.mods.isPopupMenu()) card.openEditor();
}

void PluginCard::openEditor()
{
    if (slot.editorWindow == nullptr)
        slot.editorWindow = std::make_unique<PluginWindow> (slot);
    else
        slot.editorWindow->toFront (true);
}

//==============================================================================
juce::String formatTime (double seconds)
{
    const auto t = (int) seconds;
    const auto hms = t >= 3600 ? juce::String (t / 3600) + ":" + juce::String ((t / 60) % 60).paddedLeft ('0', 2)
                               : juce::String (t / 60).paddedLeft ('0', 2);
    return hms + ":" + juce::String (t % 60).paddedLeft ('0', 2) + "." + juce::String ((int) (seconds * 10.0) % 10);
}

/** Waveform of the take being recorded, or of the loaded file with the play position. Click or drag
    to move the play position (like a DAW timeline); while stopped it sets where PLAY starts.
    Trim like a clip in a video editor: drag the handle at the left / right edge inwards; the parts outside
    are greyed out and not played (Recorder::setTrim). "Cut" in the recorder writes the trimmed file. */
class WaveformView final : public juce::Component, public juce::SettableTooltipClient
{
public:
    WaveformView (Recorder& r, Engine& e) : rec (r), engine (e)
    {
        setMouseCursor (juce::MouseCursor::IBeamCursor);
    }

    /** Double-click: the full view (the recorder window). */
    std::function<void()> onOpenFull;

    /** Several tracks: the multitrack take being recorded, or the open multitrack recording (the same lanes as the
        full view, small; editing happens there). */
    int numLanes() const
    {
        if (const int k = rec.getTakeTrackCount(); k > 0) return k;
        return rec.hasProject() && ! rec.isRecording() ? rec.getNumTracks() : 0;
    }

    /** Called ~30x per second: repaints only if the waveform or the position changed. */
    void update()
    {
        const bool recording = rec.isRecording();
        const int lanes = numLanes();
        uint32_t v = 0;
        if (lanes > 0)
            for (int t = 0; t < lanes; ++t)
            {
                v += rec.getTrackWaveform (t).getVersion();
                if (! recording) v += (uint32_t) (audible (t) ? 0 : 7 * (t + 1));
            }
        else
            v = (recording ? rec.getRecordWaveform() : rec.getPlayWaveform()).getVersion();
        v += rec.stateVersion.load();
        const double pos = recording ? rec.getRecordSeconds() : rec.isPlaying() ? rec.getPlaySeconds() : rec.getStartSeconds();
        const int px = juce::roundToInt (pos / juce::jmax (0.001, length()) * getWidth());
        const auto trim = std::make_pair (rec.getTrimIn(), rec.getTrimOut());
        if (v != shownVersion || recording != shownRecording || px != shownPx || rec.getLoadedFile() != shownFile || trim != shownTrim)
        {
            shownTrim = trim;
            shownVersion = v;
            shownRecording = recording;
            shownPx = px;
            shownFile = rec.getLoadedFile();
            setTooltip (lanes > 0 ? "Click: jump to that position.  Double-click or the expand button: edit the tracks in the full view."
                                  : "Click / drag: jump to that position.  Drag the handles at the edges to trim the start / end.\n"
                                    "Double-click or the expand button: the full view (several tracks, editing, export).");
            repaint();
        }
    }

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat();
        g.setColour (theme::bg);
        g.fillRoundedRectangle (r, 6.0f);
        auto plot = r.reduced (6.0f, 4.0f).withTrimmedBottom (12.0f);

        const bool recording = rec.isRecording();
        const auto& wave = recording ? rec.getRecordWaveform() : rec.getPlayWaveform();
        const double len = length();
        const auto colour = recording ? theme::mute : theme::good;
        const int lanes = numLanes();

        // Time ruler
        g.setFont (theme::font (9.5f));
        const double step = len <= 10 ? 1 : len <= 60 ? 5 : len <= 300 ? 30 : len <= 1200 ? 60 : len <= 3600 ? 300 : 600;
        for (double s = 0; s <= len && len > 0.0; s += step)
        {
            const float x = plot.getX() + (float) (s / len) * plot.getWidth();
            g.setColour (theme::outline.withAlpha (0.5f));
            g.fillRect (x, plot.getY(), 1.0f, plot.getHeight());
            g.setColour (theme::textFaint);
            const int t = (int) s;
            g.drawText (juce::String (t / 60) + ":" + juce::String (t % 60).paddedLeft ('0', 2),
                        juce::Rectangle<float> (x + 2.0f, plot.getBottom(), 40.0f, 12.0f), juce::Justification::centredLeft, false);
        }

        if (lanes > 0 && len > 0.0)
        {
            paintLanes (g, plot, lanes, len, recording);
            return;
        }

        if (wave.getSeconds() <= 0.0 || len <= 0.0)
        {
            g.setColour (theme::textFaint);
            g.setFont (theme::font (12.0f));
            g.drawText (recording ? "Recording..." : rec.getLoadedFile() == juce::File() ? "Record something or open a file - its waveform appears here"
                                                                                          : "Reading the file...",
                        plot, juce::Justification::centred);
            return;
        }

        // Waveform: one column per pixel, mirrored around the centre line (level in dB-ish scale).
        const int cols = juce::jmax (1, (int) plot.getWidth());
        columns.resize ((size_t) cols);
        wave.getColumns (0.0, len, columns.data(), cols);
        const float mid = plot.getCentreY(), half = plot.getHeight() * 0.5f;
        juce::Path p;
        p.startNewSubPath (plot.getX(), mid);
        auto toH = [half] (float v) { return half * juce::jlimit (0.0f, 1.0f, std::sqrt (v)); };
        for (int c = 0; c < cols; ++c) p.lineTo (plot.getX() + (float) c, mid - toH (columns[(size_t) c]));
        for (int c = cols; --c >= 0;) p.lineTo (plot.getX() + (float) c, mid + toH (columns[(size_t) c]));
        p.closeSubPath();
        g.setColour (colour.withAlpha (0.55f));
        g.fillPath (p);
        g.setColour (colour.withAlpha (0.25f));
        g.fillRect (plot.getX(), mid - 0.5f, plot.getWidth(), 1.0f);

        if (recording) return;

        // Trim: greyed out outside [in, out], a handle at each end
        const float inX = xOf (rec.getTrimIn()), outX = xOf (rec.getTrimOut());
        g.setColour (theme::bg.withAlpha (0.72f));
        g.fillRect (juce::Rectangle<float> (plot.getX(), plot.getY(), inX - plot.getX(), plot.getHeight()));
        g.fillRect (juce::Rectangle<float> (outX, plot.getY(), plot.getRight() - outX, plot.getHeight()));
        for (int k = 0; k < 2; ++k)
        {
            const float x = k == 0 ? inX : outX;
            const bool active = dragHandle == k || hoverHandle == k;
            g.setColour (active ? theme::solo : theme::solo.withAlpha (0.75f));
            g.fillRect (x - 1.0f, plot.getY(), 2.0f, plot.getHeight());
            // Grip tab pointing into the kept part
            auto tab = juce::Rectangle<float> (k == 0 ? x : x - 9.0f, plot.getCentreY() - 14.0f, 9.0f, 28.0f);
            g.fillRoundedRectangle (tab, 3.0f);
            g.setColour (theme::bg.withAlpha (0.8f));
            for (int j = -1; j <= 1; ++j)
                g.fillRect (tab.getCentreX() - 2.0f, tab.getCentreY() + (float) j * 5.0f - 0.5f, 4.0f, 1.0f);
        }

        // Start cursor (where PLAY begins) and play head
        const float startX = plot.getX() + (float) (rec.getStartSeconds() / len) * plot.getWidth();
        g.setColour (theme::text.withAlpha (0.5f));
        g.fillRect (startX - 0.5f, plot.getY(), 1.0f, plot.getHeight());
        juce::Path flag;
        flag.addTriangle (startX - 4.0f, plot.getY(), startX + 4.0f, plot.getY(), startX, plot.getY() + 6.0f);
        g.fillPath (flag);
        if (rec.isPlaying())
        {
            const float x = plot.getX() + (float) (rec.getPlaySeconds() / len) * plot.getWidth();
            g.setColour (theme::text);
            g.fillRect (x - 1.0f, plot.getY() - 2.0f, 2.0f, plot.getHeight() + 4.0f);
        }
    }

    /** The tracks one below the other: their clips with the waveform, muted tracks greyed out, the play position. */
    void paintLanes (juce::Graphics& g, juce::Rectangle<float> plot, int lanes, double len, bool recording)
    {
        const float gap = lanes > 6 ? 1.0f : 2.0f;
        const float laneH = (plot.getHeight() - gap * (float) (lanes - 1)) / (float) lanes;
        auto xAt = [&] (double s) { return plot.getX() + (float) (s / len) * plot.getWidth(); };
        const auto& project = rec.getProject();
        for (int t = 0; t < lanes; ++t)
        {
            const juce::Rectangle<float> lane (plot.getX(), plot.getY() + (float) t * (laneH + gap), plot.getWidth(), laneH);
            const bool on = recording || audible (t);
            const auto c = recording ? theme::mute : on ? theme::accentIn : theme::textFaint;
            g.setColour (theme::panel.withAlpha (on ? 0.55f : 0.3f));
            g.fillRect (lane);
            auto drawPart = [&] (double start, double offset, double length)
            {
                const float x0 = juce::jmax (lane.getX(), xAt (start)), x1 = juce::jmin (lane.getRight(), xAt (start + length));
                if (x1 <= x0 + 0.5f) return;
                g.setColour (c.withAlpha (on ? 0.16f : 0.08f));
                g.fillRect (juce::Rectangle<float> (x0, lane.getY(), x1 - x0, lane.getHeight()));
                const int cols = juce::jmax (1, (int) (x1 - x0));
                columns.resize ((size_t) cols);
                const double f0 = offset + ((double) ((x0 - plot.getX()) / plot.getWidth()) * len - start);
                const double f1 = offset + ((double) ((x1 - plot.getX()) / plot.getWidth()) * len - start);
                rec.getTrackWaveform (t).getColumns (f0, f1, columns.data(), cols);
                const float mid = lane.getCentreY(), half = lane.getHeight() * 0.5f;
                g.setColour (c.withAlpha (on ? 0.8f : 0.4f));
                for (int i = 0; i < cols; ++i)
                {
                    const float h = juce::jlimit (0.3f, half, std::sqrt (juce::jmin (1.0f, columns[(size_t) i])) * half);
                    g.fillRect (x0 + (float) i, mid - h, 1.0f, 2.0f * h);
                }
            };
            if (recording) drawPart (0.0, 0.0, rec.getRecordSeconds());
            else if (t < (int) project.tracks.size())
                for (auto& clip : project.tracks[(size_t) t].clips) drawPart (clip.start, clip.offset, clip.length);
        }
        if (recording) return;
        if (project.hasLoop())
        {
            g.setColour ((rec.loop->isOn() ? theme::good : theme::textFaint).withAlpha (0.5f));
            g.fillRect (juce::Rectangle<float> (xAt (project.loopStart), plot.getY() - 3.0f, xAt (project.loopEnd) - xAt (project.loopStart), 2.0f));
        }
        const float startX = xAt (rec.getStartSeconds());
        g.setColour (theme::text.withAlpha (0.5f));
        g.fillRect (startX - 0.5f, plot.getY(), 1.0f, plot.getHeight());
        if (rec.isPlaying())
        {
            g.setColour (theme::text);
            g.fillRect (xAt (rec.getPlaySeconds()) - 1.0f, plot.getY() - 2.0f, 2.0f, plot.getHeight() + 4.0f);
        }
    }

    bool audible (int t) const
    {
        const int n = rec.getNumTracks();
        bool anySolo = false;
        for (int k = 0; k < n; ++k) anySolo |= engine.recTracks[(size_t) k].solo->isOn();
        const auto& rt = engine.recTracks[(size_t) juce::jlimit (0, kMaxRecTracks - 1, t)];
        return anySolo ? rt.solo->isOn() : ! rt.mute->isOn();
    }

    void mouseDoubleClick (const juce::MouseEvent&) override { if (onOpenFull) onOpenFull(); }

    void mouseDown (const juce::MouseEvent& e) override
    {
        dragHandle = numLanes() > 0 ? -1 : handleAt (e.x);
        if (dragHandle < 0) seekTo (e.x);
    }

    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (dragHandle < 0) { seekTo (e.x); return; }
        const double t = secondsAt (e.x);
        if (dragHandle == 0) rec.setTrim (t, rec.getTrimOut());
        else                 rec.setTrim (rec.getTrimIn(), t);
        update();
    }

    void mouseUp (const juce::MouseEvent&) override { dragHandle = -1; repaint(); }

    void mouseMove (const juce::MouseEvent& e) override
    {
        const int h = handleAt (e.x);
        if (h != hoverHandle) { hoverHandle = h; repaint(); }
        setMouseCursor (h >= 0 ? juce::MouseCursor::LeftRightResizeCursor : juce::MouseCursor::IBeamCursor);
    }

    void mouseExit (const juce::MouseEvent&) override { if (hoverHandle >= 0) { hoverHandle = -1; repaint(); } }

private:
    static constexpr float kLeft = 6.0f;
    float plotWidth() const { return (float) getWidth() - 2.0f * kLeft; }
    float xOf (double seconds) const
    {
        const double len = rec.getPlayLengthSeconds();
        return kLeft + (len > 0.0 ? (float) (seconds / len) : 0.0f) * plotWidth();
    }
    double secondsAt (int x) const
    {
        return juce::jlimit (0.0, 1.0, (double) ((float) x - kLeft) / plotWidth()) * rec.getPlayLengthSeconds();
    }
    /** 0 = in handle, 1 = out handle, -1 = none (grab zone of 8 px; the handles also catch the outer padding). */
    int handleAt (int x) const
    {
        if (rec.isRecording() || rec.hasProject() || rec.getLoadedFile() == juce::File() || rec.getPlayLengthSeconds() <= 0.0) return -1;
        const float fx = (float) x, inX = xOf (rec.getTrimIn()), outX = xOf (rec.getTrimOut());
        const float dIn = std::abs (fx - inX) - (fx < inX ? 6.0f : 0.0f), dOut = std::abs (fx - outX) - (fx > outX ? 6.0f : 0.0f);
        if (dIn <= 8.0f && dIn <= dOut) return 0;
        if (dOut <= 8.0f) return 1;
        return -1;
    }

    double length() const
    {
        if (rec.isRecording()) return juce::jmax (1.0, rec.getRecordSeconds());
        return rec.getPlayLengthSeconds();
    }

    void seekTo (int x)
    {
        if (rec.isRecording() || (rec.getLoadedFile() == juce::File() && ! rec.hasProject())) return;
        rec.seek (secondsAt (x));
        update();
    }

    Recorder& rec;
    Engine& engine;
    std::vector<float> columns;
    uint32_t shownVersion = 0;
    bool shownRecording = false;
    int shownPx = -1;
    juce::File shownFile;
    std::pair<double, double> shownTrim;
    int dragHandle = -1, hoverHandle = -1;
};

/** Recorder, compact view (the full view is the recorder window: same recorder, same state, more room):
    left what is recorded (a V bus, or armed inputs), in the middle the recording itself (transport, waveform or
    the tracks of a multitrack recording, file), on the right where playback goes (any A / V buses). */
class RecorderDetail final : public juce::Component
{
public:
    explicit RecorderDetail (UiContext& c)
        : ctx (c), rec (c.engine.recorder),
          sourceSec ("Record Source", theme::accentVirt), takeSec ("Recording", theme::mute), outSec ("Play To", theme::accentHw),
          recBtn (c, *rec.record, "REC", theme::mute, Toggle::Icon::record),
          playBtn (c, *rec.play, "PLAY", theme::good, Toggle::Icon::playPause),
          stopBtn (c, *rec.stop, "STOP", theme::text, Toggle::Icon::stop),
          loopBtn (c, *rec.loop, "LOOP", theme::good, Toggle::Icon::loop),
          modeSeg (c, *rec.mode, theme::mute, { "V bus", "Inputs" }),
          tapSeg (c, *rec.tap, theme::accentIn, { "Pre effects", "Post effects" }),
          level (c, *rec.level, "LEVEL", theme::good),
          wave (rec, c.engine)
    {
        for (juce::Component* s : std::initializer_list<juce::Component*> { &sourceSec, &takeSec, &outSec }) addAndMakeVisible (s);
        for (juce::Component* k : std::initializer_list<juce::Component*> { &folderChip, &formatChip, &modeSeg, &tapSeg }) sourceSec.addAndMakeVisible (k);
        for (juce::Component* k : std::initializer_list<juce::Component*> { &recBtn, &playBtn, &stopBtn, &loopBtn, &deleteBtn, &wave, &openChip, &lastChip, &showChip,
                                                                           &cutChip, &saveCopyChip, &resetTrimChip, &closeChip })
            takeSec.addAndMakeVisible (k);
        outSec.addAndMakeVisible (level);
        for (int b = 0; b < kMaxBuses; ++b)
        {
            if (! c.engine.isBusActive (b)) continue;
            (isHwBus (b) ? hwOuts : virtOuts).push_back (std::make_unique<Toggle> (c, *rec.out[(size_t) b], busLabel (b), theme::busColour (b)));
            outSec.addAndMakeVisible (*(isHwBus (b) ? hwOuts : virtOuts).back());
        }
        rebuildSources();
        for (auto* chip : { &folderChip, &formatChip, &openChip, &lastChip, &showChip, &cutChip, &saveCopyChip, &resetTrimChip, &closeChip })
        {
            chip->showArrow = false;
            chip->centred = true;
        }
        formatChip.showArrow = true;

        // The same recorder in its full view: several tracks, editing, export (the recorder window).
        takeSec.enableGear ([this] { openFull(); });
        takeSec.gear.setTooltip ("Full view: record several inputs as tracks, edit them like in a DAW, export stems (double-click the waveform)");
        wave.onOpenFull = [this] { openFull(); };
        modeSeg.setTooltip ("What REC records: a V bus (one stereo file), or the inputs armed below (one track per input)");
        tapSeg.setTooltip ("Pre effects: the inputs as they come in (after the Gain knob); their effect chains are copied onto the "
                           "tracks, so you can still change them afterwards.\nPost effects: with the effects of the inputs recorded in.");
        closeChip.setTooltip ("Close the multitrack recording (it stays in its folder)");
        closeChip.onClick = [this] { rec.closeProject(); refreshTexts(); };

        recBtn.setTooltip ("Record (V bus: one WAV file; inputs: every armed input its own track). Stop with a second click");
        playBtn.setTooltip ("Play / pause the loaded file on the buses selected under Play To (starts at the marker in the waveform)");
        stopBtn.setTooltip ("Stop recording / playback and go back to the start");
        loopBtn.setTooltip ("Repeat the file");
        deleteBtn.setTooltip ("Delete this recording: unloads it and moves the file to the Recycle Bin");
        deleteBtn.onClick = [this] { confirmDelete(); };
        cutChip.setTooltip ("Cut the file to the part between the trim handles (the original goes to the Recycle Bin)");
        resetTrimChip.setTooltip ("Move the trim handles back to the start and end");
        cutChip.onClick = [this] { confirmCut(); };
        saveCopyChip.setTooltip ("Save the part between the trim handles as a new file next to it (the original stays as it is)");
        saveCopyChip.onClick = [this]
        {
            juce::String err;
            const auto f = rec.saveTrimmedCopy (err);
            if (f == juce::File()) dialog::message (this, dialog::Kind::warning, "Recorder", err);
            else dialog::message (this, dialog::Kind::info, "Recorder", "Saved as " + f.getFileName() + " in " + f.getParentDirectory().getFullPathName());
        };
        resetTrimChip.onClick = [this] { rec.resetTrim(); };
        folderChip.setTooltip ("Folder for new recordings");
        openChip.setTooltip ("Load an audio file for playback (WAV, AIFF, FLAC, Ogg, MP3)");
        lastChip.setTooltip ("Load the most recent recording");
        showChip.setTooltip ("Show the loaded file in Explorer");
        level.setTooltip ("Playback level");

        folderChip.onClick = [this] { chooseFolder(); };
        formatChip.onClick = [this] { chooseFormat(); };
        openChip.onClick = [this] { openFile(); };
        lastChip.onClick = [this]
        {
            juce::String err;
            const auto f = rec.getLastRecording();
            if (f.existsAsFile()) rec.loadFile (f, err);
            refreshTexts();
        };
        showChip.onClick = [this]
        {
            const auto f = rec.getLoadedFile();
            if (f.existsAsFile()) f.revealToUser();
            else rec.getFolder().revealToUser();
        };
        refreshTexts();
    }

    void resized() override
    {
        // Source and outputs take what they need, the recording gets the rest.
        auto r = getLocalBounds();
        const int most = (int) juce::jmax (hwOuts.size(), virtOuts.size());
        const int perRow = most == 5 ? 5 : 4;   // 5 H buses in one row, otherwise rows of four
        sourceSec.setBounds (r.removeFromLeft (juce::jmax (210, 24 + perRow * 40 + 8)));
        outSec.setBounds (r.removeFromRight (24 + perRow * 40 + 8 + 70));
        takeSec.setBounds (r);

        // Rows of bus buttons under a small caption (record source and Play To look the same).
        auto group = [perRow] (juce::Rectangle<int>& area, std::vector<std::unique_ptr<Toggle>>& list, juce::Rectangle<int>& label,
                               juce::Point<int> origin)
        {
            label = {};
            if (list.empty()) return;
            label = area.removeFromTop (14) + origin;
            for (size_t k = 0; k < list.size(); k += (size_t) perRow)
            {
                auto row = area.removeFromTop (22);
                area.removeFromTop (4);
                for (size_t j = k; j < juce::jmin (list.size(), k + (size_t) perRow); ++j)
                {
                    list[j]->setBounds (row.removeFromLeft (36));
                    row.removeFromLeft (4);
                }
            }
            area.removeFromTop (4);
        };

        // Source: V bus or inputs, what it records, folder / format
        auto s = sourceSec.content();
        auto chips = s.removeFromBottom (24);
        folderChip.setBounds (chips.removeFromLeft (chips.getWidth() / 2 - 3));
        chips.removeFromLeft (6);
        formatChip.setBounds (chips);
        s.removeFromBottom (4);
        modeSeg.setBounds (s.removeFromTop (22));
        s.removeFromTop (6);
        sourceLabel = {};
        sourceInfo = {};
        if (rec.recordsInputs())
        {
            tapSeg.setBounds (s.removeFromBottom (22));
            s.removeFromBottom (4);
            // Arm buttons of the inputs (IN 1 ...), as many per row as fit.
            const int per = juce::jmax (1, (s.getWidth() + 4) / 38);
            const int rows = ((int) arms.size() + per - 1) / juce::jmax (1, per);
            const int rowH = juce::jlimit (14, 22, rows > 0 ? (s.getHeight() - (rows - 1) * 3) / rows : 22);
            for (size_t k = 0; k < arms.size(); k += (size_t) per)
            {
                auto row = s.removeFromTop (rowH);
                s.removeFromTop (3);
                for (size_t j = k; j < juce::jmin (arms.size(), k + (size_t) per); ++j)
                {
                    arms[j]->setBounds (row.removeFromLeft (34));
                    row.removeFromLeft (4);
                }
            }
            if (arms.empty()) sourceInfo = s.translated (sourceSec.getX(), sourceSec.getY());
        }
        else
        {
            group (s, sources, sourceLabel, sourceSec.getPosition());
            sourceLabel = {};   // the mode buttons above say it
            sourceInfo = s.translated (sourceSec.getX(), sourceSec.getY());
        }

        // Recording: transport + time, waveform, file
        auto t = takeSec.content();
        auto transport = t.removeFromTop (28);
        for (juce::Component* b : std::initializer_list<juce::Component*> { &recBtn, &playBtn, &stopBtn })
        {
            b->setBounds (transport.removeFromLeft (38));
            transport.removeFromLeft (4);
        }
        transport.removeFromLeft (6);
        loopBtn.setBounds (transport.removeFromLeft (38));
        transport.removeFromLeft (10);
        deleteBtn.setBounds (transport.removeFromLeft (34));
        transport.removeFromLeft (10);
        const bool multi = rec.hasProject();
        deleteBtn.setVisible (! multi);
        for (auto* chip : { &cutChip, &saveCopyChip, &resetTrimChip }) chip->setVisible (! multi);
        closeChip.setVisible (multi);
        if (multi)
        {
            closeChip.setBounds (transport.removeFromLeft (64));
            transport.removeFromLeft (14);
        }
        else
        {
            cutChip.setBounds (transport.removeFromLeft (64));
            transport.removeFromLeft (4);
            saveCopyChip.setBounds (transport.removeFromLeft (82));
            transport.removeFromLeft (4);
            resetTrimChip.setBounds (transport.removeFromLeft (58));
            transport.removeFromLeft (14);
        }
        timeArea = transport.translated (takeSec.getX(), takeSec.getY());
        t.removeFromTop (6);
        auto fileRow = t.removeFromBottom (24);
        t.removeFromBottom (6);
        wave.setBounds (t);
        showChip.setBounds (fileRow.removeFromRight (64));
        fileRow.removeFromRight (5);
        lastChip.setBounds (fileRow.removeFromRight (84));
        fileRow.removeFromRight (5);
        openChip.setBounds (fileRow.removeFromRight (92));
        fileRow.removeFromRight (10);
        fileArea = fileRow.translated (takeSec.getX(), takeSec.getY());

        // Play to: H buses, then V buses (own rows), level knob on the right
        auto o = outSec.content();
        level.setBounds (o.removeFromRight (64).withSizeKeepingCentre (64, 74));
        o.removeFromRight (8);
        group (o, hwOuts, hwLabel, outSec.getPosition());
        group (o, virtOuts, virtLabel, outSec.getPosition());
    }

    void paintOverChildren (juce::Graphics& g) override
    {
        const bool recording = rec.isRecording(), playing = rec.isPlaying();
        auto t = timeArea;
        g.setFont (theme::mono (20.0f));
        g.setColour (recording ? theme::mute : playing ? theme::good : theme::textDim);
        const int tw = juce::jmin (t.getWidth(), juce::GlyphArrangement::getStringWidthInt (g.getCurrentFont(), shownTime) + 16);
        g.drawText (shownTime, t.removeFromLeft (tw), juce::Justification::centredLeft);
        g.setFont (theme::font (11.5f));
        g.setColour (rec.getLastError().isNotEmpty() && ! recording && ! playing ? theme::warn : theme::textDim);
        g.drawFittedText (stateText, t, juce::Justification::centredRight, 2, 0.85f);

        g.setColour (theme::textFaint);
        g.setFont (theme::font (11.0f));
        g.drawFittedText (sourceText, sourceInfo, juce::Justification::topLeft, 2, 0.85f);

        g.setFont (theme::font (10.5f, true));
        if (! hwLabel.isEmpty())   { g.setColour (theme::accentHw.withAlpha (0.8f));   g.drawText ("HARDWARE (H)", hwLabel, juce::Justification::centredLeft); }
        if (! virtLabel.isEmpty()) { g.setColour (theme::accentVirt.withAlpha (0.8f)); g.drawText ("VIRTUAL (V)", virtLabel, juce::Justification::centredLeft); }

        auto f = fileArea;
        g.setColour (rec.getLoadedFile() != juce::File() ? theme::text : theme::textFaint);
        g.setFont (theme::font (12.5f, true));
        const int fw = juce::jmin (f.getWidth(), juce::GlyphArrangement::getStringWidthInt (g.getCurrentFont(), fileTitle) + 12);
        g.drawFittedText (fileTitle, f.removeFromLeft (fw), juce::Justification::centredLeft, 1, 0.8f);
        g.setColour (theme::textDim);
        g.setFont (theme::font (11.0f));
        g.drawFittedText (fileInfo, f, juce::Justification::centredLeft, 1, 0.8f);
    }

    void updateMeters()
    {
        const bool recording = rec.isRecording(), playing = rec.isPlaying();
        juce::String time;
        if (recording)    time = formatTime (rec.getRecordSeconds());
        else if (playing) time = formatTime (rec.getPlaySeconds()) + " / " + formatTime (rec.getPlayLengthSeconds());
        else if (rec.getLoadedFile() != juce::File())
            time = formatTime (rec.getStartSeconds()) + " / " + formatTime (rec.getPlayLengthSeconds());
        else              time = formatTime (0.0);
        const auto v = rec.stateVersion.load() + rec.source->getVersion();
        if (v != seenVersion) { seenVersion = v; refreshTexts(); }
        if (time != shownTime) { shownTime = time; repaint (timeArea); }
        // V bus <-> inputs, inputs added / removed, a multitrack recording opened / closed: other controls.
        // Never while a mouse button is held (the button under it would vanish mid-click).
        const auto layout = ctx.engine.getLayoutVersion() + (uint32_t) rec.mode->getVersion() * 7u;
        if ((layout != shownLayout || rec.hasProject() != shownMulti)
            && ! juce::ModifierKeys::currentModifiers.isAnyMouseButtonDown())
        {
            const bool rebuildNeeded = layout != shownLayout;
            shownLayout = layout;
            shownMulti = rec.hasProject();
            if (rebuildNeeded) rebuildSources();
            resized();
            refreshTexts();
        }
        wave.update();
    }

private:
    void openFull()
    {
        if (ctx.openRecorder) ctx.openRecorder();
    }

    /** The source buttons: the V buses (one is lit) or an arm button per input. */
    void rebuildSources()
    {
        sources.clear();
        arms.clear();
        shownLayout = ctx.engine.getLayoutVersion() + (uint32_t) rec.mode->getVersion() * 7u;
        shownMulti = rec.hasProject();
        const bool inputs = rec.recordsInputs();
        if (! inputs)
            for (int k = 0; k < kMaxVirtBuses; ++k)
            {
                const int b = virtBusIndex (k);
                if (! ctx.engine.isBusActive (b)) continue;
                sources.push_back (std::make_unique<Toggle> (ctx, *rec.source, busLabel (b), theme::busColour (b)));
                sources.back()->choiceValue = k;
                sources.back()->setTooltip ("Record " + busLabel (b) + " (" + ctx.engine.buses[(size_t) b].name + ")");
                sourceSec.addAndMakeVisible (*sources.back());
            }
        else
            for (int i = 0; i < kMaxInputs; ++i)
            {
                if (! ctx.engine.isInputActive (i)) continue;
                arms.push_back (std::make_unique<Toggle> (ctx, *rec.arm[(size_t) i], "IN" + juce::String (i + 1), theme::mute));
                arms.back()->setTooltip ("Arm " + ctx.engine.inputs[(size_t) i].name + ": REC records it as its own track");
                sourceSec.addAndMakeVisible (*arms.back());
            }
        tapSeg.setVisible (inputs);
    }

    void refreshTexts()
    {
        const bool recording = rec.isRecording(), playing = rec.isPlaying();
        if (recording && rec.recordsInputs()) stateText = "Recording inputs  ->  " + rec.getRecordingFile().getFileName();
        else if (recording) stateText = "Recording " + busLabel (rec.getRecordSourceBus()) + "  ->  " + rec.getRecordingFile().getFileName();
        else if (playing) stateText = "Playing";
        else if (rec.getLastError().isNotEmpty()) stateText = rec.getLastError();
        else              stateText = "Stopped";

        sourceText = rec.recordsInputs() ? juce::String ("No input in use.")
                   : sources.empty() ? juce::String ("No virtual output (V bus) in use - add one to record.")
                                     : "Records " + busLabel (rec.getRecordSourceBus()) + " after its fader and limiter into  "
                                           + rec.getFolder().getFileName();
        folderChip.text = "Folder...";
        formatChip.text = rec.bitDepth >= 32 ? "WAV 32f" : "WAV " + juce::String (rec.bitDepth);

        const auto file = rec.getLoadedFile();
        deleteBtn.setEnabled (file != juce::File() && ! recording);
        const bool trimmed = rec.isTrimmed() && ! recording;
        for (auto* chip : { &cutChip, &saveCopyChip, &resetTrimChip })
        {
            chip->setEnabled (trimmed);
            chip->setAlpha (trimmed ? 1.0f : 0.4f);
        }
        cutChip.active = trimmed;
        fileTitle = file != juce::File() ? file.getFileName() : juce::String ("No file loaded");
        fileInfo = file != juce::File() ? file.getParentDirectory().getFullPathName() : juce::String();
        if (rec.hasProject())
        {
            fileTitle = rec.getProjectFolder().getFileName();
            fileInfo = juce::String (rec.getNumTracks()) + " tracks  -  edit and export them in the full view";
        }
        if (rec.isTrimmed())
            fileInfo = "keeps " + formatTime (rec.getTrimIn()) + " - " + formatTime (rec.getTrimOut()) + "  ("
                     + formatTime (rec.getTrimOut() - rec.getTrimIn()) + ")  -  Cut writes it";
        for (auto* chip : { &folderChip, &formatChip }) chip->repaint();
        repaint();
    }

    void confirmDelete()
    {
        const auto file = rec.getLoadedFile();
        if (file == juce::File() || rec.isRecording()) return;
        juce::Component::SafePointer<RecorderDetail> safe (this);
        dialog::confirm (this, dialog::Kind::danger, "Delete this recording?",
                         file.getFileName() + "\n\nThe track is removed from the recorder and the file is moved to the Recycle Bin.",
                         "Delete", [safe, file]
                         {
                             if (safe == nullptr || safe->rec.getLoadedFile() != file) return;
                             juce::String err;
                             if (! safe->rec.deleteLoadedFile (err))
                                 dialog::message (safe.getComponent(), dialog::Kind::warning, "Recorder", err);
                             safe->refreshTexts();
                         });
    }

    void confirmCut()
    {
        const auto file = rec.getLoadedFile();
        if (file == juce::File() || ! rec.isTrimmed()) return;
        const bool wav = file.hasFileExtension ("wav");
        juce::Component::SafePointer<RecorderDetail> safe (this);
        dialog::confirm (this, dialog::Kind::question, "Cut the recording?",
                         file.getFileName() + "\n\nKeeps " + formatTime (rec.getTrimIn()) + " - " + formatTime (rec.getTrimOut()) + ". "
                             + (wav ? "The original file goes to the Recycle Bin." : "The result is saved as a new WAV file next to it."),
                         "Cut", [safe, file]
                         {
                             if (safe == nullptr || safe->rec.getLoadedFile() != file) return;
                             juce::String err;
                             if (! safe->rec.applyTrim (err))
                                 dialog::message (safe.getComponent(), dialog::Kind::warning, "Recorder", err);
                             safe->refreshTexts();
                         });
    }

    void chooseFolder()
    {
        chooser = std::make_unique<juce::FileChooser> ("Folder for recordings", rec.getFolder());
        juce::Component::SafePointer<RecorderDetail> safe (this);
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                              [safe] (const juce::FileChooser& fc)
                              {
                                  if (safe == nullptr || fc.getResult() == juce::File()) return;
                                  safe->rec.folder = fc.getResult();
                                  safe->rec.stateVersion.fetch_add (1);
                              });
    }

    void chooseFormat()
    {
        juce::PopupMenu m;
        for (int bits : { 16, 24, 32 })
            m.addItem (bits == 32 ? "WAV 32-bit float" : "WAV " + juce::String (bits) + "-bit", true, rec.bitDepth == bits,
                       [this, bits] { rec.bitDepth = bits; rec.stateVersion.fetch_add (1); });
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&formatChip));
    }

    void openFile()
    {
        const auto start = rec.getLoadedFile() != juce::File() ? rec.getLoadedFile().getParentDirectory() : rec.getFolder();
        chooser = std::make_unique<juce::FileChooser> ("Open audio file", start, "*.wav;*.aif;*.aiff;*.flac;*.ogg;*.mp3;*.wma");
        juce::Component::SafePointer<RecorderDetail> safe (this);
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                              [safe] (const juce::FileChooser& fc)
                              {
                                  if (safe == nullptr || ! fc.getResult().existsAsFile()) return;
                                  juce::String err;
                                  if (! safe->rec.loadFile (fc.getResult(), err))
                                      dialog::message (safe.getComponent(), dialog::Kind::warning, "Recorder", err);
                              });
    }

    UiContext& ctx;
    Recorder& rec;
    Section sourceSec, takeSec, outSec;
    Toggle recBtn, playBtn, stopBtn, loopBtn;
    ChoiceSegments modeSeg, tapSeg;
    TrashButton deleteBtn;
    Knob level;
    WaveformView wave;
    Chip folderChip { "Folder...", theme::text }, formatChip { "WAV 24", theme::text };
    Chip openChip { "Open File...", theme::text }, lastChip { "Last Take", theme::text }, showChip { "Show", theme::text };
    Chip cutChip { "Cut", theme::solo }, saveCopyChip { "Save copy", theme::text }, resetTrimChip { "Reset", theme::text };
    Chip closeChip { "Close", theme::text };
    std::vector<std::unique_ptr<Toggle>> sources, arms, hwOuts, virtOuts;
    uint32_t shownLayout = 0;
    bool shownMulti = false;
    std::unique_ptr<juce::FileChooser> chooser;
    juce::Rectangle<int> timeArea, sourceInfo, fileArea, hwLabel, virtLabel, sourceLabel;
    juce::String shownTime, stateText, sourceText, fileTitle, fileInfo;
    uint64_t seenVersion = 0;
};
} // namespace

std::unique_ptr<juce::Component> makeStemsPanel (UiContext& c, ChannelFx& s) { return std::make_unique<StemsPanel> (c, s); }
std::unique_ptr<juce::Component> makeUtilityPanel (UiContext& c, UtilityFx& u) { return std::make_unique<UtilityPanel> (c, u); }
std::unique_ptr<juce::Component> makeTransposePanel (UiContext& c, ChannelFx& s) { return std::make_unique<TransposePanel> (c, s.transpose); }
std::unique_ptr<juce::Component> makeCompPanel (UiContext& c, CompFx& f) { return std::make_unique<CompPanel> (c, f); }
std::unique_ptr<juce::Component> makeSidechainPanel (UiContext& c, int ch, SidechainFx& f) { return std::make_unique<scui::Panel> (c, ch, f); }
std::unique_ptr<juce::Component> makeReverbPanel (UiContext& c, ReverbFx& f) { return std::make_unique<rvui::Panel> (c, f); }
std::unique_ptr<juce::Component> makeDeEsserPanel (UiContext& c, DeEsserFx& f) { return std::make_unique<dsui::Panel> (c, f); }
std::unique_ptr<juce::Component> makeSaturationPanel (UiContext& c, SaturationFx& f) { return std::make_unique<satui::Panel> (c, f); }
std::unique_ptr<juce::Component> makeFxRack (UiContext& c, int channel, std::function<void()> scan)
{
    return std::make_unique<FxRack> (c, channel, std::move (scan));
}
void updateFxRackMeters (juce::Component* rack)
{
    if (auto* r = dynamic_cast<FxRack*> (rack)) r->updateMeters();
}

//==============================================================================
EqGraph::EqGraph (UiContext& c, ParamEq& e, juce::Colour col, bool lg) : ctx (c), eq (e), colour (col), large (lg)
{
    ParamPoller::attach (this);
    setTooltip ("Click an empty spot to add a band. Drag a point: frequency / gain (Q for cut, notch, band pass). "
                "Mouse wheel: Q. Double-click or right-click a point: remove / change type.");
}

EqGraph::~EqGraph() { ParamPoller::detach (this); }

void EqGraph::resized()
{
    const auto r = getLocalBounds().toFloat();
    plot = large ? r.withTrimmedLeft (36.0f).withTrimmedRight (40.0f).withTrimmedTop (10.0f).withTrimmedBottom (22.0f) : r;
    rebuildCurve();
    rebuildMatch();
}

float EqGraph::freqToX (float f) const { return plot.getX() + plot.getWidth() * std::log (f / 20.0f) / std::log (1000.0f); }
float EqGraph::xToFreq (float x) const
{
    return juce::jlimit (20.0f, 20000.0f, 20.0f * std::pow (1000.0f, (x - plot.getX()) / juce::jmax (1.0f, plot.getWidth())));
}
float EqGraph::dbToY (float db) const   { return plot.getCentreY() - db / kViewDb * plot.getHeight() * 0.5f; }
float EqGraph::yToDb (float y) const    { return (plot.getCentreY() - y) / juce::jmax (1.0f, plot.getHeight() * 0.5f) * kViewDb; }
float EqGraph::specToY (float db) const { return plot.getY() + plot.getHeight() * (kSpecTopDb - db) / (kSpecTopDb - kSpecBottomDb); }

juce::Point<float> EqGraph::nodePos (int k) const
{
    const int t = juce::roundToInt (eq.type[(size_t) k]->get());
    const float y = ParamEq::typeUsesGain (t) ? dbToY (eq.gain[(size_t) k]->get()) : dbToY (0.0f);
    return { freqToX (eq.freq[(size_t) k]->get()), y };
}

void EqGraph::setSelectedBand (int b)
{
    b = juce::jlimit (0, ParamEq::kBands - 1, b);
    if (b == selected) return;
    selected = b;
    repaint();
    if (onBandSelected) onBandSelected (b);
}

void EqGraph::pollParams()
{
    if (const auto sum = eq.versionSum(); sum != seen) { seen = sum; rebuildCurve(); rebuildMatch(); repaint(); }
    if (match != nullptr)
        if (const auto sig = (uint64_t) match->previewVersion * 1000003ull + (uint64_t) match->capture; sig != matchSeen)
        { matchSeen = sig; rebuildMatch(); repaint(); }
}

//------------------------------------------------------------------------------ Match overlay
float EqGraph::matchSpecToY (float db) const
{
    // Captured spectra (normalised: 0 dB = the mids): +21 .. -39 dB over the plot.
    return plot.getY() + plot.getHeight() * (21.0f - juce::jlimit (-45.0f, 25.0f, db)) / 60.0f;
}

void EqGraph::setMatch (eqmatch::State* s)
{
    match = s;
    rangeHandle = rangeHover = 0;
    matchSeen = ~0ull;
    rebuildMatch();
    repaint();
}

void EqGraph::rebuildMatch()
{
    matchSource.clear();
    matchReference.clear();
    matchFill.clear();
    matchFill2.clear();
    matchPreview.clear();
    if (plot.getWidth() < 2.0f) return;
    // What the match does (also outside match mode, so the curve shows where it comes from); both sides in the L+R view.
    auto fill = [&] (juce::Path& p, int side)
    {
        const auto* c = eq.matchCurve (side);
        if (c == nullptr || ! (eq.matchOn->isOn() || match != nullptr)) return;
        const float y0 = dbToY (0.0f);
        p.startNewSubPath (plot.getX(), y0);
        for (float x = plot.getX(); x <= plot.getRight() + 0.5f; x += 1.0f)
            p.lineTo (x, dbToY (juce::jlimit (-19.5f, 19.5f, (float) match::fineAt (*c, xToFreq (x)))));
        p.lineTo (plot.getRight(), y0);
        p.closeSubPath();
    };
    fill (matchFill, mainSide());
    if (bothSides()) fill (matchFill2, 1);
    if (match == nullptr) return;
    const double width = match::smoothingOctaves (eq.matchSmooth->get() * 0.01f);
    auto line = [&] (const std::vector<float>& curve)
    {
        juce::Path p;
        const auto shown = match::smoothFine (curve, width);
        bool first = true;
        for (float x = plot.getX(); x <= plot.getRight() + 0.5f; x += 1.0f)
        {
            const float y = matchSpecToY ((float) match::fineAt (shown, xToFreq (x)));
            if (first) p.startNewSubPath (x, y); else p.lineTo (x, y);
            first = false;
        }
        return p;
    };
    if (const auto& r = eq.matchSpectrum (true, viewSide); ! r.empty()) matchReference = line (r);
    if (const auto& s = eq.matchSpectrum (false, viewSide); ! s.empty()) matchSource = line (s);
    if (match->converting && ! match->preview.empty())
    {
        const double sr = 48000.0;
        bool first = true;
        for (float x = plot.getX(); x <= plot.getRight() + 0.5f; x += 2.0f)
        {
            const double f = xToFreq (x);
            double db = 0.0;
            for (size_t i = 0; i < match->preview.size(); ++i)
            {
                const int side = i < match->previewSides.size() ? match->previewSides[i] : ParamEq::both;
                if (side == ParamEq::both || side == mainSide() + 1)
                {
                    const auto& b = match->preview[i];
                    db += ParamEq::bandDb (b.type, sr, b.freq, b.q, b.gainDb, f);
                }
            }
            const float y = dbToY (juce::jlimit (-19.5f, 19.5f, (float) db));
            if (first) matchPreview.startNewSubPath (x, y); else matchPreview.lineTo (x, y);
            first = false;
        }
    }
}

int EqGraph::hitRange (juce::Point<float> p) const
{
    if (match == nullptr) return 0;
    int best = 0;
    float bestD = 1.0e9f;
    for (int h = 1; h <= 2; ++h)
    {
        const float x = freqToX ((h == 1 ? eq.matchLow : eq.matchHigh)->get());
        const float dx = std::abs (p.x - x);
        const bool inTab = p.y >= plot.getY() - 4.0f && p.y <= plot.getY() + 28.0f && dx <= 8.0f;
        if ((inTab || (dx <= 3.0f && plot.contains (p))) && dx < bestD) { bestD = dx; best = h; }
    }
    return best;
}

void EqGraph::setRange (int handle, float x)
{
    const float f = xToFreq (juce::jlimit (plot.getX(), plot.getRight(), x));
    if (handle == 1) eq.matchLow->set (juce::jlimit (20.0f, juce::jmax (20.0f, eq.matchHigh->get() / 1.5f), f));
    else             eq.matchHigh->set (juce::jlimit (juce::jmin (20000.0f, eq.matchLow->get() * 1.5f), 20000.0f, f));
}

float EqGraph::curveDbAt (float f) const
{
    const double sr = 48000.0;
    double total = 0.0;
    for (int k = 0; k < ParamEq::kBands; ++k)
        if (eq.bandOn[(size_t) k]->isOn() && eq.bandActive (k) && eq.bandOnSide (k, mainSide()))
            total += eq.bandDb (k, f, sr);
    if (eq.matchActive())
        if (const auto* c = eq.matchCurve (mainSide())) total += match::fineAt (*c, f);
    return (float) juce::jlimit (-40.0, 40.0, total);
}

void EqGraph::rebuildCurve()
{
    curve.clear();
    otherCurve.clear();
    for (auto& p : bandCurves) p.clear();
    if (plot.getWidth() < 2.0f) return;
    const bool split = eq.modeIndex() != ParamEq::stereo;

    const double sr = 48000.0;
    dsp::BiquadCoeffs cs[ParamEq::kBands], cs2[ParamEq::kBands];
    int nsec[ParamEq::kBands] {};
    bool used[ParamEq::kBands];
    for (int k = 0; k < ParamEq::kBands; ++k)
    {
        used[k] = eq.bandOn[(size_t) k]->isOn();
        if (used[k] || (split && eq.bandOn[(size_t) k]->isOn()))
            nsec[k] = ParamEq::sections ((int) eq.type[(size_t) k]->get(), sr, eq.freq[(size_t) k]->get(), eq.q[(size_t) k]->get(),
                                         eq.gain[(size_t) k]->get(), cs[k], cs2[k]);
    }

    const float y0 = dbToY (0.0f);
    bool first = true;
    const std::vector<float>* matched = eq.matchActive() ? eq.matchCurve (mainSide()) : nullptr;
    const std::vector<float>* matchedOther = split && eq.matchActive() ? eq.matchCurve (otherSide()) : nullptr;
    bool firstOther = true;
    for (float x = plot.getX(); x <= plot.getRight() + 0.5f; x += 2.0f)
    {
        const float f = xToFreq (x);
        double total = matched != nullptr ? match::fineAt (*matched, f) : 0.0;
        double other = matchedOther != nullptr ? match::fineAt (*matchedOther, f) : 0.0;
        for (int k = 0; k < ParamEq::kBands; ++k)
        {
            if (! used[k]) continue;
            const double db = cs[k].magnitudeDb (f, sr) + (nsec[k] > 1 ? cs2[k].magnitudeDb (f, sr) : 0.0);
            if (split && eq.bandActive (k) && eq.bandOnSide (k, otherSide())) other += db;
            if (eq.bandActive (k) && eq.bandOnSide (k, mainSide())) total += db;
            if (! eq.bandOnSide (k, viewSide)) continue;   // the other side's band: only in its (dashed) curve
            const float y = dbToY ((float) juce::jlimit (-40.0, 40.0, db));
            if (first) { bandCurves[(size_t) k].startNewSubPath (x, y0); }
            bandCurves[(size_t) k].lineTo (x, y);
        }
        const float y = dbToY ((float) juce::jlimit (-40.0, 40.0, total));
        if (first) curve.startNewSubPath (x, y);
        else       curve.lineTo (x, y);
        first = false;
        if (split)
        {
            const float yo = dbToY ((float) juce::jlimit (-40.0, 40.0, other));
            if (firstOther) otherCurve.startNewSubPath (x, yo); else otherCurve.lineTo (x, yo);
            firstOther = false;
        }
    }
    for (int k = 0; k < ParamEq::kBands; ++k)
        if (used[k] && ! bandCurves[(size_t) k].isEmpty())
        {
            bandCurves[(size_t) k].lineTo (plot.getRight(), y0);
            bandCurves[(size_t) k].closeSubPath();
        }
}

juce::Path EqGraph::spectrumPath (const std::vector<float>& cols) const
{
    if (cols.size() < 2 || plot.getWidth() <= 2.0f) return {};
    juce::Path p;
    p.startNewSubPath (plot.getX(), plot.getBottom());
    float x = plot.getX();
    for (size_t i = 0; i < cols.size(); ++i)
    {
        x = juce::jmin (plot.getRight(), plot.getX() + (float) (i * kSpectrumStep));
        p.lineTo (x, specToY (juce::jlimit (kSpecBottomDb - 6.0f, kSpecTopDb + 6.0f, cols[i])));
    }
    p.lineTo (x, plot.getBottom());
    p.closeSubPath();
    return p.createPathWithRoundedCorners (5.0f);
}

void EqGraph::setSpectrum (const std::vector<float>& cols)
{
    spectrum = spectrumPath (cols);
    repaint (plot.getSmallestIntegerContainer());
}

void EqGraph::setInputSpectrum (const std::vector<float>& cols)
{
    if (cols.empty() && inputSpectrum.isEmpty()) return;
    inputSpectrum = spectrumPath (cols);   // repainted with the coloured one (setSpectrum follows each frame)
}

void EqGraph::paint (juce::Graphics& g)
{
    const auto r = getLocalBounds().toFloat();
    // Dark themes: the graph keeps the Legacy colours (a dark display). Light: a light display (user 13.11.).
    const bool lightGraph = theme::light();
    const juce::Colour graphBg (lightGraph ? 0xfff0f2f6 : 0xff0d0f13), graphLine (lightGraph ? 0xffcfd5de : 0xff2a313e),
                       graphDim (lightGraph ? 0xff7d8798 : 0xff8b94a5), inputGrey (lightGraph ? 0xff7d8798 : 0xff9aa3b5);
    const auto curveColour = lightGraph ? theme::text : juce::Colour (0xffe8ebf1);
    const auto numberInk = lightGraph ? theme::text : graphBg;   // dark digits on the light band colours
    const auto accent = colour == theme::accentHw && ! lightGraph ? juce::Colour (0xff8d6cff) : colour;
    g.setColour (graphBg);
    g.fillRoundedRectangle (r, 6.0f);

    // Grid + scales
    g.setFont (theme::font (large ? 10.5f : 9.5f));
    for (float f : { 20.0f, 50.0f, 100.0f, 200.0f, 500.0f, 1000.0f, 2000.0f, 5000.0f, 10000.0f, 20000.0f })
    {
        const float x = freqToX (f);
        if (f > 20.0f && f < 20000.0f)
        {
            g.setColour (graphLine.withAlpha (0.5f));
            g.fillRect (x, plot.getY(), 1.0f, plot.getHeight());
        }
        else if (! large) continue;
        const auto label = f >= 1000 ? juce::String ((int) (f / 1000)) + "k" : juce::String ((int) f);
        g.setColour (theme::textFaint);
        if (large)
            g.drawText (label, juce::Rectangle<float> (x - 20.0f, plot.getBottom() + 4.0f, 40.0f, 14.0f), juce::Justification::centred);
        else
            g.drawText (label, (int) x + 2, (int) r.getBottom() - 13, 30, 12, juce::Justification::left);
    }
    for (float db = -18.0f; db <= 18.0f; db += 6.0f)
    {
        const float y = dbToY (db);
        g.setColour (db == 0.0f ? graphLine : graphLine.withAlpha (0.4f));
        g.fillRect (plot.getX(), y, plot.getWidth(), 1.0f);
        if (large)
        {
            g.setColour (db == 0.0f ? graphDim : theme::textFaint);
            g.drawText ((db > 0 ? "+" : "") + juce::String ((int) db), juce::Rectangle<float> (0.0f, y - 7.0f, plot.getX() - 6.0f, 14.0f),
                        juce::Justification::centredRight);
        }
    }
    if (large && ! spectrum.isEmpty())
    {
        // Spectrum level scale (dBFS) on the right
        g.setColour (accent.withAlpha (0.55f));
        for (float db = kSpecTopDb; db >= kSpecBottomDb; db -= 24.0f)
            g.drawText (juce::String ((int) db), juce::Rectangle<float> (plot.getRight() + 6.0f, specToY (db) - 7.0f, r.getRight() - plot.getRight() - 8.0f, 14.0f),
                        juce::Justification::centredLeft);
    }

    {
        juce::Graphics::ScopedSaveState clip (g);
        g.reduceClipRegion (plot.getSmallestIntegerContainer());

        // Match EQ: the captured spectra (reference orange, this channel blue), behind everything else
        auto filled = [&] (const juce::Path& line, juce::Colour c)
        {
            if (line.isEmpty()) return;
            const auto b = line.getBounds();
            juce::Path area (line);
            area.lineTo (b.getRight(), plot.getBottom());
            area.lineTo (b.getX(), plot.getBottom());
            area.closeSubPath();
            g.setColour (c.withAlpha (0.05f));
            g.fillPath (area);
            g.setColour (c.withAlpha (0.9f));
            g.strokePath (line, juce::PathStrokeType (1.2f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        };
        filled (matchReference, eqmatch::kReferenceColour);
        filled (matchSource, eqmatch::kSourceColour);
        if (! matchFill.isEmpty())   // what the match does (a filter of this EQ until it is turned into bands)
        {
            const bool live = eq.matchOn->isOn() && eq.on->isOn();
            g.setColour (live ? curveColour.withAlpha (0.13f) : graphDim.withAlpha (0.10f));
            g.fillPath (matchFill);
            if (! matchFill2.isEmpty())   // L+R view: the second side's match
            {
                g.setColour ((live ? juce::Colour (0xffc99cff) : graphDim).withAlpha (live ? 0.13f : 0.10f));
                g.fillPath (matchFill2);
            }
        }

        if (! inputSpectrum.isEmpty())   // before the EQ: grey, behind (where the EQ cuts, grey shows above the colour)
        {
            g.setColour (inputGrey.withAlpha (0.13f));
            g.fillPath (inputSpectrum);
            g.setColour (inputGrey.withAlpha (0.45f));
            g.strokePath (inputSpectrum, juce::PathStrokeType (1.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }
        if (! spectrum.isEmpty())
        {
            g.setGradientFill (juce::ColourGradient (accent.withAlpha (0.28f), 0.0f, plot.getY(),
                                                     accent.withAlpha (0.03f), 0.0f, plot.getBottom(), false));
            g.fillPath (spectrum);
            g.setColour (accent.withAlpha (0.5f));
            g.strokePath (spectrum, juce::PathStrokeType (1.2f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }

        const bool on = eq.on->isOn();
        for (int k = 0; k < ParamEq::kBands; ++k)
        {
            if (bandCurves[(size_t) k].isEmpty() || ! eq.enabled[(size_t) k]->isOn()) continue;
            const auto bc = on ? theme::bandColour (k) : graphDim;
            const bool emphasise = k == selected || k == hovered;
            g.setColour (bc.withAlpha (emphasise ? 0.22f : 0.10f));
            g.fillPath (bandCurves[(size_t) k]);
            if (emphasise)
            {
                g.setColour (bc.withAlpha (0.6f));
                g.strokePath (bandCurves[(size_t) k], juce::PathStrokeType (1.0f));
            }
        }
        g.setColour (on ? curveColour.withAlpha (0.92f) : graphDim);
        const juce::Colour secondColour (lightGraph ? 0xff8a4fd6 : 0xffc99cff);
        if (! otherCurve.isEmpty() && bothSides())   // L+R view: the second side's curve in its own colour
        {
            g.setColour (on ? secondColour.withAlpha (0.92f) : graphDim);
            g.strokePath (otherCurve, juce::PathStrokeType (2.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }
        else if (! otherCurve.isEmpty())   // one side shown: the other side's curve thin, dashed and dim
        {
            juce::Path dashed;
            const float dash[2] = { 4.0f, 4.0f };
            if (theme::dashable (otherCurve)) juce::PathStrokeType (1.2f).createDashedStroke (dashed, otherCurve, dash, 2);
            g.setColour (graphDim.withAlpha (0.8f));
            g.fillPath (dashed);
        }
        if (large && eq.modeIndex() != ParamEq::stereo)   // legend: which line is which side
        {
            const bool ms = eq.modeIndex() == ParamEq::midSide;
            auto lg = juce::Rectangle<float> (plot.getX() + 10.0f, plot.getY() + 8.0f, 200.0f, 14.0f);
            auto item = [&] (const juce::String& name, juce::Colour c, bool dashedLine)
            {
                auto sw = lg.removeFromLeft (18.0f);
                g.setColour (c);
                if (dashedLine) for (float x = sw.getX(); x < sw.getRight(); x += 6.0f) g.fillRect (x, sw.getCentreY() - 0.75f, 3.0f, 1.5f);
                else g.fillRect (sw.getX(), sw.getCentreY() - 1.0f, sw.getWidth(), 2.0f);
                lg.removeFromLeft (5.0f);
                g.setFont (theme::font (10.5f, true));
                g.drawText (name, lg.removeFromLeft (46.0f), juce::Justification::centredLeft);
            };
            const juce::String n0 = ms ? "MID" : "LEFT", n1 = ms ? "SIDE" : "RIGHT";
            if (bothSides()) { item (n0, curveColour, false); item (n1, secondColour, false); }
            else { item (mainSide() == 0 ? n0 : n1, curveColour, false); item (mainSide() == 0 ? n1 : n0, graphDim, true); }
        }
        g.setColour (on ? curveColour.withAlpha (0.92f) : graphDim);
        g.strokePath (curve, juce::PathStrokeType (2.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        if (! matchPreview.isEmpty())   // "into bands": what the bands would do (dashed)
        {
            juce::Path dashed;
            const float dash[2] = { 5.0f, 4.0f };
            if (theme::dashable (matchPreview)) juce::PathStrokeType (1.8f).createDashedStroke (dashed, matchPreview, dash, 2);
            g.setColour (lightGraph ? juce::Colour (0xff1c2330).withAlpha (0.85f) : juce::Colours::white.withAlpha (0.85f));
            g.fillPath (dashed);
        }
    }

    if (match != nullptr)   // the frequency range of the match: shaded outside, a handle at each end
    {
        const float xl = freqToX (eq.matchLow->get()), xh = freqToX (eq.matchHigh->get());
        g.setColour (graphBg.withAlpha (0.55f));
        g.fillRect (juce::Rectangle<float> (plot.getX(), plot.getY(), juce::jmax (0.0f, xl - plot.getX()), plot.getHeight()));
        g.fillRect (juce::Rectangle<float> (xh, plot.getY(), juce::jmax (0.0f, plot.getRight() - xh), plot.getHeight()));
        for (int h = 1; h <= 2; ++h)
        {
            const float x = h == 1 ? xl : xh;
            const bool lit = rangeHover == h || rangeHandle == h;
            g.setColour (curveColour.withAlpha (lit ? 0.9f : 0.45f));
            g.fillRect (x - 0.5f, plot.getY(), 1.0f, plot.getHeight());
            const auto tab = juce::Rectangle<float> (x - 6.0f, plot.getY(), 12.0f, 24.0f);
            g.setColour (lightGraph ? juce::Colour (0xffffffff) : juce::Colour (0xff1c2129));
            g.fillRoundedRectangle (tab, 4.0f);
            g.setColour (curveColour.withAlpha (lit ? 0.95f : 0.6f));
            g.drawRoundedRectangle (tab.reduced (0.5f), 4.0f, 1.2f);
            g.fillRect (x - 0.5f, plot.getY() + 7.0f, 1.0f, 10.0f);
        }
    }

    // Points: only the bands in use
    bool any = false;
    const float rad = large ? 8.0f : 7.0f;
    for (int k = 0; k < ParamEq::kBands; ++k)
    {
        if (! eq.bandOn[(size_t) k]->isOn()) continue;
        any = true;
        const auto p = nodePos (k);
        const bool bandEnabled = eq.enabled[(size_t) k]->isOn();
        const auto bc = eq.on->isOn() ? theme::bandColour (k) : graphDim;
        auto node = juce::Rectangle<float> (p.x - rad, p.y - rad, rad * 2.0f, rad * 2.0f);
        const int side = eq.bandSide (k);
        if (! eq.bandOnSide (k, viewSide))   // a band of the other side: a small dim ring, not editable here
        {
            g.setColour (bc.withAlpha (0.35f));
            g.drawEllipse (node.reduced (rad * 0.35f), 1.2f);
            continue;
        }
        if (side != ParamEq::both)   // a band of one side only: its letter next to it
        {
            const bool ms = eq.modeIndex() == ParamEq::midSide;
            g.setColour (bc.withAlpha (0.9f));
            g.setFont (theme::font (large ? 9.5f : 8.5f, true));
            g.drawText (side == ParamEq::first ? (ms ? "M" : "L") : (ms ? "S" : "R"),
                        juce::Rectangle<float> (node.getRight() + 1.0f, node.getY() - 8.0f, 12.0f, 10.0f), juce::Justification::centredLeft);
        }
        if (k == selected || k == hovered)
        {
            g.setColour (bc.withAlpha (k == selected ? 0.3f : 0.18f));
            g.fillEllipse (node.expanded (5.0f));
        }
        if (bandEnabled)
        {
            g.setColour (bc);
            g.fillEllipse (node);
        }
        else   // switched off: hollow
        {
            g.setColour (graphBg);
            g.fillEllipse (node);
            g.setColour (bc.withAlpha (0.7f));
            g.drawEllipse (node.reduced (0.75f), 1.5f);
        }
        if (k == selected)
        {
            g.setColour (curveColour);
            g.drawEllipse (node.expanded (1.5f), 1.5f);
        }
        g.setColour (bandEnabled ? numberInk : bc);
        g.setFont (theme::font (large ? 10.5f : 9.5f, true));
        g.drawText (juce::String (k + 1), node, juce::Justification::centred);
    }
    if (ghostBand >= 0)
    {
        const auto bc = theme::bandColour (ghostBand);
        auto node = juce::Rectangle<float> (ghostPos.x - rad, ghostPos.y - rad, rad * 2.0f, rad * 2.0f);
        g.setColour (bc.withAlpha (0.22f));
        g.fillEllipse (node);
        g.setColour (bc.withAlpha (0.7f));
        g.drawEllipse (node, 1.2f);
        g.setFont (theme::font (large ? 10.5f : 9.5f, true));
        g.drawText (juce::String (ghostBand + 1), node, juce::Justification::centred);
    }
    if (! any && ghostBand < 0 && match == nullptr && ! eq.matchMode())
    {
        g.setColour (theme::textFaint);
        g.setFont (theme::font (large ? 13.0f : 11.0f));
        g.drawText ("Click to add a band", plot.withTrimmedBottom (plot.getHeight() * 0.5f + 8.0f), juce::Justification::centredBottom);
    }
}

int EqGraph::hitBand (juce::Point<float> p) const
{
    int best = -1;
    float bestD = large ? 18.0f : 16.0f;
    for (int k = 0; k < ParamEq::kBands; ++k)
    {
        if (! eq.bandOn[(size_t) k]->isOn() || ! eq.bandOnSide (k, viewSide)) continue;
        const float d = nodePos (k).getDistanceFrom (p);
        if (d < bestD) { bestD = d; best = k; }
    }
    return best;
}

int EqGraph::addBand (float f, float gainDb)
{
    for (int k = 0; k < ParamEq::kBands; ++k)
    {
        const auto i = (size_t) k;
        if (eq.bandOn[i]->isOn()) continue;
        eq.type[i]->set ((float) ParamEq::Bell);
        eq.q[i]->set (1.0f);
        eq.freq[i]->set (f);
        eq.gain[i]->set (std::round (gainDb * 10.0f) / 10.0f);
        eq.enabled[i]->set (1.0f);
        // Left / right or mid / side: a new band works on the side shown.
        eq.chan[i]->set ((float) (eq.modeIndex() == ParamEq::stereo || bothSides() ? ParamEq::both : viewSide + 1));
        eq.bandOn[i]->set (1.0f);
        if (! eq.on->isOn()) eq.on->set (1.0f);
        return k;
    }
    return -1;
}

void EqGraph::removeBand (int k)
{
    const auto i = (size_t) k;
    eq.bandOn[i]->set (0.0f);
    for (auto* p : { eq.type[i], eq.gain[i], eq.freq[i], eq.q[i], eq.enabled[i], eq.chan[i] }) p->reset();
    if (hovered == k) hovered = -1;
    if (selected == k)
        for (int j = 0; j < ParamEq::kBands; ++j)
            if (eq.bandOn[(size_t) j]->isOn()) { setSelectedBand (j); break; }
    repaint();
}

void EqGraph::showBandMenu (int k)
{
    juce::PopupMenu m;
    m.addSectionHeader ("Band " + juce::String (k + 1));
    const auto names = ParamEq::typeNames();
    const int cur = juce::roundToInt (eq.type[(size_t) k]->get());
    juce::Component::SafePointer<EqGraph> safe (this);
    for (int t = 0; t < names.size(); ++t)
        m.addItem (names[t], true, t == cur, [safe, k, t] { if (safe != nullptr) safe->eq.type[(size_t) k]->set ((float) t); });
    m.addSeparator();
    const bool en = eq.enabled[(size_t) k]->isOn();
    m.addItem (en ? "Switch band off" : "Switch band on", [safe, k, en] { if (safe != nullptr) safe->eq.enabled[(size_t) k]->set (en ? 0.0f : 1.0f); });
    m.addItem ("Remove band", [safe, k] { if (safe != nullptr) safe->removeBand (k); });
    m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (this).withMousePosition());
}

juce::Rectangle<float> EqGraph::ghostBounds() const
{
    return juce::Rectangle<float> (ghostPos, ghostPos).expanded (12.0f);
}

void EqGraph::setGhost (int band, juce::Point<float> pos)
{
    if (band == ghostBand && (band < 0 || pos == ghostPos)) return;
    if (ghostBand >= 0) repaint (ghostBounds().getSmallestIntegerContainer());
    ghostBand = band;
    ghostPos = pos;
    if (ghostBand >= 0) repaint (ghostBounds().getSmallestIntegerContainer());
    else repaint(); // the "Click to add a band" hint may come back
}

void EqGraph::mouseMove (const juce::MouseEvent& e)
{
    const int k = hitBand (e.position);
    if (k != hovered) { hovered = k; repaint(); }
    if (match != nullptr)
    {
        const int h = k < 0 ? hitRange (e.position) : 0;
        if (h != rangeHover)
        {
            rangeHover = h;
            setMouseCursor (h != 0 ? juce::MouseCursor::LeftRightResizeCursor : juce::MouseCursor::NormalCursor);
            repaint();
        }
    }

    // Ghost point where a click would add the next free band: only near the curve, stuck to it
    // at the mouse's horizontal position.
    int freeBand = -1;
    juce::Point<float> pos;
    if (k < 0 && rangeHover == 0 && plot.contains (e.position))
    {
        pos = { e.position.x, dbToY (juce::jlimit (-18.0f, 18.0f, curveDbAt (xToFreq (e.position.x)))) };
        if (std::abs (pos.y - e.position.y) <= (large ? 14.0f : 11.0f))
            for (int j = 0; j < ParamEq::kBands && freeBand < 0; ++j)
                if (! eq.bandOn[(size_t) j]->isOn()) freeBand = j;
    }
    setGhost (freeBand, pos);
}

void EqGraph::mouseExit (const juce::MouseEvent&)
{
    if (rangeHover != 0 && rangeHandle == 0) { rangeHover = 0; setMouseCursor (juce::MouseCursor::NormalCursor); repaint(); }
    if (hovered >= 0) { hovered = -1; repaint(); }
    setGhost (-1, {});
}

void EqGraph::mouseDown (const juce::MouseEvent& e)
{
    const bool onGhost = ghostBand >= 0;
    const auto ghostAt = ghostPos;
    setGhost (-1, {});
    int k = hitBand (e.position);
    if (e.mods.isPopupMenu())
    {
        if (k >= 0) { setSelectedBand (k); showBandMenu (k); }
        return;
    }
    if (k < 0 && ! e.mods.isPopupMenu())
        if (const int h = hitRange (e.position); h > 0) { rangeHandle = h; repaint(); return; }
    if (k < 0)
    {
        if (! plot.contains (e.position)) return;
        const auto at = onGhost ? ghostAt : e.position; // on the curve: the band lands where the ghost was
        k = addBand (xToFreq (at.x), juce::jlimit (-18.0f, 18.0f, yToDb (at.y)));
        if (k < 0) return; // all bands in use
        justAdded = k;
        justAddedTime = juce::Time::getMillisecondCounterHiRes();
    }
    setSelectedBand (k);
    dragging = true;
    dragStartQ = eq.q[(size_t) k]->getNormalised();
}

void EqGraph::mouseDrag (const juce::MouseEvent& e)
{
    if (rangeHandle != 0) { setRange (rangeHandle, e.position.x); return; }
    if (! dragging) return;
    const auto k = (size_t) selected;
    eq.freq[k]->set (xToFreq (juce::jlimit (plot.getX(), plot.getRight(), e.position.x)));
    if (ParamEq::typeUsesGain (juce::roundToInt (eq.type[k]->get())))
        eq.gain[k]->set (yToDb (e.position.y));
    else
        eq.q[k]->setNormalised (dragStartQ - (float) e.getDistanceFromDragStartY() / juce::jmax (1.0f, plot.getHeight()));
    if (! eq.on->isOn()) eq.on->set (1.0f);
}

void EqGraph::mouseDoubleClick (const juce::MouseEvent& e)
{
    // The first click of a double-click on an empty spot already added this band - keep it.
    const int k = hitBand (e.position);
    if (k < 0 || (k == justAdded && juce::Time::getMillisecondCounterHiRes() - justAddedTime < 600.0)) return;
    dragging = false;
    removeBand (k);
}

void EqGraph::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w)
{
    int k = hitBand (e.position);
    if (k < 0) k = selected;
    if (! eq.bandOn[(size_t) k]->isOn()) return;
    auto* q = eq.q[(size_t) k];
    q->setNormalised (q->getNormalised() + (w.deltaY > 0 ? 0.03f : -0.03f));
}

//==============================================================================
/** One band in the large EQ editor (in the band's colour): type picker, gain / freq / Q with
    permanent readouts and "Remove". An unused band shows a placeholder that adds it. */
struct EqEditor::BandColumn final : public juce::Component, private ParamPoller::Client
{
    BandColumn (EqEditor& o, int k)
        : owner (o), band (k), colour (theme::bandColour (k)),
          typeBar (o.ctx, *o.eq.type[(size_t) k], colour),
          gain (o.ctx, *o.eq.gain[(size_t) k], "GAIN", colour),
          freq (o.ctx, *o.eq.freq[(size_t) k], "FREQ", colour),
          q (o.ctx, *o.eq.q[(size_t) k], "Q", colour),
          enabled (o.ctx, *o.eq.enabled[(size_t) k], "ON", colour)
    {
        for (juce::Component* c : std::initializer_list<juce::Component*> { &typeBar, &removeChip, &gain, &freq, &q, &enabled })
            addAndMakeVisible (c);
        addChildComponent (sideChip);
        sideChip.centred = true;
        sideChip.showArrow = false;
        sideChip.setTooltip ("The side this band works on (Left / Right or Mid / Side mode)");
        sideChip.onClick = [this]
        {
            const bool ms = owner.eq.modeIndex() == ParamEq::midSide;
            const int cur = owner.eq.bandSide (band);
            juce::PopupMenu m;
            m.addItem (ms ? "Mid and side" : "Left and right", true, cur == ParamEq::both, [this] { owner.eq.chan[(size_t) band]->set ((float) ParamEq::both); });
            m.addItem (ms ? "Mid only" : "Left only", true, cur == ParamEq::first, [this] { owner.eq.chan[(size_t) band]->set ((float) ParamEq::first); });
            m.addItem (ms ? "Side only" : "Right only", true, cur == ParamEq::second, [this] { owner.eq.chan[(size_t) band]->set ((float) ParamEq::second); });
            m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&sideChip));
        };
        for (auto* kn : { &gain, &freq, &q }) kn->alwaysShowValue = true;
        enabled.setTooltip ("Switch this band on or off (off keeps its settings)");
        removeChip.showArrow = false;
        removeChip.centred = true;
        removeChip.setTooltip ("Remove this band");
        removeChip.onClick = [this]
        {
            juce::Component::SafePointer<EqEditor> o (&owner);
            const int b = band;
            juce::MessageManager::callAsync ([o, b] { if (o != nullptr) o->graph.removeBand (b); });
        };
        addMouseListener (this, true); // any click in the column selects the band
        ParamPoller::attach (this);
        pollParams();
    }

    ~BandColumn() override { ParamPoller::detach (this); }

    bool inUse() const { return owner.eq.bandOn[(size_t) band]->isOn(); }

    void mouseDown (const juce::MouseEvent& e) override
    {
        if (inUse()) { owner.selectBand (band); return; }
        if (e.eventComponent == this)
        {
            if (const int k = owner.graph.addBand (ParamEq::defaultFreq (band), 0.0f); k >= 0) owner.selectBand (k);
        }
    }

    void pollParams() override
    {
        const auto k = (size_t) band;
        const auto v = owner.eq.type[k]->getVersion() + owner.eq.gain[k]->getVersion() + owner.eq.freq[k]->getVersion()
                     + owner.eq.q[k]->getVersion() + owner.eq.bandOn[k]->getVersion() + owner.eq.enabled[k]->getVersion()
                     + owner.eq.chan[k]->getVersion() + owner.eq.mode->getVersion();
        if (v == seen) return;
        seen = v;
        const bool use = inUse();
        const int md = owner.eq.modeIndex();
        sideChip.setVisible (use && md != ParamEq::stereo);
        {
            const bool ms = md == ParamEq::midSide;
            const int side = owner.eq.bandSide (band);
            sideChip.text = side == ParamEq::both ? (ms ? "M+S" : "L+R") : side == ParamEq::first ? (ms ? "M" : "L") : (ms ? "S" : "R");
            sideChip.active = side != ParamEq::both;
            sideChip.repaint();
        }
        if (sideChip.isVisible() != shownSide) { shownSide = sideChip.isVisible(); resized(); }
        for (juce::Component* c : std::initializer_list<juce::Component*> { &typeBar, &removeChip, &gain, &freq, &q, &enabled })
            c->setVisible (use);
        if ((use ? 1 : 0) != shownUse)
        {
            const bool first = shownUse < 0;
            shownUse = use ? 1 : 0;
            if (! first) owner.layoutBands();   // added / removed: only the bands in use have a column
        }
        const float dim = owner.eq.enabled[k]->isOn() ? 1.0f : 0.45f;
        for (juce::Component* c : std::initializer_list<juce::Component*> { &typeBar, &freq, &q }) c->setAlpha (dim);
        gain.setAlpha (dim * (ParamEq::typeUsesGain (juce::roundToInt (owner.eq.type[k]->get())) ? 1.0f : 0.35f));
        setMouseCursor (use ? juce::MouseCursor::NormalCursor : juce::MouseCursor::PointingHandCursor);
        repaint();
    }

    void paint (juce::Graphics& g) override
    {
        const bool use = inUse();
        const bool sel = use && owner.graph.getSelectedBand() == band;
        auto r = getLocalBounds().toFloat().reduced (3.0f);
        g.setColour (use ? theme::panel2 : theme::panel2.withAlpha (0.45f));
        g.fillRoundedRectangle (r, 8.0f);
        g.setColour (sel ? colour.withAlpha (0.85f) : use ? colour.withAlpha (0.25f) : theme::outline.withAlpha (0.4f));
        g.drawRoundedRectangle (r, 8.0f, sel ? 1.5f : 1.0f);

        auto head = getLocalBounds().reduced (12, 8).removeFromTop (22);
        g.setColour (use ? colour : theme::textFaint);
        g.fillEllipse (head.removeFromLeft (10).withSizeKeepingCentre (10, 10).toFloat());
        head.removeFromLeft (8);
        g.setFont (theme::font (12.5f, true));
        g.drawText ("BAND " + juce::String (band + 1), head, juce::Justification::centredLeft);

        if (! use)
        {
            g.setColour (theme::textFaint);
            g.setFont (theme::font (12.0f));
            g.drawText ("+  Add band", getLocalBounds(), juce::Justification::centred);
            return;
        }
        g.setColour (theme::textDim);
        g.setFont (theme::font (11.5f));
        if (! sideChip.isVisible())
            g.drawText (owner.eq.type[(size_t) band]->toText(), head.withTrimmedLeft (58).withTrimmedRight (110), juce::Justification::centredLeft);
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced (12, 8);
        auto head = r.removeFromTop (22);
        removeChip.setBounds (head.removeFromRight (30));
        head.removeFromRight (4);
        enabled.setBounds (head.removeFromRight (42));
        if (sideChip.isVisible())   // right after the band's name
        {
            const int nameW = juce::GlyphArrangement::getStringWidthInt (theme::font (12.5f, true), "BAND " + juce::String (band + 1));
            sideChip.setBounds (head.getX() + 18 + nameW + 8, head.getY(), 38, head.getHeight());
        }
        r.removeFromTop (8);
        typeBar.setBounds (r.removeFromLeft (36));
        r.removeFromLeft (8);
        // Knob size and spacing in the proportions of the small EQ, centred when the column is wider.
        const int w = juce::jmin (r.getWidth() / 3, 68);
        auto knobs = r.withSizeKeepingCentre (w * 3, juce::jmin (r.getHeight(), 96));
        gain.setBounds (knobs.removeFromLeft (w));
        freq.setBounds (knobs.removeFromLeft (w));
        q.setBounds (knobs);
    }

    EqEditor& owner;
    int band;
    juce::Colour colour;
    EqTypeBar typeBar;
    TrashButton removeChip;
    Knob gain, freq, q;
    Toggle enabled;
    Chip sideChip { "L+R", theme::fxEq };
    uint64_t seen = ~0ull;
    int shownUse = -1;
    bool shownSide = false;
};

namespace
{
/** Stereo symbol of a channel mode: two overlapping rings (stereo), a ring with arrows (mid / side), two rings apart
    (left / right). */
void drawModeIcon (juce::Graphics& g, juce::Rectangle<float> r, int mode, juce::Colour c)
{
    g.setColour (c);
    const float d = r.getHeight() * 0.72f, cy = r.getCentreY();
    if (mode == ParamEq::stereo)
    {
        g.drawEllipse (r.getCentreX() - d * 0.85f, cy - d * 0.5f, d, d, 1.3f);
        g.drawEllipse (r.getCentreX() - d * 0.15f, cy - d * 0.5f, d, d, 1.3f);
    }
    else if (mode == ParamEq::leftRight)
    {
        g.drawEllipse (r.getCentreX() - d * 1.08f, cy - d * 0.45f, d * 0.9f, d * 0.9f, 1.3f);
        g.drawEllipse (r.getCentreX() + d * 0.18f, cy - d * 0.45f, d * 0.9f, d * 0.9f, 1.3f);
    }
    else
    {
        g.drawEllipse (r.getCentreX() - d * 0.4f, cy - d * 0.4f, d * 0.8f, d * 0.8f, 1.3f);
        juce::Path a;
        const float x0 = r.getCentreX() - d * 1.05f, x1 = r.getCentreX() + d * 1.05f, h = d * 0.22f;
        a.startNewSubPath (x0 + h, cy - h); a.lineTo (x0, cy); a.lineTo (x0 + h, cy + h);
        a.startNewSubPath (x1 - h, cy - h); a.lineTo (x1, cy); a.lineTo (x1 - h, cy + h);
        g.strokePath (a, juce::PathStrokeType (1.3f));
    }
}

const char* sideLetter (int mode, int side) { return mode == ParamEq::midSide ? (side == 0 ? "M" : "S") : (side == 0 ? "L" : "R"); }

/** The EQ's channel mode (Stereo / Left-Right / Mid-Side): the stereo symbol with the mode's name and a menu. */
class EqModeButton final : public juce::Component, public juce::SettableTooltipClient, private ParamPoller::Client
{
public:
    explicit EqModeButton (ParamEq& e) : eq (e)
    {
        setTooltip ("Channel mode of this EQ. Stereo: every band and the match work on both channels. Left / Right or "
                    "Mid / Side: each band (and the match) can work on one side; switch the side shown with the button next to it");
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
        ParamPoller::attach (this);
    }
    ~EqModeButton() override { ParamPoller::detach (this); }
    void pollParams() override { if (eq.mode->getVersion() != seen) { seen = eq.mode->getVersion(); repaint(); } }
    void mouseEnter (const juce::MouseEvent&) override { hover = true; repaint(); }
    void mouseExit (const juce::MouseEvent&) override  { hover = false; repaint(); }
    void mouseUp (const juce::MouseEvent& e) override
    {
        if (! e.mouseWasClicked()) return;
        juce::PopupMenu m;
        const char* names[] = { "Stereo", "Left / Right", "Mid / Side" };
        const int cur = eq.modeIndex();
        for (int i = 0; i < 3; ++i)
            m.addItem (names[i], true, i == cur, [this, i] { eq.mode->set ((float) i); });
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (this));
    }
    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat().reduced (0.5f);
        g.setColour (hover ? theme::panel2.brighter (0.08f) : theme::panel2);
        g.fillRoundedRectangle (r, 5.0f);
        g.setColour (theme::outline);
        g.drawRoundedRectangle (r, 5.0f, 1.0f);
        auto inner = r.reduced (8.0f, 4.0f);
        drawModeIcon (g, inner.removeFromLeft (24.0f), eq.modeIndex(), theme::text);
        inner.removeFromLeft (6.0f);
        auto arrow = inner.removeFromRight (10.0f);
        juce::Path p;
        p.addTriangle (arrow.getX(), arrow.getCentreY() - 2.0f, arrow.getRight(), arrow.getCentreY() - 2.0f, arrow.getCentreX(), arrow.getCentreY() + 3.0f);
        g.setColour (theme::textDim);
        g.fillPath (p);
        const char* names[] = { "STEREO", "LEFT / RIGHT", "MID / SIDE" };
        g.setColour (theme::text);
        g.setFont (theme::font (11.0f, true));
        g.drawText (names[eq.modeIndex()], inner, juce::Justification::centredLeft);
    }

private:
    ParamEq& eq;
    uint32_t seen = 0;
    bool hover = false;
};

/** Which side is shown and edited in Left / Right or Mid / Side mode: two segments "L | R" or "M | S". */
class EqSideSwitch final : public juce::Component, public juce::SettableTooltipClient
{
public:
    explicit EqSideSwitch (ParamEq& e) : eq (e)
    {
        setTooltip ("The side shown and edited. L+R (M+S): both sides at once, new bands work on both, both curves are shown. "
                    "L or R alone: new bands go to that side, the other side's curve is dashed. "
                    "A capture always records both sides, and the match always works on both");
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
    }
    std::function<void (int)> onChange;
    int side = 2;
    // Segments left to right: first side, both (L+R), second side; 'side' uses 0 / 1 / 2 = first / second / both.
    static int segmentSide (int seg) { return seg == 0 ? 0 : seg == 1 ? 2 : 1; }
    void mouseDown (const juce::MouseEvent& e) override
    {
        const int s = segmentSide (juce::jlimit (0, 2, e.x * 3 / juce::jmax (1, getWidth())));
        if (s != side) { side = s; repaint(); if (onChange) onChange (s); }
    }
    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat().reduced (0.5f);
        g.setColour (theme::panel2);
        g.fillRoundedRectangle (r, 5.0f);
        g.setColour (theme::outline);
        g.drawRoundedRectangle (r, 5.0f, 1.0f);
        const int mode = eq.modeIndex();
        for (int i = 0; i < 3; ++i)
        {
            const int s = segmentSide (i);
            auto seg = r.withWidth (r.getWidth() / 3.0f).translated (i * r.getWidth() / 3.0f, 0.0f).reduced (2.0f);
            if (s == side)
            {
                g.setColour (theme::fxEq.withAlpha (0.85f));
                g.fillRoundedRectangle (seg, 4.0f);
            }
            g.setColour (s == side ? theme::bg : theme::textDim);
            g.setFont (theme::font (11.5f, true));
            const juce::String text = s == 2 ? juce::String (sideLetter (mode, 0)) + "+" + sideLetter (mode, 1) : juce::String (sideLetter (mode, s));
            g.drawText (text, seg, juce::Justification::centred);
        }
    }

private:
    ParamEq& eq;
};
} // namespace

EqEditor::EqEditor (UiContext& c, int sel, int k)
    : ctx (c), selectIndex (sel), instance (k),
      eq (c.engine.fxOf (sel).eqs[(size_t) k]),
      colour (channelColour (sel)),
      onToggle (c, *eq.on, "EQ ON", theme::fxEq), graph (c, eq, colour, true),
      matchState (eqmatch::stateFor (sel, k)),
      tap (c.engine.fxOf (sel).spectrum),
      fft (std::make_unique<juce::dsp::FFT> (kFftOrder))
{
    after.history.assign (kFftSize, 0.0f);
    before.history.assign (kFftSize, 0.0f);
    fftData.assign (kFftSize * 2, 0.0f);
    window.resize (kFftSize);
    for (int i = 0; i < kFftSize; ++i) // Hann
        window[(size_t) i] = 0.5f - 0.5f * std::cos (juce::MathConstants<float>::twoPi * (float) i / (float) (kFftSize - 1));
    tap.eqInstance.store (k);
    tap.ring.skip (tap.ring.available()); // stale audio from an earlier view
    tap.users.fetch_add (1);

    title = channelCode (sel) + "   " + c.engine.channelName (sel);
    if (k > 0) title << "   -   EQ " << (k + 1);
    addAndMakeVisible (onToggle);
    addAndMakeVisible (graph);
    addAndMakeVisible (menu);
    addAndMakeVisible (info);
    menu.showArrow = false;
    menu.centred = true;
    menu.setTooltip ("Import or export this EQ, remove all bands");
    menu.onClick = [this] { showEqMenu (ctx, selectIndex, instance, menu); };
    info.setText ("Using the EQ\nClick: add a band.  Drag a point: frequency / gain.  Mouse wheel: Q.\n"
                  "Double-click a point: remove it.  Right-click: type, switch off, remove.\n"
                  "Click a value under a knob to type it (e.g. 2.5k, -3).  Ctrl+Z / Ctrl+Y: undo / redo.\n\n"
                  "Background: live spectrum after the EQ (dBFS scale on the right). \"Show input\" adds the spectrum "
                  "before the EQ in grey behind it, so you see what the EQ changes.\n\n"
                  "MATCH: capture how this channel sounds and what it should sound like; the difference becomes "
                  "ordinary bands of this EQ that you can keep editing.");
    modeButton = std::make_unique<EqModeButton> (eq);
    auto sw = std::make_unique<EqSideSwitch> (eq);
    sw->onChange = [this] (int s) { setViewSide (s); };
    sideSwitch = std::move (sw);
    deltaToggle = std::make_unique<Toggle> (ctx, *eq.delta, "DELTA", theme::warn);
    deltaToggle->setTooltip ("Delta: hear only what this EQ changes (output minus input), e.g. what the match adds or takes away");
    addAndMakeVisible (*modeButton);
    addChildComponent (*sideSwitch);
    addAndMakeVisible (*deltaToggle);
    addAndMakeVisible (matchChip);
    matchChip.centred = true;
    matchChip.showArrow = false;
    matchChip.setTooltip ("Match: make this channel sound like a reference (another channel, this channel at another time, "
                          "an audio file, standard speech). Works at high resolution; on request it becomes normal bands");
    matchChip.onClick = [this] { setMatchShown (! matchShown); };
    showInput.setTooltip ("Grey spectrum of the signal before this EQ, behind the coloured one (after the EQ)");
    showInput.onClick = [this]
    {
        if (ctx.session != nullptr) { ctx.session->prefs.eqShowInput = showInput.getToggleState(); ctx.session->prefsVersion.fetch_add (1); }
        setShowInput (showInput.getToggleState());
    };
    addAndMakeVisible (showInput);
    showInput.setToggleState (ctx.session != nullptr && ctx.session->prefs.eqShowInput, juce::dontSendNotification);
    setShowInput (showInput.getToggleState());
    for (int k = 0; k < ParamEq::kBands; ++k)
    {
        bands.push_back (std::make_unique<BandColumn> (*this, k));
        addAndMakeVisible (*bands.back());
    }
    graph.onBandSelected = [this] (int) { for (auto& b : bands) b->repaint(); };
    setWantsKeyboardFocus (true);
    for (int k = 0; k < ParamEq::kBands; ++k) // start on the first band in use
        if (eq.bandOn[(size_t) k]->isOn()) { graph.setSelectedBand (k); break; }
    setSize (1240, 820);
    // An EQ that works as a match opens with it (also when a capture or "into bands" is still running).
    setViewSide (matchState.viewSide);
    if (eq.matchMode() || matchState.capture != eqmatch::State::Capture::idle || matchState.converting) setMatchShown (true);
}

void EqEditor::setViewSide (int s)
{
    viewSide = juce::jlimit (0, 2, s);
    if (auto* sw = dynamic_cast<EqSideSwitch*> (sideSwitch.get())) { sw->side = viewSide; sw->repaint(); }
    graph.setViewSide (viewSide);
    matchState.viewSide = viewSide;
    if (matchPanel != nullptr) matchPanel->repaint();
    for (auto& b : bands) b->repaint();
}

void EqEditor::setMatchShown (bool on)
{
    if (on == matchShown) return;
    matchShown = on;
    matchChip.active = on;
    if (on)
    {
        matchPanel = std::make_unique<eqmatch::Panel> (ctx, matchState, eq);
        matchPanel->onConverted = [this] { juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<EqEditor> (this)]
                                                                            { if (safe != nullptr) safe->setMatchShown (false); }); };
        addAndMakeVisible (*matchPanel);
        graph.setMatch (&matchState);
    }
    else
    {
        graph.setMatch (nullptr);
        matchPanel.reset();   // stops a capture that is running
        holdPre (false);
    }
    matchChip.repaint();
    resized();
}

void EqEditor::holdPre (bool hold)
{
    if (hold == preHeld) return;
    preHeld = hold;
    if (hold)
    {
        tap.preRing.skip (tap.preRing.available());
        tap.preUsers.fetch_add (1);
    }
    else tap.preUsers.fetch_sub (1);
}

bool EqEditor::drainPre()
{
    auto* const* ch = readBuf.getArrayOfWritePointers();
    for (;;)
    {
        const int got = tap.preRing.read (ch, 2, readBuf.getNumSamples());
        if (got <= 0) break;
        matchState.feedPre (ch[0], ch[1], got);
    }
    return true;
}

EqEditor::~EqEditor()
{
    matchPanel.reset();
    holdPre (false);
    graph.setMatch (nullptr);
    setShowInput (false);
    tap.users.fetch_sub (1);
}

void EqEditor::setShowInput (bool on)
{
    if (on == inputShown) return;
    inputShown = on;
    if (on)
    {
        tap.preRing.skip (tap.preRing.available());   // stale audio from an earlier view
        std::fill (before.history.begin(), before.history.end(), 0.0f);
        before.smoothed.clear();
        tap.preUsers.fetch_add (1);
    }
    else
    {
        tap.preUsers.fetch_sub (1);
        graph.setInputSpectrum ({});
    }
}

void EqEditor::analyse (double t)
{
    if (t - lastFrame < 1.0 / 66.0) return; // high-refresh displays: stay at ~60 Hz
    const float dt = lastFrame > 0.0 ? (float) juce::jlimit (0.0, 0.2, t - lastFrame) : 1.0f / 60.0f;
    lastFrame = t;
    if (const auto mc = eq.matchActive() ? theme::fxMatch : theme::text; matchChip.colour != mc) { matchChip.colour = mc; matchChip.repaint(); }
    if (eq.mode->getVersion() != shownMode)   // channel mode changed: the side switch appears / goes, its letters change
    {
        shownMode = eq.mode->getVersion();
        const bool split = eq.modeIndex() != ParamEq::stereo;
        if (! split) setViewSide (2);   // back to stereo: the next split mode starts with both sides (L+R)
        sideSwitch->setVisible (split);
        sideSwitch->repaint();
        for (auto& b : bands) b->repaint();
        resized();
    }
    holdPre (matchPanel != nullptr && matchPanel->wantsPre());   // a capture of this channel reads the signal before the EQ
    if (inputShown) { if (runAnalyzer (before, tap.preRing, dt)) graph.setInputSpectrum (before.columns); }
    else if (preHeld) drainPre();
    if (runAnalyzer (after, tap.ring, dt)) graph.setSpectrum (after.columns);
}

bool EqEditor::runAnalyzer (Analyzer& a, SpscAudioRing& ring, float dt)
{
    auto& history = a.history;
    auto& historyPos = a.historyPos;
    // 1. Collect the new audio (mono sum) into a sliding history of kFftSize samples.
    for (;;)
    {
        auto* const* ch = readBuf.getArrayOfWritePointers();
        const int got = ring.read (ch, 2, readBuf.getNumSamples());
        if (got <= 0) break;
        if (preHeld && &ring == &tap.preRing) matchState.feedPre (ch[0], ch[1], got);
        for (int i = 0; i < got; ++i)
        {
            history[(size_t) historyPos] = 0.5f * (ch[0][i] + ch[1][i]);
            historyPos = (historyPos + 1) & (kFftSize - 1);
        }
    }

    // 2. Windowed FFT of the latest kFftSize samples.
    for (int i = 0; i < kFftSize; ++i)
        fftData[(size_t) i] = history[(size_t) ((historyPos + i) & (kFftSize - 1))] * window[(size_t) i];
    std::fill (fftData.begin() + kFftSize, fftData.end(), 0.0f);
    fft->performFrequencyOnlyForwardTransform (fftData.data(), true);

    // 3. One dB value per graph column (log frequency), +3 dB/oct tilt like most analyzers.
    const auto plot = graph.getPlotArea();
    const int numCols = (int) (plot.getWidth() / (float) EqGraph::kSpectrumStep) + 1;
    if (numCols < 8) return false;
    auto& smoothed = a.smoothed;
    auto& raw = a.raw;
    auto& columns = a.columns;
    if ((int) smoothed.size() != numCols) smoothed.assign ((size_t) numCols, -120.0f);
    raw.resize ((size_t) numCols);
    columns.resize ((size_t) numCols);

    const double sr = juce::jmax (8000.0, ctx.engine.getSampleRate());
    const float binHz = (float) sr / (float) kFftSize;
    const float scale = 4.0f / (float) kFftSize; // amplitude of a full-scale sine -> 1.0 (Hann gain 0.5)
    auto bin = [this] (float k)
    {
        const int k0 = juce::jlimit (1, kFftSize / 2 - 2, (int) k);
        const float frac = juce::jlimit (0.0f, 1.0f, k - (float) k0);
        return fftData[(size_t) k0] + frac * (fftData[(size_t) k0 + 1] - fftData[(size_t) k0]);
    };

    for (int c = 0; c < numCols; ++c)
    {
        const float f0 = graph.xToFreq (plot.getX() + (float) (c * EqGraph::kSpectrumStep));
        const float f1 = graph.xToFreq (plot.getX() + (float) ((c + 1) * EqGraph::kSpectrumStep));
        const float k0 = f0 / binHz, k1 = f1 / binHz;
        float mag = 0.0f;
        if (k1 - k0 < 1.0f)
            mag = bin (0.5f * (k0 + k1));
        else
            for (int k = (int) k0; k <= (int) k1 && k < kFftSize / 2; ++k)
                mag = juce::jmax (mag, fftData[(size_t) k]);
        const float fc = std::sqrt (f0 * f1);
        raw[(size_t) c] = 20.0f * std::log10 (mag * scale + 1.0e-9f) + 3.0f * std::log2 (fc / 1000.0f);
    }

    // 4. Smooth across frequency (~1/12 octave, triangular) and over time (fast rise, slow fall).
    const int radius = 3;
    const float up = 1.0f - std::exp (-dt / 0.02f), down = 1.0f - std::exp (-dt / 0.28f);
    for (int c = 0; c < numCols; ++c)
    {
        float sum = 0.0f, wsum = 0.0f;
        for (int d = -radius; d <= radius; ++d)
        {
            const int i = juce::jlimit (0, numCols - 1, c + d);
            const float w = (float) (radius + 1 - std::abs (d));
            sum += raw[(size_t) i] * w;
            wsum += w;
        }
        const float target = sum / wsum;
        auto& sm = smoothed[(size_t) c];
        sm += (target - sm) * (target > sm ? up : down);
        columns[(size_t) c] = sm;
    }
    return true;
}

void EqEditor::selectBand (int b)
{
    graph.setSelectedBand (b);
}

void EqEditor::paint (juce::Graphics& g)
{
    g.fillAll (theme::bg);
    auto head = getLocalBounds().reduced (18, 0).removeFromTop (44);
    g.setColour (colour);
    g.setFont (theme::font (15.0f, true));
    g.drawText (title, head, juce::Justification::centredLeft);
}

void EqEditor::resized()
{
    auto r = getLocalBounds().reduced (14, 0);
    auto head = r.removeFromTop (44);
    onToggle.setBounds (head.removeFromRight (96).withSizeKeepingCentre (96, 26));
    head.removeFromRight (8);
    menu.setBounds (head.removeFromRight (90).withSizeKeepingCentre (90, 26));
    head.removeFromRight (10);
    info.setBounds (head.removeFromRight (InfoButton::kSize).withSizeKeepingCentre (InfoButton::kSize, InfoButton::kSize));
    head.removeFromRight (14);
    showInput.setBounds (head.removeFromRight (110).withSizeKeepingCentre (110, 24));
    head.removeFromRight (8);
    matchChip.setBounds (head.removeFromRight (78).withSizeKeepingCentre (78, 26));
    head.removeFromRight (8);
    deltaToggle->setBounds (head.removeFromRight (70).withSizeKeepingCentre (70, 26));
    head.removeFromRight (14);
    sideSwitch->setVisible (eq.modeIndex() != ParamEq::stereo);
    if (sideSwitch->isVisible())
    {
        sideSwitch->setBounds (head.removeFromRight (104).withSizeKeepingCentre (104, 26));
        head.removeFromRight (6);
    }
    modeButton->setBounds (head.removeFromRight (138).withSizeKeepingCentre (138, 26));
    layoutBands();
}

void EqEditor::layoutBands()
{
    if (matchPanel != nullptr)   // match mode: the panel instead of the bands, the curve takes the rest
    {
        auto r = getLocalBounds().reduced (14, 0).withTrimmedTop (44).withTrimmedBottom (12);
        for (auto& b : bands) { animator.forget (*b); b->setVisible (false); }
        matchPanel->setBounds (r.removeFromBottom (eqmatch::Panel::kHeight));
        r.removeFromBottom (10);
        animator.moveTo (graph, r);
        return;
    }
    // Only the bands in use get a column (16 would not fit), plus one "+ Add band" column while a band is free.
    // As many side by side as fit (at most 8), further rows below; the curve takes the rest. They glide there.
    auto r = getLocalBounds().reduced (14, 0).withTrimmedTop (44);
    std::vector<BandColumn*> shown;
    bool addShown = false;
    for (auto& b : bands)
    {
        const bool use = b->inUse();
        const bool show = use || ! addShown;
        if (! use && show) addShown = true;
        if (show) shown.push_back (b.get());
        else { animator.forget (*b); b->setVisible (false); }
    }
    const int n = juce::jmax (1, (int) shown.size());
    const int fullRow = juce::jlimit (1, 8, r.getWidth() / 190);
    const int perRow = juce::jmin (fullRow, n);
    const int rows = (n + perRow - 1) / perRow;
    const int rowH = juce::jlimit (140, 230, r.getHeight() / (rows + 2));
    auto bottom = r.removeFromBottom (rowH * rows + 10).withTrimmedBottom (10);
    r.removeFromBottom (8);
    animator.moveTo (graph, r);
    // Columns keep the width they would have in a full row, so they do not change size as bands come and go.
    const int w = bottom.getWidth() / fullRow;
    for (int k = 0; k < (int) shown.size(); ++k)
    {
        auto* c = shown[(size_t) k];
        const int inRow = juce::jmin (perRow, n - (k / perRow) * perRow);
        const int x0 = bottom.getX() + (bottom.getWidth() - inRow * w) / 2;   // a row centred
        const juce::Rectangle<int> target (x0 + (k % perRow) * w, bottom.getY() + (k / perRow) * rowH, w, rowH);
        if (! c->isVisible() || c->getBounds().isEmpty()) { animator.place (*c, target); c->setVisible (true); }
        else animator.moveTo (*c, target);
    }
}

//==============================================================================
//==============================================================================
juce::Image renderFxBlock (UiContext& ctx, const juce::var& d, float pixelScale, int& logicalWidth)
{
    // The block as it would look in the chain of the selected channel (a built-in effect: a free instance of it,
    // so its defaults), at the height of the inspector's chain.
    const int h = juce::jmax (120, gRackHeight);
    const auto kind = d.getProperty ("hydraFx", {}).toString();
    const auto fxIdStr = d.getProperty ("fx", {}).toString();
    int ch = ctx.selected;
    if (ch < 0 || ch >= kRecorderSelect) ch = 0;
    const auto colour = channelColour (ch);
    auto snapshot = [&] (juce::Component& c, int w)
    {
        logicalWidth = w;
        c.setBounds (0, 0, w, h);
        auto img = c.createComponentSnapshot (c.getLocalBounds(), true, pixelScale).convertedToFormat (juce::Image::ARGB);
        img.multiplyAllAlphas (0.92f);
        return img;
    };
    if ((kind == "builtin" || kind == "preset") && fxIdStr.isNotEmpty())
    {
        const auto f = fxFromId (fxIdStr);
        const auto& chain = ctx.engine.chainFor (ch);
        int k = 0;
        for (int i = 0; i < Engine::maxInstances (f); ++i) if (! chain.hasBuiltin (f, i)) { k = i; break; }
        const auto title = kind == "preset" ? d.getProperty ("name", {}).toString() : fxName (f);
        if (auto made = makeBuiltinUnit (ctx, ch, f, k, colour, title))
        {
            made->section->enableChainControls ([] {});
            const int w = juce::jmax (made->width, made->section->minimumWidth());
            return snapshot (*made->comp, w);
        }
        return {};
    }
    // A plugin or a chain: a card like the plugin cards.
    struct Card final : juce::Component
    {
        juce::String tag, name, sub;
        juce::Colour accent;
        void paint (juce::Graphics& g) override
        {
            auto r = getLocalBounds().toFloat().reduced (3.0f);
            if (theme::deep()) theme::drawCard (g, r, theme::panel2, accent.withAlpha (0.6f), accent);
            else { g.setColour (theme::panel2); g.fillRoundedRectangle (r, 8.0f); g.setColour (accent.withAlpha (0.6f)); g.drawRoundedRectangle (r, 8.0f, 1.0f); }
            drawGrip (g, { r.getX() + 9.0f, r.getY() + 9.0f, 8.0f, 14.0f });
            auto t = r.reduced (10.0f, 7.0f).withTrimmedLeft (14.0f);
            g.setColour (theme::textFaint);
            g.setFont (theme::font (11.0f, true));
            g.drawText (tag, t.removeFromTop (16.0f), juce::Justification::centredLeft);
            t.removeFromTop (4.0f);
            g.setColour (theme::text);
            g.setFont (theme::font (13.0f, true));
            g.drawFittedText (name, t.removeFromTop (18.0f).toNearestInt(), juce::Justification::centredLeft, 1);
            g.setColour (theme::textDim);
            g.setFont (theme::font (11.0f));
            g.drawFittedText (sub, t.removeFromTop (15.0f).toNearestInt(), juce::Justification::centredLeft, 1);
        }
    } card;
    if (kind == "plugin")   // like the block it becomes (PluginCard)
    {
        juce::PluginDescription pd;
        if (auto x = juce::XmlDocument::parse (d.getProperty ("plugin", {}).toString())) pd.loadFromXml (*x);
        struct Block final : juce::Component
        {
            Block (const juce::String& name, juce::Colour c) : section (name, c), accent (c) { addAndMakeVisible (section); }
            void resized() override { section.setBounds (getLocalBounds()); }
            void paintOverChildren (juce::Graphics& g) override
            {
                const auto r = section.getBounds().getIntersection (section.content().withTrimmedTop (2)).toFloat();
                drawPluginPlate (g, r, accent, vendor, facts, false);
                auto sw = section.headerSlot().toFloat().reduced (1.0f);
                const float h = juce::jmin (18.0f, sw.getHeight());
                auto line = sw.withSizeKeepingCentre (sw.getWidth(), h);
                if (theme::deep()) theme::drawSwitch (g, line.withLeft (line.getRight() - h * 1.8f), 1.0f, accent, false, true);
            }
            Section section;
            juce::Colour accent;
            juce::String vendor, facts;
        } block (d.getProperty ("name", {}).toString(), colour);
        block.section.tag = pd.isInstrument || pd.numInputChannels == 0 ? "INSTRUMENT" : "VST3";
        block.section.enableGear ([] {});
        block.section.enableChainControls ([] {});
        block.vendor = pd.manufacturerName.isNotEmpty() ? pd.manufacturerName : juce::String ("Unknown maker");
        block.facts = pluginFacts (pd.numInputChannels, pd.numOutputChannels, false, 0.0);
        return snapshot (block, juce::jlimit (200, 260, block.section.minimumWidth()));
    }
    card.accent = colour;
    card.name = d.getProperty ("name", {}).toString();
    if (kind == "plugin") { card.tag = "VST3"; }
    else if ((bool) d.getProperty ("chain", false)) { card.tag = "EFFECT CHAIN"; card.sub = "preset"; card.accent = theme::fx; }
    else { card.tag = "VST3 PRESET"; }
    return snapshot (card, 190);
}

Inspector::Inspector (UiContext& c) : ctx (c) {}
Inspector::~Inspector() = default;

void Inspector::showChannel (int sel)
{
    if (sel == current && content != nullptr) return;
    current = sel;
    auto scan = [this] { if (onScanRequested) onScanRequested(); };
    bypass.reset();
    post.reset();
    idleShown = channelIdle();
    if (sel == kRecorderSelect) content = std::make_unique<RecorderDetail> (ctx);
    else
    {
        content = std::make_unique<FxRack> (ctx, sel, scan);
        auto& p = *ctx.engine.fxOf (sel).fxBypass;
        bypass = std::make_unique<Toggle> (ctx, p, "BYPASS", theme::mute);
        bypass->setTooltip ("Bypass the whole effect chain of this channel (the blocks are dimmed meanwhile)");
        addAndMakeVisible (*bypass);
        auto& pp = *ctx.engine.fxOf (sel).fxPost;
        post = std::make_unique<Toggle> (ctx, pp, "PRE", channelColour (sel));
        post->onText = "POST";
        post->setTooltip ("Sets whether the effect chain runs before the fader (PRE, default) or after it (POST). Click to switch.");
        addAndMakeVisible (*post);
    }
    addAndMakeVisible (*content);
    resized();
    repaint();
}

juce::String Inspector::shownName() const
{
    if (current < 0 || current >= kRecorderSelect) return {};
    return ctx.engine.channelName (current);
}

void Inspector::layoutHeader()
{
    if (bypass == nullptr) return;
    // Right after the channel's name (it can be renamed, so this follows it).
    auto title = getLocalBounds().reduced (14, 8).removeFromTop (20);
    const int nameW = juce::jmin (300, juce::GlyphArrangement::getStringWidthInt (theme::font (13.0f, true), shownName()));
    bypass->setBounds (title.getX() + codeWidth() + nameW + 14, title.getY(), 74, title.getHeight());
    if (post != nullptr) post->setBounds (bypass->getRight() + 6, title.getY(), 54, title.getHeight());
}

int Inspector::codeWidth() const
{
    // The channel's code ("IN 3", "A2"), then the name right after it.
    return juce::GlyphArrangement::getStringWidthInt (theme::font (13.0f, true), channelCode (current)) + 8;
}

void Inspector::paint (juce::Graphics& g)
{
    g.setColour (theme::panel);
    g.fillRoundedRectangle (getLocalBounds().toFloat().reduced (2.0f), 10.0f);
    auto title = getLocalBounds().reduced (14, 8).removeFromTop (20);
    if (current == kRecorderSelect)
    {
        g.setColour (theme::mute);
        g.setFont (theme::font (13.0f, true));
        g.drawText ("REC", title.removeFromLeft (50), juce::Justification::centredLeft);
        g.setColour (theme::text);
        g.drawText ("Recorder", title.removeFromLeft (300), juce::Justification::centredLeft);
        return;
    }
    const bool isBus = current >= kMaxInputs;
    const int idx = isBus ? current - kMaxInputs : current;
    const auto colour = isBus ? theme::busColour (idx) : theme::accentIn;
    const auto name = isBus ? ctx.engine.buses[(size_t) idx].name : ctx.engine.inputs[(size_t) idx].name;
    g.setColour (colour);
    g.setFont (theme::font (13.0f, true));
    g.drawText (channelCode (current), title.removeFromLeft (codeWidth()), juce::Justification::centredLeft);
    g.setColour (theme::text);
    g.drawText (name, title.removeFromLeft (300), juce::Justification::centredLeft);
    if (idleShown && bypass != nullptr)   // the engine skips this chain while the channel cannot be heard
    {
        g.setColour (theme::textFaint);
        g.setFont (theme::font (11.0f));
        g.drawText (idleShown == 2 ? (isBus ? "effects paused: output device not connected" : "effects paused: device not connected")
                                   : (isBus ? "effects paused: output not heard" : "effects paused: channel not heard"),
                    getLocalBounds().withLeft ((post != nullptr ? post->getRight() : bypass->getRight()) + 10).withY (bypass->getY()).withHeight (bypass->getHeight()),
                    juce::Justification::centredLeft, true);
    }
}

int Inspector::channelIdle() const
{
    if (current < 0 || current >= kRecorderSelect) return 0;
    const auto& fx = ctx.engine.fxOf (current);
    if (! fx.fxIdle.load (std::memory_order_relaxed)) return 0;
    return fx.fxOffline.load (std::memory_order_relaxed) ? 2 : 1;
}

void Inspector::resized()
{
    layoutHeader();
    if (content != nullptr)
        content->setBounds (getLocalBounds().reduced (8, 6).withTrimmedTop (24));
}

void Inspector::updateMeters()
{
    layoutHeader();
    if (const int idle = channelIdle(); idle != idleShown)
    {
        idleShown = idle;
        repaint (getLocalBounds().removeFromTop (32));
    }
    if (auto* d = dynamic_cast<FxRack*> (content.get()))
        d->updateMeters();
    else if (auto* rd = dynamic_cast<RecorderDetail*> (content.get()))
        rd->updateMeters();
}
} // namespace hydra
