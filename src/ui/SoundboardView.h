#pragma once
#include "Widgets.h"
#include "VBlank.h"

namespace hydra
{
/** Soundboard window (Tools > Soundboard, 2.12.; mockup A "pad grid" chosen by the user): pages of pads in a grid
    (any size up to 64 pads), the soundboard's output at the top, the selected pad's settings at the right (scrolls;
    rarely needed ones under ADVANCED), stop / volume / press mode at the bottom. A pad is a ParamControl of its
    trigger (sb.<n>.play): right-click = MIDI learn / keyboard shortcut like every control. Click an empty pad or
    drop audio files on pads to fill them; drag a pad to another place to move it (the others make room). */
class SoundboardView final : public juce::Component, public juce::FileDragAndDropTarget, public ShownTimer
{
public:
    explicit SoundboardView (UiContext&);
    ~SoundboardView() override;

    void paint (juce::Graphics&) override;
    void paintOverChildren (juce::Graphics&) override;
    void resized() override;
    bool keyPressed (const juce::KeyPress&) override;

    bool isInterestedInFileDrag (const juce::StringArray&) override;
    void fileDragMove (const juce::StringArray&, int x, int y) override;
    void fileDragExit (const juce::StringArray&) override;
    void filesDropped (const juce::StringArray&, int x, int y) override;

    /** Symbols a pad can show (id, name, SVG path in a 24 x 24 box). */
    struct Symbol { const char* id; const char* name; const char* path; };
    static const std::vector<Symbol>& symbols();
    static void drawSymbol (juce::Graphics&, const juce::String& id, juce::Rectangle<float>, juce::Colour, float stroke = 1.7f);
    /** The colours offered for pads; index 0 is the default. */
    static const std::vector<juce::Colour>& palette();
    static juce::Colour padColour (const SbPad&);
    /** "Ctrl + 1", "F14"; MIDI: "Note C1 · Ch 10", short = "C1" (the badge on a pad). */
    static juce::String keyText (const juce::KeyPress&);
    static juce::String midiText (const MidiMapping&, bool shortForm);

    class Pad;
    class Inspector;
    class Body;
    class PageTabs;
    class TriggerRow;
    class TrimWave;

    void select (int pad);
    int getSelected() const noexcept { return selected; }
    void chooseFile (int pad);
    void askClear (int pad);
    /** trimmed: what plays as WAV; else the file as it was added. */
    void exportSound (int pad, bool trimmed);
    void padMenu (int pad, juce::PopupMenu&);
    Pad* padAt (juce::Point<int> inView) const;
    UiContext& ctx;

    /** Waits for the next key press (or mouse button 3-5) in this window and makes it the pad's shortcut (Esc = cancel). */
    void captureShortcut (int pad);
    void cancelCapture();
    int capturingPad() const noexcept { return captureFor; }
    /** The main window's "Keyboard shortcut..." for a pad's trigger: captured here, this window stays in front.
        False if p is no pad trigger. */
    bool captureShortcutFor (Param& p);

private:
    void timerCallback() override;
    void rebuildPads();
    void rebuildOutputs();
    void assignKey (const juce::KeyPress&);
    juce::Rectangle<int> cellBounds (int cell) const;
    int cellAt (juce::Point<int>) const;   // nearest cell of the grid, -1 = outside
    int numCells() const noexcept { return juce::jmin (kSbPagePads, board.cols * board.rows); }

    // Moving a pad by drag and drop: the others glide out of the way, the pad follows the mouse as a picture.
    void startPadDrag (Pad&, juce::Point<int> mouseInView);
    void movePadDrag (juce::Point<int> mouseInView);
    void endPadDrag (bool commit);
    void layoutPads (bool animate);
    struct Drag { int from = -1, to = -1; juce::Image picture; juce::Point<int> grab, at; } drag;

    Soundboard& board;
    int selected = 0;
    int dropPad = -1;            // pad under a file drag
    int clipboard = -1;          // copied pad
    int captureFor = -1;         // pad waiting for its keyboard shortcut
    juce::Rectangle<int> outputLabel;
    std::unique_ptr<PageTabs> tabs;
    std::unique_ptr<ChoiceSegments> target;
    std::vector<std::unique_ptr<Toggle>> outs;
    std::unique_ptr<juce::Component> inputInfo;   // target = input channel: which inputs carry it / add one
    std::vector<std::unique_ptr<Pad>> pads;
    std::unique_ptr<Inspector> inspector;
    std::unique_ptr<Toggle> stopAll;
    std::unique_ptr<Fader> volume;
    std::unique_ptr<ChoiceSegments> pressMode;
    std::unique_ptr<juce::Component> gridButton;
    uint32_t seenLayout = 0, seenVersion = ~0u;
    float seenTarget = -1.0f;
    Param* seenArmed = nullptr;
    std::unique_ptr<juce::FileChooser> chooser;
    juce::Rectangle<int> gridRect;   // where the cells are (layout)
    int cellSize = 100, cellGap = 10;
};
} // namespace hydra
