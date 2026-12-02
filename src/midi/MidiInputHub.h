#pragma once
#include "Common.h"

namespace hydra::midi
{
/** Opens every MIDI input device once and hands its messages to all who listen to it (MIDI learn / mappings and
    instrument channels). *Why:* Windows' MIDI drivers (MME) open a device only once per system; the mapper and an
    instrument channel on the same drum module would otherwise lock each other out.
    Message thread: add / remove listeners. Listeners are called on the device's MIDI thread, one at a time (the hub's
    lock), so a listener never sees two devices at once. Devices that are not plugged in are retried every 2 s.
    A device that leaves the system (unplugged, switched off, USB reset) is closed and opened again when it is back
    (28.11.: a drum module stayed silent until Hydra was restarted, because the hub kept the dead handle). Checked
    every 2 s; hydra.log says when the first message of an opened device came (or that none came in 20 s).
    A device that turns up while Hydra runs is opened only after Windows has listed it for kSettleMs (2.12.: the
    APC mini came back after a USB reset with a new endpoint, was opened in the same tick and stayed silent).
    Shared by its holders (juce::SharedResourcePointer<InputHub>): it lives as long as one of them does. */
class InputHub final : private juce::MidiInputCallback, private juce::Timer
{
public:
    InputHub();
    ~InputHub() override;

    void addListener (const juce::String& deviceName, juce::MidiInputCallback* listener);
    void removeListener (const juce::String& deviceName, juce::MidiInputCallback* listener);
    /** The device is open (plugged in and not used exclusively by another program). */
    bool isOpen (const juce::String& deviceName) const;
    /** Closes every device and opens it again (Tools > Restart Audio Engine). */
    void reopenAll();

private:
    void handleIncomingMidiMessage (juce::MidiInput*, const juce::MidiMessage&) override;
    void timerCallback() override;
    /** settle: open only devices Windows has listed for kSettleMs (hotplug); false = open at once (start, by hand). */
    void openMissing (bool settle);
    static constexpr double kSettleMs = 3000.0;
    /** Closes the open devices Windows does not list any more (they are opened again once they are back). */
    void closeVanished();
    void close (std::vector<std::unique_ptr<juce::MidiInput>>& inputs);

    struct Device
    {
        juce::String name;
        juce::String identifier;   // of the open input
        std::unique_ptr<juce::MidiInput> input;
        std::atomic<uint32_t> messages { 0 };   // since it was opened (MIDI thread counts)
        double openedAt = 0.0;
        bool reported = false;                  // hydra.log: first message / nothing yet
        double listedSince = 0.0;               // closed: since when Windows lists it (0 = not listed)
        std::vector<juce::MidiInputCallback*> listeners;
    };
    mutable juce::CriticalSection lock;   // listeners (message thread changes, MIDI threads call them)
    std::vector<std::unique_ptr<Device>> devices;
};

/** MIDI for one instrument channel: the MIDI thread pushes, the audio thread takes (wait-free SPSC ring; the hub
    calls one listener at a time, so there is one producer). Filters one MIDI channel (0 = all). Real-time messages
    (clock, active sensing) and SysEx are dropped. */
class NoteQueue final : public juce::MidiInputCallback
{
public:
    struct Event { double ms; uint8_t data[3]; uint8_t size; };

    std::atomic<int> channel { 0 };   // 1..16, 0 = all

    void handleIncomingMidiMessage (juce::MidiInput*, const juce::MidiMessage& m) override
    {
        if (m.isSysEx() || m.getRawDataSize() > 3 || m.getRawDataSize() < 1) return;
        const auto* raw = m.getRawData();
        if (raw[0] >= 0xf0) return;   // clock, active sensing, ...
        const int ch = channel.load (std::memory_order_relaxed);
        if (ch > 0 && m.getChannel() != ch) return;
        const uint32_t w = head.load (std::memory_order_relaxed);
        if (w - tail.load (std::memory_order_acquire) >= kSize) return;   // full: the audio thread is not taking (paused)
        auto& e = events[w % kSize];
        e.ms = juce::Time::getMillisecondCounterHiRes();
        e.size = (uint8_t) m.getRawDataSize();
        for (int i = 0; i < e.size; ++i) e.data[i] = raw[i];
        head.store (w + 1, std::memory_order_release);
        received.fetch_add (1, std::memory_order_relaxed);
    }

    /** Audio thread: every waiting event, oldest first. */
    template <typename Fn>
    void drain (Fn&& fn) noexcept
    {
        const uint32_t h = head.load (std::memory_order_acquire);
        uint32_t t = tail.load (std::memory_order_relaxed);
        for (; t != h; ++t) fn (events[t % kSize]);
        tail.store (t, std::memory_order_release);
    }

    /** Messages received so far (activity display). */
    std::atomic<uint32_t> received { 0 };

private:
    static constexpr uint32_t kSize = 512;
    std::unique_ptr<Event[]> events { new Event[kSize] {} };   // on the heap: tests keep several Engines on the stack
    std::atomic<uint32_t> head { 0 }, tail { 0 };
};
} // namespace hydra::midi
