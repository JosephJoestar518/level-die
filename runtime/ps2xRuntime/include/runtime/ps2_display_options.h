#pragma once

#include <cstdint>
#include <vector>

namespace ps2_host_display
{
    void setAspect(float aspect);
    float aspect();
    void setFitWindow(bool enabled);
    void setStartMaximized(bool enabled);
    // Borderless fullscreen at start (like F11).
    void setStartFullscreen(bool enabled);
    // Game frames for the FPS overlay (F3): the port calls this once per iteration of the game's main loop.
    void noteGameFrame();
    // A line shown on screen (top left) until replaced or cleared with an empty string, e.g. "capturing profile".
    void setOverlayNote(const char *text);
    // Drawn by the host window over the game picture after each present, with the picture's rectangle in window pixels.
    // Built-in GS only (PS2X_GS_RENDERER=nativo); PCSX2's GS draws in its own child window.
    using PictureOverlay = void (*)(float x, float y, float width, float height);
    void setPictureOverlay(PictureOverlay draw);
    // A view the host window draws itself (raylib, on the window thread) instead of the game's picture: while one is set, the
    // window presents every frame and PCSX2's GS window is hidden. nullptr gives the picture back.
    using HostView = void (*)(float width, float height);
    void setHostView(HostView draw);
    HostView hostView();
    // Comparison mode for a host view with PCSX2's GS: the game's own picture stays up in the left half of the window and the
    // host view draws in the right half, both stretched to their half, so one screenshot holds both.
    void setHostViewSplit(bool split);
    bool hostViewSplit();
    // The FPS overlay's latest once-per-second line ("Jogo N FPS | Tela N | Velocidade N% | pior quadro N ms"), and
    // a counter that changes each time it is refreshed.
    const char *fpsLine(unsigned &serial);
    // Any thread: shows or hides the FPS overlay (as F3 does), applied at the next host frame.
    void setFpsVisible(bool visible);

    // One record per real present (after the swap): host time (steady_clock, seconds since its epoch), the emulated
    // field (vsync tick), the GS image sequence shown (a new image or the previous one again) and the game-frame count.
    struct PresentRecord
    {
        double hostSeconds;
        uint64_t field;
        uint64_t imageSequence;
        uint64_t gameFrames;
    };
    // Copies the records made at or after `sinceHostSeconds` (a ring of the last 65536) into `out`.
    void copyPresents(double sinceHostSeconds, std::vector<PresentRecord> &out);
}
