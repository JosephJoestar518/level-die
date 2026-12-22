// Splash screen (GODHAND_SPLASH, [Run] Splash, default on): the owner's logo, splash.png beside the program, shown as a
// borderless see-through window in the middle of the screen for kShowMs while the game loads. The game's window waits for
// it (waitForSplash): in full screen the game's picture covers every other window, the splash too. Nothing happens
// without the file, in hidden runs, or with the setting off.
#include "godhand/splash.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#undef LoadImage // windows.h's macro for LoadImageA; raylib's function is meant below

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

// raylib's image loader (stb_image underneath): no window or graphics context needed.
extern "C"
{
    struct GodhandRlImage
    {
        void *data;
        int width, height, mipmaps, format;
    };
    GodhandRlImage LoadImage(const char *fileName);
    void UnloadImage(GodhandRlImage image);
}

namespace godhand
{
    namespace
    {
        constexpr int kShowMs = 2500;
        std::thread g_splash;
        constexpr int kRgba8 = 7; // PIXELFORMAT_UNCOMPRESSED_R8G8B8A8

        void runSplash(std::string path)
        {
            GodhandRlImage image = LoadImage(path.c_str());
            if (!image.data || image.format != kRgba8 || image.width <= 0 || image.height <= 0)
            {
                if (image.data)
                    UnloadImage(image);
                return;
            }
            // Shown at up to 45% of the screen's width (never larger than the file).
            const int screenW = GetSystemMetrics(SM_CXSCREEN), screenH = GetSystemMetrics(SM_CYSCREEN);
            const double scale = std::min(1.0, screenW * 0.45 / image.width);
            const int w = std::max(1, static_cast<int>(image.width * scale)), h = std::max(1, static_cast<int>(image.height * scale));

            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(info.bmiHeader);
            info.bmiHeader.biWidth = w;
            info.bmiHeader.biHeight = -h; // top-down
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            HDC screen = GetDC(nullptr);
            HDC memory = CreateCompatibleDC(screen);
            void *bits = nullptr;
            HBITMAP bitmap = CreateDIBSection(memory, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (!bitmap || !bits)
            {
                DeleteDC(memory);
                ReleaseDC(nullptr, screen);
                UnloadImage(image);
                return;
            }
            // Box-filtered scale to w x h, then premultiplied BGRA as UpdateLayeredWindow wants.
            const auto *src = static_cast<const uint8_t *>(image.data);
            auto *dst = static_cast<uint8_t *>(bits);
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                {
                    const int x0 = x * image.width / w, x1 = std::max(x0 + 1, (x + 1) * image.width / w);
                    const int y0 = y * image.height / h, y1 = std::max(y0 + 1, (y + 1) * image.height / h);
                    uint32_t sum[4] = {};
                    for (int sy = y0; sy < y1; ++sy)
                        for (int sx = x0; sx < x1; ++sx)
                        {
                            const uint8_t *p = src + (static_cast<size_t>(sy) * image.width + sx) * 4u;
                            sum[0] += p[0] * p[3], sum[1] += p[1] * p[3], sum[2] += p[2] * p[3], sum[3] += p[3];
                        }
                    const uint32_t n = static_cast<uint32_t>((x1 - x0) * (y1 - y0));
                    uint8_t *q = dst + (static_cast<size_t>(y) * w + x) * 4u;
                    q[0] = static_cast<uint8_t>(sum[2] / 255u / n);
                    q[1] = static_cast<uint8_t>(sum[1] / 255u / n);
                    q[2] = static_cast<uint8_t>(sum[0] / 255u / n);
                    q[3] = static_cast<uint8_t>(sum[3] / n);
                }
            UnloadImage(image);
            HGDIOBJ old = SelectObject(memory, bitmap);

            WNDCLASSW wc{};
            wc.lpfnWndProc = DefWindowProcW;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"LevelDieSplash";
            wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
            RegisterClassW(&wc);
            HWND window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"Level Die", WS_POPUP,
                                          (screenW - w) / 2, (screenH - h) / 2, w, h, nullptr, nullptr, wc.hInstance, nullptr);
            if (window)
            {
                POINT from{0, 0}, at{(screenW - w) / 2, (screenH - h) / 2};
                SIZE size{w, h};
                BLENDFUNCTION blend{AC_SRC_OVER, 0, 0, AC_SRC_ALPHA};
                // Fades in over a quarter of a second, stays, then fades out.
                const auto show = [&](BYTE alpha) {
                    blend.SourceConstantAlpha = alpha;
                    UpdateLayeredWindow(window, screen, &at, &size, memory, &from, 0, &blend, ULW_ALPHA);
                };
                show(0);
                ShowWindow(window, SW_SHOWNOACTIVATE);
                const auto start = std::chrono::steady_clock::now();
                const auto elapsedMs = [&] {
                    return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
                };
                while (elapsedMs() < kShowMs)
                {
                    const int t = elapsedMs();
                    show(static_cast<BYTE>(std::min(255, t * 255 / 250)));
                    MSG msg;
                    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
                        DispatchMessageW(&msg);
                    std::this_thread::sleep_for(std::chrono::milliseconds(16));
                }
                for (int a = 255; a > 0; a -= 32)
                {
                    show(static_cast<BYTE>(a));
                    std::this_thread::sleep_for(std::chrono::milliseconds(16));
                }
                DestroyWindow(window);
            }
            SelectObject(memory, old);
            DeleteObject(bitmap);
            DeleteDC(memory);
            ReleaseDC(nullptr, screen);
        }
    }

    void showSplash(const std::filesystem::path &file)
    {
        std::error_code error;
        if (!std::filesystem::exists(file, error))
            return;
        g_splash = std::thread(runSplash, file.string());
    }

    void waitForSplash()
    {
        if (g_splash.joinable())
            g_splash.join();
    }
}
#else
namespace godhand
{
    void showSplash(const std::filesystem::path &) {}
    void waitForSplash() {}
}
#endif
