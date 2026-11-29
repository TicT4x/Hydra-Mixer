#pragma once
#include "Common.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

/** Hydra Remote: Spotify's Web API for the dashboards (search, playlists, library, start playback, queue, devices).

    Login: OAuth "authorization code" with PKCE (no client secret). Spotify only lets an app in "Development Mode" be
    used by a few accounts the developer lists, so every user registers an app of their own on
    developer.spotify.com and pastes its Client ID in Settings > Network > Phone & Tablet. Redirect URI of that app:
    http://127.0.0.1:6982/callback (kRedirect). During the login (at most 5 minutes) Hydra listens on that port on
    127.0.0.1 only; the default browser opens Spotify's login page.

    The refresh token is stored for the Windows user (DPAPI) in %APPDATA%\HydraMixer\Spotify\spotify.xml; the access
    token lives only in memory. Phones and tablets never see either: they send commands over Hydra Remote, this
    class calls Spotify and answers with short lists (simplify*).

    One worker thread (normal priority, never touches audio), sleeping without commands. Playback needs Spotify
    Premium; without an active Spotify device Hydra picks one (this PC first) or starts the Spotify app. */
namespace hydra::remote
{
class Spotify
{
public:
    static constexpr int kPort = 6982;
    static constexpr const char* kRedirect = "http://127.0.0.1:6982/callback";

    /** store: the settings file (default %APPDATA%\HydraMixer\Spotify\spotify.xml). */
    explicit Spotify (juce::File store = {});
    ~Spotify();

    struct Status
    {
        juce::String clientId, user, error;
        bool loggedIn = false, loggingIn = false;
        uint32_t version = 0;   // grows on every change
    };
    Status getStatus() const;

    /** A new Client ID logs out (the old refresh token belongs to the old app). */
    void setClientId (const juce::String&);
    /** Opens Spotify's login page in the default browser and waits for the answer (5 min). */
    void login();
    void logout();

    /** A command from a dashboard ({op: "search", q: ...}, see Spotify.cpp). The answer comes on the message
        thread (never after the destructor). */
    using Reply = std::function<void (juce::var)>;
    void request (const juce::var& command, Reply);

    // Parts for the tests.
    static juce::String challengeFor (const juce::String& verifier);   // base64url (SHA-256)
    static juce::var simplify (const juce::var& item, const juce::String& kind);   // one track / album / ...
    static juce::var simplifyPlaylistItems (const juce::var& page);    // GET /playlists/{id}/items (new and old form)

private:
    struct Http { int status = 0; juce::String body; int retryAfter = 0; };
    Http call (const juce::String& method, const juce::String& url, const juce::String& body, bool json, bool retry = true);
    Http api (const juce::String& method, const juce::String& path, const juce::var& body = {});
    bool accessToken (juce::String& token, juce::String& error);
    bool tokenRequest (const juce::String& form, juce::String& error);
    juce::var execute (const juce::var& command);
    juce::var play (const juce::var& command);
    juce::String pickDevice (bool startApp);
    void listenForLogin (juce::String verifier, juce::String state);
    void load();
    void save();
    void changed();
    void run();

    juce::File file;
    mutable std::mutex lock;
    juce::String clientId, refresh, user, error, access;
    double accessUntil = 0;   // ms counter
    bool loggingIn = false;
    uint32_t version = 0;
    std::atomic<bool> loginCancel { false };

    std::condition_variable wake;
    std::deque<std::pair<juce::var, Reply>> jobs;
    bool quit = false;
    std::thread thread, loginThread;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>> (true);
};
} // namespace hydra::remote
