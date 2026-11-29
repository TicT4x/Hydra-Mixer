#pragma once
#include "../Common.h"

namespace hydra
{
namespace detail
{
/** Something that pauses while its window is hidden (tray) or minimised: VBlank and ShownTimer. One shared check
    (4 Hz) for all of them; Main calls VBlank::refreshAll() when it shows the main window, so nothing waits for it.
    Message thread only. */
class Pausable
{
public:
    Pausable (const Pausable&) = delete;
    Pausable& operator= (const Pausable&) = delete;

    /** Resume every paused one whose window can be seen again. */
    static void resumeAll()
    {
        for (auto* p : std::vector<Pausable*> (list())) p->update (true);
    }

protected:
    Pausable()
    {
        list().push_back (this);
        Checker::ensure();
    }
    virtual ~Pausable()
    {
        auto& l = list();
        l.erase (std::remove (l.begin(), l.end(), this), l.end());
        if (l.empty()) Checker::stop();
    }

    /** onlyResume: only start what can be seen again, never pause (refreshAll). */
    virtual void update (bool onlyResume) = 0;

    static bool windowShown (juce::Component& comp)
    {
        auto* peer = comp.getPeer();
        if (peer == nullptr) return true;   // not on screen yet: JUCE's attachment waits for the window itself
        return ! peer->isMinimised() && comp.getTopLevelComponent()->isVisible();
    }

private:
    static std::vector<Pausable*>& list() { static std::vector<Pausable*> l; return l; }

    struct Checker final : private juce::Timer
    {
        static std::unique_ptr<Checker>& instance() { static std::unique_ptr<Checker> c; return c; }
        static void ensure() { if (instance() == nullptr) instance() = std::make_unique<Checker>(); }
        static void stop() { instance().reset(); }
        Checker() { startTimer (250); }
        ~Checker() override { stopTimer(); }
        void timerCallback() override
        {
            for (auto* p : std::vector<Pausable*> (list())) p->update (false);
        }
    };
};
} // namespace detail

/** juce::VBlankAttachment that pauses while its window is hidden (tray) or minimised.
    Why: meters, analyzers and the animation checks follow the display refresh (60-144 Hz); a plain attachment kept
    waking the app at that rate also while nobody could see it. The shared check detaches an attachment once its
    window has been hidden or minimised for a second and attaches it again as soon as the window is back. While the
    window is visible it behaves exactly like juce::VBlankAttachment. Message thread only. */
class VBlank final : private detail::Pausable
{
public:
    VBlank (juce::Component* c, std::function<void (double)> cb) : comp (c), callback (std::move (cb))
    {
        attachment = std::make_unique<juce::VBlankAttachment> (comp, callback);
    }

    /** Attach every paused one (and start every paused ShownTimer) whose window can be seen again. */
    static void refreshAll() { resumeAll(); }

private:
    void update (bool onlyResume) override
    {
        if (windowShown (*comp))
        {
            hiddenChecks = 0;
            if (attachment == nullptr) attachment = std::make_unique<juce::VBlankAttachment> (comp, callback);
        }
        else if (! onlyResume && attachment != nullptr && ++hiddenChecks >= 4)   // hidden for about a second
            attachment.reset();
    }

    juce::Component* comp;
    std::function<void (double)> callback;
    std::unique_ptr<juce::VBlankAttachment> attachment;
    int hiddenChecks = 0;
};

/** juce::Timer for a juce::Component that stops while its window is hidden or minimised, like VBlank, and runs again
    once the window is back (29.11.: the effect blocks' timers kept waking the app at 5-30 Hz while it sat in the tray).
    startTimer / startTimerHz / stopTimer as usual; only for display work: a paused timer misses its ticks.
    Derive publicly, next to a public juce::Component (class X : public juce::Component, public ShownTimer): it finds
    its component with dynamic_cast, which cannot see through a private base (it would never pause). */
class ShownTimer : public juce::Timer, private detail::Pausable
{
public:
    void startTimer (int ms)   { wantedMs = juce::jmax (1, ms); hiddenChecks = 0; juce::Timer::startTimer (wantedMs); }
    void startTimerHz (int hz) { if (hz > 0) startTimer (1000 / hz); else stopTimer(); }
    void stopTimer()           { wantedMs = 0; juce::Timer::stopTimer(); }

private:
    void update (bool onlyResume) override
    {
        auto* comp = dynamic_cast<juce::Component*> (this);
        if (wantedMs == 0 || comp == nullptr) return;
        if (windowShown (*comp))
        {
            hiddenChecks = 0;
            if (! isTimerRunning()) juce::Timer::startTimer (wantedMs);
        }
        else if (! onlyResume && isTimerRunning() && ++hiddenChecks >= 4)
            juce::Timer::stopTimer();
    }

    int wantedMs = 0, hiddenChecks = 0;
};
} // namespace hydra
