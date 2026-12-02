#include "FxUnits.h"
#include <set>

// The effect chain of a channel in the inspector (FxRack), plugin blocks, the builder of the built-in blocks and
// the block picture the effect browser drags.

namespace hydra::fxui
{
namespace
{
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

//==============================================================================
/** Height of the blocks in the inspector's chain the last time it was laid out (the effect browser renders the
    block it drags at this height). */
int gRackHeight = 186;

} // namespace

std::unique_ptr<BuiltUnit> makeBuiltinUnit (UiContext& ctx, int channel, Fx f, int k, juce::Colour colour, const juce::String& title)
{
    auto made = std::make_unique<BuiltUnit>();
    auto& u = *made;
    Section* sec = nullptr;
    switch (f)
    {
        case Fx::eq: sec = buildEqUnit (u, ctx, channel, k, colour, title); break;
        case Fx::gate: sec = buildGateUnit (u, ctx, channel, k, colour, title); break;
        case Fx::denoiser: sec = buildDenoiserUnit (u, ctx, channel, k, colour, title); break;
        case Fx::comp: sec = buildCompUnit (u, ctx, channel, k, colour, title); break;
        case Fx::limiter: sec = buildLimiterUnit (u, ctx, channel, k, colour, title); break;
        case Fx::utility: sec = buildUtilityUnit (u, ctx, channel, k, colour, title); break;
        case Fx::transpose: sec = buildTransposeUnit (u, ctx, channel, k, colour, title); break;
        case Fx::stems: sec = buildStemsUnit (u, ctx, channel, k, colour, title); break;
        case Fx::correction: sec = buildCorrectionUnit (u, ctx, channel, k, colour, title); break;
        case Fx::headphone: sec = buildHeadphoneUnit (u, ctx, channel, k, colour, title); break;
        case Fx::voice: sec = buildVoiceUnit (u, ctx, channel, k, colour, title); break;
        case Fx::saturation: sec = buildSaturationUnit (u, ctx, channel, k, colour, title); break;
        case Fx::reverb: sec = buildReverbUnit (u, ctx, channel, k, colour, title); break;
        case Fx::deesser: sec = buildDeEsserUnit (u, ctx, channel, k, colour, title); break;
        case Fx::sidechain: sec = buildSidechainUnit (u, ctx, channel, k, colour, title); break;
        default: break;
    }
    if (u.comp == nullptr) return nullptr;
    u.section = sec;
    return made;
}

namespace
{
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
    PluginCard (UiContext& c, PluginChain& chain, PluginSlot& s, juce::Colour a);
    void refresh();
    void resized() override;
    void openEditor();
    /** Width the block wants: room for its title, between the narrowest and the widest plugin block. */
    int preferredWidth() const { return juce::jlimit (200, 260, section.minimumWidth()); }

    Section section;

private:
    /** ON / OFF of the plugin when the chain has no free switch parameter left (all kPluginSwitches used): its bypass
        flag, drawn like a block's ON toggle, not MIDI-learnable. Otherwise onToggle (a parameter, see below). */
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
    /** The plugin's on switch as a parameter ("in1.vst1.on", PluginChain::switchFor): MIDI learn, hotkeys, learn
        mode like every ON toggle (2.12., wish of a user with a nanoKONTROL2). Engine::syncPluginSwitches applies it. */
    std::unique_ptr<Toggle> onToggle;
    Plate plate { *this };
};

/** Colour of a rack's header, macros and "+": neutral grey like the frame (not the channel's colour). */
inline juce::Colour rackColour() { return theme::textDim; }

/** Small square button with a symbol drawn by a function (rack header: fold, menu). */
struct SymbolButton final : juce::Component, juce::SettableTooltipClient
{
    std::function<void (juce::Graphics&, juce::Rectangle<float>, juce::Colour)> draw;
    std::function<void()> onClick;
    bool hover = false;
    SymbolButton() { setMouseCursor (juce::MouseCursor::PointingHandCursor); }
    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat().reduced (1.0f);
        if (hover) { g.setColour (theme::raised); g.fillRoundedRectangle (r, 4.0f); }
        if (draw) draw (g, r, hover ? theme::text : theme::textDim);
    }
    void mouseUp (const juce::MouseEvent& e) override { if (e.mouseWasClicked() && ! e.mods.isPopupMenu() && onClick) onClick(); }
    void mouseEnter (const juce::MouseEvent&) override { hover = true; repaint(); }
    void mouseExit (const juce::MouseEvent&) override  { hover = false; repaint(); }
};

/** Head of an effect rack in the chain (30.11.): grip + name (drag the rack, double-click: rename), ON for all its
    blocks, fold, menu, and its macro knobs (4 x 2). The frame around the rack's blocks is drawn by the chain's row. */
class RackHead final : public juce::Component
{
public:
    RackHead (UiContext& c, int ch, PluginChain& pc, int r, juce::Colour col)
        : ctx (c), channel (ch), chain (pc), rack (r), colour (col),
          on (c, *pc.rackOn[(size_t) r], "ON", col)
    {
        const auto& info = chain.racks[(size_t) rack];
        addAndMakeVisible (grip);
        grip.setTooltip ("Drag to move the whole rack. Double-click the name to rename it. Right-click: rack menu");
        addAndMakeVisible (on);
        on.setTooltip ("Switch every effect of this rack on / off");
        fold.draw = [this] (juce::Graphics& g, juce::Rectangle<float> rr, juce::Colour cc)
        {
            const bool folded = chain.racks[(size_t) rack].folded;
            const auto m = rr.getCentre();
            juce::Path p;
            if (folded) { p.startNewSubPath (m.x - 2.5f, m.y - 4.5f); p.lineTo (m.x + 2.5f, m.y); p.lineTo (m.x - 2.5f, m.y + 4.5f); }
            else        { p.startNewSubPath (m.x + 2.5f, m.y - 4.5f); p.lineTo (m.x - 2.5f, m.y); p.lineTo (m.x + 2.5f, m.y + 4.5f); }
            g.setColour (cc);
            g.strokePath (p, juce::PathStrokeType (1.6f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        };
        fold.setTooltip (info.folded ? "Show the rack's effects" : "Fold the rack: only its header and macros stay");
        addAndMakeVisible (fold);
        menu.draw = [] (juce::Graphics& g, juce::Rectangle<float> rr, juce::Colour cc)
        {
            g.setColour (cc);
            for (int k = -1; k <= 1; ++k) g.fillEllipse (juce::Rectangle<float> (3.0f, 3.0f).withCentre (rr.getCentre().translated (4.5f * (float) k, 0.0f)));
        };
        menu.setTooltip ("Rack menu: rename, macros, save as preset, ungroup ...");
        addAndMakeVisible (menu);
        if (info.showMacros)
            for (int m = 0; m < kMacros; ++m)
            {
                auto k = std::make_unique<Knob> (c, *pc.rackMacro[(size_t) r][(size_t) m], macroName (m), col);
                k->tooltipText = [this, m] { return macroTip (m); };
                k->extraMenu = [this, m] (juce::PopupMenu& pm) { if (macroMenu) macroMenu (m, pm); };
                addAndMakeVisible (*k);
                knobs.push_back (std::move (k));
            }
        refreshKnobs();
    }

    static int widthFor (const RackInfo& info) { return info.showMacros ? 178 : 170; }

    juce::String macroName (int m) const
    {
        const auto& n = chain.racks[(size_t) rack].macroNames[(size_t) m];
        return n.isNotEmpty() ? n : "Macro " + juce::String (m + 1);
    }

    /** Macros without links are drawn faint. */
    void refreshKnobs()
    {
        for (int m = 0; m < (int) knobs.size(); ++m)
            knobs[(size_t) m]->setAlpha (numLinks (m) > 0 ? 1.0f : 0.45f);
    }

    int numLinks (int m) const
    {
        int n = 0;
        for (int i = 0; i < chain.size(); ++i)
            if (auto* s = chain.getSlot (i); s->rack == rack)
                for (auto& l : s->links) n += l.macro == m ? 1 : 0;
        return n;
    }

    juce::String macroTip (int m) const
    {
        juce::StringArray lines;
        lines.add (macroName (m) + " of " + chain.racks[(size_t) rack].name);
        for (int i = 0; i < chain.size(); ++i)
            if (auto* s = chain.getSlot (i); s->rack == rack)
                for (auto& l : s->links)
                    if (l.macro == m) lines.add ("turns " + ctx.engine.linkName (channel, i, l));
        if (lines.size() == 1) lines.add ("Turns nothing yet: right-click a knob of an effect in this rack > Map to macro");
        return lines.joinIntoString ("\n");
    }

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds().toFloat().reduced (3.0f);
        auto title = r.reduced (8.0f, 6.0f).removeFromTop (16.0f);
        drawGrip (g, title.removeFromLeft (12.0f).withSizeKeepingCentre (8.0f, 13.0f).translated (0.0f, 1.0f));
        title.removeFromLeft (4.0f);
        title.setRight ((float) fold.getX() - 2.0f);
        g.setColour (theme::text);
        g.setFont (theme::font (12.0f, true));
        g.drawFittedText (chain.racks[(size_t) rack].name.toUpperCase(), title.toNearestInt(), juce::Justification::centredLeft, 1, 0.8f);
        auto sub = r.reduced (8.0f, 0.0f).withTrimmedTop (26.0f).removeFromTop (14.0f);
        g.setColour (theme::textFaint);
        g.setFont (theme::font (9.5f, true));
        const auto range = chain.rackRange (rack);
        const int n = range.getStart() < 0 ? 0 : range.getLength() + 1;
        g.drawText (juce::String ("RACK  ") + juce::String (juce::CharPointer_UTF8 ("\xc2\xb7")) + "  " + juce::String (n) + (n == 1 ? " EFFECT" : " EFFECTS"),
                    sub, juce::Justification::centredLeft);
        if (! knobs.empty()) return;
        // Without macros: the rack's effects by name (a folded rack shows what is in it).
        auto list = r.reduced (8.0f, 0.0f).withTrimmedTop (46.0f);
        g.setFont (theme::font (11.0f));
        for (int i = range.getStart(); i >= 0 && i <= range.getEnd() && list.getHeight() >= 16.0f; ++i)
        {
            auto* s = chain.getSlot (i);
            const auto name = s->isPlugin() ? s->instance->getName()
                                            : fxName (s->builtin) + (s->fxInstance > 0 ? " " + juce::String (s->fxInstance + 1) : juce::String());
            g.setColour (chain.rackOff (*s) ? theme::textFaint : theme::textDim);
            g.drawFittedText (name, list.removeFromTop (16.0f).toNearestInt(), juce::Justification::centredLeft, 1, 0.8f);
        }
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced (8, 6);
        auto top = r.removeFromTop (20);
        menu.setBounds (top.removeFromRight (20));
        top.removeFromRight (2);
        if (theme::deep()) on.setBounds (top.removeFromRight (40));
        else on.setBounds (top.removeFromRight (34).reduced (0, 1));
        top.removeFromRight (2);
        fold.setBounds (top.removeFromRight (18));
        grip.setBounds (getLocalBounds().withHeight (28).withRight (fold.getX() - 2));
        r.removeFromTop (18);
        if (knobs.empty()) return;
        const int rows = 2, cols = 4;
        const int cw = r.getWidth() / cols, rh = juce::jmin (64, r.getHeight() / rows);
        auto grid = r.withHeight (rh * rows).withY (r.getY() + juce::jmax (0, (r.getHeight() - rh * rows) / 2));
        for (int m = 0; m < (int) knobs.size(); ++m)
            knobs[(size_t) m]->setBounds (grid.getX() + (m % cols) * cw, grid.getY() + (m / cols) * rh, cw, rh);
    }

    void mouseDown (const juce::MouseEvent& e) override { if (e.mods.isPopupMenu() && grip.onMenu) grip.onMenu(); }

    UiContext& ctx;
    int channel;
    PluginChain& chain;
    int rack;
    juce::Colour colour;
    DragGrip grip;
    Toggle on;
    SymbolButton fold, menu;
    std::vector<std::unique_ptr<Knob>> knobs;
    std::function<void (int, juce::PopupMenu&)> macroMenu;
};

/** Right edge of a rack's frame with a "+" that adds an effect at the end of the rack. */
class RackEnd final : public juce::Component
{
public:
    explicit RackEnd (juce::Colour c) : plus (c)
    {
        plus.setTooltip ("Add an effect at the end of this rack");
        addAndMakeVisible (plus);
    }
    void resized() override { plus.setBounds (getLocalBounds().withSizeKeepingCentre (getWidth() - 4, 30)); }
    PlusButton plus;
    static constexpr int kWidth = 26;
};

/** The effect chain of a channel (inspector): plugins and built-in effects side by side in processing order.
    Every block can be moved (drag its header / card); right-click a block: copy, cut, paste, duplicate,
    delete; right-click the empty space: copy / paste the whole chain, add effects. The row scrolls sideways.
    While the chain is bypassed (inspector header) the blocks are drawn dimmed. */
class FxRack final : public juce::Component, public juce::DragAndDropTarget, public ShownTimer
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
        row.paintOver = [this] (juce::Graphics& g) { paintVoiceStripes (g); paintSelection (g); };
        row.paintBehind = [this] (juce::Graphics& g) { paintGlow (g); };
        row.addMouseListener (this, true);
        setWantsKeyboardFocus (true);
        // Racks' frames are drawn by the row between the moving blocks: redrawn while they glide.
        animator.onFrame = [this] { for (auto& u : units) if (u.kind == Unit::Kind::head) { row.repaint(); break; } };
        rebuild();
        startTimerHz (20);
    }

    ~FxRack() override { stopTimer(); row.removeMouseListener (this); }

    //--------------------------------------------------------------------------
    // Selection: click a block, Ctrl+click adds / removes one, Shift+click the range from the last clicked one.
    void mouseDown (const juce::MouseEvent& e) override
    {
        if (e.mods.isPopupMenu()) return;   // the block menu selects (showBlockMenu)
        if (const int r = rackHeadAt (e); r >= 0)
        {
            // The rack's header: selects all its blocks (Ctrl+C copies the rack, Del deletes it ...).
            const auto range = chain.rackRange (r);
            selection.clear();
            for (int k = range.getStart(); k >= 0 && k <= range.getEnd(); ++k) selection.push_back (k);
            anchor = range.getStart();
            showSelection();
            if (e.eventComponent != nullptr && ! e.eventComponent->getWantsKeyboardFocus()) grabKeyboardFocus();
            return;
        }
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
        if (cmd && (code == 'G' || code == 'g'))
        {
            if (k.getModifiers().isShiftDown()) ungroupSelection();
            else groupSelection();
            return true;
        }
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
        const int target = nearestPlace (placesExcept ({}), left, false);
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
        const auto places = placesExcept ({});
        if (! juce::isPositiveAndBelow (place, (int) places.size())) { layoutUnits (true); row.repaint(); return; }
        const int at = places[(size_t) place].slot, rack = places[(size_t) place].rack;
        const int from = juce::jmax (0, dropLeft);
        juce::Component::SafePointer<FxRack> safe (this);
        // Keeps the gap open until the new block is there; it then glides from where it was let go into it.
        externalDrop = place;
        fxdrag::add (ctx, channel, d.description, at, this, [safe, from, rack] (int first, int n)
        {
            if (safe == nullptr) return;
            safe->joinRack (first, n, rack);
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

    /** A block (unit index) or a rack (its head's unit index: the whole rack moves) follows the mouse. */
    void unitDragged (int index, int x)
    {
        dragUnits = unitsMovedWith (index);
        int w = 0;
        for (int i : dragUnits) w += units[(size_t) i].width + kGap;
        dragWidth = juce::jmax (0, w - kGap);
        const int total = contentWidth (false);
        auto& u = units[(size_t) index];
        animator.forget (*u.comp);
        const int left = juce::jlimit (0, juce::jmax (0, total - dragWidth), x);
        int dx = 0;
        for (int i : dragUnits)
        {
            auto& d = units[(size_t) i];
            if (! d.shown) continue;
            animator.forget (*d.comp);
            d.comp->setTopLeftPosition (left + dx, 0);
            d.comp->toFront (false);
            dx += d.width + kGap;
        }
        // Drop place: the one nearest to the dragged block's left edge (comparing centres made the first place
        // unreachable for a block wider than its neighbour). A rack can only go between racks, not into one.
        const int target = nearestPlace (placesExcept (dragUnits), left, u.kind == Unit::Kind::head);
        if (dragIndex != index || dropIndex != target)
        {
            dragIndex = index;
            dropIndex = target;
            layoutUnits (true);
        }
        row.repaint();
        view.autoScroll (left - view.getViewPositionX() + juce::jmin (dragWidth, 200) / 2, 10, 30, 8);
    }

    void unitDropped (int index)
    {
        const int place = dropIndex;
        const auto moved = dragUnits;
        const auto places = placesExcept (moved);
        const int droppedAt = juce::isPositiveAndBelow (index, (int) units.size()) ? units[(size_t) index].comp->getX() : 0;
        dragIndex = dropIndex = -1;
        dragUnits.clear();
        dragWidth = 0;
        if (! juce::isPositiveAndBelow (place, (int) places.size()) || ! juce::isPositiveAndBelow (index, (int) units.size()))
        {
            layoutUnits (true);
            return;
        }
        const auto p = places[(size_t) place];
        const auto& u = units[(size_t) index];
        // Rebuilding destroys the unit whose mouse handler called us: do it afterwards. The moved block then glides
        // from where it was let go into its place.
        if (u.kind == Unit::Kind::head)
        {
            const auto range = chain.rackRange (u.rack);
            const int count = range.getLength() + 1, first = range.getStart();
            if (first < 0 || p.slot == first || p.slot == range.getEnd() + 1) { layoutUnits (true); return; }
            const int to = p.slot > first ? p.slot - count : p.slot;
            later ([first, count, to] (FxRack& r)
            {
                r.chain.moveRange (first, count, to);
                r.selection.clear();
                for (int k = 0; k < count; ++k) r.selection.push_back (to + k);
                r.anchor = to;
            });
            return;
        }
        const int from = u.slot;
        const int to = p.slot > from ? p.slot - 1 : p.slot;
        if (to == from && p.rack == u.rack) { layoutUnits (true); return; }
        const int rack = p.rack;
        later ([from, to, rack, droppedAt] (FxRack& r) { r.chain.move (from, to, rack); r.landAt = to; r.landFromX = droppedAt; r.selection = { to }; r.anchor = to; });
    }

private:
    struct Unit
    {
        /** A block of the chain, or the header / right edge of a rack (30.11.). */
        enum class Kind { block, head, end };
        Kind kind = Kind::block;
        std::unique_ptr<juce::Component> comp;
        int width = 0;
        int slot = -1;          // block: index in the chain
        int rack = -1;          // the rack it is in (head / end: theirs)
        bool shown = true;      // false: a block of a folded rack
        bool leaving = false;   // folded away just now: still slides into the header and fades out
        const PluginSlot* ptr = nullptr;   // block / Studio Voice header: its slot (fold animation finds it again)
        float alpha = 1.0f;     // dimmed while the block is off or the chain is bypassed
        std::function<void()> tick;
        Section* section = nullptr;     // built-in effect: its card (drawn selected); plugins: card below
    };

    /** A place between the shown units where something can be put: its position (without a gap), the chain index it
        means and the rack it is in (-1: none). */
    struct Place { int x = 0, slot = 0, rack = -1; };

    /** The places between the shown units, leaving out the units in skip (being dragged). */
    std::vector<Place> placesExcept (const std::vector<int>& skip) const
    {
        std::vector<int> vis;
        for (int i = 0; i < (int) units.size(); ++i)
            if (units[(size_t) i].shown && std::find (skip.begin(), skip.end(), i) == skip.end()) vis.push_back (i);
        std::vector<Place> out;
        int x = 0;
        for (size_t q = 0; q <= vis.size(); ++q)
        {
            const Unit* prev = q > 0 ? &units[(size_t) vis[q - 1]] : nullptr;
            const Unit* next = q < vis.size() ? &units[(size_t) vis[q]] : nullptr;
            Place p;
            p.x = x;
            p.rack = prev != nullptr && prev->kind != Unit::Kind::end ? prev->rack : -1;   // after a header or a rack's block: inside
            if (next == nullptr) p.slot = chain.size();
            else if (next->kind == Unit::Kind::block) p.slot = next->slot;
            else if (next->kind == Unit::Kind::head) p.slot = chain.rackRange (next->rack).getStart();
            else p.slot = chain.rackRange (next->rack).getEnd() + 1;
            out.push_back (p);
            if (next != nullptr) x += next->width + kGap;
        }
        return out;
    }

    /** Index of the place nearest to x; outsideRacks: only places that are not in a rack. */
    static int nearestPlace (const std::vector<Place>& places, int x, bool outsideRacks)
    {
        int best = -1, dist = std::numeric_limits<int>::max();
        for (int q = 0; q < (int) places.size(); ++q)
        {
            if (outsideRacks && places[(size_t) q].rack >= 0) continue;
            if (std::abs (x - places[(size_t) q].x) < dist) { dist = std::abs (x - places[(size_t) q].x); best = q; }
        }
        return juce::jmax (0, best);
    }

    /** Units that move with unit i: a rack's header takes all of its rack along. */
    std::vector<int> unitsMovedWith (int i) const
    {
        if (! juce::isPositiveAndBelow (i, (int) units.size())) return {};
        if (units[(size_t) i].kind != Unit::Kind::head) return { i };
        std::vector<int> out;
        for (int k = 0; k < (int) units.size(); ++k)
            if (units[(size_t) k].rack == units[(size_t) i].rack) out.push_back (k);
        return out;
    }

    bool isDragged (int i) const { return std::find (dragUnits.begin(), dragUnits.end(), i) != dragUnits.end(); }

    int rackHeadAt (const juce::MouseEvent& e)
    {
        const auto p = e.getEventRelativeTo (&row).getPosition();
        for (auto& u : units)
            if (u.kind == Unit::Kind::head && u.comp->getBounds().contains (p))
            {
                // Not on its macro knobs or buttons (they handle the click themselves).
                for (auto* c = e.eventComponent; c != nullptr && c != u.comp.get(); c = c->getParentComponent())
                    if (dynamic_cast<ParamControl*> (c) != nullptr || dynamic_cast<SymbolButton*> (c) != nullptr) return -1;
                return u.rack;
            }
        return -1;
    }

    /** Blocks first..first+n-1 (just added) go into rack r (-1: nothing to do). */
    void joinRack (int first, int n, int r)
    {
        if (r < 0) return;
        for (int k = 0; k < n; ++k) chain.setRack (first + k, r);
    }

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
            if (u.kind == Unit::Kind::block && u.shown && u.comp->getBounds().contains (p)) return u.slot;
        return -1;
    }

    bool isSelected (int slot) const { return std::find (selection.begin(), selection.end(), slot) != selection.end(); }

    std::vector<int> sortedSelection() const
    {
        auto v = selection;
        std::sort (v.begin(), v.end());
        return v;
    }

    /** Frames of the racks (from the header to the right edge, behind their blocks). */
    void paintRackFrames (juce::Graphics& g)
    {
        for (auto& h : units)
        {
            if (h.kind != Unit::Kind::head) continue;
            const Unit* end = nullptr;
            for (auto& e : units) if (e.kind == Unit::Kind::end && e.rack == h.rack) end = &e;
            if (end == nullptr) continue;
            const float x0 = (float) h.comp->getX() + 1.0f, x1 = (float) end->comp->getRight() - 1.0f;
            const bool off = chain.rackOff (*chain.getSlot (juce::jmax (0, chain.rackRange (h.rack).getStart())));
            const auto r = juce::Rectangle<float> (x0, 1.0f, juce::jmax (8.0f, x1 - x0), (float) row.getHeight() - 2.0f);
            const float corner = theme::deep() ? 6.0f : 10.0f;
            // Grey like the effect blocks (30.11., wish of the user: the channel-coloured frame looked too blue).
            g.setColour (theme::panel2.withAlpha (off ? 0.35f : 0.7f));
            g.fillRoundedRectangle (r, corner);
            g.setColour (theme::cardLine.withAlpha (off ? 0.5f : 1.0f));
            g.drawRoundedRectangle (r.reduced (0.5f), corner, 1.2f);
        }
    }

    /** Studio Voice's rack: its lime stripe runs along the top of the whole rack, over its blocks (30.11., wish of the
        user: "show that it belongs together"). */
    void paintVoiceStripes (juce::Graphics& g)
    {
        for (auto& h : units)
        {
            if (h.kind != Unit::Kind::head || ! chain.isVoiceRack (h.rack)) continue;
            const Unit* end = nullptr;
            for (auto& e : units) if (e.kind == Unit::Kind::end && e.rack == h.rack) end = &e;
            if (end == nullptr) continue;
            const float x0 = (float) h.comp->getX() + 1.0f, x1 = (float) end->comp->getRight() - 1.0f;
            const auto r = juce::Rectangle<float> (x0, 1.0f, juce::jmax (8.0f, x1 - x0), (float) row.getHeight() - 2.0f);
            const float corner = theme::deep() ? 6.0f : 10.0f;
            juce::Path shape;
            shape.addRoundedRectangle (r, corner);
            juce::Graphics::ScopedSaveState keep (g);
            g.reduceClipRegion (shape);
            g.setColour (theme::fxVoice);
            g.fillRect (r.withHeight (4.0f));
            g.setColour (theme::fxVoice.withAlpha (0.5f));
            g.strokePath (shape, juce::PathStrokeType (1.2f));
        }
    }

    /** Soft glow behind the selected blocks (their cards draw the rest, drawSelectedCard). */
    void paintGlow (juce::Graphics& g)
    {
        paintRackFrames (g);
        for (auto& u : units)
            if (isSelected (u.slot) && u.comp->isVisible())
            {
                const auto c = u.section != nullptr ? u.section->colour : colour;
                const auto card = u.comp->getBounds().toFloat().reduced (3.0f);
                juce::Path p;
                if (theme::deep())
                {
                    // Only the top line glows (outward, above the card).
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

    /** Inserts a clip's blocks (one block, a chain, a channel's chain, a rack) at index (into rack, if >= 0) and selects them. */
    void insertClip (const juce::XmlElement& x, int index, int rack = -1)
    {
        auto copy = std::make_shared<juce::XmlElement> (x);
        later ([copy, index, rack] (FxRack& r)
        {
            const int at = index < 0 || index > r.chain.size() ? r.chain.size() : index;
            const int n = clip::insertBlocks (r.ctx.engine, r.channel, *copy, at);
            r.joinRack (at, n, rack);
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
    // Racks (30.11.)
    /** Groups the selected blocks into a new rack (Ctrl+G). */
    void groupSelection()
    {
        const auto v = sortedSelection();
        if (v.empty()) return;
        if (chain.freeRack() < 0)
        {
            dialog::message (this, dialog::Kind::info, "No more racks", "A chain can have " + juce::String (kRacks) + " racks: ungroup or delete one first.");
            return;
        }
        later ([v] (FxRack& r)
        {
            const int rack = r.chain.groupIntoRack (v, "Rack");
            if (rack < 0) return;
            const auto range = r.chain.rackRange (rack);
            r.selection.clear();
            for (int k = range.getStart(); k <= range.getEnd(); ++k) r.selection.push_back (k);
        });
    }

    /** The racks of the selected blocks are dissolved (their blocks stay) (Ctrl+Shift+G). */
    void ungroupSelection()
    {
        std::set<int> racks;
        for (int i : selection) if (auto* s = chain.getSlot (i); s != nullptr && s->rack >= 0) racks.insert (s->rack);
        if (racks.empty()) return;
        for (int k : racks) if (chain.isVoiceRack (k)) { splitVoice(); return; }
        later ([racks] (FxRack& r) { for (int k : racks) r.chain.ungroup (k); });
    }

    void renameRack (int r)
    {
        juce::Component::SafePointer<FxRack> safe (this);
        dialog::askText (this, "Rename rack", {}, chain.racks[(size_t) r].name, "Rename", [safe, r] (juce::String name)
        {
            if (safe == nullptr || name.trim().isEmpty()) return;
            safe->chain.racks[(size_t) r].name = name.trim();
            safe->changedRack();
        });
    }

    /** The rack's header menu. */
    void showRackMenu (int r)
    {
        const auto range = chain.rackRange (r);
        if (range.getStart() < 0) return;
        auto& info = chain.racks[(size_t) r];
        auto* on = chain.rackOn[(size_t) r];
        selection.clear();
        for (int k = range.getStart(); k <= range.getEnd(); ++k) selection.push_back (k);
        anchor = range.getStart();
        showSelection();
        grabKeyboardFocus();
        juce::PopupMenu m;
        if (chain.isVoiceRack (r))
        {
            auto& v = ctx.engine.fxOf (channel).voices[0];
            m.addSectionHeader ("Studio Voice   (" + juce::String (range.getLength()) + " effects)");
            m.addItem (v.showFx->isOn() ? "Hide its effects" : "Show its effects", [&v] { v.showFx->toggle(); });
            m.addItem (v.on->isOn() ? "Switch off" : "Switch on", [&v] { v.on->toggle(); });
            m.addSeparator();
            m.addItem ("Copy   (Ctrl+C)", [this] { copySelection(); });
            m.addItem ("Save as preset...", [this, r] { savePreset (clip::copyRack (ctx.engine, channel, r), "Studio Voice", "Studio Voice with its effects"); });
            m.addSeparator();
            m.addItem ("Split: keep its effects without Studio Voice", [this] { splitVoice(); });
            m.addItem ("Delete with its effects   (Del)", [this] { deleteSelection(); });
            m.showMenuAsync (juce::PopupMenu::Options().withMousePosition());
            return;
        }
        m.addSectionHeader (info.name + "   (rack, " + juce::String (range.getLength() + 1) + " effects)");
        m.addItem ("Rename...", [this, r] { renameRack (r); });
        m.addItem (on != nullptr && on->isOn() ? "Switch off (all its effects)" : "Switch on", [on] { if (on != nullptr) on->toggle(); });
        m.addItem (info.folded ? "Unfold (show its effects)" : "Fold (only the header)", [this, r] { chain.racks[(size_t) r].folded = ! chain.racks[(size_t) r].folded; changedRack(); });
        m.addItem (info.showMacros ? "Hide the macros" : "Show the macros", [this, r] { chain.racks[(size_t) r].showMacros = ! chain.racks[(size_t) r].showMacros; changedRack(); });
        // Plugins can't be right-clicked for their parameters: map them from here.
        juce::PopupMenu plug;
        for (int i = range.getStart(); i <= range.getEnd(); ++i)
        {
            auto* s = chain.getSlot (i);
            if (! s->isPlugin()) continue;
            juce::PopupMenu params;
            auto& ps = s->instance->getParameters();
            for (int pi = 0; pi < juce::jmin (ps.size(), 256); ++pi)
            {
                juce::PopupMenu macros;
                for (int mm = 0; mm < kMacros; ++mm)
                    macros.addItem (macroName (r, mm), [this, i, pi, mm] { ctx.engine.linkPluginToMacro (channel, i, pi, mm); rebuild(); });
                params.addSubMenu (ps[pi]->getName (40).isEmpty() ? "Parameter " + juce::String (pi + 1) : ps[pi]->getName (40), macros);
            }
            plug.addSubMenu (s->instance->getName(), params, ps.size() > 0);
        }
        if (plug.getNumItems() > 0) m.addSubMenu ("Map a plugin parameter to a macro", plug);
        m.addSeparator();
        m.addItem ("Copy rack   (Ctrl+C)", [this] { copySelection(); });
        m.addItem ("Duplicate rack   (Ctrl+D)", [this] { duplicateSelection(); });
        m.addItem ("Save rack as preset...", [this, r]
        {
            savePreset (clip::copyRack (ctx.engine, channel, r), chain.racks[(size_t) r].name, "the rack");
        });
        m.addSeparator();
        m.addItem ("Ungroup (keep its effects)   (Ctrl+Shift+G)", [this, r] { later ([r] (FxRack& f) { f.chain.ungroup (r); }); });
        m.addItem ("Delete rack with its effects   (Del)", [this] { deleteSelection(); });
        m.showMenuAsync (juce::PopupMenu::Options().withMousePosition());
    }

    juce::String macroName (int r, int m) const
    {
        const auto& n = chain.racks[(size_t) r].macroNames[(size_t) m];
        return n.isNotEmpty() ? n : "Macro " + juce::String (m + 1);
    }

    /** Right-click on a macro knob: what it turns (each with its range), rename. */
    void addMacroMenu (int r, int m, juce::PopupMenu& pm)
    {
        pm.addSectionHeader (macroName (r, m) + " turns");
        int count = 0;
        for (int i = 0; i < chain.size(); ++i)
        {
            auto* s = chain.getSlot (i);
            if (s->rack != r) continue;
            for (int li = 0; li < (int) s->links.size(); ++li)
            {
                const auto& l = s->links[(size_t) li];
                if (l.macro != m) continue;
                ++count;
                auto current = [this, i, key = l.key]
                {
                    auto* slot = chain.getSlot (i);
                    if (slot == nullptr) return 0.0f;
                    if (slot->isPlugin())
                    {
                        auto& ps = slot->instance->getParameters();
                        const int idx = key.substring (1).getIntValue();
                        return juce::isPositiveAndBelow (idx, ps.size()) ? ps[idx]->getValue() : 0.0f;
                    }
                    auto* p = ctx.engine.linkTarget (channel, i, key);
                    return p != nullptr ? p->getNormalised() : 0.0f;
                };
                auto edit = [this, i, key = l.key] (std::function<void (MacroLink&)> f)
                {
                    if (auto* slot = chain.getSlot (i))
                        for (auto& x : slot->links) if (x.key == key) f (x);
                    chain.touch();
                    ctx.engine.updateRackMacros (true);
                };
                juce::PopupMenu sub;
                sub.addItem ("Set 0 % to its current value", [edit, current] { const float v = current(); edit ([v] (MacroLink& x) { x.lo = v; }); });
                sub.addItem ("Set 100 % to its current value", [edit, current] { const float v = current(); edit ([v] (MacroLink& x) { x.hi = v; }); });
                sub.addItem ("Full range", [edit] { edit ([] (MacroLink& x) { x.lo = 0.0f; x.hi = 1.0f; }); });
                sub.addItem ("Invert", [edit] { edit ([] (MacroLink& x) { std::swap (x.lo, x.hi); }); });
                sub.addSeparator();
                sub.addItem ("Remove", [this, i, key = l.key]
                {
                    if (auto* slot = chain.getSlot (i))
                        slot->links.erase (std::remove_if (slot->links.begin(), slot->links.end(), [&] (const MacroLink& x) { return x.key == key; }), slot->links.end());
                    chain.touch();
                    rebuild();
                });
                pm.addSubMenu (ctx.engine.linkName (channel, i, l) + "   (" + juce::String (juce::roundToInt (l.lo * 100.0f)) + " .. "
                                   + juce::String (juce::roundToInt (l.hi * 100.0f)) + " %)", sub);
            }
        }
        if (count == 0) pm.addItem ("(nothing yet: right-click a knob of an effect in the rack > Map to macro)", false, false, nullptr);
        pm.addSeparator();
        pm.addItem ("Rename macro...", [this, r, m]
        {
            juce::Component::SafePointer<FxRack> safe (this);
            dialog::askText (this, "Rename macro", {}, macroName (r, m), "Rename", [safe, r, m] (juce::String name)
            {
                if (safe == nullptr) return;
                safe->chain.racks[(size_t) r].macroNames[(size_t) m] = name.trim();
                safe->changedRack();
            });
        });
        pm.addItem ("Remove all it turns", count > 0, false, [this, r, m]
        {
            for (int i = 0; i < chain.size(); ++i)
                if (auto* slot = chain.getSlot (i); slot->rack == r)
                    slot->links.erase (std::remove_if (slot->links.begin(), slot->links.end(), [m] (const MacroLink& x) { return x.macro == m; }), slot->links.end());
            chain.touch();
            rebuild();
        });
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

    /** Hooks a section header up to dragging / removing / the block menu of chain slot i (unit index ui). */
    void chainControls (Section& s, int i, int ui)
    {
        s.enableChainControls ([this, i] { later ([i] (FxRack& r) { r.removeBlocks ({ i }); }); });
        s.onMenu = [this, i] { showBlockMenu (i); };
        s.grip.onDown = [this, &s] (const juce::MouseEvent& e) { grabX = e.getEventRelativeTo (s.getParentComponent()).getMouseDownX(); };
        s.grip.onDrag = [this, ui] (const juce::MouseEvent& e) { unitDragged (ui, e.getEventRelativeTo (&row).x - grabX); };
        s.grip.onDrop = [this, ui] { unitDropped (ui); };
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
        // Folding / unfolding a rack (only the fold changed, 30.11., wish of the user: "smooth"): the blocks slide out
        // of / into its header and fade, everything behind glides. Remember where things were.
        struct Was { Unit::Kind kind; int rack; const PluginSlot* ptr; juce::Rectangle<int> bounds; bool shown; };
        std::vector<Was> was;
        for (auto& u : units) was.push_back ({ u.kind, u.rack, u.ptr, u.comp->getBounds(), u.shown && u.comp->isVisible() });
        const auto plusWas = plus.getBounds();
        std::vector<std::pair<const PluginSlot*, int>> structure;
        std::array<bool, kRacks> folded {};
        for (int i = 0; i < chain.size(); ++i) structure.push_back ({ chain.getSlot (i), chain.getSlot (i)->rack });
        for (int r = 0; r < kRacks; ++r) folded[(size_t) r] = chain.racks[(size_t) r].folded;
        const bool foldMove = ! units.empty() && structure == seenStructure && folded != seenFolded;
        seenStructure = structure;
        seenFolded = folded;

        animator.clear();
        units.clear();
        dragIndex = dropIndex = -1;
        dragUnits.clear();
        selection.erase (std::remove_if (selection.begin(), selection.end(), [this] (int i) { return i < 0 || i >= chain.size(); }), selection.end());
        seenVersion = chain.getVersion();
        int open = -1;   // rack whose header was added and whose end is not
        auto closeRack = [this, &open]
        {
            if (open < 0) return;
            Unit e;
            e.kind = Unit::Kind::end;
            e.rack = open;
            auto end = std::make_unique<RackEnd> (rackColour());
            const int r = open;
            end->plus.onClick = [this, r, p = &end->plus] { const auto range = chain.rackRange (r); addMenu (range.getEnd() + 1, r).showMenuAsync (juce::PopupMenu::Options().withTargetComponent (p)); };
            e.width = RackEnd::kWidth;
            e.comp = std::move (end);
            row.addAndMakeVisible (*e.comp);
            units.push_back (std::move (e));
            open = -1;
        };
        for (int i = 0; i < chain.size(); ++i)
        {
            auto* slot = chain.getSlot (i);
            if (slot->rack != open)
            {
                closeRack();
                if (slot->rack >= 0 && chain.isVoiceRack (slot->rack))
                {
                    // Studio Voice heads its rack: its block is the header (dragging it moves the rack), its
                    // stages are the rack's blocks.
                    if (auto made = makeBuiltinUnit (ctx, channel, slot->builtin, slot->fxInstance, colour, blockName (i));
                        made != nullptr && made->comp != nullptr && made->section != nullptr)
                    {
                        Unit h;
                        h.kind = Unit::Kind::head;
                        h.rack = slot->rack;
                        h.slot = i;
                        h.ptr = slot;
                        chainControls (*made->section, i, (int) units.size());
                        voiceHeadControls (*made->section, slot->rack);
                        h.section = made->section;
                        h.tick = made->tick;
                        h.width = juce::jmax (made->width, made->section->minimumWidth());
                        h.comp = std::move (made->comp);
                        row.addAndMakeVisible (*h.comp);
                        units.push_back (std::move (h));
                        open = slot->rack;
                        continue;
                    }
                }
                if (slot->rack >= 0)
                {
                    Unit h;
                    h.kind = Unit::Kind::head;
                    h.rack = slot->rack;
                    auto head = std::make_unique<RackHead> (ctx, channel, chain, slot->rack, rackColour());
                    rackControls (*head, (int) units.size());
                    h.width = RackHead::widthFor (chain.racks[(size_t) slot->rack]);
                    h.comp = std::move (head);
                    row.addAndMakeVisible (*h.comp);
                    units.push_back (std::move (h));
                    open = slot->rack;
                }
            }
            Unit u;
            u.rack = slot->rack;
            u.ptr = slot;
            u.shown = slot->rack < 0 || ! chain.racks[(size_t) slot->rack].folded;
            const int ui = (int) units.size();
            if (slot->isPlugin())
            {
                auto card = std::make_unique<PluginCard> (ctx, chain, *slot, colour);
                chainControls (card->section, i, ui);   // drag, remove, menu: like every block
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
                chainControls (*sec, i, ui);
                u.width = juce::jmax (u.width, sec->minimumWidth());
            }
            u.slot = i;
            row.addChildComponent (*u.comp);
            u.comp->setVisible (u.shown);
            units.push_back (std::move (u));
        }
        closeRack();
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
        if (foldMove) animateFold (was, plusWas);
        const int land = std::exchange (landAt, -1);
        for (auto& u : units)
            if (u.kind == Unit::Kind::block && u.slot == land && u.shown)
            {
                const auto target = u.comp->getBounds();
                u.comp->setTopLeftPosition (landFromX, 0);
                u.comp->toFront (false);
                animator.moveTo (*u.comp, target);
            }
        showSelection();
        row.repaint();
    }

    /** Hooks a rack's header up to dragging the rack, its menu, folding, renaming and its macros' menus. */
    void rackControls (RackHead& h, int ui)
    {
        const int r = h.rack;
        h.grip.onDown = [this, &h] (const juce::MouseEvent& e) { grabX = e.getEventRelativeTo (&h).getMouseDownX(); };
        h.grip.onDrag = [this, ui] (const juce::MouseEvent& e) { unitDragged (ui, e.getEventRelativeTo (&row).x - grabX); };
        h.grip.onDrop = [this, ui] { unitDropped (ui); };
        h.grip.onMenu = [this, r] { showRackMenu (r); };
        h.menu.onClick = [this, r] { showRackMenu (r); };
        h.fold.onClick = [this, r] { chain.racks[(size_t) r].folded = ! chain.racks[(size_t) r].folded; changedRack(); };
        h.macroMenu = [this, r] (int m, juce::PopupMenu& pm) { addMacroMenu (r, m, pm); };
    }

    /** Studio Voice's block as its rack's header: its menu is the rack's, its trash removes the whole rack. */
    void voiceHeadControls (Section& s, int r)
    {
        s.onMenu = [this, r] { showRackMenu (r); };
        s.remove.setTooltip ("Remove Studio Voice with its effects (Ctrl+Z brings it back)");
        s.remove.onClick = [this, r]
        {
            later ([r] (FxRack& f)
            {
                const auto range = f.chain.rackRange (r);
                std::vector<int> v;
                for (int k = range.getStart(); k >= 0 && k <= range.getEnd(); ++k) v.push_back (k);
                f.removeBlocks (v);
            });
        };
    }

    /** Studio Voice's rack dissolved: its blocks stay with what they run now (Split). */
    void splitVoice()
    {
        juce::Component::SafePointer<FxRack> safe (this);
        later ([safe] (FxRack& f)
        {
            const auto err = f.ctx.engine.convertVoice (f.channel, 0);
            if (err.isNotEmpty()) dialog::message (&f, dialog::Kind::info, "Studio Voice not split", err);
        });
    }

    /** A rack's name or look changed: saved with the session (autosave watches the chain's version), shown again. */
    void changedRack()
    {
        chain.touch();
        later ([] (FxRack&) {});
    }

    void mouseDoubleClick (const juce::MouseEvent& e) override
    {
        if (const int r = rackHeadAt (e); r >= 0 && ! chain.isVoiceRack (r) && e.eventComponent != nullptr && dynamic_cast<DragGrip*> (e.eventComponent) != nullptr)
            renameRack (r);
    }

    int contentWidth (bool withPlus) const
    {
        int w = 0;
        for (auto& u : units) if (u.shown) w += u.width + kGap;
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
        int x = 0, q = 0;
        for (int i = 0; i < (int) units.size(); ++i)
        {
            auto& u = units[(size_t) i];
            if (! u.leaving && u.comp->isVisible() != u.shown) u.comp->setVisible (u.shown);
            if (! u.shown || isDragged (i)) continue;   // hidden in a folded rack / follows the mouse
            if (q == dropIndex) x += dragWidth + kGap;          // gap where it would land
            if (q == externalDrop) x += externalWidth + kGap;   // a block from the effect browser
            put (*u.comp, { x, 0, u.width, h });
            x += u.width + kGap;
            ++q;
        }
        if (dragIndex >= 0 && dropIndex >= q) x += dragWidth + kGap;
        if (externalDrop >= q) x += externalWidth + kGap;
        // Deep theme: as high as the blocks (their cards are inset by 3 px).
        if (theme::deep()) put (plus, { x + 3, 3, kPlusWidth, h - 6 });
        else               put (plus, { x + 6, 6, kPlusWidth, h - 12 });
    }

    /** A block that is off, or any block of a bypassed chain, is dimmed (it stays usable). */
    float targetAlpha (const Unit& u) const
    {
        bool off = bypass.isOn();
        if (u.kind != Unit::Kind::block)
        {
            // A rack's header and edge: dimmed while the rack is off (its ON stays bright enough to see).
            if (auto* on = chain.rackOn[(size_t) juce::jlimit (0, kRacks - 1, u.rack)]; on != nullptr && ! on->isOn()) off = true;
            return off ? 0.6f : 1.0f;
        }
        if (const auto* s = chain.getSlot (u.slot); s != nullptr && ! off)
        {
            if (chain.rackOff (*s)) off = true;
            else if (s->isPlugin()) off = s->bypassed.load();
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
            const float target = u.leaving ? 0.0f : targetAlpha (u);
            u.alpha += (target - u.alpha) * (u.leaving ? 0.3f : 0.25f);
            if (std::abs (target - u.alpha) < 0.01f) u.alpha = target;
            else fading = true;
            u.comp->setAlpha (u.alpha);
            if (u.leaving && u.alpha <= 0.0f) { u.leaving = false; u.comp->setVisible (false); }
        }
    }

    /** After a rebuild for a fold: things that stay glide from where they were; blocks that appear slide out of their
        rack's header and fade in, blocks that go slide into it and fade out. */
    template <typename WasList>
    void animateFold (const WasList& was, juce::Rectangle<int> plusWas)
    {
        auto oldOf = [&was] (const Unit& u)
        {
            const typename WasList::value_type* found = nullptr;
            for (auto& w : was)
                if (w.kind == u.kind && w.rack == u.rack && w.ptr == u.ptr) { found = &w; break; }
            return found;
        };
        auto headRight = [this, &was] (int rack, bool before)
        {
            if (before) { for (auto& w : was) if (w.kind == Unit::Kind::head && w.rack == rack) return w.bounds.getRight(); }
            else        { for (auto& u : units) if (u.kind == Unit::Kind::head && u.rack == rack) return u.comp->getRight(); }
            return 0;
        };
        for (auto& u : units)
        {
            const auto* w = oldOf (u);
            const auto target = u.comp->getBounds();
            if (u.shown)
            {
                if (w != nullptr && w->shown)
                {
                    if (w->bounds != target) { u.comp->setBounds (w->bounds); animator.moveTo (*u.comp, target); }
                    continue;
                }
                u.comp->setBounds (target.withX (headRight (u.rack, true) + kGap - target.getWidth() / 3));
                u.comp->toBack();
                animator.moveTo (*u.comp, target);
                u.alpha = 0.0f;
                u.comp->setAlpha (0.0f);
                fading = true;
            }
            else if (w != nullptr && w->shown)
            {
                u.comp->setVisible (true);
                u.comp->setBounds (w->bounds);
                u.comp->toBack();
                animator.moveTo (*u.comp, w->bounds.withX (headRight (u.rack, false) + kGap - w->bounds.getWidth() / 3));
                u.leaving = true;
                fading = true;
            }
        }
        if (plusWas != plus.getBounds() && ! plusWas.isEmpty())
        {
            const auto t = plus.getBounds();
            plus.setBounds (plusWas);
            animator.moveTo (plus, t);
        }
    }

    //--------------------------------------------------------------------------
    /** Built-in effects and VST3 plugins (each with its presets in a submenu, if it has any) and chain presets;
        chosen ones are inserted at index (-1 = end). */
    juce::PopupMenu addMenu (int index, int rack = -1)
    {
        juce::PopupMenu m;
        juce::Component::SafePointer<FxRack> safe (this);
        auto insertPreset = [safe, index, rack] (const presets::Preset& p)
        {
            return [safe, index, rack, p]
            {
                if (safe == nullptr) return;
                if (auto x = presets::load (p)) safe->insertClip (*x, index, rack);
                else dialog::message (safe.getComponent(), dialog::Kind::warning, "Preset not found", "The preset file is gone or cannot be read.");
            };
        };
        const auto rs = presets::racks();
        if (! rs.empty() && rack < 0)
        {
            juce::PopupMenu sub;
            for (auto& p : rs) sub.addItem (p.name + "   (" + juce::String (p.blocks) + ")", insertPreset (p));
            m.addSubMenu ("Rack presets", sub);
        }
        if (const auto cs = presets::chains(); ! cs.empty())
        {
            juce::PopupMenu sub;
            for (auto& p : cs) sub.addItem (p.name + "   (" + juce::String (p.blocks) + ")", insertPreset (p));
            m.addSubMenu ("Chain presets", sub);
        }
        if (m.getNumItems() > 0) m.addSeparator();
        m.addSectionHeader ("Built-in effects");
        for (auto f : ctx.engine.typicalFx (channel))   // the effects made for this kind of channel (the browser has all)
        {
            int used = 0;
            for (int k = 0; k < Engine::maxInstances (f); ++k) used += chain.hasBuiltin (f, k) ? 1 : 0;
            const bool full = used >= Engine::maxInstances (f);
            const auto label = fxName (f) + (f == Fx::stems ? "  (beta)" : "") + (full ? "   (" + juce::String (used) + " in the chain, the most possible)" : juce::String());
            auto add = [safe, f, index, rack]
            {
                if (safe == nullptr) return;
                fxdrag::add (safe->ctx, safe->channel, fxdrag::builtin (f), index, safe.getComponent(), [safe, index, rack] (int at, int n)
                {
                    if (safe == nullptr) return;
                    safe->joinRack (at, n, rack);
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
            auto create = [safe, d, index = at0, rack]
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
                safe->joinRack (at, 1, rack);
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
            m.addItem ("Group into a rack   (Ctrl+G)", chain.freeRack() >= 0, false, [this] { groupSelection(); });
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
        m.addSubMenu ("Insert after this", addMenu (i + 1, i + 1 <= chain.rackRange (slot->rack).getEnd() || slot->rack < 0 ? -1 : slot->rack));
        if (slot->rack < 0)
            m.addItem ("Group into a rack   (Ctrl+G)", chain.freeRack() >= 0, false, [this] { groupSelection(); });
        else
        {
            const int r = slot->rack;
            m.addItem ("Take out of the rack \"" + chain.racks[(size_t) r].name + "\"", [this, i, r]
            {
                later ([i, r] (FxRack& f)
                {
                    // Out at the rack's nearer end.
                    const auto range = f.chain.rackRange (r);
                    const bool before = i - range.getStart() < range.getEnd() - i;
                    const int to = before ? range.getStart() : range.getEnd();
                    f.chain.move (i, to, -1);
                    f.selection = { to };
                });
            });
        }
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
    int dragIndex = -1, dropIndex = -1, grabX = 0;   // unit being dragged, place it would land at
    std::vector<int> dragUnits;                       // units moving with it (a rack: all of it)
    int dragWidth = 0;
    int landAt = -1, landFromX = 0;   // block that was just dropped: glides from there to its place after the rebuild
    std::vector<int> selection;        // selected blocks (chain indices)
    int anchor = -1;                   // last clicked block (Shift+click selects the range from it)
    int externalDrop = -1;             // drag from the effect browser: unit index it would land before (-2: cannot go here)
    int externalWidth = 160, dropLeft = 0;
    bool dropAllowed = true;
    std::unique_ptr<juce::FileChooser> chooser;
    bool fading = false;
    uint32_t seenVersion = ~0u;
    std::vector<std::pair<const PluginSlot*, int>> seenStructure;   // chain at the last rebuild (fold animation)
    std::array<bool, kRacks> seenFolded {};
    LayoutAnimator animator { *this };
    VBlank fadeVBlank { this, [this] (double t) { fadeFrame (t); } };
};

PluginCard::PluginCard (UiContext& c, PluginChain& chain, PluginSlot& s, juce::Colour a)
    : section (s.instance->getName(), a), slot (s), accent (a)
{
    addAndMakeVisible (section);
    section.tag = s.description.isInstrument || s.instance->getTotalNumInputChannels() == 0 ? "INSTRUMENT" : "VST3";
    section.enableGear ([this] { openEditor(); });
    section.gear.setTooltip ("Open the plugin's window (or double-click the block)");
    bool fresh = false;
    if (auto* p = chain.switchFor (s, &fresh))
    {
        // A switch that just came to this plugin may still carry the MIDI / key of a plugin removed before.
        if (fresh) { c.midi.removeMappingsFor (p); c.hotkeys.remove (p); }
        onToggle = std::make_unique<Toggle> (c, *p, "ON", a);
        onToggle->setTooltip ("Switch the plugin on / off (bypass). Right-click: MIDI Learn, keyboard shortcut");
        section.addAndMakeVisible (*onToggle);
    }
    else
    {
        bypass.colour = a;
        bypass.isOn = [this] { return ! slot.bypassed.load(); };
        bypass.onClick = [this] { slot.bypassed = ! slot.bypassed.load(); refresh(); };
        bypass.setTooltip ("Switch the plugin on / off (bypass)");
        section.addAndMakeVisible (bypass);
    }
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
    if (onToggle != nullptr) onToggle->setBounds (section.headerSlot());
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
} // namespace
} // namespace hydra::fxui

namespace hydra
{
using namespace fxui;

namespace
{
/** Right-click menu of any parameter of a block in an effect rack: "Map to macro" (and away from it). */
void addRackParamMenu (UiContext& ctx, Param& p, juce::PopupMenu& m)
{
    auto& e = ctx.engine;
    for (int ch = 0; ch < kNumChannels; ++ch)
    {
        if (! isFxChannel (ch) || ! p.id.startsWith (Engine::channelPrefix (ch))) continue;
        juce::String key;
        const int i = e.slotOfParam (ch, p, &key);
        auto& chain = e.chainFor (ch);
        auto* s = chain.getSlot (i);
        if (s == nullptr || s->rack < 0 || key == ".on") return;
        const int r = s->rack;
        int linked = -1;
        for (auto& l : s->links) if (l.key == key) linked = l.macro;
        juce::PopupMenu sub;
        for (int mm = 0; mm < kMacros; ++mm)
        {
            const auto& n = chain.racks[(size_t) r].macroNames[(size_t) mm];
            sub.addItem (n.isNotEmpty() ? n : "Macro " + juce::String (mm + 1), true, linked == mm, [&e, ch, pp = &p, mm] { e.linkToMacro (ch, *pp, mm); });
        }
        m.addSeparator();
        m.addSubMenu ("Map to macro of \"" + chain.racks[(size_t) r].name + "\"", sub);
        if (linked >= 0)
            m.addItem ("Remove from macro " + juce::String (linked + 1), [&e, ch, i, key]
            {
                if (auto* slot = e.chainFor (ch).getSlot (i))
                    slot->links.erase (std::remove_if (slot->links.begin(), slot->links.end(), [&] (const MacroLink& x) { return x.key == key; }), slot->links.end());
                e.chainFor (ch).touch();
            });
        return;
    }
}
} // namespace

std::unique_ptr<juce::Component> makeFxRack (UiContext& c, int channel, std::function<void()> scan)
{
    if (! c.paramMenu) c.paramMenu = [&c] (Param& p, juce::PopupMenu& m) { addRackParamMenu (c, p, m); };
    return std::make_unique<FxRack> (c, channel, std::move (scan));
}
void updateFxRackMeters (juce::Component* rack)
{
    if (auto* r = dynamic_cast<FxRack*> (rack)) r->updateMeters();
}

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
    else if ((bool) d.getProperty ("rack", false)) { card.tag = "EFFECT RACK"; card.sub = "preset"; card.accent = theme::fx; }
    else if ((bool) d.getProperty ("chain", false)) { card.tag = "EFFECT CHAIN"; card.sub = "preset"; card.accent = theme::fx; }
    else { card.tag = "VST3 PRESET"; }
    return snapshot (card, 190);
}
} // namespace hydra
