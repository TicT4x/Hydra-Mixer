#pragma once
#include "Common.h"
#include <condition_variable>
#include <mutex>
#include <thread>

/** Hydra Remote: "now playing" and transport of media apps (Spotify, browser, ...) through Windows' media
    sessions (GlobalSystemMediaTransportControlsSessionManager, the same thing the volume flyout of Windows shows).

    No Spotify account, no web API, no login: every app that shows up in Windows' media flyout works.
    One thread (COM MTA, normal priority) asks Windows twice a second, only while a dashboard shows a media widget
    (setWanted). Commands are handled right away. Nothing here touches audio. */
namespace hydra::remote
{
class MediaControl
{
public:
    MediaControl();
    ~MediaControl();

    struct Info
    {
        bool available = false;          // a media session was found
        juce::String app, appId;         // "Spotify", the app's id in Windows (AUMID)
        juce::String title, artist, album;
        bool playing = false;
        double position = 0, duration = 0;   // seconds (position extrapolated while playing)
        bool canPlayPause = false, canNext = false, canPrevious = false, canSeek = false;
        juce::String art;                // artwork as data URL ("data:image/jpeg;base64,...") or empty
        uint32_t artVersion = 0;         // grows when the artwork changes
        uint32_t version = 0;            // grows when anything but the position changes
    };

    /** On while a dashboard shows a media widget (the thread sleeps otherwise). app: preferred app ("Spotify"),
        empty = the session Windows calls current. */
    void setWanted (bool, const juce::String& preferredApp = {});
    Info get() const;

    /** "toggle", "play", "pause", "next", "prev", "seek" (seconds). */
    void command (const juce::String& action, double seconds = 0);

private:
    void run();
    void refresh();
    void execute (const juce::String& action, double seconds);

    mutable std::mutex lock;
    std::condition_variable wake;
    Info info;
    bool wanted = false, quit = false, kick = false;   // kick: refresh now (wanted / app changed)
    juce::String preferred;
    std::vector<std::pair<juce::String, double>> commands;
    juce::String artKey;   // title + artist of the artwork read last
    std::thread thread;
};
} // namespace hydra::remote
