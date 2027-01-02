#pragma once

#include <windows.h>

#include <objidl.h>

#include <algorithm>
#include <cstdint>
namespace Gdiplus {
using std::max;
using std::min;
}
#include <gdiplus.h>

// What browser_chrome.cpp and browser_panels.cpp draw the browser's bar with.
namespace aic::bar {

struct Spot {  // a point of a drawn line, in the units of its drawing
    float x = 0;
    float y = 0;
};

inline constexpr uint32_t kGround = 0x121213, kField = 0x232327, kHover = 0x2e2e33, kLine = 0x2a2a2f;
inline constexpr uint32_t kAccent = 0x4c92ff, kBright = 0xf2f4f8, kMuted = 0x9c9ea4, kDim = 0x55565a;
inline constexpr uint32_t kAmber = 0xe0a84a, kError = 0xf06060;

inline Gdiplus::Color Ink(uint32_t rgb, int alpha = 255) {
    return Gdiplus::Color(static_cast<BYTE>(alpha), static_cast<BYTE>(rgb >> 16), static_cast<BYTE>(rgb >> 8),
                          static_cast<BYTE>(rgb));
}

inline COLORREF Ref(uint32_t rgb) {
    return RGB((rgb >> 16) & 0xff, (rgb >> 8) & 0xff, rgb & 0xff);
}

inline bool Empty(const RECT& r) {
    return r.right <= r.left || r.bottom <= r.top;
}

inline int WidthOf(const RECT& r) {
    return static_cast<int>(r.right - r.left);
}

inline int HeightOf(const RECT& r) {
    return static_cast<int>(r.bottom - r.top);
}

inline void Round(Gdiplus::GraphicsPath& path, float l, float t, float r, float b, float radius) {
    const float d = std::min({radius * 2.f, r - l, b - t});
    path.AddArc(l, t, d, d, 180.f, 90.f);
    path.AddArc(r - d, t, d, d, 270.f, 90.f);
    path.AddArc(r - d, b - d, d, d, 0.f, 90.f);
    path.AddArc(l, b - d, d, d, 90.f, 90.f);
    path.CloseFigure();
}

inline void FillRound(Gdiplus::Graphics& canvas, const RECT& r, float radius, const Gdiplus::Color& color) {
    if (Empty(r)) {
        return;
    }
    Gdiplus::GraphicsPath path;
    Round(path, static_cast<float>(r.left), static_cast<float>(r.top), static_cast<float>(r.right),
          static_cast<float>(r.bottom), radius);
    const Gdiplus::SolidBrush brush(color);
    canvas.FillPath(&brush, &path);
}

inline void Smooth(Gdiplus::Graphics& canvas) {
    canvas.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    canvas.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    canvas.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
}

inline void Soften(Gdiplus::Pen& pen) {
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
}

// A picture the size of the window's upper left part, drawn aside and put down whole: nothing flashes on a hover.
class Aside {
public:
    Aside(HDC to, int width, int height, HBRUSH ground) : to_(to), width_(width), height_(height) {
        memory_ = CreateCompatibleDC(to);
        bitmap_ = memory_ == nullptr ? nullptr : CreateCompatibleBitmap(to, std::max(width, 1), std::max(height, 1));
        if (bitmap_ != nullptr) {
            old_ = SelectObject(memory_, bitmap_);
            const RECT all{0, 0, width, height};
            FillRect(memory_, &all, ground);
            SetBkMode(memory_, TRANSPARENT);
        }
    }
    ~Aside() {
        if (bitmap_ != nullptr) {
            SelectObject(memory_, old_);
            DeleteObject(bitmap_);
        }
        if (memory_ != nullptr) {
            DeleteDC(memory_);
        }
    }
    Aside(const Aside&) = delete;
    Aside& operator=(const Aside&) = delete;

    HDC Dc() const { return bitmap_ != nullptr ? memory_ : nullptr; }
    void Put(int top = 0) const {
        if (bitmap_ != nullptr) {
            BitBlt(to_, 0, top, width_, height_ - top, memory_, 0, top, SRCCOPY);
        }
    }

private:
    HDC to_;
    int width_;
    int height_;
    HDC memory_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HGDIOBJ old_ = nullptr;
};

}  // namespace aic::bar
