#pragma once

#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_devices/juce_audio_devices.h>
#include <juce_gui_extra/juce_gui_extra.h>

#include <array>
#include <complex>
#include <atomic>
#include <memory>
#include <vector>

namespace hydra
{
// Only set by the screenshot tool (tools/Shots.cpp): fixed status line / DSP load, no device warnings.
inline bool demoMode = false;
inline juce::String demoStatus;
inline float demoDspLoad = 0.0f;

// Channel slots. Every slot exists (parameters, buffers) from the start; the user adds / removes
// channels by switching slots on and off (inX.active / bus.X.active), so nothing is allocated or
// renumbered while the engine runs. Bus index layout: 0..7 = A1..A8, 8..15 = B1..B8.
constexpr int kMaxInputs    = 16;  // input strips 1..16 (hardware or software)
constexpr int kMaxHwBuses   = 8;   // A1..A8
constexpr int kMaxVirtBuses = 8;   // B1..B8
constexpr int kMaxBuses     = kMaxHwBuses + kMaxVirtBuses;
// Layout of a new session (= Voicemeeter Potato): 8 inputs, A1-A5, B1-B3.
constexpr int kDefaultInputs = 8, kDefaultHwBuses = 5, kDefaultVirtBuses = 3;
constexpr int kMaxBlock     = 4096; // engine processes in chunks of at most this size
constexpr int kMaxDeviceChannels = 32;
constexpr int kMaxStreamChannels = 32; // channels carried by one asynchronous stream (16 stereo strips / buses)
constexpr int kMaxScenes = 64;          // scene slots (each has a recall parameter for MIDI / shortcuts)

// Recorder tracks (multitrack recorder, 13.11.): one per recorded input. They are channels with an effect chain like
// inputs and buses. Channel index scheme (selection index, fxOf, chainFor): 0..15 inputs, 16..31 buses,
// 32 the recorder itself (kRecorderSelect, no chain), 33..48 recorder tracks.
constexpr int kMaxRecTracks   = kMaxInputs;
constexpr int kRecTrackBase   = kMaxInputs + kMaxHwBuses + kMaxVirtBuses + 1;
constexpr int kNumChannels    = kRecTrackBase + kMaxRecTracks;   // channel indices below this may have a chain
constexpr bool isRecTrackChannel (int ch) noexcept { return ch >= kRecTrackBase && ch < kNumChannels; }
constexpr int recTrackChannel (int t) noexcept     { return kRecTrackBase + t; }
/** Channels that have an effect chain: inputs, buses, recorder tracks (not the recorder itself). */
constexpr bool isFxChannel (int ch) noexcept { return (ch >= 0 && ch < kRecTrackBase - 1) || isRecTrackChannel (ch); }

constexpr bool isHwBus (int b) noexcept      { return b < kMaxHwBuses; }
constexpr int hwBusIndex (int a) noexcept    { return a; }                 // A(a+1)
constexpr int virtBusIndex (int v) noexcept  { return kMaxHwBuses + v; }   // B(v+1)

/** Internal code of a bus in parameter ids, session files and MIDI maps ("A1", "B1"). Never shown. */
inline juce::String busCode (int b)
{
    return isHwBus (b) ? "A" + juce::String (b + 1) : "B" + juce::String (b - kMaxHwBuses + 1);
}

/** What the user sees for a bus: H = hardware output ("H1"), V = virtual output ("V1"). */
inline juce::String busLabel (int b)
{
    return isHwBus (b) ? "H" + juce::String (b + 1) : "V" + juce::String (b - kMaxHwBuses + 1);
}

/** Default name of a bus. Older sessions stored the internal code ("A1") as name: that counts as default too. */
inline bool isDefaultBusName (int b, const juce::String& n) { return n.isEmpty() || n == busLabel (b) || n == busCode (b); }

inline juce::File appDataDir()
{
    auto d = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory).getChildFile ("HydraMixer");
    d.createDirectory();
    return d;
}

/** Appends a timestamped line to %APPDATA%/HydraMixer/hydra.log (message thread only, never audio). */
inline void logLine (const juce::String& text)
{
    auto f = appDataDir().getChildFile ("hydra.log");
    if (f.getSize() > 512 * 1024)
        f.deleteFile();
    f.appendText (juce::Time::getCurrentTime().formatted ("%Y-%m-%d %H:%M:%S  ") + text + "\n", false, false, "\r\n");
}

inline float dbToGain (float db, float floorDb = -60.0f) noexcept
{
    return db <= floorDb ? 0.0f : std::pow (10.0f, db * 0.05f);
}

inline float gainToDb (float g) noexcept
{
    return g > 1.0e-6f ? 20.0f * std::log10 (g) : -120.0f;
}
/** "IN 3", "H2", "V1", "TR 1" for a selection index (channel). */
inline juce::String channelCode (int selectIndex)
{
    if (isRecTrackChannel (selectIndex)) return "TR " + juce::String (selectIndex - kRecTrackBase + 1);
    if (selectIndex == kMaxInputs + kMaxBuses) return "REC";
    return selectIndex < kMaxInputs ? "IN " + juce::String (selectIndex + 1) : busLabel (selectIndex - kMaxInputs);
}

/** A software endpoint by its Windows name: a virtual cable (VAC, VB-Cable, Hi-Fi Cable, VB-Audio Point, other
    virtual drivers) or Voicemeeter. One rule for every place that asks (streams that keep their buffer, the cable
    finder, the setup wizard, renaming); they used to differ (29.11.). */
inline bool isSoftwareEndpointName (const juce::String& n)
{
    return n.containsIgnoreCase ("Cable") || n.containsIgnoreCase ("Virtual") || n.containsIgnoreCase ("VB-Audio")
        || n.containsIgnoreCase ("Voicemeeter");
}

} // namespace hydra
