#include "MediaControl.h"
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>

#pragma comment (lib, "windowsapp")

namespace hydra::remote
{
using namespace winrt;
using namespace winrt::Windows::Media::Control;
using namespace winrt::Windows::Storage::Streams;

namespace
{
juce::String str (const winrt::hstring& h) { return juce::String (h.c_str()); }

/** "Spotify.exe" -> "Spotify", "SpotifyAB.SpotifyMusic_zpdnekdrzrea0!Spotify" -> "Spotify", "MSEdge" -> "MSEdge". */
juce::String appName (const juce::String& aumid)
{
    auto s = aumid;
    if (s.containsChar ('!')) s = s.fromLastOccurrenceOf ("!", false, false);
    if (s.endsWithIgnoreCase (".exe")) s = s.dropLastCharacters (4);
    if (s.containsChar ('\\')) s = s.fromLastOccurrenceOf ("\\", false, false);
    if (s.equalsIgnoreCase ("chrome")) return "Chrome";
    if (s.equalsIgnoreCase ("msedge")) return "Edge";
    if (s.equalsIgnoreCase ("firefox") || s.containsIgnoreCase ("Firefox")) return "Firefox";
    return s.isNotEmpty() ? s.substring (0, 1).toUpperCase() + s.substring (1) : aumid;
}

double seconds (winrt::Windows::Foundation::TimeSpan t) { return std::chrono::duration<double> (t).count(); }
} // namespace

MediaControl::MediaControl() : thread ([this] { run(); }) {}

MediaControl::~MediaControl()
{
    { std::lock_guard<std::mutex> g (lock); quit = true; }
    wake.notify_all();
    if (thread.joinable()) thread.join();
}

void MediaControl::setWanted (bool on, const juce::String& app)
{
    {
        std::lock_guard<std::mutex> g (lock);
        if (wanted == on && preferred == app) return;
        wanted = on;
        preferred = app;
        kick = true;
    }
    wake.notify_all();
}

MediaControl::Info MediaControl::get() const
{
    std::lock_guard<std::mutex> g (lock);
    return info;
}

void MediaControl::command (const juce::String& action, double secs)
{
    {
        std::lock_guard<std::mutex> g (lock);
        if (commands.size() < 16) commands.push_back ({ action, secs });
    }
    wake.notify_all();
}

void MediaControl::run()
{
    try { winrt::init_apartment (winrt::apartment_type::multi_threaded); } catch (...) {}
    for (;;)
    {
        std::vector<std::pair<juce::String, double>> todo;
        {
            std::unique_lock<std::mutex> g (lock);
            // Woken at once when a dashboard starts showing media (was: up to a minute late, the predicate
            // ignored setWanted) or a command comes; otherwise twice a second while wanted.
            wake.wait_for (g, std::chrono::milliseconds (wanted ? 500 : 60000),
                           [this] { return quit || kick || ! commands.empty(); });
            if (quit) break;
            kick = false;
            todo.swap (commands);
            if (! wanted && todo.empty()) continue;
        }
        for (auto& [a, s] : todo) execute (a, s);
        refresh();
    }
    try { winrt::uninit_apartment(); } catch (...) {}
}

namespace
{
GlobalSystemMediaTransportControlsSession pickSession (const juce::String& preferred)
{
    auto manager = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
    if (manager == nullptr) return nullptr;
    if (preferred.isNotEmpty())
        for (auto s : manager.GetSessions())
            if (str (s.SourceAppUserModelId()).containsIgnoreCase (preferred)) return s;
    return manager.GetCurrentSession();
}
} // namespace

void MediaControl::execute (const juce::String& action, double secs)
{
    juce::String app;
    { std::lock_guard<std::mutex> g (lock); app = preferred; }
    try
    {
        auto s = pickSession (app);
        if (s == nullptr) return;
        if      (action == "toggle") s.TryTogglePlayPauseAsync().get();
        else if (action == "play")   s.TryPlayAsync().get();
        else if (action == "pause")  s.TryPauseAsync().get();
        else if (action == "next")   s.TrySkipNextAsync().get();
        else if (action == "prev")   s.TrySkipPreviousAsync().get();
        else if (action == "seek" || action == "skip")   // skip: seconds relative to the current position
        {
            const auto t = s.GetTimelineProperties();
            double to = secs;
            if (action == "skip")
            {
                double now = seconds (t.Position() - t.StartTime());
                const bool playing = s.GetPlaybackInfo().PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                const auto since = seconds (winrt::clock::now() - t.LastUpdatedTime());
                if (playing && since > 0 && since < 3600) now += since;
                to = now + secs;
            }
            const double end = seconds (t.EndTime() - t.StartTime());
            to = juce::jlimit (0.0, end > 0 ? end : 1.0e6, to);
            s.TryChangePlaybackPositionAsync ((int64_t) (to * 1.0e7) + t.StartTime().count()).get();
            std::lock_guard<std::mutex> g (lock);
            if (info.available) info.position = to;   // shown right away, Windows reports it later
        }
    }
    catch (...) {}
}

void MediaControl::refresh()
{
    juce::String app;
    { std::lock_guard<std::mutex> g (lock); app = preferred; }

    Info n;
    juce::String newArt;
    bool artRead = false;
    try
    {
        auto s = pickSession (app);
        if (s != nullptr)
        {
            n.available = true;
            n.appId = str (s.SourceAppUserModelId());
            n.app = appName (n.appId);
            const auto pb = s.GetPlaybackInfo();
            n.playing = pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
            const auto c = pb.Controls();
            n.canPlayPause = c.IsPlayPauseToggleEnabled() || c.IsPlayEnabled() || c.IsPauseEnabled();
            n.canNext = c.IsNextEnabled();
            n.canPrevious = c.IsPreviousEnabled();
            n.canSeek = c.IsPlaybackPositionEnabled();

            const auto t = s.GetTimelineProperties();
            n.duration = seconds (t.EndTime() - t.StartTime());
            n.position = seconds (t.Position() - t.StartTime());
            if (n.playing)   // Windows updates the timeline only now and then: extrapolate from its last update
            {
                const auto since = seconds (winrt::clock::now() - t.LastUpdatedTime());
                if (since > 0 && since < 3600) n.position += since;
            }
            if (n.duration > 0) n.position = juce::jlimit (0.0, n.duration, n.position);

            const auto props = s.TryGetMediaPropertiesAsync().get();
            if (props != nullptr)
            {
                n.title = str (props.Title());
                n.artist = str (props.Artist());
                n.album = str (props.AlbumTitle());
                const auto key = n.appId + "\n" + n.title + "\n" + n.artist + "\n" + n.album;
                bool needArt;
                { std::lock_guard<std::mutex> g (lock); needArt = key != artKey; }
                if (needArt)
                {
                    artRead = true;
                    if (auto thumb = props.Thumbnail())
                    {
                        auto stream = thumb.OpenReadAsync().get();
                        const auto size = (uint32_t) stream.Size();
                        if (size > 0 && size < 4 * 1024 * 1024)
                        {
                            DataReader reader (stream);
                            reader.LoadAsync (size).get();
                            std::vector<uint8_t> bytes (size);
                            reader.ReadBytes (bytes);
                            auto type = str (stream.ContentType());
                            if (! type.startsWith ("image/")) type = "image/png";
                            newArt = "data:" + type + ";base64," + juce::Base64::toBase64 (bytes.data(), bytes.size());
                        }
                    }
                    std::lock_guard<std::mutex> g (lock);
                    artKey = key;
                }
            }
        }
    }
    catch (...) {}

    std::lock_guard<std::mutex> g (lock);
    const bool same = n.available == info.available && n.appId == info.appId && n.title == info.title
                   && n.artist == info.artist && n.album == info.album && n.playing == info.playing
                   && std::abs (n.duration - info.duration) < 0.5 && n.canNext == info.canNext
                   && n.canPrevious == info.canPrevious && n.canSeek == info.canSeek && n.canPlayPause == info.canPlayPause;
    n.art = artRead ? newArt : info.art;
    n.artVersion = info.artVersion + (artRead && newArt != info.art ? 1u : 0u);
    n.version = info.version + (same && n.artVersion == info.artVersion ? 0u : 1u);
    info = std::move (n);
}
} // namespace hydra::remote
