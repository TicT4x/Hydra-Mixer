#include "FxUnits.h"

// EqGraph (the EQ curve, also in the EQ block) and the large EQ window (EqEditor).

namespace hydra
{
using namespace fxui;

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
} // namespace hydra
