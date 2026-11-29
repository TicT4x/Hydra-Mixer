#pragma once
#include "Widgets.h"
#include "VBlank.h"

namespace juce::dsp { class FFT; }

namespace hydra
{
namespace eqmatch { struct State; class Panel; }

//==============================================================================
/** Interactive response curve of an 8-band parametric EQ (inputs and buses).
    Only bands that are switched on appear as points. Clicking an empty spot adds a band there,
    double-click or the right-click menu removes it. Every band has its own colour (theme::bandColour). */
class EqGraph final : public juce::Component, public ParamPoller::Client, public juce::SettableTooltipClient
{
public:
    /** large: dB scales at the sides, frequency labels below the plot (EQ window). */
    EqGraph (UiContext& c, ParamEq& eq, juce::Colour colour, bool large = false);
    ~EqGraph() override;
    void paint (juce::Graphics&) override;
    void resized() override;
    void pollParams() override;
    void mouseMove (const juce::MouseEvent&) override;
    void mouseExit (const juce::MouseEvent&) override;
    void mouseDown (const juce::MouseEvent&) override;
    void mouseDrag (const juce::MouseEvent&) override;
    void mouseUp (const juce::MouseEvent&) override { dragging = false; if (rangeHandle != 0) { rangeHandle = 0; repaint(); } }
    void mouseDoubleClick (const juce::MouseEvent&) override;
    void mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails&) override;

    int getSelectedBand() const noexcept { return selected; }
    void setSelectedBand (int b);
    std::function<void (int)> onBandSelected;

    /** Switches on the first unused band at freq / gain. Returns its index, or -1 if all are in use. */
    int addBand (float freqHz, float gainDb);
    /** Switches a band off and resets it to its defaults (its point disappears). */
    void removeBand (int k);

    /** Live spectrum behind the curve: dBFS values, one per kSpectrumStep pixels from the plot's left edge. */
    static constexpr int kSpectrumStep = 2;
    static constexpr float kSpecTopDb = 0.0f, kSpecBottomDb = -96.0f;
    void setSpectrum (const std::vector<float>& dbColumns);
    /** Grey spectrum of the signal before the EQ, drawn behind the coloured one (empty = none). */
    void setInputSpectrum (const std::vector<float>& dbColumns);
    juce::Rectangle<float> getPlotArea() const noexcept { return plot; }
    float freqToX (float f) const;
    float xToFreq (float x) const;

    /** Match mode of the EQ window: draws the captured spectra (at the current smoothing), the "into bands" preview and
        the two handles that limit the match's range. nullptr = not in match mode (what the match does is always shown). */
    void setMatch (eqmatch::State*);
    /** Left / right or mid / side: which side is shown and edited (0 = left / mid, 1 = right / side, 2 = both). */
    void setViewSide (int s) { if (s != viewSide) { viewSide = s; seen = 0; matchSeen = ~0ull; rebuildCurve(); rebuildMatch(); repaint(); } }
    int getViewSide() const noexcept { return viewSide; }

private:
    eqmatch::State* match = nullptr;
    int viewSide = 2;   // 0 = left / mid, 1 = right / side, 2 = both (L+R)
    int mainSide() const noexcept  { return viewSide == 2 ? 0 : viewSide; }
    int otherSide() const noexcept { return viewSide == 2 ? 1 : 1 - viewSide; }
    bool bothSides() const noexcept { return viewSide == 2; }
    juce::Path otherCurve, matchFill2;
    uint64_t matchSeen = 0;
    juce::Path matchSource, matchReference, matchFill, matchPreview;
    float matchSpecToY (float db) const;
    int rangeHandle = 0, rangeHover = 0;   // 1 = low, 2 = high handle
    int hitRange (juce::Point<float>) const;
    void rebuildMatch();
    void setRange (int handle, float x);
    static constexpr float kViewDb = 20.0f;   // EQ curve: +-20 dB over the plot height
    float dbToY (float db) const;
    float yToDb (float y) const;
    float specToY (float db) const;
    juce::Point<float> nodePos (int k) const;
    int hitBand (juce::Point<float> p) const;
    void rebuildCurve();
    float curveDbAt (float freqHz) const; // summed response of the bands in use
    void showBandMenu (int k);

    UiContext& ctx;
    ParamEq& eq;
    juce::Colour colour;
    bool large;
    juce::Rectangle<float> plot;
    juce::Path curve, spectrum, inputSpectrum;
    juce::Path spectrumPath (const std::vector<float>& cols) const;
    std::array<juce::Path, ParamEq::kBands> bandCurves;
    uint64_t seen = 0;
    int selected = 0, hovered = -1, justAdded = -1;
    int ghostBand = -1;            // hover over an empty spot: preview of the band a click would add
    juce::Point<float> ghostPos;
    void setGhost (int band, juce::Point<float> pos);
    juce::Rectangle<float> ghostBounds() const;
    double justAddedTime = 0.0;
    bool dragging = false;
    float dragStartQ = 1.0f;
};

//==============================================================================
/** Large EQ editor (own window): big curve with live spectrum plus the controls of the bands in use
    (and one "+ Add band" column while a band is free). */
class EqEditor final : public juce::Component
{
public:
    EqEditor (UiContext& c, int selectIndex, int instance = 0);
    ~EqEditor() override;
    void paint (juce::Graphics&) override;
    void resized() override;
    int getSelectIndex() const noexcept { return selectIndex; }
    int getInstance() const noexcept { return instance; }
    /** Match mode: the match panel instead of the bands (the MATCH button). */
    void showMatch (bool on) { setMatchShown (on); }

private:
    struct BandColumn;
    void selectBand (int b);
    /** Places the columns of the bands in use (rows as needed); called when a band is added or removed. */
    void layoutBands();
    void analyse (double timestamp);   // spectrum analyzer, once per display frame (max ~60 Hz)
    /** One analyzer: reads a ring into its history, FFT, one smoothed dB value per graph column. */
    struct Analyzer
    {
        std::vector<float> history, smoothed, columns, raw;
        int historyPos = 0;
    };
    bool runAnalyzer (Analyzer&, SpscAudioRing&, float dt);
    void setShowInput (bool);

    static constexpr int kFftOrder = 12, kFftSize = 1 << kFftOrder;

    UiContext& ctx;
    int selectIndex, instance;
    ParamEq& eq;
    juce::Colour colour;
    juce::String title;
    Toggle onToggle;
    EqGraph graph;
    Chip menu { "EQ  ...", theme::text };
    Chip matchChip { "MATCH", theme::text };
    std::unique_ptr<juce::Component> modeButton, sideSwitch;   // channel mode, side shown (Inspector.cpp)
    std::unique_ptr<Toggle> deltaToggle;
    uint32_t shownMode = ~0u;
    int viewSide = 2;
    void setViewSide (int);
    InfoButton info;
    std::vector<std::unique_ptr<BandColumn>> bands;
    eqmatch::State& matchState;
    std::unique_ptr<eqmatch::Panel> matchPanel;
    bool matchShown = false, preHeld = false;
    void setMatchShown (bool);
    void holdPre (bool);   // the pre-EQ tap runs (grey spectrum or a source capture)
    bool drainPre();       // reads the pre-EQ tap for a capture only

    SpectrumTap& tap;
    std::unique_ptr<juce::dsp::FFT> fft;
    std::vector<float> window, fftData;
    Analyzer after, before;   // after the EQ (coloured) / before it (grey, optional)
    juce::ToggleButton showInput { "Show input" };
    bool inputShown = false;
    juce::AudioBuffer<float> readBuf { 2, 2048 };
    double lastFrame = 0.0;
    VBlank vblank { this, [this] (double t) { analyse (t); } };
    LayoutAnimator animator { *this, 0.07 };   // the bands rearrange smoothly when the window size changes
};

/** The window of an input's Stems effect (Inspector uses it; the screenshot tool renders it offscreen). */
std::unique_ptr<juce::Component> makeStemsPanel (UiContext&, ChannelFx&);
/** The Utility / Transpose windows (HydraShots). */
std::unique_ptr<juce::Component> makeUtilityPanel (UiContext&, UtilityFx&);
std::unique_ptr<juce::Component> makeTransposePanel (UiContext&, ChannelFx&);
std::unique_ptr<juce::Component> makeCompPanel (UiContext&, CompFx&);
std::unique_ptr<juce::Component> makeSidechainPanel (UiContext&, int channel, SidechainFx&);
/** The Reverb window (for HydraShots). */
std::unique_ptr<juce::Component> makeReverbPanel (UiContext&, ReverbFx&);
/** The De-Esser window (for HydraShots). */
std::unique_ptr<juce::Component> makeDeEsserPanel (UiContext&, DeEsserFx&);
/** The Saturation window with its live pictures (for HydraShots). */
std::unique_ptr<juce::Component> makeSaturationPanel (UiContext&, SaturationFx&);
/** The effect chain of a channel as in the inspector (the recorder window shows it for its tracks). */
std::unique_ptr<juce::Component> makeFxRack (UiContext&, int channel, std::function<void()> scanPlugins);
void updateFxRackMeters (juce::Component* rack);
/** Picture of the block an entry of the effect browser becomes (fxdrag description), as it looks in the chain;
    pixels = logical size x pixelScale. logicalWidth: its width in the chain. Null if it cannot be drawn. */
juce::Image renderFxBlock (UiContext&, const juce::var& drag, float pixelScale, int& logicalWidth);

//==============================================================================
/** Bottom panel showing the details of the selected input, bus or the recorder. */
class Inspector final : public juce::Component
{
public:
    explicit Inspector (UiContext& c);
    ~Inspector() override;
    void showChannel (int selectIndex);
    /** Rebuilds the shown channel (after loading other settings). */
    void reload() { const int c = current; current = -1; showChannel (c); }
    void paint (juce::Graphics&) override;
    void resized() override;
    void updateMeters();

    std::function<void()> onScanRequested;

private:
    juce::String shownName() const;
    void layoutHeader();   // bypass switch right after the channel name
    int codeWidth() const; // width of the channel's code ("IN 3") with the gap to its name
    int channelIdle() const;  // the engine skips the shown chain: 1 channel not heard, 2 its device is not connected

    UiContext& ctx;
    int current = -1;
    std::unique_ptr<juce::Component> content;
    std::unique_ptr<Toggle> bypass, post;   // header: bypass the chain / PRE-POST fader
    int idleShown = 0;      // channelIdle() as drawn
};
} // namespace hydra
