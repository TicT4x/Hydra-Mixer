#pragma once
#include "Common.h"
#include "core/Params.h"

namespace hydra
{
/** Global plugin host: formats, known-plugin list and scanning. Message thread only. */
class PluginHost
{
public:
    PluginHost();
    ~PluginHost();

    juce::AudioPluginFormatManager formats;
    juce::KnownPluginList known;

    juce::StringArray getSearchPaths() const;
    void setSearchPaths (const juce::StringArray& paths);

    /** Blocking scan (run from a background thread). progress in 0..1. */
    void scan (std::function<void (float, const juce::String&)> progress, std::atomic<bool>& cancel);

    std::unique_ptr<juce::AudioPluginInstance> create (const juce::PluginDescription& d,
                                                       double sr, int block, juce::String& error);

    void saveList();

private:
    juce::File listFile() const     { return appDataDir().getChildFile ("plugins.xml"); }
    juce::File pedalFile() const    { return appDataDir().getChildFile ("scan-crash.txt"); }
    juce::StringArray searchPaths;
    juce::CriticalSection listLock;
};

/** Built-in effects that sit in a channel's effect chain next to the plugins. A channel can have each of them
    up to kFxInstances times (Stems, Transpose, Studio Voice once, Sidechain EQ twice: Engine::maxInstances); every
    instance has its own parameters (Engine). Every channel may have every effect (allowedFx); the "+" menu offers
    the usual ones of the kind of channel (typicalFx). builtinMask holds kFxInstances bits per effect (64 bits).
    utility took the place (and value) of the former phase block: session files with builtin="phase" load as utility.
    correction is shown as "Speaker Correction" (room + speakers), headphone = "Headphone Correction" (id "hpcorr").
    voice = "Studio Voice" (one knob for a whole vocal chain, core/VoiceFx.h), saturation. (The Match EQ block of 13.11. is part of the EQ since 14.11.)
    sidechain = "Sidechain EQ" (core/SidechainEq.h, id "sidechain"): another channel turns this one down where it is loud.
    reverb = "Reverb" (core/Reverb.h, 26.11.), deesser = "De-Esser" (core/DeEsser.h, 27.11.). */
enum class Fx : int { plugin = -1, denoiser = 0, eq, gate, comp, correction, limiter, utility, stems, transpose, headphone,
                      voice, saturation, sidechain, reverb, deesser, numBuiltins };
constexpr int kFxInstances = 4;
static_assert ((int) Fx::numBuiltins * kFxInstances <= 64, "PluginChain::builtinMask has 64 bits");

/** Id in session files ("eq", "gate", ...) and display name ("Equalizer", ...). */
juce::String fxId (Fx);
juce::String fxName (Fx);
Fx fxFromId (const juce::String&);

/** Effect racks (30.11., wish of the user, like Ableton's Audio Effect Rack): neighbouring blocks of a chain grouped
    under a name, switched on / off together, folded, moved, copied and saved as a preset as one, with up to kMacros
    macro knobs. A macro turns parameters of the rack's blocks (MacroLink, each with its own range). No nesting, no
    parallel chains. A chain has up to kRacks of them; their on switch and macros are parameters ("in1.rack1.on",
    "in1.rack1.m1"), so MIDI, scenes and undo work on them. */
constexpr int kRacks = 4, kMacros = 8;
/** On switches for plugins as parameters ("in1.vst1.on" ..): a plugin gets one when its on switch is MIDI-learned. */
constexpr int kPluginSwitches = 8;

/** A parameter of a block turned by a macro of its rack. key: the parameter's id after the effect's part (".thr" for
    "in1.comp2.thr") so it survives another instance or channel; plugins: "@<parameter index>". lo / hi: normalised
    value of the parameter at macro 0 / 100 % (hi < lo turns it the other way). */
struct MacroLink
{
    int macro = 0;
    juce::String key;
    float lo = 0.0f, hi = 1.0f;
};

struct PluginSlot
{
    Fx builtin = Fx::plugin;   // a built-in effect (instance == nullptr) or a plugin
    int fxInstance = 0;        // which instance of the built-in effect (0..kFxInstances-1)
    bool isPlugin() const noexcept { return builtin == Fx::plugin; }
    std::unique_ptr<juce::AudioPluginInstance> instance;
    juce::PluginDescription description;
    std::atomic<bool> bypassed { false };
    bool takesMidi = false;    // the plugin accepts MIDI (instruments): gets the channel's MIDI input
    bool instrument = false;   // makes its own sound (no audio input): the channel's source is MIDI
    std::atomic<uint64_t> dspTicks { 0 };               // processing time while profiling (DSP view)
    std::unique_ptr<juce::DocumentWindow> editorWindow; // UI only
    /** Edits made in the plugin's own window (gestures that ended): undo takes a snapshot of its state then
        (Session::stateVersion). Counted by watcher (any thread). */
    std::atomic<uint32_t> edits { 0 };
    struct EditWatcher final : juce::AudioProcessorListener
    {
        explicit EditWatcher (PluginSlot& s) : slot (s) {}
        ~EditWatcher() override { if (slot.instance != nullptr) slot.instance->removeListener (this); }
        void audioProcessorParameterChanged (juce::AudioProcessor*, int, float) override {}
        void audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails&) override {}
        void audioProcessorParameterChangeGestureEnd (juce::AudioProcessor*, int) override { slot.edits.fetch_add (1, std::memory_order_relaxed); }
        PluginSlot& slot;
    };
    std::unique_ptr<EditWatcher> watcher;   // after instance: goes first
    void watch() { if (instance != nullptr && watcher == nullptr) { watcher = std::make_unique<EditWatcher> (*this); instance->addListener (watcher.get()); } }
    /** Identity of a plugin slot within this run (undo: a restored chain takes the same instance again, no reload). */
    uint32_t uid = nextUid();
    static uint32_t nextUid() noexcept { static std::atomic<uint32_t> n { 0 }; return ++n; }
    int rack = -1;                                      // rack it belongs to (0..kRacks-1), -1 = none
    std::vector<MacroLink> links;                       // its parameters turned by the rack's macros (message thread)
    /** Plugins: parameter of the chain (pluginOn) that mirrors bypassed, -1 = none (message thread). Given when the
        on switch is MIDI-learned (PluginChain::switchFor), kept in the session (SLOT onSwitch). onSeen: version of
        that parameter last applied (Engine::syncPluginSwitches). */
    int onSwitch = -1;
    uint32_t onSeen = 0;
};

/** Name and look of a rack (message thread); its on switch and macros are parameters (Engine). */
struct RackInfo
{
    juce::String name = "Rack";
    bool folded = false;        // only the rack's header shows, its blocks are hidden
    bool showMacros = true;     // the macro knobs next to the header
    std::array<juce::String, kMacros> macroNames {};   // empty = "Macro n"
    std::array<uint32_t, kMacros> seen {};             // macro versions applied last (Engine::updateRackMacros)
};

/** Ordered effect chain of a channel: plugins and built-in effects (Fx) in any order. Audio thread uses a
    try-lock and simply passes audio through for the one block in which the message thread edits the chain
    (never blocks). */
class PluginChain
{
public:
    void prepare (double sampleRate, int maxBlock);
    void release();

    /** Audio thread. In-place stereo processing in chain order. Plugins are processed here (timed: their
        processing time is added to dspTicks), a built-in effect calls builtin (Fx, instance) at its position.
        Returns false if nothing was processed (chain being edited). */
    template <typename BuiltinFn>
    bool process (float* l, float* r, int n, bool timed, BuiltinFn&& builtin) noexcept
    {
        const juce::SpinLock::ScopedTryLockType tl (lock);
        if (! tl.isLocked() || ! prepared) return false;
        for (auto& s : slots)
        {
            if (rackOff (*s)) continue;
            if (s->isPlugin()) processPlugin (*s, l, r, n, timed);
            else               builtin (s->builtin, s->fxInstance);
        }
        return true;
    }

    /** The slot sits in a rack that is switched off (any thread). */
    bool rackOff (const PluginSlot& s) const noexcept
    {
        if (s.rack < 0) return false;
        // A Studio Voice rack while Studio Voice is off or at amount 0: its blocks rest, its own block keeps listening.
        if (rackHold[(size_t) s.rack].load (std::memory_order_relaxed) && s.builtin != Fx::voice) return true;
        return rackOn[(size_t) s.rack] != nullptr && ! rackOn[(size_t) s.rack]->isOn();
    }
    /** Set by the Engine for a Studio Voice rack (any thread reads). */
    std::array<std::atomic<bool>, kRacks> rackHold {};
    /** Rack r is headed by Studio Voice (its first block): its blocks are Studio Voice's stages (message thread). */
    bool isVoiceRack (int r) const noexcept;

    /** Audio thread. Calls fn (Fx, instance) for each built-in effect in chain order, plugins are skipped.
        False if the chain is being edited. */
    template <typename BuiltinFn>
    bool forEachBuiltin (BuiltinFn&& fn) const noexcept
    {
        const juce::SpinLock::ScopedTryLockType tl (lock);
        if (! tl.isLocked()) return false;
        for (auto& s : slots)
            if (! s->isPlugin() && ! rackOff (*s)) fn (s->builtin, s->fxInstance);
        return true;
    }

    //--------------------------------------------------------------------------
    // Racks (message thread). The parameters are the Engine's (set once by it).
    std::array<Param*, kRacks> rackOn {};
    std::array<std::array<Param*, kMacros>, kRacks> rackMacro {};
    std::array<RackInfo, kRacks> racks {};
    /** On switches of plugins ("in1.vst1.on" ..), set once by the Engine; slots use them through onSwitch. */
    std::array<Param*, kPluginSwitches> pluginOn {};
    /** The parameter that switches plugin slot s on / off (MIDI learn, hotkeys); gives it a free one first.
        nullptr if all are used. fresh: set when it was just given (old MIDI mappings on it should go). */
    Param* switchFor (PluginSlot& s, bool* fresh = nullptr);
    /** Some block is in rack r. */
    bool rackInUse (int r) const noexcept;
    /** First rack no block is in, -1 if all are used. */
    int freeRack() const noexcept;
    /** First and last slot of rack r (-1 if empty). */
    juce::Range<int> rackRange (int r) const noexcept;
    /** Groups the blocks into a new rack (they are moved together behind the first of them, in chain order). Returns
        the rack, -1 if all racks are used or nothing was given. Blocks of other racks leave those. */
    int groupIntoRack (std::vector<int> slotIndices, const juce::String& name = "Rack");
    /** The rack's blocks stay where they are, without the rack (its links are dropped). */
    void ungroup (int r);
    /** Puts slot i into rack r (-1 = out of any); its links are dropped if the rack changes. */
    void setRack (int i, int r);
    /** Moves count slots starting at from so that they start at to (index in the chain without them). */
    void moveRange (int from, int count, int to);
    /** Moves slot from to to and puts it into rack r (-1 = none) in one step. */
    void move (int from, int to, int r);

    // Message thread
    /** Adds a plugin at index (-1 = at the end). */
    void add (std::unique_ptr<juce::AudioPluginInstance> p, const juce::PluginDescription& d, int index = -1);
    /** Inserts instance k of a built-in effect at index (-1 = at the end); nothing if the chain already has it. */
    void addBuiltin (Fx, int k, int index = -1);
    /** Any instance of f in the chain (any thread). */
    bool hasBuiltin (Fx f) const noexcept { return ((builtinMask.load (std::memory_order_relaxed) >> ((int) f * kFxInstances)) & 0xfu) != 0; }
    bool hasBuiltin (Fx f, int k) const noexcept { return ((builtinMask.load (std::memory_order_relaxed) >> ((int) f * kFxInstances + k)) & 1u) != 0; }
    int indexOf (Fx, int k) const noexcept;
    int numPlugins() const noexcept;
    /** An instrument plugin (no audio input, played with MIDI) is in the chain (any thread). */
    bool hasInstrument() const noexcept { return instrumentIn.load (std::memory_order_relaxed); }
    /** Audio thread: MIDI for this block (sample offsets 0..n-1); plugins that take MIDI get it in process().
        The caller fills it before process() and clears it afterwards. Room for a few hundred events, never grows
        on the audio thread (addMidi drops what does not fit). */
    void addMidi (const juce::uint8* data, int size, int sampleOffset) noexcept
    {
        if (midiIn.data.size() + size + 8 > kMidiBytes) return;
        midiIn.addEvent (data, size, sampleOffset);
    }
    void clearMidi() noexcept { midiIn.clear(); }
    static constexpr int kMidiBytes = 8192;   // reserved for the MIDI of one block
    void remove (int index);
    void move (int from, int to);
    void clear();
    /** Changes with every edit (add / remove / move / load), for views showing the chain. */
    uint32_t getVersion() const noexcept { return version.load (std::memory_order_relaxed); }
    /** Moves all plugins out of / into the chain (reordering channels). The plugins stay prepared;
        putAll expects the chain to be empty. */
    std::vector<std::unique_ptr<PluginSlot>> takeAll();
    void putAll (std::vector<std::unique_ptr<PluginSlot>> plugins);
    int size() const noexcept                 { return (int) slots.size(); }
    PluginSlot* getSlot (int i) const noexcept { return juce::isPositiveAndBelow (i, (int) slots.size()) ? slots[(size_t) i].get() : nullptr; }
    int getTotalLatency() const;

    /** Repaints views of the chain (bumps the version without a change), e.g. a block got wider. */
    void touch() noexcept { version.fetch_add (1, std::memory_order_relaxed); }

    /** CHAIN: its SLOTs (with rack="r" and LINKs) and a RACK per rack in use (name, folded, macro names; with the values
        of its on switch and macros, so a clip carries them). */
    std::unique_ptr<juce::XmlElement> toXml() const;
    /** RACK element of rack r (values of its parameters included). */
    std::unique_ptr<juce::XmlElement> rackToXml (int r) const;
    /** Name, look and parameter values of a RACK element onto rack r. */
    void rackFromXml (int r, const juce::XmlElement&);
    /** Rack and links of a SLOT element onto slot i (rack index mapped by rackMap: index in the element -> rack here). */
    void slotRackFromXml (int i, const juce::XmlElement& slot, const std::array<int, kRacks>& rackMap);
    void fromXml (const juce::XmlElement& xml, PluginHost& host);
    /** Undo (30.11.): the chain as xml says. Plugins whose uid is in pool are taken from there as they are (no reload,
        their state stays); the others are made from their state in xml. */
    void restoreFromXml (const juce::XmlElement& xml, PluginHost& host, std::map<uint32_t, std::unique_ptr<PluginSlot>>& pool);
    /** One slot as XML (SLOT: built-in effect or plugin with its state). */
    std::unique_ptr<juce::XmlElement> slotToXml (int index) const;
    /** Creates the plugin of a SLOT element at index (-1 = end). Built-in slots are not handled here (Engine).
        Returns false if the plugin cannot be loaded. */
    bool insertPluginFromXml (const juce::XmlElement& slot, PluginHost& host, int index = -1);

private:
    void preparePlugin (juce::AudioPluginInstance& p);
    void processPlugin (PluginSlot&, float* l, float* r, int n, bool timed) noexcept;
    void changed() noexcept;   // under the lock: keeps racks in one piece, updates builtinMask, bumps version
    void tidyRacks() noexcept; // part of changed()
    void tidySwitches() noexcept; // part of changed(): each plugin switch belongs to one slot
    void readSwitch (PluginSlot&, const juce::XmlElement& slot);

    juce::SpinLock lock;
    std::atomic<uint64_t> builtinMask { 0 };
    std::atomic<bool> instrumentIn { false };
    juce::MidiBuffer midiIn;   // this block's MIDI input (addMidi)
    std::atomic<uint32_t> version { 0 };
    std::vector<std::unique_ptr<PluginSlot>> slots;
    juce::AudioBuffer<float> work;   // the audio thread resizes it within its capacity (processPlugin)
    int workChannels = 0, workSamples = 0;   // capacity of work
    juce::MidiBuffer midi;
    double sr = 48000.0;
    int block = 512;
    bool prepared = false;
};
} // namespace hydra
