#include "DashboardWindow.h"
#include "Theme.h"
#include "Common.h"

namespace hydra
{
#if HYDRA_WEBVIEW
namespace
{
class Browser final : public juce::WebBrowserComponent
{
public:
    using juce::WebBrowserComponent::WebBrowserComponent;

    /** Only Hydra's own page in the window; other addresses (a link) open in the default browser. */
    bool pageAboutToLoad (const juce::String& url) override
    {
        if (url.startsWith ("http://127.0.0.1:") || url.startsWith ("about:") || url.startsWith ("data:") || url.startsWith ("blob:")) return true;
        juce::URL (url).launchInDefaultBrowser();
        return false;
    }
    void newWindowAttemptingToLoad (const juce::String& url) override { juce::URL (url).launchInDefaultBrowser(); }
};

class DashboardView final : public juce::Component
{
public:
    DashboardView (const juce::WebBrowserComponent::Options& o, const juce::String& url) : web (o)
    {
        addAndMakeVisible (web);
        web.goToURL (url);
        setSize (1280, 820);
    }
    void paint (juce::Graphics& g) override { g.fillAll (theme::bg); }
    /** A thin frame of the window's colour around the page: the native resize zone of the window lies there (the
        web view is its own native window and would take the mouse at the edges). */
    void resized() override { web.setBounds (getLocalBounds().withTrimmedLeft (kEdge).withTrimmedRight (kEdge).withTrimmedBottom (kEdge)); }

private:
    static constexpr int kEdge = 5;
    Browser web;
};

juce::WebBrowserComponent::Options options()
{
    using O = juce::WebBrowserComponent::Options;
    const auto data = appDataDir().getChildFile ("WebView2");
    data.createDirectory();
    return O {}.withBackend (O::Backend::webview2)
               .withWinWebView2Options (O::WinWebView2 {}.withUserDataFolder (data)
                                                         .withBackgroundColour (theme::bg)
                                                         .withStatusBarDisabled()
                                                         .withBuiltInErrorPageDisabled())
               .withKeepPageLoadedWhenBrowserIsHidden();
}
} // namespace

std::unique_ptr<juce::Component> makeDashboardView (const juce::String& url)
{
    const auto o = options();
    if (! juce::WebBrowserComponent::areOptionsSupported (o))
    {
        logLine ("Dashboards: no WebView2 runtime, opening Edge instead");
        return nullptr;
    }
    return std::make_unique<DashboardView> (o, url);
}
#else
std::unique_ptr<juce::Component> makeDashboardView (const juce::String&) { return nullptr; }
#endif
} // namespace hydra
