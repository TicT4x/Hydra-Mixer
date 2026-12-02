#include "MidiInputHub.h"

namespace hydra::midi
{
InputHub::InputHub()
{
    startTimer (2000);
}

InputHub::~InputHub()
{
    stopTimer();
    std::vector<std::unique_ptr<Device>> dead;
    {
        const juce::ScopedLock sl (lock);
        std::swap (dead, devices);
    }
    for (auto& d : dead)
        if (d->input != nullptr) d->input->stop();
}

void InputHub::addListener (const juce::String& name, juce::MidiInputCallback* listener)
{
    if (name.isEmpty() || listener == nullptr) return;
    {
        const juce::ScopedLock sl (lock);
        for (auto& d : devices)
            if (d->name == name)
            {
                if (std::find (d->listeners.begin(), d->listeners.end(), listener) == d->listeners.end())
                    d->listeners.push_back (listener);
                return;
            }
        auto d = std::make_unique<Device>();
        d->name = name;
        d->listeners.push_back (listener);
        devices.push_back (std::move (d));
    }
    openMissing (false);
}

void InputHub::removeListener (const juce::String& name, juce::MidiInputCallback* listener)
{
    std::unique_ptr<juce::MidiInput> close;
    {
        const juce::ScopedLock sl (lock);
        for (auto it = devices.begin(); it != devices.end(); ++it)
        {
            auto& d = **it;
            if (d.name != name) continue;
            d.listeners.erase (std::remove (d.listeners.begin(), d.listeners.end(), listener), d.listeners.end());
            if (d.listeners.empty())
            {
                close = std::move (d.input);
                devices.erase (it);
            }
            break;
        }
    }
    if (close != nullptr) close->stop();   // outside the lock: stopping waits for a running callback
}

bool InputHub::isOpen (const juce::String& name) const
{
    const juce::ScopedLock sl (lock);
    for (auto& d : devices)
        if (d->name == name) return d->input != nullptr;
    return false;
}

void InputHub::close (std::vector<std::unique_ptr<juce::MidiInput>>& inputs)
{
    for (auto& in : inputs) in->stop();   // outside the lock: stopping waits for a running callback
    inputs.clear();
}

void InputHub::closeVanished()
{
    const auto available = juce::MidiInput::getAvailableDevices();
    std::vector<std::unique_ptr<juce::MidiInput>> gone;
    {
        const juce::ScopedLock sl (lock);
        for (auto& d : devices)
        {
            if (d->input == nullptr) continue;
            const bool listed = std::any_of (available.begin(), available.end(),
                                             [&] (const juce::MidiDeviceInfo& i) { return i.identifier == d->identifier; });
            if (listed) continue;
            logLine ("midi: " + d->name + " is gone (unplugged or switched off), opened again once it is back");
            gone.push_back (std::move (d->input));
        }
    }
    close (gone);
}

void InputHub::reopenAll()
{
    std::vector<std::unique_ptr<juce::MidiInput>> all;
    {
        const juce::ScopedLock sl (lock);
        for (auto& d : devices)
            if (d->input != nullptr) all.push_back (std::move (d->input));
    }
    if (! all.empty()) logLine ("midi: closing and opening " + juce::String ((int) all.size()) + " input(s) again (by hand)");
    close (all);
    openMissing (false);
}

void InputHub::openMissing (bool settle)
{
    juce::StringArray missing;
    {
        const juce::ScopedLock sl (lock);
        for (auto& d : devices)
            if (d->input == nullptr) missing.add (d->name);
    }
    if (missing.isEmpty()) return;

    const auto available = juce::MidiInput::getAvailableDevices();
    const double now = juce::Time::getMillisecondCounterHiRes();
    for (auto& name : missing)
    {
        const auto info = std::find_if (available.begin(), available.end(),
                                        [&] (const juce::MidiDeviceInfo& i) { return i.name == name; });
        bool due = true;
        {
            const juce::ScopedLock sl (lock);
            for (auto& d : devices)
            {
                if (d->name != name || d->input != nullptr) continue;
                if (info == available.end()) d->listedSince = 0.0;
                else if (d->listedSince == 0.0) d->listedSince = now;
                due = ! settle || (d->listedSince > 0.0 && now - d->listedSince >= kSettleMs);
                break;
            }
        }
        if (info == available.end() || ! due) continue;

        auto in = juce::MidiInput::openDevice (info->identifier, this);
        if (in == nullptr) continue;
        const juce::ScopedLock sl (lock);
        for (auto& d : devices)
            if (d->name == name && d->input == nullptr)
            {
                d->identifier = info->identifier;
                d->messages = 0;
                d->openedAt = now;
                d->reported = false;
                d->listedSince = 0.0;
                d->input = std::move (in);
                d->input->start();
                logLine ("midi: opened " + name);
                break;
            }
    }
}

void InputHub::timerCallback()
{
    closeVanished();
    openMissing (true);
    const double now = juce::Time::getMillisecondCounterHiRes();
    const juce::ScopedLock sl (lock);
    for (auto& d : devices)
    {
        if (d->input == nullptr || d->reported) continue;
        const double secs = (now - d->openedAt) / 1000.0;
        if (d->messages.load() > 0) { d->reported = true; logLine ("midi: " + d->name + " sends (first message within " + juce::String (secs, 1) + " s after opening)"); }
        else if (secs > 20.0) { d->reported = true; logLine ("midi: nothing from " + d->name + " in the 20 s after opening"); }
    }
}

void InputHub::handleIncomingMidiMessage (juce::MidiInput* source, const juce::MidiMessage& m)
{
    const juce::ScopedLock sl (lock);
    for (auto& d : devices)
        if (d->input.get() == source)
        {
            d->messages.fetch_add (1, std::memory_order_relaxed);
            for (auto* l : d->listeners) l->handleIncomingMidiMessage (source, m);
            return;
        }
}
} // namespace hydra::midi
