#include "FxUnits.h"

// The recorder in the inspector (compact view; the full view is RecorderWindow).

namespace hydra::fxui
{
namespace
{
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

std::unique_ptr<juce::Component> makeRecorderDetail (UiContext& c) { return std::make_unique<RecorderDetail> (c); }
void updateRecorderDetailMeters (juce::Component* c)
{
    if (auto* d = dynamic_cast<RecorderDetail*> (c)) d->updateMeters();
}
} // namespace hydra::fxui
