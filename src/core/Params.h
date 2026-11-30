#pragma once
#include "Common.h"
#include <functional>
#include <unordered_map>

namespace hydra
{
enum class ParamType { Continuous, Toggle };

/** A single lock-free parameter. Written from UI / MIDI threads, read by the audio thread.
    Every change bumps a version counter so the UI and MIDI feedback can poll cheaply. */
class Param
{
public:
    Param (juce::String paramId, juce::String displayName, ParamType t,
           juce::NormalisableRange<float> r, float def, juce::String unitSuffix = {})
        : id (std::move (paramId)), name (std::move (displayName)), type (t),
          range (r), defaultValue (def), unit (std::move (unitSuffix)), value (def) {}

    const juce::String id, name;
    const ParamType type;
    const juce::NormalisableRange<float> range;
    const float defaultValue;
    const juce::String unit;
    juce::StringArray choices;   // non-empty: discrete choice parameter (value = index)
    bool persistent = true;      // false: not stored in the session (e.g. transport buttons)
    /** Belongs to a recorder project (recorder track settings): saved in the project file, not in the session or
        in scenes. Undo and copy / paste treat it like any other setting. */
    bool project = false;
    /** Set by the Engine while something else turns this parameter all the time (a block of a Studio Voice rack:
        Engine::updateVoiceRacks). Its moves are no undo steps and not in scenes; what the user changes is kept as
        an offset of the one who turns it. Message thread. */
    bool driven = false;

    float get() const noexcept            { return value.load (std::memory_order_relaxed); }
    bool isOn() const noexcept            { return get() >= 0.5f; }
    float getNormalised() const noexcept  { return range.convertTo0to1 (get()); }
    uint32_t getVersion() const noexcept  { return version.load (std::memory_order_acquire); }

    /** external = set by a MIDI controller: not recorded as an undo step (see UndoHistory). */
    void set (float v, bool external = false) noexcept
    {
        // NaN / inf (a damaged session, scene or preset file: "nan" parses) pass jlimit and would reach the DSP.
        if (! std::isfinite (v)) return;
        v = juce::jlimit (range.start, range.end, v);
        if (type == ParamType::Toggle)
            v = v >= 0.5f ? 1.0f : 0.0f;
        else if (! choices.isEmpty())
            v = (float) juce::roundToInt (v);

        if (value.exchange (v, std::memory_order_relaxed) != v)
        {
            // Stored before the version is published, so a reader that sees the new version sees the mark too.
            externalVersion.store (external ? version.load (std::memory_order_relaxed) + 1 : 0, std::memory_order_relaxed);
            version.fetch_add (1, std::memory_order_release);
            anyChange.fetch_add (1, std::memory_order_release);   // after the version: who sees this sees the new version
        }
    }

    /** Engine: a driven parameter follows what drives it. Like a MIDI move (no undo step), and without bumping
        changeCount: it moves all the time, the passes over all parameters must not wake for it. */
    void setDriven (float v) noexcept
    {
        if (! std::isfinite (v)) return;
        v = juce::jlimit (range.start, range.end, v);
        if (type == ParamType::Toggle) v = v >= 0.5f ? 1.0f : 0.0f;
        else if (! choices.isEmpty()) v = (float) juce::roundToInt (v);
        if (value.exchange (v, std::memory_order_relaxed) != v)
        {
            externalVersion.store (version.load (std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            version.fetch_add (1, std::memory_order_release);
        }
    }

    /** Bumped by every change of any parameter. Passes over all parameters (undo, autosave) skip themselves while it
        stands still: with ~38,000 parameters each pass touches a few MB that are not in the cache. */
    static uint32_t changeCount() noexcept { return anyChange.load (std::memory_order_acquire); }

    void setNormalised (float n, bool external = false) noexcept { set (range.convertFrom0to1 (juce::jlimit (0.0f, 1.0f, n)), external); }
    void toggle (bool external = false) noexcept                 { set (isOn() ? 0.0f : 1.0f, external); }
    /** True if the current value was set by a MIDI controller. */
    bool isExternalChange() const noexcept { return externalVersion.load (std::memory_order_relaxed) == getVersion(); }
    void reset() noexcept                 { set (defaultValue); }

    juce::String toText() const
    {
        if (type == ParamType::Toggle)
            return isOn() ? "On" : "Off";

        const auto v = get();
        if (! choices.isEmpty())
            return choices[juce::jlimit (0, choices.size() - 1, juce::roundToInt (v))];
        return format (v, unit, range.start);
    }

    /** A value as text in a unit (" dB", " ms", " Hz" ...) like toText; rangeStart: a dB value at it is "-inf". */
    static juce::String format (float v, const juce::String& unit, float rangeStart = 0.0f)
    {
        if (unit == " ms" && v >= 1000.0f)
            return juce::String (v / 1000.0f, 2) + " s";
        if (unit == " dB" && v <= rangeStart + 0.001f && rangeStart <= -60.0f)
            return "-inf dB";

        if (unit == " st")   // semitones: whole steps with a sign
            return (v > 0.0f ? "+" : "") + juce::String (juce::roundToInt (v)) + " st";
        if (unit == " ct")   // cents (fine tuning)
            return (v > 0.0f ? "+" : "") + juce::String (v, 1) + " ct";

        const int decimals = std::abs (v) >= 100.0f ? 0 : 1;
        if (unit == " Hz" && v >= 1000.0f)
            return juce::String (v / 1000.0f, 2) + " kHz";
        return juce::String (v, decimals) + unit;
    }

private:
    std::atomic<float> value;
    std::atomic<uint32_t> version { 1 };
    std::atomic<uint32_t> externalVersion { 0 };
    static inline std::atomic<uint32_t> anyChange { 0 };
};

class ParamRegistry
{
public:
    Param& add (const juce::String& id, const juce::String& name, ParamType t,
                juce::NormalisableRange<float> r, float def, const juce::String& unit = {})
    {
        jassert (find (id) == nullptr);
        params.push_back (std::make_unique<Param> (id, name, t, r, def, unit));
        auto& p = *params.back();
        lookup[id.toStdString()] = &p;
        return p;
    }

    Param& addChoice (const juce::String& id, const juce::String& name, const juce::StringArray& options, int def = 0)
    {
        auto& p = add (id, name, ParamType::Continuous, { 0.0f, (float) (options.size() - 1), 1.0f }, (float) def);
        p.choices = options;
        return p;
    }

    Param& addToggle (const juce::String& id, const juce::String& name, bool def = false)
    {
        return add (id, name, ParamType::Toggle, { 0.0f, 1.0f, 1.0f }, def ? 1.0f : 0.0f);
    }

    Param* find (const juce::String& id) const
    {
        auto it = lookup.find (id.toStdString());
        return it != lookup.end() ? it->second : nullptr;
    }

    Param& get (const juce::String& id) const
    {
        auto* p = find (id);
        jassert (p != nullptr);
        return *p;
    }

    const std::vector<std::unique_ptr<Param>>& all() const noexcept { return params; }

    /** Sum of all versions: detects "something changed" for autosave. Recomputed only after a change
        (Param::changeCount); call from one thread (the message thread). */
    uint64_t versionSum() const noexcept
    {
        const auto count = Param::changeCount();
        if (sumValid && count == sumAt) return sum;
        uint64_t s = 0;
        for (auto& p : params) s += p->getVersion();
        sum = s; sumAt = count; sumValid = true;
        return s;
    }

private:
    std::vector<std::unique_ptr<Param>> params;
    std::unordered_map<std::string, Param*> lookup;
    mutable uint64_t sum = 0;
    mutable uint32_t sumAt = 0;
    mutable bool sumValid = false;
};

/** Message-thread poller: anything that displays parameter state registers here and
    gets a callback only when its parameter actually changed (one atomic load per tick). */
class ParamPoller : private juce::Timer
{
public:
    struct Client
    {
        virtual ~Client() = default;
        virtual void pollParams() = 0;
    };

    /** Owned by the application; exists for the lifetime of the UI. */
    ParamPoller()  { current() = this; startTimerHz (60); }
    ~ParamPoller() override { stopTimer(); current() = nullptr; }

    static ParamPoller* get() noexcept { return current(); }

    static void attach (Client* c) { if (auto* p = get()) p->clients.addIfNotAlreadyThere (c); }
    static void detach (Client* c) { if (auto* p = get()) p->clients.removeFirstMatchingValue (c); }

    /** A window became visible again: back to 60 Hz at once (see timerCallback). */
    static void wake() { if (auto* p = get()) { p->hidden = false; p->startTimerHz (60); p->timerCallback(); } }

private:
    static ParamPoller*& current() { static ParamPoller* p = nullptr; return p; }
    void timerCallback() override
    {
        // All clients are controls on screen: while no window of the app can be seen (tray, minimised) nobody needs
        // them up to date, so the poller only checks 4x per second whether a window is back (wake() is faster).
        const bool nowHidden = ! anyWindowShowing();
        if (nowHidden != hidden)
        {
            hidden = nowHidden;
            startTimerHz (hidden ? 4 : 60);
        }
        if (hidden) return;
        for (int i = clients.size(); --i >= 0;)
            if (auto* c = clients[i])
                c->pollParams();
    }

    static bool anyWindowShowing()
    {
        auto& d = juce::Desktop::getInstance();
        for (int i = d.getNumComponents(); --i >= 0;)
            if (auto* c = d.getComponent (i); c != nullptr && c->isShowing())
                return true;
        return d.getNumComponents() == 0;   // no window yet (start, tests): keep polling
    }

    bool hidden = false;

    juce::Array<Client*> clients;
};
} // namespace hydra
