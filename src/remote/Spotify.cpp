#include "Spotify.h"
#include "core/NetCrypto.h"
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>

/*  Commands ({op, ...}) and answers ({ok, error?, ...}); lists are short items (simplify):
      status                          {configured, loggedIn, user}
      login                           opens the login page in the browser of this PC
      search   {q, types?, offset?}   {tracks, albums, artists, playlists}: lists of up to 10 (Development Mode limit)
      playlists {offset?}             {items, next}           the user's playlists (own and followed)
      playlist {id, offset?}          {items, next, hidden}   hidden: Spotify only lists the items of own playlists
      album    {id, offset?}          {items, next}           tracks
      artist   {id}                   {items}                 albums and singles
      liked    {offset?}  albums {offset?}  recent           saved tracks / saved albums / recently played
      devices                         {devices: [{id, name, type, active}]}
      player                          {playing, device, shuffle, repeat, uri, ctx}
      play     {ctx?, uri?, uris?, device?}   ctx = album / playlist / artist, uri = the track to start with
      queue    {uri}   transfer {device}   shuffle {on}   repeat {mode: off|context|track}
    Item: {k: track|album|artist|playlist|episode, id, uri, name, sub, img, dur?, n?, own?} */

namespace hydra::remote
{
namespace
{
constexpr const char* kApi = "https://api.spotify.com/v1";
constexpr const char* kAccounts = "https://accounts.spotify.com";
constexpr const char* kScopes = "playlist-read-private playlist-read-collaborative user-library-read user-read-recently-played "
                                "user-read-playback-state user-modify-playback-state user-read-currently-playing";

double nowMs() { return juce::Time::getMillisecondCounterHiRes(); }

juce::String base64url (const void* data, size_t bytes)
{
    return juce::Base64::toBase64 (data, bytes).replaceCharacter ('+', '-').replaceCharacter ('/', '_').trimCharactersAtEnd ("=");
}

juce::String randomText (int length)
{
    static const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
    juce::String s;
    uint64_t bits = 0;
    for (int i = 0; i < length; ++i)
    {
        if (i % 8 == 0) bits = net::randomU64();
        s << alphabet[(bits & 0xFF) % 66];
        bits >>= 8;
    }
    return s;
}

juce::String enc (const juce::String& s) { return juce::URL::addEscapeChars (s, true); }

juce::var obj() { return juce::var (new juce::DynamicObject()); }
juce::var fail (const juce::String& why)
{
    auto o = obj();
    o.getDynamicObject()->setProperty ("ok", false);
    o.getDynamicObject()->setProperty ("error", why);
    return o;
}

/** The smallest image of at least 120 px (lists show them at ~42 px, 3x on a tablet), else the largest, or "". */
juce::String imageOf (const juce::var& images)
{
    juce::String small, large;
    int smallW = 1 << 30, largeW = -1;
    if (auto* a = images.getArray())
        for (auto& im : *a)
        {
            const int w = im.getProperty ("width", {}).isVoid() || (int) im.getProperty ("width", 0) <= 0 ? 300 : (int) im.getProperty ("width", 0);
            const auto url = im.getProperty ("url", {}).toString();
            if (w >= 120 && w < smallW) { smallW = w; small = url; }
            if (w > largeW) { largeW = w; large = url; }
        }
    return small.isNotEmpty() ? small : large;
}

juce::String namesOf (const juce::var& artists)
{
    juce::StringArray n;
    if (auto* a = artists.getArray())
        for (auto& x : *a) n.add (x.getProperty ("name", {}).toString());
    return n.joinIntoString (", ");
}

/** Spotify's error text ({"error": {"status", "message", "reason"}}) or the HTTP status. */
juce::String errorOf (int status, const juce::String& body)
{
    const auto v = juce::JSON::parse (body);
    const auto e = v.getProperty ("error", {});
    juce::String msg = e.isObject() ? e.getProperty ("message", {}).toString() : e.toString();
    const auto reason = e.isObject() ? e.getProperty ("reason", {}).toString() : juce::String();
    if (reason == "PREMIUM_REQUIRED") return "Starting playback needs Spotify Premium.";
    if (reason == "QUOTA_EXCEEDED")   return "Spotify's request limit for your app is used up. Try again later.";
    if (status == 429)                return "Spotify asks to slow down. Try again in a moment.";
    if (status == 403 && msg.isEmpty()) return "Spotify refused it (is your account added to the app's users on developer.spotify.com?).";
    if (status == 0)                  return "No connection to Spotify.";
    return msg.isNotEmpty() ? msg : "Spotify answered " + juce::String (status);
}

juce::var listOf (juce::Array<juce::var>&& a) { return juce::var (std::move (a)); }
} // namespace

//==============================================================================
juce::String Spotify::challengeFor (const juce::String& verifier)
{
    const auto utf8 = verifier.toStdString();
    uint8_t hash[32] = {};
    BCryptHash (BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, (PUCHAR) utf8.data(), (ULONG) utf8.size(), hash, sizeof (hash));
    return base64url (hash, sizeof (hash));
}

juce::var Spotify::simplify (const juce::var& x, const juce::String& kindIn)
{
    if (! x.isObject()) return {};
    const auto kind = kindIn.isNotEmpty() ? kindIn : x.getProperty ("type", {}).toString();
    auto o = obj();
    auto* d = o.getDynamicObject();
    d->setProperty ("k", kind);
    d->setProperty ("id", x.getProperty ("id", {}));
    d->setProperty ("uri", x.getProperty ("uri", {}));
    d->setProperty ("name", x.getProperty ("name", {}));
    if (kind == "track")
    {
        const auto album = x.getProperty ("album", {});
        d->setProperty ("sub", namesOf (x.getProperty ("artists", {})));
        d->setProperty ("img", imageOf (album.getProperty ("images", {})));
        d->setProperty ("dur", (double) x.getProperty ("duration_ms", 0) / 1000.0);
        if (album.isObject()) { d->setProperty ("album", album.getProperty ("name", {})); d->setProperty ("albumUri", album.getProperty ("uri", {})); }
        if (x.getProperty ("is_playable", true).isBool() && ! (bool) x.getProperty ("is_playable", true)) d->setProperty ("off", true);
    }
    else if (kind == "episode")
    {
        d->setProperty ("sub", x.getProperty ("show", {}).getProperty ("name", {}));
        d->setProperty ("img", imageOf (x.getProperty ("images", {})));
        d->setProperty ("dur", (double) x.getProperty ("duration_ms", 0) / 1000.0);
    }
    else if (kind == "album")
    {
        juce::String sub = namesOf (x.getProperty ("artists", {}));
        const auto date = x.getProperty ("release_date", {}).toString();
        if (date.length() >= 4) sub << (sub.isNotEmpty() ? " · " : "") << date.substring (0, 4);
        d->setProperty ("sub", sub);
        d->setProperty ("img", imageOf (x.getProperty ("images", {})));
        d->setProperty ("n", x.getProperty ("total_tracks", {}));
    }
    else if (kind == "artist")
    {
        d->setProperty ("sub", "Artist");
        d->setProperty ("img", imageOf (x.getProperty ("images", {})));
    }
    else if (kind == "playlist")
    {
        const auto owner = x.getProperty ("owner", {});
        d->setProperty ("sub", owner.getProperty ("display_name", owner.getProperty ("id", {})));
        d->setProperty ("owner", owner.getProperty ("id", {}));
        d->setProperty ("img", imageOf (x.getProperty ("images", {})));
        // the number of items: "items" since February 2026, "tracks" before
        auto count = x.getProperty ("items", {});
        if (! count.isObject()) count = x.getProperty ("tracks", {});
        if (count.isObject()) d->setProperty ("n", count.getProperty ("total", {}));
    }
    return o;
}

juce::var Spotify::simplifyPlaylistItems (const juce::var& page)
{
    juce::Array<juce::var> out;
    if (auto* a = page.getProperty ("items", {}).getArray())
        for (auto& e : *a)
        {
            auto t = e.getProperty ("item", {});            // since February 2026
            if (! t.isObject()) t = e.getProperty ("track", {});
            if (! t.isObject() || t.getProperty ("uri", {}).toString().startsWith ("spotify:local:")) continue;
            out.add (simplify (t, {}));
        }
    return listOf (std::move (out));
}

//==============================================================================
Spotify::Spotify (juce::File store)
    : file (store != juce::File() ? store : appDataDir().getChildFile ("Spotify").getChildFile ("spotify.xml"))
{
    load();
    thread = std::thread ([this] { run(); });
}

Spotify::~Spotify()
{
    *alive = false;
    loginCancel = true;
    {
        std::lock_guard<std::mutex> l (lock);
        quit = true;
    }
    wake.notify_all();
    if (thread.joinable()) thread.join();
    if (loginThread.joinable()) loginThread.join();
}

void Spotify::load()
{
    auto xml = juce::XmlDocument::parse (file);
    if (xml == nullptr) return;
    std::lock_guard<std::mutex> l (lock);
    clientId = xml->getStringAttribute ("clientId").trim();
    user = xml->getStringAttribute ("user");
    refresh = net::unprotectForUser (xml->getStringAttribute ("refresh"));
}

void Spotify::save()
{
    juce::XmlElement xml ("HYDRASPOTIFY");
    {
        std::lock_guard<std::mutex> l (lock);
        xml.setAttribute ("clientId", clientId);
        xml.setAttribute ("user", user);
        if (refresh.isNotEmpty()) xml.setAttribute ("refresh", net::protectForUser (refresh));
    }
    file.getParentDirectory().createDirectory();
    const auto tmp = file.getSiblingFile ("spotify.tmp");
    if (xml.writeTo (tmp) ) tmp.moveFileTo (file);
}

void Spotify::changed()
{
    std::lock_guard<std::mutex> l (lock);
    ++version;
}

Spotify::Status Spotify::getStatus() const
{
    std::lock_guard<std::mutex> l (lock);
    Status s;
    s.clientId = clientId;
    s.user = user;
    s.error = error;
    s.loggedIn = refresh.isNotEmpty();
    s.loggingIn = loggingIn;
    s.version = version;
    return s;
}

void Spotify::setClientId (const juce::String& id)
{
    const auto v = id.trim();
    {
        std::lock_guard<std::mutex> l (lock);
        if (v == clientId) return;
        clientId = v;
        refresh = access = user = error = {};
        accessUntil = 0;
    }
    save();
    changed();
}

void Spotify::logout()
{
    {
        std::lock_guard<std::mutex> l (lock);
        refresh = access = user = error = {};
        accessUntil = 0;
    }
    loginCancel = true;
    save();
    changed();
    logLine ("Spotify: logged out");
}

void Spotify::login()
{
    juce::String id;
    {
        std::lock_guard<std::mutex> l (lock);
        id = clientId;
        if (id.isEmpty()) { error = "Enter the Client ID of your Spotify app first."; ++version; return; }
    }
    loginCancel = true;   // an older login that still waits gives up
    if (loginThread.joinable()) loginThread.join();
    loginCancel = false;

    const auto verifier = randomText (64), state = randomText (24);
    {
        std::lock_guard<std::mutex> l (lock);
        loggingIn = true;
        error = {};
        ++version;
    }
    loginThread = std::thread ([this, verifier, state] { listenForLogin (verifier, state); });

    const juce::String url = juce::String (kAccounts) + "/authorize?response_type=code&client_id=" + enc (id)
        + "&redirect_uri=" + enc (kRedirect) + "&code_challenge_method=S256&code_challenge=" + challengeFor (verifier)
        + "&scope=" + enc (kScopes) + "&state=" + state;
    juce::URL (url).launchInDefaultBrowser();
}

void Spotify::listenForLogin (juce::String verifier, juce::String state)
{
    auto finish = [this] (const juce::String& why)
    {
        {
            std::lock_guard<std::mutex> l (lock);
            loggingIn = false;
            error = why;
            ++version;
        }
        if (why.isNotEmpty()) logLine ("Spotify: login failed: " + why);
    };

    juce::StreamingSocket listener;
    if (! listener.createListener (kPort, "127.0.0.1"))
    {
        finish ("Port " + juce::String (kPort) + " is in use by another program.");
        return;
    }
    const double until = nowMs() + 5 * 60 * 1000;
    while (! loginCancel.load())
    {
        if (nowMs() > until) { finish ("The login took too long. Try again."); return; }
        if (listener.waitUntilReady (true, 300) != 1) continue;
        std::unique_ptr<juce::StreamingSocket> c (listener.waitForNextConnection());
        if (c == nullptr) continue;

        // The request line ("GET /callback?code=...&state=... HTTP/1.1") is all we need.
        juce::String head;
        char buf[4096];
        for (int tries = 0; tries < 20 && ! head.contains ("\r\n\r\n"); ++tries)
        {
            if (c->waitUntilReady (true, 250) != 1) continue;
            const int r = c->read (buf, sizeof (buf), false);
            if (r <= 0) break;
            head += juce::String::fromUTF8 (buf, r);
            if (head.length() > 16384) break;
        }
        const auto target = head.upToFirstOccurrenceOf ("\r\n", false, false).fromFirstOccurrenceOf (" ", false, false)
                                .upToLastOccurrenceOf (" ", false, false);
        auto reply = [&c] (const juce::String& status, const juce::String& text)
        {
            const juce::String page = "<!doctype html><meta charset=utf-8><title>Hydra Mixer</title>"
                "<body style=\"font:16px system-ui;background:#16191f;color:#e8ebf0;display:grid;place-items:center;height:90vh\">"
                "<div style=\"text-align:center\"><h2>" + text + "</h2><p style=\"color:#8f98a9\">You can close this window.</p></div>";
            const auto bodyUtf8 = page.toStdString();
            const auto msg = "HTTP/1.1 " + status.toStdString() + "\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: "
                           + std::to_string (bodyUtf8.size()) + "\r\nConnection: close\r\n\r\n" + bodyUtf8;
            c->write (msg.data(), (int) msg.size());
        };
        if (! target.startsWith ("/callback"))
        {
            reply ("404 Not Found", "Not found");
            continue;
        }
        juce::StringPairArray q;
        for (auto& kv : juce::StringArray::fromTokens (target.fromFirstOccurrenceOf ("?", false, false), "&", {}))
            q.set (juce::URL::removeEscapeChars (kv.upToFirstOccurrenceOf ("=", false, false)),
                   juce::URL::removeEscapeChars (kv.fromFirstOccurrenceOf ("=", false, false).replace ("+", " ")));
        if (q["state"] != state) { reply ("400 Bad Request", "This answer does not belong to Hydra's login."); continue; }
        if (q["error"].isNotEmpty())
        {
            reply ("200 OK", "Spotify was not connected.");
            finish (q["error"] == "access_denied" ? "You did not allow Hydra to use Spotify." : "Spotify: " + q["error"]);
            return;
        }
        juce::String id;
        { std::lock_guard<std::mutex> l (lock); id = clientId; }
        juce::String why;
        const bool ok = tokenRequest ("grant_type=authorization_code&code=" + enc (q["code"]) + "&redirect_uri=" + enc (kRedirect)
                                      + "&client_id=" + enc (id) + "&code_verifier=" + verifier, why);
        if (! ok)
        {
            reply ("200 OK", "Spotify was not connected.");
            finish (why);
            return;
        }
        // who logged in (shown in the settings)
        const auto me = api ("GET", "/me");
        const auto v = juce::JSON::parse (me.body);
        {
            std::lock_guard<std::mutex> l (lock);
            user = v.getProperty ("display_name", v.getProperty ("id", "")).toString();
        }
        save();
        reply ("200 OK", "Hydra Mixer is connected to Spotify.");
        finish ({});
        logLine ("Spotify: logged in" + (me.status == 200 ? juce::String() : " (profile: " + errorOf (me.status, me.body) + ")"));
        return;
    }
    finish ({});
}

//==============================================================================
Spotify::Http Spotify::call (const juce::String& method, const juce::String& url, const juce::String& body, bool json, bool retry)
{
    Http h;
    juce::String headers;
    juce::String token;
    if (url.startsWith (kApi))
    {
        juce::String why;
        if (! accessToken (token, why)) { h.status = 401; h.body = "{\"error\":{\"message\":\"" + why.replace ("\"", "'") + "\"}}"; return h; }
        headers << "Authorization: Bearer " << token << "\r\n";
    }
    juce::URL u (url);
    const bool hasBody = method != "GET";
    if (hasBody)
    {
        u = u.withPOSTData (body);
        headers << "Content-Type: " << (json ? "application/json" : "application/x-www-form-urlencoded") << "\r\n";
    }
    juce::StringPairArray response;
    auto in = u.createInputStream (juce::URL::InputStreamOptions (juce::URL::ParameterHandling::inAddress)
                                     .withExtraHeaders (headers)
                                     .withConnectionTimeoutMs (12000)
                                     .withNumRedirectsToFollow (2)
                                     .withStatusCode (&h.status)
                                     .withResponseHeaders (&response)
                                     .withHttpRequestCmd (method));
    if (in == nullptr) { h.status = 0; return h; }
    h.body = in->readEntireStreamAsString();
    h.retryAfter = response.getValue ("Retry-After", response.getValue ("retry-after", "0")).getIntValue();

    // An expired token (Spotify can end it early): get a new one once.
    if (h.status == 401 && retry && token.isNotEmpty())
    {
        { std::lock_guard<std::mutex> l (lock); access = {}; accessUntil = 0; }
        return call (method, url, body, json, false);
    }
    // Too many requests: wait a short Retry-After once.
    if (h.status == 429 && retry && h.retryAfter > 0 && h.retryAfter <= 3)
    {
        juce::Thread::sleep (h.retryAfter * 1000);
        return call (method, url, body, json, false);
    }
    return h;
}

Spotify::Http Spotify::api (const juce::String& method, const juce::String& path, const juce::var& body)
{
    auto h = call (method, juce::String (kApi) + path, body.isVoid() ? juce::String() : juce::JSON::toString (body, true), true);
    // Development Mode lowered some limits (search: 10): a too large limit is answered with 400, try smaller ones.
    for (const char* smaller : { "limit=20", "limit=10" })
        if (h.status == 400 && path.contains ("limit=50") && errorOf (h.status, h.body).containsIgnoreCase ("limit"))
            h = call (method, juce::String (kApi) + path.replace ("limit=50", smaller), {}, true);
    return h;
}

bool Spotify::tokenRequest (const juce::String& form, juce::String& why)
{
    const auto h = call ("POST", juce::String (kAccounts) + "/api/token", form, false);
    const auto v = juce::JSON::parse (h.body);
    const auto token = v.getProperty ("access_token", {}).toString();
    if (h.status != 200 || token.isEmpty())
    {
        const auto e = v.getProperty ("error", {}).toString();
        why = h.status == 0 ? "No connection to Spotify."
            : e == "invalid_grant" ? "Spotify ended the login. Log in again."
            : e == "invalid_client" ? "Spotify does not know this Client ID."
            : "Spotify: " + v.getProperty ("error_description", e.isNotEmpty() ? e : juce::String (h.status)).toString();
        if (e == "invalid_grant")
        {
            std::lock_guard<std::mutex> l (lock);
            refresh = {};
        }
        return false;
    }
    std::lock_guard<std::mutex> l (lock);
    access = token;
    accessUntil = nowMs() + ((double) v.getProperty ("expires_in", 3600) - 60.0) * 1000.0;
    const auto r = v.getProperty ("refresh_token", {}).toString();
    if (r.isNotEmpty()) refresh = r;
    return true;
}

bool Spotify::accessToken (juce::String& token, juce::String& why)
{
    juce::String id, r;
    {
        std::lock_guard<std::mutex> l (lock);
        if (access.isNotEmpty() && nowMs() < accessUntil) { token = access; return true; }
        id = clientId;
        r = refresh;
    }
    if (r.isEmpty()) { why = "Not logged in to Spotify (Hydra: Settings > Network > Phone & Tablet)."; return false; }
    const auto before = r;
    if (! tokenRequest ("grant_type=refresh_token&refresh_token=" + enc (r) + "&client_id=" + enc (id), why))
    {
        if (getStatus().loggedIn == false) { save(); changed(); logLine ("Spotify: " + why); }
        return false;
    }
    bool rotated;
    {
        std::lock_guard<std::mutex> l (lock);
        token = access;
        rotated = refresh != before;
    }
    if (rotated) save();   // Spotify may hand out a new refresh token: the old one stops working
    return true;
}

//==============================================================================
void Spotify::request (const juce::var& command, Reply reply)
{
    {
        std::lock_guard<std::mutex> l (lock);
        if (jobs.size() > 64) jobs.pop_front();   // a phone that floods: the oldest are dropped
        jobs.emplace_back (command, std::move (reply));
    }
    wake.notify_one();
}

void Spotify::run()
{
    for (;;)
    {
        std::pair<juce::var, Reply> job;
        {
            std::unique_lock<std::mutex> l (lock);
            wake.wait (l, [this] { return quit || ! jobs.empty(); });
            if (quit) return;
            job = std::move (jobs.front());
            jobs.pop_front();
        }
        auto result = execute (job.first);
        if (! result.isObject()) result = fail ("Unknown command");
        juce::MessageManager::callAsync ([alive = alive, reply = std::move (job.second), result]
        {
            if (alive->load() && reply) reply (result);
        });
    }
}

juce::var Spotify::execute (const juce::var& c)
{
    const auto op = c.getProperty ("op", {}).toString();
    const int offset = juce::jlimit (0, 100000, (int) c.getProperty ("offset", 0));
    const auto id = c.getProperty ("id", {}).toString().retainCharacters ("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789");
    auto ok = obj();
    auto* d = ok.getDynamicObject();
    d->setProperty ("ok", true);

    if (op == "status")
    {
        const auto s = getStatus();
        d->setProperty ("configured", s.clientId.isNotEmpty());
        d->setProperty ("loggedIn", s.loggedIn);
        d->setProperty ("loggingIn", s.loggingIn);
        d->setProperty ("user", s.user);
        if (s.error.isNotEmpty()) d->setProperty ("error", s.error);
        return ok;
    }
    if (op == "login")
    {
        juce::MessageManager::callAsync ([this, alive = alive] { if (alive->load()) login(); });
        d->setProperty ("msg", "Continue in the browser on the PC.");
        return ok;
    }

    // A page of a list ({items: [...], next}) with each entry taken from `field` (or the entry itself).
    auto page = [&] (const juce::String& path, const juce::String& field, const juce::String& kind) -> juce::var
    {
        const auto h = api ("GET", path);
        if (h.status != 200) return fail (errorOf (h.status, h.body));
        const auto v = juce::JSON::parse (h.body);
        juce::Array<juce::var> items;
        juce::StringArray seen;
        if (auto* a = v.getProperty ("items", {}).getArray())
            for (auto& e : *a)
            {
                const auto x = field.isEmpty() ? e : e.getProperty (field.toRawUTF8(), {});
                if (! x.isObject()) continue;
                const auto uri = x.getProperty ("uri", {}).toString();
                if (op == "recent") { if (seen.contains (uri)) continue; seen.add (uri); }
                items.add (simplify (x, kind));
            }
        d->setProperty ("items", listOf (std::move (items)));
        d->setProperty ("next", v.getProperty ("next", {}).isString());
        d->setProperty ("offset", offset + (int) v.getProperty ("limit", 50));
        return ok;
    };

    if (op == "search")
    {
        const auto q = c.getProperty ("q", {}).toString().trim().substring (0, 200);
        if (q.isEmpty()) return ok;
        juce::StringArray types;
        for (auto& t : juce::StringArray::fromTokens (c.getProperty ("types", "track,album,artist,playlist").toString(), ",", {}))
            if (juce::StringArray { "track", "album", "artist", "playlist" }.contains (t)) types.add (t);
        if (types.isEmpty()) types = { "track", "album", "artist", "playlist" };
        const auto h = api ("GET", "/search?q=" + enc (q) + "&type=" + types.joinIntoString (",") + "&limit=10&offset=" + juce::String (offset));
        if (h.status != 200) return fail (errorOf (h.status, h.body));
        const auto v = juce::JSON::parse (h.body);
        for (auto& t : types)
        {
            const auto sec = v.getProperty ((t + "s").toRawUTF8(), {});
            juce::Array<juce::var> items;
            if (auto* a = sec.getProperty ("items", {}).getArray())
                for (auto& x : *a) if (x.isObject()) items.add (simplify (x, t));   // Spotify sends null for hidden playlists
            d->setProperty ((t + "s").toRawUTF8(), listOf (std::move (items)));
            d->setProperty ((t + "sNext").toRawUTF8(), sec.getProperty ("next", {}).isString());
        }
        d->setProperty ("q", q);
        return ok;
    }
    const juce::String at = "offset=" + juce::String (offset);
    if (op == "playlists") return page ("/me/playlists?limit=50&" + at, {}, "playlist");
    if (op == "liked")     return page ("/me/tracks?limit=50&" + at, "track", "track");
    if (op == "albums")    return page ("/me/albums?limit=50&" + at, "album", "album");
    if (op == "recent")    return page ("/me/player/recently-played?limit=50", "track", "track");
    if (op == "artist")    return id.isEmpty() ? fail ("No artist") : page ("/artists/" + id + "/albums?include_groups=album,single&limit=50&" + at, {}, "album");
    if (op == "album")     return id.isEmpty() ? fail ("No album") : page ("/albums/" + id + "/tracks?limit=50&" + at, {}, "track");
    if (op == "playlist")
    {
        if (id.isEmpty()) return fail ("No playlist");
        auto h = api ("GET", "/playlists/" + id + "/items?limit=50&" + at);
        if (h.status == 404) h = api ("GET", "/playlists/" + id + "/tracks?limit=50&" + at);   // before February 2026
        if (h.status == 403) { d->setProperty ("items", juce::Array<juce::var>()); d->setProperty ("hidden", true); return ok; }
        if (h.status != 200) return fail (errorOf (h.status, h.body));
        const auto v = juce::JSON::parse (h.body);
        d->setProperty ("items", simplifyPlaylistItems (v));
        d->setProperty ("hidden", ! v.getProperty ("items", {}).isArray());
        d->setProperty ("next", v.getProperty ("next", {}).isString());
        d->setProperty ("offset", offset + 50);
        return ok;
    }
    if (op == "devices")
    {
        const auto h = api ("GET", "/me/player/devices");
        if (h.status != 200) return fail (errorOf (h.status, h.body));
        juce::Array<juce::var> list;
        if (auto* a = juce::JSON::parse (h.body).getProperty ("devices", {}).getArray())
            for (auto& x : *a)
            {
                if ((bool) x.getProperty ("is_restricted", false)) continue;
                auto o = obj();
                for (auto* k : { "id", "name", "type" }) o.getDynamicObject()->setProperty (k, x.getProperty (k, {}));
                o.getDynamicObject()->setProperty ("active", x.getProperty ("is_active", false));
                list.add (o);
            }
        d->setProperty ("devices", listOf (std::move (list)));
        return ok;
    }
    if (op == "player")
    {
        const auto h = api ("GET", "/me/player");
        if (h.status == 204) { d->setProperty ("idle", true); return ok; }
        if (h.status != 200) return fail (errorOf (h.status, h.body));
        const auto v = juce::JSON::parse (h.body);
        d->setProperty ("playing", v.getProperty ("is_playing", false));
        d->setProperty ("shuffle", v.getProperty ("shuffle_state", false));
        d->setProperty ("repeat", v.getProperty ("repeat_state", "off"));
        d->setProperty ("device", v.getProperty ("device", {}).getProperty ("name", {}));
        d->setProperty ("deviceId", v.getProperty ("device", {}).getProperty ("id", {}));
        d->setProperty ("uri", v.getProperty ("item", {}).getProperty ("uri", {}));
        d->setProperty ("ctx", v.getProperty ("context", {}).getProperty ("uri", {}));
        return ok;
    }
    if (op == "play") return play (c);

    // Simple player commands: the active device (or none: Spotify picks).
    juce::String path, method = "PUT";
    juce::var body;
    if (op == "queue")
    {
        const auto uri = c.getProperty ("uri", {}).toString();
        if (! uri.startsWith ("spotify:")) return fail ("No track");
        path = "/me/player/queue?uri=" + enc (uri);
        method = "POST";
    }
    else if (op == "transfer")
    {
        auto b = obj();
        juce::Array<juce::var> ids;
        ids.add (c.getProperty ("device", {}).toString());
        b.getDynamicObject()->setProperty ("device_ids", ids);
        b.getDynamicObject()->setProperty ("play", c.getProperty ("play", true));
        path = "/me/player";
        body = b;
    }
    else if (op == "shuffle") path = "/me/player/shuffle?state=" + juce::String ((bool) c.getProperty ("on", false) ? "true" : "false");
    else if (op == "repeat")
    {
        const auto m = c.getProperty ("mode", "off").toString();
        path = "/me/player/repeat?state=" + (juce::StringArray { "off", "context", "track" }.contains (m) ? m : juce::String ("off"));
    }
    else return fail ("Unknown command " + op);

    auto h = api (method, path, body);
    if (h.status == 404 && op != "transfer")   // no active device: pick one and try again
    {
        const auto dev = pickDevice (false);
        if (dev.isNotEmpty()) h = api (method, path + (path.contains ("?") ? "&" : "?") + "device_id=" + enc (dev), body);
    }
    if (h.status >= 300) return fail (errorOf (h.status, h.body));
    return ok;
}

juce::String Spotify::pickDevice (bool startApp)
{
    auto list = [this]
    {
        const auto h = api ("GET", "/me/player/devices");
        return h.status == 200 ? juce::JSON::parse (h.body).getProperty ("devices", {}) : juce::var();
    };
    auto choose = [] (const juce::var& devices) -> juce::String
    {
        auto* a = devices.getArray();
        if (a == nullptr || a->isEmpty()) return {};
        const auto pc = juce::SystemStats::getComputerName();
        juce::String computer;
        for (auto& x : *a)
        {
            if ((bool) x.getProperty ("is_restricted", false)) continue;
            if ((bool) x.getProperty ("is_active", false)) return x.getProperty ("id", {}).toString();
            if (x.getProperty ("name", {}).toString().equalsIgnoreCase (pc)) return x.getProperty ("id", {}).toString();
            if (computer.isEmpty() && x.getProperty ("type", {}).toString() == "Computer") computer = x.getProperty ("id", {}).toString();
        }
        return computer.isNotEmpty() ? computer : (*a)[0].getProperty ("id", {}).toString();
    };
    auto dev = choose (list());
    if (dev.isNotEmpty() || ! startApp) return dev;

    // No Spotify running anywhere: start the Spotify app on this PC (its URL scheme) and wait until it shows up.
    ShellExecuteW (nullptr, L"open", L"spotify:", nullptr, nullptr, SW_SHOWMINNOACTIVE);
    for (int i = 0; i < 15 && ! quit; ++i)
    {
        juce::Thread::sleep (1000);
        dev = choose (list());
        if (dev.isNotEmpty()) return dev;
    }
    return {};
}

juce::var Spotify::play (const juce::var& c)
{
    auto b = obj();
    auto* d = b.getDynamicObject();
    const auto ctx = c.getProperty ("ctx", {}).toString();
    const auto uri = c.getProperty ("uri", {}).toString();
    if (ctx.startsWith ("spotify:"))
    {
        d->setProperty ("context_uri", ctx);
        if (uri.startsWith ("spotify:") && ! ctx.startsWith ("spotify:artist:"))
        {
            auto off = obj();
            off.getDynamicObject()->setProperty ("uri", uri);
            d->setProperty ("offset", off);
        }
    }
    else
    {
        juce::Array<juce::var> uris;
        if (auto* a = c.getProperty ("uris", {}).getArray())
            for (auto& x : *a) if (uris.size() < 100 && x.toString().startsWith ("spotify:")) uris.add (x.toString());
        if (uris.isEmpty() && uri.startsWith ("spotify:")) uris.add (uri);
        if (uris.isEmpty()) return fail ("Nothing to play");
        d->setProperty ("uris", uris);
    }

    juce::String dev = c.getProperty ("device", {}).toString();
    auto path = [&dev] { return juce::String ("/me/player/play") + (dev.isNotEmpty() ? "?device_id=" + enc (dev) : juce::String()); };
    auto h = api ("PUT", path(), b);
    if (h.status == 404 || (h.status == 502 && dev.isEmpty()))
    {
        dev = pickDevice (true);
        if (dev.isEmpty()) return fail ("No Spotify app is running. Start Spotify on the PC (or the phone) and try again.");
        h = api ("PUT", path(), b);
    }
    if (h.status >= 300) return fail (errorOf (h.status, h.body));
    auto ok = obj();
    ok.getDynamicObject()->setProperty ("ok", true);
    return ok;
}
} // namespace hydra::remote
