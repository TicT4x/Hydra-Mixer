#pragma once
#include "../core/Params.h"
#include <array>
#include <atomic>
#include <memory>
#include <vector>

namespace hydra
{
/** Soundboard (2.12., wish of the user): pads that play sound files, by click, keyboard shortcut or MIDI.

    Pads: kSbPages pages of up to kSbPagePads (8 x 8, an APC mini); the window shows cols x rows of each page. A pad's
    place is its identity: its trigger parameter sb.<n>.play (n = 1..kSbPads) is what MIDI / shortcuts are bound to,
    so moving a sound to another pad moves the sound, not the trigger (like the buttons of a Stream Deck or the pads
    of a controller).

    Level: AUTO (default) brings every sound to the same loudness (kTargetLufs, ITU-R BS.1770 with gating), but never
    above a peak of kCeilingDb: a pure peak normalisation would make a short bang and a quiet voice clip very
    different in loudness. MANUAL = the pad's own gain (sb.<n>.gain).

    Output: the soundboard's own outputs (sb.out.<bus>), or an input channel whose source is the soundboard
    (IoTarget::Kind::Soundboard; sb.target = 1), which then routes / processes it like any input. A pad can instead
    play on outputs of its own (SbPad::ownOut).

    Threads: files are decoded and measured on a worker thread (resampled to the engine's rate), handed to the
    audio thread through an atomic pointer per pad and freed on the message thread once no voice plays them. The
    audio thread allocates nothing and takes no lock. */
constexpr int kSbPages = 4;
constexpr int kSbPagePads = 64;
constexpr int kSbPads = kSbPages * kSbPagePads;
constexpr int kSbVoices = 32;

namespace sb
{
enum class Press { playStop = 0, restart = 1, overlap = 2 };
constexpr float kTargetLufs = -16.0f;
constexpr float kCeilingDb = -1.0f;
constexpr double kMaxSeconds = 600.0;   // longer files are refused (10 min stereo at 48 kHz = 230 MB in memory)

struct Sample
{
    std::vector<float> l, r;   // the same length; a mono file has the same data in both
    int length = 0;
    double rate = 0.0;
};

struct Analysis
{
    double seconds = 0.0;
    int channels = 0;
    double fileRate = 0.0;
    float lufs = -100.0f;      // integrated loudness (BS.1770, gated) of the trimmed part; below -70 = silent
    float peakDb = -100.0f;    // sample peak of the trimmed part
    double soundStart = 0.0, soundEnd = 0.0;   // where the sound is (silence before / after cut away by auto trim), s
};

/** Where a decoded sound starts and ends: the first / last sample above max (-60 dBFS, peak - 45 dB), with 5 ms
    before and 80 ms after it kept (attacks and decays are not cut). Seconds. */
void findSound (const Sample&, double& start, double& end);

/** Gain AUTO gives a sound: to kTargetLufs, but its peak no higher than kCeilingDb. 0 for silence. */
float autoGainDb (const Analysis&) noexcept;
/** Integrated loudness (LUFS) of a stereo signal: K-weighting, 400 ms blocks with 75 % overlap, absolute gate -70,
    relative gate -10 LU. Shorter than one block: the whole signal as one block. */
float integratedLoudness (const float* l, const float* r, int n, double rate);
/** Reads any audio file JUCE (WAV, AIFF, FLAC, Ogg, MP3, WMA) or Windows Media Foundation (M4A, AAC, MP4 ...) can
    decode, resampled to rate, and measures it. Any thread. */
bool decode (const juce::File&, double rate, Sample& out, Analysis& info, juce::String& error);
/** Wildcard of the files offered when choosing a sound. */
juce::String fileWildcard();
bool isAudioFile (const juce::File&);
} // namespace sb

/** What a pad holds (message thread). */
struct SbPad
{
    juce::String name;
    juce::String icon;            // id of a symbol (ui/Soundboard.cpp), empty = none
    juce::uint32 colour = 0;      // ARGB, 0 = the default colour
    juce::File file, image;       // the sound, an optional picture
    juce::uint32 ownOut = 0;      // bit b = bus b: plays there instead of the soundboard's output (0 = the soundboard's)
    double trimIn = -1.0, trimOut = -1.0;   // what plays, s; -1 = auto (silence before / after the sound cut away)
    sb::Analysis info;
    juce::String error;           // the file could not be read
    bool loading = false;

    bool isEmpty() const noexcept { return file == juce::File(); }
};

class Soundboard
{
public:
    Soundboard();
    ~Soundboard();

    void createParams (ParamRegistry&);

    //==========================================================================
    // Message thread
    std::array<SbPad, kSbPads> pads;
    int cols = 5, rows = 4;                       // the grid of a page (cols x rows <= kSbPagePads)
    std::array<juce::String, kSbPages> pageNames;
    int page = 0;                                 // the page the window shows (not undone)
    /** Bumped by every change of the pads / grid / pages (autosave, undo). */
    std::atomic<uint32_t> version { 0 };
    void touched() noexcept { version.fetch_add (1); }
    /** Something about a pad changed that the window should show (a file finished loading). */
    std::function<void()> onPadsChanged;

    /** Loads a sound into a pad (in the background). The file is copied into the library first (the original can be
        deleted or moved afterwards); a file already in the library is used as it is. Name: the file's name unless the
        pad has one. */
    void setFile (int pad, const juce::File&);

    /** Where the pads' sounds are kept (wish of the user 2.12.): %APPDATA%\HydraMixer\Soundboard. Tests point it
        elsewhere. */
    juce::File library = appDataDir().getChildFile ("Soundboard");
    bool inLibrary (const juce::File& f) const { return f.isAChildOf (library); }
    /** A picture for a pad: copied into the library (subfolder Images) like the sounds; an empty file = none. */
    void setImage (int pad, const juce::File&);
    /** Session loaded (not undo): sounds of pads that are still elsewhere are copied in, files of the library no pad
        uses any more go to the recycle bin. */
    void tidyLibrary();
    bool tidyOnLoad = false;   // the app sets it: Session::load calls tidyLibrary
    /** Saves a pad's sound: trimmed = what plays, as WAV (24 bit, the engine's rate); else a copy of the file. */
    bool exportSound (int pad, const juce::File& dest, bool trimmed, juce::String& error) const;
    void clearPad (int pad);
    /** Swaps two pads: sound, look, level, press mode. Their triggers (MIDI, shortcuts) stay where they are. */
    void swapPads (int a, int b);
    /** Copies pad `from` (look, sound, level settings) onto pad `to`. */
    void copyPad (int from, int to);
    /** The decoded sound of a pad (message thread; waveform display), nullptr while none is loaded. */
    const sb::Sample* sampleOf (int pad) const noexcept { return owned[(size_t) pad].get(); }
    /** Loudness gain AUTO applies to this pad now (dB). */
    float autoGainDb (int pad) const noexcept { return padAuto[(size_t) pad].load (std::memory_order_relaxed); }

    /** Trim (s, -1 = auto: the silence before / after is cut away). Measures the loudness of what plays again. */
    void setTrim (int pad, double in, double out);
    /** The part that plays now, seconds (auto resolved). */
    double trimStart (int pad) const;
    double trimEnd (int pad) const;
    /** Moves a pad to another place of the soundboard; the pads in between move by one (their triggers stay). */
    void movePad (int from, int to);
    /** Stops a pad right away (message thread; it fades out like a stop). */
    void stopNow (int pad) noexcept { stopRequest.store (pad, std::memory_order_release); }

    /** Pad plays on these buses (bit b = bus b) instead of the soundboard's output; 0 = the soundboard's. */
    void setOwnOut (int pad, juce::uint32 mask);

    /** withView: also the page shown (session file; not in the undo state). */
    std::unique_ptr<juce::XmlElement> toXml (bool withView = false) const;
    void fromXml (const juce::XmlElement*);   // nullptr = empty soundboard
    /** Engine timer (message thread): frees sounds no voice plays any more, decodes again after a rate change. */
    void tick();
    /** Engine sample rate (audioDeviceAboutToStart, any thread): sounds are decoded again at a new rate. */
    void setSampleRate (double);

    /** Playback position 0..1 of the newest voice of a pad, -1 = not playing (UI, any thread). */
    float progress (int pad) const noexcept;
    int numPlaying() const noexcept;
    juce::String defaultName (int pad) const;

    //==========================================================================
    // Parameters
    std::array<Param*, kSbPads> play {}, gain {}, autoLevel {}, press {};
    Param* level = nullptr;        // master volume
    Param* pressMode = nullptr;    // what a press does unless the pad says otherwise (sb::Press)
    Param* target = nullptr;       // 0 = own outputs (sb.out.*), 1 = input channel(s) with the soundboard as source
    Param* stop = nullptr;         // trigger: stop all
    std::array<Param*, kMaxBuses> out {};

    //==========================================================================
    // Audio thread
    /** Renders n samples: the soundboard's mix (after the master volume) into mixL / mixR, pads with outputs of
        their own straight into those buses (busL / busR; nullptr = bus not active). Returns false (and leaves the
        mix untouched, silent) while nothing plays. */
    bool render (int n, float* const* busL, float* const* busR) noexcept;
    const float* getMixL() const noexcept { return mixL.data(); }
    const float* getMixR() const noexcept { return mixR.data(); }
    /** Audio thread: gain ramps of the soundboard's routing to its outputs (Engine). */
    std::array<float, kMaxBuses> lastRoute {};

private:
    struct Voice
    {
        const sb::Sample* s = nullptr;
        int pad = -1, pos = 0, start = 0, end = 0;
        float gain = 0.0f;        // linear, ramps to the pad's level
        bool stopping = false;    // fades out (12 ms)
        float fadeStep = 0.0f;
        uint32_t age = 0;
    };
    void scanTriggers() noexcept;
    void fire (int pad) noexcept;
    void startVoice (int pad, const sb::Sample*) noexcept;
    void stopPad (int pad) noexcept;
    float padTargetGain (int pad) const noexcept;

    std::array<Voice, kSbVoices> voices {};
    std::array<std::atomic<const sb::Sample*>, kSbVoices> inUse {};   // what each voice plays (message thread frees by it)
    std::array<std::atomic<int>, kSbVoices> shownPad {}, shownPos {}, shownLen {};  // for the UI
    std::array<std::atomic<sb::Sample*>, kSbPads> padSample {};
    std::array<std::atomic<float>, kSbPads> padAuto {};
    std::array<std::atomic<juce::uint32>, kSbPads> padOut {};
    std::array<std::atomic<int>, kSbPads> padStart {}, padEnd {};   // trimmed part, samples (end 0 = whole sound)
    std::atomic<int> stopRequest { -1 };
    void applyTrim (int pad);
    std::array<uint32_t, kSbPads> seenPlay {};
    uint32_t seenChange = ~0u, seenStop = 0, ageCounter = 0;
    std::atomic<double> rate { 48000.0 };
    std::vector<float> mixL, mixR, tmpL, tmpR;
    bool mixDirty = true;

    //==========================================================================
    // Loading (message thread + worker)
    void load (int pad);
    void retire (sb::Sample*);
    void collect();
    std::array<std::unique_ptr<sb::Sample>, kSbPads> owned;   // what padSample points to
    std::vector<std::unique_ptr<sb::Sample>> graveyard;
    std::array<uint32_t, kSbPads> loadSerial {};
    std::array<juce::File, kSbPads> copyFrom;   // a load first copies this file to the pad's file (in the library)
    double loadedRate = 0.0;
    struct Worker;
    std::unique_ptr<Worker> worker;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>> (true);
};
} // namespace hydra
