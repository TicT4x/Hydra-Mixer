#include "RemoteControl.h"
#include "state/Scenes.h"
#include "engine/NetLink.h"
#include "RemoteData.h"

namespace hydra
{
namespace
{
RemoteControl*& instance() { static RemoteControl* r = nullptr; return r; }

juce::File apkFile() { return juce::File::getSpecialLocation (juce::File::currentExecutableFile).getSiblingFile ("HydraLink.apk"); }

uint8_t meterByte (float peak)
{
    const float db = gainToDb (peak);
    return (uint8_t) juce::jlimit (0, 255, juce::roundToInt ((db + 60.0f) / 66.0f * 255.0f));
}

juce::File dashboardDir() { return appDataDir().getChildFile ("Dashboards"); }

/** File name of a dashboard: letters, digits, "-" and "_" only (never a path). */
juce::String safeDashId (const juce::String& s)
{
    juce::String out;
    for (auto c : s.trim())
    {
        if (juce::CharacterFunctions::isLetterOrDigit (c) && c < 128) out << juce::String::charToString (c);
        else if (c == '-' || c == '_' || c == ' ') out << (c == ' ' ? "-" : juce::String::charToString (c));
        if (out.length() >= 48) break;
    }
    return out;
}

juce::var obj (std::initializer_list<std::pair<const char*, juce::var>> props)
{
    auto* o = new juce::DynamicObject();
    for (auto& [k, v] : props) o->setProperty (k, v);
    return juce::var (o);
}

juce::var paramValue (const Param& p)
{
    juce::Array<juce::var> a;
    a.add ((double) std::round (p.getNormalised() * 10000.0f) / 10000.0);
    a.add (p.toText());
    return a;
}
} // namespace

RemoteControl::RemoteControl (Engine& e, SceneBank& s) : engine (e), scenes (s)
{
    instance() = this;
    server.setFiles ({
        { "/index.html", "text/html; charset=utf-8", RemoteData::index_html, (size_t) RemoteData::index_htmlSize },
        { "/manifest.webmanifest", "application/manifest+json", RemoteData::manifest_webmanifest, (size_t) RemoteData::manifest_webmanifestSize },
        { "/icon.png", "image/png", RemoteData::icon_png, (size_t) RemoteData::icon_pngSize },
        // The phone app, if it lies next to the exe (build.ps1 copies it there): "Install" in the web app offers it.
        { "/HydraLink.apk", "application/vnd.android.package-archive", nullptr, 0, apkFile() },
    });
}

RemoteControl::~RemoteControl()
{
    stopTimer();
    server.stop();
    if (meterUsed) Meter::remoteUsers.fetch_sub (1);
    setStemMeters ({});
    if (instance() == this) instance() = nullptr;
}

RemoteControl* RemoteControl::get() noexcept { return instance(); }

bool RemoteControl::apply (bool enabled, int port, const juce::String& code, juce::String& error, bool localOnly)
{
    if (! enabled)
    {
        if (server.isRunning()) logLine ("Hydra Remote off");
        server.stop();
        clients.clear();
        meterClients.clear();
        updateMeterUsers();
        stopTimer();
        return true;
    }
    const bool was = server.isRunning();
    const int before = server.getPort();
    remote::Server::Config c;
    c.port = port;
    c.code = code;
    c.loopbackOnly = localOnly;
    if (! server.start (c, error))
    {
        logLine ("Hydra Remote: " + error);
        return false;
    }
    if (! was || before != port) logLine ("Hydra Remote on, port " + juce::String (port) + (localOnly ? " (this PC only)" : ""));
    if (! isTimerRunning()) startTimerHz (4);
    return true;
}

juce::StringArray RemoteControl::links() const
{
    juce::StringArray out;
    if (! server.isRunning()) return out;
    for (auto& a : net::Hub::localAddresses())
        if (net::Hub::isLocalAddress (a) && ! a.startsWith ("127.") && ! a.startsWith ("169.254."))
            out.add ("http://" + a + ":" + juce::String (server.getPort()) + "/");
    return out;
}

juce::String RemoteControl::preferredLink() const
{
    const auto l = links();
    for (auto& s : l) if (s.contains ("//192.168.")) return s;   // home routers
    return l.isEmpty() ? juce::String() : l[0];
}

//==============================================================================
juce::String RemoteControl::layoutKey() const
{
    juce::String k (juce::String ((int) engine.getLayoutVersion()));
    for (int i = 0; i < kMaxInputs; ++i)
        if (engine.isInputActive (i)) k << '|' << engine.inputs[(size_t) i].name << '<' << engine.inputs[(size_t) i].source.describe();
    for (int b = 0; b < kMaxBuses; ++b)
        if (engine.isBusActive (b)) k << '|' << engine.buses[(size_t) b].name << '>' << engine.buses[(size_t) b].icon;
    k << '|' << (int) scenes.version.load() << ':' << scenes.getCurrent() << ':' << scenes.size();
    if (nameProvider) k << '|' << nameProvider();
    return k;
}

void RemoteControl::rebuildExposed()
{
    exposed.clear();
    byId.clear();
    shownInputs.clear();
    shownBuses.clear();
    auto add = [this] (Param* p)
    {
        if (p == nullptr || byId.count (p->id) != 0) return;
        exposed.push_back ({ p, p->getVersion() });
        byId[p->id] = p;
    };
    for (int b = 0; b < kMaxBuses; ++b)
        if (engine.isBusActive (b)) shownBuses.push_back (b);
    for (int i = 0; i < kMaxInputs; ++i)
    {
        if (! engine.isInputActive (i)) continue;
        shownInputs.push_back (i);
        auto& s = engine.inputs[(size_t) i];
        for (auto* p : { s.gain, s.trim, s.pan, s.mute, s.solo, s.mono, s.fxBypass }) add (p);
        for (int b : shownBuses) { add (s.route[(size_t) b]); add (s.send[(size_t) b]); }
    }
    for (int b : shownBuses)
    {
        auto& bus = engine.buses[(size_t) b];
        for (auto* p : { bus.gain, bus.mute, bus.mono, bus.sel, bus.fxBypass }) add (p);
    }
    add (engine.monOn);

    // What the dashboards of the connected phones show (any parameter of an active channel except "*.active").
    vstWatched.clear();
    std::set<juce::String> seen;
    std::set<int> stems;
    for (auto& [c, ids] : watchedBy)
        for (auto& id : ids)
        {
            if (! seen.insert (id).second || id.endsWith (".active")) continue;
            const int ch = channelFromId (id);
            if (ch < 0) continue;
            if (id.contains (".stems.")) stems.insert (ch);
            VstRef r;
            if (id.contains (".@")) { if (findVst (id, r)) vstWatched.push_back ({ id }); continue; }
            add (engine.params.find (id));
        }
    setStemMeters (std::move (stems));
}

void RemoteControl::setStemMeters (std::set<int> now)
{
    for (int ch : stemMeters) if (now.count (ch) == 0) engine.fxOf (ch).stems.meterUsers.fetch_sub (1);
    for (int ch : now) if (stemMeters.count (ch) == 0) engine.fxOf (ch).stems.meterUsers.fetch_add (1);
    stemMeters = std::move (now);
}

//==============================================================================
// Dashboards: channels, effect chains, any parameter
int RemoteControl::channelFromId (const juce::String& id, juce::String* prefix) const
{
    int ch = -1;
    juce::String pre;
    if (id.startsWith ("in"))
    {
        const auto num = id.substring (2).upToFirstOccurrenceOf (".", false, false);
        const int i = num.getIntValue() - 1;
        if (num.containsOnly ("0123456789") && juce::isPositiveAndBelow (i, kMaxInputs) && engine.isInputActive (i))
            { ch = i; pre = "in" + num + "."; }
    }
    else if (id.startsWith ("bus."))
    {
        const auto code = id.substring (4).upToFirstOccurrenceOf (".", false, false);
        for (int b = 0; b < kMaxBuses; ++b)
            if (busCode (b) == code && engine.isBusActive (b)) { ch = kMaxInputs + b; pre = "bus." + code + "."; }
    }
    if (ch >= 0 && prefix != nullptr) *prefix = pre;
    return ch;
}

bool RemoteControl::findVst (const juce::String& id, VstRef& r) const
{
    juce::String pre;
    const int ch = channelFromId (id, &pre);
    if (ch < 0) return false;
    const auto rest = id.substring (pre.length());
    if (! rest.startsWith ("@")) return false;
    const auto name = rest.substring (1, rest.lastIndexOfChar ('.'));
    const auto which = rest.fromLastOccurrenceOf (".", false, false);
    auto& chain = engine.chainFor (ch);
    for (int i = 0; i < chain.size(); ++i)
    {
        auto* s = chain.getSlot (i);
        if (s == nullptr || ! s->isPlugin() || s->instance == nullptr || s->description.name != name) continue;
        r.slot = s;
        if (which == "on") { r.param = nullptr; return true; }
        const auto& ps = s->instance->getParameters();
        const int k = which.getIntValue();
        if (! which.containsOnly ("0123456789") || ! juce::isPositiveAndBelow (k, ps.size())) return false;
        r.param = ps[k];
        return true;
    }
    return false;
}

juce::String RemoteControl::shortName (int ch, const Param& p) const
{
    juce::String pre;
    channelFromId (p.id, &pre);
    const auto part = p.id.substring (pre.length()).upToFirstOccurrenceOf (".", false, false);
    const auto key = juce::String (ch) + "|" + part;
    auto it = prefixCache.find (key);
    if (it == prefixCache.end())
    {
        // The words every parameter of this effect starts with ("In 8 Saturation "): cut, "Drive" stays.
        juce::String common;
        bool found = false;
        for (int f = 0; f < (int) Fx::numBuiltins && ! found; ++f)
            for (int k = 0; k < Engine::maxInstances ((Fx) f) && ! found; ++k)
            {
                if (Engine::fxPart ((Fx) f, k) != part) continue;
                found = true;
                const auto all = engine.fxParams (ch, (Fx) f, k);
                if (all.size() < 2) break;
                juce::StringArray words;
                words.addTokens (all[0]->name, " ", {});
                int n = words.size();
                for (auto* q : all)
                {
                    juce::StringArray w;
                    w.addTokens (q->name, " ", {});
                    int m = 0;
                    while (m < n && m < w.size() - 1 && w[m] == words[m]) ++m;
                    n = m;
                }
                for (int m = 0; m < n; ++m) common << words[m] << " ";
            }
        it = prefixCache.emplace (key, common).first;
    }
    auto s = p.name;
    if (it->second.isNotEmpty() && s.startsWith (it->second)) s = s.substring (it->second.length());
    else
    {
        // strip parameters: "In 8 Gain" -> "Gain"
        juce::StringArray w;
        w.addTokens (s, " ", {});
        if (w.size() > 2 && (w[0] == "In" || w[0] == "Bus")) { w.removeRange (0, 2); s = w.joinIntoString (" "); }
        else if (w.size() > 1 && w[0].length() <= 3 && w[0].containsAnyOf ("0123456789")) { w.remove (0); s = w.joinIntoString (" "); }
    }
    return s;
}

juce::var RemoteControl::describe (const juce::String& id) const
{
    if (id.contains (".@"))
    {
        VstRef r;
        if (! findVst (id, r)) return {};
        if (r.param == nullptr)
            return obj ({ { "n", r.slot->bypassed.load() ? 0 : 1 }, { "v", r.slot->bypassed.load() ? "Off" : "On" },
                          { "d", 1 }, { "k", "t" }, { "name", "On" } });
        auto* q = r.param;
        auto* o = new juce::DynamicObject();
        const float n = q->getValue();
        o->setProperty ("n", (double) n);
        o->setProperty ("v", q->getCurrentValueAsText().isNotEmpty() ? q->getCurrentValueAsText() + (q->getLabel().isNotEmpty() ? " " + q->getLabel() : juce::String())
                                                                     : juce::String (n, 2));
        o->setProperty ("d", (double) q->getDefaultValue());
        o->setProperty ("k", q->isBoolean() ? "t" : "c");
        o->setProperty ("name", q->getName (48));
        const auto vs = q->getAllValueStrings();
        if (q->isDiscrete() && vs.size() >= 2 && vs.size() <= 24)
        {
            juce::Array<juce::var> c;
            for (auto& s : vs) c.add (s);
            o->setProperty ("c", c);
        }
        return juce::var (o);
    }
    auto* p = engine.params.find (id);
    const int ch = channelFromId (id);
    if (p == nullptr || ch < 0 || id.endsWith (".active")) return {};
    auto* o = new juce::DynamicObject();
    o->setProperty ("n", (double) p->getNormalised());
    o->setProperty ("v", p->toText());
    o->setProperty ("d", (double) p->range.convertTo0to1 (p->defaultValue));
    o->setProperty ("k", p->type == ParamType::Toggle ? "t" : "c");
    o->setProperty ("name", shortName (ch, *p));
    if (! p->choices.isEmpty())
    {
        juce::Array<juce::var> c;
        for (auto& s : p->choices) c.add (s);
        o->setProperty ("c", c);
    }
    else if (p->type != ParamType::Toggle && p->range.interval > 0.0f)
        o->setProperty ("s", juce::roundToInt ((p->range.end - p->range.start) / p->range.interval));
    if (p->unit.isNotEmpty()) o->setProperty ("u", p->unit.trim());
    return juce::var (o);
}

void RemoteControl::sendChain (int client, const juce::String& chId)
{
    juce::String pre;
    const int ch = channelFromId (chId + ".", &pre);
    juce::Array<juce::var> blocks;
    auto* info = new juce::DynamicObject();
    if (ch >= 0)
    {
        auto& chain = engine.chainFor (ch);
        for (int i = 0; i < chain.size(); ++i)
        {
            auto* s = chain.getSlot (i);
            if (s == nullptr) continue;
            juce::Array<juce::var> ids;
            auto* b = new juce::DynamicObject();
            if (s->isPlugin())
            {
                const auto& name = s->description.name;
                b->setProperty ("key", "@" + name);
                b->setProperty ("kind", "plugin");
                b->setProperty ("name", name);
                b->setProperty ("vendor", s->description.manufacturerName);
                b->setProperty ("on", pre + "@" + name + ".on");
                if (s->instance != nullptr)
                {
                    const auto& ps = s->instance->getParameters();
                    for (int k = 0; k < ps.size() && ids.size() < 400; ++k)
                    {
                        if (! ps[k]->isAutomatable()) continue;
                        const auto id = pre + "@" + name + "." + juce::String (k);
                        ids.add (id);
                    }
                }
                info->setProperty (pre + "@" + name + ".on", describe (pre + "@" + name + ".on"));
            }
            else
            {
                const auto f = s->builtin;
                const int k = s->fxInstance;
                b->setProperty ("key", Engine::fxPart (f, k));
                b->setProperty ("kind", "fx");
                b->setProperty ("fx", fxId (f));
                b->setProperty ("k", k);
                b->setProperty ("name", fxName (f) + (k > 0 ? " " + juce::String (k + 1) : juce::String()));
                auto* on = engine.fxOnParam (ch, f, k);
                b->setProperty ("on", on != nullptr ? juce::var (on->id) : juce::var());
                for (auto* p : engine.fxParams (ch, f, k))
                    if (p != on && p->persistent) ids.add (p->id);
                if (on != nullptr) info->setProperty (on->id, describe (on->id));
            }
            for (auto& id : ids) info->setProperty (id.toString(), describe (id.toString()));
            b->setProperty ("params", ids);
            blocks.add (juce::var (b));
        }
    }
    server.send (client, juce::JSON::toString (obj ({ { "t", "chain" }, { "ch", chId }, { "blocks", blocks }, { "info", juce::var (info) } }), true));
}

void RemoteControl::sendInfo (int client, const juce::StringArray& ids)
{
    auto* d = new juce::DynamicObject();
    for (auto& id : ids)
    {
        auto v = describe (id);
        if (! v.isVoid()) d->setProperty (id, v);
    }
    server.send (client, juce::JSON::toString (obj ({ { "t", "pinfo" }, { "d", juce::var (d) } }), true));
}

void RemoteControl::sendVstDiffs()
{
    if (vstWatched.empty()) return;
    auto* d = new juce::DynamicObject();
    bool any = false;
    for (auto& w : vstWatched)
    {
        VstRef r;
        if (! findVst (w.id, r)) continue;
        const float n = r.param == nullptr ? (r.slot->bypassed.load() ? 0.0f : 1.0f) : r.param->getValue();
        if (std::abs (n - w.n) < 1.0e-5f) continue;
        w.n = n;
        juce::String text = r.param == nullptr ? (n >= 0.5f ? "On" : "Off") : r.param->getCurrentValueAsText();
        if (r.param != nullptr && r.param->getLabel().isNotEmpty()) text << " " << r.param->getLabel();
        juce::Array<juce::var> a;
        a.add ((double) std::round (n * 10000.0f) / 10000.0);
        a.add (text);
        d->setProperty (w.id, a);
        any = true;
    }
    if (! any) { delete d; return; }
    server.send (-1, juce::JSON::toString (obj ({ { "t", "p" }, { "d", juce::var (d) } }), true));
}

void RemoteControl::sendMedia (bool force)
{
    if (mediaClients.empty()) { media.setWanted (false); return; }
    media.setWanted (true, mediaClients.begin()->second);
    const auto i = media.get();
    if (! force && i.version == mediaSent && ticks % 25 != 0) return;
    mediaSent = i.version;
    for (auto& [c, app] : mediaClients)
    {
        auto* o = new juce::DynamicObject();
        o->setProperty ("t", "media");
        o->setProperty ("ok", i.available);
        o->setProperty ("app", i.app);
        o->setProperty ("title", i.title);
        o->setProperty ("artist", i.artist);
        o->setProperty ("album", i.album);
        o->setProperty ("playing", i.playing);
        o->setProperty ("pos", std::round (i.position * 10.0) / 10.0);
        o->setProperty ("dur", std::round (i.duration * 10.0) / 10.0);
        o->setProperty ("next", i.canNext);
        o->setProperty ("prev", i.canPrevious);
        o->setProperty ("seek", i.canSeek);
        if (mediaArtSent[c] != i.artVersion + 1)   // +1: 0 = nothing sent yet
        {
            mediaArtSent[c] = i.artVersion + 1;
            o->setProperty ("art", i.art);
        }
        server.send (c, juce::JSON::toString (juce::var (o), true));
    }
}

void RemoteControl::sendDashboards (int client)
{
    juce::Array<juce::var> items;
    auto files = dashboardDir().findChildFiles (juce::File::findFiles, false, "*.hydradash");
    files.sort();
    for (auto& f : files)
    {
        if (f.getSize() > 1024 * 1024) continue;
        auto data = juce::JSON::parse (f.loadFileAsString());
        if (! data.isObject()) continue;
        items.add (obj ({ { "id", f.getFileNameWithoutExtension() }, { "data", data } }));
    }
    server.send (client, juce::JSON::toString (obj ({ { "t", "dash" }, { "items", items } }), true));
}

void RemoteControl::sendState (int client)
{
    auto* root = new juce::DynamicObject();
    root->setProperty ("t", "state");
    root->setProperty ("name", nameProvider ? nameProvider() : net::Hub::computerName());
   #ifdef JUCE_APPLICATION_VERSION_STRING
    root->setProperty ("version", juce::String (JUCE_APPLICATION_VERSION_STRING));
   #endif

    juce::Array<juce::var> ins, outs, sceneNames;
    for (int i : shownInputs)
    {
        auto& s = engine.inputs[(size_t) i];
        auto* o = new juce::DynamicObject();
        o->setProperty ("i", i);
        o->setProperty ("id", "in" + juce::String (i + 1));
        o->setProperty ("name", s.name.isNotEmpty() ? s.name : "In " + juce::String (i + 1));
        o->setProperty ("src", s.source.describe());
        ins.add (juce::var (o));
    }
    for (int b : shownBuses)
    {
        auto& bus = engine.buses[(size_t) b];
        auto* o = new juce::DynamicObject();
        o->setProperty ("i", b);
        o->setProperty ("code", busCode (b));
        o->setProperty ("label", busLabel (b));
        o->setProperty ("name", bus.name.isNotEmpty() ? bus.name : busLabel (b));
        o->setProperty ("icon", bus.icon);
        o->setProperty ("hw", isHwBus (b));
        outs.add (juce::var (o));
    }
    for (int k = 0; k < scenes.size(); ++k) sceneNames.add (scenes.get (k).name);
    root->setProperty ("inputs", ins);
    root->setProperty ("buses", outs);
    root->setProperty ("scenes", sceneNames);
    root->setProperty ("scene", scenes.getCurrent());
    root->setProperty ("apk", apkFile().existsAsFile());

    auto* params = new juce::DynamicObject();
    for (auto& e : exposed)
    {
        auto* o = new juce::DynamicObject();
        o->setProperty ("n", (double) e.p->getNormalised());
        o->setProperty ("v", e.p->toText());
        o->setProperty ("d", (double) e.p->range.convertTo0to1 (e.p->defaultValue));
        o->setProperty ("k", e.p->type == ParamType::Toggle ? "t" : "c");
        params->setProperty (e.p->id, juce::var (o));
    }
    root->setProperty ("params", juce::var (params));
    server.send (client, juce::JSON::toString (juce::var (root), true));
}

void RemoteControl::sendDiffs()
{
    auto* d = new juce::DynamicObject();
    bool any = false;
    for (auto& e : exposed)
    {
        const auto v = e.p->getVersion();
        if (v == e.version) continue;
        e.version = v;
        d->setProperty (e.p->id, paramValue (*e.p));
        any = true;
    }
    if (! any) { delete d; return; }
    auto* root = new juce::DynamicObject();
    root->setProperty ("t", "p");
    root->setProperty ("d", juce::var (d));
    server.send (-1, juce::JSON::toString (juce::var (root), true));
}

void RemoteControl::sendMeters()
{
    if (meterClients.empty()) return;
    std::vector<uint8_t> f;
    f.reserve (1 + 3 * (shownInputs.size() + shownBuses.size()));
    f.push_back (1);
    auto put = [&f] (Meter& m)
    {
        const auto [l, r] = m.takeRemote();
        f.push_back (meterByte (l));
        f.push_back (meterByte (r));
        f.push_back (m.muted.load (std::memory_order_relaxed) ? 1 : 0);
    };
    for (int i : shownInputs) put (engine.inputs[(size_t) i].meter);
    for (int b : shownBuses)  put (engine.buses[(size_t) b].meter);
    for (int c : meterClients) server.sendBinary (c, f.data(), f.size());
    // Stem levels of the stems widgets: type byte 2, channel (inputs 0.., buses 16..), one byte per stem (same scale).
    for (int ch : stemMeters)
    {
        auto& st = engine.fxOf (ch).stems;
        uint8_t s[2 + stems::numStems] { 2, (uint8_t) ch };
        for (int k = 0; k < stems::numStems; ++k) s[2 + k] = meterByte (st.takePeak (k, StemsFx::remote) * dbToGain (st.gain[(size_t) k]->get()));   // after its fader, like the window
        for (int c : meterClients) server.sendBinary (c, s, sizeof (s));
    }
}

void RemoteControl::sendStatus()
{
    auto* o = new juce::DynamicObject();
    o->setProperty ("t", "s");
    o->setProperty ("dsp", (double) std::round (load.update (engine) * 1000.0f) / 1000.0);
    o->setProperty ("rate", engine.getSampleRate());
    o->setProperty ("block", engine.getBlockSize());
    o->setProperty ("audio", engine.getMasterDevice() != nullptr);
    server.send (-1, juce::JSON::toString (juce::var (o), true));
}

void RemoteControl::updateMeterUsers()
{
    const bool want = ! meterClients.empty();
    if (want == meterUsed) return;
    meterUsed = want;
    Meter::remoteUsers.fetch_add (want ? 1 : -1);
}

//==============================================================================
void RemoteControl::handleMessage (int client, const juce::String& json)
{
    const auto v = juce::JSON::parse (json);
    const auto t = v.getProperty ("t", {}).toString();
    if (t == "meters")
    {
        if ((bool) v.getProperty ("on", false)) meterClients.insert (client);
        else meterClients.erase (client);
        updateMeterUsers();
        return;
    }
    if (t == "scene")
    {
        const int k = (int) v.getProperty ("i", -1);
        if (juce::isPositiveAndBelow (k, scenes.size())) scenes.recall (k);
        return;
    }
    if (t == "chain") { sendChain (client, v.getProperty ("ch", {}).toString()); return; }
    if (t == "watch")
    {
        juce::StringArray ids;
        if (auto* a = v.getProperty ("ids", {}).getArray())
            for (auto& x : *a) if (ids.size() < 2000) ids.addIfNotAlreadyThere (x.toString());
        watchedBy[client] = ids;
        rebuildExposed();
        sendInfo (client, ids);
        return;
    }
    if (t == "media")
    {
        if ((bool) v.getProperty ("on", false)) { mediaClients[client] = v.getProperty ("app", {}).toString(); mediaArtSent.erase (client); }
        else mediaClients.erase (client);
        sendMedia (true);
        return;
    }
    if (t == "mediactl")
    {
        media.command (v.getProperty ("a", {}).toString(), (double) v.getProperty ("pos", 0.0));
        return;
    }
    if (t == "clock")
    {
        server.send (client, juce::JSON::toString (obj ({ { "t", "clock" }, { "c", v.getProperty ("c", 0.0) }, { "s", remote::YouTube::epochMs() } }), true));
        return;
    }
    if (t == "yt")
    {
        if ((bool) v.getProperty ("on", false)) { ytClients.insert (client); youtube.setViewer (client, true); sendYouTube (client); }
        else { ytClients.erase (client); youtube.setViewer (client, false); }
        return;
    }
    if (t == "yt.sync")
    {
        remote::YouTube::Target tg;
        tg.id = v.getProperty ("id", {}).toString().retainCharacters ("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_").substring (0, 32);
        tg.pos = juce::jmax (0.0, (double) v.getProperty ("pos", 0.0));
        tg.atMs = v.getProperty ("at", remote::YouTube::epochMs());
        tg.rate = juce::jlimit (0.25, 4.0, (double) v.getProperty ("rate", 1.0));
        tg.playing = v.getProperty ("p", false);
        ytPhoneAheadMs = juce::jlimit (-1000.0, 2000.0, (double) v.getProperty ("off", 0.0));
        tg.aheadMs = ytPhoneAheadMs + ytLatencyMs;
        ytTarget = tg;
        youtube.follow (tg);
        return;
    }
    if (t == "yt.list")
    {
        const auto req = v.getProperty ("req", {});
        youtube.list (v.getProperty ("kind", {}).toString(), v.getProperty ("q", {}).toString().substring (0, 300), [this, client, req] (juce::var r)
        {
            if (auto* d = r.getDynamicObject()) { d->setProperty ("t", "yt.list"); d->setProperty ("req", req); }
            server.send (client, juce::JSON::toString (r, true));   // thread safe; a client that left is ignored
        });
        return;
    }
    if (t == "yt.route") { routeYouTube (v.getProperty ("ch", {}).toString()); return; }
    if (t == "yt.log")   // the widget's player could not show a video (why, which browser): for diagnosis
    {
        logLine ("YouTube (phone): " + v.getProperty ("m", {}).toString().substring (0, 300).removeCharacters ("\r\n"));
        return;
    }
    if (t == "yt.do")
    {
        const auto a = v.getProperty ("a", {}).toString();
        if (a == "signin" || a == "close" || a == "start") youtube.command (a);
        return;
    }
    if (t == "sp")
    {
        const auto req = v.getProperty ("req", {});
        spotify.request (v, [this, client, req] (juce::var r)
        {
            if (auto* d = r.getDynamicObject()) { d->setProperty ("t", "sp"); d->setProperty ("req", req); }
            if (clients.count (client) != 0) server.send (client, juce::JSON::toString (r, true));
        });
        return;
    }
    if (t == "dash.list") { sendDashboards (client); return; }
    if (t == "dash.save")
    {
        const auto data = v.getProperty ("data", {});
        if (! data.isObject()) return;
        auto id = safeDashId (v.getProperty ("id", {}).toString());
        const auto dir = dashboardDir();
        dir.createDirectory();
        if (id.isEmpty())
        {
            const auto base = safeDashId (data.getProperty ("name", "Dashboard").toString()).toLowerCase();
            id = base.isNotEmpty() ? base : "dashboard";
            for (int n = 2; dir.getChildFile (id + ".hydradash").exists(); ++n)
                id = (base.isNotEmpty() ? base : "dashboard") + "-" + juce::String (n);
        }
        const auto file = dir.getChildFile (id + ".hydradash");
        const auto tmp = file.getSiblingFile (id + ".tmp");
        if (tmp.replaceWithText (juce::JSON::toString (data)) && tmp.moveFileTo (file))
            logLine ("Hydra Remote: dashboard \"" + data.getProperty ("name", id).toString() + "\" saved");
        server.send (client, juce::JSON::toString (obj ({ { "t", "dash.saved" }, { "id", id }, { "req", v.getProperty ("req", {}) } }), true));
        sendDashboards (-1);
        return;
    }
    if (t == "dash.del")
    {
        const auto id = safeDashId (v.getProperty ("id", {}).toString());
        const auto file = dashboardDir().getChildFile (id + ".hydradash");
        if (id.isNotEmpty() && file.existsAsFile())
        {
            if (! file.moveToTrash()) file.deleteFile();
            logLine ("Hydra Remote: dashboard " + id + " deleted");
        }
        sendDashboards (-1);
        return;
    }

    const auto pid = v.getProperty ("id", {}).toString();
    if (pid.contains (".@"))   // an effect plugin's parameter shown on a dashboard
    {
        VstRef r;
        if (! findVst (pid, r)) return;
        bool watched = false;
        for (auto& w : vstWatched) watched |= w.id == pid;
        if (! watched) return;
        const auto n = v.getProperty ("n", {});
        if (r.param == nullptr)
        {
            if (t == "set" && (n.isDouble() || n.isInt())) r.slot->bypassed = (double) n < 0.5;
            else if (t == "toggle") r.slot->bypassed = ! r.slot->bypassed.load();
            else if (t == "reset") r.slot->bypassed = false;
            return;
        }
        float to = r.param->getValue();
        if (t == "set" && (n.isDouble() || n.isInt() || n.isInt64())) to = juce::jlimit (0.0f, 1.0f, (float) (double) n);
        else if (t == "toggle") to = to >= 0.5f ? 0.0f : 1.0f;
        else if (t == "reset") to = r.param->getDefaultValue();
        else return;
        r.param->beginChangeGesture();
        r.param->setValueNotifyingHost (to);
        r.param->endChangeGesture();
        return;
    }
    auto it = byId.find (pid);
    if (it == byId.end()) return;   // only the exposed parameters
    auto* p = it->second;
    if (t == "set")
    {
        const auto n = v.getProperty ("n", {});
        if (n.isDouble() || n.isInt() || n.isInt64()) p->setNormalised ((float) (double) n, true);
    }
    else if (t == "toggle") p->toggle (true);
    else if (t == "reset")  p->set (p->defaultValue, true);
}

void RemoteControl::sendSpotifyStatus (int client)
{
    const auto s = spotify.getStatus();
    spotifySent = s.version;
    server.send (client, juce::JSON::toString (obj ({ { "t", "sp.status" }, { "configured", s.clientId.isNotEmpty() }, { "loggedIn", s.loggedIn },
                                                      { "loggingIn", s.loggingIn }, { "user", s.user }, { "error", s.error } }), true));
}

/** "Sound plays through": the input that records Hydra's Edge ("in3"), "new" (a new input named YouTube) or "" (none).
    Only YouTube's own source is changed: other inputs that recorded it lose it (an app set keeps its other apps). */
void RemoteControl::routeYouTube (const juce::String& ch)
{
    int target = -1;
    if (ch == "new")
    {
        target = engine.addInput();
        if (target < 0) return;
        engine.inputs[(size_t) target].name = "YouTube";
    }
    else if (ch.startsWith ("in"))
    {
        const int i = ch.substring (2).getIntValue() - 1;
        if (juce::isPositiveAndBelow (i, kMaxInputs) && engine.isInputActive (i)) target = i;
        else return;
    }
    for (int i = 0; i < kMaxInputs; ++i)
    {
        if (i == target || ! engine.isInputActive (i)) continue;
        const auto src = engine.inputs[(size_t) i].source;
        if (src.kind != IoTarget::Kind::App || ! src.appNames().contains (kYouTubeApp)) continue;
        auto rest = src.appNames();
        rest.removeString (kYouTubeApp);
        engine.setInputSource (i, IoTarget::apps (rest));
    }
    if (target >= 0) engine.setInputSource (target, IoTarget::apps ({ kYouTubeApp }));
    logLine ("Hydra Remote: YouTube plays through " + (target >= 0 ? channelCode (target) : juce::String ("no input")));
    if (onChannelsChanged) onChannelsChanged();
    sendYouTube (-1);
    rebuildExposed();
    shownLayout = layoutKey();
    sendState (-1);
}

int RemoteControl::youTubeInput() const
{
    for (int i = 0; i < kMaxInputs; ++i)
        if (engine.isInputActive (i))
        {
            const auto& src = engine.inputs[(size_t) i].source;
            if (src.kind == IoTarget::Kind::App && src.appNames().contains (kYouTubeApp)) return i;
        }
    return -1;
}

void RemoteControl::updateYouTubeLatency()
{
    const int i = youTubeInput();
    double ms = 32.0;   // in Edge's page: Web Audio block of 1024 frames + its delivery (YouTube.cpp, S.tap)
    if (i >= 0)
    {
        const double sr = juce::jmax (8000.0, engine.getSampleRate());
        const auto& in = engine.inputs[(size_t) i];
        ms += juce::jmax (0.0, engine.getIoLatencyMs (in.source, true));
        ms += (in.dspLatency.load() + in.stemsLatency.load() + in.transposeLatency.load()) * 1000.0 / sr;
        ms += engine.getSyncState (i).autoMs + (in.delayMs != nullptr ? (double) in.delayMs->get() : 0.0);
        double out = 0.0;   // the slowest hardware output it is heard on
        for (int b = 0; b < kMaxHwBuses; ++b)
            if (engine.isBusActive (b) && in.route[(size_t) b] != nullptr && in.route[(size_t) b]->isOn())
            {
                const auto& bus = engine.buses[(size_t) b];
                double o = juce::jmax (0.0, engine.getIoLatencyMs (bus.output, false));
                o += (bus.dspLatency.load() + bus.stemsLatency.load() + bus.transposeLatency.load()) * 1000.0 / sr;
                o += engine.getSyncState (kMaxInputs + b).autoMs + (bus.delayMs != nullptr ? (double) bus.delayMs->get() : 0.0);
                out = juce::jmax (out, o);
            }
        ms += out;
    }
    ms = juce::jlimit (0.0, 1500.0, ms);
    if (std::abs (ms - ytLatencyMs) <= 4.0) return;
    ytLatencyMs = ms;
    if (ytTarget.id.isNotEmpty())
    {
        auto tg = ytTarget;
        tg.aheadMs = ytPhoneAheadMs + ytLatencyMs;
        youtube.follow (tg);
    }
    sendYouTube (-1);
}

void RemoteControl::sendYouTube (int client)
{
    const auto s = youtube.getStatus();
    ytSent = s.version;
    const int yi = youTubeInput();
    const juce::String input = yi >= 0 ? "in" + juce::String (yi + 1) : juce::String();
    const auto text = juce::JSON::toString (obj ({ { "t", "yt" }, { "running", s.running }, { "starting", s.starting }, { "signingIn", s.signingIn },
        { "signedIn", s.signedIn }, { "error", s.error }, { "input", input }, { "id", s.wanted }, { "loaded", s.loaded }, { "st", s.state },
        { "title", s.title }, { "paused", s.paused }, { "ad", s.ad }, { "time", std::round (s.time * 100.0) / 100.0 }, { "dur", s.duration },
        { "drift", std::round (s.driftMs) }, { "lat", std::round (ytLatencyMs) } }), true);
    if (client >= 0) server.send (client, text);
    else for (int c : ytClients) server.send (c, text);
}

void RemoteControl::timerCallback()
{
    for (auto& e : server.takeEvents())
    {
        switch (e.type)
        {
            case remote::Server::Event::Type::joined:
                if (clients.empty()) { rebuildExposed(); shownLayout = layoutKey(); }
                clients.insert (e.client);
                sendState (e.client);
                sendDashboards (e.client);
                sendSpotifyStatus (e.client);
                logLine ("Hydra Remote: phone / tablet connected (" + juce::String ((int) clients.size()) + ")");
                break;
            case remote::Server::Event::Type::left:
                clients.erase (e.client);
                meterClients.erase (e.client);
                updateMeterUsers();
                mediaClients.erase (e.client);
                mediaArtSent.erase (e.client);
                ytClients.erase (e.client);
                youtube.removeClient (e.client);
                if (watchedBy.erase (e.client) != 0) rebuildExposed();
                break;
            case remote::Server::Event::Type::message:
                if (clients.count (e.client) != 0) handleMessage (e.client, e.text);
                break;
        }
    }

    if (clients.empty())
    {
        media.setWanted (false);
        if (getTimerInterval() != 250) startTimerHz (4);
        return;
    }
    if (getTimerInterval() != 40) startTimerHz (25);

    ++ticks;
    if (ticks % 5 == 0)
    {
        const auto key = layoutKey();
        if (key != shownLayout)
        {
            shownLayout = key;
            prefixCache.clear();
            rebuildExposed();
            sendState (-1);
        }
    }
    sendDiffs();
    sendVstDiffs();
    sendMeters();
    sendMedia (false);
    if (spotify.getStatus().version != spotifySent) sendSpotifyStatus (-1);
    if (! ytClients.empty() && ticks % 12 == 6) updateYouTubeLatency();
    if (! ytClients.empty() && (youtube.getStatus().version != ytSent || ticks % 12 == 0)) sendYouTube (-1);
    if (ticks % 25 == 0) sendStatus();
}
} // namespace hydra
