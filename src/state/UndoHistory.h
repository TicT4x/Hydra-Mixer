#pragma once
#include "core/Params.h"

namespace hydra
{
/** Undo / redo (Ctrl+Z, Ctrl+Y / Ctrl+Shift+Z) for every stored parameter of every channel, independent
    of where the change came from in the UI (faders, knobs, EQ curve, typed values, shortcuts). Changes
    made by MIDI controllers are not recorded (Param::isExternalChange): the hardware position would
    no longer match after an undo.

    Runs on the message thread: watches the parameter versions (20 Hz) and groups changes into steps.
    A step ends when nothing changed for 0.4 s and no mouse button is held, so one fader drag = one step.

    Everything that is not a parameter (30.11., wish of the user: "every action with mouse and keyboard can be undone,
    also in future features, MIDI not") comes from a StateSource: a snapshot of the mixer (channels and whether they
    exist, names, devices, effect chains with racks and plugins, effect data, MIDI map, hotkeys, scenes) taken when its
    version changed. A step holds the snapshot before and after, next to its parameter changes; undo restores both.
    New features keep their state in that snapshot (Session::stateXml) and bump something stateVersion() watches:
    then they are undoable without more code. Edits that are more than values can still come in as an Edit with their
    own undo / redo (effects removed from a chain, 26.11.). */
class UndoHistory : private juce::Timer
{
public:
    explicit UndoHistory (ParamRegistry& registry);
    ~UndoHistory() override;

    bool canUndo() const noexcept { return ! undoStack.empty() || ! pending.empty(); }
    bool canRedo() const noexcept { return ! redoStack.empty() && pending.empty(); }

    /** Return a short description of what was changed ("IN 1 Fader", "... (+2 more)"), empty if nothing. */
    juce::String undo();
    juce::String redo();

    /** Forgets the history and takes the current values as the new starting point
        (after loading / importing a session). */
    void clear();

    /** The mixer's state that is not parameters (Session): its version (cheap, polled at 20 Hz), a snapshot, and how
        to go back to one (restore gets the snapshot to go to and the one that is current). */
    struct StateSource
    {
        std::function<uint64_t()> version;
        std::function<std::shared_ptr<juce::XmlElement>()> capture;
        std::function<void (const juce::XmlElement& target, const juce::XmlElement& current)> restore;
        std::function<juce::String (const juce::XmlElement& before, const juce::XmlElement& after)> describe;   // "Rename IN 1"
    };
    void setStateSource (StateSource);
    /** Called after an undo / redo changed the state (not only parameters): views rebuild what they show. */
    std::function<void()> onStateRestored;

    /** A channel was removed: its parameters were reset. Drops them from the history (an undo must not
        bring back values of a removed channel) and takes the reset values without recording a step. */
    void forget (const std::vector<Param*>& params);

    /** An edit that is more than parameter values. Call beginEdit() before making it (closes the open step), then
        addEdit() right after: the parameter changes the edit made itself (e.g. the reset settings of a removed
        effect) belong to it and do not become a step of their own. undo / redo restore those values themselves. */
    struct Edit
    {
        juce::String name;                  // "Remove Gate"
        std::function<void()> undo, redo;
    };
    void beginEdit();
    void addEdit (Edit);

    static constexpr size_t kMaxSteps = 200;

private:
    struct Change { size_t index; float before, after; };
    struct Step
    {
        std::vector<Change> changes;
        std::shared_ptr<Edit> edit;         // instead of changes
        std::shared_ptr<juce::XmlElement> stateBefore, stateAfter;   // the mixer's state (StateSource), if it changed
        bool empty() const noexcept { return changes.empty() && edit == nullptr && stateBefore == nullptr; }
    };

    void timerCallback() override;
    void scan();
    void commitPending();
    void apply (const Step&, bool useBefore);
    juce::String describe (const Step&) const;
    void resync();
    void resyncState();
    void restoreState (const std::shared_ptr<juce::XmlElement>& to);

    StateSource source;
    std::shared_ptr<juce::XmlElement> lastState;   // snapshot of the state as it is (after the last step)
    uint64_t lastStateVersion = 0;
    bool stateDirty = false;

    std::vector<Param*> tracked;           // stored parameters, fixed after construction
    std::vector<float> values;             // last known value per tracked parameter
    std::vector<uint32_t> versions;
    std::vector<std::pair<size_t, float>> pending; // parameter index, value before the open step
    std::vector<Step> undoStack, redoStack;
    double lastChange = 0;
    uint32_t scannedAt = 0;                // Param::changeCount() at the last scan
    bool scannedValid = false;
};
} // namespace hydra
