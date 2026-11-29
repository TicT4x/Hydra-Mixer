#pragma once
#include <juce_gui_extra/juce_gui_extra.h>

/** Window "Dashboards" (Tools > Dashboards, 29.11., wish of the user: "own window instead of Edge's app window"):
    the dashboards of Hydra Remote in a WebView2 inside a Hydra tool window (app title bar, Hydra's colours, no
    browser frame). The page is the same web app the phones get, from Hydra's own server on 127.0.0.1.
    WebView2 runs in its own processes (Edge's engine, comes with Windows 11) only while the window is open; its
    data lives in %APPDATA%\HydraMixer\WebView2. Links that open a new window go to the default browser. */
namespace hydra
{
/** The view for url, or nullptr if this build has no WebView2 (HYDRA_WEBVIEW) or the WebView2 runtime is missing. */
std::unique_ptr<juce::Component> makeDashboardView (const juce::String& url);
}
