#include "FxUnits.h"

namespace hydra
{
using namespace fxui;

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
    if (sel == kRecorderSelect) content = makeRecorderDetail (ctx);
    else
    {
        content = makeFxRack (ctx, sel, scan);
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
    updateFxRackMeters (content.get());
    updateRecorderDetailMeters (content.get());
}
} // namespace hydra
