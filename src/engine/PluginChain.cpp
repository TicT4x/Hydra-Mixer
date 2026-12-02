#include "PluginChain.h"

namespace hydra
{
//==============================================================================
PluginHost::PluginHost()
{
    juce::addDefaultFormatsToManager (formats);

    if (auto xml = juce::XmlDocument::parse (listFile()))
    {
        if (auto* list = xml->getChildByName ("KNOWNPLUGINS"))
            known.recreateFromXml (*list);
        if (auto* paths = xml->getChildByName ("PATHS"))
            searchPaths.addTokens (paths->getAllSubText(), ";", {});
    }

    if (searchPaths.isEmpty())
        searchPaths.add (juce::File::getSpecialLocation (juce::File::globalApplicationsDirectory)
                             .getChildFile ("Common Files").getChildFile ("VST3").getFullPathName());
    searchPaths.removeEmptyStrings();
}

PluginHost::~PluginHost() { saveList(); }

juce::StringArray PluginHost::getSearchPaths() const { return searchPaths; }

void PluginHost::setSearchPaths (const juce::StringArray& paths)
{
    searchPaths = paths;
    searchPaths.removeEmptyStrings();
    searchPaths.removeDuplicates (true);
    saveList();
}

void PluginHost::saveList()
{
    juce::XmlElement root ("HYDRAPLUGINS");
    {
        const juce::ScopedLock sl (listLock);
        if (auto list = known.createXml())
        {
            list->setTagName ("KNOWNPLUGINS");
            root.addChildElement (list.release());
        }
    }
    root.createNewChildElement ("PATHS")->addTextElement (searchPaths.joinIntoString (";"));
    root.writeTo (listFile());
}

void PluginHost::scan (std::function<void (float, const juce::String&)> progress, std::atomic<bool>& cancel)
{
    juce::FileSearchPath path;
    for (auto& p : searchPaths)
        path.add (juce::File (p));

    for (int f = 0; f < formats.getNumFormats(); ++f)
    {
        auto* format = formats.getFormat (f);
        juce::PluginDirectoryScanner scanner (known, *format, path, true, pedalFile(), false);
        juce::String name;
        for (;;)
        {
            if (cancel.load()) return;
            progress (scanner.getProgress(), scanner.getNextPluginFileThatWillBeScanned());
            const juce::ScopedLock sl (listLock);
            if (! scanner.scanNextFile (true, name))
                break;
        }
    }
    progress (1.0f, {});
    saveList();
}

std::unique_ptr<juce::AudioPluginInstance> PluginHost::create (const juce::PluginDescription& d,
                                                               double sr, int block, juce::String& error)
{
    return formats.createPluginInstance (d, sr, block, error);
}

//==============================================================================
namespace
{
const char* const kFxIds[]   = { "denoiser", "eq", "gate", "comp", "correction", "limiter", "utility", "stems", "transpose", "hpcorr",
                               "voice", "saturation", "sidechain", "reverb", "deesser" };
const char* const kFxNames[] = { "Denoiser", "Equalizer", "Gate", "Compressor", "Speaker Correction", "Limiter", "Utility", "Stem Separator", "Transpose",
                               "Headphone Correction", "Studio Voice", "Saturation", "Sidechain EQ", "Reverb", "De-Esser" };
} // namespace

juce::String fxId (Fx f)   { return f == Fx::plugin ? juce::String ("plugin") : juce::String (kFxIds[(int) f]); }
juce::String fxName (Fx f) { return f == Fx::plugin ? juce::String ("Plugin") : juce::String (kFxNames[(int) f]); }
Fx fxFromId (const juce::String& id)
{
    for (int i = 0; i < (int) Fx::numBuiltins; ++i)
        if (id == kFxIds[i]) return (Fx) i;
    if (id == "phase") return Fx::utility;   // the phase block became part of Utility (10.11.)
    // "matcheq" (Match EQ block, 13.11.) is gone: Match is part of the EQ now; such a slot is dropped.
    return Fx::plugin;
}

//==============================================================================
void PluginChain::tidyRacks() noexcept
{
    // A rack is always one piece. Loose blocks that land between two blocks of the same rack join it (inserted into
    // the rack); a rack in several pieces keeps its longest one, the blocks of the others leave it.
    const int n = (int) slots.size();
    auto runEnd = [this, n] (int i) { int j = i; while (j + 1 < n && slots[(size_t) (j + 1)]->rack == slots[(size_t) i]->rack) ++j; return j; };
    for (int i = 0; i < n;)
    {
        const int j = runEnd (i);
        if (slots[(size_t) i]->rack < 0 && i > 0 && j + 1 < n)
        {
            const int r = slots[(size_t) (i - 1)]->rack;
            if (r >= 0 && slots[(size_t) (j + 1)]->rack == r)
                for (int k = i; k <= j; ++k) slots[(size_t) k]->rack = r;
        }
        i = j + 1;
    }
    for (int r = 0; r < kRacks; ++r)
    {
        int bestStart = -1, bestLen = 0;
        for (int i = 0; i < n;)
        {
            const int j = runEnd (i);
            if (slots[(size_t) i]->rack == r && j - i + 1 > bestLen) { bestStart = i; bestLen = j - i + 1; }
            i = j + 1;
        }
        for (int i = 0; i < n; ++i)
            if (slots[(size_t) i]->rack == r && (i < bestStart || i >= bestStart + bestLen))
            {
                slots[(size_t) i]->rack = -1;
                slots[(size_t) i]->links.clear();
            }
    }
    // Studio Voice heads its rack: blocks that land in front of it are not part of it.
    for (int i = 0; i < n; ++i)
        if (slots[(size_t) i]->builtin == Fx::voice && slots[(size_t) i]->rack >= 0)
            for (int k = i - 1; k >= 0 && slots[(size_t) k]->rack == slots[(size_t) i]->rack; --k)
                slots[(size_t) k]->rack = -1;
    for (auto& s : slots)
        if (s->rack < 0 && ! s->links.empty()) s->links.clear();
}

bool PluginChain::isVoiceRack (int r) const noexcept
{
    const auto range = rackRange (r);
    auto* s = getSlot (range.getStart());
    return s != nullptr && s->builtin == Fx::voice;
}

Param* PluginChain::switchFor (PluginSlot& s, bool* fresh)
{
    if (fresh != nullptr) *fresh = false;
    if (! s.isPlugin()) return nullptr;
    if (juce::isPositiveAndBelow (s.onSwitch, kPluginSwitches)) return pluginOn[(size_t) s.onSwitch];
    for (int k = 0; k < kPluginSwitches; ++k)
    {
        if (pluginOn[(size_t) k] == nullptr) continue;
        bool used = false;
        for (auto& o : slots) used |= o->onSwitch == k;
        if (used) continue;
        auto* p = pluginOn[(size_t) k];
        s.onSwitch = k;
        p->set (s.bypassed.load() ? 0.0f : 1.0f, true);
        s.onSeen = p->getVersion();
        if (fresh != nullptr) *fresh = true;
        return p;
    }
    return nullptr;
}

void PluginChain::tidySwitches() noexcept
{
    // Each switch belongs to one plugin of the chain (a pasted copy does not take the original's).
    std::array<bool, kPluginSwitches> taken {};
    for (auto& s : slots)
    {
        if (! s->isPlugin() || ! juce::isPositiveAndBelow (s->onSwitch, kPluginSwitches) || taken[(size_t) s->onSwitch])
        {
            s->onSwitch = -1;
            continue;
        }
        taken[(size_t) s->onSwitch] = true;
    }
}

void PluginChain::readSwitch (PluginSlot& s, const juce::XmlElement& e)
{
    const int k = e.getIntAttribute ("onSwitch", -1);
    s.onSwitch = juce::isPositiveAndBelow (k, kPluginSwitches) && pluginOn[(size_t) k] != nullptr ? k : -1;
    if (s.onSwitch >= 0)
    {
        // The parameter follows the slot (Engine::syncPluginSwitches sees it differ and sets it).
        s.onSeen = pluginOn[(size_t) s.onSwitch]->getVersion();
    }
}

void PluginChain::changed() noexcept
{
    tidyRacks();
    tidySwitches();
    uint64_t mask = 0;
    bool instrument = false;
    for (auto& s : slots)
    {
        if (! s->isPlugin()) mask |= (uint64_t) 1 << ((int) s->builtin * kFxInstances + s->fxInstance);
        else instrument |= s->instrument;
    }
    builtinMask.store (mask, std::memory_order_relaxed);
    instrumentIn.store (instrument, std::memory_order_relaxed);
    version.fetch_add (1, std::memory_order_relaxed);
}

int PluginChain::indexOf (Fx f, int k) const noexcept
{
    for (size_t i = 0; i < slots.size(); ++i)
        if (slots[i]->builtin == f && slots[i]->fxInstance == k) return (int) i;
    return -1;
}

int PluginChain::numPlugins() const noexcept
{
    int n = 0;
    for (auto& s : slots) n += s->isPlugin() ? 1 : 0;
    return n;
}

void PluginChain::preparePlugin (juce::AudioPluginInstance& p)
{
    // Prefer a plain stereo in / stereo out layout, disable sidechains. Instruments (no audio input, e.g. a drum
    // sampler with many outputs): no input, only the main stereo output (the mix of all their outputs).
    const bool instrument = p.getPluginDescription().isInstrument || p.getBusCount (true) == 0;
    juce::AudioProcessor::BusesLayout stereo;
    for (int i = 0; i < p.getBusCount (true); ++i)
        stereo.inputBuses.add (i == 0 && ! instrument ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::disabled());
    for (int i = 0; i < p.getBusCount (false); ++i)
        stereo.outputBuses.add (i == 0 ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::disabled());
    if (p.checkBusesLayoutSupported (stereo))
        p.setBusesLayout (stereo);
    else if (instrument)
    {
        // Some instruments want their extra outputs on; then at least the main one is stereo.
        auto layout = p.getBusesLayout();
        if (! layout.outputBuses.isEmpty())
        {
            layout.outputBuses.getReference (0) = juce::AudioChannelSet::stereo();
            if (p.checkBusesLayoutSupported (layout)) p.setBusesLayout (layout);
        }
    }

    p.setNonRealtime (false);
    p.setProcessingPrecision (juce::AudioProcessor::singlePrecision);
    p.prepareToPlay (sr, block);
}

void PluginChain::prepare (double sampleRate, int maxBlock)
{
    const juce::SpinLock::ScopedLockType sl (lock);
    sr = sampleRate;
    block = maxBlock;

    int maxCh = 2;
    for (auto& s : slots)
    {
        if (! s->isPlugin()) continue;
        if (prepared) s->instance->releaseResources();
        preparePlugin (*s->instance);
        maxCh = juce::jmax (maxCh, s->instance->getTotalNumInputChannels(), s->instance->getTotalNumOutputChannels());
    }

    work.setSize (juce::jmax (8, maxCh), maxBlock, false, true, false);
    workChannels = work.getNumChannels();
    workSamples = maxBlock;
    midi.ensureSize ((size_t) kMidiBytes);
    midiIn.ensureSize ((size_t) kMidiBytes);
    prepared = true;
}

void PluginChain::release()
{
    const juce::SpinLock::ScopedLockType sl (lock);
    if (prepared)
        for (auto& s : slots)
            if (s->isPlugin()) s->instance->releaseResources();
    prepared = false;
}

void PluginChain::processPlugin (PluginSlot& s, float* l, float* r, int n, bool timed) noexcept
{
    if (s.bypassed.load (std::memory_order_relaxed))
        return;

    auto& p = *s.instance;
    const int ins = p.getTotalNumInputChannels();
    const int outs = p.getTotalNumOutputChannels();
    const int chans = juce::jmax (ins, outs, 1);
    if (chans > workChannels || n > workSamples)
        return; // layout changed behind our back; skip rather than allocate

    // The plugin gets work itself, sized to chans x n inside its capacity (no allocation). A buffer that refers to
    // work's channels would malloc its pointer list from 32 channels on (29.11.: SSD 5.5 has 48 outputs).
    work.setSize (chans, n, false, false, true);
    auto& buf = work;
    if (ins == 0)
        buf.clear();   // an instrument: makes the sound itself (whatever came before it in the chain is replaced)
    else if (ins == 1)
    {
        float* d = buf.getWritePointer (0);
        for (int i = 0; i < n; ++i) d[i] = 0.5f * (l[i] + r[i]);
    }
    else
    {
        buf.copyFrom (0, 0, l, n);
        if (chans > 1) buf.copyFrom (1, 0, r, n);
    }
    for (int c = juce::jmax (2, ins); c < chans; ++c)
        buf.clear (c, 0, n);

    midi.clear();
    if (s.takesMidi && ! midiIn.isEmpty() && midiIn.data.size() <= kMidiBytes)
        midi.addEvents (midiIn, 0, n, 0);
    const auto t0 = timed ? juce::Time::getHighResolutionTicks() : 0;
    p.processBlock (buf, midi);
    if (timed)
        s.dspTicks.store (s.dspTicks.load (std::memory_order_relaxed) + (uint64_t) juce::jmax ((juce::int64) 0, juce::Time::getHighResolutionTicks() - t0),
                          std::memory_order_relaxed);

    std::memcpy (l, buf.getReadPointer (0), (size_t) n * sizeof (float));
    std::memcpy (r, buf.getReadPointer (outs > 1 ? 1 : 0), (size_t) n * sizeof (float));
}

void PluginChain::add (std::unique_ptr<juce::AudioPluginInstance> p, const juce::PluginDescription& d, int index)
{
    auto slot = std::make_unique<PluginSlot>();
    preparePlugin (*p);
    slot->instance = std::move (p);
    slot->description = d;
    slot->takesMidi = slot->instance->acceptsMidi() || d.isInstrument;
    slot->instrument = d.isInstrument || slot->instance->getTotalNumInputChannels() == 0;
    slot->watch();

    const int chans = juce::jmax (8, slot->instance->getTotalNumInputChannels(), slot->instance->getTotalNumOutputChannels());
    juce::AudioBuffer<float> bigger;
    if (chans > workChannels || workSamples < block)   // never smaller than what the chain already needs
        bigger.setSize (juce::jmax (chans, workChannels), block, false, true, false);

    const juce::SpinLock::ScopedLockType sl (lock);
    if (bigger.getNumChannels() > 0)
    {
        std::swap (work, bigger);
        workChannels = work.getNumChannels();   // the new one, at full size
        workSamples = block;
    }
    slots.insert (juce::isPositiveAndBelow (index, (int) slots.size()) ? slots.begin() + index : slots.end(), std::move (slot));
    changed();
}

void PluginChain::addBuiltin (Fx f, int k, int index)
{
    if (f == Fx::plugin || ! juce::isPositiveAndBelow (k, kFxInstances) || indexOf (f, k) >= 0) return;
    auto slot = std::make_unique<PluginSlot>();
    slot->builtin = f;
    slot->fxInstance = k;
    const juce::SpinLock::ScopedLockType sl (lock);
    slots.insert (juce::isPositiveAndBelow (index, (int) slots.size()) ? slots.begin() + index : slots.end(), std::move (slot));
    changed();
}

void PluginChain::remove (int index)
{
    std::unique_ptr<PluginSlot> dead;
    {
        const juce::SpinLock::ScopedLockType sl (lock);
        if (! juce::isPositiveAndBelow (index, (int) slots.size())) return;
        dead = std::move (slots[(size_t) index]);
        slots.erase (slots.begin() + index);
        changed();
    }
    dead->editorWindow.reset();
    if (dead->instance != nullptr) dead->instance->releaseResources();
}

void PluginChain::move (int from, int to)
{
    const juce::SpinLock::ScopedLockType sl (lock);
    if (! juce::isPositiveAndBelow (from, (int) slots.size()) || ! juce::isPositiveAndBelow (to, (int) slots.size()))
        return;
    auto s = std::move (slots[(size_t) from]);
    slots.erase (slots.begin() + from);
    slots.insert (slots.begin() + to, std::move (s));
    changed();
}

//==============================================================================
bool PluginChain::rackInUse (int r) const noexcept
{
    for (auto& s : slots) if (s->rack == r) return true;
    return false;
}

int PluginChain::freeRack() const noexcept
{
    for (int r = 0; r < kRacks; ++r) if (! rackInUse (r)) return r;
    return -1;
}

juce::Range<int> PluginChain::rackRange (int r) const noexcept
{
    int first = -1, last = -1;
    for (int i = 0; i < (int) slots.size(); ++i)
        if (slots[(size_t) i]->rack == r) { if (first < 0) first = i; last = i; }
    return { first, last };
}

int PluginChain::groupIntoRack (std::vector<int> idx, const juce::String& name)
{
    std::sort (idx.begin(), idx.end());
    idx.erase (std::unique (idx.begin(), idx.end()), idx.end());
    idx.erase (std::remove_if (idx.begin(), idx.end(), [this] (int i) { return ! juce::isPositiveAndBelow (i, (int) slots.size()); }), idx.end());
    if (idx.empty()) return -1;
    const int r = freeRack();
    if (r < 0) return -1;
    racks[(size_t) r] = {};
    racks[(size_t) r].name = name;
    if (rackOn[(size_t) r] != nullptr) rackOn[(size_t) r]->reset();
    for (auto* m : rackMacro[(size_t) r]) if (m != nullptr) m->reset();
    const juce::SpinLock::ScopedLockType sl (lock);
    std::vector<std::unique_ptr<PluginSlot>> moved;
    for (auto it = idx.rbegin(); it != idx.rend(); ++it)
    {
        moved.insert (moved.begin(), std::move (slots[(size_t) *it]));
        slots.erase (slots.begin() + *it);
    }
    for (auto& m : moved) { m->rack = r; m->links.clear(); }
    slots.insert (slots.begin() + idx.front(), std::make_move_iterator (moved.begin()), std::make_move_iterator (moved.end()));
    changed();
    return r;
}

void PluginChain::ungroup (int r)
{
    if (! juce::isPositiveAndBelow (r, kRacks)) return;
    {
        const juce::SpinLock::ScopedLockType sl (lock);
        for (auto& s : slots)
            if (s->rack == r) { s->rack = -1; s->links.clear(); }
        changed();
    }
    racks[(size_t) r] = {};
    if (rackOn[(size_t) r] != nullptr) rackOn[(size_t) r]->reset();
    for (auto* m : rackMacro[(size_t) r]) if (m != nullptr) m->reset();
}

void PluginChain::setRack (int i, int r)
{
    const juce::SpinLock::ScopedLockType sl (lock);
    if (! juce::isPositiveAndBelow (i, (int) slots.size())) return;
    auto& s = *slots[(size_t) i];
    if (s.rack != r) { s.rack = juce::isPositiveAndBelow (r, kRacks) ? r : -1; s.links.clear(); }
    changed();
}

void PluginChain::moveRange (int from, int count, int to)
{
    const juce::SpinLock::ScopedLockType sl (lock);
    const int n = (int) slots.size();
    if (count <= 0 || from < 0 || from + count > n) return;
    std::vector<std::unique_ptr<PluginSlot>> moved (std::make_move_iterator (slots.begin() + from), std::make_move_iterator (slots.begin() + from + count));
    slots.erase (slots.begin() + from, slots.begin() + from + count);
    to = juce::jlimit (0, (int) slots.size(), to);
    slots.insert (slots.begin() + to, std::make_move_iterator (moved.begin()), std::make_move_iterator (moved.end()));
    changed();
}

void PluginChain::move (int from, int to, int r)
{
    const juce::SpinLock::ScopedLockType sl (lock);
    if (! juce::isPositiveAndBelow (from, (int) slots.size()) || ! juce::isPositiveAndBelow (to, (int) slots.size()))
        return;
    auto s = std::move (slots[(size_t) from]);
    slots.erase (slots.begin() + from);
    if (s->rack != r) { s->rack = juce::isPositiveAndBelow (r, kRacks) ? r : -1; s->links.clear(); }
    slots.insert (slots.begin() + to, std::move (s));
    changed();
}

std::unique_ptr<juce::XmlElement> PluginChain::rackToXml (int r) const
{
    if (! juce::isPositiveAndBelow (r, kRacks)) return nullptr;
    const auto& info = racks[(size_t) r];
    auto x = std::make_unique<juce::XmlElement> ("RACK");
    x->setAttribute ("index", r);
    x->setAttribute ("name", info.name);
    if (info.folded) x->setAttribute ("folded", true);
    if (! info.showMacros) x->setAttribute ("macros", false);
    if (rackOn[(size_t) r] != nullptr) x->setAttribute ("on", rackOn[(size_t) r]->isOn());
    for (int m = 0; m < kMacros; ++m)
    {
        if (auto* p = rackMacro[(size_t) r][(size_t) m]; p != nullptr && p->get() != p->defaultValue) x->setAttribute ("m" + juce::String (m + 1), (double) p->get());
        if (info.macroNames[(size_t) m].isNotEmpty()) x->setAttribute ("n" + juce::String (m + 1), info.macroNames[(size_t) m]);
    }
    return x;
}

void PluginChain::rackFromXml (int r, const juce::XmlElement& x)
{
    if (! juce::isPositiveAndBelow (r, kRacks)) return;
    auto& info = racks[(size_t) r];
    info = {};
    info.name = x.getStringAttribute ("name", "Rack");
    info.folded = x.getBoolAttribute ("folded");
    info.showMacros = x.getBoolAttribute ("macros", true);
    if (auto* on = rackOn[(size_t) r]) on->set (x.getBoolAttribute ("on", true) ? 1.0f : 0.0f);
    for (int m = 0; m < kMacros; ++m)
    {
        info.macroNames[(size_t) m] = x.getStringAttribute ("n" + juce::String (m + 1));
        if (auto* p = rackMacro[(size_t) r][(size_t) m]) p->set ((float) x.getDoubleAttribute ("m" + juce::String (m + 1), p->defaultValue));
    }
}

void PluginChain::slotRackFromXml (int i, const juce::XmlElement& e, const std::array<int, kRacks>& rackMap)
{
    const int from = e.getIntAttribute ("rack", -1);
    const int r = juce::isPositiveAndBelow (from, kRacks) ? rackMap[(size_t) from] : -1;
    const juce::SpinLock::ScopedLockType sl (lock);
    if (! juce::isPositiveAndBelow (i, (int) slots.size())) return;
    auto& s = *slots[(size_t) i];
    s.rack = juce::isPositiveAndBelow (r, kRacks) ? r : -1;
    s.links.clear();
    if (s.rack >= 0)
        for (auto* l : e.getChildWithTagNameIterator ("LINK"))
            s.links.push_back ({ juce::jlimit (0, kMacros - 1, l->getIntAttribute ("macro")), l->getStringAttribute ("key"),
                                 (float) juce::jlimit (0.0, 1.0, l->getDoubleAttribute ("lo", 0.0)), (float) juce::jlimit (0.0, 1.0, l->getDoubleAttribute ("hi", 1.0)) });
    changed();
}

std::vector<std::unique_ptr<PluginSlot>> PluginChain::takeAll()
{
    std::vector<std::unique_ptr<PluginSlot>> out;
    const juce::SpinLock::ScopedLockType sl (lock);
    std::swap (out, slots);
    changed();
    return out;
}

void PluginChain::putAll (std::vector<std::unique_ptr<PluginSlot>> plugins)
{
    int chans = 8;
    for (auto& s : plugins)
        if (s->isPlugin())
            chans = juce::jmax (chans, s->instance->getTotalNumInputChannels(), s->instance->getTotalNumOutputChannels());
    juce::AudioBuffer<float> bigger;
    if (chans > workChannels || workSamples < block)   // never smaller than what the chain already needs
        bigger.setSize (juce::jmax (chans, workChannels), block, false, true, false);

    const juce::SpinLock::ScopedLockType sl (lock);
    if (bigger.getNumChannels() > 0)
    {
        std::swap (work, bigger);
        workChannels = work.getNumChannels();   // the new one, at full size
        workSamples = block;
    }
    for (auto& s : plugins)
        slots.push_back (std::move (s));
    changed();
}

void PluginChain::clear()
{
    while (! slots.empty())
        remove ((int) slots.size() - 1);
}

int PluginChain::getTotalLatency() const
{
    int total = 0;
    for (auto& s : slots)
        if (s->isPlugin() && ! s->bypassed) total += s->instance->getLatencySamples();
    return total;
}

std::unique_ptr<juce::XmlElement> PluginChain::slotToXml (int index) const
{
    auto* s = getSlot (index);
    if (s == nullptr) return nullptr;
    auto e = std::make_unique<juce::XmlElement> ("SLOT");
    if (! s->isPlugin())
    {
        e->setAttribute ("builtin", fxId (s->builtin));
        if (s->fxInstance > 0) e->setAttribute ("instance", s->fxInstance);
    }
    else
    {
        e->setAttribute ("bypass", s->bypassed.load());
        if (s->onSwitch >= 0) e->setAttribute ("onSwitch", s->onSwitch);
        e->setAttribute ("uid", (int) s->uid);   // undo finds the instance by it (a new one gets a new uid)
        if (auto d = s->description.createXml())
            e->addChildElement (d.release());
        juce::MemoryBlock state;
        s->instance->getStateInformation (state);
        e->createNewChildElement ("STATE")->addTextElement (state.toBase64Encoding());
    }
    if (s->rack >= 0)
    {
        e->setAttribute ("rack", s->rack);
        for (auto& l : s->links)
        {
            auto* x = e->createNewChildElement ("LINK");
            x->setAttribute ("macro", l.macro);
            x->setAttribute ("key", l.key);
            x->setAttribute ("lo", (double) l.lo);
            x->setAttribute ("hi", (double) l.hi);
        }
    }
    return e;
}

std::unique_ptr<juce::XmlElement> PluginChain::toXml() const
{
    auto xml = std::make_unique<juce::XmlElement> ("CHAIN");
    for (int i = 0; i < size(); ++i)
        xml->addChildElement (slotToXml (i).release());
    for (int r = 0; r < kRacks; ++r)
        if (rackInUse (r)) xml->addChildElement (rackToXml (r).release());
    return xml;
}

bool PluginChain::insertPluginFromXml (const juce::XmlElement& e, PluginHost& host, int index)
{
    juce::PluginDescription d;
    auto* de = e.getChildByName ("PLUGIN");
    if (de == nullptr || ! d.loadFromXml (*de))
        return false;

    juce::String err;
    auto inst = host.create (d, sr, block, err);
    if (inst == nullptr)
        return false;

    if (auto* st = e.getChildByName ("STATE"))
    {
        juce::MemoryBlock state;
        if (state.fromBase64Encoding (st->getAllSubText()))
            inst->setStateInformation (state.getData(), (int) state.getSize());
    }

    const int at = juce::isPositiveAndBelow (index, size()) ? index : size();
    add (std::move (inst), d, at);
    slots[(size_t) at]->bypassed = e.getBoolAttribute ("bypass");
    return true;
}

void PluginChain::restoreFromXml (const juce::XmlElement& xml, PluginHost& host, std::map<uint32_t, std::unique_ptr<PluginSlot>>& pool)
{
    // What is in the chain now goes into the pool first (the caller did this for chains it restores together).
    for (auto& old : takeAll())
        if (old->isPlugin()) pool[old->uid] = std::move (old);
    std::vector<std::unique_ptr<PluginSlot>> list;
    std::vector<const juce::XmlElement*> from;
    for (auto* e : xml.getChildWithTagNameIterator ("SLOT"))
    {
        std::unique_ptr<PluginSlot> slot;
        if (e->hasAttribute ("builtin"))
        {
            const auto f = fxFromId (e->getStringAttribute ("builtin"));
            if (f == Fx::plugin) continue;
            slot = std::make_unique<PluginSlot>();
            slot->builtin = f;
            slot->fxInstance = juce::jlimit (0, kFxInstances - 1, e->getIntAttribute ("instance", 0));
        }
        else if (auto it = pool.find ((uint32_t) e->getIntAttribute ("uid", 0)); it != pool.end())
        {
            slot = std::move (it->second);
            pool.erase (it);
        }
        else
        {
            juce::PluginDescription d;
            auto* de = e->getChildByName ("PLUGIN");
            if (de == nullptr || ! d.loadFromXml (*de)) continue;
            juce::String err;
            auto inst = host.create (d, sr, block, err);
            if (inst == nullptr) continue;
            if (auto* st = e->getChildByName ("STATE"))
            {
                juce::MemoryBlock state;
                if (state.fromBase64Encoding (st->getAllSubText())) inst->setStateInformation (state.getData(), (int) state.getSize());
            }
            preparePlugin (*inst);
            slot = std::make_unique<PluginSlot>();
            slot->instance = std::move (inst);
            slot->description = d;
            slot->takesMidi = slot->instance->acceptsMidi() || d.isInstrument;
            slot->instrument = d.isInstrument || slot->instance->getTotalNumInputChannels() == 0;
            if (const int uid = e->getIntAttribute ("uid", 0); uid > 0) slot->uid = (uint32_t) uid;
            slot->watch();
        }
        if (slot->isPlugin() && ! e->hasAttribute ("builtin"))
            if (auto* st = e->getChildByName ("STATE"); st != nullptr && slot->instance != nullptr)
            {
                // The same instance: only its state goes back if it differs (an edit in the plugin's window).
                juce::MemoryBlock now, want;
                slot->instance->getStateInformation (now);
                if (want.fromBase64Encoding (st->getAllSubText()) && want != now)
                    slot->instance->setStateInformation (want.getData(), (int) want.getSize());
            }
        if (slot->isPlugin()) { slot->bypassed = e->getBoolAttribute ("bypass"); readSwitch (*slot, *e); }
        slot->rack = -1;
        slot->links.clear();
        list.push_back (std::move (slot));
        from.push_back (e);
    }
    std::array<int, kRacks> same {};
    for (int r = 0; r < kRacks; ++r) { same[(size_t) r] = r; racks[(size_t) r] = {}; }
    putAll (std::move (list));
    for (int i = 0; i < (int) from.size(); ++i)
        if (from[(size_t) i]->hasAttribute ("rack")) slotRackFromXml (i, *from[(size_t) i], same);
    for (auto* x : xml.getChildWithTagNameIterator ("RACK"))
        rackFromXml (x->getIntAttribute ("index", -1), *x);
    touch();
}

void PluginChain::fromXml (const juce::XmlElement& xml, PluginHost& host)
{
    clear();
    std::array<int, kRacks> same {};
    for (int r = 0; r < kRacks; ++r)
    {
        same[(size_t) r] = r;
        racks[(size_t) r] = {};
        if (rackOn[(size_t) r] != nullptr) rackOn[(size_t) r]->reset();
        for (auto* m : rackMacro[(size_t) r]) if (m != nullptr) m->reset();
    }
    for (auto* e : xml.getChildWithTagNameIterator ("SLOT"))
    {
        const int before = size();
        if (e->hasAttribute ("builtin"))
            addBuiltin (fxFromId (e->getStringAttribute ("builtin")), e->getIntAttribute ("instance", 0));
        else if (insertPluginFromXml (*e, host))
            readSwitch (*slots.back(), *e);
        if (size() > before && e->hasAttribute ("rack")) slotRackFromXml (size() - 1, *e, same);
    }
    tidySwitches();
    for (auto* x : xml.getChildWithTagNameIterator ("RACK"))
        rackFromXml (x->getIntAttribute ("index", -1), *x);
}
} // namespace hydra
