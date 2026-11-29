#pragma once
#include "Common.h"
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

/** Hydra Remote: YouTube in a dashboard. Second version (29.11., wish of the user: "YouTube runs on the tablet and
    sends the video and its time to Hydra, which plays the sound at the same moment"; the first version, the page of
    Hydra's Edge as a picture on the iPad, was replaced).

    The tablet plays the video itself (YouTube's own embedded player, muted) and is the clock: it tells Hydra which
    video, where it is and whether it plays ("yt.sync": position at a moment of Hydra's clock, see RemoteControl
    "clock"). Hydra plays the same video in its own Microsoft Edge without a window (headless, own profile
    %APPDATA%\HydraMixer\YouTube\Edge, signed in with the user's account: Premium = no ads) and keeps it on that
    time: a small script in the page (kSyncJs) nudges the playback rate by up to 2 % for small differences and seeks
    for big ones, learning how long a seek takes. Only the sound is used: YouTube's picture quality is set to the
    lowest (less decoding). An input with the source "YouTube (dashboard)" records exactly this Edge (process
    loopback, IoStreams: kYouTubeApp).

    Browsing (search, home, subscriptions, playlists, history ...) also goes through Hydra's Edge: the page fetches
    YouTube's own pages with the account's cookies and returns their videos as short entries (list()). Hydra never
    sees a password or a token; the tablet only gets titles, ids and thumbnail addresses.

    Signing in: Google refuses logins in a headless browser, so "Sign in" closes it and opens a normal Edge window
    with the same profile on the PC; when that window is closed, the headless one starts again with the account.

    Resources: Edge runs while a dashboard shows the widget or the tablet wants something played; 10 minutes without
    either closes it. There are no pictures any more (no screencast).

    Thread safety: every public function may be called from any thread; list() answers on Hydra's control thread. */
namespace hydra::remote
{
class YouTube
{
public:
    YouTube();
    ~YouTube();

    struct Options
    {
        juce::File edge;         // empty: Edge from the registry
        juce::File profile;      // empty: %APPDATA%\HydraMixer\YouTube\Edge
        juce::String home = "https://www.youtube.com/";
        /** The page of a video: %ID% = video id, %T% = whole seconds to start at. */
        juce::String watch = "https://www.youtube.com/watch?v=%ID%&t=%T%s";
        bool headless = true;
    };
    /** Before the first use (tests). */
    void setOptions (Options);

    struct Status
    {
        bool running = false, starting = false, signingIn = false, signedIn = false;
        juce::String error;
        juce::String wanted;            // video the tablet plays (empty: none)
        juce::String loaded;            // video in Hydra's page
        juce::String state;             // of the sync script: playing, paused, starting, seeking, buffering, ad, loading, ended, stopped
        juce::String title;
        bool paused = true, ad = false;
        double time = 0, duration = 0, driftMs = 0;
        uint32_t version = 0;           // grows when anything but time / drift changes
    };
    Status getStatus() const;

    /** A dashboard shows the widget (Edge starts so it is ready), or not any more. */
    void setViewer (int client, bool on);
    void removeClient (int client) { setViewer (client, false); }

    /** What to play: video `id` (empty: stop), at `pos` seconds of the video at `atMs` (epochMs() clock), playing or
        not, at `rate`; `aheadMs`: Hydra plays this much ahead (its sound comes later than the tablet's picture). */
    struct Target
    {
        juce::String id;
        double pos = 0, atMs = 0, rate = 1.0, aheadMs = 0;
        bool playing = false;
    };
    void follow (const Target&);

    /** Videos for the browser: kind "home", "subs", "history", "liked", "later", "playlists", "search" (q = text),
        "playlist" (q = list id). done gets {ok, items: [{k: video | playlist, id, name, by, sub, dur, img}], title}
        or {ok: false, err}; on Hydra's control thread. */
    void list (const juce::String& kind, const juce::String& q, std::function<void (juce::var)> done);

    /** "close", "signin", "start". */
    void command (const juce::String& action);

    /** Milliseconds since 1970 (the clock the tablet's times are in; Edge's Date.now() is the same clock). */
    static double epochMs() noexcept;

    /** Frames of the page's sound received so far (tests). */
    int64_t getSoundFrames() const noexcept;
    /** Process id of Hydra's Edge (0 if not running); its sound comes as PCM from the page (youTubeFeed). */
    static uint32_t browserProcessId() noexcept;
    /** Evaluates JavaScript in the page and returns the value (tests; blocks up to timeoutMs). */
    juce::var evaluate (const juce::String& js, int timeoutMs = 5000);
    /** The JavaScript function that turns YouTube's ytInitialData into list entries (tests). */
    static juce::String listParserJs();

    struct Impl;

private:
    std::unique_ptr<Impl> impl;
    JUCE_DECLARE_NON_COPYABLE (YouTube)
};

/** Microsoft Edge (msedge.exe) of this PC, or an empty file. */
juce::File findEdge();
} // namespace hydra::remote
