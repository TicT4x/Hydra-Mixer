#include "UndoHistory.h"

namespace hydra
{
UndoHistory::UndoHistory (ParamRegistry& registry)
{
    // Whether a channel slot is in use is changed by adding / removing the channel, never by undo.
    for (auto& p : registry.all())
        if (p->persistent && ! p->id.endsWith (".active"))
            tracked.push_back (p.get());
    values.resize (tracked.size());
    versions.resize (tracked.size());
    resync();
    startTimerHz (20);
}

UndoHistory::~UndoHistory() { stopTimer(); }

void UndoHistory::resync()
{
    for (size_t i = 0; i < tracked.size(); ++i)
    {
        versions[i] = tracked[i]->getVersion();
        values[i] = tracked[i]->get();
    }
}

void UndoHistory::clear()
{
    undoStack.clear();
    redoStack.clear();
    pending.clear();
    resync();
    resyncState();
}

void UndoHistory::setStateSource (StateSource s)
{
    source = std::move (s);
    resyncState();
}

void UndoHistory::resyncState()
{
    stateDirty = false;
    if (! source.capture) { lastState.reset(); return; }
    lastStateVersion = source.version();
    lastState = source.capture();
}

void UndoHistory::restoreState (const std::shared_ptr<juce::XmlElement>& to)
{
    if (to == nullptr || ! source.restore) return;
    // A change not committed yet is part of what is current: take it first, so restore compares with the truth.
    if (stateDirty || source.version() != lastStateVersion) lastState = source.capture();
    if (lastState != nullptr) source.restore (*to, *lastState);
    resyncState();
    if (onStateRestored) onStateRestored();
}

void UndoHistory::forget (const std::vector<Param*>& params)
{
    // Edits made before the removal stay their own steps. (Since 30.11. removing a channel is undoable itself: its
    // reset values belong to that step, see MainComponent. Kept for callers that drop values for good.)
    scan();
    commitPending();

    std::vector<bool> drop (tracked.size(), false);
    for (size_t i = 0; i < tracked.size(); ++i)
        drop[i] = std::find (params.begin(), params.end(), tracked[i]) != params.end();
    for (auto* stack : { &undoStack, &redoStack })
    {
        for (auto& step : *stack)
        {
            step.changes.erase (std::remove_if (step.changes.begin(), step.changes.end(), [&] (const Change& c) { return drop[c.index]; }), step.changes.end());
            step.edit.reset();   // edits of chains: the removed channel's may be among them, and they know no parameters
        }
        stack->erase (std::remove_if (stack->begin(), stack->end(), [] (const Step& s) { return s.empty(); }), stack->end());
    }
    resync();
}

void UndoHistory::scan()
{
    // The mixer's state (not parameters) changed: part of the open step.
    if (source.version)
        if (const auto v = source.version(); v != lastStateVersion)
        {
            lastStateVersion = v;
            stateDirty = true;
            lastChange = juce::Time::getMillisecondCounterHiRes();
        }
    // Nothing changed anywhere since the last pass: nothing to look at.
    const auto count = Param::changeCount();
    if (scannedValid && count == scannedAt) return;
    scannedAt = count;
    scannedValid = true;
    const double now = juce::Time::getMillisecondCounterHiRes();
    for (size_t i = 0; i < tracked.size(); ++i)
    {
        const auto v = tracked[i]->getVersion();
        if (v == versions[i]) continue;
        versions[i] = v;
        const float value = tracked[i]->get();
        if (value == values[i]) continue;
        if (tracked[i]->driven) { values[i] = value; continue; }   // turned by Studio Voice: its offset is the undo step

        if (! tracked[i]->isExternalChange()) // MIDI moves are not undo steps
        {
            bool known = false;
            for (auto& [idx, before] : pending)
                if (idx == i) { known = true; break; }
            if (! known) pending.emplace_back (i, values[i]);
            lastChange = now;
        }
        values[i] = value;
    }
}

void UndoHistory::commitPending()
{
    if (pending.empty() && ! stateDirty) return;
    Step step;
    for (auto& [i, before] : pending)
        if (before != values[i])            // a value that went back to where it was is no change
            step.changes.push_back ({ i, before, values[i] });
    pending.clear();
    if (stateDirty && source.capture)
    {
        stateDirty = false;
        auto now = source.capture();
        if (lastState != nullptr && now != nullptr && ! now->isEquivalentTo (lastState.get(), false))
        {
            step.stateBefore = lastState;
            step.stateAfter = now;
        }
        lastState = now;
    }
    if (step.empty()) return;

    undoStack.push_back (std::move (step));
    if (undoStack.size() > kMaxSteps) undoStack.erase (undoStack.begin());
    redoStack.clear();
}

void UndoHistory::timerCallback()
{
    scan();
    // Keep the step open while a mouse button is held (dragging a fader or an EQ point).
    if ((! pending.empty() || stateDirty)
        && juce::Time::getMillisecondCounterHiRes() - lastChange > 400.0
        && ! juce::ModifierKeys::currentModifiers.isAnyMouseButtonDown())
        commitPending();
}

void UndoHistory::beginEdit()
{
    scan();
    commitPending();
}

void UndoHistory::addEdit (Edit e)
{
    scan();
    pending.clear();   // what the edit changed itself
    resyncState();     // its state too: the edit undoes itself
    Step step;
    step.edit = std::make_shared<Edit> (std::move (e));
    undoStack.push_back (std::move (step));
    if (undoStack.size() > kMaxSteps) undoStack.erase (undoStack.begin());
    redoStack.clear();
}

void UndoHistory::apply (const Step& step, bool useBefore)
{
    if (step.edit != nullptr)
    {
        if (auto& f = useBefore ? step.edit->undo : step.edit->redo) f();
        scan();            // the values the edit set are its own, not a new step
        pending.clear();
        resyncState();
        if (onStateRestored) onStateRestored();
        return;
    }
    // The state first (it brings channels and effects back), then the values.
    restoreState (useBefore ? step.stateBefore : step.stateAfter);
    for (auto& c : step.changes)
    {
        auto& p = *tracked[c.index];
        p.set (useBefore ? c.before : c.after);
        values[c.index] = p.get();
        versions[c.index] = p.getVersion(); // our own change: do not record it as a new step
    }
    if (step.stateBefore != nullptr)
    {
        // Restoring the state set values itself (rack switches, reset effects): they are this step, not a new one.
        scan();
        pending.clear();
        stateDirty = false;
        if (source.version) lastStateVersion = source.version();
    }
}

juce::String UndoHistory::undo()
{
    scan();
    commitPending();
    if (undoStack.empty()) return {};
    auto step = std::move (undoStack.back());
    undoStack.pop_back();
    apply (step, true);
    const auto text = describe (step);
    redoStack.push_back (std::move (step));
    return text;
}

juce::String UndoHistory::redo()
{
    scan();
    if (! pending.empty()) { commitPending(); return {}; } // a new edit makes redo meaningless
    if (redoStack.empty()) return {};
    auto step = std::move (redoStack.back());
    redoStack.pop_back();
    apply (step, false);
    const auto text = describe (step);
    undoStack.push_back (std::move (step));
    return text;
}

juce::String UndoHistory::describe (const Step& step) const
{
    if (step.edit != nullptr) return step.edit->name;
    if (step.stateBefore != nullptr && step.stateAfter != nullptr)
    {
        const auto what = source.describe ? source.describe (*step.stateBefore, *step.stateAfter) : juce::String();
        return what.isNotEmpty() ? what : juce::String ("Change");
    }
    const auto& changes = step.changes;
    if (changes.empty()) return {};
    const auto& first = *tracked[changes.front().index];
    // SEL switches two buttons at once; name the one that was turned on.
    if (changes.size() == 2)
        for (auto& c : changes)
            if (tracked[c.index]->type == ParamType::Toggle && c.after >= 0.5f)
                return tracked[c.index]->name;
    if (changes.size() == 1) return first.name;
    return first.name + "  (+" + juce::String ((int) changes.size() - 1) + " more)";
}
} // namespace hydra
