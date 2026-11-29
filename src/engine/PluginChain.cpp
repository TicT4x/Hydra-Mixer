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
void PluginChain::changed() noexcept
{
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
        return e;
    }
    e->setAttribute ("bypass", s->bypassed.load());
    if (auto d = s->description.createXml())
        e->addChildElement (d.release());
    juce::MemoryBlock state;
    s->instance->getStateInformation (state);
    e->createNewChildElement ("STATE")->addTextElement (state.toBase64Encoding());
    return e;
}

std::unique_ptr<juce::XmlElement> PluginChain::toXml() const
{
    auto xml = std::make_unique<juce::XmlElement> ("CHAIN");
    for (int i = 0; i < size(); ++i)
        xml->addChildElement (slotToXml (i).release());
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

void PluginChain::fromXml (const juce::XmlElement& xml, PluginHost& host)
{
    clear();
    for (auto* e : xml.getChildWithTagNameIterator ("SLOT"))
    {
        if (e->hasAttribute ("builtin"))
            addBuiltin (fxFromId (e->getStringAttribute ("builtin")), e->getIntAttribute ("instance", 0));
        else
            insertPluginFromXml (*e, host);
    }
}
} // namespace hydra
