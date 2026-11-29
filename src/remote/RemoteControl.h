#pragma once
#include "RemoteServer.h"
#include "MediaControl.h"
#include "Spotify.h"
#include "YouTube.h"
#include "engine/Engine.h"
#include <map>
#include <set>

namespace hydra
{
class SceneBank;

/** Hydra Remote: control and display Hydra from a phone or tablet browser (web app served by remote::Server).

    Message thread only. While at least one phone is connected a timer (25 Hz) sends what changed:
      - "state": channels (names, sources, bus labels / icons), scenes and every exposed parameter. Sent when a
        phone joins and whenever the layout, a name or the scene list changes.
      - "p": parameters whose version changed since the last tick: { id: [normalised, text] }.
      - binary meter frames (only to phones that show the mixer): type byte 1, then per channel in state order
        (inputs, then buses) L, R (0 = -60 dB or less, 255 = +6 dB) and flags (bit 0 = muted).
      - "s" once a second: DSP load, sample rate, block size.
    Commands from the phone: set (normalised value), toggle, reset (default), scene (recall), meters (on / off).
    Only the exposed parameters can be changed (strip controls, routing, sends, bus switches, monitoring) plus the
    ones a dashboard watches: no devices, nothing that adds or removes channels or effects. Changes count like MIDI
    (not undo steps, Param::set external).

    Dashboards (27.11.): pages the user builds in the web app (tab "Dashboards"), saved as JSON files in
    %APPDATA%\HydraMixer\Dashboards\<id>.hydradash, so every phone / tablet sees the same ones.
      - "chain" {ch: "in8"}: the effect chain of a channel, every block with its parameters ("pinfo" form).
      - "watch" {ids: [...]}: the parameters this phone shows (any parameter of an active channel except "*.active",
        effect plugins as "<channel prefix>@<plugin name>.<parameter index>" / ".bypass"); answered with "pinfo",
        later changes come with "p" like the strip parameters.
      - "media" {on, app}: now playing of a media app (MediaControl), "mediactl" {a, pos}: play / pause / next ...
      - "dash.list", "dash.save" {id, data}, "dash.del" {id}: every phone gets the new list ("dash").
      - "clock" {c}: answered with {t: "clock", c, s: Hydra's clock in ms}, the phone's estimate of Hydra's time.
      - "yt" {on}, "yt.sync" {...}, "yt.list" {req, kind, q}, "yt.do" {a}, "yt.route" {ch}: the YouTube widget
        (remote::YouTube, protocol in YouTube.cpp): the phone plays the video, Hydra's own Edge plays its sound in
        time; Hydra's state goes out as "yt".
      - "sp" {req, op, ...}: Spotify's Web API (remote::Spotify, ops listed in Spotify.cpp), answered with
        "sp" {req, ok, ...}; "sp.status" goes to every phone when the login changes.
    Without phones the timer runs at 4 Hz, only to notice new ones. */
class RemoteControl final : private juce::Timer
{
public:
    RemoteControl (Engine&, SceneBank&);
    ~RemoteControl() override;

    /** The app's instance (settings page), nullptr if none. */
    static RemoteControl* get() noexcept;

    /** On / off / changed port or code. False + error if the port cannot be opened. */
    /** localOnly: only this PC (127.0.0.1) can connect: the dashboards on the PC while Remote itself is off. */
    bool apply (bool enabled, int port, const juce::String& code, juce::String& error, bool localOnly = false);
    remote::Server& getServer() noexcept { return server; }
    remote::Spotify& getSpotify() noexcept { return spotify; }
    remote::YouTube& getYouTube() noexcept { return youtube; }

    /** A phone changed channels / sources (YouTube's input): the mixer shows it, the session saves it. */
    std::function<void()> onChannelsChanged;

    /** Name shown in the phone's title bar (the Hydra Link name). */
    std::function<juce::String()> nameProvider;

    /** Addresses a phone can open ("http://192.168.1.20:6981/"), one per local IPv4 address; empty if off. */
    juce::StringArray links() const;
    /** The address to show first (the most likely home network). */
    juce::String preferredLink() const;

    /** Parameters a phone can change for the current layout (tests). */
    bool isExposed (const juce::String& id) const { return byId.count (id) != 0; }

    /** Handles one command as if a phone had sent it (tests; client 0). */
    void handleMessage (int client, const juce::String& json);

private:
    void timerCallback() override;
    void sendState (int client);
    juce::String layoutKey() const;
    void rebuildExposed();
    void sendDiffs();
    void sendMeters();
    void sendStatus();
    void updateMeterUsers();
    // Dashboards
    void sendChain (int client, const juce::String& channelId);
    void sendInfo (int client, const juce::StringArray& ids);
    void sendDashboards (int client);
    void sendMedia (bool force);
    void sendVstDiffs();
    struct VstRef
    {
        PluginSlot* slot = nullptr;
        juce::AudioProcessorParameter* param = nullptr;   // nullptr: the on switch (not bypassed)
    };
    bool findVst (const juce::String& id, VstRef&) const;
    int channelFromId (const juce::String& id, juce::String* prefix = nullptr) const;
    juce::var describe (const juce::String& id) const;
    juce::String shortName (int channel, const Param&) const;

    Engine& engine;
    SceneBank& scenes;
    remote::Server server;

    struct Exposed { Param* p; uint32_t version; };
    std::vector<Exposed> exposed;
    std::map<juce::String, Param*> byId;
    std::vector<int> shownInputs, shownBuses;   // meter order
    std::set<int> clients, meterClients;
    std::map<int, juce::StringArray> watchedBy;    // client -> parameters its dashboard shows
    struct VstWatch { juce::String id; float n = -1.0f; juce::String text; };
    std::vector<VstWatch> vstWatched;
    std::set<int> stemMeters;                      // channels whose stem levels a dashboard shows (StemsFx::meterUsers)
    void setStemMeters (std::set<int>);
    std::map<int, juce::String> mediaClients;      // client -> preferred app
    std::map<int, uint32_t> mediaArtSent;
    uint32_t mediaSent = 0;
    remote::MediaControl media;
    remote::Spotify spotify;                       // after server: its answers use it, it goes first
    uint32_t spotifySent = 0;
    remote::YouTube youtube;                       // after server
    std::set<int> ytClients;                       // clients that show a YouTube widget
    uint32_t ytSent = 0;
    void sendYouTube (int client);
    /** The input whose source is YouTube (its fader is shown in the widget), -1 if none. */
    int youTubeInput() const;
    /** How late Hydra's YouTube sound is heard (page, input buffer, the channel's effects / delay, the slowest
        hardware output it is routed to): Hydra plays that much ahead of the phone's picture, plus the phone's own
        fine-tuning. Updated twice a second; a change of more than 4 ms updates the page's target. */
    void updateYouTubeLatency();
    double ytLatencyMs = 0.0, ytPhoneAheadMs = 0.0;
    remote::YouTube::Target ytTarget;
    void routeYouTube (const juce::String& channel);
    void sendSpotifyStatus (int client);
    mutable std::map<juce::String, juce::String> prefixCache;   // "<channel>|<fx part>" -> common name prefix
    bool meterUsed = false;
    juce::String shownLayout;
    Engine::LoadMeter load;
    int ticks = 0;
};
} // namespace hydra
