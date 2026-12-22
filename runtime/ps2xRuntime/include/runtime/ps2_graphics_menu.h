#pragma once

// Graphics options screen (F10): an overlay drawn by the host over the game image, like the Controls screen. Every change
// is saved to leveldie.ini next to the exe at once; the options the renderer only reads at start-up say that they need a
// restart. While it is open every pad is idle. Everything here runs on the window thread.
namespace ps2x::graphics
{
    [[nodiscard]] bool isOpen() noexcept;
    // Once per host frame, before ps2_host_input::sample(). drawable = false (PCSX2's GS covers this window, or the
    // Controls screen is open): the screen does not open. fpsVisible is the FPS overlay's flag (also toggled by F3).
    void hostTick(bool drawable, bool &fpsVisible);
    // Inside BeginDrawing, after the game image.
    void draw();
}
