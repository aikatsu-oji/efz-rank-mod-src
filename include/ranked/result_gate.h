#pragma once
// Keeps EFZ's own result screen (screen 5) on until both players have answered. Pure logic (unit-tested).
//   The game leaves that screen as soon as any attack button of either player is down, so the button held at the end of a round closes it at once.
//   Both PCs run the same frames there, so clearing the game's button bytes is only safe when both do it on the same frames: the counts below are in
//   input updates of the game, never in milliseconds, and the gate is used only when both sides have confirmed that they support it.
namespace ranked
{
class ResultGate
{
public:
    static constexpr int kResultScreen = 5;
    static constexpr int kGuardFrames = 60;   // from the start of the result screen: buttons already on their way (input delay) must not close it
    static constexpr int kAfterFrames = 20;   // after it: the button that closed it must not pick a character

    void Reset() { *this = ResultGate(); }

    // Once per input update of the game. True: clear the button bytes of both players on this frame.
    bool OnFrame(int screen, bool armed)
    {
        if (screen == kResultScreen)
        {
            if (!m_on) { m_on = true; m_held = armed; m_frames = 0; m_after = 0; }
            if (!m_held) { return false; }
            return ++m_frames <= kGuardFrames;
        }
        if (m_on) { m_on = false; m_after = m_held ? kAfterFrames : 0; m_held = false; }
        if (m_after > 0) { --m_after; return true; }
        return false;
    }

    bool Held() const { return m_on && m_held; }
    bool InGuard() const { return Held() && m_frames <= kGuardFrames; }
    int Frames() const { return m_frames; }

private:
    bool m_on = false, m_held = false;
    int m_frames = 0, m_after = 0;
};
}
