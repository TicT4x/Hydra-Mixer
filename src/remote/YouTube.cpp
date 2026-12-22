#include "YouTube.h"
#include "engine/IoStreams.h"
#include <windows.h>

/*  YouTube widget, protocol with the dashboard (RemoteControl forwards):
      phone -> Hydra
        "clock"   {c}                     -> {t: "clock", c, s: Hydra's epochMs()}  (the phone estimates the offset
                                          of its clock from the answer with the shortest round trip)
        "yt"      {on}                    a dashboard shows the widget (Edge gets ready) or not any more
        "yt.sync" {id, pos, at, rate, p, off}   the phone's player: video id, position pos (s) at Hydra time at (ms),
                                          playing p, rate, off = ms Hydra plays ahead (its sound arrives later)
        "yt.list" {req, kind, q}          -> {t: "yt.list", req, ok, items | err}   videos for the browser
        "yt.do"   {a}                     "signin", "close", "start"
        "yt.route" {ch}                   the input that records YouTube (RemoteControl::routeYouTube)
      Hydra -> phone
        "yt"      {running, starting, signingIn, signedIn, error, input, id, loaded, st, time, dur, drift, title, ad}

    DevTools over a pipe: Chromium reads commands from file descriptor 3 and writes answers / events to 4, every
    message JSON ending with a 0 byte. On Windows these descriptors come from the C runtime's inherited-handle table
    (STARTUPINFO lpReserved2: int count, count flag bytes, count HANDLEs), the same way libuv passes them. */

namespace hydra::remote
{
namespace
{
std::atomic<uint32_t> gPid { 0 };

double nowMs() { return juce::Time::getMillisecondCounterHiRes(); }

juce::var obj (std::initializer_list<std::pair<const char*, juce::var>> props)
{
    auto* o = new juce::DynamicObject();
    for (auto& [k, v] : props) o->setProperty (k, v);
    return juce::var (o);
}

juce::String quoteArg (const juce::String& s) { return "\"" + s.replace ("\"", "\\\"") + "\""; }

/** Keeps the page's video on the tablet's time. Installed in every document of the page (and evaluated once more
    with each update: it does nothing when it is there already). Every 100 ms:
      - wrong video: on a watch page YouTube's own player loads it (no page load), else Hydra navigates (S.nav)
      - an ad, buffering, seeking: wait
      - paused: pause at the position
      - playing: a difference over 0.2 s seeks (to the goal + the time a seek took last time, S.lag, learned 0.7 s
        after each seek; still off by more than 60 ms then: seek again with what was learned); smaller ones change
        the rate by up to 3 % (YouTube keeps the pitch), under 15 ms: exact rate.
    Picture quality: the lowest (Hydra only uses the sound; YouTube's sound does not depend on it). */
const char* const kSyncJs = R"JS((() => {
  if (window.__hy) return;
  const S = window.__hy = { tg: null, lag: 0.12, seekAt: 0, check: 0, drift: 0, st: 'idle', loadAt: 0, q: '', nav: false };
  const mpOf = () => document.getElementById('movie_player');
  S.vid = () => document.querySelector('#movie_player video') || document.querySelector('video');
  S.idOf = () => {
    if (window.__hyIdOf) return window.__hyIdOf();
    const mp = mpOf();
    try { const d = mp && mp.getVideoData && mp.getVideoData(); if (d && d.video_id) return d.video_id; } catch (e) {}
    try { return new URL(location.href).searchParams.get('v') || ''; } catch (e) { return ''; }
  };
  const goalOf = (tg, now) => tg.pos + (tg.playing ? (now - tg.at + (tg.off || 0)) / 1000 * tg.rate : 0);
  S.step = () => {
    const tg = S.tg, v = S.vid(), mp = mpOf(), now = Date.now();
    S.nav = false;
    const ok = document.querySelector('yt-confirm-dialog-renderer #confirm-button button');   // "Video paused. Continue watching?"
    if (ok && ok.offsetParent) ok.click();
    if (!tg) { S.st = 'idle'; return; }
    if (!tg.id) { if (v && !v.paused) v.pause(); S.st = 'stopped'; return; }
    if (S.idOf() !== tg.id) {
      if (mp && mp.loadVideoById && location.pathname === '/watch') {
        if (now - S.loadAt > 5000) { S.loadAt = now; try { mp.loadVideoById({ videoId: tg.id, startSeconds: Math.max(0, goalOf(tg, now)) }); } catch (e) { S.nav = true; } }
      } else S.nav = true;
      S.st = 'loading'; return;
    }
    if (!v) { S.st = 'loading'; return; }
    if (mp && mp.classList.contains('ad-showing')) { S.st = 'ad'; return; }
    if (S.q !== tg.id && mp && mp.setPlaybackQualityRange) { try { mp.setPlaybackQualityRange('tiny', 'tiny'); S.q = tg.id; } catch (e) {} }
    if (v.seeking || v.readyState < 2) { S.st = 'buffering'; return; }
    const goal = goalOf(tg, now), dur = isFinite(v.duration) ? v.duration : 1e9;
    if (goal >= dur - 0.05) { if (!v.paused) v.pause(); S.st = 'ended'; return; }
    if (!tg.playing) {
      if (!v.paused) v.pause();
      if (v.playbackRate !== tg.rate) v.playbackRate = tg.rate;
      if (Math.abs(v.currentTime - goal) > 0.25) v.currentTime = Math.max(0, goal);
      S.drift = 0; S.st = 'paused'; return;
    }
    const seek = () => { v.currentTime = Math.max(0, goal + S.lag); S.seekAt = now; S.check = now + 700; S.dm = null; v.playbackRate = tg.rate; };
    if (v.paused) { seek(); const p = v.play(); if (p && p.catch) p.catch(() => {}); S.st = 'starting'; return; }
    const d = v.currentTime - goal;
    // currentTime moves in steps of the audio callbacks (10-20 ms): smoothed for the rate, raw for big jumps
    S.dm = S.dm == null ? d : S.dm * 0.75 + d * 0.25;
    S.drift = S.dm;
    let again = false;
    if (S.check && now >= S.check) {
      S.check = 0;
      if (Math.abs(d) < 1.5) S.lag = Math.max(0, Math.min(1.5, S.lag - d));
      again = Math.abs(d) > 0.06 && (S.retries = (S.retries || 0) + 1) <= 3;
      if (Math.abs(d) <= 0.06) S.retries = 0;
    }
    if (again || (Math.abs(d) > 0.2 && now - S.seekAt > 1200)) { if (!again) S.retries = 0; seek(); S.st = 'seeking'; return; }
    const r = Math.abs(S.dm) < 0.012 ? tg.rate : tg.rate * (1 - Math.max(-0.03, Math.min(0.03, S.dm * 0.5)));
    if (Math.abs(v.playbackRate - r) > 0.0005) v.playbackRate = r;
    S.st = 'playing';
  };
  // The sound goes to Hydra, not to Windows: the video's audio is taken into Web Audio (it then no longer plays by
  // itself), read in blocks of 1024 frames and handed to Hydra (binding hydraPcm: base64 of float32 stereo). The
  // context has no output device where Edge allows that, else it plays zeros.
  S.tap = () => {
    const v = S.vid();
    if (!v || v === S.tapEl || typeof window.hydraPcm !== 'function') return;
    try {
      if (!S.ctx) {
        S.ctx = new AudioContext({ sampleRate: 48000, latencyHint: 'interactive' });
        if (S.ctx.setSinkId) S.ctx.setSinkId({ type: 'none' }).catch(() => {});
        S.node = S.ctx.createScriptProcessor(1024, 2, 2);
        const zero = S.ctx.createGain(); zero.gain.value = 0;
        S.node.connect(zero).connect(S.ctx.destination);
        const buf = new Float32Array(2048), bytes = new Uint8Array(buf.buffer);
        S.node.onaudioprocess = e => {
          const ib = e.inputBuffer, l = ib.getChannelData(0), r = ib.numberOfChannels > 1 ? ib.getChannelData(1) : l;
          for (let i = 0; i < 1024; ++i) { buf[2 * i] = l[i]; buf[2 * i + 1] = r[i]; }
          let bin = '';
          for (let i = 0; i < bytes.length; i += 4096) bin += String.fromCharCode.apply(null, bytes.subarray(i, i + 4096));
          window.hydraPcm(btoa(bin));
        };
      }
      const src = S.ctx.createMediaElementSource(v);
      src.connect(S.node);
      S.tapEl = v; S.tapErr = '';
      if (S.ctx.state !== 'running') S.ctx.resume().catch(() => {});
    } catch (e) { S.tapErr = String(e); }
  };
  setInterval(() => { S.tap(); S.step(); }, 100);
})())JS";

/** Sets the target (%TG% JSON or null) and returns the page's state. */
const char* const kUpdateJs = R"JS(((tg) => {
  const S = window.__hy;
  if (!S) return null;
  if (tg !== undefined) { S.tg = tg; S.step(); }
  const v = S.vid(), mp = document.getElementById('movie_player');
  let title = '';
  try { const d = mp && mp.getVideoData && mp.getVideoData(); title = (d && d.title) || ''; } catch (e) {}
  if (!title) title = document.title.replace(/ - YouTube$/, '');
  return { id: S.idOf(), st: S.st, nav: S.nav, c: v ? v.currentTime : 0, d: v && isFinite(v.duration) ? v.duration : 0,
           p: v ? v.paused : true, a: !!(mp && mp.classList.contains('ad-showing')), dr: S.drift, t: title, h: location.hostname,
           tap: S.tapEl ? (S.ctx ? S.ctx.state : '') : (S.tapErr || 'none') };
})(%TG%))JS";

/** ytInitialData of a YouTube page -> short entries. YouTube's pages hold their content in two shapes: the older
    renderers (videoRenderer, playlistRenderer ...: an object with videoId / playlistId and a title) and the newer
    lockupViewModel (contentId + contentType). Shorts are left out (they do not play in the embedded player the same
    way, and are not what one looks for here). */
const char* const kParseJs = R"JS(((data) => {
  const out = [], seen = new Set();
  const txt = t => !t ? '' : typeof t === 'string' ? t : t.simpleText || t.content || (t.runs ? t.runs.map(r => r.text).join('') : '');
  const firstImg = (x, d) => {
    if (!x || typeof x !== 'object' || d > 14) return '';
    if (typeof x.url === 'string' && /ytimg|ggpht|googleusercontent/.test(x.url)) return x.url;
    for (const k in x) { const u = firstImg(x[k], d + 1); if (u) return u; }
    return '';
  };
  const badge = (x, d) => {
    if (!x || typeof x !== 'object' || d > 14) return '';
    if (x.thumbnailBadgeViewModel && x.thumbnailBadgeViewModel.text) return x.thumbnailBadgeViewModel.text;
    for (const k in x) { const b = badge(x[k], d + 1); if (b) return b; }
    return '';
  };
  const skip = { reelShelfRenderer: 1, reelItemRenderer: 1, shortsLockupViewModel: 1, topbar: 1, frameworkUpdates: 1, responseContext: 1 };
  const push = e => { if (out.length < 100 && e.name) out.push(e); };
  const walk = (o, depth) => {
    if (!o || typeof o !== 'object' || depth > 60 || out.length >= 100) return;
    if (Array.isArray(o)) { for (const x of o) walk(x, depth + 1); return; }
    if (typeof o.videoId === 'string' && (o.title || o.headline) && (o.thumbnail || o.lengthText || o.thumbnailOverlays)) {
      if (!seen.has(o.videoId)) {
        seen.add(o.videoId);
        const live = JSON.stringify(o.badges || o.thumbnailOverlays || '').includes('LIVE');
        push({ k: 'video', id: o.videoId, name: txt(o.title) || txt(o.headline), by: txt(o.ownerText || o.shortBylineText || o.longBylineText),
               sub: [txt(o.shortViewCountText || o.viewCountText), txt(o.publishedTimeText)].filter(Boolean).join(' · '),
               dur: txt(o.lengthText) || (live ? 'LIVE' : ''), img: 'https://i.ytimg.com/vi/' + o.videoId + '/mqdefault.jpg' });
      }
      return;
    }
    if (typeof o.playlistId === 'string' && o.title && (o.videoCount || o.videoCountText || o.thumbnails || o.thumbnail || o.thumbnailRenderer)) {
      if (!seen.has('p' + o.playlistId)) {
        seen.add('p' + o.playlistId);
        push({ k: 'playlist', id: o.playlistId, name: txt(o.title), by: txt(o.shortBylineText || o.longBylineText),
               sub: txt(o.videoCountText) || (o.videoCount ? o.videoCount + ' videos' : ''), dur: '', img: firstImg(o.thumbnails || o.thumbnail || o.thumbnailRenderer, 0) });
      }
      return;
    }
    if (o.lockupViewModel) {
      const l = o.lockupViewModel, md = l.metadata && l.metadata.lockupMetadataViewModel;
      const name = md && md.title ? txt(md.title) : '';
      const rows = ((md && md.metadata && md.metadata.contentMetadataViewModel && md.metadata.contentMetadataViewModel.metadataRows) || [])
        .map(r => (r.metadataParts || []).map(p => txt(p.text)).filter(Boolean).join(' · ')).filter(Boolean);
      const type = l.contentType || '', id = l.contentId || '';
      if (id && /VIDEO/.test(type) && !seen.has(id)) {
        seen.add(id);
        push({ k: 'video', id, name, by: rows[0] || '', sub: rows.slice(1).join(' · '), dur: badge(l.contentImage, 0), img: 'https://i.ytimg.com/vi/' + id + '/mqdefault.jpg' });
      } else if (id && /PLAYLIST|PODCAST|ALBUM/.test(type) && !seen.has('p' + id)) {
        seen.add('p' + id);
        push({ k: 'playlist', id, name, by: rows[0] || '', sub: [badge(l.contentImage, 0), rows.slice(1).join(' · ')].filter(Boolean).join(' · '), dur: '', img: firstImg(l.contentImage, 0) });
      }
      return;
    }
    for (const k in o) if (!skip[k]) walk(o[k], depth + 1);
  };
  walk(data.contents || data.onResponseReceivedActions || data, 0);
  let title = '';
  try { title = (data.metadata && data.metadata.playlistMetadataRenderer && data.metadata.playlistMetadataRenderer.title) || ''; } catch (e) {}
  return { ok: true, items: out, title };
}))JS";

/** Fetches a YouTube page with the account's cookies (the page is on youtube.com) and parses it. */
const char* const kListJs = R"JS((async (path) => {
  if (!/(^|\.)youtube\.com$/.test(location.hostname)) return { ok: false, err: 'not on YouTube' };
  const r = await fetch(path, { credentials: 'include' });
  if (!r.ok) return { ok: false, err: 'YouTube answered ' + r.status };
  const html = await r.text();
  const m = html.match(/var ytInitialData = (\{.*?\});<\/script>/s) || html.match(/window\["ytInitialData"\] = (\{.*?\});/s);
  let data = null;
  if (m) try { data = JSON.parse(m[1]); } catch (e) {}
  if (!data) return { ok: false, err: 'YouTube sent a page Hydra does not understand' };
  return (%PARSE%)(data);
})(%PATH%))JS";
} // namespace

juce::File findEdge()
{
    juce::File edge (juce::WindowsRegistry::getValue ("HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\msedge.exe\\"));
    if (! edge.existsAsFile())
        edge = juce::File::getSpecialLocation (juce::File::globalApplicationsDirectoryX86).getChildFile ("Microsoft\\Edge\\Application\\msedge.exe");
    if (! edge.existsAsFile())
        edge = juce::File::getSpecialLocation (juce::File::globalApplicationsDirectory).getChildFile ("Microsoft\\Edge\\Application\\msedge.exe");
    return edge.existsAsFile() ? edge : juce::File();
}

double YouTube::epochMs() noexcept
{
    // the system clock (like Date.now() in Edge), but smooth between its ticks
    static const double base = (double) juce::Time::currentTimeMillis() - juce::Time::getMillisecondCounterHiRes();
    return base + juce::Time::getMillisecondCounterHiRes();
}

juce::String YouTube::listParserJs() { return kParseJs; }

//==============================================================================
struct YouTube::Impl
{
    Options opt;

    mutable std::mutex lock;          // everything below unless noted
    std::condition_variable wake;
    bool quit = false;
    std::deque<juce::String> commands;
    struct ListJob { juce::String kind, q; std::function<void (juce::var)> done; };
    std::deque<ListJob> lists;
    Status status;
    std::map<int, bool> viewers;
    Target target;
    uint32_t targetVersion = 0, targetSent = ~0u;
    juce::String navigatedTo;         // video Hydra navigated the page to, and when
    double navigatedAt = -1.0e9;

    // browser (control thread, handles read by the reader thread)
    HANDLE proc = nullptr, job = nullptr, toEdge = nullptr, fromEdge = nullptr;
    std::atomic<bool> alive { false };
    std::string session;              // DevTools session of the page (flattened); empty until attached
    std::string pageTarget;
    double lastActive = 0, lastPoll = 0, lastCookies = 0, startFailedAt = -1.0e9;
    int failures = 0;
    bool keepRunning = false;         // started on purpose ("start", something to play): runs until idle

    // signing in (visible Edge, no DevTools)
    HANDLE signProc = nullptr, signJob = nullptr;
    double signWindowSeen = 0, signNoWindow = 0, signStarted = 0;

    // DevTools calls
    std::mutex writeLock;
    std::mutex callLock;
    std::condition_variable callCv;
    struct Pending { bool done = false; juce::var result, error; };
    std::map<int, Pending> pending;
    std::atomic<int> nextId { 1 };

    std::thread control, reader;

    Impl() { control = std::thread ([this] { run(); }); }

    ~Impl()
    {
        { std::lock_guard<std::mutex> l (lock); quit = true; }
        wake.notify_all();
        if (control.joinable()) control.join();
    }

    //--- DevTools -------------------------------------------------------------------------------------------
    int post (const juce::String& method, juce::var params = {}, bool toPage = true, bool wantReply = false)
    {
        if (! alive.load() || toEdge == nullptr) return 0;
        const int id = nextId.fetch_add (1);
        auto* o = new juce::DynamicObject();
        o->setProperty ("id", id);
        o->setProperty ("method", method);
        o->setProperty ("params", params.isObject() ? params : juce::var (new juce::DynamicObject()));
        if (toPage)
        {
            std::string s;
            { std::lock_guard<std::mutex> l (lock); s = session; }
            if (s.empty()) return 0;
            o->setProperty ("sessionId", juce::String (s));
        }
        if (wantReply) { std::lock_guard<std::mutex> l (callLock); pending[id] = {}; }
        auto text = juce::JSON::toString (juce::var (o), true).toStdString();
        text.push_back ('\0');
        std::lock_guard<std::mutex> l (writeLock);
        DWORD done = 0;
        const char* p = text.data();
        size_t left = text.size();
        while (left > 0)
        {
            if (! WriteFile (toEdge, p, (DWORD) std::min<size_t> (left, 1 << 20), &done, nullptr) || done == 0) return 0;
            p += done; left -= done;
        }
        return id;
    }

    /** Sends a command and waits for its answer; the result object, or void (error / timeout). */
    juce::var call (const juce::String& method, juce::var params = {}, bool toPage = true, int timeoutMs = 10000, juce::String* error = nullptr)
    {
        const int id = post (method, params, toPage, true);
        if (id == 0) { if (error) *error = "not connected"; return {}; }
        std::unique_lock<std::mutex> l (callLock);
        const bool ok = callCv.wait_for (l, std::chrono::milliseconds (timeoutMs), [&] { return pending[id].done || ! alive.load(); });
        auto p = pending[id];
        pending.erase (id);
        if (! ok || ! p.done) { if (error) *error = method + ": no answer"; return {}; }
        if (! p.error.isVoid()) { if (error) *error = method + ": " + p.error.getProperty ("message", "error").toString(); return {}; }
        return p.result;
    }

    void readerLoop()
    {
        std::string buf;
        std::vector<char> chunk (1 << 16);
        size_t start = 0;
        for (;;)
        {
            DWORD got = 0;
            if (! ReadFile (fromEdge, chunk.data(), (DWORD) chunk.size(), &got, nullptr) || got == 0) break;
            buf.append (chunk.data(), got);
            for (;;)
            {
                const auto end = buf.find ('\0', start);
                if (end == std::string::npos) break;
                handleMessage (std::string (buf.data() + start, end - start));
                start = end + 1;
            }
            if (start > 0 && start == buf.size()) { buf.clear(); start = 0; }
            else if (start > (1u << 20)) { buf.erase (0, start); start = 0; }
        }
        alive = false;
        callCv.notify_all();
        wake.notify_all();
    }

    /** The page's sound (Runtime.bindingCalled of hydraPcm, ~47 per second): found without parsing the JSON. */
    bool handlePcm (const std::string& m)
    {
        if (m.find ("\"Runtime.bindingCalled\"") == std::string::npos || m.find ("\"name\":\"hydraPcm\"") == std::string::npos) return false;
        const auto k = m.find ("\"payload\":\"");
        if (k == std::string::npos) return true;
        const auto start = k + 11, end = m.find ('"', start);
        if (end == std::string::npos) return true;
        pcmBytes.clear();
        juce::MemoryOutputStream out (pcmBlock, false);
        if (! juce::Base64::convertFromBase64 (out, juce::String (juce::CharPointer_UTF8 (m.data() + start), juce::CharPointer_UTF8 (m.data() + end)))) return true;
        const int frames = (int) (out.getDataSize() / (2 * sizeof (float)));
        if (frames > 0) youTubeFeed (static_cast<const float*> (pcmBlock.getData()), frames);
        pcmFrames.fetch_add (frames);
        return true;
    }
    juce::MemoryBlock pcmBlock;
    std::string pcmBytes;
    std::atomic<int64_t> pcmFrames { 0 };

    void handleMessage (const std::string& m)
    {
        if (handlePcm (m)) return;
        const auto v = juce::JSON::parse (juce::String::fromUTF8 (m.data(), (int) m.size()));
        if (v.hasProperty ("id"))
        {
            std::lock_guard<std::mutex> l (callLock);
            auto it = pending.find ((int) v.getProperty ("id", 0));
            if (it != pending.end())
            {
                it->second.done = true;
                it->second.result = v.getProperty ("result", juce::var (new juce::DynamicObject()));
                it->second.error = v.getProperty ("error", {});
                callCv.notify_all();
            }
            return;
        }
        const auto method = v.getProperty ("method", {}).toString();
        const auto params = v.getProperty ("params", {});
        if (method == "Page.javascriptDialogOpening")
            post ("Page.handleJavaScriptDialog", obj ({ { "accept", true } }));
        else if (method == "Inspector.targetCrashed")
            post ("Page.reload");
        else if (method == "Target.detachedFromTarget")
        {
            std::lock_guard<std::mutex> l (lock);
            if (params.getProperty ("sessionId", {}).toString().toStdString() == session) session.clear();
            wake.notify_all();
        }
        else if (method == "Page.frameNavigated" || method == "Page.loadEventFired")
        {
            std::lock_guard<std::mutex> l (lock);
            lastPoll = 0;
            targetSent = ~0u;   // a new document: give it the target again
            wake.notify_all();
        }
    }

    //--- process --------------------------------------------------------------------------------------------
    juce::File profileDir() const { return opt.profile != juce::File() ? opt.profile : appDataDir().getChildFile ("YouTube").getChildFile ("Edge"); }
    juce::File startLog() const { return profileDir().getSiblingFile ("edge-start.txt"); }
    juce::File edgeExe() const { return opt.edge != juce::File() ? opt.edge : findEdge(); }

    static juce::String language()
    {
        auto lang = juce::SystemStats::getUserLanguage(), region = juce::SystemStats::getUserRegion();
        if (lang.isEmpty()) lang = "en";
        return region.isNotEmpty() ? lang + "-" + region : lang;
    }

    static HANDLE killJob()
    {
        HANDLE j = CreateJobObjectW (nullptr, nullptr);
        if (j == nullptr) return nullptr;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li {};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject (j, JobObjectExtendedLimitInformation, &li, sizeof (li));
        return j;
    }

    /** The Edge that has this profile open (Chromium's process singleton: a message-only window of class
        "Chrome_MessageWindow" named after the user data folder), 0 if none. */
    static DWORD profileOwner (const juce::File& profile)
    {
        HWND w = FindWindowExW (HWND_MESSAGE, nullptr, L"Chrome_MessageWindow", profile.getFullPathName().toWideCharPointer());
        DWORD pid = 0;
        if (w != nullptr) GetWindowThreadProcessId (w, &pid);
        return pid;
    }

    static bool processElevated()
    {
        HANDLE token = nullptr;
        if (! OpenProcessToken (GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
        TOKEN_ELEVATION e {};
        DWORD got = 0;
        const bool ok = GetTokenInformation (token, TokenElevation, &e, sizeof (e), &got) != 0;
        CloseHandle (token);
        return ok && e.TokenIsElevated != 0;
    }

    /** Another Edge still on Hydra's private profile (left over from an earlier run, a sign-in window that kept running
        in the background): a new one would only hand its command line to it and end at once (exit code 0, no pipe).
        Only Hydra uses this profile, so that Edge is ended. */
    void freeProfile (const juce::File& profile)
    {
        for (int k = 0; k < 3; ++k)
        {
            const DWORD pid = profileOwner (profile);
            if (pid == 0 || pid == GetCurrentProcessId()) return;
            logLine ("YouTube: an Edge (pid " + juce::String ((int) pid) + ") still had Hydra's YouTube profile open: ended");
            if (HANDLE h = OpenProcess (PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid))
            {
                TerminateProcess (h, 0);
                WaitForSingleObject (h, 3000);
                CloseHandle (h);
            }
            for (int t = 0; t < 30 && profileOwner (profile) == pid; ++t) Sleep (50);
        }
    }

    /** Starts the headless Edge with the DevTools pipe. False + status.error if not. */
    bool launch()
    {
        const auto exe = edgeExe();
        if (exe == juce::File()) { setError ("Microsoft Edge was not found on this PC: YouTube needs it."); return false; }
        const auto profile = profileDir();
        profile.createDirectory();
        freeProfile (profile);

        HANDLE aRead = nullptr, aWrite = nullptr, bRead = nullptr, bWrite = nullptr;   // a: Hydra -> Edge, b: Edge -> Hydra
        if (! CreatePipe (&aRead, &aWrite, nullptr, 1 << 16) || ! CreatePipe (&bRead, &bWrite, nullptr, 1 << 20))
        {
            for (HANDLE h : { aRead, aWrite, bRead, bWrite }) if (h) CloseHandle (h);
            setError ("Could not create the pipe to Edge.");
            return false;
        }
        SetHandleInformation (aRead, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        SetHandleInformation (bWrite, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);

        // C runtime descriptor table: 0..2 none, 3 = commands (read), 4 = answers (write); flags FOPEN | FPIPE.
        constexpr int count = 5;
        std::vector<uint8_t> crt (sizeof (int) + count + count * sizeof (HANDLE));
        const int c = count;
        std::memcpy (crt.data(), &c, sizeof (int));
        uint8_t* flags = crt.data() + sizeof (int);
        flags[3] = flags[4] = 0x01 | 0x08;
        HANDLE handles[count] = { INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, aRead, bWrite };
        std::memcpy (crt.data() + sizeof (int) + count, handles, sizeof (handles));

        SIZE_T attrSize = 0;
        InitializeProcThreadAttributeList (nullptr, 1, 0, &attrSize);
        std::vector<uint8_t> attrMem (attrSize);
        auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST> (attrMem.data());
        // Edge's own stdout / stderr (what it says when it ends right away, e.g. "Opening in existing browser session")
        SECURITY_ATTRIBUTES sa { sizeof (sa), nullptr, TRUE };
        HANDLE out = CreateFileW (startLog().getFullPathName().toWideCharPointer(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE) out = nullptr;
        HANDLE inherit[3] = { aRead, bWrite, out };
        const bool attrsOk = InitializeProcThreadAttributeList (attrs, 1, 0, &attrSize)
                          && UpdateProcThreadAttribute (attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, (out != nullptr ? 3 : 2) * sizeof (HANDLE), nullptr, nullptr);

        STARTUPINFOEXW si {};
        si.StartupInfo.cb = sizeof (si);
        si.StartupInfo.cbReserved2 = (WORD) crt.size();
        si.StartupInfo.lpReserved2 = crt.data();
        if (out != nullptr) { si.StartupInfo.dwFlags |= STARTF_USESTDHANDLES; si.StartupInfo.hStdOutput = out; si.StartupInfo.hStdError = out; }
        si.lpAttributeList = attrsOk ? attrs : nullptr;

        juce::String cmd = quoteArg (exe.getFullPathName());
        if (opt.headless) cmd << " --headless=new";
        // Started by an elevated Hydra, Edge would start itself again without admin rights and end: that copy has no pipe.
        if (processElevated()) cmd << " --do-not-de-elevate";
        cmd << " --remote-debugging-pipe --user-data-dir=" << quoteArg (profile.getFullPathName())
            << " --no-first-run --no-default-browser-check --disable-sync --hide-scrollbars"
               " --autoplay-policy=no-user-gesture-required --disable-background-timer-throttling"
               " --disable-renderer-backgrounding --disable-backgrounding-occluded-windows"
               " --disable-features=Translate,msEdgeSidebarV2,msUndersideButton,EdgeCollections"
               " --lang=" << language() << " --window-size=854,480"
               " --enable-logging --v=0 --log-file=" << quoteArg (profile.getSiblingFile ("edge.log").getFullPathName()) << " about:blank";

        PROCESS_INFORMATION pi {};
        std::wstring mutableCmd (cmd.toWideCharPointer());
        const BOOL created = CreateProcessW (exe.getFullPathName().toWideCharPointer(), mutableCmd.data(), nullptr, nullptr, TRUE,
                                             (attrsOk ? EXTENDED_STARTUPINFO_PRESENT : 0) | CREATE_SUSPENDED | CREATE_NO_WINDOW,
                                             nullptr, nullptr, &si.StartupInfo, &pi);
        if (attrsOk) DeleteProcThreadAttributeList (attrs);
        CloseHandle (aRead);
        CloseHandle (bWrite);
        if (out != nullptr) CloseHandle (out);
        if (! created)
        {
            CloseHandle (aWrite); CloseHandle (bRead);
            setError ("Edge did not start (error " + juce::String ((int) GetLastError()) + ").");
            return false;
        }
        job = killJob();
        if (job) AssignProcessToJobObject (job, pi.hProcess);
        ResumeThread (pi.hThread);
        CloseHandle (pi.hThread);
        proc = pi.hProcess;
        toEdge = aWrite;
        fromEdge = bRead;
        alive = true;
        gPid = pi.dwProcessId;
        youTubeProcessId() = pi.dwProcessId;
        reader = std::thread ([this] { readerLoop(); });
        logLine ("YouTube: Edge started (pid " + juce::String ((int) pi.dwProcessId) + ")");
        return true;
    }

    /** After launch: one page, a normal desktop Edge user agent (not "HeadlessEdg"), the sync script, home page. */
    bool setUp()
    {
        juce::String err;
        const auto ver = call ("Browser.getVersion", {}, false, 15000, &err);
        if (ver.isVoid())
        {
            DWORD code = STILL_ACTIVE;
            if (proc != nullptr) { WaitForSingleObject (proc, 500); GetExitCodeProcess (proc, &code); }
            setError ("Edge does not answer (" + err + (code != STILL_ACTIVE ? ", Edge ended with 0x" + juce::String::toHexString ((int) code) : juce::String()) + ").");
            const auto said = startLog().loadFileAsString().trim();
            logLine ("YouTube: Edge said: " + (said.isNotEmpty() ? said.substring (0, 1500).replace ("\r\n", " | ").replace ("\n", " | ") : juce::String ("nothing"))
                     + (processElevated() ? " (Hydra runs as administrator)" : "")
                     + (profileOwner (profileDir()) != 0 ? " (Edge pid " + juce::String ((int) profileOwner (profileDir())) + " has the profile open)" : ""));
            return false;
        }
        auto version = ver.getProperty ("product", {}).toString().fromFirstOccurrenceOf ("/", false, false);   // "HeadlessEdg/142.0.3595.53"
        if (version.isEmpty()) version = "142.0.0.0";
        const auto major = version.upToFirstOccurrenceOf (".", false, false);
        const auto userAgent = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/" + major
                             + ".0.0.0 Safari/537.36 Edg/" + version;

        juce::String pageId;
        if (auto* a = call ("Target.getTargets", {}, false).getProperty ("targetInfos", {}).getArray())
            for (auto& t : *a)
                if (t.getProperty ("type", {}).toString() == "page") { pageId = t.getProperty ("targetId", {}).toString(); break; }
        if (pageId.isEmpty()) pageId = call ("Target.createTarget", obj ({ { "url", "about:blank" } }), false).getProperty ("targetId", {}).toString();
        const auto attached = call ("Target.attachToTarget", obj ({ { "targetId", pageId }, { "flatten", true } }), false, 10000, &err);
        const auto sid = attached.getProperty ("sessionId", {}).toString();
        if (sid.isEmpty()) { setError ("Edge: no page (" + err + ")."); return false; }
        {
            std::lock_guard<std::mutex> l (lock);
            session = sid.toStdString();
            pageTarget = pageId.toStdString();
            targetSent = ~0u;
        }
        call ("Page.enable");
        juce::Array<juce::var> brands, full;
        for (auto* b : { "Chromium", "Microsoft Edge" }) { brands.add (obj ({ { "brand", b }, { "version", major } })); full.add (obj ({ { "brand", b }, { "version", version } })); }
        brands.add (obj ({ { "brand", "Not_A Brand" }, { "version", "24" } }));
        call ("Emulation.setUserAgentOverride", obj ({
            { "userAgent", userAgent }, { "platform", "Win32" },
            { "acceptLanguage", language() + "," + language().upToFirstOccurrenceOf ("-", false, false) + ";q=0.9,en;q=0.8" },
            { "userAgentMetadata", obj ({ { "brands", brands }, { "fullVersionList", full }, { "fullVersion", version },
                                          { "platform", "Windows" }, { "platformVersion", "15.0.0" }, { "architecture", "x86" },
                                          { "model", "" }, { "mobile", false } }) } }));
        call ("Runtime.enable");   // bindings reach the page only with the Runtime domain on
        call ("Runtime.addBinding", obj ({ { "name", "hydraPcm" } }));   // the page's sound (kSyncJs: S.tap)
        call ("Page.addScriptToEvaluateOnNewDocument", obj ({ { "source", juce::String (kSyncJs) } }));
        call ("Page.navigate", obj ({ { "url", opt.home } }));
        return true;
    }

    void shutDown (bool politely)
    {
        if (proc == nullptr) return;
        if (politely && alive.load())
        {
            post ("Browser.close", {}, false);
            WaitForSingleObject (proc, 4000);
        }
        if (job) TerminateJobObject (job, 0);
        else TerminateProcess (proc, 0);
        WaitForSingleObject (proc, 3000);
        alive = false;
        callCv.notify_all();
        if (toEdge) { CloseHandle (toEdge); toEdge = nullptr; }
        if (reader.joinable())
        {
            CancelSynchronousIo (reader.native_handle());
            reader.join();
        }
        if (fromEdge) { CloseHandle (fromEdge); fromEdge = nullptr; }
        CloseHandle (proc); proc = nullptr;
        if (job) { CloseHandle (job); job = nullptr; }
        gPid = 0;
        youTubeProcessId() = 0;
        std::lock_guard<std::mutex> l (lock);
        session.clear(); pageTarget.clear();
        navigatedTo.clear();
        status.running = false; status.loaded.clear(); status.state.clear(); status.paused = true;
        ++status.version;
        logLine ("YouTube: Edge closed");
    }

    void setError (const juce::String& e)
    {
        std::lock_guard<std::mutex> l (lock);
        if (status.error != e) { status.error = e; ++status.version; }
        if (e.isNotEmpty()) logLine ("YouTube: " + e);
    }

    //--- signing in -----------------------------------------------------------------------------------------
    void startSignIn()
    {
        shutDown (true);
        const auto exe = edgeExe();
        if (exe == juce::File()) { setError ("Microsoft Edge was not found on this PC."); return; }
        const auto profile = profileDir();
        profile.createDirectory();
        freeProfile (profile);
        const juce::String url = "https://accounts.google.com/ServiceLogin?service=youtube&continue="
                               + juce::URL::addEscapeChars ("https://www.youtube.com/", true);
        std::wstring cmd = (quoteArg (exe.getFullPathName()) + " --user-data-dir=" + quoteArg (profile.getFullPathName())
                            + " --no-first-run --no-default-browser-check --disable-sync --lang=" + language()
                            + (processElevated() ? " --do-not-de-elevate" : "")
                            + " --window-size=560,760 --app=" + quoteArg (url)).toWideCharPointer();
        STARTUPINFOW si { sizeof (si) };
        PROCESS_INFORMATION pi {};
        if (! CreateProcessW (exe.getFullPathName().toWideCharPointer(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED,
                              nullptr, nullptr, &si, &pi))
        {
            setError ("Edge did not start for signing in.");
            return;
        }
        signJob = killJob();
        if (signJob) AssignProcessToJobObject (signJob, pi.hProcess);
        ResumeThread (pi.hThread);
        CloseHandle (pi.hThread);
        signProc = pi.hProcess;
        signStarted = nowMs(); signWindowSeen = 0; signNoWindow = 0;
        std::lock_guard<std::mutex> l (lock);
        status.signingIn = true; status.error.clear();
        ++status.version;
        logLine ("YouTube: sign-in window opened");
    }

    static bool hasVisibleWindow (DWORD pid)
    {
        struct Find { DWORD pid; bool found; } f { pid, false };
        EnumWindows ([] (HWND w, LPARAM p) -> BOOL
        {
            auto& f = *reinterpret_cast<Find*> (p);
            DWORD owner = 0;
            GetWindowThreadProcessId (w, &owner);
            if (owner == f.pid && IsWindowVisible (w) && GetWindow (w, GW_OWNER) == nullptr) { f.found = true; return FALSE; }
            return TRUE;
        }, reinterpret_cast<LPARAM> (&f));
        return f.found;
    }

    /** The sign-in window: done when it is closed (Edge itself may keep running in the background). */
    void tickSignIn()
    {
        if (signProc == nullptr) return;
        const double now = nowMs();
        bool done = WaitForSingleObject (signProc, 0) == WAIT_OBJECT_0;
        if (! done)
        {
            if (hasVisibleWindow (GetProcessId (signProc))) { signWindowSeen = now; signNoWindow = 0; }
            else if (signWindowSeen > 0)
            {
                if (signNoWindow == 0) signNoWindow = now;
                done = now - signNoWindow > 1500;
            }
            done |= now - signStarted > 20 * 60 * 1000.0 || (signWindowSeen == 0 && now - signStarted > 60000);
        }
        if (! done) return;
        if (signJob) { TerminateJobObject (signJob, 0); WaitForSingleObject (signProc, 3000); CloseHandle (signJob); signJob = nullptr; }
        CloseHandle (signProc); signProc = nullptr;
        std::lock_guard<std::mutex> l (lock);
        status.signingIn = false;
        lastCookies = 0;
        failures = 0;
        ++status.version;
        logLine ("YouTube: sign-in window closed");
    }

    //--- the page -------------------------------------------------------------------------------------------
    juce::var evaluate (const juce::String& js, int timeoutMs, bool await = true)
    {
        const auto r = call ("Runtime.evaluate", obj ({ { "expression", js }, { "returnByValue", true }, { "awaitPromise", await }, { "userGesture", true } }),
                             true, timeoutMs);
        return r.getProperty ("result", {}).getProperty ("value", {});
    }

    juce::String watchUrl (const juce::String& id, double seconds) const
    {
        return opt.watch.replace ("%ID%", juce::URL::addEscapeChars (id, true)).replace ("%T%", juce::String ((int) std::max (0.0, seconds)));
    }

    /** Gives the page the target (when it changed or the page is new) and reads its state. */
    void syncPage (bool force)
    {
        Target tg;
        bool send = force;
        {
            std::lock_guard<std::mutex> l (lock);
            tg = target;
            send |= targetSent != targetVersion;
            targetSent = targetVersion;
        }
        juce::String tgJson = "undefined";
        if (send)
            tgJson = juce::JSON::toString (obj ({ { "id", tg.id }, { "pos", tg.pos }, { "at", tg.atMs }, { "rate", tg.rate },
                                                  { "playing", tg.playing }, { "off", tg.aheadMs } }), true);
        auto v = evaluate (juce::String (kSyncJs) + ";\n" + juce::String (kUpdateJs).replace ("%TG%", tgJson), 3000, false);
        if (! v.isObject()) { std::lock_guard<std::mutex> l (lock); targetSent = ~0u; return; }   // no page yet: again next time
        const double now = nowMs();

        // the page cannot load the video itself (not a watch page): Hydra navigates, at most every 10 s per video
        if ((bool) v.getProperty ("nav", false) && tg.id.isNotEmpty())
        {
            bool go = false;
            {
                std::lock_guard<std::mutex> l (lock);
                go = navigatedTo != tg.id || now - navigatedAt > 10000.0;
                if (go) { navigatedTo = tg.id; navigatedAt = now; }
            }
            if (go)
            {
                const double at = tg.pos + (tg.playing ? (YouTube::epochMs() - tg.atMs) / 1000.0 * tg.rate : 0.0);
                post ("Page.navigate", obj ({ { "url", watchUrl (tg.id, at) } }));
            }
        }

        std::lock_guard<std::mutex> l (lock);
        auto& s = status;
        const auto loaded = v.getProperty ("id", {}).toString(), st = v.getProperty ("st", {}).toString(), title = v.getProperty ("t", {}).toString();
        const bool paused = v.getProperty ("p", true), ad = v.getProperty ("a", false);
        const double dur = v.getProperty ("d", 0.0);
        if (loaded != s.loaded || st != s.state || title != s.title || paused != s.paused || ad != s.ad || std::abs (dur - s.duration) > 0.5)
            ++s.version;
        s.loaded = loaded; s.state = st; s.title = title; s.paused = paused; s.ad = ad; s.duration = dur;
        s.time = v.getProperty ("c", 0.0);
        s.driftMs = (double) v.getProperty ("dr", 0.0) * 1000.0;
        if (! paused) lastActive = now;
    }

    /** Lists: the page must be on youtube.com (it fetches YouTube's pages with the account's cookies). */
    void runList (ListJob& j)
    {
        static const std::map<juce::String, juce::String> paths {
            { "home", "/" }, { "subs", "/feed/subscriptions" }, { "history", "/feed/history" }, { "liked", "/playlist?list=LL" },
            { "later", "/playlist?list=WL" }, { "playlists", "/feed/playlists" } };
        juce::String path;
        if (j.kind == "search") path = "/results?search_query=" + juce::URL::addEscapeChars (j.q, true);
        else if (j.kind == "playlist") path = "/playlist?list=" + juce::URL::addEscapeChars (j.q, true);
        else if (auto it = paths.find (j.kind); it != paths.end()) path = it->second;
        if (path.isEmpty()) { j.done (obj ({ { "ok", false }, { "err", "unknown list" } })); return; }

        auto onYouTube = [this] { return evaluate ("location.hostname", 2000, false).toString().endsWith ("youtube.com"); };
        if (! onYouTube())
        {
            post ("Page.navigate", obj ({ { "url", juce::String ("https://www.youtube.com/") } }));
            for (int k = 0; k < 40 && ! onYouTube(); ++k) juce::Thread::sleep (250);
        }
        const auto js = juce::String (kListJs).replace ("%PARSE%", kParseJs).replace ("%PATH%", juce::JSON::toString (path, true));
        auto r = evaluate (js, 20000);
        if (! r.isObject()) r = obj ({ { "ok", false }, { "err", "YouTube did not answer in time" } });
        j.done (r);
    }

    void checkCookies()
    {
        const auto r = call ("Storage.getCookies", {}, false, 5000);
        bool in = false;
        if (auto* a = r.getProperty ("cookies", {}).getArray())
            for (auto& c : *a)
            {
                const auto name = c.getProperty ("name", {}).toString(), dom = c.getProperty ("domain", {}).toString();
                if (dom.contains ("youtube.com") && (name == "LOGIN_INFO" || name == "SAPISID" || name == "__Secure-3PAPISID")) { in = true; break; }
            }
        std::lock_guard<std::mutex> l (lock);
        if (in != status.signedIn) { status.signedIn = in; ++status.version; }
    }

    //--- control thread -------------------------------------------------------------------------------------
    bool wanted() const   // lock held
    {
        return ! quit && ! status.signingIn && (! viewers.empty() || keepRunning || target.id.isNotEmpty());
    }

    void run()
    {
        // A pending target can stay unsent while Edge is closed. Wake once per change.
        uint32_t observedVersion = 0;
        for (;;)
        {
            std::deque<juce::String> todo;
            std::deque<ListJob> jobs;
            bool want = false, watched = false, playing = false, dirty = false;
            double since = 0;
            {
                std::unique_lock<std::mutex> l (lock);
                wake.wait_for (l, std::chrono::milliseconds (target.id.isNotEmpty() ? 50 : 250),
                               [&] { return quit || ! commands.empty() || ! lists.empty() || observedVersion != targetVersion; });
                if (quit) break;
                observedVersion = targetVersion;
                todo.swap (commands);
                jobs.swap (lists);
                want = wanted();
                watched = ! viewers.empty();
                playing = target.id.isNotEmpty() && target.playing;
                dirty = targetSent != targetVersion;
                since = lastPoll;
                if (watched || playing) lastActive = nowMs();
            }
            const double now = nowMs();
            tickSignIn();

            if (proc != nullptr && ! alive.load())   // a crashed / closed Edge
            {
                shutDown (false);
                ++failures;
                startFailedAt = now;
                setError ("Edge stopped. Starting it again...");
            }

            for (auto& a : todo)
            {
                if (a == "signin") startSignIn();
                else if (a == "close") { std::lock_guard<std::mutex> l (lock); keepRunning = false; target = {}; ++targetVersion; }
                else if (a == "start") { std::lock_guard<std::mutex> l (lock); keepRunning = true; }
                if (a == "close") shutDown (true);
            }
            { std::lock_guard<std::mutex> l (lock); want = wanted() || ! jobs.empty(); }

            if (want && proc == nullptr && now - startFailedAt > std::min (60000.0, 2000.0 * (1 << std::min (failures, 5))))
                startBrowser (now);
            if (proc == nullptr || ! alive.load())
            {
                for (auto& j : jobs) j.done (obj ({ { "ok", false }, { "err", status.signingIn ? "signing in on the PC" : "YouTube is not running in Hydra" } }));
                continue;
            }
            if (session.empty() && ! setUp()) { shutDown (false); ++failures; startFailedAt = now; continue; }

            // the tablet's time: as soon as it changes, else 4x per second while something is to be played
            if (dirty || now - since > (playing ? 250.0 : 1000.0))
            {
                { std::lock_guard<std::mutex> l (lock); lastPoll = now; }
                syncPage (false);
            }
            for (auto& j : jobs) runList (j);
            if (now - lastCookies > 15000.0) { lastCookies = now; checkCookies(); }

            // nobody watches and nothing plays for 10 minutes: Edge goes
            if (! watched && ! playing && now - lastActive > 10 * 60 * 1000.0)
            {
                { std::lock_guard<std::mutex> l (lock); keepRunning = false; target = {}; }
                shutDown (true);
            }
        }
        shutDown (true);
        if (signProc != nullptr)
        {
            if (signJob) { TerminateJobObject (signJob, 0); CloseHandle (signJob); signJob = nullptr; }
            CloseHandle (signProc); signProc = nullptr;
        }
        std::lock_guard<std::mutex> l (lock);
        for (auto& j : lists) j.done (obj ({ { "ok", false }, { "err", "Hydra is closing" } }));
        lists.clear();
    }

    void startBrowser (double now)
    {
        {
            std::lock_guard<std::mutex> l (lock);
            status.starting = true;
            ++status.version;
        }
        const bool ok = launch() && setUp();
        if (! ok) { shutDown (false); ++failures; startFailedAt = now; }
        else { failures = 0; lastActive = nowMs(); lastCookies = 0; }
        std::lock_guard<std::mutex> l (lock);
        status.starting = false;
        status.running = ok;
        if (ok) status.error.clear();
        ++status.version;
    }
};

//==============================================================================
YouTube::YouTube() : impl (std::make_unique<Impl>()) {}
YouTube::~YouTube() { impl.reset(); }

void YouTube::setOptions (Options o)
{
    std::lock_guard<std::mutex> l (impl->lock);
    impl->opt = std::move (o);
}

YouTube::Status YouTube::getStatus() const
{
    std::lock_guard<std::mutex> l (impl->lock);
    auto s = impl->status;
    s.wanted = impl->target.id;
    return s;
}

void YouTube::setViewer (int client, bool on)
{
    std::lock_guard<std::mutex> l (impl->lock);
    if (on) impl->viewers[client] = true;
    else if (impl->viewers.erase (client) == 0) return;
    impl->wake.notify_all();
}

void YouTube::follow (const Target& t)
{
    std::lock_guard<std::mutex> l (impl->lock);
    auto& cur = impl->target;
    // the same position again (a heartbeat) changes nothing in the page
    const bool same = cur.id == t.id && cur.playing == t.playing && std::abs (cur.rate - t.rate) < 1.0e-6 && std::abs (cur.aheadMs - t.aheadMs) < 0.5
                   && std::abs ((cur.pos - cur.atMs / 1000.0 * (cur.playing ? cur.rate : 0.0)) - (t.pos - t.atMs / 1000.0 * (t.playing ? t.rate : 0.0))) < 0.004;
    if (cur.id != t.id) { impl->navigatedTo.clear(); ++impl->status.version; }
    cur = t;
    if (! same) { ++impl->targetVersion; impl->wake.notify_all(); }
}

void YouTube::list (const juce::String& kind, const juce::String& q, std::function<void (juce::var)> done)
{
    std::lock_guard<std::mutex> l (impl->lock);
    if (impl->lists.size() >= 8) { done (obj ({ { "ok", false }, { "err", "busy" } })); return; }
    impl->lists.push_back ({ kind, q, std::move (done) });
    impl->wake.notify_all();
}

void YouTube::command (const juce::String& action)
{
    std::lock_guard<std::mutex> l (impl->lock);
    if (impl->commands.size() < 64) impl->commands.push_back (action);
    impl->wake.notify_all();
}

juce::var YouTube::evaluate (const juce::String& js, int timeoutMs) { return impl->evaluate (js, timeoutMs); }

uint32_t YouTube::browserProcessId() noexcept { return gPid.load(); }
int64_t YouTube::getSoundFrames() const noexcept { return impl->pcmFrames.load(); }
} // namespace hydra::remote
